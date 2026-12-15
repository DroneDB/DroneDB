/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The probe operation of the raster helper (raster_ops.h): what GDAL finds in a raster or a vector
// file, as the entry of the file needs it. Rasters: size, geotransform, projection, WGS84
// footprint and bands of a GeoRaster. Vectors: layers, extent and, for a CAD drawing, its
// coordinate system.

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "raster_input.h"
#include "cad.h"
#include "cog_utils.h"
#include "coordstransformer.h"
#include "cpl_conv.h"
#include "entry.h"
#include "exceptions.h"
#include "gdal_open_policy.h"
#include "gdal_alg.h"
#include "gdal_priv.h"
#include "gdal_raii.h"
#include "geo.h"
#include "logger.h"
#include "mio.h"
#include "ogr_api.h"
#include "ogr_spatialref.h"
#include "polar_footprint.h"
#include "raster_ops.h"

namespace ddb {
namespace raster {

namespace {

RasterOpException cannotOpen(const fs::path &path)
{
    return RasterOpException(ErrorCode::Unreadable, "Cannot open " + io::toUtf8(path) + " for reading");
}

// ---- rasters

// A point mapped in place through the affine transform gt (a geotransform or its inverse)
GridMapping affineMapping(const double *gt)
{
    return [gt = std::array<double, 6>{gt[0], gt[1], gt[2], gt[3], gt[4], gt[5]}](double &x, double &y) {
        const double gx = gt[0] + gt[1] * x + gt[2] * y;
        y = gt[3] + gt[4] * x + gt[5] * y;
        x = gx;
        return true;
    };
}

// The WGS84 footprint (polygon) and center (point) of the raster, from its projection (WKT, not
// empty) and its pixels placed in that CRS: [0, width] x [0, height] mapped by its geotransform, or
// (a raster georeferenced by ground control points alone) by the GCP transform gdalwarp would use.
// The footprint is the ring of the corners, or the polar cap of a raster that holds a pole
// (polarEnvelope). It is left out when GDAL cannot transform the CRS.
void addFootprint(ProbeResult &result, const std::string &wkt, const GridBox &pixels, const fs::path &path)
{
    LOGV << "Setting projection property";
    result.wkt = wkt;

    // Get lat/lon extent of raster
    const SrsPtr srs = srsFromWkt(wkt.c_str());
    if (!srs)
        throw GDALException("Cannot read spatial reference system for " + io::toUtf8(path) + ". Is PROJ available?");

    const SrsPtr wgs84 = srsFromEpsg(4326);
    if (!wgs84)
        throw GDALException("Cannot read WGS84 spatial reference system for " + io::toUtf8(path) + ". Is PROJ available?");

    const auto transform = CoordsTransformer::tryCreate(srsOf(srs), srsOf(wgs84));
    if (!transform)
    {
        LOGV << "Failed to create coordinate transformation";
        return;
    }
    OGRCoordinateTransformationH hTransform = OGRCoordinateTransformation::ToHandle(transform->get());

    const auto corner = [&](double x, double y) {
        if (!pixels.toCrs(x, y) || !OCTTransform(hTransform, 1, &x, &y, nullptr))
            throw GDALException("Cannot get raster coordinates of corner " + std::to_string(x) + "," + std::to_string(y));
        return Geographic2D(x, y);
    };
    const double width = pixels.maxX, height = pixels.maxY;
    Geographic2D ul = corner(0.0, 0.0), ur = corner(width, 0.0), lr = corner(width, height), ll = corner(0.0, height);
    if (const auto cap = polarEnvelope(pixels, srsOf(srs), srsOf(wgs84)))
    {
        // The corners of a raster around a pole leave the pole out: the ring of the cap, in the order
        // of the corners of a north-up raster
        LOGD << "The raster holds a pole: its footprint is every longitude from latitude " << cap->minLat << " to "
             << cap->maxLat;
        ul = Geographic2D(cap->minLon, cap->maxLat);
        ur = Geographic2D(cap->maxLon, cap->maxLat);
        lr = Geographic2D(cap->maxLon, cap->minLat);
        ll = Geographic2D(cap->minLon, cap->minLat);
    }
    result.polygonGeom.addPoint(ul.longitude, ul.latitude, 0.0);
    result.polygonGeom.addPoint(ur.longitude, ur.latitude, 0.0);
    result.polygonGeom.addPoint(lr.longitude, lr.latitude, 0.0);
    result.polygonGeom.addPoint(ll.longitude, ll.latitude, 0.0);
    result.polygonGeom.addPoint(ul.longitude, ul.latitude, 0.0);

    const auto center = corner(width / 2.0, height / 2.0);
    result.pointGeom.addPoint(center.longitude, center.latitude, 0.0);
}

// The projection of a raster georeferenced by ground control points alone (no geotransform): the
// CRS of its GCPs, "" when it has none
std::string gcpProjection(GDALDatasetH hDataset)
{
    double geotransform[6];
    if (GDALGetGeoTransform(hDataset, geotransform) == CE_None || GDALGetGCPCount(hDataset) == 0)
        return {};
    const char *wkt = GDALGetGCPProjection(hDataset);
    return wkt != nullptr ? std::string(wkt) : std::string();
}

// A nodata value as the entry properties write it: a number, or "nan", "inf", "-inf" (JSON has
// none of them; the STAC raster extension writes them so)
json noDataJson(double value)
{
    if (std::isnan(value))
        return "nan";
    if (std::isinf(value))
        return value > 0 ? "inf" : "-inf";
    return value;
}

// The data type, color interpretation and nodata value (when it has one) of every band
json describeBands(GDALDatasetH hDataset)
{
    int bandCount = GDALGetRasterCount(hDataset);
    LOGV << "Number of raster bands: " << bandCount;

    json bands = json::array();
    for (int i = 0; i < bandCount; i++)
    {
        LOGV << "Processing band " << (i + 1) << " of " << bandCount;

        GDALRasterBandH hBand = GDALGetRasterBand(hDataset, i + 1);
        if (hBand != nullptr)
        {
            auto b = json::object();

            GDALDataType dataType = GDALGetRasterDataType(hBand);
            const char* dataTypeName = GDALGetDataTypeName(dataType);
            LOGV << "Band " << (i + 1) << " data type: " << dataTypeName;
            b["type"] = dataTypeName;

            GDALColorInterp colorInterp = GDALGetRasterColorInterpretation(hBand);
            const char* colorInterpName = GDALGetColorInterpretationName(colorInterp);
            LOGV << "Band " << (i + 1) << " color interpretation: " << colorInterpName;
            b["colorInterp"] = colorInterpName;

            // 64-bit integers have a nodata of their type, which a double does not always hold
            int hasNoData = FALSE;
            if (dataType == GDT_Int64) {
                const int64_t noData = GDALGetRasterNoDataValueAsInt64(hBand, &hasNoData);
                if (hasNoData)
                    b["noData"] = noData;
            } else if (dataType == GDT_UInt64) {
                const uint64_t noData = GDALGetRasterNoDataValueAsUInt64(hBand, &hasNoData);
                if (hasNoData)
                    b["noData"] = noData;
            } else {
                const double noData = GDALGetRasterNoDataValue(hBand, &hasNoData);
                if (hasNoData)
                    b["noData"] = noDataJson(noData);
            }

            bands.push_back(b);
        }
        else
        {
            LOGV << "Failed to get band " << (i + 1);
        }
    }
    return bands;
}

// Size, geotransform, projection, WGS84 footprint and bands
void describeGeoRaster(GDALDatasetH hDataset, const fs::path &path, ProbeResult &result)
{
    int width = GDALGetRasterXSize(hDataset);
    int height = GDALGetRasterYSize(hDataset);

    LOGV << "Raster dimensions - Width: " << width << ", Height: " << height;

    result.properties["width"] = width;
    result.properties["height"] = height;

    double geotransform[6];
    CPLErr geoTransformResult = GDALGetGeoTransform(hDataset, geotransform);
    LOGV << "GDALGetGeoTransform result: " << (geoTransformResult == CE_None ? "Success" : "Failed");

    if (geoTransformResult == CE_None)
    {
        LOGV << "Geotransform values: ["
             << geotransform[0] << ", " << geotransform[1] << ", " << geotransform[2] << ", "
             << geotransform[3] << ", " << geotransform[4] << ", " << geotransform[5] << "]";

        result.properties["geotransform"] = json::array();
        for (int i = 0; i < 6; i++)
            result.properties["geotransform"].push_back(geotransform[i]);

        const char *projectionRef = GDALGetProjectionRef(hDataset);
        // Pixels to the CRS and back; a geotransform that cannot be inverted (a pixel of size 0)
        // places no point of the CRS in the raster
        double inverse[6];
        const bool invertible = GDALInvGeoTransform(geotransform, inverse) != FALSE;
        const GridBox pixels{0.0, 0.0, static_cast<double>(width), static_cast<double>(height),
                             affineMapping(geotransform),
                             invertible ? affineMapping(inverse) : [](double &, double &) { return false; }};
        if (projectionRef != nullptr && projectionRef[0] != '\0')
            addFootprint(result, projectionRef, pixels, path);
        else
            LOGD << "Projection is empty";
    }
    else if (const std::string gcpWkt = gcpProjection(hDataset); !gcpWkt.empty())
    {
        // Georeferenced by its GCPs: the footprint through the transform gdalwarp builds from them
        LOGV << "No geotransform: " << GDALGetGCPCount(hDataset) << " GCPs";
        result.properties["gcps"] = GDALGetGCPCount(hDataset);
        const std::unique_ptr<void, decltype(&GDALDestroyGenImgProjTransformer)> gcpTransform(
            GDALCreateGenImgProjTransformer2(hDataset, nullptr, nullptr), &GDALDestroyGenImgProjTransformer);
        if (!gcpTransform)
            throw GDALException("Cannot build the transform of the GCPs of " + io::toUtf8(path) + ": " +
                                CPLGetLastErrorMsg());
        const auto applyGcps = [transform = gcpTransform.get()](int toPixels) {
            return [transform, toPixels](double &x, double &y) {
                double z = 0;
                int ok = FALSE;
                return GDALGenImgProjTransform(transform, toPixels, 1, &x, &y, &z, &ok) && ok;
            };
        };
        const GridBox pixels{0.0, 0.0, static_cast<double>(width), static_cast<double>(height), applyGcps(FALSE),
                             applyGcps(TRUE)};
        addFootprint(result, gcpWkt, pixels, path);
    }
    else
    {
        LOGV << "No geotransform found in dataset";
    }

    result.properties["bands"] = describeBands(hDataset);
    // A mask of its own (internal or external), neither its alpha band nor its nodata
    result.properties["hasMask"] = GDALGetRasterCount(hDataset) > 0 &&
                                   GDALGetMaskFlags(GDALGetRasterBand(hDataset, 1)) == GMF_PER_DATASET;
}

ProbeResult probeRaster(const fs::path &path)
{
    const std::string utf8 = io::toUtf8(path);
    ProbeResult result;
    {
        // Owned: the SRS checks throw while the dataset is open
        const auto dataset = openUserRaster(utf8);
        if (!dataset)
            throw cannotOpen(path);

        GDALDatasetH hDataset = datasetHandle(dataset);
        // A projection, or GCPs with theirs, make a GeoRaster
        const char *projectionRef = GDALGetProjectionRef(hDataset);
        if ((projectionRef == nullptr || projectionRef[0] == '\0') && gcpProjection(hDataset).empty())
        {
            result.type = "Raster";
            return result;
        }

        result.type = "GeoRaster";
        describeGeoRaster(hDataset, path, result);
    }
    result.isCog = isOptimizedCog(utf8);
    return result;
}

// ---- vectors

// The name, geometry type and feature count of a layer (the layer index names an unnamed one)
json layerSummary(OGRLayerH hLayer, int i)
{
    auto layerJson = json::object();
    const char *layerName = OGR_L_GetName(hLayer);
    layerJson["name"] = layerName ? layerName : ("layer_" + std::to_string(i));
    layerJson["geometryType"] = OGRGeometryTypeToName(OGR_L_GetGeomType(hLayer));
    // A driver without a fast count (GPX) answers -1: count the features then
    GIntBig count = OGR_L_GetFeatureCount(hLayer, FALSE);
    if (count < 0)
        count = OGR_L_GetFeatureCount(hLayer, TRUE);
    layerJson["featureCount"] = static_cast<int64_t>(count);
    return layerJson;
}

// The `vector` property of an entry: the driver, the layers and, for a CAD drawing, its own members
// (cadJson; null for any other vector)
json vectorProperty(GDALDatasetH hDS, json layers, const json &cadJson)
{
    json vector = {
        {"driver", GDALGetDriverShortName(GDALGetDatasetDriver(hDS))},
        {"layers", std::move(layers)}};
    if (!cadJson.is_null()) vector.update(cadJson);
    return vector;
}

// The `vector` property of a CAD drawing with no footprint (local, or with a coordinate system GDAL
// cannot use): its layers are listed without an extent in WGS84
json describeCadWithoutFootprint(GDALDatasetH hDS, const json &cadJson)
{
    auto layers = json::array();
    for (int i = 0; i < GDALDatasetGetLayerCount(hDS); i++)
    {
        OGRLayerH hLayer = GDALDatasetGetLayer(hDS, i);
        if (hLayer == nullptr) continue;
        layers.push_back(layerSummary(hLayer, i));
    }
    return vectorProperty(hDS, std::move(layers), cadJson);
}

// A local CAD drawing (no CRS) has no footprint: nothing to place on a map. Its extent stays in
// drawing coordinates.
json describeLocalCad(GDALDatasetH hDS, const cad::CadCrs &crs, const json &cadJson)
{
    json vector = describeCadWithoutFootprint(hDS, cadJson);
    if (crs.hasExtent)
        vector["localExtent"] = {crs.extent.MinX, crs.extent.MinY, crs.extent.MaxX, crs.extent.MaxY};
    return vector;
}

// The extent of a layer in WGS84 (longitude/latitude degrees), or nothing when the layer has no
// footprint that can be trusted as such (FR-SHR-03, D-050): a layer without an SRS whose extent is not
// a WGS84 envelope (projected metres without a crs member), an SRS that cannot be reprojected to WGS84
// (no transformation, or a failing one), a result outside the WGS84 range. The layer's own SRS (or the
// one of its CAD drawing) decides whether the corners need a reprojection; wgs84 is made on first use.
std::optional<OGREnvelope> layerEnvelopeWgs84(OGRLayerH hLayer, int i, const OGREnvelope &env,
                                              OGRSpatialReferenceH fallbackSrs, SrsPtr &wgs84)
{
    const auto asWgs84 = [](const OGREnvelope &e) -> std::optional<OGREnvelope>
    {
        if (!isWgs84Envelope(e.MinX, e.MinY, e.MaxX, e.MaxY)) return std::nullopt;
        return e;
    };

    OGRSpatialReferenceH hSrs = OGR_L_GetSpatialRef(hLayer);
    if (hSrs == nullptr) hSrs = fallbackSrs; // CAD layers carry no SRS

    if (hSrs == nullptr)
    {
        // Without an SRS the extent is WGS84 only when it can be (a GeoJSON without a crs member is
        // WGS84 by its specification, but GDAL gives it its SRS: this is for the other drivers)
        const auto direct = asWgs84(env);
        if (!direct)
        {
            LOGD << "Vector parse: layer " << i << " has no SRS and its extent is not a WGS84 one: no footprint";
        }
        else
        {
            LOGD << "Vector parse: layer " << i << " has no SRS, its extent fits WGS84";
        }
        return direct;
    }

    // Check if reprojection is needed (skip if already WGS84): the extent still has to be one, an
    // SRS that says WGS84 does not make the coordinates degrees
    const char *authCode = OSRGetAuthorityCode(hSrs, nullptr);
    const char *authName = OSRGetAuthorityName(hSrs, nullptr);
    bool isWgs84 = (authName && authCode &&
                    std::string(authName) == "EPSG" &&
                    std::string(authCode) == "4326");
    if (isWgs84)
    {
        const auto direct = asWgs84(env);
        if (!direct)
        {
            LOGD << "Vector parse: layer " << i << " says EPSG:4326 but its extent is not a WGS84 one: no footprint";
        }
        return direct;
    }

    if (!wgs84)
    {
        wgs84 = srsFromEpsg(4326);
        if (!wgs84)
        {
            LOGD << "Vector parse: failed to import EPSG:4326";
            return std::nullopt;
        }
    }

    const auto toWgs84 =
        CoordsTransformer::tryCreate(*OGRSpatialReference::FromHandle(hSrs), srsOf(wgs84));
    if (!toWgs84)
    {
        LOGD << "Vector parse: layer " << i << " cannot be reprojected to WGS84: no footprint";
        return std::nullopt;
    }

    // Transform all 4 corners (a single rectangle in src
    // CRS can become a curved quadrilateral in WGS84).
    double xs[4] = {env.MinX, env.MaxX, env.MaxX, env.MinX};
    double ys[4] = {env.MinY, env.MinY, env.MaxY, env.MaxY};
    if (!toWgs84->tryTransform(4, xs, ys))
    {
        LOGD << "Vector parse: layer " << i << " transform failed: no footprint";
        return std::nullopt;
    }

    OGREnvelope envWgs84;
    envWgs84.MinX = std::min({xs[0], xs[1], xs[2], xs[3]});
    envWgs84.MaxX = std::max({xs[0], xs[1], xs[2], xs[3]});
    envWgs84.MinY = std::min({ys[0], ys[1], ys[2], ys[3]});
    envWgs84.MaxY = std::max({ys[0], ys[1], ys[2], ys[3]});
    // The corners of an extent around a pole leave the pole out: the polar cap instead
    if (const auto cap = polarEnvelope(GridBox{env.MinX, env.MinY, env.MaxX, env.MaxY, {}, {}},
                                       *OGRSpatialReference::FromHandle(hSrs), srsOf(wgs84)))
    {
        LOGD << "Vector parse: layer " << i << " holds a pole";
        envWgs84.MinX = cap->minLon;
        envWgs84.MaxX = cap->maxLon;
        envWgs84.MinY = cap->minLat;
        envWgs84.MaxY = cap->maxLat;
    }
    const auto result = asWgs84(envWgs84);
    if (!result)
    {
        LOGD << "Vector parse: layer " << i << " reprojects outside the WGS84 range: no footprint";
    }
    return result;
}

// The layers of the dataset, and the envelope of them all in WGS84 (when any has an extent)
struct VectorLayers
{
    json layers = json::array();
    OGREnvelope totalEnv;
    bool haveEnv = false;
};

VectorLayers describeLayers(GDALDatasetH hDS, OGRSpatialReferenceH fallbackSrs)
{
    VectorLayers out;
    // Lazy WGS84 SRS - only allocate when needed (first layer with SRS).
    SrsPtr wgs84;
    // Convex envelope in WGS84 across all layers.
    out.totalEnv.MinX = out.totalEnv.MinY =  std::numeric_limits<double>::max();
    out.totalEnv.MaxX = out.totalEnv.MaxY = -std::numeric_limits<double>::max();

    const int layerCount = GDALDatasetGetLayerCount(hDS);
    for (int i = 0; i < layerCount; i++)
    {
        OGRLayerH hLayer = GDALDatasetGetLayer(hDS, i);
        if (hLayer == nullptr) continue;

        OGREnvelope env;
        if (OGR_L_GetExtent(hLayer, &env, TRUE) != OGRERR_NONE)
        {
            LOGD << "Vector parse: layer " << i << " has no extent";
            continue;
        }

        const auto layerEnv = layerEnvelopeWgs84(hLayer, i, env, fallbackSrs, wgs84);

        // Per-layer metadata: a layer without a WGS84 envelope is listed without an extent and stays out
        // of the total
        auto layerJson = layerSummary(hLayer, i);
        if (!layerEnv)
        {
            out.layers.push_back(layerJson);
            continue;
        }
        const OGREnvelope &envWgs84 = *layerEnv;
        layerJson["extent"] = {envWgs84.MinX, envWgs84.MinY, envWgs84.MaxX, envWgs84.MaxY};
        out.layers.push_back(layerJson);

        // Accumulate global envelope
        if (!out.haveEnv)
        {
            out.totalEnv = envWgs84;
            out.haveEnv = true;
        }
        else
        {
            out.totalEnv.MinX = std::min(out.totalEnv.MinX, envWgs84.MinX);
            out.totalEnv.MinY = std::min(out.totalEnv.MinY, envWgs84.MinY);
            out.totalEnv.MaxX = std::max(out.totalEnv.MaxX, envWgs84.MaxX);
            out.totalEnv.MaxY = std::max(out.totalEnv.MaxY, envWgs84.MaxY);
        }
    }
    return out;
}

bool sameFile(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    return fs::equivalent(a, b, ec);
}

// The coordinate system of a CAD drawing. The .prj that counts is the one the sender decided on
// when it says so (ProbeParams): every other .prj found next to the drawing is ignored here, as
// the sender ignores it in its own thread, which this one cannot see.
cad::CadCrs resolveDrawingCrs(const ProbeParams &params, const fs::path &source, GDALDatasetH hDS,
                              const cad::DxfInfo &info)
{
    if (!params.sidecarDecided)
        return cad::resolveCadCrs(source, hDS, info);

    std::vector<fs::path> ignored;
    for (;;)
    {
        const cad::IgnoredSidecarScope scope(ignored);
        const auto found = cad::findPrjSidecar(source);
        if (!found || (!params.sidecar.empty() && sameFile(*found, params.sidecar)))
            break;
        ignored.push_back(*found);
    }
    const cad::IgnoredSidecarScope scope(ignored);
    return cad::resolveCadCrs(source, hDS, info);
}

ProbeResult probeVector(const fs::path &path, const ProbeParams &params)
{
    // The drawing the user named; `path` is what GDAL reads (a DXF made from a DWG)
    const fs::path &source = params.source.empty() ? path : params.source;

    ProbeResult result;
    result.type = "Vector";

    const auto dataset = openUserVector(io::toUtf8(path));
    if (!dataset)
        throw cannotOpen(path);
    GDALDatasetH hDS = datasetHandle(dataset);
    SrsPtr cadSrs;

    json cadJson;
    if (cad::isCadFile(source))
    {
        const auto info = cad::readDxfInfo(path);
        const auto crs = resolveDrawingCrs(params, source, hDS, info);
        cadJson = {{"crs", {{"source", crs.source}, {"label", crs.label}}},
                   {"units", cad::insUnitsName(info.insUnits)},
                   {"is3d", crs.is3d()}};
        if (crs.georeferenced && crs.metresPerUnit > 0) cadJson["crs"]["metresPerUnit"] = crs.metresPerUnit;
        if (params.converted) cadJson["converter"] = "dwg2dxf";
        result.properties["georeferenced"] = crs.georeferenced;

        if (!crs.georeferenced)
        {
            result.properties["vector"] = describeLocalCad(hDS, crs, cadJson);
            return result;
        }

        if (!crs.srs.empty())
        {
            cadSrs = srsFromUserInput(crs.srs.c_str());
            if (!cadSrs)
            {
                // The drawing says it is georeferenced but GDAL cannot use its coordinate
                // system: the entry keeps that and what it knows of the drawing, and says why it
                // has no footprint
                result.properties["vector"] = describeCadWithoutFootprint(hDS, cadJson);
                result.warning = "vector parse failed: Invalid CAD coordinate system " + crs.label;
                return result;
            }
        }
    }

    const VectorLayers described = describeLayers(hDS, cadSrs.get());
    const OGREnvelope &totalEnv = described.totalEnv;

    result.properties["vector"] = vectorProperty(hDS, described.layers, cadJson);

    if (described.haveEnv)
    {
        // A closed ring of five points, counter-clockwise
        result.polygonGeom.addPoint(totalEnv.MinX, totalEnv.MinY, 0.0);
        result.polygonGeom.addPoint(totalEnv.MaxX, totalEnv.MinY, 0.0);
        result.polygonGeom.addPoint(totalEnv.MaxX, totalEnv.MaxY, 0.0);
        result.polygonGeom.addPoint(totalEnv.MinX, totalEnv.MaxY, 0.0);
        result.polygonGeom.addPoint(totalEnv.MinX, totalEnv.MinY, 0.0);

        result.pointGeom.addPoint((totalEnv.MinX + totalEnv.MaxX) / 2.0,
                                  (totalEnv.MinY + totalEnv.MaxY) / 2.0,
                                  0.0);
    }
    return result;
}

}  // namespace

ProbeResult probe(const fs::path &path, const ProbeParams &params)
{
    return params.kind == ProbeKind::Vector ? probeVector(path, params) : probeRaster(path);
}

void applyProbe(const ProbeResult &result, Entry &entry)
{
    for (const auto &[key, value] : result.properties.items())
        entry.properties[key] = value;
    if (!result.wkt.empty())
        entry.properties["projection"] = result.wkt;
    for (const auto &p : result.pointGeom.points)
        entry.point_geom.addPoint(p.x, p.y, p.z);
    for (const auto &p : result.polygonGeom.points)
        entry.polygon_geom.addPoint(p.x, p.y, p.z);
    if (!result.warning.empty())
        setEntryWarning(entry, result.warning);
}

std::vector<RasterShape> readRasterShapes(const std::vector<fs::path> &rasters, bool xmp) {
    std::vector<RasterShape> shapes;
    shapes.reserve(rasters.size());
    for (const fs::path &file : rasters) {
        RasterShape shape;
        try {
            const auto ds = openInputRaster(io::toUtf8(file));
            if (!ds)
                throw GDALException("Cannot open " + io::toUtf8(file));
            GDALDatasetH h = datasetHandle(ds);
            shape.width = GDALGetRasterXSize(h);
            shape.height = GDALGetRasterYSize(h);
            shape.bands = GDALGetRasterCount(h);
            if (shape.bands < 1)
                throw GDALException(io::toUtf8(file) + " has no band");
            shape.type = GDALGetDataTypeName(GDALGetRasterDataType(GDALGetRasterBand(h, 1)));
            std::array<double, 6> gt{};
            if (GDALGetGeoTransform(h, gt.data()) == CE_None)
                shape.geoTransform = gt;
            const char *wkt = GDALGetProjectionRef(h);
            shape.wkt = wkt != nullptr ? wkt : "";
            for (int b = 1; b <= shape.bands; ++b) {
                const char *description = GDALGetDescription(GDALGetRasterBand(h, b));
                shape.descriptions.emplace_back(description != nullptr ? description : "");
            }
            if (xmp) {
                CSLConstList packet = GDALGetMetadata(h, "xml:XMP");
                if (packet != nullptr && packet[0] != nullptr)
                    shape.xmp = packet[0];
            }
        } catch (const GDALException &e) {
            shape = RasterShape{};
            shape.error = e.what();
        }
        shapes.push_back(std::move(shape));
    }
    return shapes;
}

}  // namespace raster
}  // namespace ddb

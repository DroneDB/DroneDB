/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Where the pixels of a raster are on the earth: the placement of its pixels in its CRS (a
// geotransform or ground control points) and the footprint they make in WGS 84.

#include "raster_footprint.h"

#include <array>
#include <memory>

#include "coordstransformer.h"
#include "exceptions.h"
#include "gdal_alg.h"
#include "gdal_raii.h"
#include "geo.h"
#include "logger.h"
#include "mio.h"
#include "polar_footprint.h"

namespace ddb::raster
{
    namespace
    {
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

        // A mapping of the grid of the pixels through a transformer of ground control points (toPixels:
        // the other way), which the mapping keeps alive
        GridMapping gcpMapping(const std::shared_ptr<void> &transform, int toPixels)
        {
            return [transform, toPixels](double &x, double &y) {
                double z = 0;
                int ok = FALSE;
                return GDALGenImgProjTransform(transform.get(), toPixels, 1, &x, &y, &z, &ok) && ok;
            };
        }
    } // namespace

    PixelPlacement placementOf(GDALDatasetH dataset, const fs::path &path)
    {
        PixelPlacement placement;
        const int width = GDALGetRasterXSize(dataset);
        const int height = GDALGetRasterYSize(dataset);

        double geotransform[6];
        if (GDALGetGeoTransform(dataset, geotransform) == CE_None)
        {
            placement.kind = Georeference::GeoTransform;
            placement.geoTransform = std::array<double, 6>{geotransform[0], geotransform[1], geotransform[2],
                                                           geotransform[3], geotransform[4], geotransform[5]};
            const char *projectionRef = GDALGetProjectionRef(dataset);
            if (projectionRef != nullptr)
                placement.wkt = projectionRef;
            // Pixels to the CRS and back; a geotransform that cannot be inverted (a pixel of size 0)
            // places no point of the CRS in the raster
            double inverse[6];
            const bool invertible = GDALInvGeoTransform(geotransform, inverse) != FALSE;
            placement.pixels = GridBox{0.0, 0.0, static_cast<double>(width), static_cast<double>(height),
                                       affineMapping(geotransform),
                                       invertible ? affineMapping(inverse) : [](double &, double &) { return false; }};
        }
        else if (GDALGetGCPCount(dataset) > 0)
        {
            // Georeferenced by its GCPs: the pixels through the transform gdalwarp builds from them
            placement.kind = Georeference::Gcps;
            placement.gcpCount = GDALGetGCPCount(dataset);
            placement.wkt = gcpProjection(dataset);
            const std::shared_ptr<void> transform(GDALCreateGenImgProjTransformer2(dataset, nullptr, nullptr),
                                                  GDALDestroyGenImgProjTransformer);
            if (!transform)
                throw GDALException("Cannot build the transform of the GCPs of " + io::toUtf8(path) + ": " +
                                    CPLGetLastErrorMsg());
            placement.pixels = GridBox{0.0, 0.0, static_cast<double>(width), static_cast<double>(height),
                                       gcpMapping(transform, FALSE), gcpMapping(transform, TRUE)};
        }
        return placement;
    }

    // The corners are mapped to the CRS (pixels.toCrs), then to WGS 84; the center the same way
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

    std::string gcpProjection(GDALDatasetH hDataset)
    {
        double geotransform[6];
        if (GDALGetGeoTransform(hDataset, geotransform) == CE_None || GDALGetGCPCount(hDataset) == 0)
            return {};
        const char *wkt = GDALGetGCPProjection(hDataset);
        return wkt != nullptr ? std::string(wkt) : std::string();
    }
} // namespace ddb::raster

/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "raster_crs.h"

#include <unordered_map>

#include "cancellation.h"
#include "database.h"
#include "dbops.h"
#include "exceptions.h"
#include "gdal_raii.h"
#include "mio.h"
#include "raster_helper.h"

namespace ddb::raster
{
    namespace
    {
        using crsutil::CrsKind;

        // The longest text of a user that a message repeats
        constexpr size_t kMaxQuotedText = 80;

        std::string quoted(const std::string &text)
        {
            return text.size() <= kMaxQuotedText ? text : text.substr(0, kMaxQuotedText) + "...";
        }

        std::optional<std::string> nameOf(const OGRSpatialReference &srs)
        {
            const char *name = srs.GetName();
            return name != nullptr && name[0] != '\0' ? std::optional<std::string>(name) : std::nullopt;
        }

        // The warning entries of the preview of a file
        json warning(const char *code, const std::string &message)
        {
            return {{"code", code}, {"message", message}};
        }

        const char *const kNoGeoreference =
            "The file has no georeference (no geotransform, no ground control points and no world file), so a "
            "coordinate system cannot place it.";

        // The files of the request, probed under the requested CRS (none: only what they state)
        std::vector<CrsProbeFile> probeFiles(const std::vector<PreviewFile> &files, const RequestedCrs *requested)
        {
            std::vector<fs::path> rasters;
            for (const PreviewFile &file : files)
                rasters.push_back(file.file);
            const std::vector<std::string> crs = requested != nullptr ? std::vector<std::string>{requested->wkt2}
                                                                      : std::vector<std::string>{};
            return crsProbeOf(rasters, crs);
        }

        // The JSON of one file of the preview
        json previewOf(const PreviewFile &entry, const CrsProbeFile &probed, const RequestedCrs *requested)
        {
            json file = {{"path", entry.path},
                         {"current", toJson(describeCrsText(probed.wkt))},
                         {"placeable", false},
                         {"reason", nullptr},
                         {"footprint", nullptr},
                         {"center", nullptr},
                         {"warnings", json::array()}};

            if (!probed.error.empty())
            {
                file["current"] = toJson(CrsInfo());
                file["reason"] = probed.error;
                return file;
            }
            if (probed.georef == Georeference::None)
            {
                file["reason"] = kNoGeoreference;
                return file;
            }
            if (requested == nullptr)
            {
                file["placeable"] = true;
                return file;
            }

            const CrsPlacement &placement = probed.at.front();
            if (!placement.placeable)
            {
                file["reason"] = "The corners of the file do not transform to positions on the earth in " +
                                 requested->info.name.value_or("the coordinate system") +
                                 ". Check that this coordinate system is the one of the coordinates of the file.";
                return file;
            }

            file["placeable"] = true;
            json ring = json::array();
            for (const auto &position : placement.footprint)
                ring.push_back(json::array({position[0], position[1]}));
            file["footprint"] = std::move(ring);
            file["center"] = json::array({placement.center[0], placement.center[1]});

            json &warnings = file["warnings"];
            // The center, in the area where the coordinate system is used (a CRS without one: no warning)
            if (const auto area = crsutil::areaOfUse(requested->srs);
                area && !crsutil::contains(*area, placement.center[0], placement.center[1], 0.0))
                warnings.push_back(warning("outside-area-of-use", "The center of the raster is outside the area where " +
                                                                      requested->info.name.value_or("this coordinate system") +
                                                                      " is used. Check that it is the right coordinate system."));

            OGRSpatialReference current;
            const bool statesCrs = !probed.wkt.empty() && current.importFromWkt(probed.wkt.c_str()) == OGRERR_NONE;
            if (statesCrs && current.IsCompound() && !requested->srs.IsCompound())
                warnings.push_back(warning("vertical-dropped",
                                           "The coordinate system of the file has a vertical part (heights), which the "
                                           "new one has not: the vertical part is removed."));
            if (probed.isCog && !(statesCrs && crsutil::isSame(current, requested->srs)))
                warnings.push_back(warning("cog-layout-lost",
                                           "The file is a Cloud Optimized GeoTIFF: after the change it is no longer one "
                                           "(its pixels do not change). The Hub builds its own copy for display."));
            return file;
        }
    } // namespace

    const std::vector<EntryType> &rasterCrsEntryTypes()
    {
        static const std::vector<EntryType> types = {EntryType::GeoRaster, EntryType::Image, EntryType::Panorama};
        return types;
    }

    json toJson(const CrsInfo &info)
    {
        return {{"kind", crsutil::toString(info.kind)},
                {"name", info.name ? json(*info.name) : json(nullptr)},
                {"epsg", info.epsg ? json(*info.epsg) : json(nullptr)}};
    }

    CrsInfo describeCrs(const OGRSpatialReference &srs)
    {
        CrsInfo info;
        info.kind = crsutil::kindOf(srs);
        info.name = nameOf(srs);
        info.epsg = crsutil::epsgOf(srs);
        // A compound CRS has no code of its own: a match of its horizontal part would lose its vertical one
        if (!info.epsg && crsutil::isUsable(info.kind) && !srs.IsCompound())
            info.epsg = crsutil::identifyEpsg(srs);
        return info;
    }

    CrsInfo describeCrsText(const std::string &wkt)
    {
        OGRSpatialReference srs;
        if (wkt.empty() || srs.importFromWkt(wkt.c_str()) != OGRERR_NONE)
            return CrsInfo();
        return describeCrs(srs);
    }

    RequestedCrs requireRasterCrs(const std::string &text)
    {
        RequestedCrs requested;
        if (text.empty() || setSrsFromUserInput(requested.srs, text.c_str()) != OGRERR_NONE)
            throw InvalidArgsException("\"" + quoted(text) +
                                       "\" is not a coordinate system: write an EPSG code (EPSG:2193), WKT or a PROJ string.");

        const OGRSpatialReference &srs = requested.srs;
        // (a compound CRS with a vertical part is a vertical one for GDAL too)
        if (srs.IsVertical() && !srs.IsCompound())
            throw InvalidArgsException("A vertical coordinate system alone has no position on the earth: use a projected "
                                       "or a geographic one (with a vertical part, if needed).");
        const CrsKind kind = crsutil::kindOf(srs);
        if (kind == CrsKind::Local)
            throw InvalidArgsException("A local coordinate system has no position on the earth: use a projected or a "
                                       "geographic one.");
        if (kind == CrsKind::Geocentric)
            throw InvalidArgsException("A geocentric coordinate system cannot place a map: use a projected or a "
                                       "geographic one.");

        requested.info = describeCrs(srs);
        requested.wkt2 = crsutil::toWkt2(srs);
        return requested;
    }

    std::vector<PreviewFile> rasterCrsFiles(Database *db, const std::vector<std::string> &paths)
    {
        EntryQuery query;
        query.types = rasterCrsEntryTypes();
        query.withDetails = false;
        const std::vector<Entry> entries = listEntries(db, query);

        std::unordered_map<std::string, const Entry *> byPath;
        for (const Entry &entry : entries)
            byPath.emplace(entry.path, &entry);

        const fs::path root = db->rootDirectory();
        std::vector<PreviewFile> files;
        for (const std::string &path : paths)
        {
            if (!byPath.contains(path))
                throw EntryNotFoundException(path + " is not a raster of the index.");
            files.push_back({path, root / io::fromUtf8(path)});
        }
        return files;
    }

    json previewRasterCrs(Database *db, const std::vector<std::string> &paths, const std::optional<RequestedCrs> &requested)
    {
        if (paths.empty())
        {
            if (!requested)
                throw InvalidArgsException("No rasters or coordinate system provided");
            return {{"requested", toJson(requested->info)}, {"files", json::array()}};
        }
        if (paths.size() > kMaxRasterCrsPaths)
            throw InvalidArgsException("At most " + std::to_string(kMaxRasterCrsPaths) + " rasters at once");

        cancel::throwIfCanceled();
        const std::vector<PreviewFile> files = rasterCrsFiles(db, paths);
        const std::vector<CrsProbeFile> probed = probeFiles(files, requested ? &*requested : nullptr);

        json items = json::array();
        for (size_t i = 0; i < files.size(); i++)
            items.push_back(previewOf(files[i], probed[i], requested ? &*requested : nullptr));
        return {{"requested", requested ? toJson(requested->info) : json(nullptr)}, {"files", std::move(items)}};
    }
} // namespace ddb::raster

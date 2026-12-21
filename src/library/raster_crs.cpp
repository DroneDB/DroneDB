/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "raster_crs.h"

#include <system_error>
#include <unordered_map>

#include "cancellation.h"
#include "database.h"
#include "dbops.h"
#include "exceptions.h"
#include "gdal_raii.h"
#include "mio.h"
#include "crs_set.h"
#include "hash.h"
#include "logger.h"
#include "raster_artefacts.h"
#include "raster_helper.h"
#include "randomutil.h"
#include "build_layout.h"

namespace ddb::raster
{
    namespace
    {
        using crsutil::CrsKind;
        using crsutil::CrsRefusal;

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
                file["reason"] = noGeoreferenceReason();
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
                file["reason"] = notPlaceableReason(requested->info);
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
            if (probed.cogLayout && !(statesCrs && crsutil::isSame(current, requested->srs)))
                warnings.push_back(warning("cog-layout-lost",
                                           "The file is a Cloud Optimized GeoTIFF: after the change it is no longer one "
                                           "(its pixels do not change). The Hub builds its own copy for display."));
            return file;
        }
    } // namespace

    const char *noGeoreferenceReason()
    {
        return "The file has no georeference (no geotransform, no ground control points and no world file), so a "
               "coordinate system cannot place it.";
    }

    std::string notPlaceableReason(const CrsInfo &requested)
    {
        return "The corners of the file do not transform to positions on the earth in " +
               requested.name.value_or("the coordinate system") +
               ". Check that this coordinate system is the one of the coordinates of the file.";
    }

    const char *notStorableReason()
    {
        return "This coordinate system cannot be stored in a GeoTIFF file: use another coordinate system, such as "
               "one with an EPSG code.";
    }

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
        switch (crsutil::readUserCrs(text, requested.srs))
        {
        case CrsRefusal::NotCrs:
            throw InvalidArgsException("\"" + quoted(text) +
                                       "\" is not a coordinate system: write an EPSG code (EPSG:2193), WKT or a PROJ string.");
        case CrsRefusal::VerticalOnly:
            throw InvalidArgsException("A vertical coordinate system alone has no position on the earth: use a projected "
                                       "or a geographic one (with a vertical part, if needed).");
        case CrsRefusal::Local:
            throw InvalidArgsException("A local coordinate system has no position on the earth: use a projected or a "
                                       "geographic one.");
        case CrsRefusal::Geocentric:
            throw InvalidArgsException("A geocentric coordinate system cannot place a map: use a projected or a "
                                       "geographic one.");
        case CrsRefusal::None:
            break;
        }

        const OGRSpatialReference &srs = requested.srs;
        if (!crsutil::writableAsGeoTiffKeys(srs))
            throw InvalidArgsException(notStorableReason());
        requested.info = describeCrs(srs);
        requested.wkt2 = crsutil::toWkt2(srs);
        return requested;
    }

    std::vector<PreviewFile> rasterCrsFilesIn(const Database *db, const std::vector<Entry> &entries,
                                              const std::vector<std::string> &paths)
    {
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

    std::vector<PreviewFile> rasterCrsFiles(Database *db, const std::vector<std::string> &paths)
    {
        EntryQuery query;
        query.types = rasterCrsEntryTypes();
        query.withDetails = false;
        return rasterCrsFilesIn(db, listEntries(db, query), paths);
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

    namespace
    {
        // A CRS as the C API gives it: kind, name, EPSG code and its WKT (null for no CRS)
        json crsJson(const std::string &wkt)
        {
            json crs = toJson(describeCrsText(wkt));
            crs["wkt"] = wkt.empty() ? json(nullptr) : json(wkt);
            return crs;
        }

        // What a file looked like when its copy started
        struct FileStamp
        {
            std::uintmax_t size = 0;
            fs::file_time_type modified;

            bool operator==(const FileStamp &) const = default;
        };

        std::optional<FileStamp> stampOf(const fs::path &file)
        {
            std::error_code error;
            const auto size = fs::file_size(file, error);
            if (error)
                return std::nullopt;
            const auto modified = fs::last_write_time(file, error);
            if (error)
                return std::nullopt;
            return FileStamp{size, modified};
        }

        // What `work` returns; a failure of the file system is told without the paths it names (the answer
        // goes to a user, and the paths are the server's)
        template <typename Work>
        auto withoutPaths(const char *what, Work &&work)
        {
            try
            {
                return work();
            }
            catch (const FSException &e)
            {
                LOGD << e.what();
                throw FSException(what, e.code());
            }
        }

        // The folder a stopped run left, whatever it holds (a link is removed, not followed)
        void removeStaleFolder(const fs::path &folder)
        {
            std::error_code error;
            fs::remove_all(folder, error);
            if (error)
                throw FSException("Cannot remove the folder a stopped run left", error);
        }
    } // namespace

    std::string crsStagingFolderName(const std::string &fileName)
    {
        return std::string(CrsStagingPrefix) + Hash::strSHA256(fileName).substr(0, StagingSuffixLength);
    }

    json setRasterCrs(const fs::path &file, const RequestedCrs &requested)
    {
        std::error_code error;
        if (!fs::is_regular_file(file, error))
            throw InvalidArgsException("The file does not exist.");
        requireGeoTiffPath(file);

        const fs::path absolute = fs::absolute(file);
        const fs::path folder = absolute.parent_path();
        const std::string stagingName = crsStagingFolderName(io::toUtf8(absolute.filename()));
        removeStaleFolder(folder / io::fromUtf8(stagingName));

        const std::optional<FileStamp> before = stampOf(absolute);
        if (!before)
            throw InvalidArgsException("The file does not exist.");

        cancel::throwIfCanceled();
        const io::ScopedTempDir staging = withoutPaths("Cannot create the folder of the copy of the file", [&] {
            return makeNamedPrivateFolder(folder, stagingName);
        });
        // The helper writes a file whose name nobody can guess, with the extension of the file
        const fs::path copy = staging.path() / io::fromUtf8(randomString(16) + io::toUtf8(absolute.extension()));

        const SetCrsResult result = setCrsOf(absolute, copy, requested.wkt2);
        if (result.changed)
        {
            std::error_code status;
            if (!fs::is_regular_file(fs::symlink_status(copy, status)) || status)
                throw FSException("The file with its new coordinate system was not written");
            // An upload that replaced the file while the copy was made is kept
            if (stampOf(absolute) != before)
                throw AppException("The file was replaced while its coordinate system was set, so it was left as it is. "
                                   "Set its coordinate system again.");
            cancel::throwIfCanceled();
            withoutPaths("Cannot replace the file with its copy", [&] { publishArtefact(copy, absolute); });
        }
        return {{"changed", result.changed}, {"previous", crsJson(result.previous)}, {"current", crsJson(result.current)}};
    }
} // namespace ddb::raster

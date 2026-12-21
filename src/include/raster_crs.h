/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_CRS_H
#define RASTER_CRS_H

#include <optional>
#include <string>
#include <vector>

#include "crs_support.h"
#include "entry_types.h"
#include "fs.h"
#include "json.h"

namespace ddb
{
    class Database;

    // The coordinate system of rasters: what a user may ask for, how a CRS is described to a host and what
    // a raster would look like under another CRS (the preview).
    namespace raster
    {
        // The most rasters one request of the preview (or of the suggestions) names
        constexpr size_t kMaxRasterCrsPaths = 100;

        // The entries a coordinate system can be set for: a raster the index knows as a georeferenced
        // one, as a plain image (a raster without a CRS is indexed as one), or as a panorama (a wide one)
        const std::vector<EntryType> &rasterCrsEntryTypes();

        // A CRS as a host sees it: {"kind", "name", "epsg"}
        struct CrsInfo
        {
            crsutil::CrsKind kind = crsutil::CrsKind::None;
            std::optional<std::string> name; // none for no CRS or a CRS without a name
            std::optional<int> epsg;         // none for a CRS that is not an EPSG one
        };

        json toJson(const CrsInfo &info);

        // The kind, the name and the EPSG code of a CRS (the EPSG CRS that PROJ finds equivalent counts
        // for a usable one). A compound CRS has the kind of its horizontal part.
        CrsInfo describeCrs(const OGRSpatialReference &srs);

        // describeCrs of the WKT of a file; kind none for "" and for a text GDAL cannot read
        CrsInfo describeCrsText(const std::string &wkt);

        // The coordinate system a user asks for, read and checked
        struct RequestedCrs
        {
            OGRSpatialReference srs;
            CrsInfo info;
            // WKT 2 (2019), the text the raster helper reads
            std::string wkt2;
        };

        // Reads the text as a CRS (an EPSG code, WKT, PROJ string, URN: what setSrsFromUserInput reads, and
        // no file or URL) and checks it puts a raster on the earth: its horizontal part is projected or
        // geographic. A local, geocentric or vertical CRS is refused.
        // @throws InvalidArgsException with the reason, for a user
        RequestedCrs requireRasterCrs(const std::string &text);

        // An entry of the index and its file
        struct PreviewFile
        {
            std::string path; // of the index
            fs::path file;    // on disk
        };

        // The files of the entries at `paths` (normalized entry paths), by one query of the index: the
        // path of each in order. A path that is no entry of rasterCrsEntryTypes() is not found.
        // @throws EntryNotFoundException naming the path
        std::vector<PreviewFile> rasterCrsFiles(Database *db, const std::vector<std::string> &paths);

        // What a raster of the index would be under the CRS `requested`, or only what it is now without
        // one: the JSON of DDBPreviewRasterCrs. With no paths and a CRS nothing is read. Writes nothing;
        // the rasters are read by one run of the raster helper, which reads no pixel.
        // @throws InvalidArgsException for no path without a CRS or more than kMaxRasterCrsPaths;
        // EntryNotFoundException for a path that is no raster of the index
        json previewRasterCrs(Database *db, const std::vector<std::string> &paths,
                              const std::optional<RequestedCrs> &requested);
    } // namespace raster
} // namespace ddb

#endif // RASTER_CRS_H

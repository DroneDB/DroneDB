/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_CRS_H
#define RASTER_CRS_H

#include <optional>
#include <string>
#include <vector>

#include "crs_support.h"
#include "entry.h"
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

        // The sentences for a user about a raster that a coordinate system cannot place: it has no
        // georeference, or its corners do not reach the earth under the CRS `requested`
        const char *noGeoreferenceReason();
        std::string notPlaceableReason(const CrsInfo &requested);

        // The sentence for a user about a CRS that the keys of a GeoTIFF cannot hold (writableAsGeoTiffKeys),
        // or that a written file does not state as it was asked for
        const char *notStorableReason();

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
        // geographic. A local, geocentric or vertical CRS is refused, and so is one that a GeoTIFF cannot
        // hold (crsutil::writableAsGeoTiffKeys): the CRS of a raster is set in a GeoTIFF.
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

        // rasterCrsFiles() on entries already read: the entries of rasterCrsEntryTypes() of the index
        // @throws EntryNotFoundException naming the path
        std::vector<PreviewFile> rasterCrsFilesIn(const Database *db, const std::vector<Entry> &entries,
                                                  const std::vector<std::string> &paths);

        // What a raster of the index would be under the CRS `requested`, or only what it is now without
        // one: the JSON of DDBPreviewRasterCrs. With no paths and a CRS nothing is read. Writes nothing;
        // the rasters are read by one run of the raster helper, which reads no pixel.
        // @throws InvalidArgsException for no path without a CRS or more than kMaxRasterCrsPaths;
        // EntryNotFoundException for a path that is no raster of the index
        json previewRasterCrs(Database *db, const std::vector<std::string> &paths,
                              const std::optional<RequestedCrs> &requested);

        // The coordinate systems that may be the one of each raster at `paths` (normalized entry paths),
        // when its own puts it nowhere on the earth (a local one, none): the JSON of DDBSuggestRasterCrs,
        // {"files": [{"path", "suggestions": [{"crs", "name", "epsg", "evidence": [...]}]}]}, in the order of
        // the paths. A raster with a usable CRS has none. The evidence is a name of the CRS left in the
        // bytes of the file ("file-trace"), the CRS of a file next to it ("companion") and rasters of the
        // same dataset that are near it in a CRS (within kMaxNeighbourKm of the center, "dataset"); a CRS
        // that does not place the raster on the earth, or whose area of use does not hold its center, is
        // left out; the same horizontal CRS from several sources is one suggestion. The index is read once
        // (the rasters of the paths and the other georeferenced ones of this dataset) and the raster helper
        // runs once, for the files at `paths` only: no other raster is opened.
        // @throws InvalidArgsException for no path or more than kMaxRasterCrsPaths;
        // EntryNotFoundException for a path that is no raster of the index
        json suggestRasterCrs(Database *db, const std::vector<std::string> &paths);

        // The farthest a raster of the dataset may be from a file for its CRS to be suggested for it
        constexpr double kMaxNeighbourKm = 10.0;

        // The name of the private folder the change of the CRS of the file called `fileName` is made in:
        // ".crs-stage-" and 16 letters and digits made from the name, the same for every run, so a run
        // finds (and removes) the folder a stopped run left
        std::string crsStagingFolderName(const std::string &fileName);

        // Sets the CRS of the GeoTIFF `file` (an existing file) to `requested`, in place of its CRS and
        // of its vertical part, and returns the JSON of DDBSetRasterCrs:
        // {"changed", "previous": {"kind", "name", "epsg", "wkt"}, "current": {...}} ("wkt" is null for no
        // CRS). The file is copied to a private folder of its own beside it (crsStagingFolderName), the
        // raster helper writes the CRS into the copy (setCrs) and the copy replaces the file with one rename,
        // when the file has the size and the modification time it had when the copy started (else the file is
        // left as it is and the call fails). A file that has the CRS already is not written: "changed" is
        // false. On a failure or a cancel the private folder is removed and the file is as it was.
        // @throws InvalidArgsException for a file that is not there or is no GeoTIFF, that has no georeference
        // or whose corners do not reach the earth in the CRS; CanceledException; AppException when the file
        // changed meanwhile; FSException; the failures of the raster helper
        json setRasterCrs(const fs::path &file, const RequestedCrs &requested);
    } // namespace raster
} // namespace ddb

#endif // RASTER_CRS_H

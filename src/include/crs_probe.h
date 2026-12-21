/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef CRS_PROBE_H
#define CRS_PROBE_H

#include <string>
#include <vector>

#include "fs.h"
#include "gdal_raii.h"
#include "raster_footprint.h"
#include "raster_protocol.h"

namespace ddb::raster
{
    // The names found in the bytes of a file that may be those of coordinate systems: the printable
    // ASCII runs of its first kMaxTraceBytes bytes are split at '|', and each part that is followed
    // by '|' is returned (trimmed, from kMinTraceLength to kMaxTraceLength characters, the first
    // kMaxTraces different ones, in the order of the file). A part may start with bytes of the file
    // that are not the name (the run of printable bytes it is in starts before it). A program that
    // writes new GeoTIFF keys
    // leaves the old text of the names where it was ("NZGD2000 / New Zealand Transverse Mercator
    // 2000|NZGD2000|").
    constexpr size_t kMaxTraceBytes = 65536;
    constexpr size_t kMinTraceLength = 4;
    constexpr size_t kMaxTraceLength = 200;
    constexpr size_t kMaxTraces = 256;
    std::vector<std::string> traceNamesIn(const std::string &bytes);

    // The coordinate system texts of the files next to a raster: `<name without extension>.prj` and
    // the SRS element of `<name>.aux.xml` (parsed as XML here, not opened by GDAL). A file that is not
    // there, has no such text or is longer than kMaxCompanionBytes is left out.
    constexpr size_t kMaxCompanionBytes = 65536;
    std::vector<CrsCompanion> companionsOf(const fs::path &raster);

    // Where the raster would be on the earth under the CRS `wkt` (not empty): placeable when the footprint
    // addFootprint makes of it has finite corners and center, with latitudes from -90 to 90. Not
    // placeable for a raster with no georeference, and when a corner does not transform.
    CrsPlacement placeUnder(const PixelPlacement &placement, const std::string &wkt, const fs::path &path);

    // While it is alive, GDAL reports the vertical part of the CRS of the GeoTIFFs this thread reads, those of
    // the keys of GeoTIFF 1.0 too, which it drops by default (GTIFF_REPORT_COMPD_CS): the CRS a file states,
    // as the operations that change it compare it. The probe of the index keeps GDAL's default.
    ScopedThreadConfigOption reportVerticalCrs();

    // Where each raster of params.inputs would be under each coordinate system of params.crs, what
    // the file states, and (when asked for) the traces in its bytes and its companions: the work of the
    // `crsProbe` operation. Opens a raster as a file of a user is opened and reads no pixel; a raster that
    // cannot be read is an error of its own. The footprints are made by addFootprint, the one that makes
    // the footprint of an entry. With params.candidates a raster that has a georeference and whose own CRS puts
    // it nowhere on the earth also gets the coordinate systems its traces and companions name (a trace: the
    // projected CRS of the PROJ database whose name ends it, crsutil::projectedCrsIn; a companion: a CRS that
    // places a raster, as a user writes one), the horizontal part of each, placed.
    // @throws InvalidArgsException for a coordinate system of params.crs that GDAL cannot read
    std::vector<CrsProbeFile> probeRasterCrs(const CrsProbeParams &params);
} // namespace ddb::raster

#endif // CRS_PROBE_H

/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef CRS_SET_H
#define CRS_SET_H

#include <string>

#include "fs.h"
#include "raster_protocol.h"

namespace ddb::raster
{
    // The `setCrs` operation of the raster helper: a copy of the GeoTIFF `path` at `out` that has the
    // coordinate system `params.crs` (WKT 2) and is the file `path` in everything else: the same bytes
    // but the ones of the GeoTIFF keys (and the directory they are in), written by GDAL in place, so
    // no pixel is decoded or encoded, no overview or mask is rebuilt and the file is copied once, in
    // blocks, whatever its size. A GeoTIFF with the layout of a Cloud Optimized one loses the layout.
    // The raster is read as a file of a user is: a world file next to it gives it a georeference,
    // which the copy then holds in its own tags; a file that is georeferenced by ground control points
    // alone keeps them and gets the CRS of the points. Nothing is written next to the file or
    // `out` but `out`: no PAM file.
    //
    // The file is left alone, with `changed` false and `out` not written, when it has the CRS
    // already (the same CRS, the vertical part included).
    // @throws InvalidArgsException, with a sentence for a user, for a file that is no GeoTIFF, has no
    // georeference or whose corners do not reach the earth in the CRS, and for a CRS that is not a
    // projected or geographic one; GDALException for a file that cannot be read or written;
    // FSException (no space) when the device is full
    SetCrsResult setRasterCrsFile(const fs::path &path, const fs::path &out, const SetCrsParams &params);

    // Throws InvalidArgsException unless the extension of `path` is one of a GeoTIFF (.tif, .tiff,
    // .cog): the files whose CRS can be set
    void requireGeoTiffPath(const fs::path &path);
} // namespace ddb::raster

#endif // CRS_SET_H

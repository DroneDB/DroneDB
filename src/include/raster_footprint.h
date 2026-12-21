/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_FOOTPRINT_H
#define RASTER_FOOTPRINT_H

#include <array>
#include <optional>
#include <string>

#include "fs.h"
#include "gdal_inc.h"
#include "polar_footprint.h"
#include "raster_protocol.h"

namespace ddb::raster
{
    // The pixels of an open raster [0, width] x [0, height] placed in a CRS
    struct PixelPlacement
    {
        Georeference kind = Georeference::None;
        // The CRS the file states for them, as GDAL reports it: of the raster for a geotransform, of the
        // ground control points for those; "" when the file states none
        std::string wkt;
        std::optional<std::array<double, 6>> geoTransform;
        int gcpCount = 0;
        // The pixels and the CRS both ways (the transform of the ground control points is the one
        // gdalwarp would build; the mappings own what they need)
        GridBox pixels;
    };

    // The placement of the pixels of the raster
    // @throws GDALException when the transform of its ground control points cannot be built
    PixelPlacement placementOf(GDALDatasetH dataset, const fs::path &path);

    // The CRS of the ground control points of a raster that is georeferenced by them alone (no
    // geotransform); "" when it has no such points or they state none
    std::string gcpProjection(GDALDatasetH dataset);

    // The WGS84 footprint (polygon) and center (point) of a raster whose pixels are placed in the CRS
    // `wkt` (not empty): the corners and the center of `pixels` transformed to WGS 84. The footprint is
    // the ring of the corners, or the polar cap of a raster that holds a pole (polarEnvelope), and is
    // left out when GDAL cannot transform the CRS. Sets result.wkt. The one place that makes the
    // footprint of an entry, and the footprint a raster would have in another CRS.
    // @throws GDALException when the CRS cannot be read or a corner cannot be transformed
    void addFootprint(ProbeResult &result, const std::string &wkt, const GridBox &pixels, const fs::path &path);
} // namespace ddb::raster

#endif // RASTER_FOOTPRINT_H

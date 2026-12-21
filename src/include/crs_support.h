/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef CRS_SUPPORT_H
#define CRS_SUPPORT_H

#include <optional>
#include <string>

#include "gdal_inc.h"

namespace ddb
{
    // What every place that judges a coordinate reference system needs: the kind of a CRS, its EPSG
    // code, its area of use and whether a position is within it. Point clouds (pointcloud_crs.h)
    // and rasters (raster_crs.h) share them, so that the two decide alike.
    namespace crsutil
    {
        // The kind of a CRS. A compound CRS has the kind of its horizontal part.
        enum class CrsKind
        {
            None,       // no CRS
            Local,      // an engineering (site) CRS, or a vertical CRS alone: no position on the earth
            Projected,
            Geographic, // longitude and latitude, 2-D or 3-D
            Geocentric  // earth-centred X, Y, Z
        };

        // "none", "local", "projected", "geographic", "geocentric"
        const char *toString(CrsKind kind);

        // The kind of a CRS that exists (never None)
        CrsKind kindOf(const OGRSpatialReference &srs);

        // Whether the CRS places data on the earth by its horizontal part: projected or geographic
        bool isUsable(CrsKind kind);

        // Whether two CRS are the same CRS (OGRSpatialReference::IsSame, the vertical part included),
        // whatever their names and the axis order of a geographic one, and the mapping of the axes of
        // the data
        bool isSame(const OGRSpatialReference &a, const OGRSpatialReference &b);

        // Whether `wkt` (the CRS a file states, "" for none) is a CRS that puts data on the earth by its
        // horizontal part: projected or geographic. False for none, for a text GDAL cannot read, for a local
        // CRS and for the others.
        bool isUsableWkt(const std::string &wkt);

        // Why a text of a user is no CRS that puts a raster on the earth
        enum class CrsRefusal
        {
            None,         // it is one: projected or geographic, or a compound CRS with such a horizontal part
            NotCrs,       // the text is empty or GDAL does not read it as a CRS (a file or a URL is not read)
            VerticalOnly, // a vertical CRS alone
            Local,        // an engineering (site) CRS
            Geocentric    // earth-centred X, Y, Z
        };

        // Reads `text` into `srs` as a user writes a CRS (an EPSG code, WKT, a PROJ string, a URN: what
        // setSrsFromUserInput reads) and says whether it puts a raster on the earth; `srs` is read only
        // when the answer is not NotCrs
        CrsRefusal readUserCrs(const std::string &text, OGRSpatialReference &srs);

        // The EPSG code of the CRS (the authority of `node`, the root of the CRS when it is null), when
        // it is an EPSG one
        std::optional<int> epsgOf(const OGRSpatialReference &srs, const char *node = nullptr);

        // The EPSG code of the EPSG CRS that PROJ finds equivalent to the CRS under another name
        // (proj_identify), when there is one
        std::optional<int> identifyEpsg(const OGRSpatialReference &srs);

        // Whether GDAL writes the CRS into the keys of a GeoTIFF. Its GeoTIFF writer writes a CRS that it
        // judges the keys cannot hold into a .aux.xml file next to the GeoTIFF instead, which libddb turns off,
        // so such a CRS would leave the file with none: a derived geographic CRS (a rotated pole), a projected
        // one of 3 axes, and one without an EPSG code that WKT 1 cannot write or writes as a PROJ string (a
        // method of PROJ that has no WKT 1 name, such as +proj=eqearth). The rule is the one of the writer of
        // GDAL; the CRS a written file states is what tells for sure.
        bool writableAsGeoTiffKeys(const OGRSpatialReference &srs);

        // The CRS as one line of WKT 2 (2019), the text the raster helper reads
        // @throws GDALException when GDAL cannot write it
        std::string toWkt2(const OGRSpatialReference &srs);

        // Whether a finite value is within [low, high]
        bool within(double value, double low, double high);

        // Whether lon is within [west, east] widened by margin (degrees), an area that may cross the
        // antimeridian (west > east)
        bool withinLongitudes(double lon, double west, double east, double margin);

        // A box of longitudes and latitudes in degrees, west > east when it crosses the antimeridian
        struct AreaOfUse
        {
            double west = 0, south = 0, east = 0, north = 0;
        };

        // The area of use the CRS states; nothing when it has none (-1000 is GDAL's value for a bound
        // that is not known)
        std::optional<AreaOfUse> areaOfUseOf(const OGRSpatialReference &srs);

        // The area of use of a projected or geographic CRS (of the horizontal part of a compound one):
        // its own, or, for a WKT1 text that names an EPSG code and has no area (WKT1 cannot hold one),
        // the one of that code. Nothing for a CRS without one.
        std::optional<AreaOfUse> areaOfUse(const OGRSpatialReference &srs);

        // Whether a position (degrees) is within the area, widened by margin degrees on every side:
        // the longitude by withinLongitudes (the antimeridian), the latitude by its bounds
        bool contains(const AreaOfUse &area, double lon, double lat, double margin);
    } // namespace crsutil
} // namespace ddb

#endif // CRS_SUPPORT_H

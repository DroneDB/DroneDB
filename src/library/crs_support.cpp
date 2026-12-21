/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "crs_support.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "exceptions.h"
#include "gdal_raii.h"

namespace ddb::crsutil
{
    const char *toString(CrsKind kind)
    {
        switch (kind)
        {
        case CrsKind::Local:
            return "local";
        case CrsKind::Projected:
            return "projected";
        case CrsKind::Geographic:
            return "geographic";
        case CrsKind::Geocentric:
            return "geocentric";
        case CrsKind::None:
            break;
        }
        return "none";
    }

    CrsKind kindOf(const OGRSpatialReference &srs)
    {
        if (srs.IsLocal())
            return CrsKind::Local;
        if (srs.IsGeocentric())
            return CrsKind::Geocentric;
        if (srs.IsProjected())
            return CrsKind::Projected;
        if (srs.IsGeographic())
            return CrsKind::Geographic;
        // A vertical CRS alone places nothing on the earth either
        return CrsKind::Local;
    }

    bool isUsable(CrsKind kind)
    {
        return kind == CrsKind::Projected || kind == CrsKind::Geographic;
    }

    bool isUsableWkt(const std::string &wkt)
    {
        OGRSpatialReference srs;
        return !wkt.empty() && srs.importFromWkt(wkt.c_str()) == OGRERR_NONE && isUsable(kindOf(srs));
    }

    CrsRefusal readUserCrs(const std::string &text, OGRSpatialReference &srs)
    {
        if (text.empty() || setSrsFromUserInput(srs, text.c_str()) != OGRERR_NONE)
            return CrsRefusal::NotCrs;
        // (a compound CRS with a vertical part is a vertical one for GDAL too)
        if (srs.IsVertical() && !srs.IsCompound())
            return CrsRefusal::VerticalOnly;
        switch (kindOf(srs))
        {
        case CrsKind::Local:
            return CrsRefusal::Local;
        case CrsKind::Geocentric:
            return CrsRefusal::Geocentric;
        default:
            return CrsRefusal::None;
        }
    }

    std::optional<int> epsgOf(const OGRSpatialReference &srs, const char *node)
    {
        const char *authority = srs.GetAuthorityName(node);
        const char *code = srs.GetAuthorityCode(node);
        if (authority == nullptr || code == nullptr || std::strcmp(authority, "EPSG") != 0)
            return std::nullopt;
        const int value = std::atoi(code);
        return value > 0 ? std::optional<int>(value) : std::nullopt;
    }

    namespace
    {
        const char *const kIsSameOptions[] = {"IGNORE_DATA_AXIS_TO_SRS_AXIS_MAPPING=YES",
                                              "CRITERION=EQUIVALENT_EXCEPT_AXIS_ORDER_GEOGCRS", nullptr};

        // The confidence PROJ gives a CRS that is equivalent to the one asked for under another name
        // (proj_identify): a UTM CRS built here is unnamed
        constexpr int kEquivalentConfidence = 70;
    } // namespace

    bool isSame(const OGRSpatialReference &a, const OGRSpatialReference &b)
    {
        return a.IsSame(&b, kIsSameOptions);
    }

    bool writableAsGeoTiffKeys(const OGRSpatialReference &srs)
    {
        // A projected or geographic CRS of EPSG is written as its code
        if ((srs.IsGeographic() || srs.IsProjected()) && !srs.IsCompound() && epsgOf(srs))
            return true;
        if (srs.IsDerivedGeographic() || (srs.IsProjected() && !srs.IsCompound() && srs.GetAxesCount() == 3))
            return false;
        // The keys are made from WKT 1, which a geographic CRS of 3 axes does not need
        CPLErrorStateBackuper quiet(CPLQuietErrorHandler);
        char *wkt = nullptr;
        const char *const wkt1[] = {"FORMAT=WKT1", nullptr};
        const OGRErr error = srs.exportToWkt(&wkt, srs.IsGeographic() ? nullptr : wkt1);
        const std::string text = takeGdalString(wkt);
        return error == OGRERR_NONE && !text.empty() && text.find("custom_proj4") == std::string::npos;
    }

    std::optional<int> identifyEpsg(const OGRSpatialReference &srs)
    {
        int count = 0;
        int *confidences = nullptr;
        OGRSpatialReferenceH *matches = srs.FindMatches(nullptr, &count, &confidences);
        std::optional<int> found;
        for (int i = 0; i < count && !found; i++)
            if (confidences[i] >= kEquivalentConfidence)
                found = epsgOf(*OGRSpatialReference::FromHandle(matches[i]));
        OSRFreeSRSArray(matches);
        CPLFree(confidences);
        return found;
    }

    std::string toWkt2(const OGRSpatialReference &srs)
    {
        char *wkt = nullptr;
        const char *const options[] = {"FORMAT=WKT2_2019", "MULTILINE=NO", nullptr};
        if (srs.exportToWkt(&wkt, options) != OGRERR_NONE)
        {
            CPLFree(wkt);
            throw GDALException("Cannot write a coordinate system as WKT");
        }
        return takeGdalString(wkt);
    }

    bool within(double value, double low, double high)
    {
        return std::isfinite(value) && value >= low && value <= high;
    }

    bool withinLongitudes(double lon, double west, double east, double margin)
    {
        if (!std::isfinite(lon))
            return false;
        const auto distanceEast = [](double from, double to) { return std::fmod(std::fmod(to - from, 360.0) + 360.0, 360.0); };
        const double width = west <= east ? east - west : 360.0 - (west - east);
        if (width + 2 * margin >= 360.0)
            return true;
        return distanceEast(west - margin, lon) <= width + 2 * margin;
    }

    std::optional<AreaOfUse> areaOfUseOf(const OGRSpatialReference &srs)
    {
        AreaOfUse area;
        const char *areaName = nullptr;
        // -1000 is GDAL's value for a bound that is not known
        if (srs.GetAreaOfUse(&area.west, &area.south, &area.east, &area.north, &areaName) && area.west >= -180.0 &&
            area.south >= -90.0)
            return area;
        return std::nullopt;
    }

    std::optional<AreaOfUse> areaOfUse(const OGRSpatialReference &crs)
    {
        // The vertical part has an area of its own, which the horizontal position does not depend on
        const OGRSpatialReference srs = crs.IsCompound() ? horizontalSrs(crs) : crs;
        if (const auto area = areaOfUseOf(srs))
            return area;
        auto code = epsgOf(srs);
        for (const char *node : {"PROJCS", "GEOGCS"})
            if (!code)
                code = epsgOf(srs, node);
        OGRSpatialReference registered;
        if (!code || registered.importFromEPSG(*code) != OGRERR_NONE)
            return std::nullopt;
        return areaOfUseOf(registered);
    }

    bool contains(const AreaOfUse &area, double lon, double lat, double margin)
    {
        return withinLongitudes(lon, area.west, area.east, margin) &&
               within(lat, area.south - margin, area.north + margin);
    }
} // namespace ddb::crsutil

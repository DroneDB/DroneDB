/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The setCrs operation of the raster helper (crs_set.h): the coordinate system of a GeoTIFF written in
// a copy of it, by GDAL, without a pixel read or written.

#include "crs_set.h"

#include <array>
#include <cerrno>
#include <cmath>
#include <optional>
#include <system_error>

#include "crs_probe.h"
#include "crs_support.h"
#include "exceptions.h"
#include "gdal_open_policy.h"
#include "gdal_raii.h"
#include "logger.h"
#include "mio.h"
#include "raster_crs.h"
#include "raster_footprint.h"

namespace ddb::raster
{
    namespace
    {
        constexpr const char *kCannotWrite = "The coordinate system of the file cannot be written.";

        // The placement of the pixels of the raster; a raster whose ground control points GDAL cannot
        // transform places nothing (a user's sentence: it is not a georeference)
        PixelPlacement placementOrRefuse(GDALDatasetH dataset, const fs::path &path)
        {
            try
            {
                return placementOf(dataset, path);
            }
            catch (const GDALException &)
            {
                throw InvalidArgsException("The ground control points of the file cannot place it, so a coordinate "
                                           "system cannot.");
            }
        }

        // The copy of the file, in blocks by the system (no read of the pixels, constant memory)
        void copyFile(const fs::path &from, const fs::path &to)
        {
            std::error_code ec;
            fs::copy_file(from, to, fs::copy_options::none, ec);
            if (ec)
                throw FSException("Cannot copy the file", ec);
        }

        // The permissions of the file `file` set to `perms`; a file system that has none is left as it is
        void restorePermissions(const fs::path &file, fs::perms perms)
        {
            std::error_code ec;
            fs::permissions(file, perms, fs::perm_options::replace, ec);
            if (ec)
            {
                LOGD << "Cannot set the permissions of the copy: " << ec.message();
            }
        }

        // Writes the CRS into the GeoTIFF `out`, the copy of the file whose placement is `source`: the
        // ground control points keep their places, a geotransform that came from a world file next to the
        // source (the copy has none) is written into the copy
        void writeCrs(const fs::path &out, const PixelPlacement &source, const OGRSpatialReference &requested)
        {
            auto copy = openUserRasterForUpdate(io::toUtf8(out));
            if (!copy)
                throw GDALException("The file cannot be opened to set its coordinate system.");
            GDALDatasetH handle = datasetHandle(copy);

            CPLErrorReset();
            if (source.kind == Georeference::Gcps)
            {
                const GDAL_GCP *gcps = GDALGetGCPs(handle);
                const int count = GDALGetGCPCount(handle);
                if (gcps == nullptr || count != source.gcpCount ||
                    GDALSetGCPs2(handle, count, gcps, OGRSpatialReference::ToHandle(const_cast<OGRSpatialReference *>(&requested))) !=
                        CE_None)
                    throw GDALException(kCannotWrite);
            }
            else
            {
                double inFile[6];
                if (GDALGetGeoTransform(handle, inFile) != CE_None && source.geoTransform)
                {
                    std::array<double, 6> geotransform = *source.geoTransform;
                    if (GDALSetGeoTransform(handle, geotransform.data()) != CE_None)
                        throw GDALException(kCannotWrite);
                }
                if (GDALSetSpatialRef(handle, OGRSpatialReference::ToHandle(const_cast<OGRSpatialReference *>(&requested))) !=
                    CE_None)
                    throw GDALException(kCannotWrite);
            }

            // The close writes the keys and the directory that hold them: a failure leaves a file that is not
            // whole
            const auto closed = closeOutput(std::move(copy));
            if (closed.failed)
            {
                if (closed.systemError == ENOSPC)
                    throw FSException("The file system is full", std::make_error_code(std::errc::no_space_on_device));
                throw GDALException(kCannotWrite);
            }
        }

        // Whether two geotransforms place the pixels the same: they differ by less than a millionth of a pixel
        // (a GeoTIFF whose pixels are points has its tie point moved by half a pixel and back)
        bool sameGeoTransform(const std::optional<std::array<double, 6>> &a, const std::optional<std::array<double, 6>> &b)
        {
            if (a.has_value() != b.has_value())
                return false;
            if (!a)
                return true;
            const double pixel = std::abs((*a)[1]) + std::abs((*a)[2]) + std::abs((*a)[4]) + std::abs((*a)[5]);
            for (size_t i = 0; i < 6; i++)
                if (std::abs((*a)[i] - (*b)[i]) > 1e-6 * pixel)
                    return false;
            return true;
        }

        // Whether `wkt` (what a file states) is the CRS `srs`
        bool states(const std::string &wkt, const OGRSpatialReference &srs)
        {
            OGRSpatialReference stated;
            return !wkt.empty() && stated.importFromWkt(wkt.c_str()) == OGRERR_NONE && crsutil::isSame(stated, srs);
        }

        // The CRS the written copy states, and a check that it is the one asked for (GDAL writes a CRS the
        // keys cannot hold to a PAM file, which is off, and the copy has none) and that its georeference is the
        // one of the file: the same kind of georeference at the same place
        std::string readBack(const fs::path &out, const PixelPlacement &source, const OGRSpatialReference &requested)
        {
            const auto written = openUserRaster(io::toUtf8(out));
            if (!written)
                throw GDALException("The file with its new coordinate system cannot be read.");
            const PixelPlacement now = placementOrRefuse(datasetHandle(written), out);
            if (now.kind != source.kind || !sameGeoTransform(now.geoTransform, source.geoTransform) || now.gcpCount != source.gcpCount)
                throw GDALException("The georeference of the file would change.");
            if (!states(now.wkt, requested))
                throw InvalidArgsException(notStorableReason());
            return now.wkt;
        }
    } // namespace

    void requireGeoTiffPath(const fs::path &path)
    {
        if (gdalopen::updatableRasterDrivers(io::toUtf8(path)).empty())
            throw InvalidArgsException("Only the coordinate system of a GeoTIFF (.tif, .tiff or .cog) can be set.");
    }

    SetCrsResult setRasterCrsFile(const fs::path &path, const fs::path &out, const SetCrsParams &params)
    {
        requireGeoTiffPath(path);

        OGRSpatialReference requested;
        if (requested.importFromWkt(params.crs.c_str()) != OGRERR_NONE ||
            !crsutil::isUsable(crsutil::kindOf(requested)))
            throw InvalidArgsException("The coordinate system is not a projected or geographic one that can be read.");

        // The CRS of the file with its vertical part, which the change replaces too
        const ScopedThreadConfigOption vertical = reportVerticalCrs();
        PixelPlacement source;
        {
            const auto dataset = openUserRaster(io::toUtf8(path));
            if (!dataset)
                throw GDALException("The file cannot be opened as a raster.");
            source = placementOrRefuse(datasetHandle(dataset), path);
        }
        if (source.kind == Georeference::None)
            throw InvalidArgsException(noGeoreferenceReason());
        if (!placeUnder(source, params.crs, path).placeable)
            throw InvalidArgsException(notPlaceableReason(describeCrs(requested)));

        SetCrsResult result;
        result.previous = source.wkt;
        result.current = source.wkt;
        if (states(source.wkt, requested))
            return result;

        std::error_code ec;
        const fs::perms perms = fs::status(path, ec).permissions();
        copyFile(path, out);
        // A file that is read-only is updated all the same, then is read-only again
        restorePermissions(out, perms | fs::perms::owner_read | fs::perms::owner_write);

        writeCrs(out, source, requested);
        restorePermissions(out, perms);

        result.changed = true;
        result.current = readBack(out, source, requested);
        return result;
    }
} // namespace ddb::raster

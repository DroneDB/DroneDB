/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef IN_PROCESS_RASTER_HELPER_H
#define IN_PROCESS_RASTER_HELPER_H

#include "json.h"

#include "cloud_sample.h"
#include "helper_operations.h"
#include "pointcloud.h"
#include "raster_helper.h"
#include "raster_ops.h"

namespace testutils
{
    // A raster helper that runs the operations of gdal-util in the process of the test, for the
    // tests that look into the process while an operation runs (its GDAL log, a write of a GDAL
    // driver that the test makes fail, the cache of GDAL). The tests that only need the result use
    // the program. Install it with ddb::raster::ScopedRasterHelper.
    //
    // The operations open files of users, which only the helper does: a test that uses this class
    // runs its body in a child that plays the helper (USER_OPEN_TEST in user_open_child.h), so the
    // log, the hooks and the cache it looks into are the child's own.
    class InProcessRasterHelper : public ddb::raster::IRasterHelper
    {
    public:
        ddb::raster::ProbeResult probe(const fs::path &path, const ddb::raster::ProbeParams &params) override
        {
            return ddb::raster::probe(path, params);
        }
        ddb::PointCloudInfo pointCloudInfo(const fs::path &path) override { return ddb::readPointCloudInfo(path); }
        void thumbnail(const fs::path &path, const fs::path &out, const ddb::raster::ThumbnailParams &params) override
        {
            ddb::raster::thumbnail(path, out, params);
        }
        void photoTile(const fs::path &path, const fs::path &out, const ddb::raster::PhotoTileParams &params) override
        {
            ddb::raster::photoTile(path, out, params);
        }
        void normalize(const fs::path &path, const fs::path &out, const json &) override
        {
            ddb::raster::normalizeRaster(path, out);
        }
        void geoproject(const fs::path &path, const fs::path &out, const json &params) override
        {
            ddb::raster::geoprojectImage(path, out, ddb::raster::geoprojectParamsFromJson(params));
        }
        void buildCog(const fs::path &path, const fs::path &out, const json &params,
                      const ddb::raster::ProgressCallback &progress) override
        {
            ddb::raster::buildCogFile(path, out, ddb::raster::cogParamsFromJson(params), progress);
        }
        json buildCopc(const fs::path &path, const fs::path &out, const json &params,
                       const ddb::raster::ProgressCallback &progress) override
        {
            return ddb::raster::toJson(ddb::raster::buildCopcFile(path, out, ddb::raster::copcParamsFromJson(params), progress));
        }
        void buildVector(const fs::path &path, const fs::path &out, const json &params,
                         const ddb::raster::ProgressCallback &) override
        {
            ddb::raster::buildVectorFiles(path, out, ddb::raster::vectorParamsFromJson(params));
        }
        json buildTrack(const fs::path &path, const fs::path &out, const json &params,
                        const ddb::raster::ProgressCallback &) override
        {
            return ddb::raster::toJson(
                ddb::raster::writeTrackFile(path, out, ddb::raster::trackParamsFromJson(params)));
        }
        void sampleCloud(const fs::path &path, const fs::path &out, const json &params,
                         const ddb::raster::ProgressCallback &progress) override
        {
            ddb::writeCloudSample(out, ddb::sampleCloudFile(path, ddb::raster::cloudSampleParamsFromJson(params), progress));
        }
        json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                     const ddb::raster::ProgressCallback &progress) override
        {
            return ddb::raster::runHelperOperation(op, path, out, params, progress);
        }
    };
}

#endif // IN_PROCESS_RASTER_HELPER_H

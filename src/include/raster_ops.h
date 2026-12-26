/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_OPS_H
#define RASTER_OPS_H

#include <cstdint>
#include <exception>
#include <functional>
#include <optional>

#include "entry.h"
#include "exceptions.h"
#include "fs.h"
#include "gdal_raii.h"
#include "parallel.h"
#include "raster_protocol.h"
#include "tile_encoder.h"

namespace ddb
{
    // The operations that read a file a user supplied with GDAL: what the raster helper
    // (gdal-util) runs for a request of apps/gdal-util/PROTOCOL.md. Each takes the file and its
    // params and returns plain data (raster_protocol.h) or writes the file it is given; none
    // reads EXIF or other tags, which stay with the metadata helper. The host does not call them:
    // it asks the helper (raster_helper.h), which runs them in a process of its own.
    namespace raster
    {
        // A file that cannot be read as what the operation needs: GDAL opens none of the drivers
        // its name allows, or the open policy refuses it. Not a failure of the operation itself.
        class RasterOpException : public GDALException
        {
          public:
            RasterOpException(ErrorCode code, const std::string &message) : GDALException(message), code_(code) {}
            ErrorCode code() const noexcept { return code_; }

          private:
            ErrorCode code_;
        };

        // A file that is there and that the process reads, whose content its readers cannot decode as what
        // its name says (a text file named x.jpg, an empty .png): the file's content is refused, not a
        // failure of the server. The message names the file by its name, not by a path of the server. The
        // C API reports it with the reason "invalidContent" (DDBGetLastErrorReason).
        class InvalidContentException : public RasterOpException
        {
          public:
            explicit InvalidContentException(const std::string &message)
                : RasterOpException(ErrorCode::Unreadable, message)
            {
            }
        };

        // The error code a failure is reported with: that of a RasterOpException, no space for a
        // full disk, a limit for an allocation that failed, a defect otherwise (and for the
        // failures of GDAL that are the file's, unreadable)
        ErrorCode classify(const std::exception &failure);

        // The CPU tokens of the threads of one build (cog, vector): the lower of `cap` and the
        // DDB_BUILD_THREADS budget (BuildResourceBudget), as many as the CPU pool of this process
        // gives. The host takes them for the helper process and says how many in the `threads`
        // param; the helper, which has a pool of its own, takes them again for those.
        parallel::CpuTokens acquireBuildThreads(const std::optional<int> &cap);

        // The threads of a build in the helper, while it lives: the tokens of
        // acquireBuildThreads(granted), and GDAL_NUM_THREADS set to their number for the calling
        // thread, so that a thread pool GDAL starts for the build without an option of its own
        // has the threads granted, not one per CPU of the machine (the MVT writer reads it)
        class BuildThreads
        {
          public:
            explicit BuildThreads(const std::optional<int> &granted);
            size_t threads() const noexcept { return tokens_.threads(); }

          private:
            parallel::CpuTokens tokens_;
            ScopedThreadConfigOption numThreads_;
        };

        // What GDAL finds in a raster or a vector file, as the entry of the file needs it. A
        // raster with a projection is a GeoRaster, whose size, geotransform, bands and WGS84
        // footprint are returned; any other raster only says it has none.
        // @throws RasterOpException when the file cannot be opened; GDALException when a
        // coordinate system cannot be read
        ProbeResult probe(const fs::path &path, const ProbeParams &params);

        // What the video reader finds in an MP4, M4V or MOV video (video_metadata.h): the probe of
        // kind video. A failure of the reader is told in VideoProbe::notRead, never thrown, and no
        // text of the result names a path.
        ProbeResult probeVideo(const fs::path &path, const ProbeParams &params);

        // Writes the flight track of a video to `out` (video_track.h): the `track` operation. A
        // failure is thrown with a message that names no path; a full disk as an FSException (no space)
        TrackResult writeTrackFile(const fs::path &path, const fs::path &out, const TrackParams &params);

        // What GDAL reports of the shape of each of the user's rasters (size, bands, type, geotransform,
        // CRS, and its xml:XMP when `xmp`), or why it cannot be read: what the raster helper runs for a
        // `rasterShapes` request
        std::vector<RasterShape> readRasterShapes(const std::vector<fs::path> &rasters, bool xmp);

        // Adds what a probe found to the entry: its properties, the projection, the geometries
        // and its warning
        void applyProbe(const ProbeResult &result, Entry &entry);

        // The most bytes GDAL may decode at once for a block of a user's raster: a tile, a strip, or
        // a row of a raster that is not tiled. GDAL decodes a block whole whatever part of it a read
        // needs, and every band of a pixel-interleaved block with it, before any limit of the
        // operation can stop it: a TIFF of a few hundred bytes that claims a row of two billion
        // Float64 pixels made a thumbnail allocate 16 GiB. The blocks of real rasters are far below
        // it (a row of a raster 200 000 pixels wide of 16 Float64 bands is 24 MiB); the largest ones
        // are the single compressed strip of a whole image, which GDAL splits into rows only for
        // 8-bit samples: 512 MiB still reads such a 16-bit RGB image of 89 million pixels.
        constexpr uint64_t kMaxDecodedBlockBytes = uint64_t{512} * 1024 * 1024;

        // The overview GDAL reads the whole of `band` from into a buffer of bufWidth x bufHeight
        // pixels with the resampling `resampling` (GDALBandGetBestOverviewLevel2, as RasterIO picks
        // it), -1 for the full resolution
        int overviewReadFor(GDALRasterBandH band, int bufWidth, int bufHeight, GDALRIOResampleAlg resampling);

        // Refuses a raster that a read at `overview` (-1: the full resolution) decodes in blocks of
        // more than kMaxDecodedBlockBytes: every band, and the mask of the first one when it has
        // one, at that overview (at the full resolution for a band without it). Nothing is read.
        // @throws RasterOpException (code Limit) naming `path`
        void requireDecodableBlocks(GDALDatasetH ds, int overview, const std::string &path);

        // requireDecodableBlocks at every level of the raster: the full resolution and each overview
        void requireDecodableLevels(GDALDatasetH ds, const std::string &path);

        // The thumbnail of a photo or a raster, in memory
        // @throws RasterOpException when the file cannot be opened, or (code Limit) when a read of
        // it would decode a block larger than kMaxDecodedBlockBytes; GDALException,
        // InvalidArgsException for a size that is not positive
        RasterImage renderThumbnail(const fs::path &path, const ThumbnailParams &params);

        // The same thumbnail, written to outFile as the thumbnails are (WebP)
        void thumbnail(const fs::path &path, const fs::path &outFile, const ThumbnailParams &params);

        // The tile of a photo (PhotoTileParams) as an image, drawn from the photo for this request: the photo,
        // opened with the open policy, is placed on the ground by the corners of its footprint as ground
        // control points (their homography, as the COG builds of a photo place it) and warped to the tile,
        // bilinear (the nearest pixel for a palette), from the smallest level of the photo with the pixels the
        // tile needs: a JPEG preview of the same framing, else the overview gdalwarp picks. Transparent outside
        // the footprint; a tile that holds none of it is transparent without opening the photo. Data that is
        // not 8-bit is stretched over the minimum to the maximum of the whole photo, as its thumbnail.
        // @throws RasterOpException when the photo cannot be opened (code Unreadable) or has blocks larger
        // than a read may decode (code Limit); GDALException when GDAL fails
        RasterImage renderPhotoTile(const fs::path &path, const PhotoTileParams &params);

        // The same tile, encoded in params.format to outFile
        void photoTile(const fs::path &path, const fs::path &outFile, const PhotoTileParams &params);

        // The most pixels (width x height) a raster may have to be normalized. The copy is read
        // whole by the analyses, so a raster beyond this is not copied, whatever the memory of
        // the host: its dataset is built first, and the analyses read the COG of the build.
        constexpr int64_t kMaxNormalizePixels = 1000000000;

        // Writes the raster of a user as the GeoTIFF outFile that libddb wrote, with the blocks and
        // the overviews of the raster (GDAL's approximate statistics read an overview, or sample
        // whole blocks, so the same ones give the same statistics). It has all the bands of the raster with their
        // types, no-data values, colour interpretation, descriptions, units, offsets and scales;
        // its georeferencing (geotransform and coordinate system, or the
        // ground control points; the RPC); and the metadata of the dataset and of its bands in
        // every domain, except the ones that name other files (isFileNamingDomain), so reading the
        // copy never leads to a file of the user. The compression loses nothing: a value of the
        // copy is the value of the raster. The sidecar files of the raster are not copied. Nothing is written for a raster of more than kMaxNormalizePixels.
        // @throws RasterOpException when the file cannot be opened (code Unreadable), has more
        // pixels than allowed or blocks larger than kMaxDecodedBlockBytes at a level (code Limit);
        // GDALException when GDAL fails; RetryableBuildException
        // when the device is full
        void normalizeRaster(const fs::path &path, const fs::path &outFile);

        // The long operations below run in a process of their own (`gdal-util --request`). The
        // COG build reports how far it is through `progress` (called from any thread, at most
        // once per percent), which may be empty.

        // Builds the Cloud Optimized GeoTIFF outFile (Web Mercator, tiled, with overviews) from a
        // raster with a projection, and the statistics next to it (<outFile>.stats.json). Always
        // decodes and encodes the raster, also when it is a COG already: the file a COG build
        // leaves is what GDAL wrote here, never a copy of a file of a user.
        // @throws RasterOpException when the file cannot be opened; GDALException when it has
        // no projection or GDAL fails; RetryableBuildException when the device is full
        void buildCogFile(const fs::path &path, const fs::path &outFile, const CogParams &params,
                          const ProgressCallback &progress);

        // Builds the COPC outFile of the point cloud `path` and of the ones of params.inputs, merged
        // into one, with ddb-tilers: on the threads of the build (acquireBuildThreads), within the
        // memory of DDBT_COPC_BUILD_MEM_MB (else 4 GiB, at most half the memory of the machine),
        // with its temporary files in the folder of outFile. `progress` is called at most once per
        // percent. The points are transformed to params.targetCrs when it is set. Returns what the
        // builder reports of the COPC (its report, written beside outFile and removed).
        // @throws RasterOpException (Unreadable) for an input the builder cannot read or that has
        // no points, and for a target CRS it cannot transform the points to; RetryableBuildException
        // when the device is full; FSException for an input that does not exist
        CopcResult buildCopcFile(const fs::path &path, const fs::path &outFile, const CopcParams &params,
                                 const ProgressCallback &progress);

        // Builds the vector outputs of a file in the folder outFolder, which exists and is
        // empty: vec/source.gpkg and, unless the file is a CAD drawing without a coordinate
        // system, the MVT tiles in mvt/ (a drawing without one gets vec/local.json instead).
        // A DWG is converted by the caller; `path` is the DXF then (VectorParams::source).
        // @throws RasterOpException when the file cannot be opened; AppException,
        // RetryableBuildException
        void buildVectorFiles(const fs::path &path, const fs::path &outFolder, const VectorParams &params);

        // Writes the GeoTIFF outFile of a photo placed on the ground by the corners of
        // GeoprojectParams, in EPSG:4326 on gdalwarp's grid with its nearest resampling (a COG,
        // JPEG with a mask for 8-bit RGB, LZW with an alpha band otherwise)
        // @throws RasterOpException when the file cannot be read; GDALException,
        // InvalidArgsException for an outsize that is not a positive number
        void geoprojectImage(const fs::path &path, const fs::path &outFile, const GeoprojectParams &params);

        // The ground control points of a photo for ddb-tilers ([[pixel, line, longitude, latitude],
        // ...]): its corners, of the photo scaled by `scale`, at the corners of its footprint
        json photoGcps(const PhotoGeoreference &photo, double scale);

        // Builds outFile from the raster `path` with ddb-tilers' COG builder (ddbtBuildCog2) and
        // its `options`, with the threads (`threads`, lowered by DDB_BUILD_THREADS, from the CPU
        // pool) and the memory (DDB_COG_CACHE_MB + DDB_WARP_MEMORY_MB) of a build. A full device
        // is a RetryableBuildException; an input the builder cannot read is passed to `unreadable`,
        // which throws
        void buildWithTilers(const fs::path &path, const fs::path &outFile, const std::optional<int> &threads,
                             json options, const ProgressCallback &reportProgress,
                             const std::function<void(const std::string &)> &unreadable);

    } // namespace raster
} // namespace ddb

#endif // RASTER_OPS_H

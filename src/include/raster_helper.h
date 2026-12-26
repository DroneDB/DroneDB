/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_HELPER_H
#define RASTER_HELPER_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "exceptions.h"
#include "fs.h"
#include "helper_pool.h"
#include "json.h"
#include "process_runner.h"
#include "raster_ops.h"
#include "raster_protocol.h"

namespace ddb
{
    struct FingerprintContext;

    // The host side of the raster helper (gdal-util, apps/gdal-util/PROTOCOL.md): the program that
    // reads the files users supplied with GDAL, so a defect in a driver or a hostile file runs
    // in a process of its own and not in the host. The host sends requests and understands the
    // answers (raster_protocol.h); it never opens such a file itself.
    namespace raster
    {
        // The program, and the environment variable that names its file (tools::findTool takes both)
        inline constexpr const char *kGdalUtilName = "gdal-util";
        inline constexpr const char *kGdalUtilEnv = "DDB_GDAL_UTIL_PATH";

        // How long a request may take, from the moment it is written to the end of its response.
        // A longer one is a hung helper: killed, and the request fails with a timeout.
        inline constexpr std::chrono::seconds kProbeTimeout{30};
        inline constexpr std::chrono::seconds kThumbnailTimeout{30};
        inline constexpr std::chrono::seconds kConversionTimeout{120};

        // The longest a build (cog, copc, vector) may run in total, whatever the program prints: the
        // variable that sets it in seconds, and its default. The host ends the program at that
        // time and the program limits its own cpu time by it (tools::toolMaxRuntime reads the
        // variable).
        inline constexpr const char *kGdalUtilMaxSecondsEnv = "DDB_GDAL_UTIL_MAX_SECONDS";
        inline constexpr std::chrono::seconds kGdalUtilDefaultMaxRuntime{12 * 60 * 60};

        // The longest thumbnail file the host accepts from the helper. A WebP of the largest
        // size the format holds (16383 x 16383) is far below it; a bigger file is not a thumbnail.
        inline constexpr size_t kMaxThumbnailBytes = 64u * 1024 * 1024;

        // The helper could not read the file within its limits: it ran out of memory or cpu time,
        // ended without an answer, did not answer in time, or answered what the protocol does not
        // allow. The file may well be fine: the index keeps the entry, without what the helper
        // would have found, and says so in its warning (notReadWarning()). `reason` says what
        // happened, for people.
        class RasterNotReadException : public GDALException
        {
          public:
            RasterNotReadException(ErrorCode code, const std::string &reason) : GDALException(reason), code_(code) {}
            // Limit, Crashed or Timeout
            ErrorCode code() const noexcept { return code_; }

          private:
            ErrorCode code_;
        };

        // The warning of an entry whose file the helper could not read
        std::string notReadWarning(const std::string &reason);

        // What a failed request means for a video, for people: the message of the failure itself can
        // name paths of the server, so it goes to the log only
        const char *videoFailureReason(ErrorCode code);

        // For a file that a reader could not open as its type (`message`, which may name it by `path`):
        // throws InvalidContentException, with the file named by its name, when the file is there and the
        // host reads it (its content is refused); returns when it cannot be read at all (missing, no
        // permission), whose failure the caller reports as before
        void throwIfContentRefused(const fs::path &path, const std::string &message);

        // The failure of a raster input that does not open (path as given, UTF-8): InvalidContentException
        // when the file is there and readable (throwIfContentRefused), else GDALException "Cannot open <path>"
        [[noreturn]] void throwCannotOpenRaster(const std::string &path);

        // What the host asks the raster helper. Each operation takes a file a user supplied and
        // returns plain data or writes the file it is given; a failure is thrown as follows:
        //   - RasterOpException, code Unreadable or Policy: GDAL cannot open the file (as what the
        //     operation needs) or the open policy refuses it; code Internal: the helper failed
        //     for a reason of its own, with the message it gave;
        //   - RasterNotReadException: the limits above;
        //   - FSException with the "no space on device" code: the device the output goes to is full;
        //   - HelperUnavailableException: the program is missing or speaks another protocol major;
        //   - CanceledException: the caller's work was canceled, the helper is gone.
        // The three exceptions that carry a GDAL message are GDALExceptions, so a caller that does
        // not care about the difference treats them as what GDAL threw before.
        class IRasterHelper
        {
          public:
            virtual ~IRasterHelper() = default;

            // What GDAL finds in a raster or a vector file, as the entry of the file needs it
            virtual ProbeResult probe(const fs::path &path, const ProbeParams &params) = 0;
            // What ddb-tilers finds in a point cloud (LAS, LAZ, E57, XYZ, PTS), as the entry of the
            // file needs it (readPointCloudInfo)
            virtual PointCloudInfo pointCloudInfo(const fs::path &path) = 0;
            // Writes the thumbnail (WebP) of a photo or a raster to `out`, in a folder only this
            // request writes to; the caller checks the file before it trusts it (renderThumbnailWebp())
            virtual void thumbnail(const fs::path &path, const fs::path &out, const ThumbnailParams &params) = 0;
            // Writes the tile of a photo (PhotoTileParams, renderPhotoTile) to `out`, in a folder only this
            // request writes to; the caller checks the file before it trusts it (readHelperTile())
            virtual void photoTile(const fs::path &path, const fs::path &out, const PhotoTileParams &params) = 0;
            // The operations below take the members the protocol defines for them in `params`
            virtual void normalize(const fs::path &path, const fs::path &out, const json &params) = 0;
            virtual void geoproject(const fs::path &path, const fs::path &out, const json &params) = 0;
            // Long conversions: one process each, which writes progress as it goes. `threads` in
            // `params` is the number of threads the caller holds CPU tokens for. A full device
            // is a RetryableBuildException (NoSpaceOnDevice), as any build reports it; an idle
            // process one with the reason IdleTimeout.
            virtual void buildCog(const fs::path &path, const fs::path &out, const json &params,
                                  const ProgressCallback &progress) = 0;
            // `path` is the first of the point clouds of the COPC, the others are in `params`.
            // Returns the result of the operation (copcResultFromJson reads it).
            virtual json buildCopc(const fs::path &path, const fs::path &out, const json &params,
                                   const ProgressCallback &progress) = 0;
            virtual void buildVector(const fs::path &path, const fs::path &out, const json &params,
                                     const ProgressCallback &progress) = 0;
            // Writes the flight track of a video (TrackParams in `params`) to `out`: one process, as
            // a build. Returns the result of the operation (trackResultFromJson reads it).
            virtual json buildTrack(const fs::path &path, const fs::path &out, const json &params,
                                    const ProgressCallback &progress) = 0;
            // Writes the sample of a point cloud (CloudSampleParams in `params`) to `out`, which the
            // caller reads with readCloudSample: one process, which writes progress as it goes
            virtual void sampleCloud(const fs::path &path, const fs::path &out, const json &params,
                                     const ProgressCallback &progress) = 0;
            // An operation on a user's raster that writes `out` (isHelperOperation(op): a mask...):
            // one process, which runs runHelperOperation. Returns the result of the operation. A full
            // device is an FSException (no space), as the operation reported it in the host.
            virtual json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                                 const ProgressCallback &progress) = 0;
        };

        // What a GdalUtilHelper can be told. The defaults are what the process uses; the tests
        // change them.
        struct GdalUtilHelperOptions
        {
            // The gdal-util executable, empty when there is none. Default: tools::findTool
            std::function<fs::path()> locate;
            // The most helpers at once. Default: ProcessConfig::cpuPoolSize() + 1
            std::function<size_t()> limit;
            // The time the idle limit counts in. Default: the steady clock
            std::function<std::chrono::steady_clock::time_point()> now;

            std::chrono::milliseconds idleTimeout = std::chrono::seconds(60);
            std::chrono::milliseconds probeTimeout = kProbeTimeout;
            std::chrono::milliseconds thumbnailTimeout = kThumbnailTimeout;
            std::chrono::milliseconds conversionTimeout = kConversionTimeout;
            // To start `--version` and have it answer
            std::chrono::milliseconds versionTimeout = std::chrono::seconds(10);
            // The time all helpers get together to end after their input is closed
            std::chrono::milliseconds closeTimeout = std::chrono::seconds(2);
            // A longer response line is a broken helper
            size_t maxResponseBytes = kMaxLineBytes;
            // How the one-shot builds start the program. Default: process::systemProcessRunner()
            const process::IProcessRunner *runner = nullptr;
        };

        // The raster helper over a pool of `gdal-util --serve` processes (helper_pool.h) for the
        // short operations, and one `gdal-util --request` process for each build.
        //
        //   - The pool holds at most ProcessConfig::cpuPoolSize() + 1 helpers; a helper serves one
        //     request at a time. Each request is served in a worker of the helper that ends with
        //     the request (apps/gdal-util/PROTOCOL.md), so a defect in a driver never meets a
        //     second file.
        //   - The program is looked up (tools::findTool, DDB_GDAL_UTIL_PATH) whenever a caller takes
        //     a helper, and is started only after `gdal-util --version` reported a protocol major
        //     this client implements.
        //   - Helpers start with MALLOC_ARENA_MAX=2 (a bounded heap per worker) and PROJ_NETWORK=OFF
        //     (a worker never fetches a grid from the network). A build process gets one heap
        //     arena more than the threads of its `threads` param (else of BuildResourceBudget),
        //     since its threads would wait on each other's locks with two.
        //   - A helper that dies, hangs, or sends what the protocol does not allow is killed and
        //     dropped, the failure is logged (operation, error code, file) and the request fails
        //     with RasterNotReadException; the next request starts a new helper.
        //
        // The pool never holds its lock while it starts a process or talks to one.
        class GdalUtilHelper final : public IRasterHelper
        {
          public:
            using Options = GdalUtilHelperOptions;

            explicit GdalUtilHelper(Options options = Options());
            // Closes the idle helpers. Helpers held by callers must not exist
            ~GdalUtilHelper() override;

            GdalUtilHelper(const GdalUtilHelper &) = delete;
            GdalUtilHelper &operator=(const GdalUtilHelper &) = delete;

            // The helper of the process (rasterHelper()). It is never destroyed: hosts such as the
            // Registry load the library for the life of the process and never finalize it, and the
            // helpers end with their input anyway.
            static GdalUtilHelper &instance();
            // shutdown() of instance() when it exists; 0 otherwise
            static size_t shutdownInstance();

            ProbeResult probe(const fs::path &path, const ProbeParams &params) override;
            PointCloudInfo pointCloudInfo(const fs::path &path) override;
            void thumbnail(const fs::path &path, const fs::path &out, const ThumbnailParams &params) override;
            void photoTile(const fs::path &path, const fs::path &out, const PhotoTileParams &params) override;
            void normalize(const fs::path &path, const fs::path &out, const json &params) override;
            void geoproject(const fs::path &path, const fs::path &out, const json &params) override;
            void buildCog(const fs::path &path, const fs::path &out, const json &params,
                          const ProgressCallback &progress) override;
            json buildCopc(const fs::path &path, const fs::path &out, const json &params,
                           const ProgressCallback &progress) override;
            void buildVector(const fs::path &path, const fs::path &out, const json &params,
                             const ProgressCallback &progress) override;
            json buildTrack(const fs::path &path, const fs::path &out, const json &params,
                            const ProgressCallback &progress) override;
            json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                         const ProgressCallback &progress) override;
            void sampleCloud(const fs::path &path, const fs::path &out, const json &params,
                             const ProgressCallback &progress) override;

            // Closes the idle helpers (their input first, then a kill for the ones that stay); the
            // helper can be used again afterwards. Returns the number closed.
            size_t shutdown() { return pool_.shutdown(); }

            // What the tests observe the pool through, as helper::Pool does
            size_t startedHelpers() const { return pool_.startedHelpers(); }
            size_t requestsSent() const { return pool_.requestsSent(); }
            size_t idleHelpers() const { return pool_.idleHelpers(); }
            size_t busyHelpers() const { return pool_.busyHelpers(); }
            std::vector<unsigned long> idleHelperPids() const { return pool_.idleHelperPids(); }

          private:
            // Checks the result of a success while the helper is still held (throws ProtocolError for
            // one the protocol does not allow: the helper is broken then)
            using ResponseCheck = std::function<void(const Response &)>;

            // One request on a helper of the pool and its response. A helper that breaks makes the
            // request fail with RasterNotReadException; a response that is a failure is returned
            // for the caller to raise.
            Response serve(const char *op, const fs::path &path, const fs::path &out, json params,
                           std::chrono::milliseconds timeout, const ResponseCheck &accept);
            // What a one-shot process is to its caller: a build (a full device or an idle process is a
            // RetryableBuildException, retried as every build is) or an operation of a call
            enum class OneShot
            {
                Build,
                Operation
            };
            // What `program --version` printed, run as a one-shot run starts its program, as
            // acceptVersion accepts it; throws HelperUnavailableException otherwise
            std::string checkOneShotVersion(const process::IProcessRunner &runner, const fs::path &program) const;
            // One `gdal-util --request` process; returns the result of its response
            json runOneShot(const char *op, const fs::path &path, const fs::path &out, json params,
                            const ProgressCallback &progress, OneShot kind = OneShot::Build);

            const Options options_;
            // The program versions the pool and the one-shot runs accepted: one check per program file
            const std::shared_ptr<helper::VerifiedPrograms> verified_;
            helper::Pool pool_;
            std::atomic<int64_t> nextId_{1};
        };

        // What GDAL reports of the shape of each of the user's rasters (and their xml:XMP when `xmp`), or
        // why it cannot be read: the raster helper reads them, all in one run (none for no raster)
        std::vector<RasterShape> rasterShapesOf(const std::vector<fs::path> &rasters, bool xmp = false);

        // Where each of the user's rasters is under each coordinate system of `crs` (WKT 2 texts), what it
        // states, and with `traces` and `companions` the names in its bytes and the coordinate systems of
        // the files next to it: the raster helper reads them all in one run (none for no raster), without
        // reading a pixel. A raster that cannot be read has an error of its own. With `candidates` a raster
        // whose own CRS puts it nowhere on the earth has the coordinate systems its traces and companions
        // name, placed (CrsCandidate).
        // @throws InvalidArgsException for a coordinate system that cannot be read
        std::vector<CrsProbeFile> crsProbeOf(const std::vector<fs::path> &rasters, const std::vector<std::string> &crs,
                                             bool traces = false, bool companions = false, bool candidates = false);

        // A copy of the GeoTIFF `file` at `out` (in a folder only this call writes to) that has the
        // coordinate system `crs` (WKT 2), written by the raster helper without reading a pixel; not
        // written, and `changed` false, when the file has the CRS already (crs_set.h)
        // @throws InvalidArgsException for a file the CRS cannot be set for (no georeference, not placeable);
        // the failures of IRasterHelper::operate
        SetCrsResult setCrsOf(const fs::path &file, const fs::path &out, const std::string &crs);

        // Logs the progress of a long operation of the helper, every 5 percent: "<what> progress: N%".
        // Called from the thread that waits for the helper.
        class ProgressLog
        {
          public:
            explicit ProgressLog(std::string what) : what_(std::move(what)) {}
            void operator()(double fraction);

          private:
            std::string what_;
            std::atomic<int> last_{-1};
        };

        // The raster helper of the process: the one a ScopedRasterHelper installed, else the
        // GdalUtilHelper of the process
        IRasterHelper &rasterHelper();

        // While alive, rasterHelper() is `helper` (tests); the previous one comes back after.
        // Installations nest in the order of their lifetimes.
        class ScopedRasterHelper
        {
          public:
            explicit ScopedRasterHelper(IRasterHelper &helper);
            ~ScopedRasterHelper();
            ScopedRasterHelper(const ScopedRasterHelper &) = delete;
            ScopedRasterHelper &operator=(const ScopedRasterHelper &) = delete;

          private:
            IRasterHelper *previous_;
        };

        // Closes the helpers of the process (DDBShutdown): no gdal-util process of this host is
        // left. Returns the number closed.
        size_t closeRasterHelpers();

        // ---- what the host does with the answers

        // What the host learned of a file by probing it
        struct ProbeOutcome
        {
            ProbeKind kind = ProbeKind::Raster;
            fs::path path;
            // Set when the helper read the file
            std::optional<ProbeResult> result;
            // Set when the helper could not read the file within its limits: the reason. With
            // neither, GDAL cannot open the file (or the open policy refuses it): the entry falls
            // back as for any file GDAL does not know.
            std::optional<std::string> notRead;
        };

        // A video is never reported as unreadable: any failure the helper has with it is in `notRead`,
        // with the text of videoFailureReason.
        //
        // Probes the file once per pass over it: the answer is kept in the context that the
        // detection and the metadata step of an entry share (they both ask), and a context that is
        // asked again for the same file and kind answers from it. A failure of the helper itself
        // (a response that says "internal", a missing program, a canceled run) is thrown.
        // @throws RasterOpException (code Internal), HelperUnavailableException, FSException,
        // CanceledException
        const ProbeOutcome &probeFile(FingerprintContext &ctx, const fs::path &path, const ProbeParams &params);
        // The raster probe with the default parameters (ProbeParams()), which the detection and the
        // metadata step of an image or a GeoRaster ask for
        const ProbeOutcome &probeFile(FingerprintContext &ctx, const fs::path &path);

        // The thumbnail of a photo or a raster as WebP bytes, made by the helper and checked: the
        // helper writes into a folder that only this request writes to (made here, mode 0700), and
        // its file counts only when it is a WebP of a size a thumbnail can have. A file that is
        // not one is never returned (so never lands in the thumbnail cache). A URL is downloaded
        // first: the helper reads files only.
        // @throws InvalidArgsException for a size that is not positive; the exceptions of
        // IRasterHelper; GDALException for an output that is not a thumbnail
        std::string renderThumbnailWebp(const fs::path &path, const ThumbnailParams &params);

        // Whether the bytes are a WebP file (RIFF container whose size is the file's) at most
        // kMaxThumbnailBytes long
        bool looksLikeThumbnail(const std::string &bytes);

        // The WebP the helper wrote to `file` (a thumbnail, a preview) of `source`, checked: a regular file
        // of a thumbnail's size that is a WebP. @throws GDALException otherwise
        std::string readHelperWebp(const fs::path &file, const std::string &source);

        // Whether the bytes are an image of `format` (its signature; a WebP as looksLikeThumbnail says) at most
        // kMaxThumbnailBytes long
        bool looksLikeTile(const std::string &bytes, ImageFormat format);

        // The tile of `format` the helper wrote to `file` for `source`, checked as looksLikeTile.
        // @throws GDALException otherwise
        std::string readHelperTile(const fs::path &file, ImageFormat format, const std::string &source);

        // The largest remote file a tile or a thumbnail reads (it is downloaded first, into a
        // temporary folder or the tile cache): 8 GiB, beyond the largest orthophoto a dataset
        // serves remotely, below what a remote server could fill the disk with.
        inline constexpr uint64_t kMaxInputDownloadBytes = 8ull * 1024 * 1024 * 1024;

        // Downloads a URL into `target` (a file in a folder the caller made); a failed or
        // partial transfer leaves nothing at `target`. A body of more than `maxBytes` is refused:
        // at once when the server announces its length, else when that many bytes arrived.
        // @throws NetException, FSException
        void downloadInput(const std::string &url, const fs::path &target,
                           uint64_t maxBytes = kMaxInputDownloadBytes);

        // The extension of the file a URL names, as a downloaded copy is named (".tif"): the one
        // of the last segment of its path, without the query and the fragment. "" when it has
        // none, or one that is not 1 to 16 ASCII letters and digits (a name of the local file
        // system takes only those).
        std::string urlFileExtension(const std::string &url);

    } // namespace raster
} // namespace ddb

#endif // RASTER_HELPER_H

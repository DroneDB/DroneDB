/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "raster_helper.h"

#include <algorithm>
#include <csignal>
#include <cstring>
#include <fstream>
#include <system_error>
#include <utility>

#include "build_budget.h"
#include "cancellation.h"
#include "exif.h"
#include "http_client.h"
#include "logger.h"
#include "mio.h"
#include "raster_artefacts.h"
#include "stringutil.h"
#include "temp_names.h"
#include "thermal.h"
#include "tool_locator.h"
#include "tool_run_support.h"
#include "video_metadata.h"

namespace ddb
{
    namespace raster
    {

        namespace
        {
            using Clock = std::chrono::steady_clock;

            // What of the output of `gdal-util --version` goes to an error message
            constexpr size_t kVersionOutputInMessage = 300;

            using Environment = std::vector<std::pair<std::string, std::string>>;

            // The heap arenas of glibc's allocator a worker of `--serve` has: it serves one request
            // on one thread, and many workers run at once, so two bound the heap of each
            constexpr size_t kWorkerArenas = 2;

            // The environment a helper starts with: at most `arenas` heap arenas, and no grid
            // downloaded from the network by PROJ
            Environment helperEnvironment(size_t arenas = kWorkerArenas)
            {
                return {{"MALLOC_ARENA_MAX", std::to_string(arenas)}, {"PROJ_NETWORK", "OFF"}};
            }

            // The environment of a one-shot build: an arena for each thread the build may run, the
            // calling one included. The threads of a build allocate all the time (the MVT writer
            // encodes a tile on each), and with the two arenas of a worker they wait on each
            // other's locks: a vector build of a few MB on 32 threads ran ten times slower, most
            // of it in the kernel. The threads are what the host granted (the `threads` param),
            // else what the configuration allows, as the helper reads the same.
            Environment buildEnvironment(const json &params)
            {
                const int threads = buildThreadsFromJson(params).value_or(BuildResourceBudget::fromConfig().threads);
                return helperEnvironment(static_cast<size_t>(std::max(threads, 1)) + 1);
            }

            std::string missingProgramMessage()
            {
                const std::string hint = std::string("set ") + kGdalUtilEnv + " to the " + kGdalUtilName +
                                         " executable, or install it next to ddb or on the PATH";
                if (const auto configured = io::getEnvUtf8(kGdalUtilEnv); configured && !configured->empty())
                    return std::string(kGdalUtilEnv) + "=" + *configured + " is not an executable file, so " +
                           kGdalUtilName + " cannot be used to read raster and vector files; " + hint;
                return std::string(kGdalUtilName) + " was not found, and it is needed to read raster and vector files; " +
                       hint;
            }

            fs::path locateByTool()
            {
                fs::path program = tools::findTool(kGdalUtilName, kGdalUtilEnv);
                // The answer is cached; a program installed since is worth one more look
                if (program.empty())
                    program = tools::findTool(kGdalUtilName, kGdalUtilEnv, true);
                return program;
            }

            // The accept rule: the protocol major this client implements, at least its minor
            helper::VersionVerdict acceptVersion(const std::string &output)
            {
                const auto version = parseVersionOutput(output);
                if (!version)
                    return {false, "its --version printed no protocol version (" +
                                       helper::lastBytes(output, kVersionOutputInMessage) + ")"};
                if (!raster::isAccepted(*version))
                    return {false, "it speaks protocol " + raster::toString(*version) + ", this ddb needs " +
                                       raster::toString({kMajorVersion, kMinorVersion}) + " or a later " +
                                       std::to_string(kMajorVersion) + ".x; set " + kGdalUtilEnv + " to a compatible " +
                                       kGdalUtilName};
                return {true, "protocol " + raster::toString(*version)};
            }

            helper::PoolOptions poolOptions(const GdalUtilHelperOptions &options,
                                            std::shared_ptr<helper::VerifiedPrograms> verified)
            {
                helper::PoolOptions pool;
                pool.verified = std::move(verified);
                pool.name = kGdalUtilName;
                pool.locate = options.locate ? options.locate : std::function<fs::path()>(locateByTool);
                pool.missingMessage = missingProgramMessage;
                pool.validateVersion = acceptVersion;
                pool.session.envOverrides = helperEnvironment();
                pool.limit = options.limit;
                pool.now = options.now;
                pool.idleTimeout = options.idleTimeout;
                pool.versionTimeout = options.versionTimeout;
                pool.closeTimeout = options.closeTimeout;
                pool.maxResponseBytes = options.maxResponseBytes;
                return pool;
            }

            fs::path absolutePath(const fs::path &path)
            {
                return path.empty() ? path : fs::absolute(path).lexically_normal();
            }

            // ---- failures

            // The log line of a failure of the helper: the operation, the error code and the file
            // (the pool logs the end of the helper's stderr when it has to kill the helper)
            void logFailure(const char *op, const fs::path &path, ErrorCode code, const std::string &message)
            {
                const std::string text = std::string(kGdalUtilName) + " " + op + " of " + io::toUtf8(path) +
                                         " failed (" + toString(code) + "): " + message;
                switch (code)
                {
                case ErrorCode::Crashed:
                    LOGE << text;
                    break;
                case ErrorCode::Unreadable:
                case ErrorCode::Policy:
                    LOGD << text;
                    break;
                // The operation refused what it was given for this file (an alignment of rasters that do not
                // show the same area, a mask of a raster of 2 bands): the caller's answer, not a fault
                case ErrorCode::Invalid:
                    LOGI << text;
                    break;
                default:
                    LOGW << text;
                    break;
                }
            }

            // Whether the failure means the process that answered is not fit for another request: it
            // hit a limit, crashed or ran out of time. A server that ends itself after such an answer
            // (Windows bounds the cpu time of a request that way) must not be handed to the next,
            // innocent request, which would fail as crashed.
            bool endsHelper(ErrorCode code)
            {
                return code == ErrorCode::Limit || code == ErrorCode::Crashed || code == ErrorCode::Timeout;
            }

            // Throws what the failure of an operation means to the host (IRasterHelper)
            [[noreturn]] void raiseFailure(const char *op, const fs::path &path, ErrorCode code,
                                           const std::string &message)
            {
                logFailure(op, path, code, message);
                // A file the helper cannot read as what it is named: its content is refused when the host
                // reads it, else the failure stays the reading's
                if (code == ErrorCode::Unreadable)
                    throwIfContentRefused(path, message);
                switch (code)
                {
                case ErrorCode::Limit:
                case ErrorCode::Crashed:
                case ErrorCode::Timeout:
                    throw RasterNotReadException(code, message);
                case ErrorCode::NoSpace:
                    throw FSException(message, std::make_error_code(std::errc::no_space_on_device));
                case ErrorCode::Invalid:
                    throw InvalidArgsException(message);
                case ErrorCode::Unreadable:
                case ErrorCode::Policy:
                case ErrorCode::Internal:
                    break;
                }
                throw RasterOpException(code, message);
            }

            // A one-shot process that used up the cpu time or the file size its sandbox allows is
            // ended by the system with one of these signals and writes no response, where a
            // worker of the server is told by the server (executor.cpp)
            bool limitSignal(int signal)
            {
#ifdef SIGXCPU
                if (signal == SIGXCPU)
                    return true;
#endif
#ifdef SIGXFSZ
                if (signal == SIGXFSZ)
                    return true;
#endif
                (void)signal;
                return false;
            }

            [[noreturn]] void raiseFailure(const char *op, const fs::path &path, const Response &response)
            {
                raiseFailure(op, path, response.error,
                             response.message.empty() ? std::string(toString(response.error)) : response.message);
            }
        } // namespace

        void throwIfContentRefused(const fs::path &path, const std::string &message)
        {
            // The host opens the file and reads it (an empty file too)
            std::error_code ec;
            if (path.empty() || !fs::is_regular_file(path, ec) || !std::ifstream(path, std::ios::binary).is_open())
                return;
            // The message with the file named by its name instead of its path (as given, or made absolute
            // for the helper)
            std::string named = message;
            const std::string name = io::toUtf8(path.filename());
            for (const std::string &full : {io::toUtf8(absolutePath(path)), io::toUtf8(path)})
                for (size_t at = named.find(full); !full.empty() && at != std::string::npos;
                     at = named.find(full, at + name.size()))
                    named.replace(at, full.size(), name);
            throw InvalidContentException(named);
        }

        void throwCannotOpenRaster(const std::string &path)
        {
            const std::string message = "Cannot open " + path;
            throwIfContentRefused(io::fromUtf8(path), message);
            throw GDALException(message);
        }

        std::string notReadWarning(const std::string &reason)
        {
            return "raster not read: " + reason;
        }

        const char *videoFailureReason(ErrorCode code)
        {
            switch (code)
            {
            case ErrorCode::Timeout:
                return "reading it took too long";
            case ErrorCode::Limit:
                return "reading it needs more memory or time than a video may take";
            case ErrorCode::Crashed:
                return "the reader stopped on it";
            default:
                return "the file cannot be read";
            }
        }

        // ---- GdalUtilHelper

        GdalUtilHelper::GdalUtilHelper(Options options)
            : options_(std::move(options)), verified_(std::make_shared<helper::VerifiedPrograms>()),
              pool_(poolOptions(options_, verified_))
        {
        }

        GdalUtilHelper::~GdalUtilHelper() = default;

        namespace
        {
            std::atomic<GdalUtilHelper *> g_instance{nullptr};
        } // namespace

        GdalUtilHelper &GdalUtilHelper::instance()
        {
            // Never destroyed (see the header)
            static GdalUtilHelper *const helper = [] {
                auto *created = new GdalUtilHelper();
                g_instance.store(created, std::memory_order_release);
                return created;
            }();
            return *helper;
        }

        size_t GdalUtilHelper::shutdownInstance()
        {
            GdalUtilHelper *helper = g_instance.load(std::memory_order_acquire);
            return helper != nullptr ? helper->shutdown() : 0;
        }

        // One request on a helper of the pool. The response is accepted by `accept` while the helper
        // is still held: a result the host cannot understand makes the helper a broken one
        // (killed and dropped), like a line that is not JSON.
        Response GdalUtilHelper::serve(const char *op, const fs::path &path, const fs::path &out, json params,
                                       std::chrono::milliseconds timeout, const ResponseCheck &accept)
        {
            // A caller whose work is canceled starts nothing: a helper may well answer before the pool
            // looks at the cancellation
            cancel::throwIfCanceled();

            Request request;
            request.id = nextId_++;
            request.op = op;
            request.path = absolutePath(path);
            request.out = absolutePath(out);
            request.params = std::move(params);
            const std::string line = encodeRequest(request);

            helper::Pool::Lease lease = pool_.acquire();
            lease.setContext(std::string(op) + " of " + io::toUtf8(path));
            const auto deadline = Clock::now() + timeout;
            try
            {
                const std::string text = lease.exchange(line, deadline);

                Response response;
                try
                {
                    response = decodeResponse(text);
                }
                catch (const ProtocolError &e)
                {
                    lease.fail(std::string(kGdalUtilName) + " sent an invalid response: " + e.what(), false);
                }
                if (response.id != std::optional<int64_t>(request.id))
                    lease.fail(std::string(kGdalUtilName) + " answered request " +
                                   (response.id ? std::to_string(*response.id) : std::string("null")) + " instead of " +
                                   std::to_string(request.id),
                               false);
                if (response.ok && accept)
                {
                    try
                    {
                        accept(response);
                    }
                    catch (const ProtocolError &e)
                    {
                        lease.fail(std::string(kGdalUtilName) + " sent an invalid result: " + e.what(), false);
                    }
                }
                if (!response.ok && endsHelper(response.error))
                    lease.abandon(std::string(kGdalUtilName) + " answered " + toString(response.error));
                else
                    lease.keep();
                return response;
            }
            catch (const helper::Failure &failure)
            {
                // The helper is dropped and logged by the pool; the host says what it means. The
                // deadline tells a helper that did not answer in time from one that broke.
                raiseFailure(op, path, Clock::now() >= deadline ? ErrorCode::Timeout : ErrorCode::Crashed,
                             failure.what());
            }
        }

        ProbeResult GdalUtilHelper::probe(const fs::path &path, const ProbeParams &params)
        {
            ProbeResult result;
            const Response response = serve(
                op::kProbe, path, fs::path(), toJson(params), options_.probeTimeout,
                [&result](const Response &ok) { result = probeResultFromJson(ok.result); });
            if (!response.ok)
                raiseFailure(op::kProbe, path, response);
            return result;
        }

        PointCloudInfo GdalUtilHelper::pointCloudInfo(const fs::path &path)
        {
            PointCloudInfo result;
            const Response response = serve(
                op::kPointCloudInfo, path, fs::path(), json::object(), options_.probeTimeout,
                [&result](const Response &ok) { result = pointCloudInfoFromJson(ok.result); });
            if (!response.ok)
                raiseFailure(op::kPointCloudInfo, path, response);
            return result;
        }

        void GdalUtilHelper::thumbnail(const fs::path &path, const fs::path &out, const ThumbnailParams &params)
        {
            const Response response =
                serve(op::kThumbnail, path, out, toJson(params), options_.thumbnailTimeout, ResponseCheck());
            if (!response.ok)
                raiseFailure(op::kThumbnail, path, response);
        }

        void GdalUtilHelper::photoTile(const fs::path &path, const fs::path &out, const PhotoTileParams &params)
        {
            // A request of the pool, as short as a thumbnail and with its limits
            const Response response =
                serve(op::kPhotoTile, path, out, toJson(params), options_.thumbnailTimeout, ResponseCheck());
            if (!response.ok)
                raiseFailure(op::kPhotoTile, path, response);
        }

        void GdalUtilHelper::normalize(const fs::path &path, const fs::path &out, const json &params)
        {
            const Response response = serve(op::kNormalize, path, out, params, options_.conversionTimeout, ResponseCheck());
            if (!response.ok)
                raiseFailure(op::kNormalize, path, response);
        }

        void GdalUtilHelper::geoproject(const fs::path &path, const fs::path &out, const json &params)
        {
            // A build with the threads of a build (ddb-tilers): a process of its own, as a COG
            runOneShot(op::kGeoproject, path, out, params, ProgressCallback());
        }

        void GdalUtilHelper::buildCog(const fs::path &path, const fs::path &out, const json &params,
                                      const ProgressCallback &progress)
        {
            runOneShot(op::kCog, path, out, params, progress);
        }

        json GdalUtilHelper::buildCopc(const fs::path &path, const fs::path &out, const json &params,
                                       const ProgressCallback &progress)
        {
            return runOneShot(op::kCopc, path, out, params, progress);
        }

        json GdalUtilHelper::buildTrack(const fs::path &path, const fs::path &out, const json &params,
                                        const ProgressCallback &progress)
        {
            return runOneShot(op::kTrack, path, out, params, progress);
        }

        void GdalUtilHelper::buildVector(const fs::path &path, const fs::path &out, const json &params,
                                         const ProgressCallback &progress)
        {
            runOneShot(op::kVector, path, out, params, progress);
        }

        void GdalUtilHelper::sampleCloud(const fs::path &path, const fs::path &out, const json &params,
                                         const ProgressCallback &progress)
        {
            runOneShot(op::kSampleCloud, path, out, params, progress);
        }

        // ---- one-shot requests

        namespace
        {
            // What the lines of a `--request` process say: progress, and the response. Anything
            // else is a message of a library, which the process runner keeps in its output tail.
            class OneShotOutput
            {
              public:
                explicit OneShotOutput(const ProgressCallback &progress) : progress_(progress) {}

                void onLine(const std::string &line)
                {
                    if (const auto fraction = decodeProgress(line))
                    {
                        if (progress_)
                            progress_(*fraction);
                        return;
                    }
                    try
                    {
                        if (auto response = responseOfOutputLine(line))
                            response_ = std::move(*response);
                    }
                    catch (const ProtocolError &e)
                    {
                        LOGW << kGdalUtilName << " wrote a response that is not valid: " << e.what();
                    }
                }

                const std::optional<Response> &response() const { return response_; }

              private:
                const ProgressCallback &progress_;
                std::optional<Response> response_;
            };
        } // namespace

        json GdalUtilHelper::operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                                     const ProgressCallback &progress)
        {
            if (!isHelperOperation(op))
                throw std::logic_error(std::string("not an operation of the helper: ") + op);
            return runOneShot(op, path, out, params, progress, OneShot::Operation);
        }

        std::string GdalUtilHelper::checkOneShotVersion(const process::IProcessRunner &runner,
                                                        const fs::path &program) const
        {
            const std::string where = "Cannot use " + std::string(kGdalUtilName) + " at " + io::toUtf8(program) + ": ";
            process::Options versionRun;
            versionRun.envOverrides = helperEnvironment();
            versionRun.idleTimeout = options_.versionTimeout;
            versionRun.maxRuntime = options_.versionTimeout;
            const process::Result version = runner.run(program, {"--version"}, versionRun);
            // A run that did not end by itself with 0 (it timed out, was killed or failed) printed
            // what it printed until then: what happened to it is the answer, not its output
            if (!version.success())
            {
                cancel::throwIfCanceled();
                throw HelperUnavailableException(where + "its --version " +
                                                 version.failureText(kVersionOutputInMessage));
            }
            const helper::VersionVerdict verdict = acceptVersion(version.outputTail);
            if (!verdict.accepted)
                throw HelperUnavailableException(where + verdict.text);
            return verdict.text;
        }

        json GdalUtilHelper::runOneShot(const char *op, const fs::path &path, const fs::path &out, json params,
                                        const ProgressCallback &progress, OneShot kind)
        {
            const process::IProcessRunner &runner =
                options_.runner != nullptr ? *options_.runner : process::systemProcessRunner();

            cancel::throwIfCanceled();

            const fs::path program = options_.locate ? options_.locate() : locateByTool();
            if (program.empty())
                throw HelperUnavailableException(missingProgramMessage());

            // The version check the pool makes for its helpers (another protocol major is a program
            // this client does not understand), once for the program file, whichever of the two
            // asked first
            verified_->version(program, [&](const fs::path &p) { return checkOneShotVersion(runner, p); });

            Request request;
            request.id = nextId_++;
            request.op = op;
            request.path = absolutePath(path);
            request.out = absolutePath(out);
            request.params = std::move(params);

            OneShotOutput output(progress);
            process::Options run;
            run.envOverrides = buildEnvironment(request.params);
            run.maxRuntime = tools::toolMaxRuntime(kGdalUtilMaxSecondsEnv, kGdalUtilDefaultMaxRuntime);
            run.onOutputLine = [&output](const std::string &line) { output.onLine(line); };
            const process::Result result = runner.run(program, {"--request", encodeRequest(request)}, run);

            if (output.response() && output.response()->id == std::optional<int64_t>(request.id))
            {
                if (!output.response()->ok)
                {
                    // A build that runs out of space is retried when there is some again, as
                    // every build reports it
                    if (kind == OneShot::Build && output.response()->error == ErrorCode::NoSpace)
                    {
                        logFailure(op, path, ErrorCode::NoSpace, output.response()->message);
                        throw RetryableBuildException(output.response()->message, RetryableBuildReason::NoSpaceOnDevice);
                    }
                    raiseFailure(op, path, *output.response());
                }
                return output.response()->result;
            }

            // No response: the process did not run, was killed, or ended on its own
            if (!result.started)
                throw HelperUnavailableException("Cannot run " + std::string(kGdalUtilName) + " at " +
                                                 io::toUtf8(program) + ": " + result.describe());
            std::string text = result.failureText(300);
            if (text.empty())
                text = std::string(kGdalUtilName) + " ended without a response";
            if (result.timedOut)
            {
                // A process that printed nothing for the idle time hung; one that ran for its whole
                // maximum is a build that did not finish
                logFailure(op, path, ErrorCode::Timeout, text);
                if (kind == OneShot::Operation || (run.maxRuntime.count() > 0 && result.duration >= run.maxRuntime))
                    throw RasterNotReadException(ErrorCode::Timeout, text);
                throw RetryableBuildException(text, RetryableBuildReason::IdleTimeout);
            }
            raiseFailure(op, path, limitSignal(result.termSignal) ? ErrorCode::Limit : ErrorCode::Crashed, text);
        }

        std::vector<RasterShape> rasterShapesOf(const std::vector<fs::path> &rasters, bool xmp)
        {
            if (rasters.empty())
                return {};
            RasterShapesParams params;
            params.inputs = rasters;
            params.xmp = xmp;
            const json result =
                rasterHelper().operate(op::kRasterShapes, rasters.front(), fs::path(), toJson(params), ProgressCallback());
            return rasterShapesFromJson(result, rasters.size());
        }

        std::vector<CrsProbeFile> crsProbeOf(const std::vector<fs::path> &rasters, const std::vector<std::string> &crs,
                                             bool traces, bool companions, bool candidates)
        {
            if (rasters.empty())
                return {};
            CrsProbeParams params;
            params.inputs = rasters;
            params.crs = crs;
            params.traces = traces;
            params.companions = companions;
            params.candidates = candidates;
            const json result =
                rasterHelper().operate(op::kCrsProbe, rasters.front(), fs::path(), toJson(params), ProgressCallback());
            return crsProbeFromJson(result, rasters.size(), crs.size());
        }

        SetCrsResult setCrsOf(const fs::path &file, const fs::path &out, const std::string &crs)
        {
            SetCrsParams params;
            params.crs = crs;
            return setCrsResultFromJson(rasterHelper().operate(op::kSetCrs, file, out, toJson(params), ProgressCallback()));
        }

        void ProgressLog::operator()(double fraction)
        {
            const int pct = static_cast<int>(fraction * 100.0);
            int previous = last_.load();
            if ((previous < 0 || pct / 5 != previous / 5) && last_.compare_exchange_strong(previous, pct))
            {
                LOGD << what_ << " progress: " << pct << "%";
            }
        }

        // ---- the helper of the process

        namespace
        {
            // The helper a ScopedRasterHelper installed, nullptr for the default
            std::atomic<IRasterHelper *> g_override{nullptr};
        } // namespace

        IRasterHelper &rasterHelper()
        {
            if (IRasterHelper *helper = g_override.load(std::memory_order_acquire))
                return *helper;
            return GdalUtilHelper::instance();
        }

        ScopedRasterHelper::ScopedRasterHelper(IRasterHelper &helper)
            : previous_(g_override.exchange(&helper, std::memory_order_acq_rel))
        {
        }

        ScopedRasterHelper::~ScopedRasterHelper()
        {
            g_override.store(previous_, std::memory_order_release);
        }

        size_t closeRasterHelpers()
        {
            return GdalUtilHelper::shutdownInstance();
        }

        // ---- probing

        const ProbeOutcome &probeFile(FingerprintContext &ctx, const fs::path &path, const ProbeParams &params)
        {
            if (ctx.probe && ctx.probe->kind == params.kind && ctx.probe->path == path)
                return *ctx.probe;

            auto outcome = std::make_shared<ProbeOutcome>();
            outcome->kind = params.kind;
            outcome->path = path;
            try
            {
                outcome->result = rasterHelper().probe(path, params);
            }
            catch (const RasterNotReadException &e)
            {
                outcome->notRead = params.kind == ProbeKind::Video ? videoFailureReason(e.code()) : e.what();
            }
            catch (const RasterOpException &e)
            {
                // A video that cannot be read never stops the pass over the files, and says so in its
                // entry whatever the failure was
                if (params.kind == ProbeKind::Video)
                {
                    LOGW << "Cannot read the video " << io::toUtf8(path) << ": " << e.what();
                    outcome->notRead = videoFailureReason(e.code());
                }
                // GDAL cannot open it, or the policy refuses it: not a failure of the helper
                else if (e.code() == ErrorCode::Internal)
                    throw;
                else
                    LOGD << "Cannot read " << io::toUtf8(path) << ": " << e.what();
            }
            ctx.probe = std::move(outcome);
            return *ctx.probe;
        }

        const ProbeOutcome &probeFile(FingerprintContext &ctx, const fs::path &path)
        {
            const ProbeParams raster;
            return probeFile(ctx, path, raster);
        }

        // ---- thumbnails

        bool looksLikeThumbnail(const std::string &bytes)
        {
            // "RIFF", the size of the rest of the file (little endian), "WEBP"
            if (bytes.size() < 12 || bytes.size() > kMaxThumbnailBytes)
                return false;
            if (std::memcmp(bytes.data(), "RIFF", 4) != 0 || std::memcmp(bytes.data() + 8, "WEBP", 4) != 0)
                return false;
            uint64_t declared = 0;
            for (int i = 3; i >= 0; i--)
                declared = (declared << 8) | static_cast<unsigned char>(bytes[4 + i]);
            return declared + 8 == bytes.size();
        }

        namespace
        {
            // The sink of a download: the bytes go to the file until there would be more than
            // `maxBytes`, when it fails (and with it the transfer) and says why
            class CappedFileSink : public std::streambuf
            {
              public:
                CappedFileSink(const fs::path &target, uint64_t maxBytes)
                    : file_(target, std::ios::binary), maxBytes_(maxBytes)
                {
                }

                bool exceeded() const { return exceeded_; }
                // Whether every byte reached the file, once it is closed
                bool close()
                {
                    file_.close();
                    return !file_.fail();
                }

              protected:
                std::streamsize xsputn(const char *data, std::streamsize count) override
                {
                    if (count < 0 || static_cast<uint64_t>(count) > maxBytes_ - written_)
                    {
                        exceeded_ = true;
                        return 0;
                    }
                    file_.write(data, count);
                    if (!file_)
                        return 0;
                    written_ += static_cast<uint64_t>(count);
                    return count;
                }
                int_type overflow(int_type c) override
                {
                    if (traits_type::eq_int_type(c, traits_type::eof()))
                        return traits_type::not_eof(c);
                    const char ch = traits_type::to_char_type(c);
                    return xsputn(&ch, 1) == 1 ? c : traits_type::eof();
                }

              private:
                std::ofstream file_;
                uint64_t maxBytes_;
                uint64_t written_ = 0;
                bool exceeded_ = false;
            };
        } // namespace

        void downloadInput(const std::string &url, const fs::path &target, uint64_t maxBytes)
        {
            bool written = false;
            bool announcedTooLarge = false;
            bool exceeded = false;
            HttpResponse response;
            {
                CappedFileSink buffer(target, maxBytes);
                std::ostream sink(&buffer);
                HttpRequest request;
                request.url = url;
                // The length the server announces stops the transfer before the body comes
                request.progress = [maxBytes, &announcedTooLarge](const HttpProgress &progress) {
                    announcedTooLarge = progress.downloadTotal > maxBytes;
                    return !announcedTooLarge;
                };
                response = defaultHttpClient().download(request, sink);
                exceeded = announcedTooLarge || buffer.exceeded();
                // A disk-full or I/O failure stops the transfer, and also shows on the stream state
                written = buffer.close() && !sink.fail();
            }
            if (exceeded)
            {
                io::assureIsRemoved(target);
                throw NetException("Cannot download " + url + ": it is larger than the " + std::to_string(maxBytes) +
                                   " bytes a remote file may have");
            }
            if (!written || response.hasTransportError() || response.status < 200 || response.status >= 300)
            {
                io::assureIsRemoved(target);
                throw NetException("Cannot download " + url + " (HTTP " + std::to_string(response.status) + "): " +
                                   (written ? response.transportMessage : std::string("write error")));
            }
        }

        std::string urlFileExtension(const std::string &url)
        {
            std::string_view path(url);
            path = path.substr(0, path.find_first_of("?#"));
            if (const auto scheme = path.find("://"); scheme != std::string_view::npos)
            {
                // The authority ("host:port") is no part of the path
                const auto pathStart = path.find('/', scheme + 3);
                path = pathStart == std::string_view::npos ? std::string_view() : path.substr(pathStart);
            }
            const std::string_view name = path.substr(path.find_last_of('/') + 1);
            const auto dot = name.find_last_of('.');
            if (dot == std::string_view::npos || dot == 0)
                return "";
            const std::string_view extension = name.substr(dot + 1);
            if (extension.empty() || extension.size() > 16 ||
                !std::all_of(extension.begin(), extension.end(), [](char c) { return str::isAlnumChar(c); }))
                return "";
            return "." + std::string(extension);
        }

        namespace
        {
            // The content of the file the helper wrote: a regular file (not a link to another one)
            // of a size a thumbnail can have
            std::string readHelperOutput(const fs::path &file)
            {
                std::error_code ec;
                const auto status = fs::symlink_status(file, ec);
                if (ec || status.type() != fs::file_type::regular)
                    throw GDALException(std::string(kGdalUtilName) + " wrote no thumbnail file");
                const auto size = fs::file_size(file, ec);
                if (ec || size == 0 || size > kMaxThumbnailBytes)
                    throw GDALException(std::string(kGdalUtilName) + " wrote a thumbnail of " +
                                        (ec ? std::string("unknown size") : std::to_string(size) + " bytes") +
                                        ", which is not one");
                std::ifstream in(file, std::ios::binary);
                std::string bytes(static_cast<size_t>(size), '\0');
                in.read(bytes.data(), static_cast<std::streamsize>(size));
                if (in.gcount() != static_cast<std::streamsize>(size))
                    throw GDALException(std::string("Cannot read the thumbnail ") + io::toUtf8(file));
                return bytes;
            }
        } // namespace

        std::string renderThumbnailWebp(const fs::path &path, const ThumbnailParams &params)
        {
            if (params.size <= 0)
                throw InvalidArgsException("thumbSize must be greater than 0");

            // In the temp folder of the system, not in the thumbnail cache: the destination of a
            // thumbnail is whatever the caller names (and the memory API has none), and the copy
            // into it is made by the caller as any thumbnail is written (atomically)
            const io::ScopedTempDir request = raster::makePrivateFolder(fs::temp_directory_path(), tempnames::kThumbnail);

            fs::path input = path;
            const std::string utf8 = io::toUtf8(path);
            if (io::isNetworkPath(utf8))
            {
                // The helper reads files, never the network
                input = request.path() / io::fromUtf8("input" + urlFileExtension(utf8));
                downloadInput(utf8, input);
            }

            // The helper reads no tags: what they say of the file goes in the request. Those of a
            // video are not read: its thumbnail is the picture it keeps, which no formula colours
            ThumbnailParams sent = params;
            if (needsThermalTags(sent) && !isVideoFile(input))
                sent.thermalTags = hasThermalTags(io::toUtf8(input));

            const io::ScopedTempDir outputFolder = raster::makePrivateFolder(request.path(), "out-");
            const fs::path output = outputFolder.path() / "thumbnail.webp";
            rasterHelper().thumbnail(input, output, sent);

            return readHelperWebp(output, utf8);
        }

        std::string readHelperWebp(const fs::path &file, const std::string &source)
        {
            std::string bytes = readHelperOutput(file);
            if (!looksLikeThumbnail(bytes))
            {
                LOGW << kGdalUtilName << " thumbnail of " << source << " is not a WebP file; it is dropped";
                throw GDALException(std::string(kGdalUtilName) + " wrote a file that is not a thumbnail");
            }
            return bytes;
        }

        bool looksLikeTile(const std::string &bytes, ImageFormat format)
        {
            if (bytes.size() > kMaxThumbnailBytes)
                return false;
            switch (format)
            {
            case ImageFormat::Png:
                return bytes.size() > 8 && std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0;
            case ImageFormat::Jpeg:
                return bytes.size() > 3 && std::memcmp(bytes.data(), "\xff\xd8\xff", 3) == 0;
            case ImageFormat::Webp:
                return looksLikeThumbnail(bytes);
            }
            return false;
        }

        std::string readHelperTile(const fs::path &file, ImageFormat format, const std::string &source)
        {
            std::string bytes = readHelperOutput(file);
            if (!looksLikeTile(bytes, format))
            {
                LOGW << kGdalUtilName << " tile of " << source << " is not a " << imageFormatExtension(format)
                     << " file; it is dropped";
                throw GDALException(std::string(kGdalUtilName) + " wrote a file that is not a tile");
            }
            return bytes;
        }

    } // namespace raster
} // namespace ddb

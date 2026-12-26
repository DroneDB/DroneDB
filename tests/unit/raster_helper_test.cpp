/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The host side of the raster helper (raster_helper.h), on a stand-in for gdal-util that answers
// and breaks the way the name of the file in a request says (tests/helpers/fake_gdal_helper.cpp):
// what the index and the thumbnails do with each way a helper can fail, that the host survives
// all of them, which program the pool runs, that no helper outlives the shutdown, the version
// rule, cancellation, one probe request per file, a thumbnail that is not an image never reaching
// its destination, and the one-shot builds against a stand-in for the process runner. Waits are
// bounded deadlines, never sleeps used for synchronization.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "raster_input.h"
#include "build_budget.h"
#include "build_layout.h"
#include "cancellation.h"
#include "cpl_conv.h"
#include "cog.h"
#include "dbops.h"
#include "entry.h"
#include "entry_handler.h"
#include "exif_metadata.h"
#include "exif_tag_builders.h"
#include "exceptions.h"
#include "geoproject.h"
#include "fs.h"
#include "gtest/gtest.h"
#include "mio.h"
#include "parallel.h"
#include "pointcloud.h"
#include "process_runner.h"
#include "raster_artefacts.h"
#include "raster_helper.h"
#include "raster_ops.h"
#include "raster_test_utils.h"
#include "tilers_raster.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "thumbs.h"
#include "userprofile.h"
#include "utils.h"
#include "vector.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace
{
    using namespace ddb;
    using namespace ddb::raster;
    using std::chrono::milliseconds;
    using std::chrono::seconds;
    using Clock = std::chrono::steady_clock;

    constexpr seconds kPatience(30);
    // A deadline no test reaches: a request given it that ends within kPatience was ended by
    // something else (a cancellation), however loaded the machine is
    constexpr seconds kFarDeadline = 4 * kPatience;

    fs::path fakePath()
    {
        return io::getExeFolderPath() / DDB_FAKE_GDAL_HELPER_NAME;
    }

    // A client of the fake helper with room for two helpers and short deadlines, so a helper that
    // hangs costs the test a second and a half. A conversion hangs only where the test cancels it:
    // its deadline is one the test never reaches
    GdalUtilHelperOptions fakeOptions()
    {
        GdalUtilHelperOptions options;
        options.locate = [] { return fakePath(); };
        options.limit = [] { return size_t{2}; };
        options.probeTimeout = milliseconds(1500);
        options.thumbnailTimeout = milliseconds(1500);
        options.conversionTimeout = kFarDeadline;
        return options;
    }

    // Whether a process is running (not a zombie), by the id a helper had
    bool processAlive(unsigned long pid)
    {
#ifdef _WIN32
        HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
            return false;
        const bool running = WaitForSingleObject(handle, 0) == WAIT_TIMEOUT;
        CloseHandle(handle);
        return running;
#elif defined(__linux__)
        std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
        std::string line;
        if (!std::getline(stat, line))
            return false;
        // "<pid> (<name>) <state> ...": the name may hold spaces and parentheses
        const size_t close = line.rfind(')');
        return close != std::string::npos && close + 2 < line.size() && line[close + 2] != 'Z' &&
               line[close + 2] != 'X';
#else
        return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
    }

    // Waits until the process is gone (killed, then reaped by its parent)
    bool goneBy(unsigned long pid, Clock::time_point deadline)
    {
        while (processAlive(pid))
        {
            if (Clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(milliseconds(10));
        }
        return true;
    }

    bool goneWithin(unsigned long pid, seconds limit)
    {
        return goneBy(pid, Clock::now() + limit);
    }

    std::vector<std::string> linesOf(const fs::path &file)
    {
        std::vector<std::string> lines;
        std::ifstream in(file);
        for (std::string line; std::getline(in, line);)
            lines.push_back(line);
        return lines;
    }

    // The requests the fake logged for files with this name ("<pid> <op> <name>")
    std::vector<std::string> requestsFor(const fs::path &log, const std::string &op, const std::string &name)
    {
        std::vector<std::string> found;
        for (const auto &line : linesOf(log))
            if (line.size() > op.size() + name.size() + 2 &&
                line.compare(line.size() - op.size() - name.size() - 1, op.size() + name.size() + 1, op + " " + name) == 0)
                found.push_back(line);
        return found;
    }

    // A test thread that cancels `token` once the helper has a request for `name` (its log line is
    // written when it reads one), and remembers when
    class CancelOnRequest
    {
      public:
        CancelOnRequest(const fs::path &log, const char *operation, const char *name, cancel::TokenRef token)
            : thread_([this, log, operation, name, token] {
                  const auto deadline = Clock::now() + kPatience;
                  while (requestsFor(log, operation, name).empty() && Clock::now() < deadline)
                      std::this_thread::sleep_for(milliseconds(5));
                  canceledAt_ = Clock::now().time_since_epoch().count();
                  token.get()->cancel("canceled by the test");
              })
        {
        }
        ~CancelOnRequest() { join(); }

        // When the token was canceled; joins the thread first
        Clock::time_point canceledAt()
        {
            join();
            return Clock::time_point(Clock::duration(canceledAt_.load()));
        }

      private:
        void join()
        {
            if (thread_.joinable())
                thread_.join();
        }

        std::atomic<Clock::rep> canceledAt_{0};
        std::thread thread_;
    };

    std::string readFile(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    // A dataset folder of files the fake knows by name, a request log, and the client of the
    // process pointed at the fake
    class RasterHelperTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(
                std::string("RasterHelper.") + ::testing::UnitTest::GetInstance()->current_test_info()->name(), true);
            root_ = area_->getFolder("ds");
            log_ = area_->getPath("requests.log");
            logGuard_ = std::make_unique<EnvVarGuard>("DDB_FAKE_GDAL_LOG", io::toUtf8(log_));
            helper_ = std::make_unique<GdalUtilHelper>(fakeOptions());
            scope_ = std::make_unique<ScopedRasterHelper>(*helper_);
        }

        void TearDown() override
        {
            scope_.reset();
            helper_.reset();
        }

        fs::path touch(const std::string &name)
        {
            const fs::path file = root_ / name;
            std::ofstream(file, std::ios::binary) << "content of " << name;
            return file;
        }

        Entry parse(const std::string &name)
        {
            Entry entry;
            parseEntry(touch(name), root_, entry, false);
            return entry;
        }

        static std::string warningOf(const Entry &entry)
        {
            return entry.properties.is_object() ? entry.properties.value("warning", "") : std::string();
        }

        std::unique_ptr<TestArea> area_;
        fs::path root_;
        fs::path log_;
        std::unique_ptr<EnvVarGuard> logGuard_;
        std::unique_ptr<GdalUtilHelper> helper_;
        std::unique_ptr<ScopedRasterHelper> scope_;
    };

    // ------------------------------------------------------------------ the probe, as the index uses it

    TEST_F(RasterHelperTest, aGeoRasterEntryIsMadeFromTheResponseOfTheHelper)
    {
        const Entry entry = parse("ok.tif");
        EXPECT_EQ(entry.type, EntryType::GeoRaster);
        EXPECT_EQ(entry.properties.at("width"), 10);
        EXPECT_EQ(entry.properties.at("height"), 20);
        EXPECT_EQ(entry.properties.at("bands").size(), 1u);
        EXPECT_EQ(entry.properties.at("geotransform").size(), 6u);
        EXPECT_NE(entry.properties.at("projection").get<std::string>().find("WGS 84"), std::string::npos);
        EXPECT_EQ(entry.polygon_geom.points.size(), 5u);
        EXPECT_EQ(entry.point_geom.points.size(), 1u);
        EXPECT_TRUE(warningOf(entry).empty());
    }

    TEST_F(RasterHelperTest, aRasterWithoutProjectionIsAnImage)
    {
        const Entry entry = parse("plain.tif");
        EXPECT_EQ(entry.type, EntryType::Image);
        EXPECT_TRUE(entry.polygon_geom.empty());
        EXPECT_TRUE(warningOf(entry).empty());
    }

    TEST_F(RasterHelperTest, aVectorEntryIsMadeFromTheResponseOfTheHelper)
    {
        const Entry entry = parse("ok.geojson");
        EXPECT_EQ(entry.type, EntryType::Vector);
        ASSERT_TRUE(entry.properties.contains("vector"));
        EXPECT_EQ(entry.properties.at("vector").at("driver"), "GeoJSON");
        EXPECT_EQ(entry.polygon_geom.points.size(), 5u);
        EXPECT_TRUE(warningOf(entry).empty());
    }

    TEST_F(RasterHelperTest, oneProbeRequestServesTheDetectionAndTheMetadataOfAFile)
    {
        // A GeoRaster is detected by the Image handler and parsed by the GeoRaster handler: both
        // need the probe
        parse("ok.tif");
        EXPECT_EQ(requestsFor(log_, "probe", "ok.tif").size(), 1u);

        // An image GDAL knows no projection of is probed by the detection only
        parse("plain.tif");
        EXPECT_EQ(requestsFor(log_, "probe", "plain.tif").size(), 1u);

        // A file the helper could not read: the detection asked, the entry kept the answer
        parse("crash.tif");
        EXPECT_EQ(requestsFor(log_, "probe", "crash.tif").size(), 1u);

        parse("ok.geojson");
        EXPECT_EQ(requestsFor(log_, "probe", "ok.geojson").size(), 1u);
    }

    TEST_F(RasterHelperTest, theContextAnswersFromItsProbeOnlyForTheSameFileAndKind)
    {
        const fs::path first = touch("ok.tif");
        const fs::path second = touch("plain.tif");
        FingerprintContext ctx;

        const ProbeParams params;
        const ProbeOutcome *answer = &probeFile(ctx, first, params);
        EXPECT_EQ(&probeFile(ctx, first, params), answer);
        EXPECT_EQ(requestsFor(log_, "probe", "ok.tif").size(), 1u);

        // Another file, or another kind of probe, asks again
        EXPECT_EQ(probeFile(ctx, second, params).result->type, "Raster");
        EXPECT_EQ(requestsFor(log_, "probe", "plain.tif").size(), 1u);
        ProbeParams vector;
        vector.kind = ProbeKind::Vector;
        EXPECT_EQ(probeFile(ctx, second, vector).result->type, "Vector");
        EXPECT_EQ(requestsFor(log_, "probe", "plain.tif").size(), 2u);
    }

    // ------------------------------------------------------------------ a helper that breaks

    // The helper dies, or its worker reports the limit it hit (theClientMapsEachFailureToItsException has
    // every other way to break: they are the same exception): the host keeps going, the entry is of the
    // type of its extension with a warning, and nothing is an error of the item
    TEST_F(RasterHelperTest, aHelperThatBreaksLeavesTheTypeOfTheExtensionWithAWarning)
    {
        for (const char *mode : {"crash", "limit"})
            for (const auto &[extension, type] : {std::pair(".tif", EntryType::Image), std::pair(".geojson", EntryType::Vector)})
            {
                const std::string name = std::string(mode) + extension;
                SCOPED_TRACE(name);
                Entry entry;
                EXPECT_NO_THROW(parseEntry(touch(name), root_, entry, false));
                EXPECT_EQ(entry.type, type);
                EXPECT_EQ(warningOf(entry).rfind("raster not read: ", 0), 0u) << warningOf(entry);
                EXPECT_GT(warningOf(entry).size(), std::string("raster not read: ").size());
                EXPECT_TRUE(entry.polygon_geom.empty());
            }
    }

    // An entry has one warning: the one about the damaged XMP packet of an image replaces the one about the
    // raster that the helper could not read, and an image whose metadata is fine keeps the raster one
    TEST_F(RasterHelperTest, theWarningAboutTheMetadataOfAnImageReplacesTheOneAboutItsRaster)
    {
        for (const bool xmpDamaged : {false, true})
        {
            SCOPED_TRACE(xmpDamaged ? "damaged packet" : "intact packet");
            testtags::FixedReader reader(
                exif::ImageMetadata(4000, 3000, {}, {testtags::xmpText("Xmp.xmp.Nickname", "Quarry")}, xmpDamaged));
            exif::ScopedMetadataReader scope(reader);

            const Entry entry = parse("crash.tif");
            ASSERT_EQ(entry.type, EntryType::Image);
            if (xmpDamaged)
            {
                EXPECT_EQ(entry.properties.value("warningCode", ""), "xmp-damaged");
                EXPECT_EQ(warningOf(entry), "XMP metadata damaged: 1 field recovered");
            }
            else
            {
                EXPECT_EQ(warningOf(entry).rfind("raster not read: ", 0), 0u) << warningOf(entry);
                EXPECT_FALSE(entry.properties.contains("warningCode"));
            }
        }
    }

    // A formula with no band filter asks the tags of a file whether it is thermal. Those of a video are
    // never read: its thumbnail is the picture it keeps
    TEST_F(RasterHelperTest, theThumbnailOfAVideoReadsNoTagsWhateverFormulaIsAsked)
    {
        class CountingReader : public testtags::FixedReader
        {
          public:
            CountingReader() : FixedReader(exif::ImageMetadata(8, 8, {}, {})) {}
            exif::ReadResult read(const fs::path &file) override
            {
                ++reads;
                return FixedReader::read(file);
            }
            size_t reads = 0;
        };

        ThumbnailParams params;
        params.size = 64;
        params.vis.emplace();
        params.vis->formula = "NDVI";
        for (const auto &[name, reads] : {std::pair("ok.tif", size_t{1}), std::pair("ok.mp4", size_t{0})})
        {
            SCOPED_TRACE(name);
            CountingReader reader;
            exif::ScopedMetadataReader scope(reader);
            EXPECT_FALSE(renderThumbnailWebp(touch(name), params).empty());
            EXPECT_EQ(reader.reads, reads);
        }
    }

    TEST_F(RasterHelperTest, theAddResultHasNoErrorForAFileTheHelperCouldNotRead)
    {
        initIndex(root_.string());
        auto db = ddb::open(root_.string(), true);
        AddOptions options;
        options.stopOnError = false;

        std::vector<std::string> paths;
        for (const char *name : {"crash.tif", "hang.tif", "garbage.tif", "huge.tif", "ok.tif", "crash.geojson"})
            paths.push_back(touch(name).string());

        AddResult result;
        ASSERT_NO_THROW(addToIndexEx(db.get(), paths, options, result));
        EXPECT_TRUE(result.errors.empty());
        EXPECT_EQ(result.entries.size(), paths.size());

        auto query = db->query("SELECT COUNT(*) FROM entries");
        query->fetch();
        EXPECT_EQ(query->getInt(0), static_cast<int>(paths.size()));
    }

    // Whatever the helper failed with, the video is indexed, its entry says that it was not read
    // (without the message of the failure, which can name paths of the server) and a rescan of its
    // path reads it again
    TEST_F(RasterHelperTest, aVideoTheHelperCannotReadIsAVideoWithAWarning)
    {
        initIndex(root_.string());
        auto db = ddb::open(root_.string(), true);
        AddOptions options;
        options.stopOnError = false;

        std::vector<std::string> names = {"crash.mp4", "hang.mov", "limit.mp4", "timeout.m4v", "internal.mp4",
                                          "unreadable.mp4", "ok.mp4", "clip.webm"};
        std::vector<std::string> paths;
        for (const std::string &name : names)
            paths.push_back(touch(name).string());
        AddResult result;
        ASSERT_NO_THROW(addToIndexEx(db.get(), paths, options, result));
        EXPECT_TRUE(result.errors.empty());

        for (const std::string &name : names)
        {
            SCOPED_TRACE(name);
            const auto entry = getEntry(db.get(), name);
            ASSERT_TRUE(entry);
            const bool read = name == "ok.mp4" || name == "clip.webm";
            EXPECT_EQ(entry->type, name == "ok.mp4" ? EntryType::GeoVideo : EntryType::Video);
            EXPECT_EQ(entry->properties.at("hasCover"), false);
            EXPECT_EQ(entry->properties.value("warningCode", ""), read ? "" : "video-not-read");
            if (!read)
            {
                EXPECT_EQ(warningOf(*entry).rfind("video not read: ", 0), 0u) << warningOf(*entry);
                EXPECT_EQ(warningOf(*entry).find(io::toUtf8(root_)), std::string::npos) << warningOf(*entry);
            }
        }
        // Not a format that is read: it never reaches a helper
        EXPECT_TRUE(requestsFor(log_, "probe", "clip.webm").empty());
        EXPECT_EQ(requestsFor(log_, "probe", "ok.mp4").size(), 1u);

        rescanIndex(db.get(), RescanScope{{}, {}, {"crash.mp4"}}, false);
        EXPECT_EQ(requestsFor(log_, "probe", "crash.mp4").size(), 2u);
    }

    // A server that answers that it hit a limit, crashed or ran out of time may end itself right after
    // (the Windows server does after a cpu-time limit): the next request must not meet that process
    TEST_F(RasterHelperTest, aHelperThatAnsweredALimitCrashOrTimeoutServesNoOtherRequest)
    {
        const auto pidOf = [&](const std::string &name) {
            const auto requests = requestsFor(log_, "probe", name);
            EXPECT_EQ(requests.size(), 1u) << name;
            return requests.empty() ? 0ul : std::stoul(requests[0].substr(0, requests[0].find(' ')));
        };

        size_t started = 0;
        for (const char *mode : {"limit", "crashed", "timeout"})
        {
            SCOPED_TRACE(mode);
            const std::string failing = std::string(mode) + ".tif";
            const std::string healthy = std::string("ok-after-") + mode + ".tif";

            EXPECT_THROW(helper_->probe(touch(failing), ProbeParams()), RasterNotReadException);
            EXPECT_EQ(helper_->startedHelpers(), ++started);
            EXPECT_EQ(helper_->idleHelpers(), 0u);
            EXPECT_EQ(helper_->busyHelpers(), 0u);

            EXPECT_NO_THROW(helper_->probe(touch(healthy), ProbeParams()));
            EXPECT_EQ(helper_->startedHelpers(), ++started);
            EXPECT_EQ(helper_->idleHelpers(), 1u);

            const unsigned long failed = pidOf(failing);
            const unsigned long served = pidOf(healthy);
            EXPECT_NE(failed, served);
            EXPECT_TRUE(goneWithin(failed, kPatience)) << "helper " << failed << " still runs";
            EXPECT_TRUE(processAlive(served));
            // The next round starts from a pool without idle helpers
            EXPECT_EQ(helper_->shutdown(), 1u);
        }
    }

    TEST_F(RasterHelperTest, aFileGdalCannotOpenIsTheTypeOfItsExtensionWithoutWarning)
    {
        for (const char *mode : {"unreadable", "policy"})
        {
            SCOPED_TRACE(mode);
            const Entry raster = parse(std::string(mode) + ".tif");
            EXPECT_EQ(raster.type, EntryType::Image);
            EXPECT_TRUE(warningOf(raster).empty());

            const Entry vector = parse(std::string(mode) + ".geojson");
            EXPECT_EQ(vector.type, EntryType::Vector);
            EXPECT_TRUE(warningOf(vector).empty());
            EXPECT_TRUE(vector.polygon_geom.empty());
        }
    }

    TEST_F(RasterHelperTest, aFailureOfTheHelperItselfIsAnItemErrorForARasterAndAWarningForAVector)
    {
        Entry raster;
        EXPECT_THROW(parseEntry(touch("internal.tif"), root_, raster, false), GDALException);

        const Entry vector = parse("internal.geojson");
        EXPECT_EQ(vector.type, EntryType::Vector);
        EXPECT_EQ(warningOf(vector).rfind("vector parse failed: ", 0), 0u) << warningOf(vector);
    }

    TEST_F(RasterHelperTest, aFullDeviceIsAnItemErrorOfTheFileSystem)
    {
        Entry raster;
        try
        {
            parseEntry(touch("nospace.tif"), root_, raster, false);
            FAIL() << "no exception";
        }
        catch (const FSException &e)
        {
            EXPECT_EQ(e.code(), std::make_error_code(std::errc::no_space_on_device));
        }
        Entry vector;
        EXPECT_THROW(parseEntry(touch("nospace.geojson"), root_, vector, false), FSException);

        initIndex(root_.string());
        auto db = ddb::open(root_.string(), true);
        AddOptions options;
        options.stopOnError = false;
        AddResult result;
        addToIndexEx(db.get(), {(root_ / "nospace.tif").string()}, options, result);
        ASSERT_EQ(result.errors.size(), 1u);
        EXPECT_EQ(result.errors[0].code, "FS");
    }

    // A point cloud the helper cannot read is the failure of a point cloud, as when libddb read the clouds
    // with PDAL: a PDALException, and the add error "PDAL", which a client takes for content it cannot read
    TEST_F(RasterHelperTest, aPointCloudTheHelperCannotReadIsAnItemErrorOfPdal)
    {
        Entry cloud;
        EXPECT_THROW(parseEntry(touch("unreadable.laz"), root_, cloud, false), PDALException);

        initIndex(root_.string());
        auto db = ddb::open(root_.string(), true);
        AddOptions options;
        options.stopOnError = false;
        AddResult result;
        addToIndexEx(db.get(), {(root_ / "unreadable.laz").string()}, options, result);
        ASSERT_EQ(result.errors.size(), 1u);
        EXPECT_EQ(result.errors[0].code, "PDAL");
    }

    TEST_F(RasterHelperTest, theClientMapsEachFailureToItsException)
    {
        const auto codeOf = [&](const std::string &name) {
            try
            {
                helper_->probe(touch(name), ProbeParams());
            }
            catch (const RasterOpException &e)
            {
                return std::string("op:") + toString(e.code());
            }
            catch (const RasterNotReadException &e)
            {
                return std::string("notread:") + toString(e.code());
            }
            catch (const FSException &)
            {
                return std::string("fs");
            }
            return std::string("none");
        };
        EXPECT_EQ(codeOf("unreadable.tif"), "op:unreadable");
        EXPECT_EQ(codeOf("policy.tif"), "op:policy");
        EXPECT_EQ(codeOf("internal.tif"), "op:internal");
        EXPECT_EQ(codeOf("limit.tif"), "notread:limit");
        EXPECT_EQ(codeOf("crashed.tif"), "notread:crashed");
        EXPECT_EQ(codeOf("timeout.tif"), "notread:timeout");
        EXPECT_EQ(codeOf("nospace.tif"), "fs");
        // The host's own detection of a broken helper: it dies, never answers, answers what is not JSON, a
        // line over the limit, the id of another request or a result the protocol does not allow
        EXPECT_EQ(codeOf("crash.tif"), "notread:crashed");
        EXPECT_EQ(codeOf("hang.tif"), "notread:timeout");
        EXPECT_EQ(codeOf("garbage.tif"), "notread:crashed");
        EXPECT_EQ(codeOf("huge.tif"), "notread:crashed");
        EXPECT_EQ(codeOf("wrongid.tif"), "notread:crashed");
        EXPECT_EQ(codeOf("badresult.tif"), "notread:crashed");
        EXPECT_EQ(codeOf("ok.tif"), "none");
    }

    // ------------------------------------------------------------------ the program, the version, shutdown

    TEST_F(RasterHelperTest, theProgramIsStartedWithTheEnvironmentOfAWorker)
    {
        const fs::path envLog = area_->getPath("env.log");
        EnvVarGuard guard("DDB_FAKE_GDAL_ENV_LOG", io::toUtf8(envLog));
        parse("ok.tif");
        const auto lines = linesOf(envLog);
        ASSERT_EQ(lines.size(), 2u);
        EXPECT_NE(lines[0].find("MALLOC_ARENA_MAX=2"), std::string::npos) << lines[0];
        EXPECT_NE(lines[1].find("PROJ_NETWORK=OFF"), std::string::npos) << lines[1];
    }

    TEST_F(RasterHelperTest, theEnvironmentVariableNamesTheProgramThePoolRuns)
    {
        EnvVarGuard guard("DDB_GDAL_UTIL_PATH", io::toUtf8(fakePath()));
        const fs::path versionLog = area_->getPath("version.log");
        EnvVarGuard versionGuard("DDB_FAKE_GDAL_VERSION_LOG", io::toUtf8(versionLog));

        // The default locate: tools::findTool("gdal-util", "DDB_GDAL_UTIL_PATH")
        GdalUtilHelper byEnvironment;
        const ProbeResult result = byEnvironment.probe(touch("ok.tif"), ProbeParams());
        EXPECT_EQ(result.type, "GeoRaster");

        // Only the stand-in answers "ok.tif" with a canned result and logs it
        EXPECT_EQ(requestsFor(log_, "probe", "ok.tif").size(), 1u);
        EXPECT_EQ(linesOf(versionLog).size(), 1u);
        byEnvironment.shutdown();
    }

    TEST_F(RasterHelperTest, noHelperProcessIsLeftAfterTheHelpersAreClosed)
    {
        EnvVarGuard guard("DDB_GDAL_UTIL_PATH", io::toUtf8(fakePath()));
        scope_.reset(); // the helper of the process, not the one of the fixture

        const ProbeResult result = rasterHelper().probe(touch("ok.tif"), ProbeParams());
        EXPECT_EQ(result.type, "GeoRaster");

        GdalUtilHelper &instance = GdalUtilHelper::instance();
        const std::vector<unsigned long> pids = instance.idleHelperPids();
        ASSERT_FALSE(pids.empty());
        for (const auto pid : pids)
            EXPECT_TRUE(processAlive(pid));

        EXPECT_GE(closeRasterHelpers(), pids.size());
        for (const auto pid : pids)
            EXPECT_TRUE(goneWithin(pid, kPatience)) << "helper " << pid << " still runs";
        EXPECT_TRUE(instance.idleHelperPids().empty());
    }

    TEST_F(RasterHelperTest, aMissingProgramStopsTheBatch)
    {
        GdalUtilHelperOptions options = fakeOptions();
        options.locate = [] { return fs::path(); };
        GdalUtilHelper missing(options);
        ScopedRasterHelper scope(missing);

        EXPECT_THROW(missing.probe(touch("ok.tif"), ProbeParams()), HelperUnavailableException);

        initIndex(root_.string());
        auto db = ddb::open(root_.string(), true);
        AddOptions addOptions;
        addOptions.stopOnError = false;
        AddResult result;
        EXPECT_THROW(addToIndexEx(db.get(), {touch("ok.tif").string(), touch("ok.geojson").string()}, addOptions, result),
                     HelperUnavailableException);
    }

    TEST_F(RasterHelperTest, aProtocolOfAnotherMajorVersionStopsTheBatch)
    {
        EnvVarGuard guard("DDB_FAKE_GDAL_PROTOCOL", "2.0");
        try
        {
            helper_->probe(touch("ok.tif"), ProbeParams());
            FAIL() << "no exception";
        }
        catch (const HelperUnavailableException &e)
        {
            EXPECT_NE(std::string(e.what()).find("protocol 2.0"), std::string::npos) << e.what();
        }
        EXPECT_EQ(helper_->idleHelpers(), 0u);

        initIndex(root_.string());
        auto db = ddb::open(root_.string(), true);
        AddOptions options;
        options.stopOnError = false;
        AddResult result;
        EXPECT_THROW(addToIndexEx(db.get(), {touch("ok.tif").string()}, options, result), HelperUnavailableException);
    }

    // ------------------------------------------------------------------ cancellation

    TEST_F(RasterHelperTest, aCallerWhoseWorkIsCanceledSendsNothing)
    {
        const fs::path input = touch("ok.tif");
        auto token = cancel::TokenRef::adopt(cancel::Token::create());
        token.get()->cancel("canceled by the test");
        cancel::ScopedThreadToken scope(token);

        EXPECT_THROW(helper_->probe(input, ProbeParams()), CanceledException);
        EXPECT_THROW(helper_->thumbnail(input, area_->getPath("t.webp"), {64, std::nullopt}), CanceledException);
        EXPECT_THROW(renderThumbnailWebp(input, {64, std::nullopt}), CanceledException);
        EXPECT_EQ(helper_->requestsSent(), 0u);
        EXPECT_EQ(helper_->startedHelpers(), 0u);
    }

    // ------------------------------------------------------------------ normalized copies

    // The folders of the requests that are left in the cache of the test
    std::vector<fs::path> requestFolders()
    {
        std::vector<fs::path> folders;
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator(raster::requestsDir(), ec))
            folders.push_back(entry.path());
        return folders;
    }

    // The cache (and the folders of the requests) is the one of the test
    class RasterNormalizeTest : public RasterHelperTest
    {
      protected:
        void SetUp() override
        {
            RasterHelperTest::SetUp();
            config_ = std::make_unique<ScopedProcessConfig>(json{{"cacheDir", io::toUtf8(area_->getPath("cache"))}}.dump());
        }

        void TearDown() override
        {
            config_.reset();
            RasterHelperTest::TearDown();
        }

        std::unique_ptr<ScopedProcessConfig> config_;
    };

    TEST_F(RasterNormalizeTest, aCopyThatIsNoGeoTiffIsNeverRead)
    {
        const fs::path input = touch("garbagetif.jpg");
        try
        {
            inputFileFor(input);
            FAIL() << "no exception";
        }
        catch (const GDALException &e)
        {
            EXPECT_NE(std::string(e.what()).find("not a GeoTIFF"), std::string::npos) << e.what();
        }
        EXPECT_TRUE(requestFolders().empty()) << "the folder of the request stays";
    }

    TEST_F(RasterNormalizeTest, theFailuresOfTheHelperOpenAsAMissingRasterOrAreThrown)
    {
        // A raster GDAL cannot open or the policy refuses: as for any file GDAL does not read
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(touch("unreadable.jpg"))));
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(touch("policy.jpg"))));
        EXPECT_THROW(inputFileFor(touch("unreadable2.jpg")), RasterOpException);
        // A raster the helper could not read within its limits, a full device and a broken helper are not
        EXPECT_THROW(tilers::Raster::openInput(io::toUtf8(touch("limit.jpg"))), RasterNotReadException);
        EXPECT_THROW(tilers::Raster::openInput(io::toUtf8(touch("crashed.jpg"))), RasterNotReadException);
        EXPECT_THROW(tilers::Raster::openInput(io::toUtf8(touch("garbage.jpg"))), RasterNotReadException);
        EXPECT_THROW(tilers::Raster::openInput(io::toUtf8(touch("internal.jpg"))), RasterOpException);
        try
        {
            inputFileFor(touch("nospace.jpg"));
            FAIL() << "no exception";
        }
        catch (const FSException &e)
        {
            EXPECT_EQ(e.code(), std::make_error_code(std::errc::no_space_on_device));
        }
        EXPECT_TRUE(requestFolders().empty());
    }

    // The normalization is canceled while the fake hangs in it. The fake never answers and lives until it
    // is killed, and the request may wait until kFarDeadline: a caller that came back canceled within
    // kPatience of the cancellation stopped waiting because of it, not for the helper, and the helper that
    // had the request is gone. How soon the caller looks at the cancellation (every half second) is not
    // timed: a loaded machine stretches that slice and the kill after it at will.
    TEST_F(RasterNormalizeTest, aCanceledCopyKillsTheWorkerAndLeavesNothing)
    {
        const fs::path input = touch("hang.jpg");
        auto token = cancel::TokenRef::adopt(cancel::Token::create());
        CancelOnRequest canceler(log_, "normalize", "hang.jpg", token);

        bool canceled = false;
        {
            cancel::ScopedThreadToken scope(token);
            try
            {
                inputFileFor(input);
            }
            catch (const CanceledException &)
            {
                canceled = true;
            }
            catch (const std::exception &e)
            {
                ADD_FAILURE() << "the request ended without the cancellation: " << e.what();
            }
        }
        const auto returned = Clock::now();
        const auto canceledAt = canceler.canceledAt();
        EXPECT_TRUE(canceled);
        EXPECT_LT(returned - canceledAt, kPatience) << "the caller waited for the helper";
        EXPECT_EQ(helper_->idleHelpers(), 0u);
        EXPECT_EQ(helper_->busyHelpers(), 0u);
        EXPECT_TRUE(requestFolders().empty());

        const auto requests = requestsFor(log_, "normalize", "hang.jpg");
        ASSERT_EQ(requests.size(), 1u);
        const unsigned long pid = std::stoul(requests[0].substr(0, requests[0].find(' ')));
        EXPECT_TRUE(goneBy(pid, canceledAt + kPatience)) << "helper " << pid << " still runs";
    }

    // ------------------------------------------------------------------ thumbnails

    // The thumbnail of a file, written like the callers write it
    fs::path makeThumbnail(const fs::path &input, const fs::path &out)
    {
        return generateThumb(input, 64, out, true, nullptr, nullptr);
    }

    TEST_F(RasterHelperTest, aThumbnailTheHelperWroteIsPublishedAtomically)
    {
        const fs::path out = area_->getPath("thumbs/ok.webp");
        fs::create_directories(out.parent_path());
        makeThumbnail(touch("ok.jpg"), out);
        ASSERT_TRUE(fs::exists(out));
        EXPECT_TRUE(looksLikeThumbnail(readFile(out)));
        // Nothing else is left beside it
        EXPECT_EQ(std::distance(fs::directory_iterator(out.parent_path()), fs::directory_iterator()), 1);
    }

    TEST_F(RasterHelperTest, aThumbnailThatIsNoImageNeverReachesTheCache)
    {
        const fs::path folder = area_->getFolder("thumbs");
        for (const char *mode : {"garbagethumb", "hugethumb", "linkthumb"})
        {
            SCOPED_TRACE(mode);
            const fs::path out = folder / (std::string(mode) + ".webp");
            EXPECT_THROW(makeThumbnail(touch(std::string(mode) + ".jpg"), out), GDALException);
            EXPECT_FALSE(fs::exists(out));
        }
        EXPECT_TRUE(fs::is_empty(folder));
    }

    TEST_F(RasterHelperTest, aThumbnailInMemoryIsTheFileTheHelperWroteOrNoBuffer)
    {
        uint8_t *buffer = nullptr;
        int size = 0;
        EXPECT_THROW(generateThumb(touch("garbagethumb.jpg"), 64, "", true, &buffer, &size), GDALException);
        EXPECT_EQ(buffer, nullptr);

        generateThumb(touch("ok.jpg"), 64, "", true, &buffer, &size);
        ASSERT_NE(buffer, nullptr);
        EXPECT_TRUE(looksLikeThumbnail(std::string(reinterpret_cast<const char *>(buffer), static_cast<size_t>(size))));
        VSIFree(buffer);
    }

    TEST_F(RasterHelperTest, theThumbnailFailuresAreGdalExceptions)
    {
        for (const char *mode : {"unreadable", "internal", "limit"})
        {
            SCOPED_TRACE(mode);
            EXPECT_THROW(renderThumbnailWebp(touch(std::string(mode) + ".jpg"), {64, std::nullopt}), GDALException);
        }
        EXPECT_THROW(renderThumbnailWebp(touch("nospace.jpg"), {64, std::nullopt}), FSException);
        EXPECT_THROW(renderThumbnailWebp(touch("ok.jpg"), {0, std::nullopt}), InvalidArgsException);
    }

    // The helper reads files and never the network: a URL is downloaded by the host first, and a
    // download that fails never reaches the helper
    TEST_F(RasterHelperTest, aRemoteInputIsDownloadedByTheHostBeforeTheHelperSeesIt)
    {
        EXPECT_THROW(renderThumbnailWebp("http://127.0.0.1:9/remote.tif", {64, std::nullopt}), NetException);
        EXPECT_EQ(helper_->requestsSent(), 0u);
        EXPECT_EQ(helper_->startedHelpers(), 0u);
    }

    TEST(RasterThumbnailCheck, aThumbnailIsAWebpContainerOfTheSizeItSays)
    {
        std::string webp = "RIFF";
        webp += std::string("\x04\x00\x00\x00", 4);
        webp += "WEBP";
        EXPECT_TRUE(looksLikeThumbnail(webp));

        EXPECT_FALSE(looksLikeThumbnail(""));
        EXPECT_FALSE(looksLikeThumbnail("RIFF"));
        EXPECT_FALSE(looksLikeThumbnail("not an image at all, but long enough"));

        std::string wrongSize = webp;
        wrongSize[4] = 9;
        EXPECT_FALSE(looksLikeThumbnail(wrongSize));

        std::string otherFormat = webp;
        otherFormat.replace(8, 4, "WAVE");
        EXPECT_FALSE(looksLikeThumbnail(otherFormat));

        std::string jpeg = "\xff\xd8\xff\xe0";
        jpeg.resize(100, 'x');
        EXPECT_FALSE(looksLikeThumbnail(jpeg));
    }

    // ------------------------------------------------------------------ the protocol additions the client relies on

    TEST(RasterProbeResult, aWarningKeepsTheDrawingPropertiesAndReachesTheEntry)
    {
        ProbeResult result;
        result.type = "Vector";
        result.properties["georeferenced"] = true;
        result.warning = "vector parse failed: Invalid CAD coordinate system EPSG:0";

        const ProbeResult back = probeResultFromJson(toJson(result));
        EXPECT_EQ(back.warning, result.warning);

        Entry entry;
        applyProbe(back, entry);
        EXPECT_EQ(entry.properties.at("georeferenced"), true);
        EXPECT_EQ(entry.properties.at("warning"), result.warning);
        EXPECT_TRUE(entry.polygon_geom.empty());

        // No warning: the entry has none
        ProbeResult whole;
        whole.type = "Raster";
        Entry plain;
        applyProbe(probeResultFromJson(toJson(whole)), plain);
        EXPECT_FALSE(plain.properties.contains("warning"));
    }

    // ------------------------------------------------------------------ one-shot builds

    // Stands in for the process runner: records what it is asked to run and answers as the test says
    class FakeRunner : public process::IProcessRunner
    {
      public:
        using Handler = std::function<process::Result(const std::vector<std::string> &, const process::Options &)>;

        process::Result run(const fs::path &binary, const std::vector<std::string> &args,
                            const process::Options &options) const override
        {
            std::lock_guard<std::mutex> lock(mutex_);
            programs.push_back(binary);
            calls.push_back(args);
            if (!args.empty() && args[0] == "--version")
            {
                if (versionResult)
                    return *versionResult;
                process::Result version;
                version.started = true;
                version.exited = true;
                version.exitCode = 0;
                version.outputTail = versionText;
                return version;
            }
            return handler(args, options);
        }

        mutable std::mutex mutex_;
        mutable std::vector<fs::path> programs;
        mutable std::vector<std::vector<std::string>> calls;
        std::string versionText =
            "gdal-util test protocol " + std::to_string(kMajorVersion) + "." + std::to_string(kMinorVersion);
        // What the version run gives instead of a run that printed versionText
        std::optional<process::Result> versionResult;
        Handler handler;
    };

    int64_t idOfRequest(const std::vector<std::string> &args)
    {
        return json::parse(args.at(1)).at("id").get<int64_t>();
    }

    process::Result exitedWith(int code)
    {
        process::Result result;
        result.started = true;
        result.exited = true;
        result.exitCode = code;
        return result;
    }

    GdalUtilHelper oneShotHelper(FakeRunner &runner)
    {
        GdalUtilHelperOptions options = fakeOptions();
        options.runner = &runner;
        return GdalUtilHelper(options);
    }

    TEST(RasterOneShot, aBuildRunsTheProgramWithTheRequestAndForwardsTheProgress)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &args, const process::Options &options) {
            options.onOutputLine("a message of a library");
            options.onOutputLine(R"({"progress":0.25})");
            options.onOutputLine(R"({"progress":1})");
            options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args)) + R"(,"ok":true,"result":{}})");
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);

        std::vector<double> progress;
        const fs::path input = fs::absolute("input.tif");
        const fs::path output = fs::absolute("out/raster.cog");
        helper.buildCog(input, output, json{{"blocksize", 512}}, [&](double fraction) { progress.push_back(fraction); });

        EXPECT_EQ(progress, (std::vector<double>{0.25, 1.0}));
        ASSERT_EQ(runner.calls.size(), 2u);
        EXPECT_EQ(runner.calls[0], std::vector<std::string>{"--version"});
        ASSERT_EQ(runner.calls[1].size(), 2u);
        EXPECT_EQ(runner.calls[1][0], "--request");
        const Request request = decodeRequest(runner.calls[1][1]);
        EXPECT_EQ(request.op, op::kCog);
        EXPECT_EQ(request.path, input.lexically_normal());
        EXPECT_EQ(request.out, output.lexically_normal());
        EXPECT_EQ(request.params.at("blocksize"), 512);
        EXPECT_EQ(runner.programs[1], fakePath());
    }

    TEST(RasterOneShot, theCopcAndVectorBuildsAreTheSameRequestWithTheirOwnOperation)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &args, const process::Options &options) {
            options.onOutputLine(R"({"progress":0.4})");
            options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args)) + R"(,"ok":true,"result":{}})");
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        CopcParams params;
        params.inputs = {fs::absolute("b.laz")};
        params.threads = 2;
        std::vector<double> progress;
        helper.buildCopc(fs::absolute("a.laz"), fs::absolute("out/cloud.copc.laz"), toJson(params),
                         [&progress](double fraction) { progress.push_back(fraction); });

        const Request request = decodeRequest(runner.calls.at(1).at(1));
        EXPECT_EQ(request.op, op::kCopc);
        EXPECT_EQ(request.path, fs::absolute("a.laz").lexically_normal());
        EXPECT_EQ(copcParamsFromJson(request.params).inputs, params.inputs);
        EXPECT_EQ(progress, std::vector<double>{0.4});

        helper.buildVector(fs::absolute("a.geojson"), fs::absolute("out"), json::object(), ProgressCallback());
        EXPECT_EQ(decodeRequest(runner.calls.back().at(1)).op, op::kVector);
    }

    TEST(RasterOneShot, aBuildProcessHasAHeapArenaForEachOfItsThreads)
    {
        FakeRunner runner;
        std::vector<std::vector<std::pair<std::string, std::string>>> environments;
        runner.handler = [&environments](const std::vector<std::string> &args, const process::Options &options) {
            environments.push_back(options.envOverrides);
            options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args)) + R"(,"ok":true,"result":{}})");
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        helper.buildVector(fs::absolute("a.geojson"), fs::absolute("out"), json{{"threads", 3}}, ProgressCallback());
        helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json{{"threads", 5}}, ProgressCallback());
        // Without the param, the threads the configuration allows, which the helper takes then
        helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback());

        const std::vector<std::string> arenas = {"4", "6", std::to_string(BuildResourceBudget::fromConfig().threads + 1)};
        ASSERT_EQ(environments.size(), arenas.size());
        for (size_t i = 0; i < arenas.size(); i++)
        {
            SCOPED_TRACE(i);
            using Variable = std::pair<std::string, std::string>;
            EXPECT_EQ(environments[i], (std::vector<Variable>{{"MALLOC_ARENA_MAX", arenas[i]}, {"PROJ_NETWORK", "OFF"}}));
        }
    }

    TEST(RasterOneShot, aFailureResponseIsMappedLikeAnyOther)
    {
        const std::vector<std::pair<std::string, std::string>> cases = {
            {"limit", "notread"}, {"unreadable", "op"}, {"internal", "op"}, {"nospace", "retryable"}};
        for (const auto &[code, expected] : cases)
        {
            SCOPED_TRACE(code);
            FakeRunner runner;
            runner.handler = [code = code](const std::vector<std::string> &args, const process::Options &options) {
                options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args)) + R"(,"ok":false,"error":")" + code +
                                     R"(","message":"it failed"})");
                return exitedWith(1);
            };
            GdalUtilHelper helper = oneShotHelper(runner);
            const std::vector<std::function<void()>> builds = {
                [&] { helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback()); },
                [&] { helper.buildCopc(fs::absolute("a.laz"), fs::absolute("o.laz"), json::object(), ProgressCallback()); }};
            for (const auto &build : builds)
            {
                if (expected == "notread")
                    EXPECT_THROW(build(), RasterNotReadException);
                else if (expected == "retryable")
                {
                    // A build that runs out of space is retried when there is some, as every build says it
                    try
                    {
                        build();
                        FAIL() << "no exception";
                    }
                    catch (const RetryableBuildException &e)
                    {
                        EXPECT_EQ(e.reason(), RetryableBuildReason::NoSpaceOnDevice);
                    }
                }
                else
                    EXPECT_THROW(build(), RasterOpException);
            }
        }
    }

    // An operation for a call is not a build: a full device is no space (not a build to retry), and the
    // arguments the operation refuses for the file are invalid arguments, as when the call ran it itself
    TEST(RasterOneShot, aFailureOfAnOperationIsWhatTheCallReported)
    {
        const std::vector<std::pair<std::string, std::string>> cases = {{"limit", "notread"},
                                                                        {"unreadable", "op"},
                                                                        {"internal", "op"},
                                                                        {"nospace", "nospace"},
                                                                        {"invalid", "invalid"}};
        for (const auto &[code, expected] : cases)
        {
            SCOPED_TRACE(code);
            FakeRunner runner;
            runner.handler = [code = code](const std::vector<std::string> &args, const process::Options &options) {
                options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args)) + R"(,"ok":false,"error":")" + code +
                                     R"(","message":"it failed"})");
                return exitedWith(1);
            };
            GdalUtilHelper helper = oneShotHelper(runner);
            const auto mask = [&] {
                helper.operate(op::kMask, fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback());
            };
            if (expected == "notread")
                EXPECT_THROW(mask(), RasterNotReadException);
            else if (expected == "invalid")
            {
                try
                {
                    mask();
                    FAIL() << "no exception";
                }
                catch (const InvalidArgsException &e)
                {
                    EXPECT_STREQ(e.what(), "it failed");
                }
            }
            else if (expected == "nospace")
            {
                try
                {
                    mask();
                    FAIL() << "no exception";
                }
                catch (const FSException &e)
                {
                    EXPECT_EQ(e.code(), std::errc::no_space_on_device);
                }
            }
            else
                EXPECT_THROW(mask(), RasterOpException);
        }
        FakeRunner runner;
        GdalUtilHelper helper = oneShotHelper(runner);
        EXPECT_THROW(helper.operate(op::kCog, fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback()),
                     std::logic_error)
            << "a build is no operation";
    }

    TEST(RasterOneShot, aProcessThatEndsWithoutAResponseCrashed)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &, const process::Options &options) {
            options.onOutputLine("terminate called after throwing an instance");
            process::Result result = exitedWith(-1);
            result.exited = false;
            result.termSignal = 6;
            result.outputTail = "terminate called after throwing an instance";
            return result;
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        try
        {
            helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback());
            FAIL() << "no exception";
        }
        catch (const RasterNotReadException &e)
        {
            EXPECT_EQ(e.code(), ErrorCode::Crashed);
            EXPECT_NE(std::string(e.what()).find("terminate called"), std::string::npos) << e.what();
        }
    }

    TEST(RasterOneShot, aResponseForAnotherRequestIsNoResponse)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &args, const process::Options &options) {
            options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args) + 1000) + R"(,"ok":true,"result":{}})");
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        EXPECT_THROW(helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback()),
                     RasterNotReadException);
    }

    // A failure response whose message member also holds `levels` arrays, one inside the other
    std::string deepFailureLine(int64_t id, size_t levels)
    {
        return R"({"id":)" + std::to_string(id) + R"(,"ok":false,"error":"internal","message":"deep","a":)" +
               std::string(levels, '[') + std::string(levels, ']') + "}";
    }

    // Every line of a one-shot process is checked for its depth before it is parsed, as the lines
    // of a served helper are: a line that nests deeper than the protocol allows is never a
    // response, whether it comes before or after the real one, and the real one is kept
    TEST(RasterOneShot, aLineThatNestsTooDeepIsNoResponse)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &args, const process::Options &options) {
            const int64_t id = idOfRequest(args);
            options.onOutputLine(deepFailureLine(id, 10000));
            options.onOutputLine(R"({"id":)" + std::to_string(id) + R"(,"ok":true,"result":{}})");
            options.onOutputLine(deepFailureLine(id, 10000));
            options.onOutputLine("{" + std::string(10000, '['));
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        EXPECT_NO_THROW(helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback()));

        // Only deep lines: no response at all
        runner.handler = [](const std::vector<std::string> &args, const process::Options &options) {
            options.onOutputLine(deepFailureLine(idOfRequest(args), 10000));
            return exitedWith(0);
        };
        EXPECT_THROW(helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback()),
                     RasterNotReadException);

        // The decision itself: refused before it is parsed, while every other line that is no
        // response is output of a library and passes silently
        EXPECT_THROW(responseOfOutputLine(deepFailureLine(1, 10000)), ProtocolError);
        EXPECT_THROW(responseOfOutputLine(deepFailureLine(1, kMaxNestingDepth)), ProtocolError);
        const auto atTheLimit = responseOfOutputLine(deepFailureLine(1, kMaxNestingDepth - 1));
        ASSERT_TRUE(atTheLimit.has_value());
        EXPECT_EQ(atTheLimit->error, ErrorCode::Internal);
        EXPECT_EQ(atTheLimit->message, "deep");
        for (const char *other : {"", "a message of a library", "{not json", R"({"progress":0.5})", "[1]", R"({"id":1})"})
            EXPECT_FALSE(responseOfOutputLine(other).has_value()) << other;
        EXPECT_THROW(responseOfOutputLine(R"({"id":1,"ok":"yes"})"), ProtocolError);
    }

    TEST(RasterOneShot, aProcessThatPrintsNothingForTheIdleTimeIsARetryableFailure)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &, const process::Options &) {
            process::Result result;
            result.started = true;
            result.timedOut = true;
            result.duration = std::chrono::minutes(60);
            return result;
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        try
        {
            helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback());
            FAIL() << "no exception";
        }
        catch (const RetryableBuildException &e)
        {
            EXPECT_EQ(e.reason(), RetryableBuildReason::IdleTimeout);
        }
    }

    // A program of an earlier minor may not know an operation this client sends (the mask came
    // with 1.3), and is not run
    TEST(RasterOneShot, aProgramOfAnEarlierProtocolMinorIsNotRun)
    {
        FakeRunner runner;
        runner.versionText =
            "gdal-util test protocol " + std::to_string(kMajorVersion) + "." + std::to_string(kMinorVersion - 1);
        runner.handler = [](const std::vector<std::string> &, const process::Options &) {
            ADD_FAILURE() << "the request must not be sent";
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        EXPECT_THROW(helper.buildCopc(fs::absolute("a.laz"), fs::absolute("o.laz"), json::object(), ProgressCallback()),
                     HelperUnavailableException);
        EXPECT_EQ(runner.calls.size(), 1u);
    }

    // The program file is asked for its version once, by the pool or by a one-shot run, whichever
    // comes first: a loaded host that is slow to start a process meets the version check once, not
    // once per build
    TEST(RasterOneShot, aProgramThePoolVerifiedIsNotAskedForItsVersionAgain)
    {
        TestArea area("RasterOneShot.aProgramThePoolVerifiedIsNotAskedForItsVersionAgain", true);
        const fs::path input = area.getPath("ok.tif");
        std::ofstream(input, std::ios::binary) << "content";

        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &args, const process::Options &options) {
            options.onOutputLine(R"({"id":)" + std::to_string(idOfRequest(args)) + R"(,"ok":true,"result":{}})");
            return exitedWith(0);
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        helper.probe(input, ProbeParams());
        helper.buildCog(input, area.getPath("a.tif"), json::object(), ProgressCallback());
        helper.buildCog(input, area.getPath("b.tif"), json::object(), ProgressCallback());

        ASSERT_EQ(runner.calls.size(), 2u);
        for (const auto &call : runner.calls)
            EXPECT_EQ(call.at(0), "--request");
        helper.shutdown();
    }

    // A version run that did not end by itself with 0 says what happened to it, not that its
    // output (empty, or cut short) names no protocol
    TEST(RasterOneShot, aVersionRunThatFailsSaysHow)
    {
        process::Result timedOut;
        timedOut.started = true;
        timedOut.timedOut = true;
        timedOut.errorMessage = "timed out after 10 s";
        process::Result failed = exitedWith(1);
        failed.outputTail = "error while loading shared libraries";
        process::Result notStarted;
        notStarted.errorMessage = "fork(): Cannot allocate memory";

        for (const auto &[result, says] : std::vector<std::pair<process::Result, std::string>>{
                 {timedOut, "its --version timed out after 10 s"},
                 {failed, "its --version exited with code 1: error while loading shared libraries"},
                 {notStarted, "its --version failed to start: fork(): Cannot allocate memory"}})
        {
            SCOPED_TRACE(says);
            FakeRunner runner;
            runner.versionResult = result;
            runner.handler = [](const std::vector<std::string> &, const process::Options &) {
                ADD_FAILURE() << "the request must not be sent";
                return exitedWith(0);
            };
            GdalUtilHelper helper = oneShotHelper(runner);
            try
            {
                helper.buildCog(fs::absolute("a.tif"), fs::absolute("o.tif"), json::object(), ProgressCallback());
                ADD_FAILURE() << "the build ran";
            }
            catch (const HelperUnavailableException &e)
            {
                EXPECT_NE(std::string(e.what()).find(says), std::string::npos) << e.what();
            }
        }
    }

    TEST(RasterOneShot, aProgramThatCannotStartIsUnavailable)
    {
        FakeRunner runner;
        runner.handler = [](const std::vector<std::string> &, const process::Options &) {
            process::Result result;
            result.errorMessage = "fork(): Cannot allocate memory";
            return result;
        };
        GdalUtilHelper helper = oneShotHelper(runner);
        EXPECT_THROW(helper.buildVector(fs::absolute("a.geojson"), fs::absolute("o"), json::object(), ProgressCallback()),
                     HelperUnavailableException);
    }


    // ------------------------------------------------------------------ the params of the builds

    TEST(RasterBuildParams, theParamsOfABuildAreWhatTheHostSentAfterTheTrip)
    {
        CogParams cog;
        EXPECT_EQ(toJson(cog), json::object());
        cog.threads = 6;
        EXPECT_EQ(cogParamsFromJson(toJson(cog)).threads, std::optional<int>(6));
        EXPECT_FALSE(cogParamsFromJson(json::object()).threads.has_value());
        EXPECT_FALSE(cogParamsFromJson(json::object()).photo.has_value());
        cog.photo = PhotoGeoreference{4000, 3000, {{{9.1, 45.3}, {9.1, 45.2}, {9.2, 45.2}, {9.2, 45.3}}}};
        const CogParams placed = cogParamsFromJson(toJson(cog));
        ASSERT_TRUE(placed.photo.has_value());
        EXPECT_EQ(placed.photo->width, 4000);
        EXPECT_EQ(placed.photo->height, 3000);
        EXPECT_EQ(placed.photo->footprint, cog.photo->footprint);
        EXPECT_THROW(cogParamsFromJson(json{{"photo", json{{"width", 4000}}}}), ProtocolError) << "no footprint";
        EXPECT_THROW(cogParamsFromJson(json{{"photo", 1}}), ProtocolError);
        EXPECT_FALSE(cogParamsFromJson(json::object()).sourceStatistics);
        CogParams counted;
        counted.sourceStatistics = true;
        EXPECT_EQ(toJson(counted), json({{"sourceStatistics", true}}));
        EXPECT_TRUE(cogParamsFromJson(toJson(counted)).sourceStatistics);
        EXPECT_THROW(cogParamsFromJson(json{{"sourceStatistics", 1}}), ProtocolError);

        StatisticsParams stats;
        EXPECT_EQ(toJson(stats), json::object());
        stats.nodata = -9999.5;
        stats.threads = 3;
        const StatisticsParams statsBack = statisticsParamsFromJson(toJson(stats));
        EXPECT_EQ(statsBack.nodata, std::optional<double>(-9999.5));
        EXPECT_EQ(statsBack.threads, std::optional<int>(3));
        EXPECT_FALSE(statisticsParamsFromJson(json::object()).nodata);
        EXPECT_THROW(statisticsParamsFromJson(json{{"nodata", "nan"}}), ProtocolError);
        EXPECT_THROW(statisticsParamsFromJson(json::array()), ProtocolError);
        EXPECT_TRUE(isHelperOperation(op::kStatistics));

        // The files of a converted model are names in the folder of the request, never paths
        const ConvertedModelFiles files = convertedModelFromJson(toJson(ConvertedModelFiles{"a b.obj", "a b.mtl"}));
        EXPECT_EQ(files.obj, "a b.obj");
        EXPECT_EQ(files.mtl, "a b.mtl");
        EXPECT_EQ(convertedModelFromJson(toJson(ConvertedModelFiles{"m.obj", ""})).mtl, "");
        for (const char *name : {"", "..", "../m.obj", "/m.obj", "a\\m.obj"})
            EXPECT_THROW(convertedModelFromJson(json{{"obj", name}}), ProtocolError) << name;
        EXPECT_TRUE(isHelperOperation(op::kConvertModel));

        VectorParams vector;
        EXPECT_EQ(toJson(vector), json::object());
        vector.source = "/data/ds/drawing.dwg";
        EXPECT_EQ(vectorParamsFromJson(toJson(vector)).source, fs::path("/data/ds/drawing.dwg"));

        GeoprojectParams photo;
        photo.width = 4000;
        photo.height = 3000;
        photo.footprint = {{{9.1, 45.3}, {9.1, 45.2}, {9.2, 45.2}, {9.2, 45.3}}};
        photo.outsize = "25%";
        const GeoprojectParams back = geoprojectParamsFromJson(toJson(photo));
        EXPECT_EQ(back.width, 4000);
        EXPECT_EQ(back.height, 3000);
        EXPECT_EQ(back.footprint, photo.footprint);
        EXPECT_EQ(back.outsize, "25%");

        MaskParams mask;
        mask.nearDist = 7;
        mask.white = true;
        mask.color = "255,0,255";
        mask.threads = 4;
        const json maskSent = toJson(mask);
        EXPECT_EQ(maskSent, json::parse(R"({"nearDist":7,"white":true,"color":"255,0,255","threads":4})"));
        const MaskParams maskBack = maskParamsFromJson(maskSent);
        EXPECT_EQ(maskBack.nearDist, 7);
        EXPECT_TRUE(maskBack.white);
        EXPECT_EQ(maskBack.color, "255,0,255");
        EXPECT_EQ(maskBack.threads, std::optional<int>(4));
        const MaskParams defaults = maskParamsFromJson(json::object());
        EXPECT_EQ(defaults.nearDist, 15);
        EXPECT_FALSE(defaults.white);
        EXPECT_TRUE(defaults.color.empty());
        EXPECT_FALSE(defaults.threads);
    }

    // The clouds merged with the path of a COPC build travel in their order, each as a path of its own
    TEST(RasterBuildParams, theCloudsOfACopcBuildAreTheOnesTheHostSent)
    {
        CopcParams copc;
        EXPECT_EQ(toJson(copc), json::object());
        copc.inputs = {"/data/ds/b.laz", "/data/other/c.xyz"};
        copc.threads = 3;
        const json sent = toJson(copc);
        EXPECT_EQ(sent, json::parse(R"({"inputs":[{"path":"/data/ds/b.laz"},{"path":"/data/other/c.xyz"}],"threads":3})"));
        const CopcParams back = copcParamsFromJson(sent);
        EXPECT_EQ(back.inputs, copc.inputs);
        EXPECT_EQ(back.threads, std::optional<int>(3));
#ifndef _WIN32
        // A file name is bytes on POSIX systems: this one is Latin-1, and goes as base64
        copc.inputs = {fs::path(std::string("/data/caf\xE9.laz"))};
        const json latin1 = toJson(copc);
        EXPECT_FALSE(latin1.at("inputs").at(0).contains("path"));
        EXPECT_TRUE(latin1.at("inputs").at(0).contains("path64"));
        EXPECT_EQ(copcParamsFromJson(latin1).inputs, copc.inputs);
#endif
    }

    // The photos of a splat export travel in their order, each with its own path; the results come
    // back one per photo
    TEST(RasterBuildParams, thePhotosOfAnExportAreTheOnesTheHostSent)
    {
        RasterShapesParams sizes;
        sizes.inputs = {"/data/odm/images/a.JPG", "/data/odm/images/b.JPG"};
        EXPECT_EQ(rasterShapesParamsFromJson(toJson(sizes)).inputs, sizes.inputs);
        RasterShape photo;
        photo.width = 4000;
        photo.height = 3000;
        photo.bands = 3;
        photo.type = "Byte";
        photo.descriptions = {"", "", ""};
        RasterShape band = photo;
        band.bands = 1;
        band.descriptions = {"NIR"};
        band.xmp = "<x:xmpmeta><Camera:BandName>NIR</Camera:BandName></x:xmpmeta>";
        band.type = "UInt16";
        band.geoTransform = std::array<double, 6>{500000.0, 0.05, 0.0, 5000000.0, 0.0, -0.05};
        band.wkt = "PROJCS[\"WGS 84 / UTM zone 32N\"]";
        RasterShape unreadable;
        unreadable.error = "Cannot open b.JPG";
        const std::vector<RasterShape> read = {photo, band, unreadable};
        const auto back = rasterShapesFromJson(toJson(read), 3);
        ASSERT_EQ(back.size(), 3u);
        EXPECT_EQ(back[0].width, 4000);
        EXPECT_EQ(back[0].height, 3000);
        EXPECT_EQ(back[0].bands, 3);
        EXPECT_EQ(back[0].type, "Byte");
        EXPECT_FALSE(back[0].geoTransform);
        EXPECT_TRUE(back[0].wkt.empty());
        EXPECT_TRUE(back[0].error.empty());
        EXPECT_EQ(back[1].type, "UInt16");
        EXPECT_EQ(back[1].geoTransform, band.geoTransform);
        EXPECT_EQ(back[1].wkt, band.wkt);
        EXPECT_EQ(back[1].descriptions, (std::vector<std::string>{"NIR"}));
        EXPECT_EQ(back[0].descriptions.size(), 3u);
        EXPECT_EQ(back[1].xmp, band.xmp);
        EXPECT_TRUE(back[0].xmp.empty());
        EXPECT_FALSE(rasterShapesParamsFromJson(toJson(sizes)).xmp) << "the XMP only when asked for";
        sizes.xmp = true;
        EXPECT_TRUE(rasterShapesParamsFromJson(toJson(sizes)).xmp);
        EXPECT_EQ(back[2].error, "Cannot open b.JPG");
        EXPECT_THROW(rasterShapesFromJson(toJson(read), 2), ProtocolError) << "a shape per raster";
        EXPECT_THROW(rasterShapesFromJson(json{{"shapes", json::array({json{{"width", 0}, {"height", 3}}})}}, 1), ProtocolError);

        ResizeImagesParams resize;
        resize.images = {{"/data/odm/images/a.JPG", "a.JPG", 64, 48}, {"/data/odm/images/c.tif", "c.tif.jpg", 48, 64}};
        resize.quality = 90;
        resize.threads = 4;
        const auto resizeBack = resizeImagesParamsFromJson(toJson(resize));
        ASSERT_EQ(resizeBack.images.size(), 2u);
        EXPECT_EQ(resizeBack.images[1].source, fs::path("/data/odm/images/c.tif"));
        EXPECT_EQ(resizeBack.images[1].name, "c.tif.jpg");
        EXPECT_EQ(resizeBack.images[1].width, 48);
        EXPECT_EQ(resizeBack.images[1].height, 64);
        EXPECT_EQ(resizeBack.quality, 90);
        EXPECT_EQ(resizeBack.threads, std::optional<int>(4));
        EXPECT_EQ(resizeResultsFromJson(resizeResultsToJson({"", "it failed"}), 2), (std::vector<std::string>{"", "it failed"}));
        EXPECT_THROW(resizeResultsFromJson(resizeResultsToJson({""}), 2), ProtocolError);

        // The helper writes a JPEG into the folder of the request, nowhere else
        for (const char *name : {"../a.jpg", "sub/a.jpg", "", ".", ".."})
        {
            SCOPED_TRACE(name);
            json bad = toJson(resize);
            bad["images"][0]["name"] = name;
            EXPECT_THROW(resizeImagesParamsFromJson(bad), ProtocolError);
        }
        json badQuality = toJson(resize);
        badQuality["quality"] = 101;
        EXPECT_THROW(resizeImagesParamsFromJson(badQuality), ProtocolError);

        // The confinement of the helper lets it read the photos
        Request request;
        request.op = op::kResizeImages;
        request.params = toJson(resize);
        EXPECT_EQ(helperOperationInputs(request),
                  (std::vector<fs::path>{"/data/odm/images/a.JPG", "/data/odm/images/c.tif"}));
        request.op = op::kRasterShapes;
        request.params = toJson(sizes);
        EXPECT_EQ(helperOperationInputs(request), sizes.inputs);
        EXPECT_TRUE(outIsFolder(op::kResizeImages));
        EXPECT_TRUE(outIsFolder(op::kConvertModel));
        EXPECT_FALSE(outIsFolder(op::kMask));
    }

    // The rasters of a crsProbe and the coordinate systems they are placed in travel in their order, the
    // answer has a placement for each, and the helper may read the folders of the rasters
    TEST(RasterBuildParams, theRastersAndCoordinateSystemsOfACrsProbeAreTheOnesTheHostSent)
    {
        CrsProbeParams probe;
        probe.inputs = {"/data/ds/a.tif", "/data/ds/b.tif"};
        probe.crs = {"PROJCRS[\"one\"]", "GEOGCRS[\"two\"]"};
        EXPECT_EQ(crsProbeParamsFromJson(toJson(probe)).inputs, probe.inputs);
        EXPECT_EQ(crsProbeParamsFromJson(toJson(probe)).crs, probe.crs);
        EXPECT_FALSE(crsProbeParamsFromJson(toJson(probe)).traces) << "the traces only when asked for";
        EXPECT_FALSE(crsProbeParamsFromJson(toJson(probe)).companions);
        probe.traces = probe.companions = true;
        EXPECT_TRUE(crsProbeParamsFromJson(toJson(probe)).traces);
        EXPECT_TRUE(crsProbeParamsFromJson(toJson(probe)).companions);
        EXPECT_FALSE(crsProbeParamsFromJson(toJson(probe)).candidates) << "the candidates only when asked for";
        probe.candidates = true;
        EXPECT_TRUE(crsProbeParamsFromJson(toJson(probe)).candidates);
        probe.candidates = false;
        EXPECT_THROW(crsProbeParamsFromJson(json{{"crs", "EPSG:2193"}}), ProtocolError);
        EXPECT_THROW(crsProbeParamsFromJson(json{{"crs", json::array({3})}}), ProtocolError);

        CrsProbeFile placed;
        placed.wkt = "PROJCS[\"x\"]";
        placed.georef = Georeference::Gcps;
        placed.cogLayout = true;
        placed.at = {{true, {{1, 2}, {3, 2}, {3, 4}, {1, 4}, {1, 2}}, {2, 3}}, {}};
        placed.traces = {"NZGD2000"};
        placed.companions = {{"a.prj", "GEOGCS[\"y\"]"}};
        placed.candidates = {{kCandidateFileTrace, "NZGD2000 / New Zealand Transverse Mercator 2000", "PROJCRS[\"a\"]",
                              {true, {{1, 2}, {3, 2}, {3, 4}, {1, 4}, {1, 2}}, {2, 3}}},
                             {kCandidateCompanion, "a.prj", "PROJCRS[\"b\"]", {}}};
        CrsProbeFile unreadable;
        unreadable.error = "The file cannot be opened as a raster.";
        const std::vector<CrsProbeFile> answered = {placed, unreadable};
        const auto back = crsProbeFromJson(toJson(answered, probe), 2, 2);
        ASSERT_EQ(back.size(), 2u);
        EXPECT_EQ(back[0].wkt, placed.wkt);
        EXPECT_EQ(back[0].georef, Georeference::Gcps);
        EXPECT_TRUE(back[0].cogLayout);
        ASSERT_EQ(back[0].at.size(), 2u);
        EXPECT_TRUE(back[0].at[0].placeable);
        EXPECT_EQ(back[0].at[0].footprint.size(), 5u);
        EXPECT_EQ(back[0].at[0].center, (std::array<double, 2>{2, 3}));
        EXPECT_FALSE(back[0].at[1].placeable);
        EXPECT_EQ(back[0].traces, placed.traces);
        ASSERT_EQ(back[0].companions.size(), 1u);
        EXPECT_EQ(back[0].companions[0].text, "GEOGCS[\"y\"]");
        EXPECT_EQ(back[1].error, unreadable.error);
        // Not asked for, not written
        probe.traces = probe.companions = false;
        EXPECT_FALSE(toJson(answered, probe).at("files")[0].contains("traces"));
        EXPECT_FALSE(toJson(answered, probe).at("files")[0].contains("companions"));
        EXPECT_FALSE(toJson(answered, probe).at("files")[0].contains("candidates"));
        EXPECT_TRUE(crsProbeFromJson(toJson(answered, probe), 2, 2)[0].candidates.empty());

        // The candidates are the ones the helper found, each placed
        probe.candidates = true;
        const auto withCandidates = crsProbeFromJson(toJson(answered, probe), 2, 2);
        ASSERT_EQ(withCandidates[0].candidates.size(), 2u);
        EXPECT_EQ(withCandidates[0].candidates[0].source, kCandidateFileTrace);
        EXPECT_EQ(withCandidates[0].candidates[0].evidence, "NZGD2000 / New Zealand Transverse Mercator 2000");
        EXPECT_EQ(withCandidates[0].candidates[0].wkt, "PROJCRS[\"a\"]");
        EXPECT_TRUE(withCandidates[0].candidates[0].at.placeable);
        EXPECT_EQ(withCandidates[0].candidates[0].at.center, (std::array<double, 2>{2, 3}));
        EXPECT_EQ(withCandidates[0].candidates[1].source, kCandidateCompanion);
        EXPECT_FALSE(withCandidates[0].candidates[1].at.placeable);
        EXPECT_TRUE(withCandidates[1].candidates.empty());
        json badSource = toJson(answered, probe);
        badSource["files"][0]["candidates"][0]["source"] = "dataset";
        EXPECT_THROW(crsProbeFromJson(badSource, 2, 2), ProtocolError);
        json noPlacement = toJson(answered, probe);
        noPlacement["files"][0]["candidates"][0].erase("at");
        EXPECT_THROW(crsProbeFromJson(noPlacement, 2, 2), ProtocolError);
        probe.candidates = false;

        // What is not an answer for these rasters and coordinate systems is a broken helper
        EXPECT_THROW(crsProbeFromJson(toJson(answered, probe), 3, 2), ProtocolError) << "a file per raster";
        EXPECT_THROW(crsProbeFromJson(toJson(answered, probe), 2, 1), ProtocolError) << "a placement per coordinate system";
        json badLatitude = toJson(answered, probe);
        badLatitude["files"][0]["at"][0]["center"] = json::array({1, 91});
        EXPECT_THROW(crsProbeFromJson(badLatitude, 2, 2), ProtocolError);
        json badRing = toJson(answered, probe);
        badRing["files"][0]["at"][0]["footprint"].erase(0);
        EXPECT_THROW(crsProbeFromJson(badRing, 2, 2), ProtocolError);
        json badName = toJson(answered, probe);
        badName["files"][0]["companions"] = json::array({json{{"file", "../a.prj"}, {"text", "x"}}});
        EXPECT_THROW(crsProbeFromJson(badName, 2, 2), ProtocolError);
        json badGeoref = toJson(answered, probe);
        badGeoref["files"][0]["georef"] = "rpc";
        EXPECT_THROW(crsProbeFromJson(badGeoref, 2, 2), ProtocolError);

        Request request;
        request.op = op::kCrsProbe;
        request.params = toJson(probe);
        EXPECT_EQ(helperOperationInputs(request), probe.inputs);
        EXPECT_TRUE(isHelperOperation(op::kCrsProbe));
        EXPECT_FALSE(outIsFolder(op::kCrsProbe));
    }

    // The coordinate system of a setCrs and what it did travel as the host and the helper write them
    TEST(RasterBuildParams, theCrsOfASetCrsAndItsResultAreTheOnesSent)
    {
        SetCrsParams params;
        params.crs = "PROJCRS[\"x\"]";
        EXPECT_EQ(setCrsParamsFromJson(toJson(params)).crs, params.crs);
        EXPECT_THROW(setCrsParamsFromJson(json::object()), ProtocolError);
        EXPECT_THROW(setCrsParamsFromJson(json{{"crs", 3}}), ProtocolError);
        EXPECT_THROW(setCrsParamsFromJson(json::array()), ProtocolError);

        SetCrsResult changed;
        changed.changed = true;
        changed.previous = "LOCAL_CS[\"a\"]";
        changed.current = "PROJCS[\"b\"]";
        const SetCrsResult back = setCrsResultFromJson(toJson(changed));
        EXPECT_TRUE(back.changed);
        EXPECT_EQ(back.previous, changed.previous);
        EXPECT_EQ(back.current, changed.current);
        // No CRS is no text
        EXPECT_FALSE(toJson(SetCrsResult()).contains("previous"));
        EXPECT_TRUE(setCrsResultFromJson(toJson(SetCrsResult())).previous.empty());
        EXPECT_THROW(setCrsResultFromJson(json::object()), ProtocolError);
        EXPECT_THROW(setCrsResultFromJson(json{{"changed", "yes"}}), ProtocolError);

        EXPECT_TRUE(isHelperOperation(op::kSetCrs));
        EXPECT_FALSE(outIsFolder(op::kSetCrs));
        // The helper reads the folder of the file and writes in the folder of its copy, and no other
        Request request;
        request.op = op::kSetCrs;
        request.params = toJson(params);
        EXPECT_TRUE(helperOperationInputs(request).empty());
    }

    // The bands of a merge travel in their order, with the crop that shifts them into place, the names
    // of the merged bands and its XMP
    TEST(RasterBuildParams, theBandsOfAMergeAreTheOnesTheHostSent)
    {
        MergeBandsParams merge;
        merge.inputs = {"/data/ms/IMG_0001_1.tif", "/data/ms/IMG_0001_2.tif"};
        AlignmentCrop crop;
        crop.dx = {0, -3};
        crop.dy = {0, 2};
        crop.padLeft = 3;
        crop.padTop = 2;
        crop.outW = 1277;
        crop.outH = 958;
        merge.crop = crop;
        merge.names = {"Blue", "Green"};
        merge.xmp = "<x:xmpmeta/>";
        merge.threads = 6;
        const auto back = mergeBandsParamsFromJson(toJson(merge));
        EXPECT_EQ(back.inputs, merge.inputs);
        ASSERT_TRUE(back.crop);
        EXPECT_EQ(back.crop->dx, crop.dx);
        EXPECT_EQ(back.crop->dy, crop.dy);
        EXPECT_EQ(back.crop->padLeft, 3);
        EXPECT_EQ(back.crop->padTop, 2);
        EXPECT_EQ(back.crop->outW, 1277);
        EXPECT_EQ(back.crop->outH, 958);
        EXPECT_EQ(back.names, merge.names);
        EXPECT_EQ(back.xmp, merge.xmp);
        EXPECT_EQ(back.threads, std::optional<int>(6));
        merge.crop.reset();
        EXPECT_FALSE(mergeBandsParamsFromJson(toJson(merge)).crop);

        json oneInput = toJson(merge);
        oneInput["inputs"].erase(1);
        EXPECT_THROW(mergeBandsParamsFromJson(oneInput), ProtocolError);
        merge.crop = crop;
        json shortCrop = toJson(merge);
        shortCrop["crop"]["dx"].erase(1);
        EXPECT_THROW(mergeBandsParamsFromJson(shortCrop), ProtocolError) << "a shift per input";

        MergePreviewParams preview;
        preview.inputs = merge.inputs;
        preview.bands = {3, 2, 1};
        preview.size = 512;
        const auto previewBack = mergePreviewParamsFromJson(toJson(preview));
        EXPECT_EQ(previewBack.inputs, preview.inputs);
        EXPECT_EQ(previewBack.bands, preview.bands);
        EXPECT_EQ(previewBack.size, 512);
        preview.bands = {1, 2};
        EXPECT_THROW(mergePreviewParamsFromJson(toJson(preview)), ProtocolError);
        preview.bands = {0, 1, 2};
        EXPECT_THROW(mergePreviewParamsFromJson(toJson(preview)), ProtocolError);

        Request request;
        request.op = op::kMergeBands;
        request.params = toJson(merge);
        EXPECT_EQ(helperOperationInputs(request), merge.inputs);
    }

    // An alignment names its reference, which the confinement lets the helper read, and carries its options
    TEST(RasterBuildParams, theReferenceOfAnAlignmentIsTheOneTheHostSent)
    {
        AlignParams align;
        align.reference = "/data/ds/reference.tif";
        align.options = {{"mode", "translation"}, {"minOverlap", 0.5}};
        const auto back = alignParamsFromJson(toJson(align));
        EXPECT_EQ(back.reference, align.reference);
        EXPECT_EQ(back.options, align.options);
        EXPECT_THROW(alignParamsFromJson(json{{"options", json::object()}}), ProtocolError) << "no reference";
        EXPECT_THROW(alignParamsFromJson(json{{"reference", "/a.tif"}, {"options", 3}}), ProtocolError);
        Request request;
        request.op = op::kAlign;
        request.params = toJson(align);
        EXPECT_EQ(helperOperationInputs(request), (std::vector<fs::path>{"/data/ds/reference.tif"}));
        request.op = op::kAlignValidation;
        EXPECT_EQ(helperOperationInputs(request), (std::vector<fs::path>{"/data/ds/reference.tif"}));
    }

    TEST(RasterBuildParams, paramsThatAreNotWhatTheOperationTakesAreRefused)
    {
        EXPECT_THROW(copcParamsFromJson(json::array()), ProtocolError);
        EXPECT_THROW(copcParamsFromJson(json{{"inputs", "/data/b.laz"}}), ProtocolError);
        EXPECT_THROW(copcParamsFromJson(json{{"inputs", json::array({"/data/b.laz"})}}), ProtocolError);
        EXPECT_THROW(copcParamsFromJson(json{{"inputs", json::array({json::object()})}}), ProtocolError);
        EXPECT_THROW(copcParamsFromJson(json{{"inputs", json::array({json{{"path", 3}}})}}), ProtocolError);
        EXPECT_THROW(copcParamsFromJson(json{{"threads", 0}}), ProtocolError);
        EXPECT_THROW(cogParamsFromJson(json::array()), ProtocolError);
        EXPECT_THROW(cogParamsFromJson(json{{"threads", 0}}), ProtocolError);
        EXPECT_THROW(cogParamsFromJson(json{{"threads", 5000}}), ProtocolError);
        EXPECT_THROW(cogParamsFromJson(json{{"threads", "4"}}), ProtocolError);
        EXPECT_THROW(vectorParamsFromJson(json{{"source", 3}}), ProtocolError);
        EXPECT_THROW(maskParamsFromJson(json::array()), ProtocolError);
        EXPECT_THROW(maskParamsFromJson(json{{"nearDist", "15"}}), ProtocolError);
        EXPECT_THROW(maskParamsFromJson(json{{"nearDist", int64_t{1} << 40}}), ProtocolError);
        EXPECT_THROW(maskParamsFromJson(json{{"white", 1}}), ProtocolError);
        EXPECT_THROW(maskParamsFromJson(json{{"color", 3}}), ProtocolError);
        EXPECT_THROW(maskParamsFromJson(json{{"threads", 0}}), ProtocolError);

        const json valid = toJson([] {
            GeoprojectParams photo;
            photo.width = 10;
            photo.height = 10;
            return photo;
        }());
        EXPECT_NO_THROW(geoprojectParamsFromJson(valid));
        for (const char *member : {"width", "height", "footprint"})
        {
            SCOPED_TRACE(member);
            json missing = valid;
            missing.erase(member);
            EXPECT_THROW(geoprojectParamsFromJson(missing), ProtocolError);
        }
        json badSize = valid;
        badSize["width"] = 0;
        EXPECT_THROW(geoprojectParamsFromJson(badSize), ProtocolError);
        json threeCorners = valid;
        threeCorners["footprint"].erase(3);
        EXPECT_THROW(geoprojectParamsFromJson(threeCorners), ProtocolError);
        json badCorner = valid;
        badCorner["footprint"][1] = json::array({1, "north"});
        EXPECT_THROW(geoprojectParamsFromJson(badCorner), ProtocolError);
        json badOutsize = valid;
        badOutsize["outsize"] = 5;
        EXPECT_THROW(geoprojectParamsFromJson(badOutsize), ProtocolError);
    }

    // The tile of a photo travels whole; a tile that does not exist, a size that is no power of two or a format
    // the encoders do not write is refused, and a photo tile is a request of the pool, not an operation
    TEST(RasterBuildParams, theParamsOfAPhotoTileAreWhatTheHostSentAndNothingElse)
    {
        PhotoTileParams tile;
        static_cast<PhotoGeoreference &>(tile) = PhotoGeoreference{4000, 3000, {{{9.1, 45.3}, {9.1, 45.2}, {9.2, 45.2}, {9.2, 45.3}}}};
        tile.z = 19;
        tile.x = 274569;
        tile.y = 187245;
        tile.tms = true;
        tile.tileSize = 512;
        tile.format = ImageFormat::Webp;
        const json sent = toJson(tile);
        EXPECT_EQ(sent.at("format"), "webp");
        const PhotoTileParams back = photoTileParamsFromJson(sent);
        EXPECT_EQ(back.width, 4000);
        EXPECT_EQ(back.height, 3000);
        EXPECT_EQ(back.footprint, tile.footprint);
        EXPECT_EQ(back.z, 19);
        EXPECT_EQ(back.x, 274569);
        EXPECT_EQ(back.y, 187245);
        EXPECT_TRUE(back.tms);
        EXPECT_EQ(back.tileSize, 512);
        EXPECT_EQ(back.format, ImageFormat::Webp);
        json xyz = sent;
        xyz.erase("tms");
        EXPECT_FALSE(photoTileParamsFromJson(xyz).tms) << "rows are XYZ rows unless the request says otherwise";
        EXPECT_FALSE(isHelperOperation(op::kPhotoTile)) << "served by a worker of the pool";

        const auto refused = [&sent](const char *member, const json &value) {
            json bad = sent;
            if (value.is_null())
                bad.erase(member);
            else
                bad[member] = value;
            EXPECT_THROW(photoTileParamsFromJson(bad), ProtocolError) << member << " = " << value.dump();
        };
        for (const char *member : {"z", "x", "y", "tileSize", "format", "footprint", "width"})
            refused(member, json());
        refused("z", 31);
        refused("z", -1);
        refused("x", int64_t{1} << 19);
        refused("y", -1);
        refused("y", "1");
        refused("tileSize", 384);
        refused("tileSize", 8192);
        refused("format", "jpeg");
        refused("format", "gif");
        refused("tms", 1);
        EXPECT_THROW(photoTileParamsFromJson(json::array()), ProtocolError);
    }

    TEST(RasterBuildParams, aProgressLineIsAFractionBetweenZeroAndOne)
    {
        EXPECT_EQ(decodeProgress(encodeProgress(0.25)), std::optional<double>(0.25));
        EXPECT_EQ(decodeProgress(encodeProgress(7.0)), std::optional<double>(1.0));
        EXPECT_EQ(decodeProgress(encodeProgress(-1.0)), std::optional<double>(0.0));
        EXPECT_EQ(decodeProgress(R"({"progress":1})"), std::optional<double>(1.0));
        EXPECT_FALSE(decodeProgress(R"({"id":1,"ok":true})").has_value());
        EXPECT_FALSE(decodeProgress("a message of a library").has_value());
        EXPECT_FALSE(decodeProgress(R"({"progress":"half"})").has_value());
        EXPECT_FALSE(decodeProgress("").has_value());
    }

    // ------------------------------------------------------------------ the builds of the host

    // A raster helper that does what the test says for each operation and records nothing else
    class ScriptedHelper : public IRasterHelper
    {
      public:
        std::function<void(const fs::path &, const fs::path &, const json &)> onCog;
        std::function<void(const fs::path &, const fs::path &, const json &)> onVector;
        std::function<void(const fs::path &, const fs::path &, const json &)> onGeoproject;
        std::function<void(const fs::path &, const fs::path &, const json &, const ProgressCallback &)> onCopc;

        ProbeResult probe(const fs::path &, const ProbeParams &) override
        {
            ADD_FAILURE() << "no probe is asked for";
            return ProbeResult();
        }
        // The clouds of these tests are text files: no CRS
        PointCloudInfo pointCloudInfo(const fs::path &) override { return PointCloudInfo(); }
        void thumbnail(const fs::path &, const fs::path &, const ThumbnailParams &) override
        {
            ADD_FAILURE() << "no thumbnail is asked for";
        }
        void photoTile(const fs::path &, const fs::path &, const PhotoTileParams &) override
        {
            ADD_FAILURE() << "no photo tile is asked for";
        }
        void normalize(const fs::path &, const fs::path &, const json &) override
        {
            ADD_FAILURE() << "no normalization is asked for";
        }
        void geoproject(const fs::path &path, const fs::path &out, const json &params) override
        {
            ASSERT_TRUE(onGeoproject) << "no photo is projected";
            onGeoproject(path, out, params);
        }
        void buildCog(const fs::path &path, const fs::path &out, const json &params, const ProgressCallback &) override
        {
            ASSERT_TRUE(onCog) << "no COG is built";
            onCog(path, out, params);
        }
        // A COPC of clouds without a CRS: nothing transformed, an octree the builder does not warn of
        json buildCopc(const fs::path &path, const fs::path &out, const json &params,
                       const ProgressCallback &progress) override
        {
            EXPECT_TRUE(onCopc) << "no COPC is built";
            if (onCopc)
                onCopc(path, out, params, progress);
            return toJson(CopcResult());
        }
        void buildVector(const fs::path &path, const fs::path &out, const json &params, const ProgressCallback &) override
        {
            ASSERT_TRUE(onVector) << "no vector is built";
            onVector(path, out, params);
        }
        void sampleCloud(const fs::path &, const fs::path &, const json &, const ProgressCallback &) override
        {
            ADD_FAILURE() << "no cloud is sampled";
        }
        json buildTrack(const fs::path &, const fs::path &, const json &, const ProgressCallback &) override
        {
            ADD_FAILURE() << "no flight track is made";
            return json::object();
        }
        json operate(const char *op, const fs::path &, const fs::path &, const json &, const ProgressCallback &) override
        {
            ADD_FAILURE() << "no operation: " << op;
            return json::object();
        }
    };

    // What a helper writes for a COG: a small GeoTIFF, which the host opens before the build
    // publishes it
    void writeCog(const fs::path &out)
    {
        fs::create_directories(out.parent_path());
        testutils::GeoRasterSpec spec;
        spec.width = spec.height = 8;
        testutils::createGeoRaster(out, spec);
    }

    class RasterBuildsTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(std::string("RasterBuilds.") +
                                                   ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                               true);
            config_ = std::make_unique<ScopedProcessConfig>(json{{"cacheDir", io::toUtf8(area_->getPath("cache"))}}.dump());
        }

        std::unique_ptr<TestArea> area_;
        std::unique_ptr<ScopedProcessConfig> config_;
    };

    TEST_F(RasterBuildsTest, theCogBuildGivesTheHelperAFolderBesideTheOutputAndHoldsTheTokensOfTheThreadsItTold)
    {
        ScriptedHelper helper;
        fs::path seenPath, seenOut;
        int threads = 0;
        size_t tokensDuring = 0;
        helper.onCog = [&](const fs::path &path, const fs::path &out, const json &params) {
            seenPath = path;
            seenOut = out;
            threads = cogParamsFromJson(params).threads.value_or(0);
            tokensDuring = parallel::cpuTokensInUse();
            writeCog(out);
        };
        const ScopedRasterHelper installed(helper);

        const fs::path input = area_->getPath("input.tif");
        const fs::path output = area_->getPath("out") / "cog.tif";
        const size_t tokensBefore = parallel::cpuTokensInUse();
        buildCog(io::toUtf8(input), io::toUtf8(output), BuildOptions::withThreads(3));

        EXPECT_EQ(seenPath, input);
        // The helper writes into a private folder made beside the output, and the COG is moved
        // to its name
        EXPECT_EQ(seenOut.parent_path().parent_path(), output.parent_path());
        EXPECT_EQ(seenOut.filename(), output.filename());
        EXPECT_FALSE(fs::exists(seenOut.parent_path()));
        EXPECT_TRUE(fs::exists(output));
        ASSERT_GE(threads, 1);
        EXPECT_LE(threads, 3) << "the cap of the caller lowers the threads";
        // The tokens of the CPU pool of the host stay taken for as long as the helper works: the
        // calling thread is one of the threads
        EXPECT_EQ(tokensDuring, tokensBefore + static_cast<size_t>(threads - 1));
        EXPECT_EQ(parallel::cpuTokensInUse(), tokensBefore);
    }

    // A small point cloud as text, `points` points over a 10 x 10 square
    fs::path writeTextCloud(const fs::path &file, int points = 11)
    {
        std::ofstream xyz(file);
        for (int i = 0; i < points; i++)
            xyz << i % 11 << " " << (i * 7) % 11 << " " << i % 3 << "\n";
        return file;
    }

    TEST_F(RasterBuildsTest, theCopcBuildGivesTheHelperAFolderBesideTheOutputTheOtherCloudsAndItsThreads)
    {
        const fs::path first = writeTextCloud(area_->getPath("first.xyz"));
        const fs::path second = writeTextCloud(area_->getFolder("more") / "second.xyz");
        const fs::path outdir = area_->getFolder("out");

        ScriptedHelper helper;
        fs::path seenPath, seenOut;
        CopcParams seen;
        size_t tokensDuring = 0;
        helper.onCopc = [&](const fs::path &path, const fs::path &out, const json &params,
                            const ProgressCallback &progress) {
            seenPath = path;
            seenOut = out;
            seen = copcParamsFromJson(params);
            tokensDuring = parallel::cpuTokensInUse();
            buildCopcFile(path, out, seen, progress);
        };
        const ScopedRasterHelper installed(helper);

        const size_t tokensBefore = parallel::cpuTokensInUse();
        buildCopc({io::toUtf8(first), io::toUtf8(second)}, io::toUtf8(outdir), BuildOptions::withThreads(3));

        EXPECT_EQ(seenPath, first);
        EXPECT_EQ(seen.inputs, std::vector<fs::path>{second}) << "the other clouds, absolute";
        // The helper writes into a private folder made in the output folder, and the COPC is moved
        // to its name
        EXPECT_EQ(seenOut.parent_path().parent_path(), outdir);
        EXPECT_EQ(seenOut.filename(), fs::path(CopcFileName));
        EXPECT_FALSE(fs::exists(seenOut.parent_path()));
        PointCloudInfo copc;
        ASSERT_TRUE(getCopcInfo(io::toUtf8(outdir / CopcFileName), copc));
        EXPECT_EQ(copc.pointCount, 22u);
        ASSERT_TRUE(seen.threads.has_value());
        ASSERT_GE(*seen.threads, 1);
        EXPECT_LE(*seen.threads, 3) << "the cap of the caller lowers the threads";
        // The tokens of the CPU pool of the host stay taken for as long as the helper works
        EXPECT_EQ(tokensDuring, tokensBefore + static_cast<size_t>(*seen.threads - 1));
        EXPECT_EQ(parallel::cpuTokensInUse(), tokensBefore);
    }

    // What the helper wrote is published only when it reads as a COPC; a failure of the helper keeps
    // what it means (a full device is retried, a cloud the builder cannot read is PDAL's failure) and
    // leaves nothing in the folder of the output
    TEST_F(RasterBuildsTest, aCopcBuildPublishesOnlyACopcAndKeepsTheMeaningOfAFailure)
    {
        const fs::path cloud = writeTextCloud(area_->getPath("cloud.xyz"));
        struct Case
        {
            const char *name;
            std::function<void(const fs::path &)> helperDoes;
            std::function<void(const std::function<void()> &)> expectThrown;
        };
        const std::vector<Case> cases = {
            {"garbage", [](const fs::path &out) { std::ofstream(out) << "not a point cloud"; },
             [](const std::function<void()> &build) { EXPECT_THROW(build(), PDALException); }},
            {"nospace",
             [](const fs::path &) {
                 throw RetryableBuildException("The COPC build ran out of space", RetryableBuildReason::NoSpaceOnDevice);
             },
             [](const std::function<void()> &build) {
                 try
                 {
                     build();
                     FAIL() << "no exception";
                 }
                 catch (const RetryableBuildException &e)
                 {
                     EXPECT_EQ(e.reason(), RetryableBuildReason::NoSpaceOnDevice);
                 }
             }},
            {"unreadable", [](const fs::path &) { throw RasterOpException(ErrorCode::Unreadable, "no points"); },
             [](const std::function<void()> &build) {
                 try
                 {
                     build();
                     FAIL() << "no exception";
                 }
                 catch (const PDALException &e)
                 {
                     EXPECT_EQ(std::string(e.what()), "COPC build failed: no points");
                 }
             }}};
        for (const Case &c : cases)
        {
            SCOPED_TRACE(c.name);
            ScriptedHelper helper;
            helper.onCopc = [&c](const fs::path &, const fs::path &out, const json &, const ProgressCallback &) {
                c.helperDoes(out);
            };
            const ScopedRasterHelper installed(helper);
            const fs::path outdir = area_->getFolder(std::string("out-") + c.name);
            c.expectThrown([&] { buildCopc({io::toUtf8(cloud)}, io::toUtf8(outdir)); });
            EXPECT_TRUE(fs::is_empty(outdir)) << "nothing is left in the folder of the output";
        }
    }

    TEST_F(RasterBuildsTest, theVectorBuildTellsTheHelperTheThreadsItHoldsTheTokensOf)
    {
        const fs::path source = area_->getPath("layer.geojson");
        std::ofstream(source) << "{}";
        const fs::path base = area_->getPath("build");

        ScriptedHelper helper;
        std::optional<int> threads;
        size_t tokensDuring = 0;
        helper.onVector = [&](const fs::path &, const fs::path &out, const json &params) {
            threads = vectorParamsFromJson(params).threads;
            tokensDuring = parallel::cpuTokensInUse();
            fs::create_directories(out / VectorBuildSubfolder);
            fs::create_directories(out / MvtBuildSubfolder);
            std::ofstream(out / VectorBuildSubfolder / VectorGpkgFileName) << "gpkg";
            std::ofstream(out / MvtBuildSubfolder / MvtMetadataFileName) << "{}";
        };
        const ScopedRasterHelper installed(helper);

        const size_t tokensBefore = parallel::cpuTokensInUse();
        buildVector(io::toUtf8(source), io::toUtf8(base), false, BuildOptions::withThreads(3));

        ASSERT_TRUE(threads.has_value()) << "the helper is told, so it does not take one thread per CPU";
        ASSERT_GE(*threads, 1);
        EXPECT_LE(*threads, 3) << "the cap of the caller lowers the threads";
        EXPECT_EQ(tokensDuring, tokensBefore + static_cast<size_t>(*threads - 1));
        EXPECT_EQ(parallel::cpuTokensInUse(), tokensBefore);

        // Without a cap, the budget of the configuration
        buildVector(io::toUtf8(source), io::toUtf8(base), true);
        ASSERT_TRUE(threads.has_value());
        EXPECT_LE(*threads, BuildResourceBudget::fromConfig().threads);
    }

    TEST_F(RasterBuildsTest, theThreadsOfABuildInTheHelperAreTheOnesGdalStartsForIt)
    {
        const char *const before = CPLGetConfigOption("GDAL_NUM_THREADS", nullptr);
        const std::optional<std::string> previous = before ? std::optional<std::string>(before) : std::nullopt;
        const size_t tokensBefore = parallel::cpuTokensInUse();
        {
            const BuildThreads threads(3);
            ASSERT_GE(threads.threads(), 1u);
            EXPECT_LE(threads.threads(), 3u);
            EXPECT_EQ(parallel::cpuTokensInUse(), tokensBefore + threads.threads() - 1);
            const char *const set = CPLGetConfigOption("GDAL_NUM_THREADS", nullptr);
            ASSERT_NE(set, nullptr);
            EXPECT_EQ(std::string(set), std::to_string(threads.threads()));

            // For the thread of the build only
            std::optional<std::string> elsewhere;
            std::thread([&elsewhere] {
                if (const char *value = CPLGetConfigOption("GDAL_NUM_THREADS", nullptr))
                    elsewhere = value;
            }).join();
            EXPECT_EQ(elsewhere, previous);
        }
        EXPECT_EQ(parallel::cpuTokensInUse(), tokensBefore);
        const char *const after = CPLGetConfigOption("GDAL_NUM_THREADS", nullptr);
        EXPECT_EQ(after ? std::optional<std::string>(after) : std::nullopt, previous);
    }

    // The build of a GeoRaster entry, as the dispatcher runs it
    void buildGeoRaster(const fs::path &input, const fs::path &tempFolder)
    {
        Entry entry;
        entry.type = EntryType::GeoRaster;
        const BuildContext ctx{nullptr, entry, input, {}, {}, {}, tempFolder};
        entryHandler(EntryType::GeoRaster).build(ctx);
    }

    TEST_F(RasterBuildsTest, theBuildOfAGeoRasterGoesToTheHelperAndKeepsItsRetryableFailures)
    {
        ScriptedHelper helper;
        fs::path seenOut;
        helper.onCog = [&](const fs::path &, const fs::path &out, const json &) {
            seenOut = out;
            writeCog(out);
        };
        const ScopedRasterHelper installed(helper);

        const fs::path temp = area_->getPath("cog-temp-x");
        buildGeoRaster(area_->getPath("in.tif"), temp);
        EXPECT_EQ(seenOut.parent_path().parent_path(), temp) << "a private folder in the folder of the build";
        EXPECT_EQ(seenOut.filename(), fs::path(CogFileName));
        EXPECT_TRUE(fs::exists(temp / CogFileName));

        // What the helper wrote is no raster: the build fails before anything is published
        helper.onCog = [](const fs::path &, const fs::path &out, const json &) {
            fs::create_directories(out.parent_path());
            std::ofstream(out, std::ios::binary) << "II*";
        };
        EXPECT_THROW(buildGeoRaster(area_->getPath("in.tif"), temp), GDALException);

        // A helper that was silent for the idle time is a build to retry
        helper.onCog = [](const fs::path &, const fs::path &, const json &) {
            throw RetryableBuildException("gdal-util printed nothing for 60 minutes", RetryableBuildReason::IdleTimeout);
        };
        try
        {
            buildGeoRaster(area_->getPath("in.tif"), temp);
            FAIL() << "no exception";
        }
        catch (const RetryableBuildException &e)
        {
            EXPECT_EQ(e.reason(), RetryableBuildReason::IdleTimeout);
        }

        // A raster the helper cannot read is a failure of GDAL, as before
        helper.onCog = [](const fs::path &, const fs::path &, const json &) {
            throw RasterOpException(ErrorCode::Unreadable, "Cannot open the raster");
        };
        EXPECT_THROW(buildGeoRaster(area_->getPath("in.tif"), temp), GDALException);
    }

    TEST_F(RasterBuildsTest, aVectorIsStagedByTheHelperInAPrivateFolderAndPublishedByTheHost)
    {
        const fs::path source = area_->getPath("layer.geojson");
        std::ofstream(source) << "{}";
        const fs::path base = area_->getPath("build");

        ScriptedHelper helper;
        int builds = 0;
        fs::path stage;
        helper.onVector = [&](const fs::path &path, const fs::path &out, const json &params) {
            builds++;
            stage = out;
            EXPECT_EQ(path, source);
            EXPECT_EQ(out.parent_path(), base);
            EXPECT_EQ(out.filename().string().rfind(VectorStagingPrefix, 0), 0u);
            EXPECT_TRUE(vectorParamsFromJson(params).source.empty()) << "only a drawing has a source";
#ifndef _WIN32
            EXPECT_EQ(fs::status(out).permissions() & fs::perms::all, fs::perms::owner_all);
#endif
            fs::create_directories(out / VectorBuildSubfolder);
            fs::create_directories(out / MvtBuildSubfolder);
            std::ofstream(out / VectorBuildSubfolder / VectorGpkgFileName) << "gpkg " << builds;
            std::ofstream(out / MvtBuildSubfolder / MvtMetadataFileName) << "{}";
        };
        const ScopedRasterHelper installed(helper);

        buildVector(io::toUtf8(source), io::toUtf8(base));

        EXPECT_EQ(builds, 1);
        EXPECT_TRUE(fs::exists(base / VectorBuildSubfolder / VectorGpkgFileName));
        EXPECT_TRUE(fs::exists(base / MvtBuildSubfolder / MvtMetadataFileName));
        EXPECT_FALSE(fs::exists(stage)) << "the staging folder is gone";

        // What is built is not built again, unless it is asked
        buildVector(io::toUtf8(source), io::toUtf8(base));
        EXPECT_EQ(builds, 1);
        buildVector(io::toUtf8(source), io::toUtf8(base), true);
        EXPECT_EQ(builds, 2);
        std::ifstream gpkg(base / VectorBuildSubfolder / VectorGpkgFileName);
        std::string text;
        std::getline(gpkg, text);
        EXPECT_EQ(text, "gpkg 2");
    }

    TEST_F(RasterBuildsTest, aLocalDrawingPublishesNoTilesAndRetiresTheOldOnes)
    {
        const fs::path source = area_->getPath("drawing.dxf");
        std::ofstream(source) << "0\nEOF\n";
        const fs::path base = area_->getPath("build");
        fs::create_directories(base / MvtBuildSubfolder);
        std::ofstream(base / MvtBuildSubfolder / MvtMetadataFileName) << "{}";

        ScriptedHelper helper;
        helper.onVector = [&](const fs::path &, const fs::path &out, const json &params) {
            EXPECT_EQ(vectorParamsFromJson(params).source, source) << "a drawing tells the helper which file it is";
            fs::create_directories(out / VectorBuildSubfolder);
            std::ofstream(out / VectorBuildSubfolder / VectorGpkgFileName) << "gpkg";
            std::ofstream(out / VectorBuildSubfolder / VectorLocalFileName) << "{}";
        };
        const ScopedRasterHelper installed(helper);

        buildVector(io::toUtf8(source), io::toUtf8(base), true);

        EXPECT_TRUE(fs::exists(base / VectorBuildSubfolder / VectorLocalFileName));
        EXPECT_FALSE(fs::exists(base / MvtBuildSubfolder));
    }

    TEST_F(RasterBuildsTest, aFailedVectorBuildLeavesNothingBehind)
    {
        const fs::path source = area_->getPath("layer.geojson");
        std::ofstream(source) << "{}";
        const fs::path base = area_->getPath("build");

        ScriptedHelper helper;
        helper.onVector = [](const fs::path &, const fs::path &out, const json &) {
            fs::create_directories(out / VectorBuildSubfolder);
            std::ofstream(out / VectorBuildSubfolder / VectorGpkgFileName) << "half";
            throw RasterOpException(ErrorCode::Unreadable, "Cannot open vector source");
        };
        const ScopedRasterHelper installed(helper);

        EXPECT_THROW(buildVector(io::toUtf8(source), io::toUtf8(base)), GDALException);
        EXPECT_TRUE(fs::is_empty(base));

        // A helper that reports success and leaves nothing is no success
        helper.onVector = [](const fs::path &, const fs::path &, const json &) {};
        EXPECT_THROW(buildVector(io::toUtf8(source), io::toUtf8(base)), AppException);
        EXPECT_TRUE(fs::is_empty(base));
    }

    class GeoprojectTest : public RasterBuildsTest
    {
      protected:
        void SetUp() override
        {
            RasterBuildsTest::SetUp();
            photo_ = area_->downloadTestAsset(testDataUrl("images/DJI_0018.JPG"), "DJI_0018.JPG");
            testutils::GeoRasterSpec spec;
            spec.width = 40;
            spec.height = 30;
            spec.bands = 4;
            spec.epsg = 4326;
            spec.originX = 9.0;
            spec.originY = 45.0;
            spec.pixelSize = 0.001;
            projected_ = testutils::createGeoRaster(area_->getPath("projected.tif"), spec);
        }

        fs::path photo_;
        fs::path projected_;
    };

    TEST_F(GeoprojectTest, thePositionOfThePhotoFromItsExifGoesToTheHelperAndTheResultIsPublishedWhole)
    {
        Entry exif;
        parseEntry(photo_, area_->getFolder(), exif, false);
        ASSERT_EQ(exif.type, EntryType::GeoImage);

        ScriptedHelper helper;
        fs::path seenPath, seenOut;
        GeoprojectParams seen;
        helper.onGeoproject = [&](const fs::path &path, const fs::path &out, const json &params) {
            seenPath = path;
            seenOut = out;
            seen = geoprojectParamsFromJson(params);
            EXPECT_TRUE(isLibddbArtefact(out)) << "the helper writes where the host checks the file";
            fs::copy_file(projected_, out);
        };
        const ScopedRasterHelper installed(helper);

        const fs::path target = area_->getPath("out") / "photo.tif";
        fs::create_directories(target.parent_path());
        std::vector<std::string> written;
        geoProject({io::toUtf8(photo_)}, io::toUtf8(target), "10%", true, [&](const std::string &file) {
            written.push_back(file);
            return true;
        });

        EXPECT_EQ(seenPath, photo_);
        EXPECT_EQ(seen.width, exif.properties.at("width").get<int>());
        EXPECT_EQ(seen.height, exif.properties.at("height").get<int>());
        for (int corner = 0; corner < 4; corner++)
        {
            EXPECT_DOUBLE_EQ(seen.footprint[corner][0], exif.polygon_geom.getPoint(corner).x);
            EXPECT_DOUBLE_EQ(seen.footprint[corner][1], exif.polygon_geom.getPoint(corner).y);
        }
        EXPECT_EQ(seen.outsize, "10%");
        EXPECT_EQ(written, std::vector<std::string>{io::toUtf8(target)});
        EXPECT_EQ(readFile(target), readFile(projected_));
        EXPECT_FALSE(fs::exists(seenOut)) << "moved to its name";
        EXPECT_FALSE(fs::exists(seenOut.parent_path())) << "and the folder of the request is gone";
    }

    TEST_F(GeoprojectTest, anOutsizeThatMakesNoSenseIsRefusedBeforeAnyRequest)
    {
        ScriptedHelper helper;
        const ScopedRasterHelper installed(helper);
        EXPECT_THROW(geoProject({io::toUtf8(photo_)}, io::toUtf8(area_->getPath("never.tif")), "abc", true), InvalidArgsException);
        EXPECT_FALSE(fs::exists(area_->getPath("never.tif")));
    }

    TEST_F(GeoprojectTest, aFileThatIsNoGeoTiffIsNotPublished)
    {
        ScriptedHelper helper;
        helper.onGeoproject = [](const fs::path &, const fs::path &out, const json &) { std::ofstream(out) << "not a GeoTIFF"; };
        const ScopedRasterHelper installed(helper);

        const fs::path target = area_->getPath("photo.tif");
        EXPECT_THROW(geoProject({io::toUtf8(photo_)}, io::toUtf8(target), "100%", true), GDALException);
        EXPECT_FALSE(fs::exists(target));
        EXPECT_TRUE(requestFolders().empty()) << "nothing is left in the cache";
    }

    TEST_F(GeoprojectTest, aPhotoTheHelperCannotOpenIsSkippedOrAnErrorAsTheCallerAsks)
    {
        ScriptedHelper helper;
        helper.onGeoproject = [](const fs::path &, const fs::path &, const json &) {
            throw RasterOpException(ErrorCode::Unreadable, "Cannot open the photo");
        };
        const ScopedRasterHelper installed(helper);

        const fs::path target = area_->getPath("photo.tif");
        bool called = false;
        geoProject({io::toUtf8(photo_)}, io::toUtf8(target), "100%", false, [&](const std::string &) {
            called = true;
            return true;
        });
        EXPECT_FALSE(called);
        EXPECT_THROW(geoProject({io::toUtf8(photo_)}, io::toUtf8(target), "100%", true), FSException);

        // A failure of the helper itself is an error either way
        helper.onGeoproject = [](const fs::path &, const fs::path &, const json &) {
            throw RasterOpException(ErrorCode::Internal, "the helper failed");
        };
        EXPECT_THROW(geoProject({io::toUtf8(photo_)}, io::toUtf8(target), "100%", false), RasterOpException);
        EXPECT_FALSE(fs::exists(target));
    }

} // namespace

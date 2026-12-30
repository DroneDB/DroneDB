/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The gdal-util program itself (apps/gdal-util/PROTOCOL.md), driven through process::Session the
// way a host drives it and without a client of libddb: the version line, the probe of rasters and
// vectors against what the library finds in the process, the thumbnail operation against the
// thumbnail the library writes, a request that is refused or fails without stopping the server,
// what stdout carries, pipelined requests, end of input, and the one-shot mode. The program is the
// one built next to the test binary. Waits are bounded deadlines, never sleeps used for
// synchronization.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <algorithm>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <vector>

#include "contract_fixtures.h"
#include "fs.h"
#include "gdal_inc.h"
#include "gdal_raii.h"
#include "gtest/gtest.h"
#include "json.h"
#include "json_schema_check.h"
#include "mio.h"
#include "pointcloud.h"
#include "process_runner.h"
#include "cad.h"
#include "cog.h"
#include "entry.h"
#include "exif_metadata.h"
#include "in_process_raster_helper.h"
#include "mp4_builder.h"
#include "odm_project_support.h"
#include "raster_artefacts.h"
#include "raster_helper.h"
#include "raster_ops.h"
#include "raster_protocol.h"
#include "raster_stats.h"
#include "raster_test_utils.h"
#include "sandbox/sandbox.h"
#include "testarea.h"
#include "thermal.h"
#include "vegetation.h"
#include "tool_locator.h"
#include "user_open_child.h"

namespace
{
    using namespace ddb;
    using process::Session;
    using std::chrono::seconds;

    constexpr seconds kPatience(60);
    constexpr const char *kToolName = "gdal-util";
    constexpr const char *kToolEnv = "DDB_GDAL_UTIL_PATH";

    Session::Clock::time_point patiently() { return Session::Clock::now() + kPatience; }

    fs::path tool() { return tools::findTool(kToolName, kToolEnv); }

    void writeFile(const fs::path &file, const std::string &content)
    {
        std::ofstream out(file, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    std::string readFile(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    // A JPEG of 96 x 64 pixels, written with GDAL's JPEG driver: RGB, or grey with one band
    fs::path writeJpeg(const fs::path &path, int bands = 3)
    {
        GDALDriverH memory = GDALGetDriverByName("MEM");
        GDALDriverH jpeg = GDALGetDriverByName("JPEG");
        EXPECT_NE(memory, nullptr);
        EXPECT_NE(jpeg, nullptr);
        GDALDatasetH source = GDALCreate(memory, "", 96, 64, bands, GDT_Byte, nullptr);
        std::vector<uint8_t> row(96);
        for (int band = 1; band <= bands; band++)
            for (int y = 0; y < 64; y++)
            {
                for (int x = 0; x < 96; x++)
                    row[static_cast<size_t>(x)] = static_cast<uint8_t>((x * band + y) % 256);
                EXPECT_EQ(GDALRasterIO(GDALGetRasterBand(source, band), GF_Write, 0, y, 96, 1, row.data(), 96, 1, GDT_Byte, 0, 0),
                          CE_None);
            }
        GDALDatasetH copy = GDALCreateCopy(jpeg, io::toUtf8(path).c_str(), source, FALSE, nullptr, nullptr, nullptr);
        EXPECT_NE(copy, nullptr);
        GDALClose(copy);
        GDALClose(source);
        return path;
    }

    // The program, run to its end with the arguments given and nothing on stdin
    struct ToolRun
    {
        std::vector<std::string> lines;
        std::string stderrText;
        bool exited = false;
        int exitCode = -1;
    };

    ToolRun runTool(const std::vector<std::string> &args)
    {
        ToolRun run;
        Session session;
        if (!session.start(tool(), args))
        {
            ADD_FAILURE() << session.startError();
            return run;
        }
        session.closeStdin();
        for (;;)
        {
            const auto line = session.readLine(patiently(), raster::kMaxLineBytes * 2);
            if (line.status != Session::ReadStatus::Line)
            {
                EXPECT_EQ(line.status, Session::ReadStatus::Eof);
                if (!line.line.empty())
                    run.lines.push_back(line.line);
                break;
            }
            run.lines.push_back(line.line);
        }
        EXPECT_TRUE(session.wait(patiently()));
        run.exited = session.exitStatus().exited;
        run.exitCode = session.exitStatus().exitCode;
        run.stderrText = session.stderrTail();
        return run;
    }

    // A running --serve
    class Server
    {
      public:
        explicit Server(const process::SessionOptions &options = process::SessionOptions())
        {
            started_ = session_.start(tool(), {"--serve"}, options);
            EXPECT_TRUE(started_) << session_.startError();
        }

        void send(const std::string &line)
        {
            ASSERT_EQ(session_.writeLine(line, patiently()), Session::WriteStatus::Ok);
        }

        // The next line the program writes; the test fails when there is none
        std::string receive()
        {
            const auto reply = session_.readLine(patiently(), raster::kMaxLineBytes * 2);
            EXPECT_EQ(reply.status, Session::ReadStatus::Line);
            return reply.line;
        }

        // The response to a line: it must be a valid response, as the host would read it
        raster::Response ask(const std::string &line)
        {
            send(line);
            const std::string reply = receive();
            try
            {
                return raster::decodeResponse(reply);
            }
            catch (const raster::ProtocolError &e)
            {
                ADD_FAILURE() << "not a response (" << e.what() << "): " << reply.substr(0, 300);
                return raster::Response();
            }
        }

        raster::Response ask(const raster::Request &request) { return ask(raster::encodeRequest(request)); }

        Session &session() { return session_; }

      private:
        Session session_;
        bool started_ = false;
    };

    raster::Request probeRequest(int64_t id, const fs::path &path, const raster::ProbeParams &params = {})
    {
        raster::Request request;
        request.id = id;
        request.op = raster::op::kProbe;
        request.path = path;
        request.params = raster::toJson(params);
        return request;
    }

    raster::Request thumbnailRequest(int64_t id, const fs::path &path, const fs::path &out,
                                     const raster::ThumbnailParams &params)
    {
        raster::Request request;
        request.id = id;
        request.op = raster::op::kThumbnail;
        request.path = path;
        request.out = out;
        request.params = raster::toJson(params);
        return request;
    }

    raster::Request normalizeRequest(int64_t id, const fs::path &path, const fs::path &out)
    {
        raster::Request request;
        request.id = id;
        request.op = raster::op::kNormalize;
        request.path = path;
        request.out = out;
        return request;
    }

    // A sparse GeoTIFF of a few hundred bytes in blocks of blockWidth x blockHeight pixels (a strip
    // of whole rows for a raster that is not tiled), each of which GDAL decodes whole
    fs::path createSparseRaster(const fs::path &file, int width, int height, int bands, GDALDataType type,
                                const std::vector<std::string> &layout)
    {
        std::vector<std::string> options = {"SPARSE_OK=TRUE"};
        options.insert(options.end(), layout.begin(), layout.end());
        const CPLStringList creation(cslFromStrings(options));
        const auto ds = adoptDataset(
            GDALCreate(GDALGetDriverByName("GTiff"), io::toUtf8(file).c_str(), width, height, bands, type, creation.List()));
        EXPECT_TRUE(ds) << io::toUtf8(file);
        return file;
    }

    raster::ProbeParams vectorParams()
    {
        raster::ProbeParams params;
        params.kind = raster::ProbeKind::Vector;
        return params;
    }

    // A folder with a GeoTIFF, a JPEG, a GeoJSON, a text file named like a raster and a text
    // file, and the program located
    class GdalUtilToolTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            ASSERT_FALSE(tool().empty()) << "gdal-util is built next to the test binary";
            area_ = std::make_unique<TestArea>(std::string("GdalUtil.") +
                                                   ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                               true);
#ifdef _WIN32
            // The server confines itself at low integrity, and such a process writes only below
            // a folder with a low integrity label: the host gives one to the folder of each of its
            // requests (raster::makePrivateFolder), the tests to the folder they write their
            // outputs in
            std::string labelError;
            ASSERT_TRUE(sandbox::windows::setLowIntegrityLabel(io::toUtf8(area_->getFolder()), &labelError))
                << labelError;
#endif
            testutils::GeoRasterSpec spec;
            spec.width = 200;
            spec.height = 120;
            spec.bands = 3;
            spec.epsg = 32632;
            spec.originX = 500000.0;
            spec.originY = 5000000.0;
            spec.pixelSize = 0.5;
            spec.value = [](int band, int x, int y) { return static_cast<double>((x * band + y) % 256); };
            geotiff_ = testutils::createGeoRaster(area_->getFolder() / "ortho.tif", spec);
            jpeg_ = writeJpeg(area_->getFolder() / "photo.jpg");
            geojson_ = area_->getFolder() / "layer.geojson";
            writeFile(geojson_,
                      R"({"type":"FeatureCollection","features":[{"type":"Feature","properties":{},)"
                      R"("geometry":{"type":"Point","coordinates":[9.1,45.2]}},{"type":"Feature","properties":{},)"
                      R"("geometry":{"type":"Point","coordinates":[9.3,45.4]}}]})");
            fakeRaster_ = area_->getFolder() / "fake.tif";
            writeFile(fakeRaster_, "this is not a raster");
            text_ = area_->getFolder() / "notes.txt";
            writeFile(text_, "plain text");
        }

        std::unique_ptr<TestArea> area_;
        fs::path geotiff_;
        fs::path jpeg_;
        fs::path geojson_;
        fs::path fakeRaster_;
        fs::path text_;
    };

    // ------------------------------------------------------------------ --version

    TEST(GdalUtilTool, versionPrintsTheVersionAndTheProtocolOfTheLibrary)
    {
        ASSERT_FALSE(tool().empty()) << "gdal-util is built next to the test binary";
        const ToolRun run = runTool({"--version"});
        ASSERT_EQ(run.lines.size(), 1u);
        EXPECT_TRUE(std::regex_match(run.lines[0], std::regex(R"(gdal-util \S+ protocol 1\.[0-9]+)"))) << run.lines[0];
        EXPECT_TRUE(run.exited);
        EXPECT_EQ(run.exitCode, 0);
        EXPECT_TRUE(run.stderrText.empty()) << run.stderrText;

        const auto version = raster::parseVersionOutput(run.lines[0]);
        ASSERT_TRUE(version.has_value());
        EXPECT_EQ(version->major, 1);
        EXPECT_TRUE(raster::isAccepted(*version));
    }

    TEST(GdalUtilTool, anArgumentThatIsNoModeIsAUsageError)
    {
        for (const auto &args : {std::vector<std::string>{}, std::vector<std::string>{"--bogus"},
                                 std::vector<std::string>{"--request"}, std::vector<std::string>{"--serve", "x"}})
        {
            const ToolRun run = runTool(args);
            EXPECT_TRUE(run.lines.empty());
            EXPECT_TRUE(run.exited);
            EXPECT_EQ(run.exitCode, 2);
            EXPECT_NE(run.stderrText.find("usage"), std::string::npos) << run.stderrText;
        }
    }

    // ------------------------------------------------------------------ probe

    TEST_F(GdalUtilToolTest, probeOfAGeoTiffGivesTheSizeTheBandsAndTheProjection)
    {
        Server server;
        const auto response = server.ask(probeRequest(11, geotiff_));
        ASSERT_TRUE(response.ok) << response.message;
        EXPECT_EQ(response.id, std::optional<int64_t>(11));

        const raster::ProbeResult result = raster::probeResultFromJson(response.result);
        EXPECT_EQ(result.type, "GeoRaster");
        EXPECT_EQ(result.properties.at("width"), 200);
        EXPECT_EQ(result.properties.at("height"), 120);
        ASSERT_EQ(result.properties.at("bands").size(), 3u);
        EXPECT_EQ(result.properties.at("bands")[0].at("type"), "Byte");
        EXPECT_EQ(result.properties.at("bands")[0].at("colorInterp"), "Red");
        EXPECT_EQ(result.properties.at("geotransform").size(), 6u);
        EXPECT_NE(result.wkt.find("32632"), std::string::npos) << result.wkt;
        EXPECT_EQ(result.polygonGeom.points.size(), 5u);
        EXPECT_EQ(result.pointGeom.points.size(), 1u);
        // Between 8 and 10 degrees east, near 45 degrees north
        EXPECT_NEAR(result.pointGeom.points[0].y, 45.1, 0.2);
        EXPECT_NEAR(result.pointGeom.points[0].x, 9.0, 1.5);
    }

    // GeoTIFFs compressed with ZSTD, WebP or LERC (GDAL and rasterio write them, and so do the
    // COGs of public data) are rasters to the helper, as DEFLATE ones are: its libtiff has their
    // codecs. Without them the probe found no raster, the file was indexed as an Image and its
    // thumbnail failed.
    TEST_F(GdalUtilToolTest, probeAndThumbnailReadTheCodecsGdalWritesInAGeoTiff)
    {
        Server server;
        int64_t id = 300;
        const auto source = adoptDataset(GDALOpen(io::toUtf8(geotiff_).c_str(), GA_ReadOnly));
        ASSERT_TRUE(source);
        for (const char *codec : {"DEFLATE", "ZSTD", "WEBP", "LERC", "LERC_ZSTD"})
        {
            SCOPED_TRACE(codec);
            const fs::path copy = area_->getFolder() / (std::string("codec_") + codec + ".tif");
            const CPLStringList options(cslFromStrings({"TILED=YES", std::string("COMPRESS=") + codec}));
            ASSERT_TRUE(adoptDataset(GDALCreateCopy(GDALGetDriverByName("GTiff"), io::toUtf8(copy).c_str(),
                                                    datasetHandle(source), FALSE, options.List(), nullptr, nullptr)));

            const auto probe = server.ask(probeRequest(++id, copy));
            ASSERT_TRUE(probe.ok) << probe.message;
            const raster::ProbeResult result = raster::probeResultFromJson(probe.result);
            EXPECT_EQ(result.type, "GeoRaster");
            EXPECT_EQ(result.properties.at("width"), 200);
            EXPECT_NE(result.wkt.find("32632"), std::string::npos) << result.wkt;

            const fs::path out = area_->getFolder() / (std::string("codec_") + codec + ".webp");
            raster::ThumbnailParams params;
            params.size = 32;
            const auto thumb = server.ask(thumbnailRequest(++id, copy, out, params));
            ASSERT_TRUE(thumb.ok) << thumb.message;
            EXPECT_EQ(testutils::decodeImageFile(out).width, 32);
        }
    }

    TEST_F(GdalUtilToolTest, probeOfARasterWithoutProjectionSaysSo)
    {
        const fs::path plain = area_->getFolder() / "plain.tif";
        {
            GDALDatasetH ds = GDALCreate(GDALGetDriverByName("GTiff"), io::toUtf8(plain).c_str(), 8, 8, 1, GDT_Byte, nullptr);
            ASSERT_NE(ds, nullptr);
            GDALClose(ds);
        }
        Server server;
        const auto response = server.ask(probeRequest(1, plain));
        ASSERT_TRUE(response.ok) << response.message;
        const raster::ProbeResult result = raster::probeResultFromJson(response.result);
        EXPECT_EQ(result.type, "Raster");
        EXPECT_TRUE(result.wkt.empty());
        EXPECT_TRUE(result.polygonGeom.empty());
    }

    // A raster georeferenced by ground control points alone is a GeoRaster: its projection is that
    // of its GCPs, its footprint the image of its corners through their transform (4 GCPs: the
    // homography gdalwarp uses), here the corners themselves
    TEST_F(GdalUtilToolTest, probeOfARasterGeoreferencedByGcpsAloneIsAGeoRaster)
    {
        const fs::path gcps = area_->getFolder() / "gcps.tif";
        {
            GDALDatasetH ds = GDALCreate(GDALGetDriverByName("GTiff"), io::toUtf8(gcps).c_str(), 100, 50, 1, GDT_Byte, nullptr);
            ASSERT_NE(ds, nullptr);
            GDAL_GCP list[4];
            GDALInitGCPs(4, list);
            const double corners[4][4] = {{0, 0, 9.0, 45.2}, {100, 0, 9.2, 45.2}, {100, 50, 9.2, 45.1}, {0, 50, 9.0, 45.1}};
            for (int i = 0; i < 4; i++)
            {
                list[i].dfGCPPixel = corners[i][0];
                list[i].dfGCPLine = corners[i][1];
                list[i].dfGCPX = corners[i][2];
                list[i].dfGCPY = corners[i][3];
            }
            OGRSpatialReferenceH srs = OSRNewSpatialReference(nullptr);
            OSRImportFromEPSG(srs, 4326);
            ASSERT_EQ(GDALSetGCPs2(ds, 4, list, srs), CE_None);
            OSRDestroySpatialReference(srs);
            GDALDeinitGCPs(4, list);
            GDALClose(ds);
        }
        Server server;
        const auto response = server.ask(probeRequest(1, gcps));
        ASSERT_TRUE(response.ok) << response.message;
        const raster::ProbeResult result = raster::probeResultFromJson(response.result);
        EXPECT_EQ(result.type, "GeoRaster");
        EXPECT_EQ(result.properties.at("gcps"), 4);
        EXPECT_FALSE(result.properties.contains("geotransform"));
        EXPECT_NE(result.wkt.find("4326"), std::string::npos) << result.wkt;
        ASSERT_EQ(result.polygonGeom.points.size(), 5u);
        EXPECT_NEAR(result.polygonGeom.points[0].x, 9.0, 1e-9);
        EXPECT_NEAR(result.polygonGeom.points[0].y, 45.2, 1e-9);
        EXPECT_NEAR(result.polygonGeom.points[2].x, 9.2, 1e-9);
        EXPECT_NEAR(result.polygonGeom.points[2].y, 45.1, 1e-9);
        ASSERT_EQ(result.pointGeom.points.size(), 1u);
        EXPECT_NEAR(result.pointGeom.points[0].x, 9.1, 1e-9);
        EXPECT_NEAR(result.pointGeom.points[0].y, 45.15, 1e-9);
    }

    TEST_F(GdalUtilToolTest, probeOfAFileThatIsNoRasterOrNoVectorIsUnreadable)
    {
        Server server;
        const std::vector<std::pair<fs::path, raster::ProbeParams>> files = {{fakeRaster_, {}},
                                                                             {text_, {}},
                                                                             {area_->getFolder() / "missing.tif", {}},
                                                                             {text_, vectorParams()}};
        for (const auto &[file, params] : files)
        {
            SCOPED_TRACE(file.filename().string() + " as a " + raster::toString(params.kind));
            const auto response = server.ask(probeRequest(5, file, params));
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, raster::ErrorCode::Unreadable);
            EXPECT_EQ(response.id, std::optional<int64_t>(5));
            EXPECT_FALSE(response.message.empty());
        }
        // The server is still there
        EXPECT_TRUE(server.ask(probeRequest(6, geotiff_)).ok);
    }

    TEST_F(GdalUtilToolTest, probeOfAVectorGivesLayersAndFootprint)
    {
        Server server;
        const auto response = server.ask(probeRequest(3, geojson_, vectorParams()));
        ASSERT_TRUE(response.ok) << response.message;
        const raster::ProbeResult result = raster::probeResultFromJson(response.result);
        EXPECT_EQ(result.type, "Vector");
        const json &vector = result.properties.at("vector");
        EXPECT_FALSE(vector.at("driver").get<std::string>().empty());
        ASSERT_EQ(vector.at("layers").size(), 1u);
        EXPECT_EQ(vector.at("layers")[0].at("featureCount"), 2);
        ASSERT_EQ(result.polygonGeom.points.size(), 5u);
        EXPECT_DOUBLE_EQ(result.polygonGeom.points[0].x, 9.1);
        EXPECT_DOUBLE_EQ(result.polygonGeom.points[2].y, 45.4);
    }

    // ------------------------------------------------------------------ videos

    namespace mp4 = testutils::mp4;

    // A video of 2 s that states where it was taken, as the videos of phones do
    fs::path writePhoneVideo(const fs::path &path, int rotation = 0, const std::string &cover = std::string(),
                             std::vector<std::string> pictures = {})
    {
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 60, 1920, 1080, rotation)};
        if (!pictures.empty())
        {
            // The DJI "priv" track: its first sample holds the pictures after a header
            std::string sample(56, '\x01');
            for (const std::string &picture : pictures)
                sample += picture;
            movie.tracks.push_back(mp4::dataTrack("priv", "meta", "DJI meta", {sample}));
        }
        movie.cover = cover;
        movie.location = "+45.4977+009.1180+120.5/";
        mp4::write(path, movie);
        return path;
    }

    std::string jpegBytes(const fs::path &folder, int width, int height)
    {
        const fs::path file = folder / "picture.jpg";
        testutils::writeJpeg(file, width, height);
        return readFile(file);
    }

    raster::ProbeParams videoParams(const fs::path &sidecar = {})
    {
        raster::ProbeParams params;
        params.kind = raster::ProbeKind::Video;
        params.sidecarDecided = true;
        params.sidecar = sidecar;
        return params;
    }

    raster::Request trackRequest(int64_t id, const fs::path &path, const fs::path &out, const std::string &source,
                                 const fs::path &sidecar = {})
    {
        raster::Request request;
        request.id = id;
        request.op = raster::op::kTrack;
        request.path = path;
        request.out = out;
        request.params = raster::toJson(raster::TrackParams{source, sidecar, 10});
        return request;
    }

    const char *const kSubtitles = "1\n00:00:00,000 --> 00:00:01,000\n"
                                   "[latitude: 45.499378] [longitude: 9.040886] [altitude: 7.6]\n\n"
                                   "2\n00:00:01,000 --> 00:00:02,000\n"
                                   "[latitude: 45.499478] [longitude: 9.040986] [altitude: 8.6]\n";

    TEST_F(GdalUtilToolTest, aVideoIsProbedWithTheSubtitleFileItIsGivenAndNoOther)
    {
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 60)};
        const fs::path video = area_->getFolder() / "flight.mp4";
        mp4::write(video, movie);
        const fs::path srt = area_->getFolder() / "flight.srt";
        writeFile(srt, kSubtitles);

        Server server;
        const auto probe = [&](const raster::ProbeParams &params, int64_t id)
        {
            const auto response = server.ask(probeRequest(id, video, params));
            EXPECT_TRUE(response.ok) << response.message;
            return raster::probeResultFromJson(response.result);
        };
        // The file next to the video is not read unless it is named
        const auto alone = probe(videoParams(), 1);
        EXPECT_EQ(alone.type, "Video");
        EXPECT_TRUE(alone.video->telemetry.empty());

        const auto named = probe(videoParams(srt), 2);
        EXPECT_EQ(named.type, "GeoVideo");
        EXPECT_EQ(named.video->telemetry, "srt");
        ASSERT_TRUE(named.video->fix);
        EXPECT_DOUBLE_EQ(named.video->fix->lat, 45.499378);

        // A file that is no video is answered, with why and no path
        writeFile(video, "not a video");
        const auto broken = probe(videoParams(), 3);
        EXPECT_EQ(broken.type, "Video");
        EXPECT_FALSE(broken.video->notRead.empty());
        EXPECT_EQ(broken.video->notRead.find(io::toUtf8(area_->getFolder())), std::string::npos);
    }

    TEST_F(GdalUtilToolTest, aTrackIsWrittenToItsOutput)
    {
        const fs::path video = writePhoneVideo(area_->getFolder() / "phone.mp4");
        const fs::path out = area_->getFolder("out") / "track.geojson";

        const ToolRun run = runTool({"--request", raster::encodeRequest(trackRequest(1, video, out, "location"))});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        const auto response = raster::responseOfOutputLine(run.lines.back());
        ASSERT_TRUE(response && response->ok) << run.lines.back();
        EXPECT_EQ(raster::trackResultFromJson(response->result).samples, 1u);
        // One position: a Point, without arrays
        const json track = json::parse(readFile(out));
        EXPECT_EQ(track.at("geometry").at("type"), "Point");
        EXPECT_FALSE(track.at("properties").contains("t"));
        testutils::JsonSchemaCheck check(contract::contractDir() / "schemas");
        EXPECT_TRUE(check.validate(track, "video-track.schema.json").empty());

        // A source the video does not have is a failure that says so, without the path
        const ToolRun failed =
            runTool({"--request", raster::encodeRequest(trackRequest(2, video, out.parent_path() / "no.geojson", "djmd"))});
        ASSERT_FALSE(failed.lines.empty()) << failed.stderrText;
        const auto failure = raster::responseOfOutputLine(failed.lines.back());
        ASSERT_TRUE(failure && !failure->ok) << failed.lines.back();
        EXPECT_NE(failure->message.find("djmd"), std::string::npos) << failure->message;
        EXPECT_EQ(failure->message.find(io::toUtf8(area_->getFolder())), std::string::npos) << failure->message;
        EXPECT_FALSE(fs::exists(out.parent_path() / "no.geojson"));
    }

    TEST_F(GdalUtilToolTest, theThumbnailOfAVideoIsThePictureItKeeps)
    {
        const fs::path folder = area_->getFolder();
        const std::string wide = jpegBytes(folder, 160, 90);
        const std::string tall = jpegBytes(folder, 90, 160);
        const std::string large = jpegBytes(folder, 640, 480);

        struct Row
        {
            const char *name;
            int rotation;
            std::string cover;
            std::vector<std::string> pictures; // of the priv track
            int size;
            int width, height; // of the thumbnail
        };
        const std::vector<Row> rows = {
            {"cover.mp4", 0, wide, {}, 64, 64, 36},
            // A video that shows in portrait turns a picture stored in landscape, not one in portrait
            {"turned.mp4", 90, wide, {}, 64, 36, 64},
            {"portrait.mp4", 90, tall, {}, 64, 36, 64},
            // The smallest picture of the priv track that is large enough, else the largest
            {"small.mp4", 0, std::string(), {wide, large}, 128, 128, 72},
            {"large.mp4", 0, std::string(), {wide, large}, 256, 256, 192},
        };

        Server server;
        int64_t id = 0;
        for (const Row &row : rows)
        {
            SCOPED_TRACE(row.name);
            const fs::path video = writePhoneVideo(folder / row.name, row.rotation, row.cover, row.pictures);
            const fs::path out = area_->getFolder("out") / (std::string(row.name) + ".webp");
            const auto response = server.ask(thumbnailRequest(++id, video, out, {row.size, std::nullopt}));
            ASSERT_TRUE(response.ok) << response.message;
            const auto webp = adoptDataset(GDALOpen(io::toUtf8(out).c_str(), GA_ReadOnly));
            ASSERT_TRUE(webp);
            EXPECT_EQ(GDALGetRasterXSize(datasetHandle(webp)), row.width);
            EXPECT_EQ(GDALGetRasterYSize(datasetHandle(webp)), row.height);
        }

        // A video without a picture, and one of a format that is not read
        const fs::path bare = writePhoneVideo(folder / "bare.mp4");
        fs::copy_file(folder / "cover.mp4", folder / "cover.webm");
        for (const fs::path &video : {bare, folder / "cover.webm"})
        {
            SCOPED_TRACE(io::toUtf8(video.filename()));
            const auto refused = server.ask(
                thumbnailRequest(++id, video, area_->getFolder("out") / "none.webp", {64, std::nullopt}));
            EXPECT_FALSE(refused.ok);
            EXPECT_NE(refused.message.find("has no thumbnail"), std::string::npos) << refused.message;
        }
    }

    TEST_F(GdalUtilToolTest, theProbeResponseMatchesItsSchema)
    {
        testutils::JsonSchemaCheck check(contract::contractDir() / "schemas");
        Server server;
        const std::vector<raster::Request> requests = {probeRequest(1, geotiff_), probeRequest(2, geojson_, vectorParams()),
                                                       probeRequest(3, fakeRaster_),
                                                       probeRequest(4, contract::inputsDir() / "geovideo.mp4", videoParams()),
                                                       probeRequest(5, fakeRaster_, videoParams())};
        for (const auto &request : requests)
        {
            SCOPED_TRACE(request.path.filename().string());
            server.send(raster::encodeRequest(request));
            const json line = json::parse(server.receive());
            const auto errors = check.validate(line, "gdal-util-probe.schema.json");
            EXPECT_TRUE(errors.empty()) << json(errors).dump(2);
        }
    }

    TEST_F(GdalUtilToolTest, theSchemaTakesTheWarningOfAProbeThatDescribesTheFileOnlyInPart)
    {
        testutils::JsonSchemaCheck check(contract::contractDir() / "schemas");
        Server server;
        json line = json::parse(raster::encodeResponse(server.ask(probeRequest(1, geojson_, vectorParams()))));
        ASSERT_TRUE(check.validate(line, "gdal-util-probe.schema.json").empty());

        line["result"]["warning"] = "the coordinate system of the drawing cannot be used";
        EXPECT_TRUE(check.validate(line, "gdal-util-probe.schema.json").empty());
        line["result"]["warning"] = "";
        EXPECT_FALSE(check.validate(line, "gdal-util-probe.schema.json").empty()) << "a warning has some text";
        line["result"]["warning"] = 7;
        EXPECT_FALSE(check.validate(line, "gdal-util-probe.schema.json").empty());
    }

    TEST(GdalUtilTool, theProbeResponseOfAContractRasterIsPinned)
    {
        ASSERT_FALSE(tool().empty());
        // The raster of the contract dataset (tests/contract/inputs): the same file the
        // other contract fixtures describe
        const fs::path ortho = contract::contractDir() / "inputs" / "ortho.tif";
        Server server;
        server.send(raster::encodeRequest(probeRequest(1, fs::absolute(ortho))));
        const json response = json::parse(server.receive());
        ASSERT_TRUE(response.at("ok").get<bool>()) << response.dump();

        contract::Fixture fixture;
        fixture.name = "gdal-util-probe";
        fixture.description = "The response of gdal-util to a probe request (kind raster) of ortho.tif of the contract inputs";
        fixture.call = R"(gdal-util --serve: {"id":1,"op":"probe","path":"<ortho.tif>","params":{"kind":"raster"}})";
        fixture.schema = "gdal-util-probe.schema.json";
        contract::expectMatchesFixture(fixture, response);
    }

    // ------------------------------------------------------------------ thumbnail

    USER_OPEN_TEST_F(GdalUtilToolTest, aJpegThumbnailIsAValidWebpFileEqualToTheOneInTheProcess)
    {
        const fs::path out = area_->getFolder() / "photo.webp";
        raster::ThumbnailParams params;
        params.size = 32;

        Server server;
        const auto response = server.ask(thumbnailRequest(21, jpeg_, out, params));
        ASSERT_TRUE(response.ok) << response.message;
        EXPECT_EQ(response.result.at("bytes").get<uint64_t>(), fs::file_size(out));

        const std::string bytes = readFile(out);
        ASSERT_GT(bytes.size(), 12u);
        EXPECT_EQ(bytes.substr(0, 4), "RIFF");
        EXPECT_EQ(bytes.substr(8, 4), "WEBP");
        const testutils::DecodedImage image = testutils::decodeImageFile(out);
        EXPECT_EQ(image.width, 32);
        EXPECT_EQ(image.height, 21);

        const fs::path expected = area_->getFolder() / "expected.webp";
        raster::thumbnail(jpeg_, expected, params);
        EXPECT_EQ(bytes, readFile(expected));
    }

    USER_OPEN_TEST_F(GdalUtilToolTest, aThumbnailWithVisualisationParametersEqualsTheOneInTheProcess)
    {
        const fs::path out = area_->getFolder() / "bands.webp";
        raster::ThumbnailParams params;
        params.size = 48;
        params.vis = ThumbVisParams();
        params.vis->bands = "3,2,1";

        Server server;
        const auto response = server.ask(thumbnailRequest(22, geotiff_, out, params));
        ASSERT_TRUE(response.ok) << response.message;

        const fs::path expected = area_->getFolder() / "expected.webp";
        raster::thumbnail(geotiff_, expected, params);
        EXPECT_EQ(readFile(out), readFile(expected));

        // The plain thumbnail of the same file is another picture: the bands are not swapped
        const fs::path plain = area_->getFolder() / "plain.webp";
        raster::thumbnail(geotiff_, plain, raster::ThumbnailParams{48, std::nullopt});
        EXPECT_NE(readFile(out), readFile(plain));
    }

    // An error handler of GDAL that keeps the debug messages in the vector of its user data
    void CPL_STDCALL keepDebugMessage(CPLErr level, CPLErrorNum, const char *message)
    {
        if (level == CE_Debug)
            static_cast<std::vector<std::string> *>(CPLGetErrorHandlerUserData())->push_back(message);
    }

    // A tile of a pixel-interleaved raster holds every band, and a thumbnail without overviews
    // reads every pixel: the alpha (here the nodata of the first band) comes from the same pass as
    // the colours, so each tile is decoded once even when the raster does not fit in the block
    // cache. GDAL logs a band 1 read more times than it has blocks when it is closed.
    USER_OPEN_TEST_F(GdalUtilToolTest, aThumbnailDecodesEachTileOfARasterWithNodataOnce)
    {
        constexpr int kSize = 1024;
        constexpr int kBands = 8;
        const fs::path raster = area_->getFolder() / "interleaved.tif";
        {
            const CPLStringList options(cslFromStrings({"TILED=YES", "INTERLEAVE=PIXEL", "COMPRESS=DEFLATE"}));
            const auto dataset = adoptDataset(GDALCreate(GDALGetDriverByName("GTiff"), io::toUtf8(raster).c_str(), kSize,
                                                         kSize, kBands, GDT_Float32, options.List()));
            ASSERT_TRUE(dataset);
            std::vector<float> row(kSize);
            for (int band = 1; band <= kBands; band++)
            {
                GDALRasterBandH hBand = GDALGetRasterBand(datasetHandle(dataset), band);
                ASSERT_EQ(GDALSetRasterNoDataValue(hBand, -1.0), CE_None);
                for (int y = 0; y < kSize; y++)
                {
                    for (int x = 0; x < kSize; x++)
                        row[static_cast<size_t>(x)] = x < y ? -1.0f : static_cast<float>((x * band + y) % 97);
                    ASSERT_EQ(GDALRasterIO(hBand, GF_Write, 0, y, kSize, 1, row.data(), kSize, 1, GDT_Float32, 0, 0),
                              CE_None);
                }
            }
        }

        // A cache of 16 MB holds a row of tiles of every band (8 MB), not the raster (32 MB)
        const GIntBig cacheMax = GDALGetCacheMax64();
        GDALSetCacheMax64(16 * 1024 * 1024);
        std::vector<std::string> debug;
        CPLPushErrorHandlerEx(keepDebugMessage, &debug);
        {
            const ScopedThreadConfigOption debugOn("CPL_DEBUG", "ON");
            raster::ThumbnailParams params;
            params.size = 256;
            params.vis = ThumbVisParams();
            params.vis->bands = "1,2,3";
            params.vis->rescale = "0,96";
            raster::thumbnail(raster, area_->getFolder() / "interleaved.webp", params);
        }
        CPLPopErrorHandler();
        GDALSetCacheMax64(cacheMax);

        for (const std::string &message : debug)
            EXPECT_EQ(message.find("block reads on"), std::string::npos) << message;
        const auto image = testutils::decodeImageFile(area_->getFolder() / "interleaved.webp");
        EXPECT_TRUE(image.hasAlpha()) << "the nodata of the first band is the alpha";
    }

    // A thumbnail with visualisation parameters detects the sensor of the raster, a reading of the
    // raster by its path that the host does through a copy in its cache. The program reads the file
    // of its request itself: it starts no other program (the one it would start does not exist here)
    // and writes nothing in the cache of the user, outside the folder of the request. The sandbox is
    // off, so a write it would block is seen as written.
    TEST_F(GdalUtilToolTest, aThumbnailThatDetectsTheSensorStartsNoOtherHelperAndWritesNoCopy)
    {
        const fs::path home = area_->getFolder() / "home";
        fs::create_directories(home);
        process::SessionOptions options;
        options.envOverrides = {{"DDB_HOME", io::toUtf8(home)},
                                {"DDB_GDAL_SANDBOX", "off"},
                                {kToolEnv, io::toUtf8(area_->getFolder() / "no-such-gdal-util")}};
        Server server(options);

        testutils::GeoRasterSpec spec;
        spec.width = 120;
        spec.height = 80;
        spec.bands = 4;
        spec.type = GDT_UInt16;
        spec.value = [](int band, int x, int y) { return static_cast<double>(1000 * band + x + y); };
        const fs::path multispectral = testutils::createGeoRaster(area_->getFolder() / "multispectral.tif", spec);

        int64_t id = 31;
        for (const fs::path &raster : {geotiff_, multispectral})
        {
            const fs::path out = area_->getFolder() / (raster.stem().string() + "-vis.webp");
            const auto response = server.ask(thumbnailRequest(id++, raster, out, raster::ThumbnailParams{32, ThumbVisParams()}));
            ASSERT_TRUE(response.ok) << io::toUtf8(raster) << ": " << response.message;
            EXPECT_GT(fs::file_size(out), 0u);
        }

        for (const auto &entry : fs::recursive_directory_iterator(home))
            EXPECT_FALSE(entry.is_regular_file()) << "the helper wrote " << entry.path();
    }

    // Whether every layer of the sandbox is there to confine a worker in strict mode
    bool strictModeAvailable()
    {
        const auto layers = sandbox::probe().layers;
        return !layers.empty() &&
               std::all_of(layers.begin(), layers.end(), [](const auto &layer) { return layer.active; });
    }

    // A formula over a single-band raster of no known sensor asks whether the raster is thermal:
    // its GDAL metadata, which the program reads, and its tags, which the host reads and says in the
    // request (thermalTags). The program reads no tags: a worker in strict mode cannot start
    // metadata-util, and here there is none to start. Its thumbnails are the ones of the process.
    USER_OPEN_TEST_F(GdalUtilToolTest, aFormulaOverASingleBandRasterIsRenderedInTheSandboxWithoutReadingTags)
    {
        process::SessionOptions options;
        options.envOverrides = {{"DDB_GDAL_SANDBOX", strictModeAvailable() ? "strict" : "best-effort"},
                                {"DDB_METADATA_UTIL_PATH", io::toUtf8(area_->getFolder() / "no-such-metadata-util")}};
        Server server(options);

        testutils::GeoRasterSpec spec;
        spec.width = 60;
        spec.height = 40;
        spec.bands = 1;
        spec.type = GDT_Float32;
        spec.value = [](int, int x, int y) { return 15.0 + 0.25 * x + 0.1 * y; };
        spec.bandNames = {"surface temperature"};
        const fs::path labelled = testutils::createGeoRaster(area_->getFolder() / "labelled.tif", spec);
        spec.bandNames.clear();
        const fs::path unlabelled = testutils::createGeoRaster(area_->getFolder() / "unlabelled.tif", spec);

        const json celsius = {{"size", 32}, {"vis", {{"formula", "CELSIUS"}}}};
        json tagged = celsius;
        tagged["thermalTags"] = true;

        // Thermal by its metadata, and by its tags as the host found them
        int64_t id = 41;
        for (const auto &[raster, params] : {std::pair(labelled, celsius), std::pair(unlabelled, tagged)})
        {
            const fs::path out = area_->getFolder() / (raster.stem().string() + "-celsius.webp");
            raster::Request request = thumbnailRequest(id++, raster, out, raster::ThumbnailParams{});
            request.params = params;
            const auto response = server.ask(request);
            ASSERT_TRUE(response.ok) << io::toUtf8(raster) << ": " << response.message;

            const fs::path expected = area_->getFolder() / (raster.stem().string() + "-expected.webp");
            raster::thumbnail(raster, expected, raster::thumbnailParamsFromJson(params));
            EXPECT_EQ(readFile(out), readFile(expected)) << io::toUtf8(raster);
        }

        // The band the formula reads: the thermal one of the labelled raster, and of the unlabelled
        // one only when the tags say it is thermal
        const auto &engine = VegetationEngine::instance();
        EXPECT_EQ(engine.autoDetectFilter(io::toUtf8(labelled), false).id, "T");
        EXPECT_EQ(engine.autoDetectFilter(io::toUtf8(unlabelled), true).id, "T");
        // Not thermal and of one band: no red, green and blue to map, so an empty filter (FR-RAS-19)
        EXPECT_EQ(engine.autoDetectFilter(io::toUtf8(unlabelled), false).id, "");
    }

    // The real program, recording the thumbnail params the host sends it
    class RecordingHelper : public testutils::InProcessRasterHelper
    {
      public:
        void thumbnail(const fs::path &path, const fs::path &out, const raster::ThumbnailParams &params) override
        {
            sent.push_back(params);
            program.thumbnail(path, out, params);
        }

        std::vector<raster::ThumbnailParams> sent;
        raster::GdalUtilHelper program;
    };

    // The host reads the tags of the file it asks a thumbnail of when the rendering asks whether the
    // file is thermal (a formula whose band filter is detected), and says in the request what they
    // say: a grey JPEG whose camera is a thermal one, the same JPEG without the tag
    TEST_F(GdalUtilToolTest, theHostSendsWhatTheTagsOfTheFileSayWhenTheFormulaAsksWhetherItIsThermal)
    {
        const fs::path thermal = writeJpeg(area_->getFolder() / "thermal.jpg", 1);
        const fs::path grey = writeJpeg(area_->getFolder() / "grey.jpg", 1);
        const auto written = exif::metadataReader().write(thermal, {{"Exif.Image.Make", "FLIR"}});
        ASSERT_TRUE(written.ok) << written.message;

        RecordingHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        raster::ThumbnailParams celsius{32, ThumbVisParams()};
        celsius.vis->formula = "CELSIUS";
        raster::ThumbnailParams filtered = celsius;
        filtered.vis->bandFilter = "RGB";
        for (const auto &[file, params] : {std::pair(thermal, celsius), std::pair(grey, celsius), std::pair(thermal, filtered)})
            EXPECT_EQ(raster::renderThumbnailWebp(file, params).substr(0, 4), "RIFF") << io::toUtf8(file);

        ASSERT_EQ(helper.sent.size(), 3u);
        EXPECT_TRUE(helper.sent[0].thermalTags);
        EXPECT_FALSE(helper.sent[1].thermalTags);
        // A filter that is given detects nothing: no tag is read for it
        EXPECT_FALSE(helper.sent[2].thermalTags);
        helper.program.shutdown();
    }

    // A TIFF of a few hundred bytes can claim a row of hundreds of millions of pixels that is one
    // strip: GDAL decodes it whole for any read, the bands of a pixel-interleaved one together, so the
    // thumbnail used gigabytes (16 GiB for a row of two billion Float64 pixels) before the memory
    // limit of the worker stopped it. Such a raster is refused before a pixel is read: a row of one
    // band of 572 MiB, a row of 3 interleaved bands of 191 MiB each, and a Float64 row of 610 MiB whose
    // stretch would have read it for its statistics first.
    TEST_F(GdalUtilToolTest, aThumbnailOfARasterWhoseBlocksAreTooLargeToDecodeIsALimitBeforeAnyRead)
    {
        const fs::path folder = area_->getFolder();
        const std::vector<std::string> strips = {"TILED=NO", "BLOCKYSIZE=1"};
        raster::ThumbnailParams stretched{32, ThumbVisParams()};
        const std::vector<std::pair<fs::path, raster::ThumbnailParams>> cases = {
            {createSparseRaster(folder / "long-row.tif", 600000000, 1, 1, GDT_Byte, strips), {32, std::nullopt}},
            {createSparseRaster(folder / "long-interleaved-row.tif", 200000000, 1, 3, GDT_Byte,
                                {"TILED=NO", "BLOCKYSIZE=1", "INTERLEAVE=PIXEL"}),
             {32, std::nullopt}},
            {createSparseRaster(folder / "long-float-row.tif", 80000000, 1, 1, GDT_Float64, strips), stretched},
        };

        Server server;
        int64_t id = 0;
        for (const auto &[file, params] : cases)
        {
            const fs::path out = folder / (file.stem().string() + ".webp");
            const auto response = server.ask(thumbnailRequest(++id, file, out, params));
            EXPECT_FALSE(response.ok) << file;
            EXPECT_EQ(response.error, raster::ErrorCode::Limit) << response.message;
            EXPECT_NE(response.message.find("MiB a read of a raster may decode at once"), std::string::npos)
                << response.message;
            EXPECT_FALSE(fs::exists(out)) << out;
        }
    }

    // The blocks that count are those of the level the thumbnail reads: tiles of 768 MiB at the full
    // resolution do not refuse a raster whose thumbnail GDAL resamples from an overview of small ones
    TEST_F(GdalUtilToolTest, aThumbnailReadFromAnOverviewIgnoresTheBlocksOfTheFullResolution)
    {
        const fs::path file = createSparseRaster(area_->getFolder() / "big-tiles.tif", 16384, 16384, 3, GDT_Byte,
                                                   {"TILED=YES", "BLOCKXSIZE=16384", "BLOCKYSIZE=16384", "INTERLEAVE=PIXEL"});
        createSparseRaster(io::fromUtf8(io::toUtf8(file) + ".ovr"), 64, 64, 3, GDT_Byte, {"TILED=NO"});
        {
            const auto ds = adoptDataset(GDALOpen(io::toUtf8(file).c_str(), GA_ReadOnly));
            ASSERT_TRUE(ds);
            ASSERT_EQ(GDALGetOverviewCount(GDALGetRasterBand(datasetHandle(ds), 1)), 1);
        }

        const fs::path out = area_->getFolder() / "big-tiles.webp";
        Server server;
        const auto response = server.ask(thumbnailRequest(1, file, out, raster::ThumbnailParams{32, std::nullopt}));
        ASSERT_TRUE(response.ok) << response.message;
        EXPECT_TRUE(fs::exists(out));
    }

    // The cpu time limit of a thumbnail (and of a probe, a normalize, a geoproject) is a little
    // below the time the host waits for it, and counts every thread of the worker: GDAL reads such
    // a request on one thread, or the limit would end it after a fraction of that time. A JPEG
    // 2000 of several tiles decodes them on one thread per CPU unless GDAL_NUM_THREADS says
    // otherwise, and its driver logs the threads it decodes a read of several tiles with.
    TEST_F(GdalUtilToolTest, aThumbnailDecodesItsRasterOnOneThread)
    {
        testutils::GeoRasterSpec spec;
        spec.width = 1024;
        spec.height = 1024;
        spec.bands = 3;
        spec.value = [](int band, int x, int y) { return static_cast<double>((x * band + y) % 256); };
        const fs::path tiff = testutils::createGeoRaster(area_->getFolder() / "tiles.tif", spec);
        const fs::path jp2 = area_->getFolder() / "tiles.jp2";
        {
            const auto source = adoptDataset(GDALOpen(io::toUtf8(tiff).c_str(), GA_ReadOnly));
            ASSERT_TRUE(source);
            const CPLStringList options(cslFromStrings({"BLOCKXSIZE=256", "BLOCKYSIZE=256", "REVERSIBLE=YES"}));
            const auto copy = adoptDataset(GDALCreateCopy(GDALGetDriverByName("JP2OpenJPEG"), io::toUtf8(jp2).c_str(),
                                                          datasetHandle(source), FALSE, options.List(), nullptr, nullptr));
            ASSERT_TRUE(copy);
        }

        process::SessionOptions options;
        options.envOverrides = {{"CPL_DEBUG", "ON"}};
        Server server(options);
        const fs::path out = area_->getFolder() / "tiles.webp";
        const auto response = server.ask(thumbnailRequest(24, jp2, out, raster::ThumbnailParams{256, std::nullopt}));
        ASSERT_TRUE(response.ok) << response.message;
        server.session().closeStdin();
        ASSERT_TRUE(server.session().wait(patiently()));

        const std::string log = server.session().stderrTail();
        const std::regex decode(R"((\d+) blocks to load \((\d+) threads\))");
        for (std::sregex_iterator it(log.begin(), log.end(), decode), end; it != end; ++it)
            EXPECT_EQ((*it)[2].str(), "1") << it->str();
    }

#ifndef _WIN32
    // The server warms up GDAL and PROJ on rasters it writes in a temporary folder of its own, so
    // its workers inherit what they set up on first use: the folder is gone before the first
    // request is answered, and the workers it forks after it still serve (they are forked only
    // from a server of one thread, which the warm-up leaves it)
    TEST_F(GdalUtilToolTest, theWarmUpOfTheServerLeavesNothingInTheTemporaryFolder)
    {
        const fs::path temp = area_->getFolder() / "tmp";
        fs::create_directories(temp);
        process::SessionOptions options;
        options.envOverrides = {{"TMPDIR", io::toUtf8(temp)}};
        Server server(options);
        EXPECT_TRUE(server.ask(probeRequest(31, geotiff_)).ok);
        const fs::path out = area_->getFolder() / "photo.webp";
        const auto response = server.ask(thumbnailRequest(32, jpeg_, out, raster::ThumbnailParams{256, std::nullopt}));
        EXPECT_TRUE(response.ok) << response.message;
        EXPECT_TRUE(fs::is_empty(temp)) << "the warm-up left files in " << temp;
        server.session().closeStdin();
        EXPECT_TRUE(server.session().wait(patiently()));
    }
#endif

    // ------------------------------------------------------------------ normalize

    TEST_F(GdalUtilToolTest, aNormalizedPhotoHoldsThePixelsOfTheJpeg)
    {
        const fs::path out = area_->getFolder() / "photo-normalized.tif";
        Server server;
        const auto response = server.ask(normalizeRequest(31, jpeg_, out));
        ASSERT_TRUE(response.ok) << response.message;

        const auto in = adoptDataset(GDALOpenEx(io::toUtf8(jpeg_).c_str(), GDAL_OF_RASTER, nullptr, nullptr, nullptr));
        const auto copy = adoptDataset(GDALOpenEx(io::toUtf8(out).c_str(), GDAL_OF_RASTER, nullptr, nullptr, nullptr));
        ASSERT_TRUE(in);
        ASSERT_TRUE(copy);
        EXPECT_STREQ(copy->GetDriverName(), "GTiff");
        ASSERT_EQ(copy->GetRasterCount(), in->GetRasterCount());
        const int width = in->GetRasterXSize();
        const int height = in->GetRasterYSize();
        ASSERT_EQ(copy->GetRasterXSize(), width);
        ASSERT_EQ(copy->GetRasterYSize(), height);
        for (int band = 1; band <= in->GetRasterCount(); band++)
        {
            std::vector<uint8_t> a(static_cast<size_t>(width) * height), b(a.size());
            ASSERT_EQ(in->GetRasterBand(band)->RasterIO(GF_Read, 0, 0, width, height, a.data(), width, height, GDT_Byte, 0, 0), CE_None);
            ASSERT_EQ(copy->GetRasterBand(band)->RasterIO(GF_Read, 0, 0, width, height, b.data(), width, height, GDT_Byte, 0, 0), CE_None);
            EXPECT_EQ(a, b) << band;
        }
    }

    TEST_F(GdalUtilToolTest, aFileThatIsNoRasterIsUnreadableToAThumbnailAndANormalizeAndWritesNothing)
    {
        const fs::path out = area_->getFolder() / "none.out";
        Server server;
        for (const raster::Request &request : {thumbnailRequest(23, fakeRaster_, out, raster::ThumbnailParams{32, std::nullopt}),
                                               normalizeRequest(32, fakeRaster_, out)})
        {
            SCOPED_TRACE(request.op);
            const auto response = server.ask(request);
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, raster::ErrorCode::Unreadable);
            EXPECT_FALSE(fs::exists(out));
        }
    }

    // The copy decodes every block of the raster: a row of 610 MiB in a file of a few hundred bytes
    // is refused before anything is read or written, as it is for a thumbnail
    TEST_F(GdalUtilToolTest, aRasterWhoseBlocksAreTooLargeToDecodeIsALimitToNormalizeAndWritesNothing)
    {
        const fs::path file =
            createSparseRaster(area_->getFolder() / "long-row.tif", 80000000, 1, 1, GDT_Float64, {"TILED=NO", "BLOCKYSIZE=1"});
        const fs::path out = area_->getFolder() / "long-row-normalized.tif";
        Server server;
        const auto response = server.ask(normalizeRequest(34, file, out));
        EXPECT_FALSE(response.ok);
        EXPECT_EQ(response.error, raster::ErrorCode::Limit) << response.message;
        EXPECT_NE(response.message.find("MiB a read of a raster may decode at once"), std::string::npos)
            << response.message;
        EXPECT_FALSE(fs::exists(out));
    }

    // ------------------------------------------------------------------ requests that fail

    TEST_F(GdalUtilToolTest, aRequestThatNamesNoOperationFileOrSizeToServeIsAnInternalErrorAndWritesNothing)
    {
        const raster::ThumbnailParams small{32, std::nullopt};
        const fs::path out = area_->getFolder() / "z.webp";
        raster::Request unknown = probeRequest(1, geotiff_);
        unknown.op = "bogus";
        // A path is absolute: the working directory of the program is not the one of the host
        const struct
        {
            const char *name;
            raster::Request request;
            const char *message;
        } cases[] = {{"an operation that does not exist", unknown, "bogus"},
                     {"a relative input", probeRequest(2, "ortho.tif"), "'path'"},
                     {"a normalize without output", normalizeRequest(3, jpeg_, fs::path()), "no out"},
                     {"a normalize to a relative output", normalizeRequest(4, jpeg_, "relative.tif"), "'out'"},
                     {"a thumbnail without output", thumbnailRequest(5, jpeg_, fs::path(), small), "no out"},
                     {"a thumbnail to a relative output", thumbnailRequest(6, jpeg_, "relative.webp", small), "'out'"},
                     {"a thumbnail of no size", thumbnailRequest(7, jpeg_, out, raster::ThumbnailParams{0, std::nullopt}), "size"}};
        Server server;
        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.name);
            const auto response = server.ask(c.request);
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, raster::ErrorCode::Internal);
            EXPECT_NE(response.message.find(c.message), std::string::npos) << response.message;
        }
        for (const fs::path &file : {fs::path("relative.tif"), fs::path("relative.webp"), out})
            EXPECT_FALSE(fs::exists(file)) << file;
    }

    TEST_F(GdalUtilToolTest, badLinesAreAnsweredAndDoNotStopTheServer)
    {
        Server server;
        const auto garbage = server.ask("not json");
        EXPECT_FALSE(garbage.ok);
        EXPECT_EQ(garbage.error, raster::ErrorCode::Internal);
        EXPECT_EQ(garbage.id, std::nullopt);

        const auto noOp = server.ask(R"({"id":31,"path":"/a.tif"})");
        EXPECT_FALSE(noOp.ok);
        EXPECT_EQ(noOp.id, std::optional<int64_t>(31)) << "the answer names the request it could read the id of";

        const auto badParams =
            server.ask(R"({"id":32,"op":"probe","path":")" + io::toUtf8(geotiff_) + R"(","params":{"kind":"mesh"}})");
        EXPECT_FALSE(badParams.ok);
        EXPECT_EQ(badParams.error, raster::ErrorCode::Internal);

        // An empty line is not a request and gets no answer: the next response is the next request's
        server.send("");
        EXPECT_TRUE(server.ask(probeRequest(33, geotiff_)).ok);
    }

    TEST_F(GdalUtilToolTest, aRequestLineOverTheLimitIsAnsweredAndDropped)
    {
        Server server;
        server.send(std::string(raster::kMaxLineBytes + 1, 'x'));
        const auto response = raster::decodeResponse(server.receive());
        EXPECT_FALSE(response.ok);
        EXPECT_EQ(response.error, raster::ErrorCode::Internal);
        EXPECT_NE(response.message.find("16 MiB"), std::string::npos) << response.message;
        EXPECT_TRUE(server.ask(probeRequest(1, geotiff_)).ok);
    }

    // ------------------------------------------------------------------ the stream

    TEST_F(GdalUtilToolTest, standardOutputCarriesNothingButResponses)
    {
        // Verbose logging, which a library may print where it likes: it all goes to standard error
        process::SessionOptions options;
        options.envOverrides = {{"DDB_DEBUG", "1"}};
        Server server(options);
        server.send(raster::encodeRequest(probeRequest(1, geotiff_)));
        server.send(raster::encodeRequest(probeRequest(2, fakeRaster_)));
        server.send(raster::encodeRequest(probeRequest(3, geojson_, vectorParams())));
        for (int i = 1; i <= 3; i++)
        {
            const std::string line = server.receive();
            const auto response = raster::decodeResponse(line); // throws on anything else
            EXPECT_EQ(response.id, std::optional<int64_t>(i));
        }
    }

    TEST_F(GdalUtilToolTest, requestsSentBeforeReadingAreAnsweredInOrder)
    {
        Server server;
        for (int64_t id = 100; id < 108; id++)
            server.send(raster::encodeRequest(probeRequest(id, id % 2 == 0 ? geotiff_ : fakeRaster_)));
        for (int64_t id = 100; id < 108; id++)
        {
            const auto response = raster::decodeResponse(server.receive());
            EXPECT_EQ(response.id, std::optional<int64_t>(id));
            EXPECT_EQ(response.ok, id % 2 == 0);
        }
    }

    TEST_F(GdalUtilToolTest, theServerEndsAtTheEndOfItsInput)
    {
        Server server;
        EXPECT_TRUE(server.ask(probeRequest(1, geotiff_)).ok);
        server.session().closeStdin();
        const auto eof = server.session().readLine(patiently(), raster::kMaxLineBytes);
        EXPECT_EQ(eof.status, Session::ReadStatus::Eof);
        ASSERT_TRUE(server.session().wait(patiently()));
        EXPECT_TRUE(server.session().exitStatus().exited);
        EXPECT_EQ(server.session().exitStatus().exitCode, 0);
    }

    // ------------------------------------------------------------------ --request

    USER_OPEN_TEST_F(GdalUtilToolTest, oneRequestOnTheCommandLineGivesOneResponseLine)
    {
        const ToolRun run = runTool({"--request", raster::encodeRequest(probeRequest(41, geotiff_))});
        ASSERT_EQ(run.lines.size(), 1u) << run.stderrText;
        const auto response = raster::decodeResponse(run.lines[0]);
        EXPECT_TRUE(response.ok);
        EXPECT_EQ(response.id, std::optional<int64_t>(41));
        EXPECT_EQ(response.result, raster::toJson(raster::probe(geotiff_, raster::ProbeParams())));
        EXPECT_TRUE(run.exited);
        EXPECT_EQ(run.exitCode, 0);
    }

    TEST_F(GdalUtilToolTest, aRequestOnTheCommandLineThatFailsOrIsNoneIsAnsweredAndExitsWithOne)
    {
        const std::pair<std::string, raster::ErrorCode> cases[] = {
            {raster::encodeRequest(probeRequest(42, fakeRaster_)), raster::ErrorCode::Unreadable},
            {"{}", raster::ErrorCode::Internal}};
        for (const auto &[line, error] : cases)
        {
            SCOPED_TRACE(line);
            const ToolRun run = runTool({"--request", line});
            EXPECT_EQ(run.lines.size(), 1u);
            if (run.lines.empty())
                continue;
            const auto response = raster::decodeResponse(run.lines[0]);
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, error);
            EXPECT_EQ(run.exitCode, 1);
        }
    }

    // ------------------------------------------------------------------ the host client on the real program

    // A DXF with one point at UTM coordinates of zone 32N: GDAL's DXF driver ignores a same-name
    // .prj, DroneDB reads it, so the point is on the map with the .prj and in drawing coordinates
    // without
    fs::path writeDrawing(const fs::path &dxf, bool withPrj)
    {
        writeFile(dxf,
                  "0\nSECTION\n2\nHEADER\n0\nENDSEC\n"
                  "0\nSECTION\n2\nENTITIES\n0\nPOINT\n8\n0\n10\n500000.0\n20\n5000000.0\n30\n0.0\n0\nENDSEC\n0\nEOF\n");
        if (withPrj)
        {
            fs::path prj = dxf;
            prj.replace_extension(".prj");
            writeFile(prj, cad::prjContent("EPSG:32632"));
        }
        return dxf;
    }

    USER_OPEN_TEST_F(GdalUtilToolTest, theHostClientProbesThroughTheRealProgramWhatTheProcessFinds)
    {
        raster::GdalUtilHelper helper;

        const raster::ProbeResult raster = helper.probe(geotiff_, raster::ProbeParams());
        EXPECT_EQ(raster.type, "GeoRaster");
        EXPECT_EQ(toJson(raster), toJson(ddb::raster::probe(geotiff_, raster::ProbeParams())));

        const raster::ProbeResult vector = helper.probe(geojson_, vectorParams());
        EXPECT_EQ(vector.type, "Vector");
        EXPECT_EQ(toJson(vector), toJson(ddb::raster::probe(geojson_, vectorParams())));

        try
        {
            helper.probe(fakeRaster_, raster::ProbeParams());
            FAIL() << "no exception";
        }
        catch (const raster::RasterOpException &e)
        {
            EXPECT_EQ(e.code(), raster::ErrorCode::Unreadable);
        }
        // One helper served all three: a failure of a file is no failure of the helper
        EXPECT_EQ(helper.startedHelpers(), 1u);
        helper.shutdown();
    }

    // The .prj the host ignores in its thread (the index re-reads a drawing right after the .prj
    // left the index, while the file is still on disk) must not count in the helper either
    TEST_F(GdalUtilToolTest, theSidecarThatTheHostDecidedIsTheOneThatGivesTheDrawingItsCoordinateSystem)
    {
        const fs::path dxf = writeDrawing(area_->getFolder() / "site.dxf", true);
        fs::path prj = dxf;
        prj.replace_extension(".prj");

        raster::GdalUtilHelper helper;
        raster::ProbeParams params = vectorParams();
        params.source = dxf;

        // Not told: the helper reads the .prj it finds
        raster::ProbeResult found = helper.probe(dxf, params);
        EXPECT_TRUE(found.properties.at("georeferenced").get<bool>());
        EXPECT_EQ(found.properties.at("vector").at("crs").at("source"), "prj");
        EXPECT_FALSE(found.polygonGeom.empty());

        // Told that none counts
        params.sidecarDecided = true;
        raster::ProbeResult ignored = helper.probe(dxf, params);
        EXPECT_FALSE(ignored.properties.at("georeferenced").get<bool>());
        EXPECT_TRUE(ignored.polygonGeom.empty());

        // Told which one counts
        params.sidecar = prj;
        EXPECT_TRUE(helper.probe(dxf, params).properties.at("georeferenced").get<bool>());
        helper.shutdown();
    }

    TEST_F(GdalUtilToolTest, aDrawingWhoseSidecarTheIndexIgnoresIsLocalThroughTheRealProgram)
    {
        const fs::path dxf = writeDrawing(area_->getFolder() / "site.dxf", true);
        fs::path prj = dxf;
        prj.replace_extension(".prj");

        Entry withPrj;
        parseEntry(dxf, area_->getFolder(), withPrj, false);
        EXPECT_TRUE(withPrj.properties.at("georeferenced").get<bool>());

        cad::IgnoredSidecarScope ignore({prj});
        Entry withoutPrj;
        parseEntry(dxf, area_->getFolder(), withoutPrj, false);
        EXPECT_FALSE(withoutPrj.properties.at("georeferenced").get<bool>());
        EXPECT_TRUE(withoutPrj.polygon_geom.empty());
    }

    // ------------------------------------------------------------------ the builds

    raster::Request buildRequest(int64_t id, const char *op, const fs::path &path, const fs::path &out, const json &params)
    {
        raster::Request request;
        request.id = id;
        request.op = op;
        request.path = path;
        request.out = out;
        request.params = params;
        return request;
    }

    // What two builds of the same raster must share: size, bands, geotransform, projection and the
    // pixels of every band (GDAL's checksum of the whole band)
    json describeRaster(const fs::path &file)
    {
        GDALDatasetH dataset = GDALOpen(io::toUtf8(file).c_str(), GA_ReadOnly);
        EXPECT_NE(dataset, nullptr) << file;
        if (dataset == nullptr)
            return json::object();
        double gt[6] = {0};
        GDALGetGeoTransform(dataset, gt);
        json bands = json::array();
        for (int b = 1; b <= GDALGetRasterCount(dataset); b++)
        {
            GDALRasterBandH band = GDALGetRasterBand(dataset, b);
            bands.push_back({{"type", GDALGetDataTypeName(GDALGetRasterDataType(band))},
                             {"checksum", GDALChecksumImage(band, 0, 0, GDALGetRasterXSize(dataset), GDALGetRasterYSize(dataset))}});
        }
        json result = {{"size", {GDALGetRasterXSize(dataset), GDALGetRasterYSize(dataset)}},
                       {"geotransform", std::vector<double>(gt, gt + 6)},
                       {"projection", GDALGetProjectionRef(dataset)},
                       {"overviews", GDALGetOverviewCount(GDALGetRasterBand(dataset, 1))},
                       {"maskFlags", GDALGetMaskFlags(GDALGetRasterBand(dataset, 1))},
                       {"bands", bands}};
        GDALClose(dataset);
        return result;
    }

    // The statistics sidecar of a COG without the time it was computed at
    json statsOf(const fs::path &cog)
    {
        json stats = json::parse(readFile(io::concat(cog, ".stats.json")));
        stats.erase("computedAt");
        return stats;
    }

    USER_OPEN_TEST_F(GdalUtilToolTest, aCogBuiltByTheProgramEqualsTheCogBuiltInTheProcess)
    {
        const fs::path inProcess = area_->getFolder() / "in-process.tif";
        raster::buildCogFile(geotiff_, inProcess, raster::CogParams(), raster::ProgressCallback());

        const fs::path byProgram = area_->getFolder() / "by-program.tif";
        const ToolRun run = runTool({"--request", raster::encodeRequest(buildRequest(51, raster::op::kCog, geotiff_, byProgram, json::object()))});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        const auto response = raster::decodeResponse(run.lines.back());
        ASSERT_TRUE(response.ok) << response.message;
        EXPECT_EQ(run.exitCode, 0);

        const json expected = describeRaster(inProcess);
        EXPECT_EQ(describeRaster(byProgram), expected);
        EXPECT_NE(expected.at("projection").get<std::string>().find("3857"), std::string::npos) << "Web Mercator";
        EXPECT_EQ(expected.at("bands").size(), 3u);
        EXPECT_EQ(statsOf(byProgram), statsOf(inProcess));
    }

    TEST_F(GdalUtilToolTest, theProgressOfACogReachesTheHostBeforeTheResponse)
    {
        const fs::path out = area_->getFolder() / "progress.tif";
        const ToolRun run = runTool({"--request", raster::encodeRequest(buildRequest(52, raster::op::kCog, geotiff_, out, json::object()))});
        ASSERT_GE(run.lines.size(), 2u) << run.stderrText;

        std::vector<double> progress;
        for (size_t i = 0; i + 1 < run.lines.size(); i++)
        {
            const auto fraction = raster::decodeProgress(run.lines[i]);
            ASSERT_TRUE(fraction.has_value()) << "only progress lines come before the response: " << run.lines[i];
            progress.push_back(*fraction);
        }
        EXPECT_TRUE(std::is_sorted(progress.begin(), progress.end()));
        EXPECT_GE(progress.front(), 0.0);
        EXPECT_DOUBLE_EQ(progress.back(), 1.0);
        EXPECT_FALSE(raster::decodeProgress(run.lines.back()).has_value());
        EXPECT_TRUE(raster::decodeResponse(run.lines.back()).ok);

        // And the host client forwards them
        raster::GdalUtilHelper helper;
        std::vector<double> forwarded;
        helper.buildCog(geotiff_, area_->getFolder() / "forwarded.tif", json::object(),
                        [&forwarded](double fraction) { forwarded.push_back(fraction); });
        ASSERT_FALSE(forwarded.empty());
        EXPECT_DOUBLE_EQ(forwarded.back(), 1.0);
    }

    // A COG of `source` with another compression than the one libddb gives it, written by GDAL's
    // COG driver at the grid of the source: an optimized COG (Web Mercator, tiles of 256 pixels,
    // overviews) that is not on the tile grid of Web Mercator when the source is not
    fs::path writeForeignCog(const fs::path &folder, const fs::path &source)
    {
        const fs::path foreign = folder / io::concat(source.stem(), "-foreign-cog.tif");
        GDALDatasetH input = GDALOpen(io::toUtf8(source).c_str(), GA_ReadOnly);
        EXPECT_NE(input, nullptr);
        char **options = CSLSetNameValue(nullptr, "COMPRESS", "DEFLATE");
        options = CSLSetNameValue(options, "BLOCKSIZE", "256");
        GDALDatasetH copy = GDALCreateCopy(GDALGetDriverByName("COG"), io::toUtf8(foreign).c_str(), input, FALSE, options, nullptr, nullptr);
        CSLDestroy(options);
        EXPECT_NE(copy, nullptr);
        GDALClose(copy);
        GDALClose(input);
        return foreign;
    }

    // The grid, the coordinate system and every band (type, nodata, colour, all of its pixels) of
    // `actual` are the ones of `expected`
    void expectSameRaster(const fs::path &actual, const fs::path &expected)
    {
        GDALDatasetH a = GDALOpen(io::toUtf8(actual).c_str(), GA_ReadOnly);
        GDALDatasetH e = GDALOpen(io::toUtf8(expected).c_str(), GA_ReadOnly);
        ASSERT_NE(a, nullptr) << actual;
        ASSERT_NE(e, nullptr) << expected;
        const int width = GDALGetRasterXSize(e);
        const int height = GDALGetRasterYSize(e);
        EXPECT_EQ(GDALGetRasterXSize(a), width);
        EXPECT_EQ(GDALGetRasterYSize(a), height);
        double gtA[6] = {0}, gtE[6] = {0};
        EXPECT_EQ(GDALGetGeoTransform(a, gtA), CE_None);
        EXPECT_EQ(GDALGetGeoTransform(e, gtE), CE_None);
        EXPECT_EQ(std::vector<double>(gtA, gtA + 6), std::vector<double>(gtE, gtE + 6));
        EXPECT_TRUE(OSRIsSame(GDALGetSpatialRef(a), GDALGetSpatialRef(e)));
        ASSERT_EQ(GDALGetRasterCount(a), GDALGetRasterCount(e));
        if (GDALGetRasterXSize(a) == width && GDALGetRasterYSize(a) == height)
            for (int b = 1; b <= GDALGetRasterCount(e); b++)
            {
                SCOPED_TRACE(b);
                GDALRasterBandH bandA = GDALGetRasterBand(a, b);
                GDALRasterBandH bandE = GDALGetRasterBand(e, b);
                EXPECT_EQ(GDALGetRasterDataType(bandA), GDALGetRasterDataType(bandE));
                EXPECT_EQ(GDALGetRasterColorInterpretation(bandA), GDALGetRasterColorInterpretation(bandE));
                int hasA = 0, hasE = 0;
                const double nodataA = GDALGetRasterNoDataValue(bandA, &hasA);
                const double nodataE = GDALGetRasterNoDataValue(bandE, &hasE);
                EXPECT_EQ(hasA, hasE);
                if (hasA && hasE)
                {
                    EXPECT_EQ(nodataA, nodataE);
                }
                std::vector<double> pixelsA(static_cast<size_t>(width) * height);
                std::vector<double> pixelsE(pixelsA.size());
                ASSERT_EQ(GDALRasterIO(bandA, GF_Read, 0, 0, width, height, pixelsA.data(), width, height, GDT_Float64, 0, 0), CE_None);
                ASSERT_EQ(GDALRasterIO(bandE, GF_Read, 0, 0, width, height, pixelsE.data(), width, height, GDT_Float64, 0, 0), CE_None);
                EXPECT_TRUE(pixelsA == pixelsE) << "every pixel of the band is the one of the input";
            }
        GDALClose(a);
        GDALClose(e);
    }

    // The compression GDAL reports for a raster (LZW, DEFLATE, JPEG, YCbCr JPEG...)
    std::string compressionOf(const fs::path &file)
    {
        GDALDatasetH dataset = GDALOpen(io::toUtf8(file).c_str(), GA_ReadOnly);
        EXPECT_NE(dataset, nullptr) << file;
        if (dataset == nullptr)
            return std::string();
        const char *compression = GDALGetMetadataItem(dataset, "COMPRESSION", "IMAGE_STRUCTURE");
        std::string result = compression ? compression : "";
        GDALClose(dataset);
        return result;
    }

    // Builds the COG of `input` with the program and checks it is an optimized COG at the grid of
    // the input with all of its pixels, written again by GDAL with a lossless compression
    void expectEncodedAgainAtItsOwnGrid(const fs::path &input, const fs::path &out)
    {
        ASSERT_TRUE(raster::probe(input, raster::ProbeParams()).isCog) << "the input is a COG already";

        raster::GdalUtilHelper helper;
        helper.buildCog(input, out, json::object(), raster::ProgressCallback());

        EXPECT_NE(readFile(out), readFile(input)) << "a file of a user is never copied";
        EXPECT_TRUE(raster::probe(out, raster::ProbeParams()).isCog);
        // Not resampled to the tile grid: the same pixels at the same place
        expectSameRaster(out, input);
        EXPECT_EQ(compressionOf(out).find("JPEG"), std::string::npos) << "a lossless input stays lossless";
        EXPECT_TRUE(fs::exists(io::concat(out, ".stats.json")));
    }

    USER_OPEN_TEST_F(GdalUtilToolTest, aCogIsEncodedAgainWithoutLossAndNeverCopied)
    {
        testutils::GeoRasterSpec uint16;
        uint16.width = 600;
        uint16.height = 600;
        uint16.bands = 1;
        uint16.type = GDT_UInt16;
        uint16.epsg = 3857;
        uint16.originX = 1000000.0;
        uint16.originY = 5000000.0;
        uint16.pixelSize = 50.0;
        uint16.value = [](int, int x, int y) { return static_cast<double>((x * 7 + y * 13) % 4000); };

        // Eight-bit RGB, which libddb compresses with JPEG when it resamples a raster
        testutils::GeoRasterSpec rgb;
        rgb.width = 700;
        rgb.height = 500;
        rgb.bands = 3;
        rgb.type = GDT_Byte;
        rgb.epsg = 3857;
        rgb.originX = -10240777.0;
        rgb.originY = 5916486.0;
        rgb.pixelSize = 0.0731;
        rgb.value = [](int band, int x, int y) { return static_cast<double>((x * band + y * 3) % 256); };

        for (const auto &[name, spec] : {std::pair("uint16", uint16), std::pair("rgb", rgb)})
        {
            SCOPED_TRACE(name);
            const fs::path source = testutils::createGeoRaster(area_->getFolder() / (std::string(name) + ".tif"), spec);
            const fs::path foreign = writeForeignCog(area_->getFolder(), source);
            expectEncodedAgainAtItsOwnGrid(foreign, area_->getFolder() / (std::string(name) + "-again.tif"));
        }
    }

    // The files of a folder with their sizes, relative to it, with '/' separators
    std::map<std::string, std::uintmax_t> filesOf(const fs::path &folder)
    {
        std::map<std::string, std::uintmax_t> files;
        for (const auto &entry : fs::recursive_directory_iterator(folder))
            if (entry.is_regular_file())
                files[io::toGenericUtf8(entry.path().lexically_relative(folder))] = entry.file_size();
        return files;
    }

    // A text cloud of `points` points over a 10 x 10 square
    fs::path writeTextCloud(const fs::path &file, int points)
    {
        std::ofstream xyz(file);
        for (int i = 0; i < points; i++)
            xyz << i % 11 << " " << (i * 7) % 11 << " " << i % 3 << "\n";
        return file;
    }

    // The program builds the COPC that the operation builds in the process, of the clouds of the
    // request wherever they lie, and reports its progress before its response
    TEST_F(GdalUtilToolTest, theCopcOfTheProgramIsTheOneBuiltInTheProcess)
    {
        // Three folders side by side: a confined program reads the second cloud only when it is told
        const fs::path first = writeTextCloud(area_->getFolder("a") / "first.xyz", 50);
        const fs::path second = writeTextCloud(area_->getFolder("b") / "second.xyz", 30);
        raster::CopcParams params;
        params.inputs = {second};
        params.threads = 2;

        const fs::path inProcess = area_->getFolder("process") / "cloud.copc.laz";
        raster::buildCopcFile(first, inProcess, params, raster::ProgressCallback());

        const fs::path byProgram = area_->getFolder("program") / "cloud.copc.laz";
        const ToolRun run = runTool({"--request", raster::encodeRequest(buildRequest(57, raster::op::kCopc, first, byProgram,
                                                                                    raster::toJson(params)))});
        ASSERT_GE(run.lines.size(), 2u) << run.stderrText;
        ASSERT_TRUE(raster::decodeResponse(run.lines.back()).ok) << run.lines.back();
        std::vector<double> progress;
        for (size_t i = 0; i + 1 < run.lines.size(); i++)
        {
            const auto fraction = raster::decodeProgress(run.lines[i]);
            ASSERT_TRUE(fraction.has_value()) << "only progress lines come before the response: " << run.lines[i];
            progress.push_back(*fraction);
        }
        EXPECT_TRUE(std::is_sorted(progress.begin(), progress.end()));
        EXPECT_DOUBLE_EQ(progress.back(), 1.0);

        EXPECT_EQ(readFile(byProgram), readFile(inProcess)) << "the build is the same whatever runs it";
        PointCloudInfo info;
        ASSERT_TRUE(getCopcInfo(io::toUtf8(byProgram), info));
        EXPECT_EQ(info.pointCount, 80u);
        EXPECT_EQ(filesOf(byProgram.parent_path()).size(), 1u) << "the COPC alone, no sidecar";
    }

    TEST_F(GdalUtilToolTest, aBuildOfAFileItCannotUseFailsAndLeavesNothingToPublish)
    {
        const fs::path noProjection = area_->getFolder() / "plain.tif";
        ASSERT_TRUE(adoptDataset(GDALCreate(GDALGetDriverByName("GTiff"), io::toUtf8(noProjection).c_str(), 16, 16, 1,
                                            GDT_Byte, nullptr)));
        const fs::path junkCloud = area_->getFolder() / "junk.las";
        writeFile(junkCloud, "this is not a point cloud");
        const fs::path junkVector = area_->getFolder() / "bad.geojson";
        writeFile(junkVector, "this is not a vector");

        const fs::path stage = area_->getFolder("stage");
        const struct
        {
            const char *name;
            const char *op;
            fs::path path;
            fs::path out;
            json params;
            raster::ErrorCode error;
        } cases[] = {
            {"a COG of a raster without projection", raster::op::kCog, noProjection, stage / "cog.tif", json::object(),
             raster::ErrorCode::Unreadable},
            {"a COPC of no point cloud", raster::op::kCopc, junkCloud, stage / "cloud.copc.laz", json::object(),
             raster::ErrorCode::Unreadable},
            {"a vector build of no vector", raster::op::kVector, junkVector, stage, json::object(),
             raster::ErrorCode::Unreadable},
            {"a photo without its footprint", raster::op::kGeoproject, jpeg_, stage / "photo.tif",
             json{{"width", 96}, {"height", 64}}, raster::ErrorCode::Internal}};
        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.name);
            const ToolRun run =
                runTool({"--request", raster::encodeRequest(buildRequest(53, c.op, c.path, c.out, c.params))});
            EXPECT_FALSE(run.lines.empty()) << run.stderrText;
            if (run.lines.empty())
                continue;
            const auto response = raster::decodeResponse(run.lines.back());
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, c.error) << response.message;
            EXPECT_EQ(run.exitCode, 1);
            EXPECT_TRUE(filesOf(stage).empty());
        }
    }

    TEST_F(GdalUtilToolTest, theLongBuildsRunOnlyOneShot)
    {
        Server server;
        for (const char *op : {"cog", "copc", "vector", "geoproject"})
        {
            SCOPED_TRACE(op);
            const auto response = server.ask(buildRequest(1, op, geotiff_, area_->getFolder() / "never", json::object()));
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, raster::ErrorCode::Internal);
            EXPECT_NE(response.message.find("--request"), std::string::npos) << response.message;
        }
        EXPECT_FALSE(fs::exists(area_->getFolder() / "never"));
    }


    USER_OPEN_TEST_F(GdalUtilToolTest, theVectorOutputsOfTheProgramAreTheOnesBuiltInTheProcess)
    {
        const fs::path inProcess = area_->getFolder() / "stage-process";
        const fs::path byProgram = area_->getFolder() / "stage-program";
        fs::create_directories(inProcess);
        fs::create_directories(byProgram);
        raster::buildVectorFiles(geojson_, inProcess, raster::VectorParams());

        const ToolRun run = runTool({"--request", raster::encodeRequest(buildRequest(54, raster::op::kVector, geojson_, byProgram, json::object()))});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        ASSERT_TRUE(raster::decodeResponse(run.lines.back()).ok) << run.lines.back();

        const auto expected = filesOf(inProcess);
        EXPECT_TRUE(expected.count("vec/source.gpkg"));
        EXPECT_TRUE(expected.count("mvt/metadata.json"));
        // The tiles are the same files; the GeoPackage has the same layers and features
        const auto produced = filesOf(byProgram);
        for (const auto &[name, size] : expected)
        {
            if (name != "vec/source.gpkg")
            {
                EXPECT_EQ(produced.at(name), size) << name;
            }
        }
        EXPECT_EQ(produced.size(), expected.size());

        for (const fs::path &stage : {inProcess, byProgram})
        {
            GDALDatasetH gpkg = GDALOpenEx(io::toUtf8(stage / "vec" / "source.gpkg").c_str(), GDAL_OF_VECTOR, nullptr, nullptr, nullptr);
            ASSERT_NE(gpkg, nullptr);
            ASSERT_EQ(GDALDatasetGetLayerCount(gpkg), 1);
            EXPECT_EQ(OGR_L_GetFeatureCount(GDALDatasetGetLayer(gpkg, 0), TRUE), 2);
            GDALClose(gpkg);
        }
    }

    TEST_F(GdalUtilToolTest, aVectorBuildRunsOnTheThreadsOfItsRequest)
    {
        const fs::path stage = area_->getFolder() / "stage-threads";
        fs::create_directories(stage);
        const ToolRun run = runTool({"--request", raster::encodeRequest(buildRequest(57, raster::op::kVector, geojson_, stage, json{{"threads", 2}}))});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        EXPECT_TRUE(raster::decodeResponse(run.lines.back()).ok) << run.lines.back();
        EXPECT_TRUE(filesOf(stage).count("mvt/metadata.json"));

        // A count of threads that is none is refused before anything is built
        const fs::path refused = area_->getFolder() / "stage-no-threads";
        fs::create_directories(refused);
        for (const json &threads : {json(0), json(4097), json("2")})
        {
            SCOPED_TRACE(threads.dump());
            const ToolRun bad = runTool({"--request", raster::encodeRequest(buildRequest(58, raster::op::kVector, geojson_, refused, json{{"threads", threads}}))});
            ASSERT_FALSE(bad.lines.empty()) << bad.stderrText;
            const auto response = raster::decodeResponse(bad.lines.back());
            EXPECT_FALSE(response.ok);
            EXPECT_EQ(response.error, raster::ErrorCode::Internal);
            EXPECT_NE(response.message.find("'threads'"), std::string::npos) << response.message;
            EXPECT_TRUE(filesOf(refused).empty());
        }
    }

    raster::GeoprojectParams photoParams()
    {
        raster::GeoprojectParams params;
        params.width = 96;
        params.height = 64;
        params.footprint = {{{9.100, 45.300}, {9.100, 45.299}, {9.102, 45.299}, {9.102, 45.300}}};
        params.outsize = "100%";
        return params;
    }

    USER_OPEN_TEST_F(GdalUtilToolTest, aPhotoIsGeoprojectedByTheProgramLikeInTheProcess)
    {
        const fs::path inProcess = area_->getFolder() / "projected-process.tif";
        raster::geoprojectImage(jpeg_, inProcess, photoParams());

        const fs::path byProgram = area_->getFolder() / "projected-program.tif";
        const ToolRun run =
            runTool({"--request", raster::encodeRequest(buildRequest(57, raster::op::kGeoproject, jpeg_, byProgram,
                                                                     raster::toJson(photoParams())))});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        const auto response = raster::decodeResponse(run.lines.back());
        ASSERT_TRUE(response.ok) << response.message;

        const json expected = describeRaster(inProcess);
        EXPECT_EQ(describeRaster(byProgram), expected);
        EXPECT_EQ(expected.at("bands").size(), 3u) << "RGB, the footprint in the mask";
        EXPECT_EQ(expected.at("maskFlags"), GMF_PER_DATASET);
        EXPECT_NE(expected.at("projection").get<std::string>().find("4326"), std::string::npos);
    }

    // The tile of zoom 16 that holds the middle of the footprint of photoParams(), as an XYZ row
    raster::PhotoTileParams photoTileParams()
    {
        raster::PhotoTileParams tile;
        static_cast<raster::PhotoGeoreference &>(tile) = photoParams();
        tile.z = 16;
        const double n = std::pow(2.0, tile.z);
        const double lat = 45.2995 * std::acos(-1.0) / 180.0;
        tile.x = static_cast<int>((9.101 + 180.0) / 360.0 * n);
        tile.y = static_cast<int>((1.0 - std::asinh(std::tan(lat)) / std::acos(-1.0)) / 2.0 * n);
        return tile;
    }

    USER_OPEN_TEST_F(GdalUtilToolTest, aPhotoTileIsDrawnByTheProgramLikeInTheProcess)
    {
        const fs::path inProcess = area_->getFolder() / "tile-process.png";
        raster::photoTile(jpeg_, inProcess, photoTileParams());

        const fs::path byProgram = area_->getFolder() / "tile-program.png";
        const ToolRun run = runTool({"--request", raster::encodeRequest(buildRequest(59, raster::op::kPhotoTile, jpeg_,
                                                                                     byProgram,
                                                                                     raster::toJson(photoTileParams())))});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        const auto response = raster::decodeResponse(run.lines.back());
        ASSERT_TRUE(response.ok) << response.message;
        EXPECT_EQ(response.result.at("bytes"), fs::file_size(byProgram));

        const auto expected = testutils::decodeImageFile(inProcess);
        const auto drawn = testutils::decodeImageFile(byProgram);
        EXPECT_EQ(drawn.width, 256);
        EXPECT_EQ(drawn.bands, expected.bands);
        EXPECT_GT(std::count(drawn.alpha().begin(), drawn.alpha().end(), 255), 0) << "the photo is in the tile";
        EXPECT_GT(std::count(drawn.alpha().begin(), drawn.alpha().end(), 0), 0) << "and only where its footprint is";
    }

    // ------------------------------------------------------------------ the folder of an output

    // A folder of a user (here one of the test area, which has no low integrity label on Windows)
    // that holds a program, and a GeoTIFF to build from, outside it
    struct UserFolder
    {
        TestArea area;
        fs::path folder;
        fs::path program;
        fs::path input;

        explicit UserFolder(const std::string &name)
            : area(name, true), folder(area.getFolder("outputs")), program(folder / "program.exe")
        {
            std::ofstream(program) << "a program in the folder of an output";
            testutils::GeoRasterSpec spec;
            spec.width = 64;
            spec.height = 64;
            input = testutils::createGeoRaster(area.getFolder("inputs") / "ortho.tif", spec);
        }
    };

#ifdef _WIN32
    // Whether `path` has a low integrity label; a label that cannot be read fails the test
    bool lowLabelled(const fs::path &path)
    {
        bool low = false;
        std::string error;
        EXPECT_TRUE(sandbox::windows::hasLowIntegrityLabel(io::toUtf8(path), &low, &error))
            << error;
        return low;
    }

    // The confined program writes only in a folder that has a low integrity label, and gives none:
    // Windows would give it to every file of the folder, and the programs among them would start
    // at low integrity from then on. A build into a folder without it is refused.
    TEST(GdalUtilIntegrity, aBuildIntoAFolderWithoutTheLowLabelIsRefusedAndTheFolderKeepsItsLabel)
    {
        const UserFolder user("GdalUtilIntegrity.aBuildIntoAFolderWithoutTheLowLabelIsRefused");
        ASSERT_FALSE(lowLabelled(user.folder));

        const fs::path out = user.folder / "cog.tif";
        const raster::Request build = buildRequest(61, raster::op::kCog, user.input, out, json::object());
        const ToolRun run = runTool({"--request", raster::encodeRequest(build)});
        ASSERT_FALSE(run.lines.empty()) << run.stderrText;
        const auto response = raster::decodeResponse(run.lines.back());
        EXPECT_FALSE(response.ok);
        EXPECT_EQ(response.error, raster::ErrorCode::Internal);
        EXPECT_NE(response.message.find("low integrity label"), std::string::npos)
            << response.message;
        EXPECT_FALSE(fs::exists(out));
        EXPECT_FALSE(lowLabelled(user.folder));
        EXPECT_FALSE(lowLabelled(user.program));
    }
#endif

    // The host builds the COG into a private folder of its own beside the output (which it labels
    // on Windows while it is empty) and moves the COG and its statistics to their names: the
    // folder of the user gets nothing else, and on Windows it and its files keep their labels
    TEST(GdalUtilOutputFolder, aCogBuiltIntoAFolderOfAUserLeavesNothingElseThereAndNoLabel)
    {
        const UserFolder user("GdalUtilOutputFolder.aCogBuiltIntoAFolderOfAUser");
        const fs::path out = user.folder / "cog.tif";

        ddb::buildCog(io::toUtf8(user.input), io::toUtf8(out));

        EXPECT_TRUE(raster::writtenRasterOpens(out));
        EXPECT_TRUE(fs::exists(statsSidecarOf(out)));
        std::vector<fs::path> entries;
        for (const auto &entry : fs::directory_iterator(user.folder))
            entries.push_back(entry.path());
        std::sort(entries.begin(), entries.end());
        EXPECT_EQ(entries, (std::vector<fs::path>{out, statsSidecarOf(out), user.program}));
#ifdef _WIN32
        EXPECT_FALSE(lowLabelled(user.folder));
        EXPECT_FALSE(lowLabelled(user.program));
#endif
    }
}

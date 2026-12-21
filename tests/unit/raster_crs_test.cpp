/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The coordinate system of rasters: the preview of a CRS (DDBPreviewRasterCrs) and the raster helper
// operation it runs (crsProbe), on synthetic GeoTIFFs written here with GDAL and read by the program
// gdal-util.

#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "constants.h"
#include "contract_fixtures.h"
#include "crs_probe.h"
#include "crs_support.h"
#include "database.h"
#include "ddb.h"
#include "gdal_raii.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "raster_crs.h"
#include "raster_helper.h"
#include "real_raster_helper.h"
#include "test.h"
#include "testarea.h"

namespace
{
    using namespace ddb;

    // A raster on the ground of Wellington: 64 x 48 pixels of 0.5 m in NZTM2000 (EPSG:2193), whichever CRS
    // the file states
    constexpr std::array<double, 6> kWellington = {1750000.0, 0.5, 0.0, 5430000.0, 0.0, -0.5};

    // What a synthetic raster has: a geotransform, ground control points and a world file are the ways it can be
    // placed, the CRS is what the file states (of the points for a raster georeferenced by them)
    struct Source
    {
        int width = 64;
        int height = 48;
        std::optional<std::array<double, 6>> geoTransform = kWellington;
        std::string wkt;
        // [x, y] in the CRS of the points of the corners (0, 0), (width, 0), (width, height), (0, height)
        std::vector<std::array<double, 2>> gcps;
        // The text of a world file (<name>.tfw) next to the file
        std::string worldFile;
        // Written as a Cloud Optimized GeoTIFF: 1024 x 1024 pixels of a tiled layout with overviews
        bool cog = false;
    };

    std::string wktOf(const char *userInput)
    {
        OGRSpatialReference srs;
        EXPECT_EQ(setSrsFromUserInput(srs, userInput), OGRERR_NONE) << userInput;
        char *wkt = nullptr;
        srs.exportToWkt(&wkt);
        return takeGdalString(wkt);
    }

    void writeSource(const fs::path &path, const Source &source)
    {
        GDALDriver *tiff = GetGDALDriverManager()->GetDriverByName(source.cog ? "MEM" : "GTiff");
        const int width = source.cog ? 1024 : source.width, height = source.cog ? 1024 : source.height;
        std::unique_ptr<GDALDataset> dataset(
            tiff->Create(source.cog ? "" : path.string().c_str(), width, height, 1, GDT_Byte, nullptr));
        ASSERT_NE(dataset, nullptr);
        if (source.geoTransform)
        {
            double gt[6];
            std::copy(source.geoTransform->begin(), source.geoTransform->end(), gt);
            ASSERT_EQ(dataset->SetGeoTransform(gt), CE_None);
            if (!source.wkt.empty())
            {
                ASSERT_EQ(dataset->SetProjection(source.wkt.c_str()), CE_None);
            }
        }
        else if (!source.gcps.empty())
        {
            const double pixel[4][2] = {{0, 0}, {double(width), 0}, {double(width), double(height)}, {0, double(height)}};
            std::vector<GDAL_GCP> gcps;
            std::vector<std::string> ids;
            for (size_t i = 0; i < source.gcps.size(); i++)
                ids.push_back(std::to_string(i + 1));
            for (size_t i = 0; i < source.gcps.size(); i++)
                gcps.push_back({const_cast<char *>(ids[i].c_str()), const_cast<char *>(""), pixel[i][0], pixel[i][1],
                                source.gcps[i][0], source.gcps[i][1], 0.0});
            ASSERT_EQ(dataset->SetGCPs(static_cast<int>(gcps.size()), gcps.data(), source.wkt.c_str()), CE_None);
        }
        ASSERT_EQ(dataset->GetRasterBand(1)->Fill(7), CE_None);
        if (source.cog)
        {
            GDALDriver *cog = GetGDALDriverManager()->GetDriverByName("COG");
            const char *options[] = {"COMPRESS=DEFLATE", "BLOCKSIZE=256", nullptr};
            std::unique_ptr<GDALDataset> written(
                cog->CreateCopy(path.string().c_str(), dataset.get(), FALSE, const_cast<char **>(options), nullptr, nullptr));
            ASSERT_NE(written, nullptr);
        }
        else
            dataset.reset();
        if (!source.worldFile.empty())
        {
            fs::path world = path;
            world.replace_extension(".tfw");
            std::ofstream(world) << source.worldFile;
        }
    }

    // The files of the table below, by name
    struct File
    {
        std::string name;
        Source source;
    };

    const std::string kLocal = "LOCAL_CS[\"Site frame\",UNIT[\"metre\",1]]";

    Source gcpSource(const std::string &wkt)
    {
        Source source;
        source.geoTransform.reset();
        source.wkt = wkt;
        // The corners of the geotransform of kWellington: (0, 0), (64, 0), (64, 48), (0, 48)
        source.gcps = {{1750000.0, 5430000.0}, {1750032.0, 5430000.0}, {1750032.0, 5429976.0}, {1750000.0, 5429976.0}};
        return source;
    }

    Source degreesSource()
    {
        // A raster of degrees (Wellington), with no CRS
        Source source;
        source.geoTransform = std::array<double, 6>{174.79, 0.00001, 0.0, -41.27, 0.0, -0.00001};
        return source;
    }

    Source webMercatorCog()
    {
        // 1 km of Web Mercator at Wellington
        Source source;
        source.cog = true;
        source.geoTransform = std::array<double, 6>{19458000.0, 1.0, 0.0, -5030000.0, 0.0, -1.0};
        source.wkt = wktOf("EPSG:3857");
        return source;
    }

    std::vector<File> allFiles()
    {
        std::vector<File> files;
        const auto add = [&](const std::string &name, Source source) { files.push_back({name, std::move(source)}); };
        add("local.tif", [] { Source s; s.wkt = kLocal; return s; }());
        add("no-crs.tif", Source());
        add("tfw-only.tif", [] {
            Source s;
            s.geoTransform.reset();
            // The upper left pixel centre, the pixel size and no rotation, as a world file has them
            s.worldFile = "0.5\n0\n0\n-0.5\n1750000.25\n5429999.75\n";
            return s;
        }());
        add("gcp-only.tif", gcpSource(""));
        add("gcp-local.tif", gcpSource(kLocal));
        add("nothing.tif", [] { Source s; s.geoTransform.reset(); return s; }());
        add("nztm.tif", [] { Source s; s.wkt = wktOf("EPSG:2193"); return s; }());
        add("compound.tif", [] { Source s; s.wkt = wktOf("EPSG:2193+7839"); return s; }());
        add("degrees.tif", degreesSource());
        add("cog.tif", webMercatorCog());
        add("far.tif", [] {
            // Metres of the CRS of the next row, far outside any latitude
            Source s;
            s.geoTransform = std::array<double, 6>{500000.0, 0.5, 0.0, 5000000.0, 0.0, -0.5};
            return s;
        }());
        return files;
    }

    // The files of every test of the suite, in one dataset (made once)
    class RasterCrsPreview : public ::testing::Test
    {
      protected:
        static void SetUpTestSuite()
        {
            area_ = std::make_unique<TestArea>(std::string("RasterCrsPreview"), true);
            root_ = area_->getFolder("dataset");
            const fs::path sources = area_->getFolder("sources");
            std::vector<fs::path> inputs;
            for (const File &file : allFiles())
            {
                writeSource(sources / file.name, file.source);
                inputs.push_back(sources / file.name);
                if (!file.source.worldFile.empty())
                {
                    fs::path world = sources / file.name;
                    world.replace_extension(".tfw");
                    inputs.push_back(world);
                }
            }
            std::ofstream(sources / "a.txt") << "text";
            inputs.push_back(sources / "a.txt");
            contract::makeDataset(root_, inputs);
        }

        static void TearDownTestSuite()
        {
            DDBReleaseConnections(root_.string().c_str(), nullptr);
            area_.reset();
        }

        // The preview of the files at `names`, which must succeed
        static json preview(const std::vector<std::string> &names, const char *crs)
        {
            std::vector<const char *> paths;
            for (const std::string &name : names)
                paths.push_back(name.c_str());
            char *out = nullptr;
            EXPECT_EQ(DDBPreviewRasterCrs(root_.string().c_str(), paths.data(), static_cast<int>(paths.size()), crs, &out),
                      DDBERR_NONE)
                << DDBGetLastError();
            return out != nullptr ? contract::takeJson(out) : json();
        }

        static DDBErr previewError(const std::vector<std::string> &names, const char *crs)
        {
            std::vector<const char *> paths;
            for (const std::string &name : names)
                paths.push_back(name.c_str());
            char *out = nullptr;
            const DDBErr code =
                DDBPreviewRasterCrs(root_.string().c_str(), paths.data(), static_cast<int>(paths.size()), crs, &out);
            EXPECT_EQ(out, nullptr);
            return code;
        }

        static std::unique_ptr<TestArea> area_;
        static fs::path root_;
    };

    std::unique_ptr<TestArea> RasterCrsPreview::area_;
    fs::path RasterCrsPreview::root_;

    std::vector<std::string> codesOf(const json &file)
    {
        std::vector<std::string> codes;
        for (const json &warning : file.at("warnings"))
            codes.push_back(warning.at("code").get<std::string>());
        return codes;
    }

    // ---- what each file is under a CRS

    struct PlacementRow
    {
        const char *file;
        const char *crs;
        const char *currentKind;
        bool placeable;
        std::vector<std::string> warnings;
        // Part of the reason of a file that is not placeable
        const char *reason;
    };

    TEST_F(RasterCrsPreview, eachFileIsPlacedOrRefusedWithItsReason)
    {
        const std::vector<PlacementRow> rows = {
            {"local.tif", "EPSG:2193", "local", true, {}, ""},
            {"no-crs.tif", "EPSG:2193", "none", true, {}, ""},
            {"tfw-only.tif", "EPSG:2193", "none", true, {}, ""},
            {"gcp-only.tif", "EPSG:2193", "none", true, {}, ""},
            {"gcp-local.tif", "EPSG:2193", "local", true, {}, ""},
            {"nothing.tif", "EPSG:2193", "none", false, {}, "no georeference"},
            // The same CRS: nothing to warn of
            {"nztm.tif", "EPSG:2193", "projected", true, {}, ""},
            // The vertical part goes, unless the new CRS has one
            {"compound.tif", "EPSG:2193", "projected", true, {"vertical-dropped"}, ""},
            {"compound.tif", "EPSG:2193+7839", "projected", true, {}, ""},
            // The center, in another zone of UTM, outside its area of use
            {"nztm.tif", "EPSG:32633", "projected", true, {"outside-area-of-use"}, ""},
            // A CRS that states no area of use gives no such warning wherever the raster is
            {"nztm.tif", "+proj=utm +zone=33 +datum=WGS84", "projected", true, {}, ""},
            // Degrees labeled with a metric CRS: a position that exists, far from where the CRS is used
            {"degrees.tif", "EPSG:2193", "none", true, {"outside-area-of-use"}, ""},
            // Metres of a projected CRS read as the degrees of a geographic one: no such position
            {"far.tif", "EPSG:4326", "none", false, {}, "do not transform"},
            // A Cloud Optimized GeoTIFF loses its layout when its CRS changes, not when it is the same
            {"cog.tif", "EPSG:3395", "projected", true, {"cog-layout-lost"}, ""},
            {"cog.tif", "EPSG:3857", "projected", true, {}, ""},
        };
        for (const PlacementRow &row : rows)
        {
            SCOPED_TRACE(std::string(row.file) + " in " + row.crs);
            const json result = preview({row.file}, row.crs);
            ASSERT_EQ(result.at("files").size(), 1u);
            const json &file = result.at("files")[0];
            EXPECT_EQ(file.at("path"), row.file);
            EXPECT_EQ(file.at("current").at("kind"), row.currentKind);
            EXPECT_EQ(file.at("placeable"), row.placeable);
            EXPECT_EQ(codesOf(file), row.warnings);
            if (row.placeable)
            {
                EXPECT_TRUE(file.at("reason").is_null());
                EXPECT_EQ(file.at("footprint").size(), 5u);
                EXPECT_EQ(file.at("footprint")[0], file.at("footprint")[4]);
                EXPECT_EQ(file.at("center").size(), 2u);
            }
            else
            {
                EXPECT_NE(file.at("reason").get<std::string>().find(row.reason), std::string::npos)
                    << file.at("reason");
                EXPECT_TRUE(file.at("footprint").is_null());
                EXPECT_TRUE(file.at("center").is_null());
                // A sentence for a user: no path of the server
                EXPECT_EQ(file.at("reason").get<std::string>().find(io::toUtf8(root_)), std::string::npos);
            }
        }
    }

    TEST_F(RasterCrsPreview, theCrsAskedForIsDescribed)
    {
        struct Row
        {
            const char *text;
            const char *kind;
            std::optional<int> epsg;
            const char *name;
        };
        const std::vector<Row> rows = {
            {"EPSG:2193", "projected", 2193, "NZGD2000 / New Zealand Transverse Mercator 2000"},
            {"EPSG:4326", "geographic", 4326, "WGS 84"},
            // A compound CRS: the kind of its horizontal part, no code of its own
            {"EPSG:2193+7839", "projected", std::nullopt, "NZGD2000 / New Zealand Transverse Mercator 2000 + NZVD2016 height"},
            // A text without an authority code that PROJ finds equal to an EPSG CRS
            {"+proj=longlat +datum=WGS84 +no_defs", "geographic", 4326, nullptr},
        };
        for (const Row &row : rows)
        {
            SCOPED_TRACE(row.text);
            const json requested = preview({}, row.text).at("requested");
            EXPECT_EQ(requested.at("kind"), row.kind);
            if (row.epsg)
            {
                EXPECT_EQ(requested.at("epsg"), *row.epsg);
            }
            else
            {
                EXPECT_TRUE(requested.at("epsg").is_null());
            }
            if (row.name != nullptr)
            {
                EXPECT_EQ(requested.at("name"), row.name);
            }
        }
    }

    TEST_F(RasterCrsPreview, withoutACrsOnlyTheCurrentOneIsGiven)
    {
        const std::vector<std::string> names = {"local.tif", "no-crs.tif", "nothing.tif", "nztm.tif", "gcp-local.tif"};
        const json result = preview(names, nullptr);
        EXPECT_TRUE(result.at("requested").is_null());
        ASSERT_EQ(result.at("files").size(), names.size());
        const std::vector<std::string> kinds = {"local", "none", "none", "projected", "local"};
        const std::vector<bool> placeable = {true, true, false, true, true};
        for (size_t i = 0; i < names.size(); i++)
        {
            SCOPED_TRACE(names[i]);
            const json &file = result.at("files")[i];
            EXPECT_EQ(file.at("path"), names[i]);
            EXPECT_EQ(file.at("current").at("kind"), kinds[i]);
            EXPECT_EQ(file.at("placeable"), placeable[i]);
            EXPECT_TRUE(file.at("footprint").is_null());
            EXPECT_TRUE(file.at("center").is_null());
            EXPECT_TRUE(file.at("warnings").empty());
        }
        EXPECT_EQ(result.at("files")[3].at("current").at("epsg"), 2193);
    }

    // ---- the footprint is the one of the index

    TEST_F(RasterCrsPreview, theFootprintIsTheOneTheIndexGivesAfterTheCrsIsSet)
    {
        struct Row
        {
            const char *file;
            const char *crs;
            // The file as it will be once labeled
            Source labeled;
        };
        std::vector<Row> rows;
        for (const char *crs : {"EPSG:2193", "EPSG:32760", "EPSG:3857", "EPSG:4326"})
        {
            Source geotransform;
            geotransform.wkt = wktOf(crs);
            if (std::string(crs) == "EPSG:4326")
                geotransform.geoTransform = degreesSource().geoTransform;
            rows.push_back({std::string(crs) == "EPSG:4326" ? "degrees.tif" : "no-crs.tif", crs, geotransform});
            if (std::string(crs) != "EPSG:4326")
                rows.push_back({"gcp-only.tif", crs, gcpSource(wktOf(crs))});
        }

        TestArea area("RasterCrsPreview.labeled", true);
        int n = 0;
        for (const Row &row : rows)
        {
            SCOPED_TRACE(std::string(row.file) + " in " + row.crs);
            const json file = preview({row.file}, row.crs).at("files")[0];
            ASSERT_TRUE(file.at("placeable").get<bool>());

            // The same raster, with the CRS in the file, probed as the index does
            const fs::path labeledPath = area.getPath("labeled-" + std::to_string(n++) + ".tif");
            writeSource(labeledPath, row.labeled);
            testutils::RealRasterHelper helper;
            const raster::ProbeResult probed = helper.probe(labeledPath, raster::ProbeParams());
            ASSERT_EQ(probed.polygonGeom.points.size(), 5u);
            ASSERT_EQ(probed.pointGeom.points.size(), 1u);
            for (size_t i = 0; i < 5; i++)
            {
                EXPECT_NEAR(file.at("footprint")[i][0].get<double>(), probed.polygonGeom.points[i].x, 1e-6);
                EXPECT_NEAR(file.at("footprint")[i][1].get<double>(), probed.polygonGeom.points[i].y, 1e-6);
            }
            EXPECT_NEAR(file.at("center")[0].get<double>(), probed.pointGeom.points[0].x, 1e-6);
            EXPECT_NEAR(file.at("center")[1].get<double>(), probed.pointGeom.points[0].y, 1e-6);
        }
    }

    // ---- no pixel is read

    TEST_F(RasterCrsPreview, aFileWhoseCutOffPixelsCannotBeReadStillPreviews)
    {
        // A tiled GeoTIFF of raw pixels with its directory first: cut after the directory they are gone
        const fs::path whole = root_ / "whole.tif";
        {
            std::unique_ptr<GDALDataset> memory(
                GetGDALDriverManager()->GetDriverByName("MEM")->Create("", 512, 512, 1, GDT_Byte, nullptr));
            double gt[6];
            std::copy(kWellington.begin(), kWellington.end(), gt);
            memory->SetGeoTransform(gt);
            memory->SetProjection(wktOf("EPSG:2193").c_str());
            std::vector<uint8_t> noise(512 * 512);
            for (size_t i = 0; i < noise.size(); i++)
                noise[i] = static_cast<uint8_t>((i * 2654435761u) >> 24);
            ASSERT_EQ(memory->GetRasterBand(1)->RasterIO(GF_Write, 0, 0, 512, 512, noise.data(), 512, 512, GDT_Byte, 0, 0),
                      CE_None);
            const char *options[] = {"COMPRESS=NONE", "BLOCKSIZE=128", "OVERVIEWS=NONE", nullptr};
            std::unique_ptr<GDALDataset> written(GetGDALDriverManager()->GetDriverByName("COG")->CreateCopy(
                whole.string().c_str(), memory.get(), FALSE, const_cast<char **>(options), nullptr, nullptr));
            ASSERT_NE(written, nullptr);
        }
        const std::string content = [&] {
            std::ifstream in(whole, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }();
        ASSERT_GT(content.size(), 200000u);

        // Indexed whole; then its pixels are cut off
        char *out = nullptr;
        const std::string path = whole.string();
        const char *added[] = {path.c_str()};
        ASSERT_EQ(DDBAdd(root_.string().c_str(), added, 1, &out, false), DDBERR_NONE) << DDBGetLastError();
        DDBFree(out);
        std::ofstream(whole, std::ios::binary | std::ios::trunc) << content.substr(0, 6000);

        const json result = preview({"whole.tif"}, "EPSG:3395");
        const json &file = result.at("files")[0];
        EXPECT_TRUE(file.at("placeable").get<bool>());
        EXPECT_EQ(file.at("current").at("kind"), "projected");
        EXPECT_EQ(file.at("footprint").size(), 5u);

        EXPECT_EQ(DDBRemove(root_.string().c_str(), added, 1), DDBERR_NONE) << DDBGetLastError();
        fs::remove(whole);
    }

    // ---- what is asked for

    TEST_F(RasterCrsPreview, aTextThatIsNoUsableCrsIsRefused)
    {
        const std::string prj = io::toUtf8(root_ / "named.prj");
        std::ofstream(prj) << wktOf("EPSG:2193");
        const std::vector<std::string> texts = {
            "",
            "abc",
            "EPSG:999999",
            // A local, a geocentric and a vertical CRS put nothing on the map
            "LOCAL_CS[\"Site frame\",UNIT[\"metre\",1]]",
            "EPSG:4978",
            "EPSG:5703",
            // GDAL would read these as a file and as a download
            prj,
            "/etc/hostname",
            "http://example.com/crs.wkt",
            "https://example.com/crs.json",
            "/vsimem/crs.wkt",
        };
        for (const std::string &text : texts)
        {
            SCOPED_TRACE(text);
            EXPECT_EQ(previewError({"no-crs.tif"}, text.c_str()), DDBERR_INVALIDARGS);
            EXPECT_NE(std::string(DDBGetLastError()).find("coordinate system"), std::string::npos) << DDBGetLastError();
        }
        fs::remove(prj);
    }

    TEST_F(RasterCrsPreview, theTextIsCheckedBeforeAnythingIsReadOrStarted)
    {
        struct CountingHelper : testutils::RealRasterHelper
        {
            json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                         const raster::ProgressCallback &progress) override
            {
                calls++;
                return RealRasterHelper::operate(op, path, out, params, progress);
            }
            std::atomic<int> calls{0};
        } helper;
        const raster::ScopedRasterHelper installed(helper);

        // A path that is not in the index does not matter: the text is refused first
        EXPECT_EQ(previewError({"missing.tif"}, "abc"), DDBERR_INVALIDARGS);
        EXPECT_EQ(helper.calls, 0);
        // Nothing to read: no path with a CRS checks the text alone
        const json checked = preview({}, "EPSG:2193");
        EXPECT_EQ(checked.at("requested").at("epsg"), 2193);
        EXPECT_TRUE(checked.at("files").empty());
        EXPECT_EQ(helper.calls, 0);
    }

    TEST_F(RasterCrsPreview, theArgumentsAreChecked)
    {
        const std::string r = root_.string();
        const char *one[] = {"no-crs.tif"};
        char *out = nullptr;
        EXPECT_EQ(DDBPreviewRasterCrs(nullptr, one, 1, "EPSG:2193", &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBPreviewRasterCrs(r.c_str(), one, 1, "EPSG:2193", nullptr), DDBERR_INVALIDARGS);
        // No path and no CRS has nothing to do
        EXPECT_EQ(DDBPreviewRasterCrs(r.c_str(), nullptr, 0, nullptr, &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBPreviewRasterCrs(r.c_str(), one, -1, "EPSG:2193", &out), DDBERR_INVALIDARGS);
        // At most 100 paths
        std::vector<const char *> many(101, "no-crs.tif");
        EXPECT_EQ(DDBPreviewRasterCrs(r.c_str(), many.data(), 101, "EPSG:2193", &out), DDBERR_INVALIDARGS);
        const char *escaping[] = {"../a.tif"};
        EXPECT_EQ(DDBPreviewRasterCrs(r.c_str(), escaping, 1, "EPSG:2193", &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(out, nullptr);

        // A path that is not a raster of the index
        EXPECT_EQ(previewError({"missing.tif"}, "EPSG:2193"), DDBERR_NOTFOUND);
        EXPECT_EQ(previewError({"no-crs.tif", "missing.tif"}, nullptr), DDBERR_NOTFOUND);
        EXPECT_EQ(previewError({"a.txt"}, "EPSG:2193"), DDBERR_NOTFOUND);
        // 100 paths are fine, a path may repeat
        EXPECT_EQ(preview(std::vector<std::string>(100, "no-crs.tif"), "EPSG:2193").at("files").size(), 100u);
    }

    // ---- one read of the index and one run of the helper

    namespace
    {
        // A connection to the index that counts the statements it runs
        class CountingDatabase : public Database
        {
          public:
            void count()
            {
                sqlite3_trace_v2(
                    db,
                    SQLITE_TRACE_STMT,
                    [](unsigned, void *counter, void *, void *) {
                        ++*static_cast<int *>(counter);
                        return 0;
                    },
                    &statements);
            }
            int statements = 0;
        };
    } // namespace

    TEST_F(RasterCrsPreview, theIndexIsReadOnceAndTheHelperRunsOnceWhateverTheNumberOfFiles)
    {
        struct CountingHelper : testutils::RealRasterHelper
        {
            json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                         const raster::ProgressCallback &progress) override
            {
                if (std::string(op) == raster::op::kCrsProbe)
                    calls++;
                return RealRasterHelper::operate(op, path, out, params, progress);
            }
            std::atomic<int> calls{0};
        } helper;
        const raster::ScopedRasterHelper installed(helper);

        CountingDatabase db;
        db.open(io::toUtf8(root_ / DDB_FOLDER / DDB_DATABASE_FILE));
        db.count();
        const auto requested = std::optional<raster::RequestedCrs>(raster::requireRasterCrs("EPSG:2193"));

        std::vector<int> statements, calls;
        const std::vector<std::string> all = {"local.tif", "no-crs.tif", "tfw-only.tif", "gcp-only.tif", "gcp-local.tif",
                                              "nothing.tif", "nztm.tif", "compound.tif", "degrees.tif", "cog.tif"};
        for (const size_t count : {size_t{1}, all.size()})
        {
            db.statements = 0;
            helper.calls = 0;
            const json result = raster::previewRasterCrs(&db, std::vector<std::string>(all.begin(), all.begin() + count), requested);
            EXPECT_EQ(result.at("files").size(), count);
            statements.push_back(db.statements);
            calls.push_back(helper.calls);
        }
        EXPECT_GE(statements[0], 1);
        EXPECT_EQ(statements[0], statements[1]);
        EXPECT_EQ(calls, (std::vector<int>{1, 1}));

        // Through the C API the helper is asked once for any number of files too
        helper.calls = 0;
        preview(all, "EPSG:2193");
        EXPECT_EQ(helper.calls, 1);
        db.close();
    }

    // ---- the operation of the helper

    TEST(CrsProbe, theNamesInTheBytesOfAFileAreThePartsFollowedByABar)
    {
        using raster::traceNamesIn;
        // A run of printable bytes is split at the bars; the part the run ends with has none after it
        std::string key = "\x01\x02NZGD2000 / New Zealand Transverse Mercator 2000|NZGD2000|";
        key += '\0';
        key += " tail";
        EXPECT_EQ(traceNamesIn(key), (std::vector<std::string>{"NZGD2000 / New Zealand Transverse Mercator 2000", "NZGD2000"}));
        EXPECT_EQ(traceNamesIn("only a name|and the rest"), (std::vector<std::string>{"only a name"}));
        // A part is not followed by a bar when a byte that is not printable stands between them
        EXPECT_EQ(traceNamesIn(std::string("first part") + '\x01' + "|second part|"), (std::vector<std::string>{"second part"}));
        // Trimmed, not too short, not repeated, not too long
        EXPECT_EQ(traceNamesIn("  WGS 84  |ab|  |WGS 84|WGS 84|"), (std::vector<std::string>{"WGS 84"}));
        EXPECT_TRUE(traceNamesIn(std::string(raster::kMaxTraceLength + 1, 'x') + "|").empty());
        EXPECT_EQ(traceNamesIn(std::string(raster::kMaxTraceLength, 'x') + "|").size(), 1u);
    }

    class CrsProbeFiles : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(std::string("CrsProbe.") + ::testing::UnitTest::GetInstance()->current_test_info()->name(), true);
        }

        fs::path make(const std::string &name, const Source &source)
        {
            const fs::path path = area_->getPath(name);
            writeSource(path, source);
            return path;
        }

        std::unique_ptr<TestArea> area_;
    };

    TEST_F(CrsProbeFiles, theFilesNextToARasterAreReadAsTextAndGdalDoesNotUseThem)
    {
        const fs::path file = make("a.tif", Source());
        std::ofstream(area_->getPath("a.prj")) << "  " << wktOf("EPSG:2193") << "\n";
        std::ofstream(area_->getPath("a.tif.aux.xml"))
            << "<PAMDataset><SRS dataAxisToSRSAxisMapping=\"2,1\">" << wktOf("EPSG:32760")
            << "</SRS><PAMRasterBand band=\"1\"/></PAMDataset>";
        // Larger than a CRS text can be, and not XML
        const fs::path other = make("b.tif", Source());
        std::ofstream(area_->getPath("b.prj")) << std::string(raster::kMaxCompanionBytes + 1, 'x');
        std::ofstream(area_->getPath("b.tif.aux.xml")) << "<PAMDataset><NotAnSrs/></PAMDataset";

        const std::vector<raster::CrsProbeFile> files = raster::crsProbeOf({file, other}, {}, false, true);
        ASSERT_EQ(files.size(), 2u);
        ASSERT_EQ(files[0].companions.size(), 2u);
        EXPECT_EQ(files[0].companions[0].file, "a.prj");
        EXPECT_EQ(files[0].companions[0].text, wktOf("EPSG:2193"));
        EXPECT_EQ(files[0].companions[1].file, "a.tif.aux.xml");
        EXPECT_EQ(files[0].companions[1].text, wktOf("EPSG:32760"));
        EXPECT_TRUE(files[1].companions.empty());
        // GDAL takes the CRS of a raster from the file only: neither the .prj nor the PAM file gives it one
        EXPECT_EQ(files[0].wkt, "");
        EXPECT_EQ(files[0].georef, raster::Georeference::GeoTransform);

        // Not asked for, not returned
        EXPECT_TRUE(raster::crsProbeOf({file}, {}, false, false)[0].companions.empty());
    }

    TEST_F(CrsProbeFiles, theNamesLeftInTheBytesOfAFileAreReturnedWhenAsked)
    {
        const fs::path file = make("a.tif", [] { Source s; s.wkt = wktOf("EPSG:2193"); return s; }());
        const auto asked = raster::crsProbeOf({file}, {}, true, false);
        // The part may start with bytes of the file before it
        const std::string name = "NZGD2000 / New Zealand Transverse Mercator 2000";
        EXPECT_TRUE(std::any_of(asked[0].traces.begin(), asked[0].traces.end(), [&](const std::string &trace) {
            return trace.size() >= name.size() && trace.compare(trace.size() - name.size(), name.size(), name) == 0;
        })) << json(asked[0].traces).dump();
        EXPECT_TRUE(raster::crsProbeOf({file}, {}, false, false)[0].traces.empty());
    }

    TEST_F(CrsProbeFiles, aFileThatCannotBeReadIsAnErrorOfItsOwnWithoutItsPath)
    {
        const fs::path good = make("good.tif", Source());
        const fs::path bad = area_->getPath("bad.tif");
        std::ofstream(bad) << "not a tiff";
        const fs::path missing = area_->getPath("missing.tif");
        const auto files = raster::crsProbeOf({bad, good, missing}, {wktOf("EPSG:2193")});
        ASSERT_EQ(files.size(), 3u);
        EXPECT_FALSE(files[0].error.empty());
        EXPECT_EQ(files[0].error.find(io::toUtf8(area_->getFolder())), std::string::npos);
        EXPECT_TRUE(files[1].error.empty());
        ASSERT_EQ(files[1].at.size(), 1u);
        EXPECT_TRUE(files[1].at[0].placeable);
        EXPECT_FALSE(files[2].error.empty());
        EXPECT_THROW(raster::crsProbeOf({good}, {"not a crs"}), InvalidArgsException);
    }

    // ---- what the CRS helpers decide

    TEST(CrsSupport, theAreaOfUseIsTheOneOfTheHorizontalPartAndMayCrossTheAntimeridian)
    {
        const auto area = [](const char *text) {
            OGRSpatialReference srs;
            EXPECT_EQ(setSrsFromUserInput(srs, text), OGRERR_NONE) << text;
            return crsutil::areaOfUse(srs);
        };
        // Fiji: from 176.8 E across the antimeridian to 178.2 W
        const auto fiji = area("EPSG:3460");
        ASSERT_TRUE(fiji);
        EXPECT_GT(fiji->west, fiji->east);
        EXPECT_TRUE(crsutil::contains(*fiji, 178.0, -17.0, 0.0));
        EXPECT_TRUE(crsutil::contains(*fiji, -179.0, -17.0, 0.0));
        EXPECT_FALSE(crsutil::contains(*fiji, 100.0, -17.0, 0.0));
        EXPECT_FALSE(crsutil::contains(*fiji, 178.0, 10.0, 0.0));
        EXPECT_TRUE(crsutil::contains(*fiji, 170.0, -17.0, 7.0));
        // A compound CRS is judged by its horizontal part
        const auto compound = area("EPSG:2193+7839");
        ASSERT_TRUE(compound);
        EXPECT_TRUE(crsutil::contains(*compound, 174.8, -41.3, 0.0));
        // A geographic CRS has one too, a PROJ string none
        const auto world = area("EPSG:4326");
        ASSERT_TRUE(world);
        EXPECT_TRUE(crsutil::contains(*world, 0.0, 0.0, 0.0));
        EXPECT_FALSE(area("+proj=utm +zone=33 +datum=WGS84"));
        EXPECT_FALSE(crsutil::within(std::nan(""), -1.0, 1.0));
    }
} // namespace

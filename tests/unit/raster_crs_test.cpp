/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The coordinate system of rasters: the preview of a CRS (DDBPreviewRasterCrs) and the raster helper
// operation it runs (crsProbe), on synthetic GeoTIFFs written here with GDAL and read by the program
// gdal-util.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "build_layout.h"
#include "cancellation.h"
#include "constants.h"
#include "contract_fixtures.h"
#include "crs_names.h"
#include "crs_probe.h"
#include "crs_support.h"
#include "database.h"
#include "ddb.h"
#include "exceptions.h"
#include "gdal_raii.h"
#include "hash.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "process_runner.h"
#include "raster_artefacts.h"
#include "raster_crs.h"
#include "raster_helper.h"
#include "real_raster_helper.h"
#include "file_size_limit.h"
#include "in_process_raster_helper.h"
#include "test.h"
#include "testarea.h"
#include "user_open_child.h"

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
        // What else the file has (not for a COG)
        int bands = 1;
        std::vector<std::string> options; // creation options of the GTiff driver
        std::optional<double> nodata;
        bool palette = false;
        bool mask = false;
        bool overviews = false;
        // The pixels are points (AREA_OR_POINT=Point), not areas
        bool pointPixels = false;
        // The TIFF tag ImageDescription: text in the first bytes of the file, where the names of a CRS left by
        // another program are
        std::string description;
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
        CPLStringList creation;
        for (const std::string &option : source.options)
            creation.AddString(option.c_str());
        std::unique_ptr<GDALDataset> dataset(tiff->Create(source.cog ? "" : path.string().c_str(), width, height,
                                                          source.bands, GDT_Byte, creation.List()));
        ASSERT_NE(dataset, nullptr);
        if (source.pointPixels)
            dataset->SetMetadataItem("AREA_OR_POINT", "Point");
        if (!source.description.empty())
            dataset->SetMetadataItem("TIFFTAG_IMAGEDESCRIPTION", source.description.c_str());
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
        if (source.nodata)
        {
            ASSERT_EQ(dataset->GetRasterBand(1)->SetNoDataValue(*source.nodata), CE_None);
        }
        if (source.palette)
        {
            GDALColorTable colors;
            for (int i = 0; i < 256; i++)
            {
                const GDALColorEntry entry = {static_cast<short>(i), static_cast<short>(255 - i), 7, 255};
                colors.SetColorEntry(i, &entry);
            }
            ASSERT_EQ(dataset->GetRasterBand(1)->SetColorTable(&colors), CE_None);
        }
        // Pixels that do not compress to nothing: a block that is not what another is
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * height);
        for (int band = 1; band <= source.bands; band++)
        {
            for (size_t i = 0; i < pixels.size(); i++)
                pixels[i] = static_cast<uint8_t>(((i + band) * 2654435761u) >> 24);
            ASSERT_EQ(dataset->GetRasterBand(band)->RasterIO(GF_Write, 0, 0, width, height, pixels.data(), width, height,
                                                             GDT_Byte, 0, 0),
                      CE_None);
        }
        if (source.mask)
        {
            ASSERT_EQ(dataset->CreateMaskBand(GMF_PER_DATASET), CE_None);
            std::fill(pixels.begin(), pixels.end(), 255);
            for (size_t i = 0; i < pixels.size(); i += 5)
                pixels[i] = 0;
            ASSERT_EQ(dataset->GetRasterBand(1)->GetMaskBand()->RasterIO(GF_Write, 0, 0, width, height, pixels.data(),
                                                                         width, height, GDT_Byte, 0, 0),
                      CE_None);
        }
        if (source.overviews)
        {
            const int levels[] = {2, 4};
            ASSERT_EQ(dataset->BuildOverviews("NEAREST", 2, levels, 0, nullptr, nullptr, nullptr), CE_None);
        }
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

    // Texts of projected and geographic CRS that the keys of a GeoTIFF cannot hold, which GDAL would write to a
    // PAM file (none here) and so leave the file with no CRS: a method of PROJ that WKT 1 has no name for, a
    // derived geographic CRS (a rotated pole) and a projected CRS of 3 axes
    std::vector<std::string> notStorableTexts()
    {
        OGRSpatialReference projected3d;
        EXPECT_EQ(setSrsFromUserInput(projected3d, "EPSG:2193"), OGRERR_NONE);
        EXPECT_EQ(projected3d.PromoteTo3D(nullptr), OGRERR_NONE);
        return {"+proj=eqearth +datum=WGS84", "+proj=ob_tran +o_proj=longlat +o_lat_p=40 +o_lon_p=10 +datum=WGS84",
                crsutil::toWkt2(projected3d)};
    }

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
        // The keys of GeoTIFF 1.0, whose vertical part GDAL drops by default
        add("compound-1.0.tif", [] { Source s; s.wkt = wktOf("EPSG:2193+7839"); s.options = {"GEOTIFF_VERSION=1.0"}; return s; }());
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
            {"compound-1.0.tif", "EPSG:2193", "projected", true, {"vertical-dropped"}, ""},
            {"compound-1.0.tif", "EPSG:2193+7839", "projected", true, {}, ""},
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
        // A CRS that a GeoTIFF cannot hold, with files and without (the check of a request before it is queued)
        for (const std::string &text : notStorableTexts())
            for (const std::vector<std::string> &files : {std::vector<std::string>{"no-crs.tif"}, std::vector<std::string>{}})
            {
                SCOPED_TRACE(text + " with " + std::to_string(files.size()) + " files");
                EXPECT_EQ(previewError(files, text.c_str()), DDBERR_INVALIDARGS);
                EXPECT_NE(std::string(DDBGetLastError()).find("cannot be stored in a GeoTIFF"), std::string::npos)
                    << DDBGetLastError();
            }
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

    // ---- setting the coordinate system of a file

    // What a GeoTIFF is, read by GDAL: everything a change of its CRS must leave as it is, the bytes of its
    // tiles and strips (and of its overviews and masks) included
    struct Snapshot
    {
        int width = 0, height = 0, bands = 0;
        std::string compression, interleave, areaOrPoint;
        std::optional<std::array<double, 6>> geoTransform;
        std::vector<std::array<double, 4>> gcps; // pixel, line, x, y
        std::vector<std::string> perBand;        // NoData, color table, mask, overviews of each band
        std::string blocks;                      // SHA-256 of the bytes of every block, in order
        size_t blockCount = 0;
        // The CRS of the file, or of its ground control points
        std::string wkt;
        std::string layout;
    };

    void hashBlocks(GDALRasterBand *band, std::ifstream &file, Sha256 &hash, size_t &count)
    {
        int blockWidth = 0, blockHeight = 0;
        band->GetBlockSize(&blockWidth, &blockHeight);
        for (int y = 0; y < (band->GetYSize() + blockHeight - 1) / blockHeight; y++)
            for (int x = 0; x < (band->GetXSize() + blockWidth - 1) / blockWidth; x++)
            {
                const std::string at = std::to_string(x) + "_" + std::to_string(y);
                const char *offset = band->GetMetadataItem(("BLOCK_OFFSET_" + at).c_str(), "TIFF");
                const char *size = band->GetMetadataItem(("BLOCK_SIZE_" + at).c_str(), "TIFF");
                if (offset == nullptr || size == nullptr)
                    continue;
                std::string bytes(std::stoull(size), '\0');
                file.seekg(static_cast<std::streamoff>(std::stoull(offset)));
                file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                hash.update(bytes);
                count++;
            }
    }

    Snapshot snapshotOf(const fs::path &path)
    {
        Snapshot snapshot;
        const GDALDatasetUniquePtr dataset(GDALDataset::FromHandle(
            GDALOpenEx(path.string().c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY, nullptr, nullptr, nullptr)));
        EXPECT_NE(dataset, nullptr) << path;
        if (!dataset)
            return snapshot;
        snapshot.width = dataset->GetRasterXSize();
        snapshot.height = dataset->GetRasterYSize();
        snapshot.bands = dataset->GetRasterCount();
        const auto item = [&](const char *name, const char *domain) {
            const char *value = dataset->GetMetadataItem(name, domain);
            return value != nullptr ? std::string(value) : std::string();
        };
        snapshot.compression = item("COMPRESSION", "IMAGE_STRUCTURE");
        snapshot.interleave = item("INTERLEAVE", "IMAGE_STRUCTURE");
        snapshot.layout = item("LAYOUT", "IMAGE_STRUCTURE");
        // A file with no GeoTIFF keys has no such item and its pixels are areas: it says so once it has keys
        snapshot.areaOrPoint = item("AREA_OR_POINT", "");
        if (snapshot.areaOrPoint.empty())
            snapshot.areaOrPoint = "Area";
        double gt[6];
        if (dataset->GetGeoTransform(gt) == CE_None)
            snapshot.geoTransform = std::array<double, 6>{gt[0], gt[1], gt[2], gt[3], gt[4], gt[5]};
        for (int i = 0; i < dataset->GetGCPCount(); i++)
        {
            const GDAL_GCP &gcp = dataset->GetGCPs()[i];
            snapshot.gcps.push_back({gcp.dfGCPPixel, gcp.dfGCPLine, gcp.dfGCPX, gcp.dfGCPY});
        }
        snapshot.wkt = snapshot.geoTransform ? std::string(dataset->GetProjectionRef() ? dataset->GetProjectionRef() : "")
                                             : std::string(dataset->GetGCPProjection() ? dataset->GetGCPProjection() : "");

        std::ifstream file(path, std::ios::binary);
        Sha256 hash;
        for (int b = 1; b <= snapshot.bands; b++)
        {
            GDALRasterBand *band = dataset->GetRasterBand(b);
            int hasNoData = 0;
            const double nodata = band->GetNoDataValue(&hasNoData);
            std::string info = std::string("nodata ") + (hasNoData ? std::to_string(nodata) : "none");
            if (const GDALColorTable *table = band->GetColorTable())
            {
                info += " colors";
                for (int i = 0; i < table->GetColorEntryCount(); i++)
                {
                    const GDALColorEntry *entry = table->GetColorEntry(i);
                    info += " " + std::to_string(entry->c1) + "," + std::to_string(entry->c2) + "," +
                            std::to_string(entry->c3) + "," + std::to_string(entry->c4);
                }
            }
            info += " mask " + std::to_string(band->GetMaskFlags()) + " overviews " + std::to_string(band->GetOverviewCount());
            snapshot.perBand.push_back(info);
            hashBlocks(band, file, hash, snapshot.blockCount);
            for (int o = 0; o < band->GetOverviewCount(); o++)
                hashBlocks(band->GetOverview(o), file, hash, snapshot.blockCount);
            if (band->GetMaskFlags() & GMF_PER_DATASET)
                hashBlocks(band->GetMaskBand(), file, hash, snapshot.blockCount);
        }
        snapshot.blocks = hash.finishHex();
        return snapshot;
    }

    // What a change of the CRS leaves alone
    void expectSameButTheCrs(const Snapshot &before, const Snapshot &after)
    {
        EXPECT_EQ(after.width, before.width);
        EXPECT_EQ(after.height, before.height);
        EXPECT_EQ(after.bands, before.bands);
        EXPECT_EQ(after.compression, before.compression);
        EXPECT_EQ(after.interleave, before.interleave);
        EXPECT_EQ(after.areaOrPoint, before.areaOrPoint);
        EXPECT_EQ(after.perBand, before.perBand);
        EXPECT_GT(before.blockCount, 0u);
        EXPECT_EQ(after.blockCount, before.blockCount);
        EXPECT_EQ(after.blocks, before.blocks) << "the bytes of the pixels changed";
        ASSERT_EQ(after.geoTransform.has_value(), before.geoTransform.has_value());
        if (before.geoTransform)
        {
            for (size_t i = 0; i < 6; i++)
                EXPECT_NEAR((*after.geoTransform)[i], (*before.geoTransform)[i], 1e-9) << i;
        }
        ASSERT_EQ(after.gcps.size(), before.gcps.size());
        for (size_t i = 0; i < before.gcps.size(); i++)
            for (size_t j = 0; j < 4; j++)
                EXPECT_DOUBLE_EQ(after.gcps[i][j], before.gcps[i][j]);
    }

    // The files of a folder with a hash of what each holds ("<name>/" for a folder)
    std::map<std::string, std::string> contentsOf(const fs::path &folder)
    {
        std::map<std::string, std::string> files;
        for (const auto &entry : fs::recursive_directory_iterator(folder))
        {
            const std::string name = io::toUtf8(fs::relative(entry.path(), folder));
            if (entry.is_directory())
            {
                files[name + "/"] = "";
                continue;
            }
            std::ifstream in(entry.path(), std::ios::binary);
            files[name] = Hash::strSHA256(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
        }
        return files;
    }

    bool hasStagingFolder(const fs::path &folder)
    {
        for (const auto &entry : fs::directory_iterator(folder))
            if (isStagingFolderName(io::toUtf8(entry.path().filename())))
                return true;
        return false;
    }

    OGRSpatialReference srsOfWkt(const std::string &wkt)
    {
        OGRSpatialReference srs;
        EXPECT_EQ(srs.importFromWkt(wkt.c_str()), OGRERR_NONE) << wkt;
        return srs;
    }

    class SetRasterCrs : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(
                std::string("SetRasterCrs.") + ::testing::UnitTest::GetInstance()->current_test_info()->name(), true);
        }

        fs::path make(const std::string &name, const Source &source)
        {
            const fs::path path = area_->getPath(name);
            writeSource(path, source);
            return path;
        }

        // DDBSetRasterCrs, which must succeed: its JSON
        json set(const fs::path &file, const char *crs)
        {
            const std::string path = file.string();
            char *out = nullptr;
            EXPECT_EQ(DDBSetRasterCrs(path.c_str(), crs, &out), DDBERR_NONE) << DDBGetLastError();
            return out != nullptr ? contract::takeJson(out) : json();
        }

        DDBErr setError(const fs::path &file, const char *crs)
        {
            const std::string path = file.string();
            char *out = nullptr;
            const DDBErr code = DDBSetRasterCrs(path.c_str(), crs, &out);
            EXPECT_EQ(out, nullptr);
            return code;
        }

        std::unique_ptr<TestArea> area_;
    };

    struct SetRow
    {
        const char *file;
        Source source;
        const char *crs;
        // Files next to the raster: the name of each as a suffix of the raster's, and its text
        std::vector<std::pair<std::string, std::string>> siblings;
        bool cogLayout = false;
        // The kind of the CRS the file has before
        const char *previousKind;
    };

    Source tiled(Source source, std::vector<std::string> options)
    {
        source.options = std::move(options);
        return source;
    }

    std::vector<SetRow> setRows()
    {
        std::vector<SetRow> rows;
        const auto row = [&](const char *file, Source source, const char *crs, const char *previousKind,
                             std::vector<std::pair<std::string, std::string>> siblings = {}, bool cogLayout = false) {
            SetRow r{file, std::move(source), crs, std::move(siblings), cogLayout, previousKind};
            rows.push_back(std::move(r));
        };
        row("local.tif", [] { Source s; s.wkt = kLocal; return s; }(), "EPSG:2193", "local");
        row("no-crs.tif", Source(), "EPSG:2193", "none");
        row("tfw-only.tif",
            [] {
                Source s;
                s.geoTransform.reset();
                s.worldFile = "0.5\n0\n0\n-0.5\n1750000.25\n5429999.75\n";
                return s;
            }(),
            "EPSG:2193", "none");
        row("gcp-only.tif", gcpSource(""), "EPSG:2193", "none");
        row("gcp-local.tif", gcpSource(kLocal), "EPSG:2193", "local");
        row("bigtiff.tif", tiled(Source(), {"BIGTIFF=YES", "TILED=YES", "BLOCKXSIZE=16", "BLOCKYSIZE=16"}), "EPSG:2193", "none");
        row("strips.tif", tiled(Source(), {"COMPRESS=DEFLATE", "BLOCKYSIZE=8"}), "EPSG:2193", "none");
        row("jpeg.tif",
            [] {
                Source s = tiled(Source(), {"COMPRESS=JPEG", "TILED=YES", "BLOCKXSIZE=16", "BLOCKYSIZE=16"});
                s.bands = 3;
                s.wkt = kLocal;
                return s;
            }(),
            "EPSG:2193", "local");
        row("rich.tif",
            [] {
                Source s = tiled(Source(), {"COMPRESS=LZW", "TILED=YES", "BLOCKXSIZE=16", "BLOCKYSIZE=16"});
                s.nodata = 0;
                s.palette = true;
                s.mask = true;
                s.overviews = true;
                s.options.push_back("PROFILE=GDALGeoTIFF");
                return s;
            }(),
            "EPSG:2193", "none");
        // Pixels that are points, with no CRS: the keys GDAL writes for them make an engineering CRS
        row("point.tif", [] { Source s; s.pointPixels = true; return s; }(), "EPSG:2193", "local");
        {
            // A Cloud Optimized GeoTIFF of another CRS: the layout goes, the overviews stay
            row("cog.tif", webMercatorCog(), "EPSG:3395", "projected", {}, true);
        }
        row("compound.tif", [] { Source s; s.wkt = wktOf("EPSG:2193+7839"); return s; }(), "EPSG:27200", "projected");
        // The files next to a raster are not touched: a world file, a .prj and a PAM file
        row("siblings.tif",
            [] {
                Source s;
                s.worldFile = "0.5\n0\n0\n-0.5\n1750000.25\n5429999.75\n";
                return s;
            }(),
            "EPSG:2193", "none",
            {{".prj", "PROJCS[\"old\"]"}, {".tif.aux.xml", "<PAMDataset><SRS>LOCAL_CS[\"x\"]</SRS></PAMDataset>"}});
        return rows;
    }

    TEST_F(SetRasterCrs, theCrsIsWrittenAndNothingElseOfTheFileChanges)
    {
        for (SetRow &row : setRows())
        {
            SCOPED_TRACE(row.file);
            const fs::path folder = area_->getFolder(std::string("f-") + row.file);
            const fs::path file = folder / row.file;
            writeSource(file, row.source);
            for (const auto &[suffix, text] : row.siblings)
                std::ofstream(folder / (fs::path(row.file).stem().string() + suffix)) << text;
            // A file of the dataset that is not the raster
            std::ofstream(folder / "other.txt") << "other";

            const auto requested = raster::requireRasterCrs(row.crs);
            const Snapshot before = snapshotOf(file);
            const auto folderBefore = contentsOf(folder);
            // Where the preview puts the raster
            const raster::CrsProbeFile preview = raster::crsProbeOf({file}, {requested.wkt2}).at(0);
            ASSERT_TRUE(preview.at.at(0).placeable);
            // The preview says what GDAL says: the files it updates only when their layout may be lost
            EXPECT_EQ(preview.cogLayout, before.layout == "COG");
            if (row.cogLayout)
            {
                EXPECT_EQ(before.layout, "COG");
            }

            const json result = set(file, row.crs);
            EXPECT_TRUE(result.at("changed").get<bool>());
            EXPECT_EQ(result.at("previous").at("kind"), row.previousKind);
            EXPECT_EQ(result.at("current").at("kind"), "projected");
            EXPECT_EQ(result.at("current").at("epsg"), requested.info.epsg ? json(*requested.info.epsg) : json(nullptr));
            ASSERT_TRUE(result.at("current").at("wkt").is_string());

            const Snapshot after = snapshotOf(file);
            expectSameButTheCrs(before, after);
            // The CRS asked for, and no other (the vertical part of the old one is gone)
            EXPECT_TRUE(crsutil::isSame(srsOfWkt(after.wkt), requested.srs)) << after.wkt;
            EXPECT_EQ(result.at("current").at("wkt"), after.wkt);
            EXPECT_FALSE(srsOfWkt(after.wkt).IsCompound() && !requested.srs.IsCompound());
            EXPECT_NE(after.layout, "COG");

            // Nothing else of the folder changed, and no folder is left
            auto expected = folderBefore;
            auto actual = contentsOf(folder);
            expected.erase(row.file);
            EXPECT_NE(actual.erase(row.file), 0u);
            EXPECT_EQ(actual, expected);
            EXPECT_FALSE(hasStagingFolder(folder));

            // Alone, the file has its georeference in its own tags (a geotransform from a world file
            // is written into the file)
            const fs::path alone = area_->getFolder(std::string("alone-") + row.file) / row.file;
            fs::copy_file(file, alone);
            expectSameButTheCrs(before, snapshotOf(alone));

            // The entry is a GeoRaster with the footprint the preview gave
            testutils::RealRasterHelper helper;
            const raster::ProbeResult probed = helper.probe(file, raster::ProbeParams());
            EXPECT_EQ(probed.type, "GeoRaster");
            ASSERT_EQ(probed.polygonGeom.points.size(), 5u);
            ASSERT_EQ(probed.pointGeom.points.size(), 1u);
            for (size_t i = 0; i < 5; i++)
            {
                EXPECT_NEAR(preview.at[0].footprint[i][0], probed.polygonGeom.points[i].x, 1e-6);
                EXPECT_NEAR(preview.at[0].footprint[i][1], probed.polygonGeom.points[i].y, 1e-6);
            }
            EXPECT_NEAR(preview.at[0].center[0], probed.pointGeom.points[0].x, 1e-6);
            EXPECT_NEAR(preview.at[0].center[1], probed.pointGeom.points[0].y, 1e-6);
        }
    }

    TEST_F(SetRasterCrs, aFileWithTheCrsIsNotWrittenAndTheSameRequestInAnotherFormIsTheSame)
    {
        // Texts of the same CRS: the second request of any of them finds the CRS the first wrote
        struct Row
        {
            const char *file;
            Source source;
            std::vector<std::string> texts;
        };
        Source utm;
        utm.geoTransform = std::array<double, 6>{300000.0, 0.5, 0.0, 5400000.0, 0.0, -0.5};
        Source webMercator;
        webMercator.geoTransform = std::array<double, 6>{19458000.0, 1.0, 0.0, -5030000.0, 0.0, -1.0};
        Source compound;
        compound.wkt = wktOf("EPSG:2193+7839");
        const std::vector<Row> rows = {
            {"nz.tif", Source(), {"EPSG:2193", "urn:ogc:def:crs:EPSG::2193", wktOf("EPSG:2193")}},
            // A PROJ string that names a datum is the EPSG CRS of that datum and projection
            {"utm.tif", utm, {"+proj=utm +zone=60 +south +datum=WGS84 +units=m +no_defs", "EPSG:32760"}},
            {"mercator.tif", webMercator, {"ESRI:102100", "EPSG:3857"}},
            {"compound.tif", compound, {"EPSG:2193+7839"}},
        };
        for (const Row &row : rows)
            for (const std::string &text : row.texts)
            {
                SCOPED_TRACE(std::string(row.file) + " " + text);
                const fs::path file = make(std::to_string(std::hash<std::string>()(text)) + "-" + row.file, row.source);
                const json first = set(file, text.c_str());
                const auto bytes = contentsOf(file.parent_path());
                const auto modified = fs::last_write_time(file);
                for (const std::string &again : row.texts)
                {
                    const json second = set(file, again.c_str());
                    EXPECT_FALSE(second.at("changed").get<bool>()) << again;
                    EXPECT_EQ(second.at("previous"), second.at("current"));
                    EXPECT_EQ(second.at("current").at("wkt"), first.at("current").at("wkt"));
                    EXPECT_EQ(contentsOf(file.parent_path()), bytes);
                    EXPECT_EQ(fs::last_write_time(file), modified);
                }
            }

        // Another CRS than the one the file has is a change, the vertical part of a compound one included
        const fs::path file = make("with-height.tif", compound);
        EXPECT_TRUE(set(file, "EPSG:2193").at("changed").get<bool>());
        EXPECT_FALSE(set(file, "EPSG:2193").at("changed").get<bool>());
        EXPECT_TRUE(set(file, "EPSG:2193+7839").at("changed").get<bool>());
        // The vertical part of the keys of GeoTIFF 1.0 is read too
        Source compound10 = compound;
        compound10.options = {"GEOTIFF_VERSION=1.0"};
        EXPECT_FALSE(set(make("height-1.0.tif", compound10), "EPSG:2193+7839").at("changed").get<bool>());
        EXPECT_TRUE(set(make("height-1.0-dropped.tif", compound10), "EPSG:2193").at("changed").get<bool>());
        // A PROJ string with no datum is not the EPSG CRS with its datum
        EXPECT_TRUE(set(file, "+proj=tmerc +lat_0=0 +lon_0=173 +k=0.9996 +x_0=1600000 +y_0=10000000 +ellps=GRS80 +units=m")
                        .at("changed")
                        .get<bool>());
        EXPECT_TRUE(set(file, "EPSG:2193").at("changed").get<bool>());
    }

    TEST_F(SetRasterCrs, aFileTheCrsCannotBeSetForIsRefusedAndKeepsItsBytes)
    {
        struct Row
        {
            const char *file;
            Source source;
            const char *crs;
            const char *reason;
        };
        Source nothing;
        nothing.geoTransform.reset();
        Source metres;
        metres.geoTransform = std::array<double, 6>{500000.0, 0.5, 0.0, 5000000.0, 0.0, -0.5};
        Source geostationary;
        geostationary.geoTransform = std::array<double, 6>{10000.0, 0.5, 0.0, 20000.0, 0.0, -0.5};
        const std::vector<Row> rows = {
            {"nothing.tif", nothing, "EPSG:2193", "no georeference"},
            // Metres read as degrees: no such position
            {"metres.tif", metres, "EPSG:4326", "do not transform"},
            // Keys that GDAL writes and reads back as another CRS (the sweep axis): the file would not state it
            {"geos.tif", geostationary, "+proj=geos +h=35785831 +datum=WGS84 +sweep=x", "cannot be stored in a GeoTIFF"},
        };
        for (const Row &row : rows)
        {
            SCOPED_TRACE(row.file);
            const fs::path file = make(row.file, row.source);
            const auto before = contentsOf(file.parent_path());
            EXPECT_EQ(setError(file, row.crs), DDBERR_INVALIDARGS);
            const std::string message = DDBGetLastError();
            EXPECT_NE(message.find(row.reason), std::string::npos) << message;
            EXPECT_EQ(message.find(io::toUtf8(area_->getFolder())), std::string::npos) << message;
            EXPECT_EQ(contentsOf(file.parent_path()), before);
        }
    }

    TEST_F(SetRasterCrs, theTextIsCheckedBeforeAnythingIsReadOrStarted)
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

        const fs::path file = make("a.tif", Source());
        const fs::path prj = area_->getPath("named.prj");
        std::ofstream(prj) << wktOf("EPSG:2193");
        const auto before = contentsOf(file.parent_path());
        const std::vector<std::string> texts = {
            "abc",
            "EPSG:999999",
            "LOCAL_CS[\"Site frame\",UNIT[\"metre\",1]]",
            "EPSG:4978",
            "EPSG:5703",
            // GDAL would read these as a file and as a download
            io::toUtf8(prj),
            "/etc/hostname",
            "http://example.com/crs.wkt",
            "/vsimem/crs.wkt",
        };
        for (const std::string &text : texts)
        {
            SCOPED_TRACE(text);
            EXPECT_EQ(setError(file, text.c_str()), DDBERR_INVALIDARGS);
            EXPECT_NE(std::string(DDBGetLastError()).find("coordinate system"), std::string::npos) << DDBGetLastError();
        }
        // A CRS that a GeoTIFF cannot hold would leave the file with none
        for (const std::string &text : notStorableTexts())
        {
            SCOPED_TRACE(text);
            EXPECT_EQ(setError(file, text.c_str()), DDBERR_INVALIDARGS);
            EXPECT_NE(std::string(DDBGetLastError()).find("cannot be stored in a GeoTIFF"), std::string::npos)
                << DDBGetLastError();
        }
        // A text that is refused does not look at the file either
        EXPECT_EQ(setError(area_->getPath("missing.tif"), "abc"), DDBERR_INVALIDARGS);
        EXPECT_EQ(helper.calls, 0);
        EXPECT_EQ(contentsOf(file.parent_path()), before);
    }

    TEST_F(SetRasterCrs, theArgumentsAreChecked)
    {
        const fs::path file = make("a.tif", Source());
        const std::string path = file.string();
        char *out = nullptr;
        EXPECT_EQ(DDBSetRasterCrs(nullptr, "EPSG:2193", &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSetRasterCrs("", "EPSG:2193", &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSetRasterCrs(path.c_str(), nullptr, &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSetRasterCrs(path.c_str(), "", &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSetRasterCrs(path.c_str(), "EPSG:2193", nullptr), DDBERR_INVALIDARGS);
        EXPECT_EQ(out, nullptr);

        // A file that is not there, a folder, and a file that is no GeoTIFF
        const fs::path text = area_->getPath("a.txt");
        std::ofstream(text) << "text";
        const fs::path jpeg = area_->getPath("a.jpg");
        std::ofstream(jpeg) << "text";
        for (const fs::path &candidate : {area_->getPath("missing.tif"), area_->getFolder("folder.tif"), text, jpeg})
        {
            SCOPED_TRACE(candidate);
            EXPECT_EQ(setError(candidate, "EPSG:2193"), DDBERR_INVALIDARGS);
        }
        EXPECT_TRUE(snapshotOf(file).wkt.empty());
    }

    // ---- the file is whole or as it was

    // A raster helper that does what the real one does, then something else
    class AfterTheCopy : public testutils::RealRasterHelper
    {
      public:
        std::function<void(const fs::path &out)> then;

        json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                     const raster::ProgressCallback &progress) override
        {
            const json result = RealRasterHelper::operate(op, path, out, params, progress);
            if (std::string(op) == raster::op::kSetCrs && result.at("changed").get<bool>() && then)
                then(out);
            return result;
        }
    };

    TEST_F(SetRasterCrs, aFailureOfTheHelperKeepsTheFileAndLeavesNoFolder)
    {
        const fs::path file = make("a.tif", Source());
        const auto before = contentsOf(file.parent_path());
        const auto modified = fs::last_write_time(file);

        struct Failure
        {
            const char *name;
            std::function<void()> raise;
        };
        const std::vector<Failure> failures = {
            {"a full device", [] { throw FSException("no space", std::make_error_code(std::errc::no_space_on_device)); }},
            {"a crash", [] { throw raster::RasterNotReadException(raster::ErrorCode::Crashed, "gdal-util ended"); }},
            {"GDAL", [] { throw GDALException("cannot write"); }},
        };
        for (const Failure &failure : failures)
        {
            SCOPED_TRACE(failure.name);
            AfterTheCopy helper;
            helper.then = [&](const fs::path &out) {
                // The copy is written when the helper fails
                EXPECT_TRUE(fs::exists(out));
                failure.raise();
            };
            const raster::ScopedRasterHelper installed(helper);
            EXPECT_NE(setError(file, "EPSG:2193"), DDBERR_NONE);
            EXPECT_EQ(contentsOf(file.parent_path()), before);
            EXPECT_EQ(fs::last_write_time(file), modified);
            EXPECT_FALSE(hasStagingFolder(file.parent_path()));
        }
        // And the file can be changed afterwards
        EXPECT_TRUE(set(file, "EPSG:2193").at("changed").get<bool>());
    }

    TEST_F(SetRasterCrs, aFolderThatCannotBeWrittenGivesAnErrorThatNamesNoPath)
    {
#ifdef _WIN32
        // std::filesystem::permissions sets only the read-only attribute on Windows, which does not stop the
        // creation of files in a folder; the messages are made by the same code on every platform
        GTEST_SKIP() << "a folder cannot be made read-only with std::filesystem::permissions on Windows";
#endif
        // Read-only before the copy (its folder cannot be made) and after it (the file cannot be replaced)
        for (const bool afterTheCopy : {false, true})
        {
            SCOPED_TRACE(afterTheCopy ? "after the copy" : "before the copy");
            const fs::path folder = area_->getFolder(afterTheCopy ? "after" : "before");
            const fs::path file = folder / "a.tif";
            writeSource(file, Source());
            const std::string bytes = contentsOf(folder).at("a.tif");
            const auto readOnly = [&] {
                fs::permissions(folder, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
            };
            AfterTheCopy helper;
            if (afterTheCopy)
                helper.then = [&](const fs::path &) { readOnly(); };
            else
                readOnly();
            const raster::ScopedRasterHelper installed(helper);

            EXPECT_NE(setError(file, "EPSG:2193"), DDBERR_NONE);
            const std::string message = DDBGetLastError();
            fs::permissions(folder, fs::perms::owner_all, fs::perm_options::replace);
            EXPECT_FALSE(message.empty());
            EXPECT_EQ(message.find('/'), std::string::npos) << message;
            EXPECT_EQ(message.find('\\'), std::string::npos) << message;
            EXPECT_EQ(message.find(io::toUtf8(folder.filename())), std::string::npos) << message;
            EXPECT_EQ(contentsOf(folder).at("a.tif"), bytes);
        }
    }

    // The raster helper resets the limit of the file size it inherits: the operation runs here, in a child that
    // plays the helper, where the limit holds
    USER_OPEN_TEST(SetRasterCrsFailures, aFullDiskWhileTheCopyIsWrittenKeepsTheFile)
    {
        if (!FileSizeLimit::supported)
            GTEST_SKIP() << "RLIMIT_FSIZE is POSIX only";
        TestArea area(TEST_NAME, true);
        testutils::InProcessRasterHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        // Large enough for the copy not to fit in the limit
        Source big;
        big.width = 1024;
        big.height = 1024;
        const fs::path file = area.getPath("big.tif");
        writeSource(file, big);
        const auto before = contentsOf(file.parent_path());
        const std::string path = file.string();

        {
            const FileSizeLimit limit(fs::file_size(file) / 2);
            char *out = nullptr;
            EXPECT_NE(DDBSetRasterCrs(path.c_str(), "EPSG:2193", &out), DDBERR_NONE);
            EXPECT_EQ(out, nullptr);
        }
        EXPECT_EQ(contentsOf(file.parent_path()), before);
        EXPECT_FALSE(hasStagingFolder(file.parent_path()));

        // Without the limit the same call works: the failure above was the limit's
        char *out = nullptr;
        EXPECT_EQ(DDBSetRasterCrs(path.c_str(), "EPSG:2193", &out), DDBERR_NONE) << DDBGetLastError();
        DDBFree(out);
    }

    TEST_F(SetRasterCrs, aFileReplacedWhileTheCopyIsMadeIsKept)
    {
        const fs::path file = make("a.tif", Source());
        const std::string upload = "a new upload, written while the copy was made";
        AfterTheCopy helper;
        helper.then = [&](const fs::path &) {
            // Another size, and a later time
            std::ofstream(file, std::ios::binary | std::ios::trunc) << upload;
            fs::last_write_time(file, fs::file_time_type::clock::now() + std::chrono::hours(1));
        };
        const raster::ScopedRasterHelper installed(helper);

        EXPECT_EQ(setError(file, "EPSG:2193"), DDBERR_EXCEPTION);
        const std::string message = DDBGetLastError();
        EXPECT_NE(message.find("replaced"), std::string::npos) << message;
        EXPECT_EQ(message.find(io::toUtf8(area_->getFolder())), std::string::npos) << message;
        std::ifstream in(file, std::ios::binary);
        EXPECT_EQ(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()), upload);
        EXPECT_FALSE(hasStagingFolder(file.parent_path()));
    }

    TEST_F(SetRasterCrs, aFileOfAnotherSizeOrTimeIsNotReplacedWhateverChangedIt)
    {
        const fs::path file = make("a.tif", Source());
        for (const bool size : {true, false})
        {
            SCOPED_TRACE(size ? "size" : "time");
            AfterTheCopy helper;
            helper.then = [&](const fs::path &) {
                if (size)
                    std::ofstream(file, std::ios::binary | std::ios::app) << "x";
                else
                    fs::last_write_time(file, fs::last_write_time(file) + std::chrono::seconds(30));
            };
            const raster::ScopedRasterHelper installed(helper);
            const auto bytes = Hash::fileSHA256(file.string());
            EXPECT_EQ(setError(file, "EPSG:2193"), DDBERR_EXCEPTION);
            // Whatever the file is now, it is not the copy
            EXPECT_TRUE(snapshotOf(file).wkt.empty());
            EXPECT_EQ(Hash::fileSHA256(file.string()) != bytes, size);
            EXPECT_FALSE(hasStagingFolder(file.parent_path()));
        }
    }

    TEST_F(SetRasterCrs, aCancelAfterTheCopyKeepsTheFileAndLeavesNoFolder)
    {
        const fs::path file = make("a.tif", Source());
        const auto before = contentsOf(file.parent_path());
        DDBCancelToken *token = nullptr;
        ASSERT_EQ(DDBCreateCancelToken(&token), DDBERR_NONE);
        AfterTheCopy helper;
        helper.then = [&](const fs::path &) { EXPECT_EQ(DDBCancel(token), DDBERR_NONE); };
        const raster::ScopedRasterHelper installed(helper);

        ASSERT_EQ(DDBSetThreadCancelToken(token), DDBERR_NONE);
        EXPECT_EQ(setError(file, "EPSG:2193"), DDBERR_CANCELED);
        DDBFreeCancelToken(token);
        EXPECT_EQ(contentsOf(file.parent_path()), before);
        EXPECT_FALSE(hasStagingFolder(file.parent_path()));
    }

    TEST_F(SetRasterCrs, aFolderThatAnotherRunRemovedMeansTheFileIsNotReplaced)
    {
        const fs::path file = make("a.tif", Source());
        const auto before = contentsOf(file.parent_path());
        AfterTheCopy helper;
        helper.then = [&](const fs::path &out) { fs::remove_all(out.parent_path()); };
        const raster::ScopedRasterHelper installed(helper);

        EXPECT_EQ(setError(file, "EPSG:2193"), DDBERR_EXCEPTION);
        EXPECT_EQ(contentsOf(file.parent_path()), before);
    }

    // ---- what a stopped run left

    TEST_F(SetRasterCrs, theFolderOfAStoppedRunOfTheSameFileIsRemoved)
    {
        const fs::path file = make("a.tif", Source());
        const fs::path other = make("b.tif", Source());
        const fs::path stale = file.parent_path() / raster::crsStagingFolderName("a.tif");
        const fs::path staleOfOther = file.parent_path() / raster::crsStagingFolderName("b.tif");
        ASSERT_TRUE(isStagingFolderName(io::toUtf8(stale.filename())));
        for (const fs::path &folder : {stale, staleOfOther})
        {
            fs::create_directories(folder / "deeper");
            std::ofstream(folder / "half.tif") << "partial";
        }

        // A file that has the CRS already: the call writes nothing and still removes it
        EXPECT_TRUE(set(file, "EPSG:2193").at("changed").get<bool>());
        fs::create_directories(stale);
        std::ofstream(stale / "half.tif") << "partial";
        EXPECT_FALSE(set(file, "EPSG:2193").at("changed").get<bool>());
        EXPECT_FALSE(fs::exists(stale));
        // The folder of another file is that file's
        EXPECT_TRUE(fs::exists(staleOfOther / "half.tif"));
        EXPECT_TRUE(set(other, "EPSG:2193").at("changed").get<bool>());
        EXPECT_FALSE(fs::exists(staleOfOther));

        // A link of that name is removed, not followed
        const fs::path target = area_->getFolder("target");
        std::ofstream(target / "keep.txt") << "keep";
        std::error_code ec;
        fs::create_directory_symlink(target, stale, ec);
        if (!ec)
        {
            EXPECT_FALSE(set(file, "EPSG:2193").at("changed").get<bool>());
            EXPECT_FALSE(fs::exists(fs::symlink_status(stale)));
            EXPECT_TRUE(fs::exists(target / "keep.txt"));
        }
    }

    TEST(RasterCrsStaging, theFolderOfAFileIsNamedByItsNameAndIsNotRandom)
    {
        const std::string a = raster::crsStagingFolderName("a.tif");
        EXPECT_EQ(a, raster::crsStagingFolderName("a.tif"));
        EXPECT_NE(a, raster::crsStagingFolderName("b.tif"));
        EXPECT_NE(a, raster::crsStagingFolderName("A.tif"));
        EXPECT_TRUE(isStagingFolderName(a));
        EXPECT_EQ(a.rfind(CrsStagingPrefix, 0), 0u);
        EXPECT_TRUE(isStagingFolderName(raster::crsStagingFolderName(std::string("ü ") + std::string(300, 'x') + ".tif")));
    }

    TEST(RasterCrsStaging, aFolderOfAnExactNameIsPrivateAndIsRemovedWithItsOwner)
    {
        TestArea area("RasterCrsStaging.named", true);
        const fs::path folder = area.getFolder();
        fs::path made;
        {
            const io::ScopedTempDir named = raster::makeNamedPrivateFolder(folder, ".crs-stage-0123456789abcdef");
            made = named.path();
            EXPECT_EQ(made, folder / ".crs-stage-0123456789abcdef");
            EXPECT_TRUE(fs::is_directory(made));
#ifndef _WIN32
            EXPECT_EQ(fs::status(made).permissions() & fs::perms::mask, fs::perms::owner_all);
#endif
            // One that is there is not taken over: it may be another run's
            EXPECT_THROW(raster::makeNamedPrivateFolder(folder, ".crs-stage-0123456789abcdef"), FSException);
            EXPECT_TRUE(fs::is_directory(made));
        }
        EXPECT_FALSE(fs::exists(made));
        EXPECT_THROW(raster::makeNamedPrivateFolder(folder / "missing", "x"), FSException);
    }

    // ---- the suggestions of a coordinate system

    // The name a program leaves in the bytes of a file that was NZTM2000 once
    const std::string kNztmName = "NZGD2000 / New Zealand Transverse Mercator 2000";

    // A raster of Wellington in NZTM2000, `dx` meters east of kWellington
    Source nztm(double dx = 0.0, const char *crs = "EPSG:2193")
    {
        Source source;
        source.geoTransform = std::array<double, 6>{kWellington[0] + dx, 0.5, 0.0, kWellington[3], 0.0, -0.5};
        source.wkt = wktOf(crs);
        return source;
    }

    // The raster of Wellington whose CRS is a local one, with text left in its bytes
    Source localWith(const std::string &description = "")
    {
        Source source;
        source.wkt = kLocal;
        source.description = description;
        return source;
    }

    // A raster with the numbers of the coordinates (500000, 5000000): UTM 32N and 33N, ETRS89 and Web Mercator all
    // put it in Europe, `dx` meters east
    Source europe(const char *crs, double dx = 0.0)
    {
        Source source;
        source.geoTransform = std::array<double, 6>{500000.0 + dx, 0.5, 0.0, 5000000.0, 0.0, -0.5};
        source.wkt = crs != nullptr ? wktOf(crs) : kLocal;
        return source;
    }

    // A dataset of synthetic rasters in a folder, and the suggestions for it
    class SyntheticDataset
    {
      public:
        explicit SyntheticDataset(fs::path root) : root_(std::move(root)) {}

        SyntheticDataset(const SyntheticDataset &) = delete;
        SyntheticDataset &operator=(const SyntheticDataset &) = delete;

        ~SyntheticDataset() { DDBReleaseConnections(root_.string().c_str(), nullptr); }

        fs::path path(const std::string &name) const { return root_ / io::fromUtf8(name); }

        void put(const std::string &name, const Source &source)
        {
            fs::create_directories(path(name).parent_path());
            writeSource(path(name), source);
        }

        void write(const std::string &name, const std::string &text)
        {
            fs::create_directories(path(name).parent_path());
            std::ofstream(path(name)) << text;
        }

        // Indexes every file
        void index()
        {
            char *out = nullptr;
            ASSERT_EQ(DDBInit(root_.string().c_str(), &out), DDBERR_NONE) << DDBGetLastError();
            DDBFree(out);
            std::vector<std::string> files;
            for (const auto &entry : fs::recursive_directory_iterator(root_))
                if (entry.is_regular_file() && entry.path().string().find(DDB_FOLDER) == std::string::npos)
                    files.push_back(entry.path().string());
            std::vector<const char *> paths;
            for (const std::string &file : files)
                paths.push_back(file.c_str());
            ASSERT_EQ(DDBAdd(root_.string().c_str(), paths.data(), static_cast<int>(paths.size()), &out, true), DDBERR_NONE)
                << DDBGetLastError();
            DDBFree(out);
        }

        // DDBSuggestRasterCrs, which must succeed: the object of each path, in order
        json suggest(const std::vector<std::string> &names)
        {
            std::vector<const char *> paths;
            for (const std::string &name : names)
                paths.push_back(name.c_str());
            char *out = nullptr;
            EXPECT_EQ(DDBSuggestRasterCrs(root_.string().c_str(), paths.data(), static_cast<int>(paths.size()), &out), DDBERR_NONE)
                << DDBGetLastError();
            if (out == nullptr)
                return json::array();
            const json answer = contract::takeJson(out);
            EXPECT_EQ(answer.at("files").size(), names.size());
            return answer.at("files");
        }

        // The suggestions of one path
        json suggestionsOf(const std::string &name) { return suggest({name}).at(0).at("suggestions"); }

        DDBErr error(const std::vector<std::string> &names)
        {
            std::vector<const char *> paths;
            for (const std::string &name : names)
                paths.push_back(name.c_str());
            char *out = nullptr;
            const DDBErr code =
                DDBSuggestRasterCrs(root_.string().c_str(), paths.data(), static_cast<int>(paths.size()), &out);
            EXPECT_EQ(out, nullptr);
            return code;
        }

        const fs::path &root() const { return root_; }

      private:
        fs::path root_;
    };

    std::vector<std::string> crsOf(const json &suggestions)
    {
        std::vector<std::string> crs;
        for (const json &suggestion : suggestions)
            crs.push_back(suggestion.at("crs").get<std::string>());
        return crs;
    }

    // The sources of the evidence of a suggestion, in order
    std::vector<std::string> sourcesOf(const json &suggestion)
    {
        std::vector<std::string> sources;
        for (const json &evidence : suggestion.at("evidence"))
            sources.push_back(evidence.at("source").get<std::string>());
        return sources;
    }

    class SuggestRasterCrs : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(
                std::string("SuggestRasterCrs.") + ::testing::UnitTest::GetInstance()->current_test_info()->name(), true);
        }

        // A dataset of its own in the area
        std::unique_ptr<SyntheticDataset> dataset(const std::string &name = "dataset")
        {
            return std::make_unique<SyntheticDataset>(area_->getFolder(name));
        }

        std::unique_ptr<TestArea> area_;
    };

    // A file with a local CRS whose bytes still hold the name of NZTM2000 and a raster of NZTM2000 0.4 km away
    TEST_F(SuggestRasterCrs, aNameInTheFileAndARasterNearbyGiveTheSameCrsWithBothPiecesOfEvidence)
    {
        const auto set = dataset();
        set->put("north.tif", localWith(kNztmName + "|NZGD2000|"));
        set->put("kapiti/near.tif", nztm(400.0));
        // A raster of another CRS far away gives nothing
        set->put("europe.tif", europe("EPSG:32633"));
        set->index();

        const json suggestions = set->suggestionsOf("north.tif");
        ASSERT_EQ(suggestions.size(), 1u) << suggestions.dump();
        const json &first = suggestions.at(0);
        EXPECT_EQ(first.at("crs"), "EPSG:2193");
        EXPECT_EQ(first.at("name"), kNztmName);
        EXPECT_EQ(first.at("epsg"), 2193);
        ASSERT_EQ(sourcesOf(first), (std::vector<std::string>{"file-trace", "dataset"})) << first.dump();
        // The name as the database writes it, not the bytes before it
        EXPECT_EQ(first.at("evidence").at(0).at("text"), kNztmName);
        const json &near = first.at("evidence").at(1);
        EXPECT_EQ(near.at("files"), 1);
        EXPECT_NEAR(near.at("nearestKm").get<double>(), 0.4, 0.01);
        EXPECT_EQ(near.at("nearestPath"), "kapiti/near.tif");

        // The CRS of the suggestion is a text the preview reads, and it places the file
        char *out = nullptr;
        const char *paths[] = {"north.tif"};
        ASSERT_EQ(DDBPreviewRasterCrs(set->root().string().c_str(), paths, 1, first.at("crs").get<std::string>().c_str(), &out),
                  DDBERR_NONE)
            << DDBGetLastError();
        const json preview = contract::takeJson(out);
        EXPECT_TRUE(preview.at("files").at(0).at("placeable").get<bool>());
        EXPECT_TRUE(preview.at("files").at(0).at("warnings").empty());
    }

    struct DistanceRow
    {
        // The raster nearby is this far east of the file, in the coordinates
        double meters;
        bool suggested;
    };

    TEST_F(SuggestRasterCrs, aRasterIsNearEnoughWhenItsCenterIsWithinTenKilometers)
    {
        int index = 0;
        for (const DistanceRow row : {DistanceRow{9900.0, true}, DistanceRow{10100.0, false}, DistanceRow{0.0, true}})
        {
            SCOPED_TRACE(row.meters);
            const auto set = dataset("distance" + std::to_string(index++));
            set->put("north.tif", localWith());
            set->put("near.tif", nztm(row.meters));
            set->index();
            const json suggestions = set->suggestionsOf("north.tif");
            if (row.suggested)
            {
                ASSERT_EQ(suggestions.size(), 1u) << suggestions.dump();
                EXPECT_EQ(sourcesOf(suggestions.at(0)), (std::vector<std::string>{"dataset"}));
                EXPECT_NEAR(suggestions.at(0).at("evidence").at(0).at("nearestKm").get<double>(), row.meters / 1000.0, 0.03);
            }
            else
                EXPECT_TRUE(suggestions.empty()) << suggestions.dump();
        }
    }

    TEST_F(SuggestRasterCrs, aCrsWhoseAreaOfUseDoesNotHoldTheCenterOfTheFileIsNotSuggested)
    {
        // The coordinates of the file read as UTM 33N place it far from that zone, and the raster nearby has that
        // CRS: it is near in the coordinates, and the CRS is still not suggested
        const auto set = dataset();
        set->put("north.tif", localWith());
        set->put("near.tif", nztm(400.0, "EPSG:32633"));
        set->index();

        char *out = nullptr;
        const char *paths[] = {"north.tif"};
        ASSERT_EQ(DDBPreviewRasterCrs(set->root().string().c_str(), paths, 1, "EPSG:32633", &out), DDBERR_NONE)
            << DDBGetLastError();
        const json preview = contract::takeJson(out).at("files").at(0);
        ASSERT_TRUE(preview.at("placeable").get<bool>()) << "the CRS puts the file on the earth: " << preview.dump();
        EXPECT_EQ(codesOf(preview), (std::vector<std::string>{"outside-area-of-use"}));
        EXPECT_TRUE(set->suggestionsOf("north.tif").empty());
    }

    TEST_F(SuggestRasterCrs, aCompanionANameInTheFileAndARasterNearbyAreOneSuggestionOfThreePiecesOfEvidence)
    {
        const auto set = dataset();
        // A part that starts with bytes that are not the name
        set->put("sub/north.tif", localWith(")#" + kNztmName + "|NZGD2000|"));
        set->write("sub/north.prj", wktOf("EPSG:2193"));
        // The raster nearby has a vertical part: the horizontal part is what is suggested
        set->put("sub/near.tif", nztm(300.0, "EPSG:2193+7839"));
        set->index();

        const json suggestions = set->suggestionsOf("sub/north.tif");
        ASSERT_EQ(suggestions.size(), 1u) << suggestions.dump();
        const json &suggestion = suggestions.at(0);
        EXPECT_EQ(suggestion.at("crs"), "EPSG:2193");
        EXPECT_EQ(suggestion.at("epsg"), 2193);
        ASSERT_EQ(sourcesOf(suggestion), (std::vector<std::string>{"companion", "file-trace", "dataset"})) << suggestion.dump();
        // A path of the dataset, not of the disk
        EXPECT_EQ(suggestion.at("evidence").at(0).at("path"), "sub/north.prj");
        EXPECT_EQ(suggestion.at("evidence").at(1).at("text"), kNztmName);
        EXPECT_EQ(suggestion.at("evidence").at(2).at("nearestPath"), "sub/near.tif");
        EXPECT_EQ(suggestion.dump().find(set->root().string()), std::string::npos);
    }

    TEST_F(SuggestRasterCrs, theSrsOfAPamFileIsACompanionToo)
    {
        const auto set = dataset();
        set->put("north.tif", localWith());
        set->write("north.tif.aux.xml", "<PAMDataset><SRS>" + wktOf("EPSG:2193") + "</SRS></PAMDataset>");
        set->index();
        const json suggestions = set->suggestionsOf("north.tif");
        ASSERT_EQ(suggestions.size(), 1u) << suggestions.dump();
        EXPECT_EQ(suggestions.at(0).at("evidence"), (json::array({json{{"source", "companion"}, {"path", "north.tif.aux.xml"}}})));
    }

    TEST_F(SuggestRasterCrs, aCompanionThatIsNoCrsThatPlacesARasterGivesNothing)
    {
        const auto set = dataset();
        const std::pair<const char *, const char *> companions[] = {
            {"local.tif", "LOCAL_CS[\"Site frame\",UNIT[\"metre\",1]]"},
            {"text.tif", "not a coordinate system"},
            // GDAL would read a file of the server, or fetch a URL: a text is not a place to read from
            {"file.tif", "/etc/hostname"},
            {"url.tif", "http://localhost:1/crs"},
            {"geocentric.tif", "EPSG:4978"},
            {"empty.tif", "  "},
        };
        for (const auto &[name, text] : companions)
        {
            set->put(name, localWith());
            fs::path companion = set->path(name);
            companion.replace_extension(".prj");
            set->write(io::toUtf8(fs::relative(companion, set->root())), text);
        }
        set->index();
        for (const auto &[name, text] : companions)
            EXPECT_TRUE(set->suggestionsOf(name).empty()) << name;
    }

    struct TraceRow
    {
        const char *description;
        // The CRS suggested, "" for none
        const char *crs;
    };

    TEST_F(SuggestRasterCrs, aPartOfANameIsNotAName)
    {
        const TraceRow rows[] = {
            {"NZGD2000 / New Zealand Transverse Mercator 2000|NZGD2000|", "EPSG:2193"},
            // The bytes of a printable run before the name, up to a character that is no letter or digit
            {")#NZGD2000 / New Zealand Transverse Mercator 2000|", "EPSG:2193"},
            {"scan 7 - NZGD2000 / New Zealand Transverse Mercator 2000|", "EPSG:2193"},
            // Only a piece of the name
            {"New Zealand Transverse Mercator 2000|NZGD2000|", ""},
            {"Zealand Transverse Mercator 2000|", ""},
            {"NZGD2000 / New Zealand Transverse Mercator|", ""},
            // A letter that sticks to the name is not before it, a word after it is not after it
            {"xNZGD2000 / New Zealand Transverse Mercator 2000|", ""},
            {"NZGD2000 / New Zealand Transverse Mercator 2000 x|", ""},
            // A geographic CRS is not a projected one, and a name of nothing says nothing
            {"NZGD2000|", ""},
            {"WGS 84|", ""},
            {"Wellington orthophoto|", ""},
            // Without the bar the name ends nothing
            {"NZGD2000 / New Zealand Transverse Mercator 2000", ""},
        };
        int index = 0;
        for (const TraceRow &row : rows)
        {
            SCOPED_TRACE(row.description);
            const auto set = dataset("trace" + std::to_string(index++));
            set->put("north.tif", localWith(row.description));
            set->index();
            const json suggestions = set->suggestionsOf("north.tif");
            if (std::string(row.crs).empty())
                EXPECT_TRUE(suggestions.empty()) << suggestions.dump();
            else
            {
                EXPECT_EQ(crsOf(suggestions), (std::vector<std::string>{row.crs}));
                EXPECT_EQ(sourcesOf(suggestions.at(0)), (std::vector<std::string>{"file-trace"}));
            }
        }
    }

    TEST_F(SuggestRasterCrs, aFileWithACrsOrWithNoEvidenceHasNoSuggestion)
    {
        const auto set = dataset();
        // No CRS at all, with a raster nearby
        set->put("none.tif", Source());
        set->put("near.tif", nztm(20.0));
        // A CRS that places it: no suggestion whatever it holds and whatever is near it
        set->put("good.tif", [] {
            Source source = nztm();
            source.description = "WGS 84 / UTM zone 33N|";
            return source;
        }());
        set->write("good.prj", wktOf("EPSG:32633"));
        set->index();

        const json files = set->suggest({"none.tif", "good.tif", "near.tif"});
        EXPECT_EQ(files.at(0).at("path"), "none.tif");
        EXPECT_EQ(crsOf(files.at(0).at("suggestions")), (std::vector<std::string>{"EPSG:2193"}));
        EXPECT_EQ(files.at(1).at("path"), "good.tif");
        EXPECT_TRUE(files.at(1).at("suggestions").empty());
        EXPECT_TRUE(files.at(2).at("suggestions").empty());

        const auto alone = dataset("alone");
        alone->put("alone.tif", localWith());
        alone->index();
        EXPECT_TRUE(alone->suggestionsOf("alone.tif").empty());
    }

    TEST_F(SuggestRasterCrs, theSuggestionsAreOrderedByTheNumberOfSourcesThenTheirKind)
    {
        // The numbers of the coordinates are in Europe in every one of these CRS
        const auto set = dataset();
        set->put("f.tif", [] {
            Source source = europe(nullptr);
            source.description = "WGS 84 / UTM zone 33N|ETRS89 / UTM zone 33N|";
            return source;
        }());
        set->write("f.prj", wktOf("EPSG:32632"));
        set->write("f.tif.aux.xml", "<PAMDataset><SRS>" + wktOf("EPSG:25832") + "</SRS></PAMDataset>");
        set->put("n32.tif", europe("EPSG:32632", 1500.0));
        set->put("n33.tif", europe("EPSG:32633", 2000.0));
        set->put("n3857.tif", europe("EPSG:3857", 1000.0));
        set->put("n34.tif", europe("EPSG:32634", 3000.0));
        set->index();

        // 32N: a companion and the dataset; 33N: the name in the file and the dataset (two sources each, the
        // companion first); ETRS89 32N: a companion; ETRS89 33N: the name in the file; then the dataset alone, the nearer first
        const json suggestions = set->suggestionsOf("f.tif");
        EXPECT_EQ(crsOf(suggestions),
                  (std::vector<std::string>{"EPSG:32632", "EPSG:32633", "EPSG:25832", "EPSG:25833", "EPSG:3857", "EPSG:32634"}))
            << suggestions.dump(1);
        ASSERT_EQ(suggestions.size(), 6u);
        EXPECT_EQ(sourcesOf(suggestions.at(0)), (std::vector<std::string>{"companion", "dataset"}));
        EXPECT_EQ(sourcesOf(suggestions.at(1)), (std::vector<std::string>{"file-trace", "dataset"}));
        EXPECT_EQ(sourcesOf(suggestions.at(2)), (std::vector<std::string>{"companion"}));
        EXPECT_EQ(sourcesOf(suggestions.at(3)), (std::vector<std::string>{"file-trace"}));
        EXPECT_EQ(sourcesOf(suggestions.at(4)), (std::vector<std::string>{"dataset"}));
        EXPECT_EQ(sourcesOf(suggestions.at(5)), (std::vector<std::string>{"dataset"}));
    }

    TEST_F(SuggestRasterCrs, theRastersOfAGroupAreCountedAndOnlyTheNearestIsNamed)
    {
        const auto set = dataset();
        set->put("north.tif", localWith());
        // Four rasters of one horizontal CRS (one has a vertical part), the nearest at 2 km, one of them 900 km away
        set->put("a.tif", nztm(6000.0));
        set->put("b.tif", nztm(2000.0, "EPSG:2193+7839"));
        set->put("c.tif", nztm(8000.0));
        set->put("d.tif", nztm(900000.0));
        set->index();
        const json suggestions = set->suggestionsOf("north.tif");
        ASSERT_EQ(suggestions.size(), 1u) << suggestions.dump();
        const json &evidence = suggestions.at(0).at("evidence").at(0);
        EXPECT_EQ(evidence.at("files"), 4);
        EXPECT_EQ(evidence.at("nearestPath"), "b.tif");
        EXPECT_NEAR(evidence.at("nearestKm").get<double>(), 2.0, 0.01);
    }

    TEST_F(SuggestRasterCrs, aFileThatCannotBeReadHasNoSuggestionAndTheOthersDo)
    {
        const auto set = dataset();
        set->put("gone.tif", localWith(kNztmName + "|"));
        set->put("north.tif", localWith(kNztmName + "|"));
        set->index();
        fs::remove(set->path("gone.tif"));
        const json files = set->suggest({"gone.tif", "north.tif"});
        EXPECT_TRUE(files.at(0).at("suggestions").empty());
        EXPECT_EQ(crsOf(files.at(1).at("suggestions")), (std::vector<std::string>{"EPSG:2193"}));
    }

    TEST_F(SuggestRasterCrs, theOtherRastersAreReadFromTheIndexAndNeverOpened)
    {
        const auto set = dataset();
        set->put("north.tif", localWith(kNztmName + "|"));
        for (int i = 0; i < 4; i++)
            set->put("others/" + std::to_string(i) + ".tif", nztm(100.0 * (i + 1)));
        set->index();
        const json before = set->suggest({"north.tif"});
        ASSERT_EQ(sourcesOf(before.at(0).at("suggestions").at(0)), (std::vector<std::string>{"file-trace", "dataset"}));

        // Their files are gone: the answer is the same, and the helper is only given the file asked for
        struct RecordingHelper : testutils::RealRasterHelper
        {
            json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                         const raster::ProgressCallback &progress) override
            {
                if (std::string(op) == raster::op::kCrsProbe)
                    for (const json &input : params.at("inputs"))
                        inputs.push_back(input.at("path").get<std::string>());
                return RealRasterHelper::operate(op, path, out, params, progress);
            }
            std::vector<std::string> inputs;
        } helper;
        const raster::ScopedRasterHelper installed(helper);
        fs::remove_all(set->path("others"));
        EXPECT_EQ(set->suggest({"north.tif"}), before);
        ASSERT_EQ(helper.inputs.size(), 1u);
        EXPECT_EQ(fs::path(helper.inputs.front()).filename(), "north.tif");
    }

    TEST_F(SuggestRasterCrs, theIndexIsReadOnceAndTheHelperRunsOnceWhateverTheNumberOfFiles)
    {
        const auto set = dataset();
        std::vector<std::string> names;
        for (int i = 0; i < 12; i++)
        {
            names.push_back("local" + std::to_string(i) + ".tif");
            set->put(names.back(), localWith(kNztmName + "|"));
        }
        set->put("near.tif", nztm(100.0));
        set->index();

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
        db.open(io::toUtf8(set->root() / DDB_FOLDER / DDB_DATABASE_FILE));
        db.count();
        std::vector<int> statements, calls;
        for (const size_t count : {size_t{1}, names.size()})
        {
            db.statements = 0;
            helper.calls = 0;
            const json result = raster::suggestRasterCrs(&db, std::vector<std::string>(names.begin(), names.begin() + count));
            EXPECT_EQ(result.at("files").size(), count);
            statements.push_back(db.statements);
            calls.push_back(helper.calls);
        }
        EXPECT_GE(statements[0], 1);
        EXPECT_EQ(statements[0], statements[1]);
        EXPECT_EQ(calls, (std::vector<int>{1, 1}));

        // Through the C API the helper is run once for any number of files too
        helper.calls = 0;
        EXPECT_EQ(set->suggest(names).size(), names.size());
        EXPECT_EQ(helper.calls, 1);
        db.close();
    }

    TEST_F(SuggestRasterCrs, anotherDatasetIsNeitherReadNorShown)
    {
        const auto mine = dataset("mine");
        mine->put("north.tif", localWith());
        mine->index();
        // The only raster that is near it is in a dataset of another user
        const auto theirs = dataset("theirs");
        theirs->put("near.tif", nztm(100.0));
        theirs->index();

        EXPECT_TRUE(mine->suggestionsOf("north.tif").empty());
        EXPECT_EQ(mine->error({"near.tif"}), DDBERR_NOTFOUND);
        // Their file as a path of mine is no file of mine
        EXPECT_EQ(mine->error({"../theirs/near.tif"}), DDBERR_INVALIDARGS);
        // The same file in my own dataset is the evidence
        mine->put("near.tif", nztm(100.0));
        char *out = nullptr;
        const std::string near = mine->path("near.tif").string();
        const char *added[] = {near.c_str()};
        ASSERT_EQ(DDBAdd(mine->root().string().c_str(), added, 1, &out, false), DDBERR_NONE) << DDBGetLastError();
        DDBFree(out);
        EXPECT_EQ(crsOf(mine->suggestionsOf("north.tif")), (std::vector<std::string>{"EPSG:2193"}));
    }

    TEST_F(SuggestRasterCrs, theArgumentsAreChecked)
    {
        const auto set = dataset();
        set->put("north.tif", localWith());
        set->write("a.txt", "text");
        set->index();
        const std::string r = set->root().string();
        const char *one[] = {"north.tif"};
        char *out = nullptr;
        EXPECT_EQ(DDBSuggestRasterCrs(nullptr, one, 1, &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSuggestRasterCrs(r.c_str(), one, 1, nullptr), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSuggestRasterCrs(r.c_str(), nullptr, 0, &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSuggestRasterCrs(r.c_str(), one, 0, &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBSuggestRasterCrs(r.c_str(), one, -1, &out), DDBERR_INVALIDARGS);
        std::vector<const char *> many(101, "north.tif");
        EXPECT_EQ(DDBSuggestRasterCrs(r.c_str(), many.data(), 101, &out), DDBERR_INVALIDARGS);
        const char *escaping[] = {"../a.tif"};
        EXPECT_EQ(DDBSuggestRasterCrs(r.c_str(), escaping, 1, &out), DDBERR_INVALIDARGS);
        EXPECT_EQ(out, nullptr);

        // A path that is not a raster of the index
        EXPECT_EQ(set->error({"missing.tif"}), DDBERR_NOTFOUND);
        EXPECT_EQ(set->error({"north.tif", "missing.tif"}), DDBERR_NOTFOUND);
        EXPECT_EQ(set->error({"a.txt"}), DDBERR_NOTFOUND);
        // 100 paths are fine, a path may repeat
        EXPECT_EQ(set->suggest(std::vector<std::string>(100, "north.tif")).size(), 100u);
    }

    // The files of the table above, as a contract: the suggestions of a file with all three sources, and of one
    // that needs none
    TEST_F(SuggestRasterCrs, theOutputIsTheContract)
    {
        const auto set = dataset();
        set->put("north.tif", localWith(kNztmName + "|NZGD2000|"));
        set->write("north.prj", wktOf("EPSG:2193"));
        set->put("sub/near.tif", nztm(390.0));
        set->put("sub/good.tif", nztm(1000.0));
        set->index();
        const std::string r = set->root().string();

        char *out = nullptr;
        const char *paths[] = {"north.tif"};
        ASSERT_EQ(DDBSuggestRasterCrs(r.c_str(), paths, 1, &out), DDBERR_NONE) << DDBGetLastError();
        contract::expectMatchesFixture({"suggest-raster-crs",
                                        "A dataset of a file with a local CRS, the name of NZTM2000 in its bytes and a .prj of "
                                        "NZTM2000 next to it, and two NZTM2000 rasters 0.39 and 1 km away",
                                        "DDBSuggestRasterCrs(<root>, [\"north.tif\"], 1)", "suggest-raster-crs.schema.json", {}, {}, {}},
                                       contract::takeJson(out));

        const char *good[] = {"sub/good.tif"};
        ASSERT_EQ(DDBSuggestRasterCrs(r.c_str(), good, 1, &out), DDBERR_NONE) << DDBGetLastError();
        contract::expectMatchesFixture({"suggest-raster-crs-none",
                                        "The same dataset, a raster that has a CRS: no suggestion, and no error",
                                        "DDBSuggestRasterCrs(<root>, [\"sub/good.tif\"], 1)", "suggest-raster-crs.schema.json", {}, {}, {}},
                                       contract::takeJson(out));
    }

    // ---- the names of the PROJ database

    struct NameRow
    {
        const char *part;
        const char *definition; // "" for none
    };

    TEST(CrsNames, aPartIsTheNameOfOneProjectedCrsOrNothing)
    {
        const NameRow rows[] = {
            {"NZGD2000 / New Zealand Transverse Mercator 2000", "EPSG:2193"},
            {"WGS 84 / UTM zone 33N", "EPSG:32633"},
            {" \t(WGS 84 / UTM zone 33N", "EPSG:32633"},
            {"\x01\x7f?WGS 84 / UTM zone 33N", "EPSG:32633"},
            {"Zone WGS 84 / UTM zone 33N", "EPSG:32633"},
            {"aWGS 84 / UTM zone 33N", ""},
            // '_' joins the words of a name of ESRI: the whole name, never a name that ends it
            {"NAD_1983_2011_USA_Contiguous_Albers_Equal_Area_Conic", "ESRI:54093"},
            {"(Moon_2000_North_Pole_Stereographic", "ESRI:103877"},
            {"Mars_2000_North_Pole_Stereographic", ""},
            {"x_UWPP_1992", ""},
            {"WGS 84 / UTM zone 33N.", ""},
            {"wgs 84 / utm zone 33n", ""},
            {"UTM zone 33N", ""},
            {"WGS 84", ""},
            {"NZGD2000", ""},
            {"", ""},
            {"|", ""},
        };
        for (const NameRow &row : rows)
        {
            SCOPED_TRACE(row.part);
            const auto found = crsutil::projectedCrsIn(row.part);
            if (std::string(row.definition).empty())
                EXPECT_FALSE(found) << found->definition;
            else
            {
                ASSERT_TRUE(found);
                EXPECT_EQ(found->definition, row.definition);
            }
        }
        // The longest end of the part that is a name is the name
        const auto found = crsutil::projectedCrsIn("ETRS89 / UTM zone 33N");
        ASSERT_TRUE(found);
        EXPECT_EQ(found->name, "ETRS89 / UTM zone 33N");
        EXPECT_EQ(found->definition, "EPSG:25833");
    }

    TEST(CrsNames, theEntriesOfOneNameAreOneCrsOnlyWhenTheyAreTheSameCrs)
    {
        EXPECT_EQ(crsutil::commonCrs({"EPSG:2193"}), "EPSG:2193");
        EXPECT_EQ(crsutil::commonCrs({"EPSG:2193", "EPSG:2193"}), "EPSG:2193");
        // Different CRS, a text that is no CRS, none
        EXPECT_FALSE(crsutil::commonCrs({"EPSG:2193", "EPSG:32633"}));
        EXPECT_FALSE(crsutil::commonCrs({"EPSG:32632", "EPSG:25832"}));
        EXPECT_FALSE(crsutil::commonCrs({"nothing"}));
        EXPECT_FALSE(crsutil::commonCrs({}));
        // The same CRS from an authority that is not EPSG and from EPSG, in either order: the EPSG one
        EXPECT_EQ(crsutil::commonCrs({"ESRI:102100", "EPSG:3857"}), "EPSG:3857");
        EXPECT_EQ(crsutil::commonCrs({"EPSG:3857", "ESRI:102100"}), "EPSG:3857");
    }

    TEST(CrsNames, theNamesOfTheDatabaseAreThoseOfNonDeprecatedProjectedCrsAndAreFoundByTheirNames)
    {
        // The projected CRS of the database of the process, read as the database says
        std::map<std::string, std::vector<std::string>> byName;
        std::set<std::string> deprecated;
        sqlite3 *db = nullptr;
        const std::string file = io::toUtf8(io::getDataPath("proj.db"));
        ASSERT_EQ(sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        sqlite3_stmt *statement = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT auth_name, code, name, deprecated FROM projected_crs", -1, &statement, nullptr),
                  SQLITE_OK);
        const auto text = [&](int column) { return std::string(reinterpret_cast<const char *>(sqlite3_column_text(statement, column))); };
        while (sqlite3_step(statement) == SQLITE_ROW)
        {
            if (sqlite3_column_int(statement, 3) != 0)
                deprecated.insert(text(2));
            else
                byName[text(2)].push_back(text(0) + ":" + text(1));
        }
        sqlite3_finalize(statement);
        sqlite3_close(db);
        ASSERT_GT(byName.size(), 5000u);

        // A name that the database gives to more than one CRS of one kind: found, as the one CRS they are
        std::optional<std::string> listedTwice;
        std::optional<std::string> deprecatedOnly;
        for (const auto &[name, definitions] : byName)
            if (definitions.size() > 1 && !listedTwice)
                listedTwice = name;
        for (const std::string &name : deprecated)
            if (!byName.contains(name))
            {
                deprecatedOnly = name;
                break;
            }
        ASSERT_TRUE(listedTwice && deprecatedOnly);

        const auto twice = crsutil::projectedCrsNamed(*listedTwice);
        EXPECT_EQ(twice.has_value(), crsutil::commonCrs(byName[*listedTwice]).has_value()) << *listedTwice;
        // A deprecated CRS is none
        EXPECT_FALSE(crsutil::projectedCrsNamed(*deprecatedOnly)) << *deprecatedOnly;
        // Every other name is found as the CRS it is the name of (a sample of them)
        int checked = 0;
        for (const auto &[name, definitions] : byName)
        {
            if (definitions.size() != 1 || checked++ % 97 != 0)
                continue;
            const auto found = crsutil::projectedCrsNamed(name);
            ASSERT_TRUE(found) << name;
            EXPECT_EQ(found->definition, definitions.front());
            EXPECT_EQ(crsutil::projectedCrsIn("(" + name)->definition, definitions.front());
        }
    }

    // The process of the child registers as a host that has set no PROJ_DATA and PROJ_LIB: libddb's own data folder
    // is where proj.db is
    constexpr const char *kNamesChildTest = "CrsNames.DISABLED_childLooksUpNamesWithoutProjData";

    TEST(CrsNames, DISABLED_childLooksUpNamesWithoutProjData)
    {
        if (std::getenv("DDB_TEST_NAMES_CHILD") == nullptr)
            GTEST_SKIP() << "Only run by the CrsNames test of the parent";
        // (an empty value is as good as none)
        EXPECT_EQ(std::string(std::getenv("PROJ_DATA") != nullptr ? std::getenv("PROJ_DATA") : ""), "");
        EXPECT_EQ(std::string(std::getenv("PROJ_LIB") != nullptr ? std::getenv("PROJ_LIB") : ""), "");
        const auto found = crsutil::projectedCrsIn(")#" + kNztmName);
        ASSERT_TRUE(found);
        EXPECT_EQ(found->definition, "EPSG:2193");
    }

    TEST(CrsNames, theNamesAreFoundWithNoProjDataInTheEnvironment)
    {
        const fs::path self = io::getExeFolderPath() / DDB_UNIT_TESTS_NAME;
        process::Options options;
        options.envOverrides = {{"DDB_DATA", io::toUtf8(io::getDataPath("proj.db").parent_path())},
                                {"PROJ_DATA", ""},
                                {"PROJ_LIB", ""},
                                {"DDB_TEST_NAMES_CHILD", "1"}};
        options.maxRuntime = std::chrono::minutes(2);
        const process::Result result =
            process::run(self, {"--gtest_also_run_disabled_tests", std::string("--gtest_filter=") + kNamesChildTest}, options);
        EXPECT_TRUE(result.success()) << result.describe() << "\n" << result.tail(4000);
        EXPECT_NE(result.outputTail.find("[  PASSED  ] 1 test"), std::string::npos) << result.tail(4000);
    }

    // ---- what the helper returns for the suggestions

    TEST_F(CrsProbeFiles, aFileThatPutsNothingOnTheEarthGetsTheCrsItsNamesAndCompanionsSayPlacedAndNoOtherFile)
    {
        const fs::path local = make("local.tif", [] {
            Source s;
            s.wkt = kLocal;
            s.description = ")#" + kNztmName + "|NZGD2000|WGS 84 / UTM zone 33N|";
            return s;
        }());
        std::ofstream(area_->getPath("local.prj")) << wktOf("EPSG:2193+7839");
        std::ofstream(area_->getPath("local.tif.aux.xml")) << "<PAMDataset><SRS>" << kLocal << "</SRS></PAMDataset>";
        const fs::path good = make("good.tif", [] {
            Source s;
            s.wkt = wktOf("EPSG:2193");
            s.description = "WGS 84 / UTM zone 33N|";
            return s;
        }());
        const fs::path nothing = make("nothing.tif", [] {
            Source s;
            s.geoTransform.reset();
            s.description = "WGS 84 / UTM zone 33N|";
            return s;
        }());

        const auto files = raster::crsProbeOf({local, good, nothing}, {}, false, false, true);
        ASSERT_EQ(files.size(), 3u);
        // The traces and the companions are not returned: they were not asked for
        EXPECT_TRUE(files[0].traces.empty());
        EXPECT_TRUE(files[0].companions.empty());
        // The name of NZTM2000, the name of UTM 33N (placeable: its coordinates are meters of Wellington, which
        // that zone transforms to somewhere) and the .prj, as a horizontal CRS; the PAM file states a local one
        std::vector<std::string> found;
        for (const raster::CrsCandidate &candidate : files[0].candidates)
        {
            found.push_back(candidate.source + ":" + candidate.evidence);
            EXPECT_EQ(candidate.wkt.find("VERT"), std::string::npos) << candidate.wkt;
            EXPECT_NE(candidate.wkt.find("PROJCRS"), std::string::npos) << candidate.wkt;
        }
        EXPECT_EQ(found, (std::vector<std::string>{"file-trace:" + kNztmName, "file-trace:WGS 84 / UTM zone 33N", "companion:local.prj"}));
        for (const raster::CrsCandidate &candidate : files[0].candidates)
        {
            EXPECT_TRUE(candidate.at.placeable) << candidate.evidence;
            EXPECT_EQ(candidate.at.footprint.size(), 5u);
        }
        EXPECT_EQ(raster::describeCrsText(files[0].candidates[0].wkt).epsg, 2193);

        // A file with a CRS that puts it on the earth, and one with no georeference, get none
        EXPECT_TRUE(files[1].candidates.empty());
        EXPECT_TRUE(files[2].candidates.empty());
        // Not asked for, not computed
        EXPECT_TRUE(raster::crsProbeOf({local}, {}, true, true, false)[0].candidates.empty());
    }
} // namespace

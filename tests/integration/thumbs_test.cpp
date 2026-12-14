/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "thumbs.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>
#include <vector>

#include "ddb.h"
#include "gdal_inc.h"
#include "gdal_priv.h"
#include "ogr_spatialref.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "mio.h"
#include "pointcloud.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"

namespace {

using namespace ddb;

const size_t WEBP_MIN_HEADER_SIZE = 26;
const size_t MIN_THUMBNAIL_SIZE = 1024;

// Returns true if webpPath exists, has a valid RIFF/WEBP header, and is at
// least minSize bytes. Pass MIN_THUMBNAIL_SIZE to reject trivially small files;
// pass WEBP_MIN_HEADER_SIZE (the default) for a pure signature check.
bool isValidWebP(const fs::path& webpPath,
                 size_t minSize = WEBP_MIN_HEADER_SIZE) {
    if (!fs::exists(webpPath)) return false;
    const auto fileSize = io::Path(webpPath).getSize();
    if (fileSize < static_cast<long long>(minSize)) return false;
    std::ifstream file(webpPath.string(), std::ios::binary);
    if (!file.is_open()) return false;
    uint8_t header[12];
    file.read(reinterpret_cast<char*>(header), 12);
    if (file.gcount() != 12) return false;
    if (header[0]!='R'||header[1]!='I'||header[2]!='F'||header[3]!='F') return false;
    if (header[8]!='W'||header[9]!='E'||header[10]!='B'||header[11]!='P') return false;
    return true;
}

// Wrapper used by single-file tests: also enforces the 1 KiB floor that
// distinguishes a real thumbnail from a degenerate near-empty WebP.
bool isWebPImageNonEmpty(const fs::path& webpPath) {
    return isValidWebP(webpPath, MIN_THUMBNAIL_SIZE);
}

std::vector<char> readBytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The thumbnail in memory is the one written to the file, byte for byte. A palette image and a raster of one band
// (a DEM) are rasters of one band whose WebP needs 3 or 4: the first has its colour table expanded to RGB/RGBA, the
// second, which has none, its band replicated
TEST(thumbnail, theThumbnailInMemoryIsTheOneOfTheFile) {
    TestArea ta(TEST_NAME);
    for (const auto& [asset, name] : std::vector<std::pair<std::string, std::string>>{
             {"brighton/odm_orthophoto.tif", "odm_orthophoto.tif"},
             {"images/img-palette.png", "img-palette.png"},
             {"dem/test_dem.tiff", "test_dem.tiff"}}) {
        SCOPED_TRACE(name);
        const fs::path image = ta.downloadTestAsset(testDataUrl(asset), name);
        const fs::path outFile = ta.getPath(name + ".webp");
        ddb::generateThumb(image, 256, outFile, true);
        EXPECT_TRUE(isWebPImageNonEmpty(outFile));

        uint8_t* buffer = nullptr;
        int bufSize = 0;
        ddb::generateThumb(image, 256, "", true, &buffer, &bufSize);
        ASSERT_NE(buffer, nullptr);
        EXPECT_TRUE(std::vector<char>(buffer, buffer + bufSize) == readBytes(outFile));
        DDBVSIFree(buffer);
    }
}

// The COPC of every cloud of the test data has a thumbnail, written to a file and in memory
TEST(thumbnail, thePointCloudsOfTheTestDataHaveAThumbnail) {
    TestArea ta(TEST_NAME);
    struct Cloud {
        const char *asset, *name;
        int thumbSize;
        size_t minSize;
    };
    for (const Cloud& c : {Cloud{"brighton/point_cloud.laz", "brighton", 256, MIN_THUMBNAIL_SIZE},
                           Cloud{"point-clouds/lewis.laz", "lewis", 256, WEBP_MIN_HEADER_SIZE},
                           Cloud{"point-clouds/toledo.laz", "toledo", 512, MIN_THUMBNAIL_SIZE},
                           Cloud{"point-clouds/point-cloud-scalar-field.laz", "scalar-field", 256, MIN_THUMBNAIL_SIZE},
                           Cloud{"point-clouds/point-cloud-complex.laz", "complex", 256, MIN_THUMBNAIL_SIZE}}) {
        SCOPED_TRACE(c.name);
        const std::string name = c.name;
        const fs::path pc = ta.downloadTestAsset(testDataUrl(c.asset), name + ".laz");
        const fs::path copcFolder = ta.getFolder("copc-" + name);
        ddb::buildCopc({pc.string()}, copcFolder.string());
        const fs::path copcPath = copcFolder / "cloud.copc.laz";
        ASSERT_TRUE(fs::exists(copcPath));

        const fs::path outFile = ta.getPath(name + ".webp");
        ddb::generateThumb(copcPath, c.thumbSize, outFile, true);
        EXPECT_TRUE(isValidWebP(outFile, c.minSize)) << "empty or transparent";

        uint8_t* buffer = nullptr;
        int bufSize = 0;
        ddb::generateThumb(copcPath, c.thumbSize, "", true, &buffer, &bufSize);
        EXPECT_NE(buffer, nullptr);
        EXPECT_GT(bufSize, 100);
        DDBVSIFree(buffer);
    }
}

// =============================================================================
// Edge Cases Tests
// =============================================================================

// Test that invalid thumbSize values are rejected
TEST(thumbnail, invalidThumbSize) {
    TestArea ta(TEST_NAME);
    fs::path ortho = ta.downloadTestAsset(
        testDataUrl("brighton/odm_orthophoto.tif"),
        "odm_orthophoto.tif");

    fs::path outFile = ta.getPath("output.webp");

    // thumbSize = 0 should throw
    EXPECT_THROW(ddb::generateThumb(ortho.string(), 0, outFile, true), ddb::InvalidArgsException)
        << "thumbSize = 0 should throw InvalidArgsException";

    // thumbSize = -1 should throw
    EXPECT_THROW(ddb::generateThumb(ortho.string(), -1, outFile, true), ddb::InvalidArgsException)
        << "thumbSize = -1 should throw InvalidArgsException";

    // thumbSize = -100 should throw
    EXPECT_THROW(ddb::generateThumb(ortho.string(), -100, outFile, true), ddb::InvalidArgsException)
        << "Negative thumbSize should throw InvalidArgsException";
}

// A file that is no image is an error of GDAL, and one that is not there an error of the file system
TEST(thumbnail, aFileThatIsNoImageIsRefused) {
    TestArea ta(TEST_NAME);
    const fs::path garbage = ta.getPath("corrupted.tif"), empty = ta.getPath("empty.tif");
    std::ofstream(garbage, std::ios::binary) << "This is not a valid TIFF file content - just garbage data!";
    std::ofstream(empty, std::ios::binary).close();

    const fs::path outFile = ta.getPath("output.webp");
    EXPECT_THROW(ddb::generateThumb(garbage, 256, outFile, true), ddb::GDALException);
    EXPECT_THROW(ddb::generateThumb(empty, 256, outFile, true), ddb::GDALException);
    EXPECT_THROW(ddb::generateThumb(ta.getPath("this_file_does_not_exist.tif"), 256, outFile, true), ddb::FSException);
}

// One pixel, the smallest size, and a size larger than the raster
TEST(thumbnail, theSmallestThumbSizeAndOneLargerThanTheRaster) {
    TestArea ta(TEST_NAME);
    fs::path ortho = ta.downloadTestAsset(
        testDataUrl("brighton/odm_orthophoto.tif"),
        "odm_orthophoto.tif");

    const fs::path tiny = ta.getPath("tiny_thumb.webp"), large = ta.getPath("large_thumb.webp");
    EXPECT_NO_THROW(ddb::generateThumb(ortho, 1, tiny, true));
    EXPECT_TRUE(isValidWebP(tiny));
    EXPECT_NO_THROW(ddb::generateThumb(ortho, 4096, large, true));
    EXPECT_TRUE(isWebPImageNonEmpty(large));
}

// Test forceRecreate flag behavior
TEST(thumbnail, forceRecreateFlag) {
    TestArea ta(TEST_NAME);
    fs::path ortho = ta.downloadTestAsset(
        testDataUrl("brighton/odm_orthophoto.tif"),
        "odm_orthophoto.tif");

    fs::path outFile = ta.getPath("recreate_test.webp");

    // First generation
    ddb::generateThumb(ortho.string(), 256, outFile, true);
    EXPECT_TRUE(fs::exists(outFile)) << "First thumbnail should be created";

    auto firstModTime = fs::last_write_time(outFile);
    auto firstSize = io::Path(outFile).getSize();

    // Wait a tiny bit to ensure different modification time
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Generate again with forceRecreate = false (should not recreate)
    ddb::generateThumb(ortho.string(), 256, outFile, false);
    auto secondModTime = fs::last_write_time(outFile);
    EXPECT_EQ(firstModTime, secondModTime) << "Thumbnail should not be recreated when forceRecreate=false";

    // Generate again with forceRecreate = true (should recreate)
    ddb::generateThumb(ortho.string(), 256, outFile, true);
    EXPECT_NE(firstModTime, fs::last_write_time(outFile)) << "Thumbnail should be recreated when forceRecreate=true";
    EXPECT_EQ(firstSize, io::Path(outFile).getSize()) << "Recreated thumbnail should have same size";
}

// =============================================================================
// Point Cloud Edge Cases - buildCopc validation tests
// =============================================================================

// Base URL for test data files in DroneDB/test_data repository
const std::string TEST_DATA_BASE_URL = testDataUrl("testdata/");

// Helper to download a test data file from the test_data repository
fs::path downloadTestDataFile(TestArea& ta, const std::string& relativePath) {
    std::string url = TEST_DATA_BASE_URL + relativePath;
    // Extract filename from path
    fs::path relPath(relativePath);
    std::string filename = relPath.filename().string();
    return ta.downloadTestAsset(url, filename);
}

// The COPC of a cloud of one point has a thumbnail, the point at its centre, written to a file and
// in memory
TEST(thumbnail, pointCloudSinglePoint) {
    TestArea ta(TEST_NAME);
    fs::path pc = downloadTestDataFile(ta, "pointcloud/pc_single_point.laz");

    ddb::buildCopc({pc.string()}, ta.getFolder("copc").string());
    const fs::path copcPath = ta.getPath(fs::path("copc") / "cloud.copc.laz");
    ddb::PointCloudInfo info;
    ASSERT_TRUE(ddb::getCopcInfo(copcPath.string(), info));
    EXPECT_EQ(info.pointCount, 1);

    // One disc on a transparent square: a WebP below the floor of a real thumbnail
    const fs::path outFile = ta.getPath("single-point-thumb.webp");
    EXPECT_NO_THROW(ddb::generateThumb(copcPath, 256, outFile, true));
    EXPECT_TRUE(isValidWebP(outFile));

    uint8_t* buffer = nullptr;
    int bufSize = 0;
    EXPECT_NO_THROW(ddb::generateThumb(copcPath, 256, "", true, &buffer, &bufSize));
    EXPECT_GT(bufSize, 0);
    if (buffer) DDBVSIFree(buffer);
}

// A cloud whose points all have the same Z has a COPC and a thumbnail (one grey)
TEST(thumbnail, pointCloudFlatSurface) {
    TestArea ta(TEST_NAME);
    fs::path pc = downloadTestDataFile(ta, "pointcloud/pc_flat_surface.laz");

    ddb::buildCopc({pc.string()}, ta.getFolder("copc").string());
    const fs::path copcPath = ta.getPath(fs::path("copc") / "cloud.copc.laz");
    ASSERT_TRUE(fs::exists(copcPath));

    const fs::path outFile = ta.getPath("flat-surface-thumb.webp");
    EXPECT_NO_THROW(ddb::generateThumb(copcPath, 256, outFile, true));
    EXPECT_TRUE(isWebPImageNonEmpty(outFile));
}

// The width and height of an image file
std::pair<int, int> imageSize(const fs::path& path) {
    auto ds = GDALDatasetUniquePtr(GDALDataset::Open(path.string().c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY));
    if (!ds) {
        ADD_FAILURE() << "cannot open " << path;
        return {0, 0};
    }
    return {ds->GetRasterXSize(), ds->GetRasterYSize()};
}

// A GeoTIFF of w x h pixels of pixelWidth x pixelHeight metres (EPSG:32611), one grey band
fs::path writeRasterOfPixels(TestArea& ta, const std::string& name, int w, int h, double pixelWidth,
                             double pixelHeight) {
    const fs::path tif = ta.getPath(name);
    auto ds = GDALDatasetUniquePtr(GetGDALDriverManager()->GetDriverByName("GTiff")->Create(
        tif.string().c_str(), w, h, 1, GDT_Byte, nullptr));
    EXPECT_TRUE(ds != nullptr);
    double gt[6] = {440720.0, pixelWidth, 0.0, 3751320.0, 0.0, -pixelHeight};
    ds->SetGeoTransform(gt);
    OGRSpatialReference srs;
    srs.importFromEPSG(32611);
    ds->SetSpatialRef(&srs);
    EXPECT_EQ(ds->GetRasterBand(1)->Fill(128.0), CE_None);
    ds.reset();
    return tif;
}

// A thumbnail shows a raster with the shape it has on the ground: 5 x 5000 pixels of 240 x 0.24 m cover a
// square (the tiny_image.tif of the test data), whose thumbnail was 1 x 512, the shape of its pixel grid; with
// a visualisation too. A raster of square pixels keeps the shape of its grid
TEST(thumbnail, aRasterOfPixelsHigherThanWideKeepsItsShapeOnTheGround) {
    TestArea ta(TEST_NAME, true);
    const fs::path square = writeRasterOfPixels(ta, "square-on-the-ground.tif", 5, 5000, 240.0, 0.24);
    const fs::path plain = ta.getPath("plain.webp");
    ddb::generateThumb(square, 512, plain, true);
    EXPECT_EQ(imageSize(plain), (std::pair<int, int>{512, 512}));

    ThumbVisParams vis;
    vis.bands = "1";
    const fs::path visualised = ta.getPath("visualised.webp");
    ddb::generateImageThumbEx(square, 512, visualised, nullptr, nullptr, vis);
    EXPECT_EQ(imageSize(visualised), (std::pair<int, int>{512, 512}));

    // 100 x 10 pixels of 1 x 5 m: 100 x 50 m
    const fs::path wide = writeRasterOfPixels(ta, "wide.tif", 100, 10, 1.0, 5.0);
    const fs::path wideThumb = ta.getPath("wide.webp");
    ddb::generateThumb(wide, 512, wideThumb, true);
    EXPECT_EQ(imageSize(wideThumb), (std::pair<int, int>{512, 256}));

    const fs::path grid = writeRasterOfPixels(ta, "grid.tif", 400, 100, 2.0, 2.0);
    const fs::path gridThumb = ta.getPath("grid.webp");
    ddb::generateThumb(grid, 512, gridThumb, true);
    EXPECT_EQ(imageSize(gridThumb), (std::pair<int, int>{512, 128}));
}

// --- Batch regression tests for georaster thumbnail generation ---
//
// These tests exercise generateThumb over a wide variety of real-world rasters
// from the public test_data repository. Each helper runs the full list and
// aggregates failures so that a single broken input does not mask the others.

namespace {

struct BatchResult {
    std::string filename;
    std::string error;  // empty when the file succeeded
};

void runThumbnailBatch(const std::string& testName,
                       const std::string& remoteFolder,
                       const std::vector<std::string>& filenames,
                       int thumbSize = 256) {
    TestArea ta(testName);
    std::vector<BatchResult> failures;

    for (const auto& fname : filenames) {
        const std::string url =
            testDataUrl(remoteFolder + "/" + fname);
        try {
            fs::path src = ta.downloadTestAsset(url, fname);
            // Sanitize output name: replace separators so path nesting in
            // filenames does not escape the test area.
            std::string outName = fname;
            std::replace(outName.begin(), outName.end(), '/', '_');
            std::replace(outName.begin(), outName.end(), '\\', '_');
            fs::path outFile = ta.getPath(outName + ".thumb.webp");

            ddb::generateThumb(src, thumbSize, outFile, true);

            if (!fs::exists(outFile)) {
                failures.push_back({fname, "output file missing"});
                continue;
            }
            if (!isValidWebP(outFile)) {
                failures.push_back({fname, "output not a valid WEBP"});
                continue;
            }

            // Exercise the in-memory path too.
            uint8_t* buffer = nullptr;
            int bufSize = 0;
            ddb::generateThumb(src, thumbSize, "", true, &buffer, &bufSize);
            if (!buffer || bufSize <= 0) {
                failures.push_back({fname, "in-memory thumbnail returned empty buffer"});
            }
            if (buffer) DDBVSIFree(buffer);
        } catch (const std::exception& e) {
            failures.push_back({fname, std::string("exception: ") + e.what()});
        } catch (...) {
            failures.push_back({fname, "unknown exception"});
        }
    }

    if (!failures.empty()) {
        std::ostringstream msg;
        msg << "Thumbnail batch failed for " << failures.size() << "/"
            << filenames.size() << " file(s):\n";
        for (const auto& f : failures) {
            msg << "  - " << f.filename << ": " << f.error << "\n";
        }
        FAIL() << msg.str();
    }
}

}  // namespace

TEST(thumbnail, orthoBatch) {
    runThumbnailBatch("thumbnail_orthoBatch", "ortho", {
        "aukerman.tif",
        "brighton-beach-cog.tif",
        "brighton-beach.tif",
        "caliterra.tif",
        "copr.tif",
        "mygla.tif",
        // A Byte raster with a NoData value out of the range of its type: it crashed GDALTranslate (-dstalpha)
        "repr3.tif",
        "sheffield-park-3.tif",
        "vo.tif",
        "w5s.tif",
        "wro.tif",
    });
}

TEST(thumbnail, orthoEdgeBatch) {
    runThumbnailBatch("thumbnail_orthoEdgeBatch", "ortho/edge", {
        "abetow-ERD2018-EBIRD_SCIENCE-20191109-a5cf4cb2_hr_2018_abundance_median.tiff",
        "bremen_sea_ice_conc_2022_9_9.tif",
        "dom1_32_356_5699_1_nw_2020.tif",
        "eu_pasture.tiff",
        "GA4886_VanderfordGlacier_2022_EGM2008_64m-epsg3031.cog",
        "gadas-cyprus.tif",
        "gadas-world.tif",
        "gadas.tif",
        "ga_ls_tc_pc_cyear_3_x17y37_2022--P1Y_final_wet_pc_50_LQ.tif",
        "GeogToWGS84GeoKey5.tif",
        "gfw-azores.tif",
        "gpm_1d.20240617.tif",
        "lcv_landuse.cropland_hyde_p_10km_s0..0cm_2016_v3.2.tif",
        "LisbonElevation.tif",
        "no_pixelscale_or_tiepoints.tiff",
        "nt_20201024_f18_nrt_s.tif",
        "nz_habitat_anticross_4326_1deg.tif",
        "spam2005v3r2_harvested-area_wheat_total.tiff",
        "umbra_mount_yasur.tiff",
        "utm.tif",
        "vestfold.tif",
        "wildfires.tiff",
        "wind_direction.tif",
    });
}

TEST(thumbnail, testdataRasterBatch) {
    runThumbnailBatch("thumbnail_testdataRasterBatch", "testdata/raster", {
        "16bit_image.tif",
        "byte.tif",
        "float32_raster.tif",
        "grayscale_alpha_image.png",
        "grayscale_alpha_image.tif",
        "grayscale_image.tif",
        "image_with_nodata.tif",
        "multiband_image.tif",
        "rgba_with_alpha_band.tif",
        "square_image.tif",
        "tiny_image.tif",
        "utm.tif",
    });
}

}  // namespace

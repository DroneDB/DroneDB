/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "utils.h"

#include "ddb.h"
#include "sensorprofile.h"
#include "vegetation.h"
#include "merge_multispectral.h"
#include "raster_artefacts.h"
#include "raster_helper.h"
#include "raster_test_utils.h"
#include "real_raster_helper.h"
#include "cog.h"
#include "raster_tiler.h"
#include "tilerhelper.h"
#include "gdal_inc.h"
#include "mio.h"
#include "exif.h"
#include "exifeditor.h"
#include "entry.h"
#include "entry_types.h"

#include <fstream>
#include <map>
#include <vector>
#include <cstring>
#include <utility>

namespace {

using namespace ddb;

// ============================================================
// Sensor Profile Tests
// ============================================================

TEST(multispectral, detectSensorByTheNumberAndTheTypeOfTheBands) {
    TestArea ta(TEST_NAME);
    struct Case {
        const char *name;
        int bands;
        GDALDataType type;
        bool alpha;
        bool detected;
    };
    const Case cases[] = {
        {"rgb", 3, GDT_Byte, false, false},             // standard RGB, not multispectral
        {"rgba", 4, GDT_Byte, true, false},             // RGB with alpha, not multispectral
        {"five-uint16", 5, GDT_UInt16, false, true},    // like MicaSense RedEdge
    };
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        testutils::GeoRasterSpec spec;
        spec.width = spec.height = 100;
        spec.bands = c.bands;
        spec.type = c.type;
        spec.alphaBand = c.alpha;
        const fs::path raster = testutils::createGeoRaster(ta.getPath(std::string(c.name) + ".tif"), spec);

        const auto result = SensorProfileManager::instance().detectSensor(raster.string());
        EXPECT_EQ(result.detected, c.detected);
        if (!c.detected) {
            EXPECT_TRUE(result.sensorId.empty()) << result.sensorId;
        }
    }
}

TEST(multispectral, detectSensorFallbackPopulatesBands) {
    // Regression test: when no sensor profile matches but the raster is
    // multi-band non-Byte (e.g. ODM multispectral orthophoto with Red, Green,
    // NIR, Rededge + Alpha), detectSensor() must populate result.bands so that
    // getRasterInfoJson returns band info and autoDetectFilter can build the
    // correct filter (e.g. "RGNRe").
    TestArea ta(TEST_NAME);
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    fs::path rasterPath = ta.getPath("ms5_desc.tif");
    GDALDatasetH hDs = GDALCreate(tifDrv, rasterPath.string().c_str(), 64, 64, 5, GDT_UInt16, nullptr);
    ASSERT_NE(hDs, nullptr);

    // Set band descriptions and color interpretation (mimicking ODM output)
    GDALRasterBandH b1 = GDALGetRasterBand(hDs, 1);
    GDALSetDescription(b1, "Red");
    GDALSetRasterColorInterpretation(b1, GCI_RedBand);

    GDALRasterBandH b2 = GDALGetRasterBand(hDs, 2);
    GDALSetDescription(b2, "Green");
    GDALSetRasterColorInterpretation(b2, GCI_GreenBand);

    GDALRasterBandH b3 = GDALGetRasterBand(hDs, 3);
    GDALSetDescription(b3, "NIR");
    GDALSetRasterColorInterpretation(b3, GCI_GrayIndex);

    GDALRasterBandH b4 = GDALGetRasterBand(hDs, 4);
    GDALSetDescription(b4, "Rededge");
    GDALSetRasterColorInterpretation(b4, GCI_GrayIndex);

    GDALRasterBandH b5 = GDALGetRasterBand(hDs, 5);
    GDALSetRasterColorInterpretation(b5, GCI_AlphaBand);

    GDALClose(hDs);

    auto& spm = SensorProfileManager::instance();
    auto result = spm.detectSensor(rasterPath.string());

    EXPECT_TRUE(result.detected);
    EXPECT_EQ(result.sensorCategory, "multispectral");
    // Alpha should be excluded from reported bands
    ASSERT_EQ(result.bands.size(), 4u);
    EXPECT_EQ(result.bands[0].name, "Red");
    EXPECT_EQ(result.bands[1].name, "Green");
    EXPECT_EQ(result.bands[2].name, "NIR");
    EXPECT_EQ(result.bands[3].name, "Rededge");

    // autoDetectFilter should now map R/G/N/Re from the populated bands
    auto& ve = VegetationEngine::instance();
    auto bf = ve.autoDetectFilter(rasterPath.string());
    EXPECT_EQ(bf.id, "RGNRe");
    EXPECT_EQ(bf.R, 0);
    EXPECT_EQ(bf.G, 1);
    EXPECT_EQ(bf.N, 2);
    EXPECT_EQ(bf.Re, 3);

    // getRasterInfoJson should return non-empty bands
    std::string infoJson = spm.getRasterInfoJson(rasterPath.string());
    auto info = json::parse(infoJson);
    EXPECT_EQ(info["bandCount"].get<int>(), 5);
    ASSERT_TRUE(info.contains("bands"));
    EXPECT_EQ(info["bands"].size(), 4u);
}

// Creates a 4-band UInt16 raster whose bands have the given GDAL descriptions, which no profile names but the generic 4-band
fs::path fourBandRaster(const fs::path &path, const std::vector<std::string> &names) {
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    GDALDatasetH hDs = GDALCreate(tifDrv, path.string().c_str(), 32, 32, 4, GDT_UInt16, nullptr);
    EXPECT_NE(hDs, nullptr);
    for (size_t i = 0; i < names.size(); i++) GDALSetDescription(GDALGetRasterBand(hDs, static_cast<int>(i) + 1), names[i].c_str());
    GDALClose(hDs);
    return path;
}

// The presets of a raster of the generic 4-band profile map the bands the raster has (FR-RAS-18): Green/Red/NIR/RedEdge
// has no Blue band, so no True Color preset that would show NIR as red; its Color Infrared preset maps NIR, Red and Green
TEST(multispectral, aGenericProfileHasNoTrueColorWithoutABlueBand) {
    TestArea ta(TEST_NAME);
    const fs::path raster = fourBandRaster(ta.getPath("grnr.tif"), {"Green", "Red", "NIR", "Rededge"});

    const auto info = json::parse(SensorProfileManager::instance().getRasterInfoJson(raster.string()));
    EXPECT_EQ(info["detectedSensor"], "generic-4band");
    // A neutral name: the profile does not tell the order of the bands, the descriptions do
    EXPECT_EQ(info["detectedSensorName"], "Generic 4-band");

    std::map<std::string, json> presets;
    for (const auto &p : info["availablePresets"]) presets[p["id"]] = p;
    EXPECT_EQ(presets.count("true-color"), 0u);
    ASSERT_EQ(presets.count("false-color-ir"), 1u);
    EXPECT_EQ(presets["false-color-ir"]["bandMapping"], json({{"r", 3}, {"g", 2}, {"b", 1}}));
    // Indices over the bands the raster has stay; NDWI and GNDVI read Green and NIR, NDVI Red and NIR
    EXPECT_EQ(presets.count("ndvi"), 1u);
    EXPECT_EQ(presets.count("gndvi"), 1u);
    // The default preset is one that exists, so the tiles do not map NIR to red
    EXPECT_EQ(info["defaultPreset"], "false-color-ir");
}

TEST(multispectral, aGenericProfileMapsItsPresetsByTheBandNames) {
    TestArea ta(TEST_NAME);
    // Blue, Green, Red, NIR in this order (what the profile assumes) and the same bands in another order
    const auto presetsOf = [&](const char *file, const std::vector<std::string> &names) {
        const auto info = json::parse(SensorProfileManager::instance().getRasterInfoJson(fourBandRaster(ta.getPath(file), names).string()));
        std::map<std::string, json> presets;
        for (const auto &p : info["availablePresets"]) presets[p["id"]] = p;
        return presets;
    };

    auto bgrn = presetsOf("bgrn.tif", {"Blue", "Green", "Red", "NIR"});
    EXPECT_EQ(bgrn["true-color"]["bandMapping"], json({{"r", 3}, {"g", 2}, {"b", 1}}));
    EXPECT_EQ(bgrn["false-color-ir"]["bandMapping"], json({{"r", 4}, {"g", 3}, {"b", 2}}));

    auto rgnb = presetsOf("nrgb.tif", {"NIR", "Red", "Green", "Blue"});
    EXPECT_EQ(rgnb["true-color"]["bandMapping"], json({{"r", 2}, {"g", 3}, {"b", 4}}));
    EXPECT_EQ(rgnb["false-color-ir"]["bandMapping"], json({{"r", 1}, {"g", 2}, {"b", 3}}));

    // Without descriptions the bands are the profile's, and so are its presets
    auto plain = presetsOf("plain.tif", {});
    EXPECT_EQ(plain["true-color"]["bandMapping"], json({{"r", 3}, {"g", 2}, {"b", 1}}));
}

// The bands of a generic profile are read by the usual names of the bands, whatever their case (FR-RAS-18)
TEST(multispectral, theBandSymbolsKnowTheUsualSynonyms) {
    EXPECT_EQ(bandSymbolOf("R"), 'R');
    EXPECT_EQ(bandSymbolOf("red"), 'R');
    EXPECT_EQ(bandSymbolOf("G"), 'G');
    EXPECT_EQ(bandSymbolOf("Green"), 'G');
    EXPECT_EQ(bandSymbolOf("b"), 'B');
    EXPECT_EQ(bandSymbolOf("BLUE"), 'B');
    EXPECT_EQ(bandSymbolOf("N"), 'N');
    EXPECT_EQ(bandSymbolOf("nir"), 'N');
    EXPECT_EQ(bandSymbolOf("Near Infrared"), 'N');
    EXPECT_EQ(bandSymbolOf("near-infrared"), 'N');
    EXPECT_EQ(bandSymbolOf("RedEdge"), 'e');
    EXPECT_EQ(bandSymbolOf("Red Edge"), 'e');
    EXPECT_EQ(bandSymbolOf("red_edge"), 'e');
    EXPECT_EQ(bandSymbolOf("RE"), 'e');
    EXPECT_EQ(bandSymbolOf("Rededge"), 'e');
    // A name that names no band a formula reads
    EXPECT_EQ(bandSymbolOf("Band 1"), 0);
    EXPECT_EQ(bandSymbolOf("Brightness"), 0);
    EXPECT_EQ(bandSymbolOf("LWIR"), 0);
    EXPECT_EQ(bandSymbolOf(""), 0);
}

// Short or spelled-out band names map the presets and the formulas like Red/Green/Blue/NIR (FR-RAS-18)
TEST(multispectral, aGenericProfileReadsTheSynonymsOfTheBandNames) {
    TestArea ta(TEST_NAME);
    const fs::path raster = fourBandRaster(ta.getPath("rgbn_short.tif"), {"R", "G", "B", "NIR"});
    const auto info = json::parse(SensorProfileManager::instance().getRasterInfoJson(raster.string()));
    std::map<std::string, json> presets;
    for (const auto &p : info["availablePresets"]) presets[p["id"]] = p;
    ASSERT_EQ(presets.count("true-color"), 1u);
    EXPECT_EQ(presets["true-color"]["bandMapping"], json({{"r", 1}, {"g", 2}, {"b", 3}}));
    EXPECT_EQ(presets["false-color-ir"]["bandMapping"], json({{"r", 4}, {"g", 1}, {"b", 2}}));
    EXPECT_EQ(presets.count("ndvi"), 1u);
    EXPECT_EQ(info["defaultPreset"], "true-color");
    // The formulas read the same bands: NDVI can be computed
    const auto bf = VegetationEngine::instance().autoDetectFilter(raster.string());
    EXPECT_EQ(bf.id, "RGBN");
    EXPECT_EQ(bf.N, 3);

    const fs::path spelled = fourBandRaster(ta.getPath("bgrn_spelled.tif"), {"blue", "GREEN", "Red", "Near Infrared"});
    const auto det = SensorProfileManager::instance().detectSensor(spelled.string());
    EXPECT_EQ(det.defaultPresetId, "true-color");
    EXPECT_EQ(det.defaultBandMapping, (BandMapping{3, 2, 1}));
    EXPECT_EQ(VegetationEngine::instance().autoDetectFilter(spelled.string()).id, "RGBN");
}

// Descriptions that name no band ("Band 1", ...) do not tell the order of the bands: the profile's presets stand, so
// the default stays True Color 3,2,1 and not the 1,2,3 of a raster without presets (FR-RAS-18)
TEST(multispectral, aGenericProfileKeepsItsPresetsWhenNoDescriptionNamesABand) {
    TestArea ta(TEST_NAME);
    const fs::path raster = fourBandRaster(ta.getPath("numbered.tif"), {"Band 1", "Band 2", "Band 3", "Band 4"});
    const auto det = SensorProfileManager::instance().detectSensor(raster.string());
    EXPECT_EQ(det.sensorId, "generic-4band");
    EXPECT_EQ(det.defaultPresetId, "true-color");
    EXPECT_EQ(det.defaultBandMapping, (BandMapping{3, 2, 1}));
    std::vector<std::string> ids;
    for (const auto &p : det.presets) ids.push_back(p.id);
    EXPECT_EQ(ids, (std::vector<std::string>{"true-color", "false-color-ir", "ndvi", "ndwi", "gndvi"}));
    // The formulas read the bands the presets assume
    EXPECT_EQ(VegetationEngine::instance().autoDetectFilter(raster.string()).id, "RGBN");
}

// A generic raster whose named bands leave no band preset gets the mapping of its colour interpretations, not 1,2,3
TEST(multispectral, aGenericProfileWithoutABandPresetFallsBackToTheColourInterpretations) {
    TestArea ta(TEST_NAME);
    const fs::path path = ta.getPath("nir_ci.tif");
    GDALDatasetH hDs = GDALCreate(GDALGetDriverByName("GTiff"), path.string().c_str(), 32, 32, 4, GDT_UInt16, nullptr);
    ASSERT_NE(hDs, nullptr);
    const GDALColorInterp interps[] = {GCI_GrayIndex, GCI_BlueBand, GCI_GreenBand, GCI_RedBand};
    for (int b = 1; b <= 4; b++) GDALSetRasterColorInterpretation(GDALGetRasterBand(hDs, b), interps[b - 1]);
    // Only NIR is named: no True Color, no Color Infrared, no index
    const char *names[] = {"NIR", "Band 2", "Band 3", "Band 4"};
    for (int b = 1; b <= 4; b++) GDALSetDescription(GDALGetRasterBand(hDs, b), names[b - 1]);
    GDALClose(hDs);

    const auto det = SensorProfileManager::instance().detectSensor(path.string());
    EXPECT_EQ(det.sensorId, "generic-4band");
    EXPECT_TRUE(det.defaultPresetId.empty());
    EXPECT_EQ(det.defaultBandMapping, (BandMapping{4, 3, 2}));
}

TEST(multispectral, defaultBandMappingFallback) {
    TestArea ta(TEST_NAME);
    // Create a simple raster file for fallback mapping test
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    fs::path rasterPath = ta.getPath("fallback_test.tif");
    GDALDatasetH hDs = GDALCreate(tifDrv, rasterPath.string().c_str(), 100, 100, 3, GDT_Byte, nullptr);
    ASSERT_NE(hDs, nullptr);
    GDALClose(hDs);

    auto& spm = SensorProfileManager::instance();
    EXPECT_EQ(spm.getDefaultBandMapping(rasterPath.string()), (BandMapping{1, 2, 3}));
}

// ============================================================
// Colormap Tests
// ============================================================

TEST(multispectral, applyColormapNodata) {
    auto& ve = VegetationEngine::instance();

    // The limits of the range and two values inside it, then nodata
    std::vector<float> values = {-1.0f, 0.0f, 0.5f, 1.0f, -9999.0f};
    float nodata = -9999.0f;
    std::vector<uint8_t> rgba(values.size() * 4);

    const auto* cmap = ve.getColormap("rdylgn");
    ASSERT_NE(cmap, nullptr);
    ve.applyColormap(values.data(), rgba.data(), values.size(), *cmap, {-1.0f, 1.0f, nodata});

    for (size_t i = 0; i < values.size(); i++)
        EXPECT_EQ(rgba[i * 4 + 3], values[i] == nodata ? 0 : 255) << values[i];
}

// ============================================================
// Merge Multispectral Tests
// ============================================================

TEST(multispectral, validateMergeTooFewFiles) {
    std::vector<std::string> inputs = {"single.tif"};
    auto result = validateMergeMultispectral(inputs);
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.errors.empty());
}

// The second file of a merge must have the CRS, the size and the data type of the first
TEST(multispectral, validateMergeRefusesAFileThatDiffersFromTheFirst) {
    TestArea ta(TEST_NAME);
    testutils::GeoRasterSpec reference;
    reference.width = reference.height = 100;
    reference.bands = 1;
    reference.type = GDT_UInt16;
    reference.epsg = 4326;
    reference.originX = 0.0;
    reference.originY = 50.0;
    reference.pixelSize = 0.001;
    const std::string first = testutils::createGeoRaster(ta.getPath("first.tif"), reference).string();

    struct Case {
        const char *name;
        int epsg;
        int size;
        GDALDataType type;
        const char *error; // a part of the message, nullptr when the files can be merged
    };
    const Case cases[] = {
        {"same", 4326, 100, GDT_UInt16, nullptr},
        {"crs", 32632, 100, GDT_UInt16, "CRS"},
        {"size", 4326, 200, GDT_UInt16, "Dimension"},
        {"type", 4326, 100, GDT_Float32, "Data type"},
    };
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        testutils::GeoRasterSpec spec = reference;
        spec.epsg = c.epsg;
        spec.width = spec.height = c.size;
        spec.type = c.type;
        const std::string second = testutils::createGeoRaster(ta.getPath(std::string(c.name) + ".tif"), spec).string();

        const auto result = validateMergeMultispectral({first, second});
        EXPECT_EQ(result.ok, c.error == nullptr);
        if (c.error == nullptr) {
            EXPECT_TRUE(result.errors.empty()) << result.errors.front();
            EXPECT_EQ(result.summary.totalBands, 2);
            continue;
        }
        bool found = false;
        for (const auto &error : result.errors)
            if (error.find(c.error) != std::string::npos) found = true;
        EXPECT_TRUE(found) << "no error about: " << c.error;
    }
}

// The raster helper reads the bands (a user's files) and merges them: one run for what they are and
// one for the merge, one for a preview; the host makes no copy of them
TEST(multispectral, theBandsAreReadAndMergedInTheHelper) {
    class Operations : public testutils::RealRasterHelper {
    public:
        json operate(const char* op, const fs::path& path, const fs::path& out, const json& params,
                     const raster::ProgressCallback& progress) override {
            ran.emplace_back(op);
            return RealRasterHelper::operate(op, path, out, params, progress);
        }
        std::vector<std::string> ran;
    } helper;
    const raster::ScopedRasterHelper installed(helper);

    TestArea ta(TEST_NAME, true);
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    double gt[6] = {0, 0.001, 0, 50, 0, -0.001};
    const char* proj = "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM[\"Greenwich\",0],UNIT[\"degree\",0.0174532925199433]]";
    std::vector<std::string> inputs;
    for (int i = 0; i < 3; i++) {
        fs::path bandPath = ta.getPath("band" + std::to_string(i + 1) + ".tif");
        GDALDatasetH hDs = GDALCreate(tifDrv, bandPath.string().c_str(), 50, 50, 1, GDT_UInt16, nullptr);
        ASSERT_NE(hDs, nullptr);
        ASSERT_EQ(GDALSetGeoTransform(hDs, gt), CE_None);
        ASSERT_EQ(GDALSetProjection(hDs, proj), CE_None);
        GDALSetDescription(GDALGetRasterBand(hDs, 1), ("B" + std::to_string(i + 1)).c_str());
        std::vector<uint16_t> data(50 * 50, static_cast<uint16_t>((i + 1) * 1000));
        ASSERT_EQ(GDALRasterIO(GDALGetRasterBand(hDs, 1), GF_Write, 0, 0, 50, 50, data.data(), 50, 50, GDT_UInt16, 0, 0),
                  CE_None);
        GDALClose(hDs);
        inputs.push_back(bandPath.string());
    }

    const fs::path outputPath = ta.getPath("merged.tif");
    ASSERT_NO_THROW(mergeMultispectral(inputs, outputPath.string()));
    EXPECT_EQ(helper.ran, (std::vector<std::string>{raster::op::kRasterShapes, raster::op::kMergeBands}));
    GDALDatasetH hOut = GDALOpen(outputPath.string().c_str(), GA_ReadOnly);
    ASSERT_NE(hOut, nullptr);
    EXPECT_EQ(GDALGetRasterCount(hOut), 3);
    EXPECT_STREQ(GDALGetDescription(GDALGetRasterBand(hOut, 3)), "B3") << "the names the bands give";
    GDALClose(hOut);

    helper.ran.clear();
    uint8_t* buffer = nullptr;
    int size = 0;
    previewMergeMultispectral(inputs, {1, 2, 3}, 64, &buffer, &size);
    ASSERT_NE(buffer, nullptr);
    EXPECT_GT(size, 12);
    EXPECT_EQ(std::memcmp(buffer, "RIFF", 4), 0);
    VSIFree(buffer);
    EXPECT_EQ(helper.ran, (std::vector<std::string>{raster::op::kMergePreview}));
}

TEST(multispectral, multibandWarning) {
    TestArea ta(TEST_NAME);

    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    double gt[6] = {0, 1.0, 0, 100, 0, -1.0};
    const char* proj = "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM[\"Greenwich\",0],UNIT[\"degree\",0.0174532925199433]]";

    fs::path band1Path = ta.getPath("multi_3band.tif");
    fs::path band2Path = ta.getPath("multi_single.tif");

    // First file has 3 bands (should generate warning)
    {
        GDALDatasetH hDs = GDALCreate(tifDrv, band1Path.string().c_str(), 50, 50, 3, GDT_UInt16, nullptr);
        GDALSetGeoTransform(hDs, gt);
        GDALSetProjection(hDs, proj);
        GDALClose(hDs);
    }
    {
        GDALDatasetH hDs = GDALCreate(tifDrv, band2Path.string().c_str(), 50, 50, 1, GDT_UInt16, nullptr);
        GDALSetGeoTransform(hDs, gt);
        GDALSetProjection(hDs, proj);
        GDALClose(hDs);
    }

    auto result = validateMergeMultispectral({band1Path.string(), band2Path.string()});
    EXPECT_TRUE(result.ok);  // Multi-band is a warning, not an error
    EXPECT_FALSE(result.warnings.empty());
    EXPECT_EQ(result.summary.totalBands, 4);  // 3 + 1
}

// ============================================================
// C API Tests
// ============================================================

// Helper: create a georeferenced multi-band GeoTIFF with pixel data
static fs::path createGeoRaster(TestArea& ta, const std::string& name,
                                 int width, int height, int nBands,
                                 GDALDataType dt) {
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    fs::path rasterPath = ta.getPath(name);
    GDALDatasetH hDs = GDALCreate(tifDrv, rasterPath.string().c_str(),
                                   width, height, nBands, dt, nullptr);
    // Set geotransform in EPSG:4326 (WGS84)
    double gt[6] = {11.0, 0.0001, 0, 46.0, 0, -0.0001};
    GDALSetGeoTransform(hDs, gt);
    GDALSetProjection(hDs, "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\","
                      "SPHEROID[\"WGS 84\",6378137,298.257223563]],"
                      "PRIMEM[\"Greenwich\",0],"
                      "UNIT[\"degree\",0.0174532925199433]]");

    // Fill bands with distinguishable values
    for (int b = 1; b <= nBands; b++) {
        GDALRasterBandH hBand = GDALGetRasterBand(hDs, b);
        if (dt == GDT_UInt16) {
            std::vector<uint16_t> data(width * height, static_cast<uint16_t>(b * 1000));
            GDALRasterIO(hBand, GF_Write, 0, 0, width, height,
                         data.data(), width, height, GDT_UInt16, 0, 0);
        } else {
            std::vector<uint8_t> data(width * height, static_cast<uint8_t>(b * 50));
            GDALRasterIO(hBand, GF_Write, 0, 0, width, height,
                         data.data(), width, height, GDT_Byte, 0, 0);
        }
    }
    GDALClose(hDs);
    return rasterPath;
}

// The deepest zoom of the COG of a raster and the range of its tiles there, from a tiler that is
// closed on return: a forced tile makes the COG again, and Windows replaces no file a tiler
// holds open
std::pair<int, BoundingBox<Projected2Di>> deepestTilesOf(const fs::path& raster) {
    const auto tiler = TilerHelper::tilerFor(raster, "", 256, false);
    const int z = tiler->getMinMaxZ().max;
    return {z, tiler->getMinMaxCoordsForZ(z)};
}

TEST(multispectral, cApiMemoryTileEx) {
    TestArea ta(TEST_NAME);
    fs::path rasterPath = createGeoRaster(ta, "ms5_capi.tif", 256, 256, 5, GDT_UInt16);

    const auto [zoom, bounds] = deepestTilesOf(rasterPath);

    uint8_t* outBuffer = nullptr;
    int outBufferSize = 0;
    DDBErr err = DDBMemoryTileEx(rasterPath.string().c_str(),
                                  zoom, bounds.min.x, bounds.min.y,
                                  256, false, true, nullptr,
                                  nullptr, "3,2,1", nullptr, nullptr, nullptr, nullptr,
                                  &outBuffer, &outBufferSize);

    ASSERT_EQ(err, DDBERR_NONE) << "DDBMemoryTileEx failed with valid tile coords: " << DDBGetLastError();
    EXPECT_NE(outBuffer, nullptr);
    EXPECT_GT(outBufferSize, 0);
    if (outBuffer) DDBVSIFree(outBuffer);
}

// ============================================================
// Merge GPS Preservation Tests
// ============================================================

TEST(multispectral, mergePreservesGpsFromExif) {
    TestArea ta(TEST_NAME, true);

    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    ASSERT_NE(tifDrv, nullptr);

    // Create two single-band TIFFs WITHOUT geotransform/CRS (like camera bands)
    std::vector<std::string> inputs;
    for (int i = 0; i < 3; i++) {
        fs::path bandPath = ta.getPath("gps_band" + std::to_string(i + 1) + ".tif");
        GDALDatasetH hDs = GDALCreate(tifDrv, bandPath.string().c_str(), 50, 50, 1, GDT_UInt16, nullptr);
        ASSERT_NE(hDs, nullptr);
        std::vector<uint16_t> data(50 * 50, static_cast<uint16_t>((i + 1) * 1000));
        GDALRasterIO(GDALGetRasterBand(hDs, 1), GF_Write, 0, 0, 50, 50,
                     data.data(), 50, 50, GDT_UInt16, 0, 0);
        GDALClose(hDs);
        inputs.push_back(bandPath.string());
    }

    // Write GPS coordinates to all source files
    double srcLat = 45.4642;
    double srcLon = 9.1900;
    double srcAlt = 120.5;
    for (const auto &p : inputs) {
        ExifEditor editor(p);
        ASSERT_TRUE(editor.SetGPS(srcLat, srcLon, srcAlt).empty());
    }

    // Verify GPS was written to sources
    {
        const auto parser = readExifParser(inputs[0]);
        ASSERT_NE(parser, nullptr);
        GeoLocation geo;
        ASSERT_TRUE(parser->extractGeo(geo));
        EXPECT_NEAR(geo.latitude, srcLat, 0.001);
    }

    // Merge
    fs::path outputPath = ta.getPath("merged_gps.tif");
    EXPECT_NO_THROW(mergeMultispectral(inputs, outputPath.string()));
    EXPECT_TRUE(fs::exists(outputPath));

    // Verify GPS is preserved in output
    const auto outParser = readExifParser(outputPath);
    ASSERT_NE(outParser, nullptr);
    GeoLocation outGeo;
    ASSERT_TRUE(outParser->extractGeo(outGeo));
    EXPECT_NEAR(outGeo.latitude, srcLat, 0.001);
    EXPECT_NEAR(outGeo.longitude, srcLon, 0.001);
    EXPECT_NEAR(outGeo.altitude, srcAlt, 1.0);
}

// ============================================================
// Band Alignment Detection Tests
// ============================================================

// The shift between the bands of one capture of each camera, in pixels: from the principal points, or from the relative
// optical centres of the cameras of DJI
TEST(multispectral, detectAlignmentOfTheCamerasWithSeveralSensors) {
    TestArea ta(TEST_NAME);
    struct Capture {
        const char *camera;
        std::string folder; // under test_data/multispectral
        std::vector<std::string> bands;
        double minShift, maxShift; // around the largest shift of its bands
        const char *source;
    };
    const Capture captures[] = {
        {"MicaSense (~19 px)", "",
         {"IMG_0180_1.tif", "IMG_0180_2.tif", "IMG_0180_3.tif", "IMG_0180_4.tif", "IMG_0180_5.tif"},
         2.0, 50.0, "PrincipalPoint"},
        {"Parrot Sequoia (~22 px)", "parrot_sequoia/",
         {"IMG_180822_135805_0467_GRE.TIF", "IMG_180822_135805_0467_RED.TIF", "IMG_180822_135805_0467_REG.TIF",
          "IMG_180822_135805_0467_NIR.TIF"},
         5.0, 50.0, "PrincipalPoint"},
        // The largest
        {"Sentera 6X (~42 px)", "sentera_6x/",
         {"IMG_0013_475_30.tif", "IMG_0013_550_20.tif", "IMG_0013_670_30.tif", "IMG_0013_715_10.tif",
          "IMG_0013_840_20.tif"},
         15.0, 100.0, "PrincipalPoint"},
        {"DJI Mavic 3 Multispectral (~24 px)", "dji/",
         {"DJI_20240525174755_0001_MS_G.TIF", "DJI_20240525174755_0001_MS_R.TIF", "DJI_20240525174755_0001_MS_RE.TIF",
          "DJI_20240525174755_0001_MS_NIR.TIF"},
         5.0, 50.0, "DJI_RelativeOpticalCenter"},
        // Its principal points are ~1.2 px apart only
        {"DJI Phantom 4 Multispectral (~12 px)", "dji_p4/",
         {"DJI_0021.TIF", "DJI_0022.TIF", "DJI_0023.TIF", "DJI_0024.TIF", "DJI_0025.TIF"},
         5.0, 50.0, "DJI_RelativeOpticalCenter"},
    };
    for (const Capture &capture : captures) {
        SCOPED_TRACE(capture.camera);
        std::vector<std::string> inputs;
        for (const auto &band : capture.bands)
            inputs.push_back(ta.downloadTestAsset(testDataUrl("multispectral/" + capture.folder + band), band).string());

        const auto alignInfo = detectBandAlignment(inputs);
        EXPECT_EQ(alignInfo.size(), inputs.size());
        int detected = 0;
        double maxShift = 0;
        for (const auto &a : alignInfo) {
            maxShift = std::max(maxShift, std::max(std::abs(a.shiftX), std::abs(a.shiftY)));
            if (!a.detected) continue;
            detected++;
            EXPECT_EQ(a.shiftSource, capture.source) << a.bandName;
        }
        EXPECT_GE(detected, 2);
        EXPECT_GT(maxShift, capture.minShift);
        EXPECT_LT(maxShift, capture.maxShift);
    }
}

TEST(multispectral, detectAlignmentNoXmpCamera) {
    TestArea ta(TEST_NAME);

    // Create two plain TIFFs without any XMP Camera metadata
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    std::vector<std::string> inputs;
    for (int i = 0; i < 2; i++) {
        fs::path p = ta.getPath("plain_" + std::to_string(i) + ".tif");
        GDALDatasetH hDs = GDALCreate(tifDrv, p.string().c_str(), 100, 100, 1, GDT_UInt16, nullptr);
        GDALClose(hDs);
        inputs.push_back(p.string());
    }

    auto alignInfo = detectBandAlignment(inputs);
    ASSERT_EQ(alignInfo.size(), 2u);
    EXPECT_FALSE(alignInfo[0].detected);
    EXPECT_FALSE(alignInfo[1].detected);
}

TEST(multispectral, detectAlignmentSingleFile) {
    TestArea ta(TEST_NAME);

    std::string baseUrl = testDataUrl("multispectral/");
    fs::path bandPath = ta.downloadTestAsset(baseUrl + "IMG_0180_1.tif", "IMG_0180_1.tif");
    std::vector<std::string> inputs = {bandPath.string()};

    auto alignInfo = detectBandAlignment(inputs);
    ASSERT_EQ(alignInfo.size(), 1u);
    // Single file: no crash, shift = 0
    EXPECT_DOUBLE_EQ(alignInfo[0].shiftX, 0.0);
    EXPECT_DOUBLE_EQ(alignInfo[0].shiftY, 0.0);
}

// ============================================================
// FR-PRC-05 / FR-PRC-14: merged camera captures
// ============================================================

namespace {

// The five bands of the MicaSense capture IMG_0180
std::vector<std::string> micaSenseBands(TestArea &ta) {
    const std::string baseUrl = testDataUrl("multispectral/");
    std::vector<std::string> inputs;
    for (int i = 1; i <= 5; i++) {
        const std::string filename = "IMG_0180_" + std::to_string(i) + ".tif";
        inputs.push_back(ta.downloadTestAsset(baseUrl + filename, filename).string());
    }
    return inputs;
}

// The four bands of the Parrot Sequoia capture IMG_180822_135805_0467 (green, near infrared, red, red edge)
std::vector<std::string> sequoiaBands(TestArea &ta) {
    const std::string baseUrl = testDataUrl("multispectral/parrot_sequoia/");
    std::vector<std::string> inputs;
    for (const char *suffix : {"_GRE.TIF", "_NIR.TIF", "_RED.TIF", "_REG.TIF"}) {
        const std::string filename = std::string("IMG_180822_135805_0467") + suffix;
        inputs.push_back(ta.downloadTestAsset(baseUrl + filename, filename).string());
    }
    return inputs;
}

std::string bandDescription(const std::string &path, int band) {
    GDALDatasetH ds = GDALOpen(path.c_str(), GA_ReadOnly);
    EXPECT_NE(ds, nullptr);
    if (!ds) return {};
    const char *d = GDALGetDescription(GDALGetRasterBand(ds, band));
    const std::string description = d ? d : "";
    GDALClose(ds);
    return description;
}

}  // namespace

TEST(multispectral, validateMicaSenseGivesOneWarningTheOutputSizeAndTheBandNames) {
    TestArea ta(TEST_NAME);
    const auto inputs = micaSenseBands(ta);

    const auto result = validateMergeMultispectral(inputs);
    ASSERT_TRUE(result.ok);

    // One warning for the five bands that have no map coordinates, not one for each of them. The
    // bands carry a GPS position, which the result gets: it is placed on the map by it
    int withoutCoordinates = 0;
    int misaligned = 0;
    for (const auto &w : result.warnings) {
        if (w.find("misalignment") != std::string::npos) misaligned++;
        EXPECT_EQ(w.find("Cannot read geotransform"), std::string::npos) << w;
        EXPECT_EQ(w.find("will not be placed on the map"), std::string::npos) << w;
        if (w == "These are camera images without map coordinates: the result is placed on the map by its GPS "
                 "position, like the source images, not as a georeferenced raster.")
            withoutCoordinates++;
    }
    EXPECT_EQ(withoutCoordinates, 1);
    // That one and the one about the misalignment of the bands
    EXPECT_EQ(misaligned, 1);
    EXPECT_EQ(result.warnings.size(), 2u);

    // The size of the merged raster: the area that the five bands cover
    EXPECT_EQ(result.summary.width, 1261);
    EXPECT_EQ(result.summary.height, 942);
    EXPECT_EQ(result.summary.sourceWidth, 1280);
    EXPECT_EQ(result.summary.sourceHeight, 960);
    EXPECT_EQ(result.summary.estimatedSize, 1261u * 942u * 5u * 2u);

    EXPECT_TRUE(result.alignment.detected);
    EXPECT_GT(result.alignment.maxShiftPixels, 2.0);
    EXPECT_TRUE(result.alignment.correctionApplied);
    ASSERT_EQ(result.alignment.bands.size(), 5u);
    const char *names[] = {"Blue", "Green", "Red", "NIR", "Red edge"};
    for (size_t i = 0; i < 5; i++) EXPECT_EQ(result.alignment.bands[i].bandName, names[i]) << i;
}

// A single-band file whose camera metadata is the XMP properties given and nothing else; with `georeferenced`, on the map
static std::string bandWithXmp(const fs::path &path, int width, int height, const std::string &properties,
                               bool georeferenced = false) {
    GDALDatasetH ds = GDALCreate(GDALGetDriverByName("GTiff"), path.string().c_str(), width, height, 1, GDT_UInt16, nullptr);
    EXPECT_NE(ds, nullptr);
    if (!ds) return path.string();
    const std::string packet =
        "<?xpacket begin=\"\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>"
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description rdf:about=\"\" xmlns:Camera=\"http://pix4d.com/camera/1.0/\""
        " xmlns:drone-dji=\"http://www.dji.com/drone-dji/1.0/\">" + properties +
        "</rdf:Description></rdf:RDF></x:xmpmeta><?xpacket end=\"w\"?>";
    char *list[2] = {const_cast<char *>(packet.c_str()), nullptr};
    EXPECT_EQ(GDALSetMetadata(ds, list, "xml:XMP"), CE_None);
    if (georeferenced) {
        double gt[6] = {11.0, 0.00001, 0, 45.0, 0, -0.00001};
        EXPECT_EQ(GDALSetGeoTransform(ds, gt), CE_None);
        EXPECT_EQ(GDALSetProjection(ds, "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM[\"Greenwich\",0],UNIT[\"degree\",0.0174532925199433]]"),
                  CE_None);
    }
    GDALClose(ds);
    return path.string();
}

// Single-band files whose camera metadata is the name and the central wavelength of the band and nothing else
static std::vector<std::string> namedBands(TestArea &ta, const std::vector<std::pair<std::string, std::string>> &bands) {
    std::vector<std::string> paths;
    for (const auto &[name, wavelength] : bands)
        paths.push_back(bandWithXmp(ta.getPath("named_" + std::to_string(paths.size()) + ".tif"), 40, 30,
                                    "<Camera:BandName>" + name + "</Camera:BandName>"
                                    "<Camera:CentralWavelength>" + wavelength + "</Camera:CentralWavelength>"));
    return paths;
}

// The shift that the cameras give crops the bands of a capture, and not bands that are on the map already: the warp
// aligns those
TEST(multispectral, georeferencedBandsAreNotShiftedIntoPlace) {
    TestArea ta(TEST_NAME, true);
    for (const bool georeferenced : {false, true}) {
        SCOPED_TRACE(georeferenced ? "georeferenced" : "camera images");
        const std::string prefix = georeferenced ? "georef_" : "camera_";
        // 3 pixels apart
        const std::vector<std::string> inputs = {
            bandWithXmp(ta.getPath(prefix + "0.tif"), 100, 100,
                        "<drone-dji:RelativeOpticalCenterX>0</drone-dji:RelativeOpticalCenterX>"
                        "<drone-dji:RelativeOpticalCenterY>0</drone-dji:RelativeOpticalCenterY>", georeferenced),
            bandWithXmp(ta.getPath(prefix + "1.tif"), 100, 100,
                        "<drone-dji:RelativeOpticalCenterX>3</drone-dji:RelativeOpticalCenterX>"
                        "<drone-dji:RelativeOpticalCenterY>0</drone-dji:RelativeOpticalCenterY>", georeferenced)};
        const auto result = validateMergeMultispectral(inputs);
        EXPECT_TRUE(result.alignment.detected);
        EXPECT_DOUBLE_EQ(result.alignment.maxShiftPixels, 3.0);
        EXPECT_EQ(result.alignment.correctionApplied, !georeferenced);

        const fs::path output = ta.getPath(prefix + "merged.tif");
        EXPECT_NO_THROW(mergeMultispectral(inputs, output.string()));
        GDALDatasetH ds = GDALOpen(output.string().c_str(), GA_ReadOnly);
        ASSERT_NE(ds, nullptr);
        EXPECT_EQ(GDALGetRasterXSize(ds), georeferenced ? 100 : 97);
        EXPECT_EQ(GDALGetRasterYSize(ds), 100);
        GDALClose(ds);
    }
}

TEST(multispectral, validateReturnsTheBandNamesWhenNoShiftIsDetected) {
    TestArea ta(TEST_NAME);

    // Two bands of a camera that names them and gives no principal point: no shift, and the names
    // are returned all the same
    const auto inputs = namedBands(ta, {{"Green", "560"}, {"NIR", "840"}});
    const auto result = validateMergeMultispectral(inputs);
    EXPECT_TRUE(result.ok);
    EXPECT_FALSE(result.alignment.detected);
    ASSERT_EQ(result.alignment.bands.size(), 2u);
    EXPECT_EQ(result.alignment.bands[0].bandName, "Green");
    EXPECT_EQ(result.alignment.bands[0].centralWavelength, 560);
    EXPECT_EQ(result.alignment.bands[1].bandName, "NIR");
    EXPECT_EQ(result.alignment.bands[1].centralWavelength, 840);
    // Nothing crops them: the size of the bands
    EXPECT_EQ(result.summary.width, 40);
    EXPECT_EQ(result.summary.height, 30);
    EXPECT_EQ(result.warnings.size(), 1u);
    EXPECT_EQ(result.warnings[0],
              "These are camera images without map coordinates: the result will not be placed on the map");

    // And the merged raster names them
    const fs::path output = ta.getPath("named_merged.tif");
    mergeMultispectral(inputs, output.string());
    EXPECT_EQ(bandDescription(output.string(), 1), "Green");
    EXPECT_EQ(bandDescription(output.string(), 2), "NIR");
}

// A wavelength beyond the whole numbers of the report is none, as text that is not a number is; the largest
// one is kept
TEST(multispectral, aCentralWavelengthThatIsTooLargeIsIgnored) {
    TestArea ta(TEST_NAME);
    const auto bands = detectBandAlignment(namedBands(
        ta, {{"Green", "1e300"}, {"NIR", "2147483648"}, {"Red", "2147483647"}, {"Blue", "475.9"}}));
    ASSERT_EQ(bands.size(), 4u);
    EXPECT_EQ(bands[0].centralWavelength, 0);
    EXPECT_FALSE(bands[0].isThermal);
    EXPECT_EQ(bands[1].centralWavelength, 0);
    EXPECT_EQ(bands[2].centralWavelength, 2147483647);
    EXPECT_EQ(bands[3].centralWavelength, 475);
    EXPECT_EQ(bands[0].bandName, "Green");
}

TEST(multispectral, validateNamesTheFilesThatHaveNoMapCoordinatesAmongOthersThatHaveThem) {
    TestArea ta(TEST_NAME);

    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    const double gt[6] = {11.0, 0.00001, 0, 45.0, 0, -0.00001};
    const char *proj = "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM[\"Greenwich\",0],UNIT[\"degree\",0.0174532925199433]]";
    std::vector<std::string> inputs;
    for (int i = 0; i < 3; i++) {
        const fs::path p = ta.getPath("mixed_" + std::to_string(i) + ".tif");
        GDALDatasetH ds = GDALCreate(tifDrv, p.string().c_str(), 20, 20, 1, GDT_UInt16, nullptr);
        ASSERT_NE(ds, nullptr);
        if (i != 2) {
            GDALSetGeoTransform(ds, gt);
            GDALSetProjection(ds, proj);
        }
        GDALClose(ds);
        inputs.push_back(p.string());
    }
    const auto result = validateMergeMultispectral(inputs);
    int mentions = 0;
    for (const auto &w : result.warnings)
        if (w.find("map coordinates") != std::string::npos) {
            mentions++;
            EXPECT_EQ(w, "1 of 3 files have no map coordinates, the others do: mixed_2.tif");
        }
    EXPECT_EQ(mentions, 1);
}

namespace {

// Two UInt16 bands with neither a geotransform nor a CRS (camera images), which carry the GPS
// position of the capture
std::vector<std::string> cameraBandsWithGps(TestArea &ta) {
    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    std::vector<std::string> inputs;
    for (int i = 0; i < 2; i++) {
        const fs::path p = ta.getPath("gps_cam_" + std::to_string(i) + ".tif");
        GDALDatasetH ds = GDALCreate(tifDrv, p.string().c_str(), 20, 20, 1, GDT_UInt16, nullptr);
        EXPECT_NE(ds, nullptr);
        GDALClose(ds);
        EXPECT_TRUE(ExifEditor(p.string()).SetGPS(45.4642, 9.19, 120.5).empty());
        inputs.push_back(p.string());
    }
    return inputs;
}

}  // namespace

// FR-PRC-05 gives the result of camera images the GPS position of the first band: the warning says
// it is placed on the map by it, not that it is not placed
TEST(multispectral, validateSaysCameraImagesWithGpsArePlacedByTheirGpsPosition) {
    TestArea ta(TEST_NAME, true);
    const auto result = validateMergeMultispectral(cameraBandsWithGps(ta));
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.warnings.size(), 1u);
    EXPECT_EQ(result.warnings[0],
              "These are camera images without map coordinates: the result is placed on the map by its GPS "
              "position, like the source images, not as a georeferenced raster.");
}

TEST(multispectral, mergeOfAMicaSenseCaptureKeepsItsCameraMetadataAndNamesItsBands) {
    TestArea ta(TEST_NAME, true);
    const auto inputs = micaSenseBands(ta);
    const fs::path output = ta.getPath("IMG_0180_merged.tif");
    mergeMultispectral(inputs, output.string());

    // The bands are named as the camera names them
    const char *names[] = {"Blue", "Green", "Red", "NIR", "Red edge"};
    for (int i = 0; i < 5; i++) EXPECT_EQ(bandDescription(output.string(), i + 1), names[i]) << i;

    // The camera, the time and the position of the capture
    const auto parser = readExifParser(output);
    ASSERT_NE(parser, nullptr);
    EXPECT_EQ(parser->extractMake(), "MicaSense");
    EXPECT_EQ(parser->extractModel(), "RedEdge-M");
    // The camera writes UTC in its EXIF date and time (12:08:24), not the time of Poland, where it flew
    EXPECT_DOUBLE_EQ(parser->extractCaptureTime(), 1534939704000.0);
    GeoLocation geo;
    ASSERT_TRUE(parser->extractGeo(geo));
    EXPECT_NEAR(geo.latitude, 50.9805, 0.001);
    EXPECT_NEAR(geo.longitude, 21.4302, 0.001);
    EXPECT_NEAR(geo.altitude, 294.979, 1.0);

    // So that it is indexed as the band is: a georeferenced image with a footprint, which is what
    // the Hub offers Plant Health on
    Entry entry;
    parseEntry(output, ta.getFolder(), entry, false);
    EXPECT_EQ(entry.type, EntryType::GeoImage);
    EXPECT_FALSE(entry.polygon_geom.empty());
    EXPECT_EQ(entry.properties.value("make", ""), "MicaSense");
    EXPECT_EQ(entry.properties.value("model", ""), "RedEdge-M");
    EXPECT_EQ(entry.properties.value("sensor", ""), "micasense rededge-m");
    EXPECT_EQ(entry.properties.value("width", 0), 1261);
    EXPECT_EQ(entry.properties.value("height", 0), 942);
}

TEST(multispectral, mergeOfASequoiaCaptureKeepsItsCameraOrientation) {
    TestArea ta(TEST_NAME, true);
    const auto inputs = sequoiaBands(ta);
    const fs::path output = ta.getPath("IMG_180822_135805_0467_merged.tif");
    mergeMultispectral(inputs, output.string());

    const char *names[] = {"Green", "NIR", "Red", "Red edge"};
    for (int i = 0; i < 4; i++) EXPECT_EQ(bandDescription(output.string(), i + 1), names[i]) << i;

    Entry entry;
    parseEntry(output, ta.getFolder(), entry, false);
    EXPECT_EQ(entry.type, EntryType::GeoImage);
    EXPECT_FALSE(entry.polygon_geom.empty());
    EXPECT_EQ(entry.properties.value("make", ""), "Parrot");
    EXPECT_EQ(entry.properties.value("model", ""), "Sequoia");
    EXPECT_TRUE(entry.properties.value("hasCameraOrientation", false));
    EXPECT_NEAR(entry.properties.value("cameraYaw", 0.0), -57.31, 0.01);
    // The camera writes the pitch of a camera fixed to the airframe (28.40, 0 is the nadir) and a roll to the left
    EXPECT_NEAR(entry.properties.value("cameraPitch", 0.0), 28.40 - 90.0, 0.01);
    EXPECT_NEAR(entry.properties.value("cameraRoll", 0.0), -1.06, 0.01);
    EXPECT_EQ(entry.properties.value("cameraRollAxis", ""), "forward");
}

// A photo that is one band of a capture has the band the camera names and its wavelength, and the sensor of its
// camera as before; the file that merges the bands names several, so it has none
TEST(multispectral, aBandOfACaptureHasItsBandAndAMergedCaptureHasNone) {
    TestArea ta(TEST_NAME, true);

    struct Expected { const char *name; double wavelength; };
    const Expected micaSense[] = {{"Blue", 475}, {"Green", 560}, {"Red", 668}, {"NIR", 840}, {"Red edge", 717}};
    const auto inputs = micaSenseBands(ta);
    for (size_t i = 0; i < inputs.size(); i++) {
        Entry entry;
        parseEntry(inputs[i], ta.getFolder(), entry, false);
        EXPECT_EQ(entry.properties.value("bandName", ""), micaSense[i].name) << i;
        EXPECT_DOUBLE_EQ(entry.properties.value("centralWavelength", 0.0), micaSense[i].wavelength) << i;
        EXPECT_EQ(entry.properties.value("sensor", ""), "micasense rededge-m") << i;
    }

    const Expected sequoia[] = {{"Green", 550}, {"NIR", 790}, {"Red", 660}, {"Red edge", 735}};
    const auto sequoiaInputs = sequoiaBands(ta);
    for (size_t i = 0; i < sequoiaInputs.size(); i++) {
        Entry entry;
        parseEntry(sequoiaInputs[i], ta.getFolder(), entry, false);
        EXPECT_EQ(entry.properties.value("bandName", ""), sequoia[i].name) << i;
        EXPECT_DOUBLE_EQ(entry.properties.value("centralWavelength", 0.0), sequoia[i].wavelength) << i;
        EXPECT_EQ(entry.properties.value("sensor", ""), "parrot sequoia") << i;
    }

    const fs::path merged = ta.getPath("IMG_0180_merged.tif");
    mergeMultispectral(inputs, merged.string());
    Entry mergedEntry;
    parseEntry(merged, ta.getFolder(), mergedEntry, false);
    EXPECT_FALSE(mergedEntry.properties.contains("bandName"));
    EXPECT_FALSE(mergedEntry.properties.contains("centralWavelength"));
    EXPECT_EQ(mergedEntry.properties.value("sensor", ""), "micasense rededge-m");
}

TEST(multispectral, mergeOfGeoreferencedBandsKeepsTheirGeoreferenceAndNamesTheBandsTheyName) {
    TestArea ta(TEST_NAME, true);

    GDALDriverH tifDrv = GDALGetDriverByName("GTiff");
    const double gt[6] = {11.0, 0.00001, 0, 45.0, 0, -0.00001};
    const char *proj = "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM[\"Greenwich\",0],UNIT[\"degree\",0.0174532925199433]]";
    std::vector<std::string> inputs;
    for (int i = 0; i < 2; i++) {
        const fs::path p = ta.getPath("geo_" + std::to_string(i) + ".tif");
        GDALDatasetH ds = GDALCreate(tifDrv, p.string().c_str(), 30, 30, 1, GDT_UInt16, nullptr);
        ASSERT_NE(ds, nullptr);
        GDALSetGeoTransform(ds, gt);
        GDALSetProjection(ds, proj);
        GDALSetDescription(GDALGetRasterBand(ds, 1), i == 0 ? "Red" : "NIR");
        GDALClose(ds);
        inputs.push_back(p.string());
    }
    const fs::path output = ta.getPath("geo_merged.tif");
    mergeMultispectral(inputs, output.string());

    GDALDatasetH ds = GDALOpen(output.string().c_str(), GA_ReadOnly);
    ASSERT_NE(ds, nullptr);
    double out[6];
    ASSERT_EQ(GDALGetGeoTransform(ds, out), CE_None);
    EXPECT_DOUBLE_EQ(out[0], 11.0);
    EXPECT_DOUBLE_EQ(out[1], 0.00001);
    EXPECT_DOUBLE_EQ(out[3], 45.0);
    EXPECT_DOUBLE_EQ(out[5], -0.00001);
    GDALClose(ds);
    EXPECT_EQ(bandDescription(output.string(), 1), "Red");
    EXPECT_EQ(bandDescription(output.string(), 2), "NIR");
}

TEST(multispectral, aFailedMergeOfACameraCaptureLeavesTheExistingOutputAsItWas) {
    TestArea ta(TEST_NAME, true);
    auto inputs = micaSenseBands(ta);
    const fs::path output = ta.getPath("existing.tif");
    {
        std::ofstream f(output, std::ios::binary);
        f << "existing";
    }
    // The last band is not an image: the merge fails after the others were read
    const fs::path notAnImage = ta.getPath("band_5.tif");
    {
        std::ofstream f(notAnImage, std::ios::binary);
        f << "not a tiff";
    }
    inputs[4] = notAnImage.string();
    EXPECT_ANY_THROW(mergeMultispectral(inputs, output.string(), true));
    std::ifstream f(output, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    EXPECT_EQ(content, "existing");
}

}  // namespace

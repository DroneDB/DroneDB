/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The statistics of a vegetation index of a multispectral orthophoto whose alpha band GDAL does not take as the
// mask of the other bands (the last of 6 Float32 bands, as ODM writes it). DDBGetRasterMetadata samples the raster
// at 512 x 512 at most, so it reads the overviews of a large COG. GDAL's COG driver, and the builds of libddb
// before their alpha band masked the overviews, resampled such an alpha as data: it rang along the edge of the
// footprint (below 0, between 0 and 255, above 255) and the bands averaged the zeros under the transparent pixels
// into the opaque ones. Every pixel whose alpha was not exactly 0 counted, so the index had a false peak near 0
// and extremes far outside its range. The statistics count only the pixels the raster shows fully opaque, which
// makes those of the COGs already built right, and a COG built now has no partly transparent pixel there.

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "cog.h"
#include "ddb.h"
#include "fs.h"
#include "gdal_inc.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "raster_source.h"
#include "raster_stats.h"
#include "raster_test_utils.h"
#include "raster_utils.h"
#include "tilers_raster.h"
#include "test.h"
#include "testarea.h"

namespace {

using namespace ddb;

// The side of the multispectral raster: large enough for overviews below the 512 pixels the statistics read
constexpr int kSide = 2048;

// The disc of canopy of the multispectral raster (its alpha is 255 there, 0 elsewhere)
bool insideCanopy(int x, int y) {
    const double c = kSide / 2.0, r = kSide * 0.4;
    const double dx = x + 0.5 - c, dy = y + 0.5 - c;
    return dx * dx + dy * dy <= r * r;
}

// The reflectance of the canopy in band 1 .. 5 (red, green, blue, NIR, red edge), a little different from pixel to
// pixel: from base[band] to base[band] + 0.009
const double kBase[] = {0.0, 0.06, 0.09, 0.05, 0.45, 0.3};

// The pixels of the canopy
uint64_t canopyPixels() {
    uint64_t n = 0;
    for (int y = 0; y < kSide; y++)
        for (int x = 0; x < kSide; x++)
            n += insideCanopy(x, y) ? 1 : 0;
    return n;
}

// A disc of canopy in a transparent square: 6 Float32 bands (red, green, blue, NIR, red edge, and an alpha of
// 0 / 255) of kSide x kSide pixels in UTM 32N
fs::path writeMultispectral(const fs::path& path) {
    testutils::GeoRasterSpec spec;
    spec.width = spec.height = kSide;
    spec.bands = 6;
    spec.type = GDT_Float32;
    spec.epsg = 32632;
    spec.originX = 500000.0;
    spec.originY = 5000000.0;
    spec.pixelSize = 0.05;
    spec.alphaBand = true;
    spec.bandNames = {"Red", "Green", "Blue", "NIR", "Rededge"};
    spec.alphaValue = [](int x, int y) { return insideCanopy(x, y) ? 255.0 : 0.0; };
    // 0 under the transparent pixels, as ODM writes them
    spec.value = [](int band, int x, int y) {
        return insideCanopy(x, y) ? kBase[band] + 0.01 * ((x * 7 + y * 13 + band * 5) % 11) / 10.0 : 0.0;
    };
    return testutils::createGeoRaster(path, spec);
}

// The COG GDAL's COG driver writes with its defaults (cubic overviews, the alpha resampled as data), as the
// builds before wrote the overviews of such a raster
fs::path gdalCog(const fs::path& source, const fs::path& cog) {
    GDALDatasetH in = GDALOpen(io::toUtf8(source).c_str(), GA_ReadOnly);
    EXPECT_NE(in, nullptr);
    char* argv[] = {const_cast<char*>("-of"), const_cast<char*>("COG"), nullptr};
    GDALTranslateOptions* options = GDALTranslateOptionsNew(argv, nullptr);
    GDALDatasetH out = GDALTranslate(io::toUtf8(cog).c_str(), in, options, nullptr);
    EXPECT_NE(out, nullptr);
    GDALTranslateOptionsFree(options);
    GDALClose(out);
    GDALClose(in);
    return cog;
}

// The statistics of `formula` over the raster (band "1" of DDBGetRasterMetadata)
json formulaStatistics(const fs::path& path, const char* formula) {
    char* out = nullptr;
    EXPECT_EQ(DDBGetRasterMetadata(io::toUtf8(path).c_str(), formula, "RGBNRe", &out), DDBERR_NONE)
        << DDBGetLastError();
    if (out == nullptr) return json();
    const json j = json::parse(out);
    DDBFree(out);
    return j["statistics"]["1"];
}

// The statistics of NDVI and SAVI of `cog` are those of the raster: the index of every pixel of the canopy is in
// a narrow range, which the averages of neighbouring pixels (the warp, the overviews) stay in
void expectStatisticsOfTheRaster(const fs::path& source, const fs::path& cog) {
    for (const char* formula : {"NDVI", "SAVI"}) {
        SCOPED_TRACE(formula);
        const json expected = formulaStatistics(source, formula);
        const json actual = formulaStatistics(cog, formula);
        ASSERT_TRUE(expected.is_object() && actual.is_object()) << actual.dump();
        const double lo = expected["min"].get<double>(), hi = expected["max"].get<double>();
        const double slack = 0.02 * (hi - lo) + 1e-3;
        EXPECT_GE(actual["min"].get<double>(), lo - slack) << actual.dump();
        EXPECT_LE(actual["max"].get<double>(), hi + slack) << actual.dump();
        EXPECT_NEAR(actual["mean"].get<double>(), expected["mean"].get<double>(), slack);
        // The histogram spans the values of the canopy, not a false peak near 0
        EXPECT_GE(actual["histogram"]["edges"].front().get<double>(), lo - slack) << actual.dump();
    }
}

class CogAlphaOverviews : public ::testing::Test {
protected:
    void SetUp() override { DDBRegisterProcess(false); }
};

TEST_F(CogAlphaOverviews, theStatisticsOfACogWithOverviewsResampledAsDataCountItsOpaquePixels) {
    TestArea ta(TEST_NAME, true);
    const fs::path source = writeMultispectral(ta.getPath("multispectral.tif"));
    expectStatisticsOfTheRaster(source, gdalCog(source, ta.getPath("gdal.cog.tif")));
}

TEST_F(CogAlphaOverviews, theStatisticsOfTheCogOfABuildAreThoseOfTheRaster) {
    TestArea ta(TEST_NAME, true);
    const fs::path source = writeMultispectral(ta.getPath("multispectral.tif"));
    const fs::path cog = ta.getPath("multispectral.cog.tif");
    ASSERT_NO_THROW(buildCog(io::toUtf8(source), io::toUtf8(cog)));
    expectStatisticsOfTheRaster(source, cog);
}

// The exact statistics of the bands of a COG whose alpha band GDAL does not take as the mask of the others count the
// pixels it shows fully opaque, not the 0 under its transparent pixels (every pixel counted, so the minimum was 0 and
// the mean a fraction of the canopy's), and so do the statistics of the stretch, read from an overview whose alpha
// rings at the edge of the canopy (below 0, between 0 and 255, above 255)
TEST_F(CogAlphaOverviews, theBandStatisticsOfACogWithOverviewsResampledAsDataCountItsOpaquePixels) {
    TestArea ta(TEST_NAME, true);
    const fs::path cog = gdalCog(writeMultispectral(ta.getPath("multispectral.tif")), ta.getPath("gdal.cog.tif"));
    const auto raster = tilers::Raster::openPrivate(cog);
    const auto source = rasterSourceOf(*raster);
    const std::vector<int> bands = {1, 2, 3, 4, 5};
    const auto exact = computeExactStatistics(*source, bands, std::nullopt);
    const uint64_t canopy = canopyPixels();
    for (size_t i = 0; i < bands.size(); i++) {
        SCOPED_TRACE("band " + std::to_string(bands[i]));
        ASSERT_TRUE(exact[i]);
        EXPECT_EQ(exact[i]->validCount, canopy);
        EXPECT_EQ(exact[i]->min, static_cast<double>(static_cast<float>(kBase[bands[i]])));
        EXPECT_LE(exact[i]->max, kBase[bands[i]] + 0.01 + 1e-6);
        EXPECT_GE(exact[i]->mean, kBase[bands[i]]);
    }

    RasterStatsProvider::instance().clear();
    // At most the 512 x 512 overview
    const auto sampled =
        RasterStatsProvider::instance().getStretchStatistics(io::toUtf8(cog), *source, bands, std::nullopt, 300000);
    RasterStatsProvider::instance().clear();
    for (size_t i = 0; i < bands.size(); i++) {
        SCOPED_TRACE("band " + std::to_string(bands[i]));
        EXPECT_TRUE(sampled[i].sampled);
        EXPECT_LT(sampled[i].validCount, uint64_t{512} * 512);
        // The cubic overview of the canopy alone stays near its values
        EXPECT_GE(sampled[i].min, kBase[bands[i]] - 0.005);
        EXPECT_LE(sampled[i].max, kBase[bands[i]] + 0.015);
    }
}

// The statistics of an area and the value info of such a COG count the pixels of the canopy alone: the area
// statistics read the band through DemContext, the value info its exact statistics
TEST_F(CogAlphaOverviews, theAreaStatisticsAndTheValueInfoOfACogCountItsOpaquePixels) {
    TestArea ta(TEST_NAME, true);
    const fs::path cog = gdalCog(writeMultispectral(ta.getPath("multispectral.tif")), ta.getPath("gdal.cog.tif"));
    const uint64_t canopy = canopyPixels();
    const std::string path = io::toUtf8(cog);

    char* out = nullptr;
    ASSERT_EQ(DDBGetRasterAreaStatsPixelEx(path.c_str(), 0, 0, kSide - 1, kSide - 1, nullptr, &out), DDBERR_NONE)
        << DDBGetLastError();
    const json area = json::parse(out);
    DDBFree(out);
    EXPECT_EQ(area["pixelCount"].get<uint64_t>(), canopy) << area.dump();
    EXPECT_GE(area["min"].get<double>(), 0.06 - 1e-6) << area.dump();
    EXPECT_GE(area["mean"].get<double>(), 0.06) << area.dump();

    out = nullptr;
    ASSERT_EQ(DDBGetRasterValueInfo(path.c_str(), &out), DDBERR_NONE) << DDBGetLastError();
    const json info = json::parse(out);
    DDBFree(out);
    EXPECT_EQ(info["validPixelCount"].get<uint64_t>(), canopy) << info.dump();
    EXPECT_GE(info["valueMin"].get<double>(), 0.06 - 1e-6) << info.dump();
}

// One rule: a fully transparent pixel never has a value; for the statistics (opaqueOnly) only a fully
// opaque one has
TEST_F(CogAlphaOverviews, thePixelsAnAlphaOrAMaskHides) {
    RasterBandNodata any;
    EXPECT_TRUE(alphaHidesPixel(0.0f, any));
    EXPECT_FALSE(alphaHidesPixel(0.3f, any));
    EXPECT_FALSE(alphaHidesPixel(255.0f, any));
    EXPECT_TRUE(maskHidesPixel(0, any));
    EXPECT_FALSE(maskHidesPixel(128, any));

    RasterBandNodata opaque;
    opaque.opaqueOnly = true;
    EXPECT_TRUE(alphaHidesPixel(0.0f, opaque));
    EXPECT_TRUE(alphaHidesPixel(-17.1f, opaque)) << "the ringing of a cubic overview below 0";
    EXPECT_TRUE(alphaHidesPixel(128.0f, opaque));
    EXPECT_TRUE(alphaHidesPixel(279.5f, opaque)) << "the ringing of a cubic overview above 255";
    EXPECT_TRUE(alphaHidesPixel(std::nanf(""), opaque));
    EXPECT_FALSE(alphaHidesPixel(255.0f, opaque));
    opaque.opaqueAlpha = 1.0;  // a Float32 alpha of 0 .. 1
    EXPECT_FALSE(alphaHidesPixel(1.0f, opaque));
    EXPECT_TRUE(alphaHidesPixel(0.5f, opaque));
    EXPECT_TRUE(maskHidesPixel(0, opaque));
    EXPECT_TRUE(maskHidesPixel(128, opaque));
    EXPECT_FALSE(maskHidesPixel(255, opaque));
}

}  // namespace

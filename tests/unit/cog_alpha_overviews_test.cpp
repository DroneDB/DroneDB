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
#include <string>

#include "cog.h"
#include "ddb.h"
#include "fs.h"
#include "gdal_inc.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "raster_test_utils.h"
#include "raster_utils.h"
#include "test.h"
#include "testarea.h"

namespace {

using namespace ddb;

// A disc of canopy in a transparent square: 6 Float32 bands (red, green, blue, NIR, red edge, and an alpha of
// 0 / 255) of 2048 x 2048 pixels in UTM 32N, large enough for overviews below the 512 pixels the statistics read
fs::path writeMultispectral(const fs::path& path) {
    testutils::GeoRasterSpec spec;
    spec.width = spec.height = 2048;
    spec.bands = 6;
    spec.type = GDT_Float32;
    spec.epsg = 32632;
    spec.originX = 500000.0;
    spec.originY = 5000000.0;
    spec.pixelSize = 0.05;
    spec.alphaBand = true;
    spec.bandNames = {"Red", "Green", "Blue", "NIR", "Rededge"};
    const double c = spec.width / 2.0, r = spec.width * 0.4;
    const auto inside = [=](int x, int y) {
        const double dx = x + 0.5 - c, dy = y + 0.5 - c;
        return dx * dx + dy * dy <= r * r;
    };
    spec.alphaValue = [=](int x, int y) { return inside(x, y) ? 255.0 : 0.0; };
    // Reflectances of a canopy, a little different from pixel to pixel; 0 under the transparent pixels, as ODM
    // writes them
    spec.value = [=](int band, int x, int y) {
        static const double base[] = {0.0, 0.06, 0.09, 0.05, 0.45, 0.3};
        return inside(x, y) ? base[band] + 0.01 * ((x * 7 + y * 13 + band * 5) % 11) / 10.0 : 0.0;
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

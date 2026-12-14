/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "test.h"
#include "testarea.h"

#include "ddb.h"
#include "gdal_inc.h"

#include "json.h"

#include <stdexcept>
#include <string>
#include <vector>

namespace {

// Create a synthetic georeferenced Float32 DEM with a linear elevation gradient
// along the X axis: value(x,y) = x (in meters). Uses WGS84 so no CRS transformation needed.
fs::path createSyntheticWedgeDem(const fs::path &rasterPath, int w, int h,
                                  double originLon, double originLat,
                                  double pixelSizeDeg) {
    GDALDriverH drv = GDALGetDriverByName("GTiff");
    if (!drv) throw std::runtime_error("No GTiff driver");

    char **opts = nullptr;
    opts = CSLSetNameValue(opts, "COMPRESS", "LZW");
    GDALDatasetH hDs = GDALCreate(drv, rasterPath.string().c_str(),
                                  w, h, 1, GDT_Float32, opts);
    CSLDestroy(opts);
    if (!hDs) throw std::runtime_error("Cannot create synthetic DEM");

    // North-up geotransform: pixel row 0 is at the top (north).
    double gt[6] = {originLon, pixelSizeDeg, 0.0,
                    originLat, 0.0, -pixelSizeDeg};
    GDALSetGeoTransform(hDs, gt);

    OGRSpatialReferenceH srs = OSRNewSpatialReference(nullptr);
    OSRImportFromEPSG(srs, 4326);
    char *wkt = nullptr;
    OSRExportToWkt(srs, &wkt);
    GDALSetProjection(hDs, wkt);
    CPLFree(wkt);
    OSRDestroySpatialReference(srs);

    std::vector<float> row(static_cast<size_t>(w));
    GDALRasterBandH band = GDALGetRasterBand(hDs, 1);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) row[x] = static_cast<float>(x); // z = x
        GDALRasterIO(band, GF_Write, 0, y, w, 1,
                     row.data(), w, 1, GDT_Float32, 0, 0);
    }

    GDALSetRasterNoDataValue(band, -9999.0);
    GDALFlushCache(hDs);
    GDALClose(hDs);
    return rasterPath;
}

// ---- DDBCalculateVolume: the volumes themselves are in geo_golden_test.cpp and dem_ground_scale_test.cpp ----

TEST(rasterVolume, cApiSmoke) {
    TestArea ta(TEST_NAME);
    const int w = 50, h = 50;
    const double originLon = 10.0;
    const double originLat = 45.0;
    const double pix = 0.0001;

    fs::path dem = createSyntheticWedgeDem(ta.getPath("dem_capi.tif"),
                                            w, h, originLon, originLat, pix);

    const double cLat = 45.0 - 25.0 * pix;
    json poly;
    poly["type"] = "Polygon";
    poly["coordinates"] = json::array({
        json::array({
            json::array({originLon + 0.001, cLat - 0.001}),
            json::array({originLon + 0.001, cLat + 0.001}),
            json::array({originLon - 0.001, cLat + 0.001}),
            json::array({originLon - 0.001, cLat - 0.001}),
            json::array({originLon + 0.001, cLat - 0.001})
        })
    });

    char *output = nullptr;
    auto err = DDBCalculateVolume(dem.string().c_str(),
                                   poly.dump().c_str(),
                                   "flat",
                                   0.0,
                                   &output);
    EXPECT_EQ(err, DDBERR_NONE);
    ASSERT_NE(output, nullptr);

    auto j = json::parse(std::string(output));
    // The wedge is 0 to 49 m high above the flat base at 0: nothing to fill
    EXPECT_GT(j["area2d"].get<double>(), 0.0);
    EXPECT_GT(j["cutVolume"].get<double>(), 0.0);
    EXPECT_DOUBLE_EQ(j["fillVolume"].get<double>(), 0.0);
    EXPECT_DOUBLE_EQ(j["netVolume"].get<double>(), j["cutVolume"].get<double>());

    DDBFree(output);
}

TEST(rasterVolume, cApiInvalidArgs) {
    char *output = nullptr;
    EXPECT_NE(DDBCalculateVolume(nullptr, "{}", "flat", 0.0, &output), DDBERR_NONE);
    EXPECT_NE(DDBCalculateVolume("foo.tif", nullptr, "flat", 0.0, &output), DDBERR_NONE);
    EXPECT_NE(DDBCalculateVolume("foo.tif", "{}", nullptr, 0.0, &output), DDBERR_NONE);
}

} // namespace

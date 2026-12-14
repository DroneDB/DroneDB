/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "test.h"
#include "align.h"
#include "gdal_inc.h"
#include "ddb.h"
#include "exceptions.h"
#include "fs.h"
#include "testarea.h"
#include "mio.h"
#include "raster_artefacts.h"
#include "raster_helper.h"
#include "real_raster_helper.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

    class AlignTest : public ::testing::Test
    {
    protected:
        void SetUp() override { DDBRegisterProcess(false); }
    };

    // Deterministic broadband pseudo-random value in [0,1) from (r,c).
    // Broadband (white-noise) content is what lets phase correlation and NCC
    // localize a shift; smooth low-frequency patterns do not.
    static double hash01(int r, int c)
    {
        uint32_t h = static_cast<uint32_t>(r) * 73856093u ^ static_cast<uint32_t>(c) * 19349663u;
        h ^= h >> 13;
        h *= 0x85ebca6bu;
        h ^= h >> 16;
        return (h & 0xFFFFFFu) / static_cast<double>(0x1000000u);
    }

    // ─── Helper: create a single-band Float32 GeoTIFF filled with a constant ──────
    static void createUniformGeoTiff(const std::string &path,
                                     int W, int H, double gt[6], float value)
    {
        GDALDriverH hDrv = GDALGetDriverByName("GTiff");
        GDALDatasetH hDs = GDALCreate(hDrv, path.c_str(), W, H, 1, GDT_Float32, nullptr);
        GDALSetGeoTransform(hDs, gt);

        OGRSpatialReferenceH hSrs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(hSrs, 32632);
        char *wkt = nullptr;
        OSRExportToWkt(hSrs, &wkt);
        GDALSetProjection(hDs, wkt);
        CPLFree(wkt);
        OSRDestroySpatialReference(hSrs);

        GDALRasterBandH hBand = GDALGetRasterBand(hDs, 1);
        std::vector<float> row(static_cast<size_t>(W), value);
        for (int r = 0; r < H; r++) {
            EXPECT_EQ(GDALRasterIO(hBand, GF_Write, 0, r, W, 1, row.data(), W, 1, GDT_Float32, 0, 0), CE_None);
        }
        GDALFlushCache(hDs);
        GDALClose(hDs);
    }

    // ─── Helper: create a synthetic GeoTIFF with rich, broadband texture ─────────
    static void createSyntheticGeoTiff(const std::string &path,
                                       int W, int H, double gt[6],
                                       bool isDem = false, int epsg = 32632)
    {
        GDALDriverH hDrv = GDALGetDriverByName("GTiff");
        GDALDatasetH hDs = GDALCreate(hDrv, path.c_str(), W, H,
                                      isDem ? 1 : 3,
                                      isDem ? GDT_Float32 : GDT_Byte, nullptr);
        GDALSetGeoTransform(hDs, gt);

        OGRSpatialReferenceH hSrs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(hSrs, epsg);
        char *wkt = nullptr;
        OSRExportToWkt(hSrs, &wkt);
        GDALSetProjection(hDs, wkt);
        CPLFree(wkt);
        OSRDestroySpatialReference(hSrs);

        int nbands = GDALGetRasterCount(hDs);
        for (int b = 1; b <= nbands; b++)
        {
            GDALRasterBandH hBand = GDALGetRasterBand(hDs, b);
            std::vector<float> row(W);
            for (int r = 0; r < H; r++)
            {
                for (int c = 0; c < W; c++)
                {
                    // Broadband noise (dominant, for phase correlation / NCC) plus a
                    // mild smooth component (widens the NCC peak for sub-pixel fit).
                    double v = 60.0 + 130.0 * hash01(r, c) + 30.0 * (std::sin(r * 0.06) + std::cos(c * 0.05));
                    row[c] = static_cast<float>(v);
                }
                EXPECT_EQ(GDALRasterIO(hBand, GF_Write, 0, r, W, 1, row.data(), W, 1, GDT_Float32, 0, 0), CE_None);
            }
        }
        GDALClose(hDs);
    }

    // The raster helper reads the rasters (a user's) and aligns them: one run for the alignment, one
    // for a validation; the host makes no copy of them, and the folder of the output gets the aligned
    // raster alone
    TEST_F(AlignTest, TheRastersAreReadAndAlignedInTheHelper)
    {
        class Operations : public testutils::RealRasterHelper
        {
          public:
            json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                         const ddb::raster::ProgressCallback &progress) override
            {
                ran.emplace_back(op);
                return RealRasterHelper::operate(op, path, out, params, progress);
            }
            std::vector<std::string> ran;
        } helper;
        const ddb::raster::ScopedRasterHelper installed(helper);

        TestArea ta(TEST_NAME, true);
        double refGt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        double srcGt[6] = {500003.0, 0.5, 0, 4999998.0, 0, -0.5};
        const auto refPath = ta.getPath("reference.tif").string();
        const auto srcPath = ta.getPath("source.tif").string();
        const fs::path out = ta.getFolder("out") / "aligned.tif";
        createSyntheticGeoTiff(refPath, 512, 512, refGt);
        createSyntheticGeoTiff(srcPath, 512, 512, srcGt);

        EXPECT_TRUE(ddb::validateAlignRaster(srcPath, refPath).ok);
        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        const auto r = ddb::alignRaster(srcPath, refPath, ddb::io::toUtf8(out), opts);
        ASSERT_TRUE(r.success);
        EXPECT_EQ(r.mode, "translation") << "the options reach the helper";
        EXPECT_NEAR(r.txMapUnits, -3.0, 1.0);
        EXPECT_EQ(helper.ran, (std::vector<std::string>{ddb::raster::op::kAlignValidation, ddb::raster::op::kAlign}));
        std::vector<fs::path> left;
        for (const auto &entry : fs::directory_iterator(out.parent_path()))
            left.push_back(entry.path());
        EXPECT_EQ(left, (std::vector<fs::path>{out})) << "the scratch rasters stay in the private folder, which goes";
    }

    // ─── Validation: different CRSs, compared after reprojection ─────────────────
    // The extent of the reference is taken into the CRS of the source before the 5% rule: two
    // rasters in different CRSs that do not meet are refused before the run, with the message of
    // the run ("Insufficient overlap after reprojection"), and two that overlap are accepted.
    // The source is in UTM 32N (EPSG:32632); the references are the same ground in UTM 33N
    // (EPSG:32633), where the eastings differ by hundreds of kilometres, so the raw extents never meet.
    TEST_F(AlignTest, ValidateDifferentCrsComparesAfterReprojection)
    {
        TestArea ta(TEST_NAME);
        // Source: 64 m x 64 m at E 500000, N 5000000 (UTM 32N, 9 E)
        double srcGt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        auto srcPath = ta.getPath("src_32632.tif").string();
        createSyntheticGeoTiff(srcPath, 128, 128, srcGt);

        // The same corner in UTM 33N (15 E central meridian)
        OGRSpatialReference utm32, utm33;
        utm32.importFromEPSG(32632);
        utm33.importFromEPSG(32633);
        utm32.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        utm33.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        std::unique_ptr<OGRCoordinateTransformation> ct(OGRCreateCoordinateTransformation(&utm32, &utm33));
        ASSERT_NE(ct, nullptr);
        double x = srcGt[0], y = srcGt[3];
        ASSERT_TRUE(ct->Transform(1, &x, &y));
        // Overlapping: a reference 1 m east of the corner of the source, 128 px of 0.5 m
        double nearGt[6] = {x + 1.0, 0.5, 0, y - 1.0, 0, -0.5};
        auto nearPath = ta.getPath("near_32633.tif").string();
        createSyntheticGeoTiff(nearPath, 128, 128, nearGt, false, 32633);
        // Disjoint: 20 km away from it
        double farGt[6] = {x + 20000.0, 0.5, 0, y + 20000.0, 0, -0.5};
        auto farPath = ta.getPath("far_32633.tif").string();
        createSyntheticGeoTiff(farPath, 128, 128, farGt, false, 32633);

        auto overlapping = ddb::validateAlignRaster(srcPath, nearPath);
        EXPECT_TRUE(overlapping.summary.crsMismatch);
        EXPECT_TRUE(overlapping.ok) << (overlapping.errors.empty() ? "" : overlapping.errors.front());
        EXPECT_GT(overlapping.summary.overlapPercent, 80.0);

        auto disjoint = ddb::validateAlignRaster(srcPath, farPath);
        EXPECT_TRUE(disjoint.summary.crsMismatch);
        EXPECT_FALSE(disjoint.ok);
        EXPECT_EQ(disjoint.summary.overlapPercent, 0.0);
        ASSERT_EQ(disjoint.errors.size(), 1u);
        EXPECT_EQ(disjoint.errors.front(), "Insufficient overlap after reprojection (0%)");
    }

    // ─── The result as the C API gives it: each value under its name ─────────────
    TEST_F(AlignTest, ResultJsonContainsRequiredFields)
    {
        ddb::AlignResult r;
        r.success = true;
        r.txMapUnits = 1.5;
        r.tyMapUnits = -0.3;
        r.thetaDeg = 0.5;
        r.scale = 1.001;
        r.shiftZ = -2.5;
        r.rmseMapUnits = 0.25;
        r.confidence = 0.75;
        r.mode = "similarity";
        const auto j = json::parse(ddb::alignResultToJson(r));
        EXPECT_EQ(j["success"], true);
        EXPECT_EQ(j["tx"], 1.5);
        EXPECT_EQ(j["ty"], -0.3);
        EXPECT_EQ(j["thetaDeg"], 0.5);
        EXPECT_EQ(j["scale"], 1.001);
        EXPECT_EQ(j["shiftZ"], -2.5);
        EXPECT_EQ(j["rmse"], 0.25);
        EXPECT_EQ(j["confidence"], 0.75);
        EXPECT_EQ(j["mode"], "similarity");
    }

    // ─── Validation: an overlap is accepted, rasters apart and a missing one are not ─
    TEST_F(AlignTest, ValidateRefusesRastersThatDoNotOverlapAndAMissingOne)
    {
        TestArea ta(TEST_NAME);
        double refGt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        double srcGt[6] = {500002.0, 0.5, 0, 4999999.0, 0, -0.5};
        double farGt[6] = {700000.0, 0.5, 0, 5200000.0, 0, -0.5};
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        const auto farPath = ta.getPath("far.tif").string();
        createSyntheticGeoTiff(refPath, 256, 256, refGt);
        createSyntheticGeoTiff(srcPath, 256, 256, srcGt);
        createSyntheticGeoTiff(farPath, 128, 128, farGt);

        const auto compatible = ddb::validateAlignRaster(srcPath, refPath);
        EXPECT_TRUE(compatible.ok);
        EXPECT_GT(compatible.summary.overlapPercent, 5.0);
        EXPECT_EQ(compatible.summary.sourceType, "ortho");

        const auto apart = ddb::validateAlignRaster(farPath, refPath);
        EXPECT_FALSE(apart.ok);
        EXPECT_FALSE(apart.errors.empty());

        EXPECT_FALSE(ddb::validateAlignRaster(ta.getPath("does_not_exist.tif").string(), refPath).ok);
    }

    // ─── Translation confidence reflects the phase-correlation peak ──
    // Rich broadband texture yields a sharp peak → confidence stays in [0,1]
    // and is clearly above zero (no longer a hardcoded constant).
    TEST_F(AlignTest, TranslationConfidenceReflectsPeak)
    {
        TestArea ta(TEST_NAME);
        double refGt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        double srcGt[6] = {500002.0, 0.5, 0, 4999999.0, 0, -0.5};

        auto refPath = ta.getPath("ref_conf.tif").string();
        auto srcPath = ta.getPath("src_conf.tif").string();
        auto outPath = ta.getPath("aligned_conf.tif").string();

        createSyntheticGeoTiff(refPath, 512, 512, refGt);
        createSyntheticGeoTiff(srcPath, 512, 512, srcGt);

        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        auto r = ddb::alignRaster(srcPath, refPath, outPath, opts);

        ASSERT_TRUE(r.success);
        EXPECT_GE(r.confidence, 0.0);
        EXPECT_LE(r.confidence, 1.0);
        EXPECT_GT(r.confidence, 0.3);
    }

    // ─── Rasters of one ground with different georeferences ──────────────────────
    // The values are functions of the ground point a pixel shows, so the source and the
    // reference show the same ground at the positions their georeferences disagree on.

    // The transform from the georeference of a raster to the ground it shows:
    // G = pivot + scale·R(theta)·(X - pivot) + shift. It is the transform that alignment
    // must find for a source with this error.
    struct GroundTransform
    {
        double scale = 1.0, thetaDeg = 0.0, shiftX = 0.0, shiftY = 0.0;
        double pivotX = 500050.0, pivotY = 4999950.0;

        void apply(double x, double y, double &gx, double &gy) const
        {
            const double t = thetaDeg * 3.14159265358979323846 / 180.0;
            const double dx = x - pivotX, dy = y - pivotY;
            gx = pivotX + scale * (std::cos(t) * dx - std::sin(t) * dy) + shiftX;
            gy = pivotY + scale * (std::sin(t) * dx + std::cos(t) * dy) + shiftY;
        }
    };

    // Value noise of the ground: hash01 on a lattice of `cell` metres, bilinearly
    // interpolated; `seed` makes another noise of the same place
    static double groundNoise(double x, double y, double cell, int seed)
    {
        const double fx = x / cell, fy = y / cell;
        const double x0 = std::floor(fx), y0 = std::floor(fy);
        const double wx = fx - x0, wy = fy - y0;
        const int ix = static_cast<int>(static_cast<long long>(x0) % 100000), iy = static_cast<int>(static_cast<long long>(y0) % 100000);
        const auto h = [&](int i, int j) { return hash01(iy + j + seed * 7919, ix + i + seed * 104729); };
        return (1 - wy) * ((1 - wx) * h(0, 0) + wx * h(1, 0)) + wy * ((1 - wx) * h(0, 1) + wx * h(1, 1));
    }

    // The elevation of a DSM at ground point (x, y): terrain sloping by 5% and 2%, wide
    // hills, a few stockpiles and the fine relief of the surface
    static double groundElevation(double x, double y)
    {
        const double ex = x - 500000.0, ey = y - 4999900.0;
        double z = 300.0 + 0.05 * ex + 0.02 * ey + 6.0 * std::sin(ex / 40.0) * std::cos(ey / 55.0);
        const double piles[4][2] = {{25, 70}, {70, 30}, {40, 25}, {80, 80}};
        for (const auto &p : piles)
            z += 4.0 * std::exp(-((ex - p[0]) * (ex - p[0]) + (ey - p[1]) * (ey - p[1])) / 30.0);
        return z + 1.5 * groundNoise(x, y, 2.0, 1) + 0.5 * groundNoise(x, y, 0.75, 2);
    }

    // The brightness of band b of an image of ground point (x, y)
    static double groundColor(double x, double y, int b)
    {
        return 40.0 + 120.0 * groundNoise(x, y, 1.0, 3) + 60.0 * groundNoise(x, y, 0.4, 4 + b);
    }

    struct GroundRaster
    {
        int size = 400;               // pixels a side
        double pixel = 0.25;          // metres
        double originX = 500000.0, originY = 5000000.0;
        GroundTransform error;        // of the georeference
        bool dem = true;              // a Float32 DSM with nodata -9999, or RGB + alpha
        double zOffset = 0.0;
        // The data: the inside of an ellipse of the pixel grid, centred at (cx, cy) with
        // radii (rx, ry) in fractions of the size; nodata (or transparent) outside it
        double cx = 0.5, cy = 0.5, rx = 0.47, ry = 0.47;
    };

    static void writeGroundRaster(const std::string &path, const GroundRaster &g)
    {
        const int bands = g.dem ? 1 : 4;
        GDALDriverH hDrv = GDALGetDriverByName("GTiff");
        GDALDatasetH hDs = GDALCreate(hDrv, path.c_str(), g.size, g.size, bands, g.dem ? GDT_Float32 : GDT_Byte, nullptr);
        double gt[6] = {g.originX, g.pixel, 0, g.originY, 0, -g.pixel};
        GDALSetGeoTransform(hDs, gt);
        OGRSpatialReferenceH hSrs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(hSrs, 32632);
        char *wkt = nullptr;
        OSRExportToWkt(hSrs, &wkt);
        GDALSetProjection(hDs, wkt);
        CPLFree(wkt);
        OSRDestroySpatialReference(hSrs);
        if (g.dem)
            GDALSetRasterNoDataValue(GDALGetRasterBand(hDs, 1), -9999.0);
        else
            GDALSetRasterColorInterpretation(GDALGetRasterBand(hDs, 4), GCI_AlphaBand);

        std::vector<std::vector<float>> rows(bands, std::vector<float>(static_cast<size_t>(g.size)));
        for (int r = 0; r < g.size; r++)
        {
            for (int c = 0; c < g.size; c++)
            {
                const double ux = (c + 0.5) / g.size - g.cx, uy = (r + 0.5) / g.size - g.cy;
                const bool inside = (ux * ux) / (g.rx * g.rx) + (uy * uy) / (g.ry * g.ry) <= 1.0;
                double gx = 0, gy = 0;
                g.error.apply(g.originX + (c + 0.5) * g.pixel, g.originY - (r + 0.5) * g.pixel, gx, gy);
                if (g.dem)
                {
                    rows[0][c] = inside ? static_cast<float>(groundElevation(gx, gy) + g.zOffset) : -9999.0f;
                }
                else
                {
                    for (int b = 0; b < 3; b++)
                        rows[b][c] = inside ? static_cast<float>(groundColor(gx, gy, b)) : 0.0f;
                    rows[3][c] = inside ? 255.0f : 0.0f;
                }
            }
            for (int b = 0; b < bands; b++)
                EXPECT_EQ(GDALRasterIO(GDALGetRasterBand(hDs, b + 1), GF_Write, 0, r, g.size, 1, rows[b].data(), g.size,
                                       1, GDT_Float32, 0, 0),
                          CE_None);
        }
        GDALClose(hDs);
    }

    // The shift that the transform gives the point (x, y)
    static void shiftAt(const GroundTransform &t, double x, double y, double &dx, double &dy)
    {
        double gx = 0, gy = 0;
        t.apply(x, y, gx, gy);
        dx = gx - x;
        dy = gy - y;
    }

    // Two DSMs of a sloping site whose data cover different areas (nodata -9999 around
    // them), the source 10.25 m east and 1.5 m north of where it belongs and 8 m higher.
    // The standardised elevation with the nodata samples in it was a picture of where
    // each DSM has data, and translation answered a shift of 0.
    TEST_F(AlignTest, TranslationOfDemsWithDifferentNodataAreas)
    {
        TestArea ta(TEST_NAME);
        GroundRaster ref;
        ref.cx = 0.45; ref.rx = 0.42; ref.ry = 0.46;
        GroundRaster src;
        src.originX += 10.25; src.originY += 1.5;
        src.error.shiftX = -10.25; src.error.shiftY = -1.5;
        src.zOffset = 8.0;
        src.cy = 0.55; src.rx = 0.48; src.ry = 0.4;
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        writeGroundRaster(refPath, ref);
        writeGroundRaster(srcPath, src);

        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        const auto r = ddb::alignRaster(srcPath, refPath, ta.getPath("out.tif").string(), opts);
        ASSERT_TRUE(r.success);
        EXPECT_NEAR(r.txMapUnits, -10.25, 0.15);
        EXPECT_NEAR(r.tyMapUnits, -1.5, 0.15);
        EXPECT_NEAR(r.shiftZ, -8.0, 0.3);
        EXPECT_GT(r.correlation, 0.5);
    }

    // The same with two RGB images with transparent borders (alpha 0)
    TEST_F(AlignTest, TranslationOfOrthosWithTransparentBorders)
    {
        TestArea ta(TEST_NAME);
        GroundRaster ref;
        ref.dem = false; ref.pixel = 0.1; ref.cx = 0.52; ref.rx = 0.4;
        GroundRaster src = ref;
        src.originX -= 3.3; src.originY += 2.1;
        src.error.shiftX = 3.3; src.error.shiftY = -2.1;
        src.cx = 0.46; src.cy = 0.53; src.ry = 0.42;
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        writeGroundRaster(refPath, ref);
        writeGroundRaster(srcPath, src);

        for (const auto mode : {ddb::AlignMode::Translation, ddb::AlignMode::Similarity})
        {
            ddb::AlignOptions opts;
            opts.mode = mode;
            opts.patchSize = 32; opts.searchRadius = 16; opts.maxPatches = 64;
            const auto r = ddb::alignRaster(srcPath, refPath, ta.getPath("out.tif").string(), opts);
            ASSERT_TRUE(r.success) << r.mode;
            EXPECT_NEAR(r.txMapUnits, 3.3, 0.1) << r.mode;
            EXPECT_NEAR(r.tyMapUnits, -2.1, 0.1) << r.mode;
            EXPECT_NEAR(r.scale, 1.0, 0.01) << r.mode;
        }
    }

    // A source resized by 5% and turned by 1 degree: similarity finds the transform, and its
    // tx, ty are the shift of the centre of the area both share, not the intercept of the
    // transform at the origin of the CRS (which is (1 - scale) times the coordinates of the
    // rasters away: hundreds of kilometres in UTM)
    TEST_F(AlignTest, SimilarityReportsTheShiftOfTheCentre)
    {
        TestArea ta(TEST_NAME);
        GroundRaster ref;
        GroundRaster src;
        src.error.scale = 0.95; src.error.thetaDeg = 1.0;
        src.error.shiftX = 4.0; src.error.shiftY = -1.0;
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        writeGroundRaster(refPath, ref);
        writeGroundRaster(srcPath, src);

        ddb::AlignOptions opts;
        opts.patchSize = 32; opts.searchRadius = 24; opts.maxPatches = 100;
        const auto r = ddb::alignRaster(srcPath, refPath, ta.getPath("out.tif").string(), opts);
        ASSERT_TRUE(r.success);
        EXPECT_EQ(r.mode, "similarity");
        EXPECT_NEAR(r.scale, 0.95, 0.005);
        EXPECT_NEAR(r.thetaDeg, 1.0, 0.15);
        double dx = 0, dy = 0;
        shiftAt(src.error, r.pivotX, r.pivotY, dx, dy);
        EXPECT_NEAR(r.txMapUnits, dx, 0.2);
        EXPECT_NEAR(r.tyMapUnits, dy, 0.2);
        EXPECT_GT(r.correlation, 0.5);
        EXPECT_GT(r.confidence, 0.1);
    }

    // Two rasters that say they show the same area and show different ground (the source
    // shows the ground 5 km away): there is no right answer, and alignment says so instead
    // of writing a raster moved by the best of the noise
    TEST_F(AlignTest, RastersOfDifferentGroundFail)
    {
        TestArea ta(TEST_NAME);
        for (const bool dem : {true, false})
        {
            GroundRaster ref;
            ref.dem = dem;
            GroundRaster src = ref;
            src.error.shiftX = 5000.0;
            src.error.shiftY = 3000.0;
            const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
            writeGroundRaster(refPath, ref);
            writeGroundRaster(srcPath, src);
            for (const auto mode : {ddb::AlignMode::Translation, ddb::AlignMode::Similarity})
            {
                ddb::AlignOptions opts;
                opts.mode = mode;
                opts.patchSize = 32; opts.searchRadius = 16; opts.maxPatches = 64;
                const auto out = ta.getPath("out.tif");
                fs::remove(out);
                try
                {
                    const auto r = ddb::alignRaster(srcPath, refPath, out.string(), opts);
                    ADD_FAILURE() << (dem ? "dem " : "ortho ") << r.mode << ": aligned by " << r.txMapUnits << ", "
                                  << r.tyMapUnits << " (correlation " << r.correlation << ")";
                }
                catch (const ddb::AppException &e)
                {
                    EXPECT_NE(std::string(e.what()).find("Alignment failed"), std::string::npos) << e.what();
                }
                EXPECT_FALSE(fs::exists(out)) << "a failed alignment writes no raster";
            }
        }
    }

    // An alignment the rasters cannot support (they show different ground, or one has nothing to match) is the
    // data's answer: an invalid argument (DDBERR_INVALIDARGS of DDBAlignRasterEx), which the log of the raster
    // helper gives as "invalid" at the INFO level, where it was "failed (internal)", a warning, as a fault is
    TEST_F(AlignTest, AnAlignmentTheRastersCannotSupportIsAnInvalidArgumentNotAnInternalFailure)
    {
        TestArea ta(TEST_NAME);
        GroundRaster ref;
        GroundRaster src = ref;
        src.error.shiftX = 5000.0;
        src.error.shiftY = 3000.0;
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        writeGroundRaster(refPath, ref);
        writeGroundRaster(srcPath, src);
        double gt[6] = {500000.0, 2.0, 0, 5000000.0, 0, -2.0};
        const auto flatRef = ta.getPath("flat-ref.tif").string(), flatSrc = ta.getPath("flat-src.tif").string();
        createSyntheticGeoTiff(flatRef, 256, 256, gt, true);
        createUniformGeoTiff(flatSrc, 256, 256, gt, 137.0f);

        struct Records
        {
            std::mutex mutex;
            std::vector<std::pair<int, std::string>> lines;
            static void collect(int level, const char *message, const char *, uint64_t, void *self)
            {
                auto *r = static_cast<Records *>(self);
                const std::lock_guard lock(r->mutex);
                const std::string text(message);
                if (text.find("align of") != std::string::npos)
                    r->lines.emplace_back(level, text);
            }
        };
        for (const auto &[source, reference, cause] :
             {std::tuple{srcPath, refPath, ""}, std::tuple{flatSrc, flatRef, "the source has nothing to match"}})
            for (const char *mode : {"similarity", "translation"})
            {
                SCOPED_TRACE(source + " " + mode);
                const auto out = ta.getPath("out.tif");
                fs::remove(out);
                DDBAlignRasterOptions options{};
                options.structSize = sizeof(options);
                char *json = nullptr;
                Records records;
                DDBSetLogCallback(&Records::collect, DDB_LOG_TRACE, &records);
                const DDBErr err =
                    DDBAlignRasterEx(source.c_str(), reference.c_str(), out.string().c_str(), mode, &options, &json);
                // Read before the next call of the C API, which clears them
                const std::string message = DDBGetLastError(), reason = DDBGetLastErrorReason();
                DDBSetLogCallback(nullptr, DDB_LOG_TRACE, nullptr);
                DDBFree(json);
                EXPECT_EQ(err, DDBERR_INVALIDARGS) << message;
                EXPECT_EQ(message.rfind("Alignment failed", 0), 0u) << message;
                EXPECT_NE(message.find(cause), std::string::npos) << message;
                EXPECT_EQ(reason, "");
                EXPECT_FALSE(fs::exists(out)) << "a failed alignment writes no raster";
                ASSERT_EQ(records.lines.size(), 1u);
                EXPECT_EQ(records.lines[0].first, DDB_LOG_INFO) << records.lines[0].second;
                EXPECT_NE(records.lines[0].second.find("failed (invalid)"), std::string::npos)
                    << records.lines[0].second;
            }
    }

    // ─── FR-PRC-17: the aligned raster is the source with another georeference ─────

    // A 5 cm RGBA raster in EPSG:32617, DEFLATE compressed, with a transparent strip on its left
    // edge; `originX` and `originY` place it
    static void createRgbaOrtho(const std::string &path, int W, int H, double originX, double originY)
    {
        GDALDriverH hDrv = GDALGetDriverByName("GTiff");
        const char *options[] = {"COMPRESS=DEFLATE", "PREDICTOR=2", nullptr};
        GDALDatasetH hDs = GDALCreate(hDrv, path.c_str(), W, H, 4, GDT_Byte, const_cast<char **>(options));
        const double gt[6] = {originX, 0.05, 0, originY, 0, -0.05};
        GDALSetGeoTransform(hDs, gt);
        OGRSpatialReferenceH hSrs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(hSrs, 32617);
        char *wkt = nullptr;
        OSRExportToWkt(hSrs, &wkt);
        GDALSetProjection(hDs, wkt);
        CPLFree(wkt);
        OSRDestroySpatialReference(hSrs);
        GDALSetRasterColorInterpretation(GDALGetRasterBand(hDs, 4), GCI_AlphaBand);

        std::vector<uint8_t> row(static_cast<size_t>(W));
        for (int b = 1; b <= 4; b++)
        {
            for (int r = 0; r < H; r++)
            {
                for (int c = 0; c < W; c++)
                {
                    // The texture is a function of the ground position, so that the source and the
                    // reference show the same ground
                    const int gr = r + static_cast<int>(std::lround((4700000.0 - originY) / 0.05));
                    const int gc = c - static_cast<int>(std::lround((originX - 500000.0) / 0.05));
                    const double v = 60.0 + 130.0 * hash01(gr + b, gc) + 30.0 * (std::sin(gr * 0.06) + std::cos(gc * 0.05));
                    row[c] = b == 4 ? (c < 12 ? 0 : 255) : static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
                }
                EXPECT_EQ(GDALRasterIO(GDALGetRasterBand(hDs, b), GF_Write, 0, r, W, 1, row.data(), W, 1, GDT_Byte, 0, 0),
                          CE_None);
            }
        }
        GDALClose(hDs);
    }

    TEST_F(AlignTest, OutputKeepsCrsPixelSizeBandsAndLosslessCompression)
    {
        TestArea ta(TEST_NAME);
        const auto refPath = ta.getPath("ref.tif").string();
        const auto srcPath = ta.getPath("src.tif").string();
        const auto outPath = ta.getPath("src_tr2.tif").string();
        // The source is 0.2 m east and 0.15 m south of the ground it shows
        createRgbaOrtho(refPath, 400, 400, 500000.0, 4700000.0);
        createRgbaOrtho(srcPath, 400, 400, 500000.2, 4699999.85);

        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        const auto r = ddb::alignRaster(srcPath, refPath, outPath, opts);
        ASSERT_TRUE(r.success);

        GDALDatasetH hOut = GDALOpen(outPath.c_str(), GA_ReadOnly);
        ASSERT_NE(hOut, nullptr);

        // The CRS of the source (not Web Mercator) and its pixel size
        OGRSpatialReferenceH expected = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(expected, 32617);
        OGRSpatialReferenceH actual = OSRNewSpatialReference(GDALGetProjectionRef(hOut));
        EXPECT_TRUE(OSRIsSame(expected, actual));
        OSRDestroySpatialReference(expected);
        OSRDestroySpatialReference(actual);
        double gt[6];
        ASSERT_EQ(GDALGetGeoTransform(hOut, gt), CE_None);
        EXPECT_NEAR(gt[1], 0.05, 1e-9);
        EXPECT_NEAR(gt[5], -0.05, 1e-9);

        // Its bands, alpha included, and a compression without loss
        EXPECT_EQ(GDALGetRasterCount(hOut), 4);
        EXPECT_EQ(GDALGetRasterDataType(GDALGetRasterBand(hOut, 1)), GDT_Byte);
        EXPECT_EQ(GDALGetRasterColorInterpretation(GDALGetRasterBand(hOut, 4)), GCI_AlphaBand);
        const char *compression = GDALGetMetadataItem(hOut, "COMPRESSION", "IMAGE_STRUCTURE");
        ASSERT_NE(compression, nullptr);
        EXPECT_STREQ(compression, "DEFLATE");

        // The transparent strip of the source is transparent in the output
        const int W = GDALGetRasterXSize(hOut), H = GDALGetRasterYSize(hOut);
        std::vector<uint8_t> alpha(static_cast<size_t>(W) * H);
        ASSERT_EQ(GDALRasterIO(GDALGetRasterBand(hOut, 4), GF_Read, 0, 0, W, H, alpha.data(), W, H, GDT_Byte, 0, 0),
                  CE_None);
        EXPECT_GT(std::count(alpha.begin(), alpha.end(), static_cast<uint8_t>(0)), 0);
        EXPECT_GT(std::count(alpha.begin(), alpha.end(), static_cast<uint8_t>(255)), W * H / 2);
        GDALClose(hOut);

        // Nothing is left beside the output
        for (const auto &entry : fs::directory_iterator(ta.getFolder()))
            EXPECT_NE(entry.path().filename().string().rfind(".align-stage-", 0), 0u) << entry.path();
    }

    // A failed alignment leaves the output that was there as it was, and an output that exists is
    // replaced only when asked
    TEST_F(AlignTest, AFailedAlignmentLeavesTheExistingOutputAsItWas)
    {
        TestArea ta(TEST_NAME);
        GroundRaster ref;
        GroundRaster src = ref;
        src.error.shiftX = 5000.0;
        src.error.shiftY = 3000.0;
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        writeGroundRaster(refPath, ref);
        writeGroundRaster(srcPath, src);
        const auto out = ta.getPath("out.tif");
        {
            std::ofstream f(out, std::ios::binary);
            f << "existing";
        }
        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        opts.patchSize = 32; opts.searchRadius = 16; opts.maxPatches = 64;
        opts.overwrite = true;
        EXPECT_THROW(ddb::alignRaster(srcPath, refPath, out.string(), opts), ddb::AppException);
        std::ifstream f(out, std::ios::binary);
        const std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        EXPECT_EQ(content, "existing");
    }

    // ─── FR-PRC-17 / F4: the Z offset keeps the data type and the size of a DEM ─────

    // A single-band DEM of `type` in EPSG:32632 on a 1 m grid: textured elevations around 1000 m
    // with a fraction that Float32 cannot hold (Float64), or whole metres (integer types), plus
    // zOffset
    static void createTypedDem(const std::string &path, int W, int H, const double gt[6], GDALDataType type,
                               double zOffset)
    {
        GDALDriverH hDrv = GDALGetDriverByName("GTiff");
        GDALDatasetH hDs = GDALCreate(hDrv, path.c_str(), W, H, 1, type, nullptr);
        GDALSetGeoTransform(hDs, const_cast<double *>(gt));
        OGRSpatialReferenceH hSrs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(hSrs, 32632);
        char *wkt = nullptr;
        OSRExportToWkt(hSrs, &wkt);
        GDALSetProjection(hDs, wkt);
        CPLFree(wkt);
        OSRDestroySpatialReference(hSrs);
        const bool integer = !GDALDataTypeIsFloating(type);
        std::vector<double> row(static_cast<size_t>(W));
        for (int r = 0; r < H; r++)
        {
            for (int c = 0; c < W; c++)
            {
                const double v = 1000.0 + 80.0 * hash01(r, c) + 20.0 * (std::sin(r * 0.06) + std::cos(c * 0.05));
                row[c] = (integer ? std::round(v) : v + 1.0e-7 * ((r * 31 + c) % 7)) + zOffset;
            }
            EXPECT_EQ(
                GDALRasterIO(GDALGetRasterBand(hDs, 1), GF_Write, 0, r, W, 1, row.data(), W, 1, GDT_Float64, 0, 0),
                CE_None);
        }
        GDALClose(hDs);
    }

    static std::vector<double> readBand(GDALDatasetH hDs)
    {
        const int W = GDALGetRasterXSize(hDs), H = GDALGetRasterYSize(hDs);
        std::vector<double> v(static_cast<size_t>(W) * H);
        EXPECT_EQ(GDALRasterIO(GDALGetRasterBand(hDs, 1), GF_Read, 0, 0, W, H, v.data(), W, H, GDT_Float64, 0, 0),
                  CE_None);
        return v;
    }

    // What an aligned DEM keeps of its source: compares every interior output pixel that falls on
    // a pixel centre of the source (moved by the reported shift) with that source pixel plus
    // `zApplied`; returns how many were compared
    static size_t expectSourcePlusZ(const std::string &srcPath, const std::string &outPath, const ddb::AlignResult &r,
                                    double zApplied, double tolerance)
    {
        GDALDatasetH hSrc = GDALOpen(srcPath.c_str(), GA_ReadOnly);
        GDALDatasetH hOut = GDALOpen(outPath.c_str(), GA_ReadOnly);
        EXPECT_NE(hSrc, nullptr);
        EXPECT_NE(hOut, nullptr);
        if (!hSrc || !hOut) return 0;
        double gs[6], go[6];
        GDALGetGeoTransform(hSrc, gs);
        GDALGetGeoTransform(hOut, go);
        const int SW = GDALGetRasterXSize(hSrc), SH = GDALGetRasterYSize(hSrc);
        const int OW = GDALGetRasterXSize(hOut), OH = GDALGetRasterYSize(hOut);
        const auto src = readBand(hSrc);
        const auto out = readBand(hOut);
        GDALClose(hSrc);
        GDALClose(hOut);
        size_t compared = 0, mismatched = 0;
        for (int i = 2; i < OH - 2; i++)
            for (int j = 2; j < OW - 2; j++)
            {
                const double x = go[0] + (j + 0.5) * go[1] - r.txMapUnits;
                const double y = go[3] + (i + 0.5) * go[5] - r.tyMapUnits;
                const double sc = (x - gs[0]) / gs[1] - 0.5, sr = (y - gs[3]) / gs[5] - 0.5;
                const double c = std::round(sc), rr = std::round(sr);
                if (std::abs(sc - c) > 1e-6 || std::abs(sr - rr) > 1e-6) continue;
                if (c < 2 || rr < 2 || c >= SW - 2 || rr >= SH - 2) continue;
                compared++;
                const double expected = src[static_cast<size_t>(rr) * SW + static_cast<size_t>(c)] + zApplied;
                const double actual = out[static_cast<size_t>(i) * OW + j];
                if (std::abs(actual - expected) > tolerance && mismatched++ < 5)
                    ADD_FAILURE() << "pixel " << i << "," << j << ": " << std::setprecision(17) << actual << " != "
                                  << expected;
            }
        EXPECT_EQ(mismatched, 0u);
        return compared;
    }

    TEST_F(AlignTest, ZOffsetOfAFloat64DemKeepsItsPrecisionAndItsSize)
    {
        TestArea ta(TEST_NAME);
        const double refGt[6] = {500000.0, 1.0, 0, 5000000.0, 0, -1.0};
        const double srcGt[6] = {500004.0, 1.0, 0, 4999997.0, 0, -1.0};
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        const auto outPath = ta.getPath("out.tif").string();
        createTypedDem(refPath, 400, 400, refGt, GDT_Float64, 0.0);
        createTypedDem(srcPath, 400, 400, srcGt, GDT_Float64, 12.25);

        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        const auto r = ddb::alignRaster(srcPath, refPath, outPath, opts);
        ASSERT_TRUE(r.success);
        ASSERT_NEAR(r.shiftZ, -12.25, 1.0);

        // Float64 still, and every sample is the source's plus the offset in double precision (a
        // Float32 sum is off by ~1e-5 at 1000 m)
        GDALDatasetH hOut = GDALOpen(outPath.c_str(), GA_ReadOnly);
        ASSERT_NE(hOut, nullptr);
        EXPECT_EQ(GDALGetRasterDataType(GDALGetRasterBand(hOut, 1)), GDT_Float64);
        const char *compression = GDALGetMetadataItem(hOut, "COMPRESSION", "IMAGE_STRUCTURE");
        ASSERT_NE(compression, nullptr);
        EXPECT_STREQ(compression, "DEFLATE");
        GDALClose(hOut);
        EXPECT_GT(expectSourcePlusZ(srcPath, outPath, r, r.shiftZ, 1e-9), 100000u);

        // Not inflated by the offset: no bigger than a fresh DEFLATE copy of the same samples (a
        // rewrite of a compressed file appends every block again, up to twice the size)
        const auto freshPath = ta.getPath("fresh.tif").string();
        {
            GDALDatasetH hSrc = GDALOpen(outPath.c_str(), GA_ReadOnly);
            ASSERT_NE(hSrc, nullptr);
            const char *args[] = {"-of", "GTiff", "-co", "COMPRESS=DEFLATE", "-co", "PREDICTOR=3", nullptr};
            GDALTranslateOptions *o = GDALTranslateOptionsNew(const_cast<char **>(args), nullptr);
            GDALDatasetH hFresh = GDALTranslate(freshPath.c_str(), hSrc, o, nullptr);
            GDALTranslateOptionsFree(o);
            ASSERT_NE(hFresh, nullptr);
            GDALClose(hFresh);
            GDALClose(hSrc);
        }
        const auto outSize = fs::file_size(outPath), freshSize = fs::file_size(freshPath);
        EXPECT_LE(static_cast<double>(outSize), 1.2 * static_cast<double>(freshSize))
            << outSize << " bytes vs " << freshSize;
    }

    TEST_F(AlignTest, ZOffsetOfAnInt16DemKeepsWholeValues)
    {
        TestArea ta(TEST_NAME);
        const double refGt[6] = {500000.0, 1.0, 0, 5000000.0, 0, -1.0};
        const double srcGt[6] = {500004.0, 1.0, 0, 4999997.0, 0, -1.0};
        const auto refPath = ta.getPath("ref.tif").string(), srcPath = ta.getPath("src.tif").string();
        const auto outPath = ta.getPath("out.tif").string();
        createTypedDem(refPath, 400, 400, refGt, GDT_Int16, 0.0);
        createTypedDem(srcPath, 400, 400, srcGt, GDT_Int16, 12.0);

        ddb::AlignOptions opts;
        opts.mode = ddb::AlignMode::Translation;
        const auto r = ddb::alignRaster(srcPath, refPath, outPath, opts);
        ASSERT_TRUE(r.success);
        ASSERT_NEAR(r.shiftZ, -12.0, 1.0);

        GDALDatasetH hOut = GDALOpen(outPath.c_str(), GA_ReadOnly);
        ASSERT_NE(hOut, nullptr);
        EXPECT_EQ(GDALGetRasterDataType(GDALGetRasterBand(hOut, 1)), GDT_Int16);
        GDALClose(hOut);
        // The same whole number of metres on every sample: -12
        EXPECT_GT(expectSourcePlusZ(srcPath, outPath, r, -12.0, 0.0), 100000u);
    }

} // namespace

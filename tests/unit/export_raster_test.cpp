/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "test.h"
#include "ddb.h"
#include "gdal_inc.h"
#include "fs.h"
#include "testarea.h"
#include "raster_test_utils.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace
{
    class ExportRasterTest : public ::testing::Test
    {
    protected:
        void SetUp() override { DDBRegisterProcess(false); }
    };

    // Deterministic broadband pseudo-random value in [0,1) from (r,c).
    static double hash01(int r, int c)
    {
        uint32_t h = static_cast<uint32_t>(r) * 73856093u ^ static_cast<uint32_t>(c) * 19349663u;
        h ^= h >> 13;
        h *= 0x85ebca6bu;
        h ^= h >> 16;
        return (h & 0xFFFFFFu) / static_cast<double>(0x1000000u);
    }

    // ─── Helper: 3-band Byte ortho GeoTIFF with broadband texture (EPSG:32632) ──
    static void createOrtho3Band(const std::string &path, int W, int H, double gt[6])
    {
        GDALDriverH hDrv = GDALGetDriverByName("GTiff");
        GDALDatasetH hDs = GDALCreate(hDrv, path.c_str(), W, H, 3, GDT_Byte, nullptr);
        GDALSetGeoTransform(hDs, gt);

        OGRSpatialReferenceH hSrs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(hSrs, 32632);
        char *wkt = nullptr;
        OSRExportToWkt(hSrs, &wkt);
        GDALSetProjection(hDs, wkt);
        CPLFree(wkt);
        OSRDestroySpatialReference(hSrs);

        std::vector<uint8_t> row(static_cast<size_t>(W));
        for (int b = 1; b <= 3; b++)
        {
            GDALRasterBandH hBand = GDALGetRasterBand(hDs, b);
            for (int r = 0; r < H; r++)
            {
                for (int c = 0; c < W; c++)
                {
                    double v = 40.0 + 200.0 * hash01(r, c + b * 7);
                    row[c] = static_cast<uint8_t>(std::min(255.0, std::max(0.0, v)));
                }
                GDALRasterIO(hBand, GF_Write, 0, r, W, 1, row.data(), W, 1, GDT_Byte, 0, 0);
            }
        }
        GDALFlushCache(hDs);
        GDALClose(hDs);
    }

    // ─── Test 1: formula export → tiled, overviewed, georeferenced RGBA ─────────
    TEST_F(ExportRasterTest, FormulaExportProducesTiledOverviewedRgba)
    {
        TestArea ta(TEST_NAME);
        double gt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        auto inPath  = ta.getPath("in_ortho.tif").string();
        auto outPath = ta.getPath("out_vari.tif").string();
        createOrtho3Band(inPath, 1024, 1024, gt);

        // VARI uses R/G/B only; pass an explicit band filter so detection is
        // unambiguous for a generic (sensor-less) raster.
        DDBErr err = DDBExportRaster(inPath.c_str(), outPath.c_str(),
                                     nullptr, nullptr, "VARI", "RGB",
                                     "rdylgn", nullptr);
        ASSERT_EQ(err, DDBERR_NONE);
        ASSERT_TRUE(fs::exists(outPath));

        GDALDatasetH hOut = GDALOpen(outPath.c_str(), GA_ReadOnly);
        ASSERT_NE(hOut, nullptr);

        // Formula mode always writes 4 bands (RGBA).
        EXPECT_EQ(GDALGetRasterCount(hOut), 4);

        // Tiled (not stripped): a stripped GeoTIFF has block height 1.
        int bx = 0, by = 0;
        GDALGetBlockSize(GDALGetRasterBand(hOut, 1), &bx, &by);
        EXPECT_GT(by, 1) << "Output should be tiled (block height " << by << ")";

        // Internal overviews present for efficient zoomed reads.
        EXPECT_GT(GDALGetOverviewCount(GDALGetRasterBand(hOut, 1)), 0);

        // Georeferencing preserved from the source.
        double gtOut[6];
        ASSERT_EQ(GDALGetGeoTransform(hOut, gtOut), CE_None);
        EXPECT_NEAR(gtOut[0], gt[0], 1e-6);
        EXPECT_NEAR(gtOut[1], gt[1], 1e-6);
        EXPECT_NEAR(gtOut[3], gt[3], 1e-6);
        EXPECT_NEAR(gtOut[5], gt[5], 1e-6);

        // 4th band must be flagged as alpha.
        EXPECT_EQ(GDALGetRasterColorInterpretation(GDALGetRasterBand(hOut, 4)), GCI_AlphaBand);

        GDALClose(hOut);
    }

    // ─── Test 2: band-selection export → tiled + overviews, bands preserved ─────
    TEST_F(ExportRasterTest, BandSelectionExportProducesTiledOverviews)
    {
        TestArea ta(TEST_NAME);
        double gt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        auto inPath  = ta.getPath("in_bands.tif").string();
        auto outPath = ta.getPath("out_bands.tif").string();
        createOrtho3Band(inPath, 1024, 1024, gt);

        DDBErr err = DDBExportRaster(inPath.c_str(), outPath.c_str(),
                                     nullptr, "1,2,3", nullptr, nullptr,
                                     nullptr, nullptr);
        ASSERT_EQ(err, DDBERR_NONE);
        ASSERT_TRUE(fs::exists(outPath));

        GDALDatasetH hOut = GDALOpen(outPath.c_str(), GA_ReadOnly);
        ASSERT_NE(hOut, nullptr);

        EXPECT_EQ(GDALGetRasterCount(hOut), 3);

        int bx = 0, by = 0;
        GDALGetBlockSize(GDALGetRasterBand(hOut, 1), &bx, &by);
        EXPECT_GT(by, 1) << "Output should be tiled (block height " << by << ")";

        EXPECT_GT(GDALGetOverviewCount(GDALGetRasterBand(hOut, 1)), 0);

        double gtOut[6];
        ASSERT_EQ(GDALGetGeoTransform(hOut, gtOut), CE_None);
        EXPECT_NEAR(gtOut[0], gt[0], 1e-6);
        EXPECT_NEAR(gtOut[1], gt[1], 1e-6);

        GDALClose(hOut);
    }

    // ─── Test 3: invalid formula is rejected ────────────────────────────────────
    TEST_F(ExportRasterTest, UnknownFormulaFails)
    {
        TestArea ta(TEST_NAME);
        double gt[6] = {500000.0, 0.5, 0, 5000000.0, 0, -0.5};
        auto inPath  = ta.getPath("in_bad.tif").string();
        auto outPath = ta.getPath("out_bad.tif").string();
        createOrtho3Band(inPath, 256, 256, gt);

        DDBErr err = DDBExportRaster(inPath.c_str(), outPath.c_str(),
                                     nullptr, nullptr, "NOT_A_FORMULA", "RGB",
                                     "rdylgn", nullptr);
        EXPECT_NE(err, DDBERR_NONE);
    }

    // ─── The transparency of the source in its exports ─────────────────────────
    // A source of kSide x kSide pixels (EPSG:3857, 1 m pixels) whose pixels outside a footprint are hidden: those
    // left of column 20 or above row 10, and a diagonal pattern of partly transparent pixels inside it when the
    // source has an alpha band
    constexpr int kSide = 96;

    bool outsideFootprint(int x, int y) { return x < 20 || y < 10; }

    enum class Hiding
    {
        Alpha,  // the last band is alpha: 0 outside the footprint, 128 on the pattern, else 255
        Mask,   // an internal mask: 0 outside the footprint
        Nodata, // every band has the NoData value outside the footprint
    };

    struct TransparentSource
    {
        std::string name;
        int bands = 3;
        GDALDataType type = GDT_Byte;
        Hiding hiding = Hiding::Alpha;
        double nodata = -9999.0;
    };

    // The opacity the source shows at a pixel (0 hidden, 255 shown, the alpha between)
    uint8_t sourceOpacity(const TransparentSource &s, int x, int y)
    {
        if (outsideFootprint(x, y))
            return 0;
        return s.hiding == Hiding::Alpha && (x + y) % 17 == 0 ? 128 : 255;
    }

    fs::path writeTransparentSource(const fs::path &path, const TransparentSource &s)
    {
        testutils::GeoRasterSpec spec;
        spec.width = spec.height = kSide;
        spec.bands = s.bands;
        spec.type = s.type;
        spec.alphaBand = s.hiding == Hiding::Alpha;
        spec.alphaValue = [&s](int x, int y) { return static_cast<double>(sourceOpacity(s, x, y)); };
        // Values that span the type, so the bands of a scaled export reach 0 and 255 inside the footprint, and that
        // are never 0 there (a NoData value of 0 hides only the pixels outside it)
        const double bottom = s.type == GDT_Float32 ? 0.0 : 1.0;
        const double top = s.type == GDT_Byte ? 250.0 : s.type == GDT_UInt16 ? 4000.0 : 0.8;
        spec.value = [&s, bottom, top](int band, int x, int y) {
            if (s.hiding == Hiding::Nodata && outsideFootprint(x, y))
                return s.nodata;
            return bottom + (top - bottom) * ((x * 7 + y * 3 + band * 11) % 97) / 96.0;
        };
        testutils::createGeoRaster(path, spec);

        if (s.hiding == Hiding::Alpha)
            return path;
        GDALDatasetH ds = GDALOpen(path.string().c_str(), GA_Update);
        EXPECT_NE(ds, nullptr);
        if (s.hiding == Hiding::Nodata)
        {
            for (int b = 1; b <= s.bands; b++)
                GDALSetRasterNoDataValue(GDALGetRasterBand(ds, b), s.nodata);
        }
        else
        {
            EXPECT_EQ(GDALCreateDatasetMaskBand(ds, GMF_PER_DATASET), CE_None);
            std::vector<uint8_t> mask(static_cast<size_t>(kSide) * kSide);
            for (int y = 0; y < kSide; y++)
                for (int x = 0; x < kSide; x++)
                    mask[static_cast<size_t>(y) * kSide + x] = sourceOpacity(s, x, y);
            EXPECT_EQ(GDALRasterIO(GDALGetMaskBand(GDALGetRasterBand(ds, 1)), GF_Write, 0, 0, kSide, kSide,
                                   mask.data(), kSide, kSide, GDT_Byte, 0, 0),
                      CE_None);
        }
        GDALClose(ds);
        return path;
    }

    // The WGS84 box (minLon, minLat, maxLon, maxLat) of the centres of the source pixels x0..x1 x y0..y1, a quarter
    // of a pixel inside them
    std::array<double, 4> wgs84BoxOfPixels(int x0, int y0, int x1, int y1)
    {
        const testutils::GeoRasterSpec spec;
        double x[2] = {spec.originX + x0 + 0.25, spec.originX + x1 + 0.75};
        double y[2] = {spec.originY - y1 - 0.75, spec.originY - y0 - 0.25};
        OGRSpatialReference from, to;
        from.importFromEPSG(spec.epsg);
        to.importFromEPSG(4326);
        from.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        to.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        std::unique_ptr<OGRCoordinateTransformation> ct(OGRCreateCoordinateTransformation(&from, &to));
        EXPECT_TRUE(ct && ct->Transform(2, x, y));
        return {x[0], y[0], x[1], y[1]};
    }

    // One export of a source: the bands, the formula and its filter, the colormap, and a window of source pixels
    // (x0, y0, x1, y1) or the whole raster
    struct TransparentExport
    {
        std::string name;
        const char *bands = nullptr;
        const char *formula = nullptr;
        const char *filter = nullptr;
        const char *colormap = nullptr;
        std::optional<std::array<int, 4>> window;
    };

    // Exports the source as `e` says and checks the opacity GDAL reads in the output (the mask of its first band:
    // its alpha band, its mask or its NoData value). An export of bands shows each pixel as the source shows it; a
    // rendering of a formula or of one band with a colormap hides at least the pixels the source hides (it also hides
    // those where the formula has no value).
    void expectTransparencyKept(TestArea &ta, const TransparentSource &s, const fs::path &source,
                                const TransparentExport &e)
    {
        SCOPED_TRACE(s.name + ", " + e.name);
        const fs::path output = ta.getPath(s.name + "-" + e.name + ".tif");
        DDBRasterOptions options{};
        options.structSize = sizeof(options);
        if (e.window)
        {
            const auto &w = *e.window;
            const auto box = wgs84BoxOfPixels(w[0], w[1], w[2], w[3]);
            options.flags |= DDB_RASTER_OPT_BBOX;
            std::copy(box.begin(), box.end(), options.bbox);
        }
        ASSERT_EQ(DDBExportRaster3(source.string().c_str(), output.string().c_str(), nullptr, e.bands, e.formula,
                                   e.filter, e.colormap, nullptr, 0, nullptr, nullptr, &options),
                  DDBERR_NONE)
            << DDBGetLastError();

        GDALDatasetH ds = GDALOpen(output.string().c_str(), GA_ReadOnly);
        ASSERT_NE(ds, nullptr);
        const int width = GDALGetRasterXSize(ds), height = GDALGetRasterYSize(ds);
        const int x0 = e.window ? (*e.window)[0] : 0, y0 = e.window ? (*e.window)[1] : 0;
        EXPECT_EQ(width, e.window ? (*e.window)[2] - x0 + 1 : kSide);
        EXPECT_EQ(height, e.window ? (*e.window)[3] - y0 + 1 : kSide);
        std::vector<uint8_t> opacity(static_cast<size_t>(width) * height);
        ASSERT_EQ(GDALRasterIO(GDALGetMaskBand(GDALGetRasterBand(ds, 1)), GF_Read, 0, 0, width, height,
                               opacity.data(), width, height, GDT_Byte, 0, 0),
                  CE_None);
        // An alpha band holds the partly transparent pixels; a mask or a NoData value shows a pixel or hides it
        const bool partly = (GDALGetMaskFlags(GDALGetRasterBand(ds, 1)) & GMF_ALPHA) != 0;
        GDALClose(ds);

        const bool rendering = e.formula != nullptr || e.colormap != nullptr;
        int wrong = 0;
        std::string first;
        for (int y = 0; y < height; y++)
            for (int x = 0; x < width; x++)
            {
                const uint8_t shown = sourceOpacity(s, x0 + x, y0 + y);
                const uint8_t expected = partly || shown == 0 ? shown : uint8_t{255};
                const uint8_t got = opacity[static_cast<size_t>(y) * width + x];
                if (rendering ? expected == 0 && got != 0 : got != expected)
                {
                    if (wrong++ == 0)
                        first = "pixel " + std::to_string(x0 + x) + "," + std::to_string(y0 + y) + " of the source: " +
                                std::to_string(got) + " instead of " + std::to_string(expected);
                }
            }
        EXPECT_EQ(wrong, 0) << "pixels shown otherwise than in the source, the first " << first;
    }

    // Every way of exporting a source: its default bands (what the export tool of the Hub sends: the path only),
    // chosen bands, a window, and the rendering of a formula (several bands) or of its band with a colormap (one)
    void expectEveryExportKeepsTheTransparency(const TransparentSource &s)
    {
        TestArea ta(TEST_NAME);
        const fs::path source = writeTransparentSource(ta.getPath(s.name + ".tif"), s);
        const int dataBands = s.bands - (s.hiding == Hiding::Alpha ? 1 : 0);
        const std::optional<std::array<int, 4>> whole;
        std::vector<TransparentExport> exports{
            {"default", nullptr, nullptr, nullptr, nullptr, whole},
            {"chosen", dataBands >= 3 ? "3,1" : "1", nullptr, nullptr, nullptr, whole},
            {"window", nullptr, nullptr, nullptr, nullptr, std::array<int, 4>{8, 4, 60, 50}}};
        if (dataBands >= 3)
            exports.push_back({"formula", nullptr, "VARI", "RGB", nullptr, whole});
        else
            exports.push_back({"colormap", nullptr, nullptr, nullptr, "viridis", whole});
        for (const auto &e : exports)
            expectTransparencyKept(ta, s, source, e);
    }

    // An RGBA orthophoto exported with its default bands (R, G, B) kept its alpha band out: the area outside its
    // footprint was opaque black
    TEST_F(ExportRasterTest, anExportOfAnRgbaRasterKeepsItsTransparentPixels)
    {
        expectEveryExportKeepsTheTransparency({"rgba", 4, GDT_Byte, Hiding::Alpha});
        expectEveryExportKeepsTheTransparency({"rgba16", 4, GDT_UInt16, Hiding::Alpha});
    }

    TEST_F(ExportRasterTest, anExportOfAMaskedRasterKeepsItsTransparentPixels)
    {
        expectEveryExportKeepsTheTransparency({"rgb-mask", 3, GDT_Byte, Hiding::Mask});
        expectEveryExportKeepsTheTransparency({"rgb16-mask", 3, GDT_UInt16, Hiding::Mask});
        expectEveryExportKeepsTheTransparency({"grey-mask", 1, GDT_Float32, Hiding::Mask});
    }

    // A scaled export wrote the NoData value of the source to its Byte bands, which Byte cannot hold (-9999, NaN),
    // so no pixel was transparent, or which hid the pixels of the footprint scaled to the same value (0)
    TEST_F(ExportRasterTest, anExportOfARasterWithNodataKeepsItsTransparentPixels)
    {
        expectEveryExportKeepsTheTransparency({"dem", 1, GDT_Float32, Hiding::Nodata, -9999.0});
        expectEveryExportKeepsTheTransparency({"multispectral", 5, GDT_Float32, Hiding::Nodata, -9999.0});
        expectEveryExportKeepsTheTransparency({"multispectral-nan", 5, GDT_Float32, Hiding::Nodata, std::nan("")});
        expectEveryExportKeepsTheTransparency({"uint16-zero", 3, GDT_UInt16, Hiding::Nodata, 0.0});
        expectEveryExportKeepsTheTransparency({"byte", 3, GDT_Byte, Hiding::Nodata, 0.0});
    }

    // Aborts the test program with a message when the scope is not left in time: the failure of a
    // test whose bug is a deadlock, instead of a run that never ends
    class AbortAfter
    {
    public:
        AbortAfter(std::chrono::seconds limit, std::string what)
            : thread_([this, limit, what = std::move(what)] {
                  std::unique_lock<std::mutex> lock(mutex_);
                  if (!cv_.wait_for(lock, limit, [this] { return done_; }))
                  {
                      std::fprintf(stderr, "%s did not finish within %lld s: a deadlock\n", what.c_str(),
                                   static_cast<long long>(limit.count()));
                      std::fflush(stderr);
                      std::abort();
                  }
              })
        {
        }
        ~AbortAfter()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                done_ = true;
            }
            cv_.notify_all();
            thread_.join();
        }
        AbortAfter(const AbortAfter &) = delete;
        AbortAfter &operator=(const AbortAfter &) = delete;

    private:
        std::mutex mutex_;
        std::condition_variable cv_;
        bool done_ = false;
        std::thread thread_; // last: starts once the members above exist
    };

    // ─── Test 4: exports of one raster at the same time all finish ──────────────
    // Each window an export writes reads blocks of the source that another export may be decoding at that
    // moment, and its thread helps the shared pool while it waits for them. That help ran queued windows of
    // the exports, its own among them, whose fill waited for the lock its own fill held: with 5 exports of one
    // orthophoto at once, some hung for ever. A fresh copy of the source each round has no block in the cache.
    TEST_F(ExportRasterTest, ConcurrentExportsOfOneRasterFinish)
    {
        constexpr int kExports = 8;
        constexpr int kRounds = 10;
        constexpr int kSize = 1024;
        TestArea ta(TEST_NAME);
        testutils::GeoRasterSpec spec;
        spec.width = spec.height = kSize;
        spec.bands = 6;
        spec.type = GDT_Float32;
        spec.value = [](int band, int x, int y) { return band * 0.1 + ((x * 3 + y * 5) % 251) / 251.0; };
        const fs::path source = testutils::createGeoRaster(ta.getPath("source.tif"), spec);

        AbortAfter watchdog(std::chrono::seconds(120), TEST_NAME);
        for (int round = 0; round < kRounds; round++)
        {
            const fs::path input = ta.getPath("in" + std::to_string(round) + ".tif");
            fs::copy_file(source, input);
            std::vector<fs::path> outputs;
            for (int i = 0; i < kExports; i++)
                outputs.push_back(ta.getPath("out" + std::to_string(round) + "-" + std::to_string(i) + ".tif"));

            std::vector<DDBErr> results(kExports, DDBERR_EXCEPTION);
            std::vector<std::thread> exports;
            for (int i = 0; i < kExports; i++)
                exports.emplace_back([&, i] {
                    DDBRasterOptions options{};
                    options.structSize = sizeof(options);
                    results[i] = DDBExportRaster3(input.string().c_str(), outputs[i].string().c_str(), nullptr,
                                                  "1,2,3,4,5,6", nullptr, nullptr, nullptr, nullptr, 64, nullptr,
                                                  nullptr, &options);
                });
            for (auto &t : exports)
                t.join();

            for (int i = 0; i < kExports; i++)
            {
                ASSERT_EQ(results[i], DDBERR_NONE) << "round " << round << ", export " << i << ": "
                                                   << DDBGetLastError();
                GDALDatasetH out = GDALOpen(outputs[i].string().c_str(), GA_ReadOnly);
                ASSERT_NE(out, nullptr);
                EXPECT_EQ(GDALGetRasterXSize(out), kSize);
                EXPECT_EQ(GDALGetRasterCount(out), 6);
                GDALClose(out);
                fs::remove(outputs[i]);
            }
            fs::remove(input);
        }
    }

} // namespace

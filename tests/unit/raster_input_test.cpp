/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// How the host reads the rasters of users (raster_input.h): in place when the raster helper found
// that ddb-tilers reads them whole (the validation, once per version of a file), else through a copy
// the helper writes (raster_ops.h normalizeRaster) for one reader, which goes with it. What a copy
// keeps of a raster and what it leaves behind, the size limit, and the analyses that read a raw
// raster.

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>


#include "real_raster_helper.h"
#include "raster_input.h"
#include "build_layout.h"
#include "cpl_string.h"
#include "ddb.h"
#include "exceptions.h"
#include "gdal_inc.h"
#include "gdal_open_policy.h"
#include "gdal_raii.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "raster_artefacts.h"
#include "raster_cache.h"
#include "raster_helper.h"
#include "raster_ops.h"
#include "raster_source.h"
#include "raster_stats.h"
#include "raster_test_utils.h"
#include "tilers_raster.h"
#include "test.h"
#include "testarea.h"
#include "tilerhelper.h"
#include "user_open_child.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    constexpr const char *kHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    // The real program, counting the requests for a normalized copy and for a validation; the copies are
    // made by the operation itself, in gdal-util
    class CountingHelper : public testutils::RealRasterHelper
    {
      public:
        void normalize(const fs::path &path, const fs::path &out, const json &params) override
        {
            requests++;
            RealRasterHelper::normalize(path, out, params);
        }

        json operate(const char *op, const fs::path &path, const fs::path &out, const json &params,
                     const raster::ProgressCallback &progress) override
        {
            if (std::string_view(op) == raster::op::kValidate)
                validations++;
            return RealRasterHelper::operate(op, path, out, params, progress);
        }

        std::atomic<int> requests{0};
        std::atomic<int> validations{0};
    };

    // The cache of the test, apart from the one of the user, and no answer of an earlier test
    class RasterInput : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(std::string("RasterInput.") +
                                                   ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                               true);
            cache_ = area_->getPath("cache");
            config_ = std::make_unique<ScopedProcessConfig>(json{{"cacheDir", io::toUtf8(cache_)}}.dump());
            scope_ = std::make_unique<raster::ScopedRasterHelper>(helper_);
            raster::forgetHostReadable();
        }

        void TearDown() override
        {
            RasterCache::instance().clear();
            copies_.clear();
            scope_.reset();
            raster::forgetHostReadable();
        }

        // A small georeferenced raster
        fs::path makeRaster(const std::string &name, int bands = 3)
        {
            testutils::GeoRasterSpec spec;
            spec.width = 300;
            spec.height = 200;
            spec.bands = bands;
            spec.originX = 1000000.0;
            spec.originY = 5000000.0;
            spec.pixelSize = 2.0;
            spec.value = [](int band, int x, int y) { return static_cast<double>((x * band + y * 3) % 256); };
            return testutils::createGeoRaster(area_->getPath(name), spec);
        }

        // The copy the raster helper writes of `source` (normalize), in a request folder the test keeps
        fs::path copyOf(const fs::path &source)
        {
            copies_.push_back(std::make_unique<raster::RequestFolder>("test-copy-"));
            const fs::path out = copies_.back()->path() / "copy.tif";
            raster::rasterHelper().normalize(source, out, json::object());
            return out;
        }

        // The folders of the requests that are left in the cache of the test
        std::vector<fs::path> requestFolders() const
        {
            std::vector<fs::path> folders;
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(raster::requestsDir(), ec))
                folders.push_back(entry.path());
            return folders;
        }

        std::unique_ptr<TestArea> area_;
        std::unique_ptr<ScopedProcessConfig> config_;
        fs::path cache_;
        CountingHelper helper_;
        std::unique_ptr<raster::ScopedRasterHelper> scope_;
        std::vector<std::unique_ptr<raster::RequestFolder>> copies_;
    };

    GDALDatasetUniquePtr openPlain(const fs::path &path) { return testutils::openRaster(path); }

    std::vector<uint8_t> bandBytes(GDALDataset &dataset, int band)
    {
        GDALRasterBand *b = dataset.GetRasterBand(band);
        const int width = b->GetXSize();
        const int height = b->GetYSize();
        const int size = GDALGetDataTypeSizeBytes(b->GetRasterDataType());
        std::vector<uint8_t> bytes(static_cast<size_t>(width) * height * size);
        EXPECT_EQ(b->RasterIO(GF_Read, 0, 0, width, height, bytes.data(), width, height, b->GetRasterDataType(), 0, 0), CE_None);
        return bytes;
    }

    // ------------------------------------------------------------------ what the copy keeps

    TEST_F(RasterInput, theCopyKeepsTheBandsValuesAndPropertiesOfTheRaster)
    {
        // A sensor raster as ODM writes it: 16-bit bands with names, units, scale, offset and
        // no-data values, metadata in the default domain and in two others
        const fs::path source = area_->getPath("sensor.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 64, 48, 4, GDT_UInt16, nullptr));
            ASSERT_TRUE(ds);
            const double gt[6] = {500000, 0.5, 0, 4500000, 0, -0.5};
            ds->SetGeoTransform(const_cast<double *>(gt));
            OGRSpatialReference srs;
            srs.importFromEPSG(32632);
            char *wkt = nullptr;
            srs.exportToWkt(&wkt);
            ds->SetProjection(wkt);
            CPLFree(wkt);
            const GDALColorInterp interp[4] = {GCI_BlueBand, GCI_GreenBand, GCI_RedBand, GCI_NIRBand};
            const char *names[4] = {"Blue", "Green", "Red", "NIR"};
            for (int b = 1; b <= 4; b++)
            {
                GDALRasterBand *band = ds->GetRasterBand(b);
                band->SetColorInterpretation(interp[b - 1]);
                band->SetDescription(names[b - 1]);
                band->SetUnitType("reflectance");
                band->SetScale(0.0001);
                band->SetOffset(0.5 * b);
                band->SetNoDataValue(65535);
                band->SetMetadataItem("WAVELENGTH", std::to_string(450 + b * 50).c_str());
                std::vector<uint16_t> row(64);
                for (int y = 0; y < 48; y++)
                {
                    for (int x = 0; x < 64; x++)
                        row[x] = static_cast<uint16_t>(x * b + y);
                    ASSERT_EQ(band->RasterIO(GF_Write, 0, y, 64, 1, row.data(), 64, 1, GDT_UInt16, 0, 0), CE_None);
                }
            }
            ds->SetMetadataItem("CAMERA", "Sequoia");
            ds->SetMetadataItem("TIRSOURCE", "yes", "SENSOR");
            ds->SetMetadataItem("note", "kept", "xml:SIDECAR");
        }

        const fs::path copy = copyOf(source);
        const auto in = openPlain(source);
        const auto out = openPlain(copy);
        ASSERT_TRUE(in);
        ASSERT_TRUE(out);

        EXPECT_EQ(out->GetRasterXSize(), in->GetRasterXSize());
        EXPECT_EQ(out->GetRasterYSize(), in->GetRasterYSize());
        ASSERT_EQ(out->GetRasterCount(), 4);
        double gtIn[6], gtOut[6];
        in->GetGeoTransform(gtIn);
        out->GetGeoTransform(gtOut);
        for (int i = 0; i < 6; i++)
            EXPECT_DOUBLE_EQ(gtOut[i], gtIn[i]);
        const OGRSpatialReference srsIn(in->GetProjectionRef());
        const OGRSpatialReference srsOut(out->GetProjectionRef());
        EXPECT_TRUE(srsOut.IsSame(&srsIn));

        for (int b = 1; b <= 4; b++)
        {
            GDALRasterBand *i = in->GetRasterBand(b);
            GDALRasterBand *o = out->GetRasterBand(b);
            EXPECT_EQ(o->GetRasterDataType(), i->GetRasterDataType()) << b;
            EXPECT_EQ(o->GetColorInterpretation(), i->GetColorInterpretation()) << b;
            EXPECT_STREQ(o->GetDescription(), i->GetDescription()) << b;
            EXPECT_STREQ(o->GetUnitType(), i->GetUnitType()) << b;
            EXPECT_DOUBLE_EQ(o->GetScale(), i->GetScale()) << b;
            EXPECT_DOUBLE_EQ(o->GetOffset(), i->GetOffset()) << b;
            int hasNoData = 0;
            const double nodata = o->GetNoDataValue(&hasNoData);
            EXPECT_TRUE(hasNoData) << b;
            EXPECT_DOUBLE_EQ(nodata, 65535) << b;
            EXPECT_STREQ(o->GetMetadataItem("WAVELENGTH"), i->GetMetadataItem("WAVELENGTH")) << b;
            // The values are the values: the copy loses nothing
            EXPECT_EQ(bandBytes(*out, b), bandBytes(*in, b)) << b;
        }

        EXPECT_STREQ(out->GetMetadataItem("CAMERA"), "Sequoia");
        EXPECT_STREQ(out->GetMetadataItem("TIRSOURCE", "SENSOR"), "yes");
        ASSERT_NE(out->GetMetadata("xml:SIDECAR"), nullptr);
        EXPECT_STREQ(out->GetMetadata("xml:SIDECAR")[0], "note=kept");
        // The compression is lossless
        EXPECT_STREQ(out->GetMetadataItem("COMPRESSION", "IMAGE_STRUCTURE"), "DEFLATE");
    }

    TEST_F(RasterInput, theCopyKeepsThePaletteAndTheGroundControlPointsOfARasterWithoutGeotransform)
    {
        const fs::path source = area_->getPath("gcps.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 40, 30, 1, GDT_Byte, nullptr));
            GDALColorTable table;
            for (int i = 0; i < 4; i++)
            {
                const GDALColorEntry entry = {static_cast<short>(i * 60), static_cast<short>(255 - i * 60), 7, 255};
                table.SetColorEntry(i, &entry);
            }
            ds->GetRasterBand(1)->SetColorTable(&table);
            ds->GetRasterBand(1)->SetColorInterpretation(GCI_PaletteIndex);
            GDAL_GCP gcps[4] = {{const_cast<char *>("1"), const_cast<char *>(""), 0, 0, 9.0, 45.0, 0},
                                {const_cast<char *>("2"), const_cast<char *>(""), 39, 0, 9.1, 45.0, 0},
                                {const_cast<char *>("3"), const_cast<char *>(""), 39, 29, 9.1, 44.9, 0},
                                {const_cast<char *>("4"), const_cast<char *>(""), 0, 29, 9.0, 44.9, 0}};
            OGRSpatialReference wgs84;
            wgs84.importFromEPSG(4326);
            char *wkt = nullptr;
            wgs84.exportToWkt(&wkt);
            ds->SetGCPs(4, gcps, wkt);
            CPLFree(wkt);
        }

        const auto out = openPlain(copyOf(source));
        ASSERT_TRUE(out);
        EXPECT_EQ(out->GetRasterBand(1)->GetColorInterpretation(), GCI_PaletteIndex);
        ASSERT_NE(out->GetRasterBand(1)->GetColorTable(), nullptr);
        EXPECT_EQ(out->GetRasterBand(1)->GetColorTable()->GetColorEntryCount(), 256);
        EXPECT_EQ(out->GetRasterBand(1)->GetColorTable()->GetColorEntry(2)->c1, 120);
        EXPECT_EQ(out->GetGCPCount(), 4);
    }

    TEST_F(RasterInput, theCopyLeavesTheDomainsThatNameFilesBehind)
    {
        // A two-page TIFF lists its pages as subdatasets by file name
        const fs::path source = area_->getPath("pages.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            for (int page = 0; page < 2; page++)
            {
                CPLStringList options;
                if (page == 1)
                    options.SetNameValue("APPEND_SUBDATASET", "YES");
                auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 16, 16, 1, GDT_Byte, options.List()));
                ASSERT_TRUE(ds);
                ds->GetRasterBand(1)->Fill(page + 1);
            }
        }
        const auto in = openPlain(source);
        ASSERT_TRUE(in);
        ASSERT_NE(in->GetMetadata("SUBDATASETS"), nullptr) << "the source must name its pages";

        const fs::path copy = copyOf(source);
        const auto out = openPlain(copy);
        ASSERT_TRUE(out);
        EXPECT_EQ(out->GetMetadata("SUBDATASETS"), nullptr);
        // Neither the domains GDAL writes from the name of the file nor any item names the source
        for (const char *domain : {"", "IMAGE_STRUCTURE", "DERIVED_SUBDATASETS"})
            for (CSLConstList item = out->GetMetadata(domain); item != nullptr && *item != nullptr; item++)
                EXPECT_EQ(std::string(*item).find(io::toUtf8(source)), std::string::npos) << domain << ": " << *item;
        // The first page is what the copy holds
        EXPECT_EQ(bandBytes(*out, 1), std::vector<uint8_t>(16 * 16, 1));
    }

    TEST(NamingDomains, theDomainsThatPointToOtherDatasetsAreTheOnesThePolicyRefuses)
    {
        for (const char *domain : {"SUBDATASETS", "DERIVED_SUBDATASETS", "OVERVIEWS", "GEOLOCATION", "subdatasets", "Overviews"})
            EXPECT_TRUE(gdalopen::isFileNamingDomain(domain)) << domain;
        for (const char *domain : {"", "IMAGE_STRUCTURE", "RPC", "xml:XMP", "EXIF", "DJI", "COLOR_PROFILE"})
            EXPECT_FALSE(gdalopen::isFileNamingDomain(domain)) << domain;
    }

    // The approximate statistics of GDAL (the statistics of the analyses) read an overview when there is one and
    // else sample whole blocks, so a copy must have the blocks and the overviews of the raster for
    // the same raster to give the same statistics
    TEST_F(RasterInput, theCopyGivesTheApproximateStatisticsOfTheRaster)
    {
        const fs::path source = area_->getPath("stripes.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            CPLStringList options;
            options.SetNameValue("BLOCKYSIZE", "8");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 1200, 900, 1, GDT_Float32, options.List()));
            ASSERT_TRUE(ds);
            std::vector<float> row(1200);
            for (int y = 0; y < 900; y++)
            {
                for (int x = 0; x < 1200; x++)
                    row[x] = static_cast<float>((x * 31 + y * y) % 997) + (y % 11 == 0 ? 5000.0f : 0.0f);
                ASSERT_EQ(ds->GetRasterBand(1)->RasterIO(GF_Write, 0, y, 1200, 1, row.data(), 1200, 1, GDT_Float32, 0, 0), CE_None);
            }
            const int levels[2] = {2, 4};
            ASSERT_EQ(ds->BuildOverviews("NEAREST", 2, levels, 0, nullptr, nullptr, nullptr), CE_None);
        }

        const auto in = openPlain(source);
        const auto out = openPlain(copyOf(source));
        ASSERT_TRUE(in);
        ASSERT_TRUE(out);

        int inW, inH, outW, outH;
        in->GetRasterBand(1)->GetBlockSize(&inW, &inH);
        out->GetRasterBand(1)->GetBlockSize(&outW, &outH);
        EXPECT_EQ(outW, inW);
        EXPECT_EQ(outH, inH);
        EXPECT_EQ(out->GetRasterBand(1)->GetOverviewCount(), in->GetRasterBand(1)->GetOverviewCount());

        double inStats[4], outStats[4];
        ASSERT_EQ(in->GetRasterBand(1)->ComputeStatistics(TRUE, &inStats[0], &inStats[1], &inStats[2], &inStats[3], nullptr, nullptr), CE_None);
        ASSERT_EQ(out->GetRasterBand(1)->ComputeStatistics(TRUE, &outStats[0], &outStats[1], &outStats[2], &outStats[3], nullptr, nullptr), CE_None);
        for (int i = 0; i < 4; i++)
            EXPECT_DOUBLE_EQ(outStats[i], inStats[i]) << i;
    }

    // ------------------------------------------------------------------ in place or through a copy

    TEST_F(RasterInput, aGeoTiffDdbTilersReadsWholeIsReadInPlaceOnceValidated)
    {
        const fs::path source = makeRaster("raw.tif");

        const raster::InputFile read = raster::inputFileFor(source);
        EXPECT_EQ(read.file, source);
        EXPECT_FALSE(read.request);
        EXPECT_EQ(helper_.validations, 1);
        EXPECT_EQ(helper_.requests, 0);

        // Asked again, also through the opening of the analyses: the answer is kept
        const auto raster = tilers::Raster::openInput(io::toUtf8(source));
        ASSERT_TRUE(raster);
        EXPECT_EQ(raster->file(), source);
        EXPECT_TRUE(raster::isHostReadable(source));
        EXPECT_EQ(helper_.validations, 1);
        EXPECT_EQ(helper_.requests, 0);
        EXPECT_TRUE(requestFolders().empty());
        EXPECT_FALSE(fs::exists(cache_ / "artefacts")) << "a copy was kept";
    }

    TEST_F(RasterInput, theValidationGivesTheStatisticsOfTheRaster)
    {
        const fs::path source = makeRaster("raw.tif");
        ASSERT_TRUE(raster::isHostReadable(source));

        // Adopted: the statistics of the file are known with no pass over its pixels
        auto &provider = RasterStatsProvider::instance();
        const auto before = provider.counters();
        const auto raster = tilers::Raster::openInput(io::toUtf8(source));
        ASSERT_TRUE(raster);
        const auto known = provider.getAll(io::toUtf8(source), *rasterSourceOf(*raster), {1, 2, 3}, std::nullopt, false);
        EXPECT_EQ(provider.counters().computed, before.computed);
        const auto exact = computeExactStatistics(*rasterSourceOf(*raster), {1, 2, 3}, std::nullopt);
        for (size_t i = 0; i < 3; i++)
        {
            ASSERT_TRUE(known[i] && exact[i]) << i;
            EXPECT_EQ(known[i]->min, exact[i]->min) << i;
            EXPECT_EQ(known[i]->max, exact[i]->max) << i;
            EXPECT_EQ(known[i]->mean, exact[i]->mean) << i;
            EXPECT_EQ(known[i]->stdDev, exact[i]->stdDev) << i;
        }
    }

    TEST_F(RasterInput, aChangedFileIsValidatedAgain)
    {
        const fs::path source = makeRaster("raw.tif");
        ASSERT_TRUE(raster::isHostReadable(source));

        // The same size, a later time
        fs::last_write_time(source, fs::last_write_time(source) + std::chrono::seconds(30));
        EXPECT_TRUE(raster::isHostReadable(source));
        EXPECT_EQ(helper_.validations, 2);

        // Another size
        makeRaster("raw.tif", 4);
        EXPECT_TRUE(raster::isHostReadable(source));
        EXPECT_EQ(helper_.validations, 3);
    }

    // A block of an overview that does not decode: the full resolution reads, but the host could reach the
    // overview (a tile, a zoomed out read), so the file is read through a copy the helper writes
    TEST_F(RasterInput, aBlockOfAnOverviewThatDoesNotDecodeIsReadThroughACopy)
    {
        const fs::path source = area_->getPath("overviews.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            CPLStringList options;
            options.SetNameValue("TILED", "YES");
            options.SetNameValue("COMPRESS", "DEFLATE");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 512, 512, 1, GDT_Byte, options.List()));
            ASSERT_TRUE(ds);
            const double gt[6] = {500000, 1, 0, 4500000, 0, -1};
            ds->SetGeoTransform(const_cast<double *>(gt));
            std::vector<uint8_t> row(512);
            for (int y = 0; y < 512; y++)
            {
                for (int x = 0; x < 512; x++)
                    row[x] = static_cast<uint8_t>((x * 7 + y * 13) % 251);
                ASSERT_EQ(ds->GetRasterBand(1)->RasterIO(GF_Write, 0, y, 512, 1, row.data(), 512, 1, GDT_Byte, 0, 0), CE_None);
            }
            const int levels[1] = {2};
            ASSERT_EQ(ds->BuildOverviews("AVERAGE", 1, levels, 0, nullptr, nullptr, nullptr), CE_None);
        }
        // Where the first block of the overview lies, and its size
        uint64_t offset = 0, size = 0;
        {
            const auto ds = openPlain(source);
            ASSERT_TRUE(ds);
            GDALRasterBand *overview = ds->GetRasterBand(1)->GetOverview(0);
            ASSERT_NE(overview, nullptr);
            offset = std::stoull(overview->GetMetadataItem("BLOCK_OFFSET_0_0", "TIFF"));
            size = std::stoull(overview->GetMetadataItem("BLOCK_SIZE_0_0", "TIFF"));
        }
        ASSERT_GT(size, 8u);
        {
            std::fstream file(source, std::ios::in | std::ios::out | std::ios::binary);
            file.seekp(static_cast<std::streamoff>(offset));
            const std::string garbage(static_cast<size_t>(size), '\xA5');
            file.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
        }

        EXPECT_FALSE(raster::isHostReadable(source));
        EXPECT_EQ(helper_.validations, 1);
        // Not asked again for this version of the file
        EXPECT_FALSE(raster::isHostReadable(source));
        EXPECT_EQ(helper_.validations, 1);
    }

    TEST_F(RasterInput, aRasterDdbTilersDoesNotOpenIsReadThroughACopyThatGoesWithItsReader)
    {
        testutils::GeoRasterSpec spec;
        spec.width = 64;
        spec.height = 48;
        const fs::path source = testutils::createGeoJp2(area_->getPath("raw.jp2"), spec);
        const uint64_t copies = raster::inputCopiesMade();
        {
            const auto raster = tilers::Raster::openInput(io::toUtf8(source));
            ASSERT_TRUE(raster);
            EXPECT_NE(raster->file(), source) << "the host reads the copy";
            EXPECT_TRUE(raster::isLibddbArtefact(raster->file()));
            EXPECT_EQ(raster->width(), 64);
            EXPECT_EQ(requestFolders().size(), 1u);
        }
        EXPECT_TRUE(requestFolders().empty()) << "the copy outlived its reader";
        EXPECT_FALSE(raster::isLibddbArtefact(source));
        EXPECT_EQ(raster::inputCopiesMade(), copies + 1);
        EXPECT_EQ(helper_.requests, 1);

        // The same file again: nothing was kept, the helper writes the copy again
        {
            const raster::InputFile again = raster::inputFileFor(source);
            ASSERT_TRUE(again.request);
            EXPECT_EQ(again.file.parent_path(), again.request->path());
        }
        EXPECT_EQ(helper_.requests, 2);
        EXPECT_EQ(helper_.validations, 0) << "a file that is no TIFF is not validated";
        EXPECT_TRUE(requestFolders().empty());
        EXPECT_FALSE(fs::exists(cache_ / "artefacts"));
    }

    TEST_F(RasterInput, anArtefactIsReadAsItIsWithoutARequest)
    {
        const fs::path build = area_->getPath("dataset") / DDB_FOLDER / DDB_BUILD_PATH / kHash;
        fs::create_directories(build / CogBuildSubfolder);
        const fs::path cog = testutils::createGeoRaster(build / CogBuildSubfolder / CogFileName, [] {
            testutils::GeoRasterSpec spec;
            spec.width = 64;
            spec.height = 64;
            spec.bands = 3;
            return spec;
        }());

        const raster::InputFile read = raster::inputFileFor(cog);
        EXPECT_EQ(read.file, cog);
        EXPECT_FALSE(read.request);
        EXPECT_TRUE(tilers::Raster::openInput(io::toUtf8(cog)));
        EXPECT_EQ(helper_.requests, 0);
        EXPECT_EQ(helper_.validations, 0);
    }

    TEST_F(RasterInput, callersThatAskAtTheSameTimeShareOneValidation)
    {
        const fs::path source = makeRaster("raw.tif");

        constexpr int kCallers = 6;
        // Not vector<bool>: its elements share words, so threads that each set their own would
        // lose each other's writes
        std::vector<char> opened(kCallers, 0);
        std::vector<std::thread> threads;
        for (int i = 0; i < kCallers; i++)
            threads.emplace_back([&, i] {
                const auto raster = tilers::Raster::openInput(io::toUtf8(source));
                opened[i] = raster && raster->file() == source && raster->bandCount() == 3;
            });
        for (auto &thread : threads)
            thread.join();

        for (int i = 0; i < kCallers; i++)
            EXPECT_TRUE(opened[i]) << i;
        EXPECT_EQ(helper_.validations, 1);
        EXPECT_EQ(helper_.requests, 0);
    }

    TEST_F(RasterInput, theCacheOfAnEarlierVersionIsRemoved)
    {
        const fs::path legacy = cache_ / "artefacts" / "normalized";
        fs::create_directories(legacy);
        std::ofstream(legacy / "0123.tif") << "a copy an earlier version kept";
        raster::removeLegacyArtefactCache();
        EXPECT_FALSE(fs::exists(cache_ / "artefacts"));
        // Nothing to do the next time
        raster::removeLegacyArtefactCache();
    }

    // ------------------------------------------------------------------ what cannot be copied

    TEST_F(RasterInput, theCopyOfARasterOfMoreThanABillionPixelsIsRefusedBeforeAnythingIsWritten)
    {
        // 40000 x 30000 pixels: a sparse file of a few kilobytes
        const fs::path source = area_->getPath("huge.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            CPLStringList options;
            options.SetNameValue("TILED", "YES");
            options.SetNameValue("SPARSE_OK", "TRUE");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 40000, 30000, 1, GDT_Byte, options.List()));
            ASSERT_TRUE(ds);
        }

        // Through the program: the limit crosses the process boundary
        raster::ScopedRasterHelper real(raster::GdalUtilHelper::instance());
        try
        {
            copyOf(source);
            FAIL() << "no exception";
        }
        catch (const raster::RasterNotReadException &e)
        {
            EXPECT_EQ(e.code(), raster::ErrorCode::Limit);
            const std::string message = e.what();
            EXPECT_NE(message.find("build the dataset first"), std::string::npos) << message;
            EXPECT_NE(message.find("40000 x 30000"), std::string::npos) << message;
            static_assert(raster::kMaxNormalizePixels == 1000000000, "the limit is a billion pixels");
        }
        copies_.clear();
        EXPECT_TRUE(requestFolders().empty()) << "a request left " << requestFolders().front();
    }

    // The operation of the helper itself, run in the process of the test
    USER_OPEN_TEST_F(RasterInput, aSizeThatDoesNotFitIn32BitsIsCountedInFull)
    {
        // 70000 x 70000 pixels: 4.9 billion, a sparse file of a few kilobytes
        const fs::path source = area_->getPath("wide.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            CPLStringList options;
            options.SetNameValue("TILED", "YES");
            options.SetNameValue("SPARSE_OK", "TRUE");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 70000, 70000, 1, GDT_Byte, options.List()));
            ASSERT_TRUE(ds);
        }
        try
        {
            raster::normalizeRaster(source, area_->getPath("wide-copy.tif"));
            FAIL() << "no exception";
        }
        catch (const raster::RasterOpException &e)
        {
            EXPECT_EQ(e.code(), raster::ErrorCode::Limit);
        }
        EXPECT_FALSE(fs::exists(area_->getPath("wide-copy.tif")));
    }

    // The files under the cache of the test, folders left out
    std::vector<fs::path> filesUnder(const fs::path &folder)
    {
        std::vector<fs::path> files;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec))
            if (it->is_regular_file())
                files.push_back(it->path());
        return files;
    }

    // The host reads no raster with GDAL: its rasters are read with ddb-tilers, and a host path that would
    // open one with GDAL fails here
    TEST_F(RasterInput, theHostOpensNoRasterWithGdal)
    {
        const fs::path source = makeRaster("raw.tif");
        EXPECT_THROW(raster::openInputRaster(io::toUtf8(source)), std::logic_error);
        EXPECT_TRUE(tilers::Raster::openInput(io::toUtf8(source)));
    }

    // The operations of the raster helper reach the code of the analyses that reads a raster by its
    // path (the thumbnail of a raster detects its sensor): in the helper, that code reads the file of
    // the request and asks no other helper for a copy in the cache, which a worker of the helper can
    // neither start nor write to
    USER_OPEN_TEST_F(RasterInput, theRasterHelperReadsTheFileOfItsRequestAndAsksForNoCopy)
    {
        const fs::path source = makeRaster("raw.tif", 4);

        const auto opened = raster::openInputRaster(io::toUtf8(source));
        ASSERT_TRUE(opened);
        EXPECT_EQ(fs::path(opened->GetDescription()), source);
        EXPECT_EQ(opened->GetRasterCount(), 4);
        EXPECT_FALSE(raster::openInputRaster(io::toUtf8(area_->getPath("missing.tif"))));
        EXPECT_THROW(raster::inputFileFor(source), std::logic_error);
        EXPECT_THROW(raster::isHostReadable(source), std::logic_error);

        // The thumbnail of a raster whose sensor it detects
        const fs::path out = area_->getPath("thumb.webp");
        raster::thumbnail(source, out, raster::ThumbnailParams{32, ThumbVisParams()});
        EXPECT_GT(fs::file_size(out), 0u);

        EXPECT_EQ(helper_.requests, 0);
        EXPECT_EQ(helper_.validations, 0);
        EXPECT_TRUE(filesUnder(cache_).empty()) << filesUnder(cache_).front();
    }

    TEST_F(RasterInput, aFileThatIsNoRasterOpensAsNothing)
    {
        const fs::path text = area_->getPath("notes.tif");
        std::ofstream(text) << "this is not a TIFF";
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(text)));
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(area_->getPath("missing.tif"))));
        EXPECT_THROW(raster::inputFileFor(text), raster::RasterOpException);
        EXPECT_THROW(raster::inputFileFor(area_->getPath("missing.tif")), FSException);
        EXPECT_TRUE(requestFolders().empty());
    }

    // A VRT that names a file outside its folder is not copied: the copy would be its pixels
    TEST_F(RasterInput, aRasterThatTheOpenPolicyRefusesIsNotCopied)
    {
        const fs::path secret = makeRaster("secret.tif");
        const fs::path vrt = area_->getPath("sub") / "view.vrt";
        fs::create_directories(vrt.parent_path());
        std::ofstream(vrt) << "<VRTDataset rasterXSize=\"300\" rasterYSize=\"200\"><VRTRasterBand dataType=\"Byte\" band=\"1\">"
                              "<SimpleSource><SourceFilename relativeToVRT=\"0\">"
                           << io::toUtf8(secret)
                           << "</SourceFilename><SourceBand>1</SourceBand></SimpleSource></VRTRasterBand></VRTDataset>";
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(vrt)));
        EXPECT_TRUE(requestFolders().empty());
    }

    // ------------------------------------------------------------------ the analyses read through it

    TEST_F(RasterInput, anAnalysisOfARawRasterGivesTheValuesOfTheRaster)
    {
        // A float raster with a no-data value, as a DEM
        const fs::path source = area_->getPath("dem.tif");
        {
            GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GTiff");
            auto ds = adoptDataset(driver->Create(io::toUtf8(source).c_str(), 40, 30, 1, GDT_Float32, nullptr));
            const double gt[6] = {500000, 10, 0, 4500300, 0, -10};
            ds->SetGeoTransform(const_cast<double *>(gt));
            OGRSpatialReference srs;
            srs.importFromEPSG(32632);
            char *wkt = nullptr;
            srs.exportToWkt(&wkt);
            ds->SetProjection(wkt);
            CPLFree(wkt);
            ds->GetRasterBand(1)->SetNoDataValue(-9999);
            std::vector<float> row(40);
            for (int y = 0; y < 30; y++)
            {
                for (int x = 0; x < 40; x++)
                    row[x] = (x == 5 && y == 5) ? -9999.0f : static_cast<float>(100 + x + y * 2);
                ASSERT_EQ(ds->GetRasterBand(1)->RasterIO(GF_Write, 0, y, 40, 1, row.data(), 40, 1, GDT_Float32, 0, 0), CE_None);
            }
        }

        char *out = nullptr;
        ASSERT_EQ(DDBGetRasterPointValue(io::toUtf8(source).c_str(), 10, 4, &out), DDBERR_NONE) << DDBGetLastError();
        const json point = json::parse(out);
        DDBFree(out);
        EXPECT_DOUBLE_EQ(point.at("value").get<double>(), 100.0 + 10 + 4 * 2.0);
        EXPECT_EQ(helper_.validations, 1);

        // The point value is read in place, with the answer of the validation
        ASSERT_EQ(DDBGetRasterPointValue(io::toUtf8(source).c_str(), 11, 4, &out), DDBERR_NONE) << DDBGetLastError();
        DDBFree(out);
        EXPECT_EQ(helper_.validations, 1) << "the file is validated once for all the analyses";

        // The no-data value is the file's: the pixel left out of the statistics is not counted
        ASSERT_EQ(DDBGetRasterAreaStats(io::toUtf8(source).c_str(), 0, 0, 39, 29, &out), DDBERR_NONE) << DDBGetLastError();
        const json stats = json::parse(out);
        DDBFree(out);
        EXPECT_DOUBLE_EQ(stats.at("min").get<double>(), 100.0);
        EXPECT_DOUBLE_EQ(stats.at("max").get<double>(), 100.0 + 39 + 29 * 2.0);
        EXPECT_EQ(stats.at("pixelCount").get<int>(), 40 * 30 - 1);
        EXPECT_EQ(helper_.requests, 0) << "no copy";
        EXPECT_FALSE(fs::exists(cache_ / "artefacts"));
    }
}

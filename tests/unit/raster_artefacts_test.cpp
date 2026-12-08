/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The files libddb wrote itself (raster_artefacts.h): which places are artefacts and which files
// are not, what opens as one, and the tiler that reads nothing else: a raster of a user is
// converted by the raster helper into the artefacts folder of the cache, and a COG of a build is
// tiled as it is. A photo is tiled from itself and leaves nothing in the cache.

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <typeinfo>
#include <vector>

#include "open_descriptors.h"
#include "build_layout.h"
#include "cog.h"
#include "ddb.h"
#include "exceptions.h"
#include "cpl_http.h"
#include "gdal_inc.h"
#include "gdal_open_policy.h"
#include "gdal_raii.h"
#include "merge_multispectral.h"
#include "photo_tile.h"
#include "photo_tiler.h"
#include "raster_tiler.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "geoproject.h"
#include "raster_artefacts.h"
#include "raster_cache.h"
#include "raster_helper.h"
#include "raster_stats.h"
#include "raster_test_utils.h"
#include "real_raster_helper.h"
#include "tilers_raster.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "tile_test_support.h"
#include "tilerhelper.h"
#include "userprofile.h"
#include "utils.h"
#include "vegetation.h"

namespace
{
    using namespace ddb;

    constexpr const char *kHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    void writeFile(const fs::path &file, const std::string &content)
    {
        fs::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    std::string readFile(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    // A small GeoTIFF in Web Mercator
    fs::path makeGeoTiff(const fs::path &file, int epsg = 3857)
    {
        fs::create_directories(file.parent_path());
        testutils::GeoRasterSpec spec;
        spec.width = 300;
        spec.height = 200;
        spec.bands = 3;
        spec.epsg = epsg;
        spec.originX = epsg == 3857 ? 1000000.0 : 500000.0;
        spec.originY = epsg == 3857 ? 5000000.0 : 5000000.0;
        spec.pixelSize = 2.0;
        spec.value = [](int band, int x, int y) { return static_cast<double>((x * band + y * 3) % 256); };
        return testutils::createGeoRaster(file, spec);
    }

    // The cache of the test, apart from the one of the user
    class RasterArtefacts : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            area_ = std::make_unique<TestArea>(std::string("RasterArtefacts.") +
                                                   ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                               true);
            cache_ = area_->getPath("cache");
            config_ = std::make_unique<ScopedProcessConfig>(json{{"cacheDir", io::toUtf8(cache_)}}.dump());
            dataset_ = area_->getPath("dataset");
            build_ = dataset_ / DDB_FOLDER / DDB_BUILD_PATH / kHash;
            request_ = std::make_unique<raster::RequestFolder>("test-");
        }

        void TearDown() override
        {
            RasterCache::instance().clear();
            request_.reset();
        }

        // The folder of a request of the test: a place of artefacts while the test runs
        const fs::path &artefacts() const { return request_->path(); }

        // The folders of the requests that are left in the cache of the test, the test's own left out
        std::vector<fs::path> requestFolders() const
        {
            std::vector<fs::path> folders;
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(raster::requestsDir(), ec))
                if (entry.path() != request_->path())
                    folders.push_back(entry.path());
            return folders;
        }

        std::unique_ptr<TestArea> area_;
        std::unique_ptr<ScopedProcessConfig> config_;
        std::unique_ptr<raster::RequestFolder> request_;
        fs::path cache_;
        fs::path dataset_;
        fs::path build_;
    };

    // ------------------------------------------------------------------ the places

    TEST_F(RasterArtefacts, theOutputsOfABuildThatGdalReadsAreArtefacts)
    {
        const fs::path cog = makeGeoTiff(build_ / CogBuildSubfolder / CogFileName);
        writeFile(build_ / VectorBuildSubfolder / VectorGpkgFileName, "gpkg");
        writeFile(build_ / MvtBuildSubfolder / "3" / "4" / "5.pbf", "tile");
        writeFile(build_ / MvtBuildSubfolder / MvtMetadataFileName, "{}");

        EXPECT_TRUE(raster::isLibddbArtefact(cog));
        EXPECT_TRUE(raster::isLibddbArtefact(build_ / VectorBuildSubfolder / VectorGpkgFileName));
        EXPECT_TRUE(raster::isLibddbArtefact(build_ / MvtBuildSubfolder / "3" / "4" / "5.pbf"));
        // The place is what counts: the file need not exist (a build about to write it)
        EXPECT_TRUE(raster::isLibddbArtefact(dataset_ / DDB_FOLDER / DDB_BUILD_PATH / kHash / CogBuildSubfolder / CogFileName));
        // A path with a dot segment is judged by where it leads
        EXPECT_TRUE(raster::isLibddbArtefact(build_ / "vec" / ".." / CogBuildSubfolder / CogFileName));
    }

    TEST_F(RasterArtefacts, otherFilesUnderTheBuildFolderAreNot)
    {
        makeGeoTiff(build_ / "foo.tif");
        makeGeoTiff(build_ / CogBuildSubfolder / "other.tif");
        writeFile(build_ / CogBuildSubfolder / (std::string(CogFileName) + ".stats.json"), "{}");
        writeFile(build_ / VectorBuildSubfolder / VectorLocalFileName, "{}");
        // The content of an extracted archive, and the outputs of the types GDAL does not read
        writeFile(build_ / Tiles3DBuildSubfolder / TilesetFileName, "{}");
        makeGeoTiff(build_ / Tiles3DBuildSubfolder / "texture.tif");
        // A name that is not a build hash, a folder that is not the build root, no build root at all
        makeGeoTiff(dataset_ / DDB_FOLDER / DDB_BUILD_PATH / "notahash" / CogBuildSubfolder / CogFileName);
        makeGeoTiff(dataset_ / DDB_FOLDER / "other" / kHash / CogBuildSubfolder / CogFileName);
        makeGeoTiff(dataset_ / CogBuildSubfolder / CogFileName);
        // The scratch folder of a build that is not finished
        makeGeoTiff(build_ / (std::string(CogBuildSubfolder) + TempFolderInfix + "x") / CogFileName);

        for (const auto &entry : fs::recursive_directory_iterator(dataset_))
            EXPECT_FALSE(raster::isLibddbArtefact(entry.path())) << entry.path();
        EXPECT_FALSE(raster::isLibddbArtefact(fs::path()));
        EXPECT_FALSE(raster::isLibddbArtefact(build_));
        EXPECT_FALSE(raster::isLibddbArtefact(build_ / CogBuildSubfolder));
    }

#ifndef _WIN32
    TEST_F(RasterArtefacts, aLinkIsFollowedBeforeThePlaceIsJudged)
    {
        const fs::path outside = makeGeoTiff(area_->getPath("outside") / "secret.tif");

        // A link in the place of the COG of a build, and one in the folder of a request
        fs::create_directories(build_ / CogBuildSubfolder);
        fs::create_symlink(outside, build_ / CogBuildSubfolder / CogFileName);
        fs::create_symlink(outside, artefacts() / "link.tif");
        // A link to a folder: what is below it is outside
        fs::create_directory_symlink(area_->getPath("outside"), artefacts() / "folder");

        EXPECT_FALSE(raster::isLibddbArtefact(build_ / CogBuildSubfolder / CogFileName));
        EXPECT_FALSE(raster::isLibddbArtefact(artefacts() / "link.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(artefacts() / "folder" / "secret.tif"));
        EXPECT_THROW(raster::requireArtefact(artefacts() / "link.tif"), GDALException);

        // A link from outside to a file that is one is judged by the file
        const fs::path real = makeGeoTiff(artefacts() / "real.tif");
        fs::create_symlink(real, area_->getPath("outside") / "to-artefact.tif");
        EXPECT_TRUE(raster::isLibddbArtefact(area_->getPath("outside") / "to-artefact.tif"));
    }
#endif

    TEST_F(RasterArtefacts, theFolderOfALiveRequestHoldsArtefactsAndTheRestOfTheCacheDoesNot)
    {
        EXPECT_EQ(artefacts().parent_path(), cache_ / "requests");
        EXPECT_TRUE(raster::isLibddbArtefact(artefacts() / "a.tif"));
        EXPECT_TRUE(raster::isLibddbArtefact(artefacts() / "sub" / "cog.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(artefacts())) << "the folder itself is not a file";

        // A folder of the requests folder that no request of this process holds (one a crash left), the
        // artefact cache of an earlier version, and the rest of the cache are not
        fs::create_directories(raster::requestsDir() / "cog-left");
        EXPECT_FALSE(raster::isLibddbArtefact(raster::requestsDir() / "cog-left" / "cog.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(raster::requestsDir() / "a.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(cache_ / "artefacts" / "a.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(cache_ / "artefacts" / "normalized" / "a.tif"));
        // A download in the tiles folder is somebody else's file, whatever its name
        const fs::path download = makeGeoTiff(UserProfile::get()->getTilesDir() / "0123456789abcdef.tif");
        EXPECT_FALSE(raster::isLibddbArtefact(download));
        EXPECT_FALSE(raster::isLibddbArtefact(UserProfile::get()->getThumbsDir() / "a.webp"));
        EXPECT_FALSE(raster::isLibddbArtefact(artefacts() / ".." / ".." / "tiles" / "0123456789abcdef.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(io::concat(artefacts(), "-not") / "a.tif"));
        EXPECT_FALSE(raster::isLibddbArtefact(area_->getPath("elsewhere.tif")));

        // Once the request goes, its place is no artefact place any more
        const fs::path gone = artefacts() / "a.tif";
        request_.reset();
        EXPECT_FALSE(raster::isLibddbArtefact(gone));
        request_ = std::make_unique<raster::RequestFolder>("test-");
    }

    // ------------------------------------------------------------------ opening

    TEST_F(RasterArtefacts, aFileThatIsNotAnArtefactIsNotOpened)
    {
        const fs::path raw = makeGeoTiff(area_->getPath("raw.tif"));
        try
        {
            raster::requireArtefact(raw);
            FAIL() << "no exception";
        }
        catch (const GDALException &e)
        {
            EXPECT_NE(std::string(e.what()).find("not a file libddb wrote"), std::string::npos) << e.what();
        }
        EXPECT_THROW(raster::openArtefactVector(raw), GDALException);

        // The same file in the folder of a request is one, and the host reads it as it is
        const fs::path copy = artefacts() / "raw.tif";
        fs::copy_file(raw, copy);
        EXPECT_NO_THROW(raster::requireArtefact(copy));
        const auto raster = tilers::Raster::openInput(io::toUtf8(copy));
        ASSERT_TRUE(raster);
        EXPECT_EQ(raster->file(), copy);
        EXPECT_EQ(raster->width(), 300);
    }

    // The host reads an artefact as a TIFF and nothing else: a VRT (a list of other files), a PNG or a
    // GeoPackage in the place of an artefact is no raster to it
    TEST_F(RasterArtefacts, anArtefactThatIsNoTiffIsNoRaster)
    {
        const fs::path real = makeGeoTiff(artefacts() / "real.tif");

        // A VRT is a list of files to read, wherever it is and whatever it is named
        const std::string vrt = "<VRTDataset rasterXSize=\"300\" rasterYSize=\"200\"><VRTRasterBand dataType=\"Byte\" band=\"1\">"
                                "<SimpleSource><SourceFilename relativeToVRT=\"0\">" +
                                io::toUtf8(real) +
                                "</SourceFilename><SourceBand>1</SourceBand></SimpleSource></VRTRasterBand></VRTDataset>";
        writeFile(artefacts() / "list.vrt", vrt);
        writeFile(artefacts() / "disguised.tif", vrt);
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(artefacts() / "list.vrt")));
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(artefacts() / "disguised.tif")));

        // A PNG with the name of a GeoTIFF is no GeoTIFF
        const fs::path png = artefacts() / "image.tif";
        GDALDatasetH source = GDALOpen(io::toUtf8(real).c_str(), GA_ReadOnly);
        ASSERT_NE(source, nullptr);
        GDALClose(GDALCreateCopy(GDALGetDriverByName("PNG"), io::toUtf8(png).c_str(), source, FALSE, nullptr, nullptr, nullptr));
        GDALClose(source);
        ASSERT_TRUE(fs::exists(png));
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(png)));

        // A GeoTIFF is not a vector, and a raster open does not take a GeoPackage
        EXPECT_FALSE(raster::openArtefactVector(real));
        const fs::path gpkg = artefacts() / "layers.gpkg";
        {
            GDALDatasetH dataset = GDALCreate(GDALGetDriverByName("GPKG"), io::toUtf8(gpkg).c_str(), 0, 0, 0, GDT_Unknown, nullptr);
            ASSERT_NE(dataset, nullptr);
            GDALDatasetCreateLayer(dataset, "points", nullptr, wkbPoint, nullptr);
            GDALClose(dataset);
        }
        EXPECT_FALSE(tilers::Raster::openInput(io::toUtf8(gpkg)));
        const auto layers = raster::openArtefactVector(gpkg);
        ASSERT_TRUE(layers);
        EXPECT_EQ(GDALDatasetGetLayerCount(datasetHandle(layers)), 1);

        EXPECT_TRUE(tilers::Raster::openInput(io::toUtf8(real)));
    }

    TEST_F(RasterArtefacts, aRasterWhoseMetadataNamesAnotherDatasetIsReadWithoutIt)
    {
        // The metadata GDAL would open the named dataset from (the overviews of a raster, the arrays of
        // a geolocation) came from a file of a user if it is in a copy: the host reads the raster
        // alone, with its own overviews
        const fs::path elsewhere = makeGeoTiff(area_->getPath("elsewhere.tif"));
        const std::pair<const char *, const char *> items[] = {
            {"OVERVIEWS", "OVERVIEW_FILE"}, {"GEOLOCATION", "X_DATASET"}, {"GEOLOCATION", "Y_DATASET"}};
        for (const auto &[domain, item] : items)
        {
            SCOPED_TRACE(item);
            const fs::path artefact = makeGeoTiff(artefacts() / (std::string(item) + ".tif"));
            {
                auto update = adoptDataset(GDALOpenEx(io::toUtf8(artefact).c_str(), GDAL_OF_RASTER | GDAL_OF_UPDATE,
                                                      nullptr, nullptr, nullptr));
                ASSERT_TRUE(update);
                ASSERT_EQ(GDALSetMetadataItem(datasetHandle(update), item, io::toUtf8(elsewhere).c_str(), domain),
                          CE_None);
            }
            const auto raster = tilers::Raster::openInput(io::toUtf8(artefact));
            ASSERT_TRUE(raster);
            EXPECT_TRUE(raster->overviews().empty());
            EXPECT_EQ(raster->file(), artefact);
        }
    }

    TEST_F(RasterArtefacts, theGuardOfTheOpenPolicyIsTheOneAnArtefactOpensWith)
    {
        const fs::path file = makeGeoTiff(artefacts() / "guarded.tif");
        EXPECT_EQ(CPLGetThreadLocalConfigOption("CPL_VSIL_CURL_ALLOWED_FILENAME", nullptr), nullptr);
        {
            const gdalopen::NoNetworkWhileOpening guard(io::toUtf8(file));
            EXPECT_STREQ(CPLGetThreadLocalConfigOption("CPL_VSIL_CURL_ALLOWED_FILENAME", nullptr),
                         io::toUtf8(file).c_str());
            // A request is refused without reaching anything
            CPLHTTPResult *result = CPLHTTPFetch("http://127.0.0.1:9/", nullptr);
            ASSERT_NE(result, nullptr);
            EXPECT_NE(result->nStatus, 0);
            ASSERT_NE(result->pszErrBuf, nullptr);
            EXPECT_NE(std::string(result->pszErrBuf).find("no request is made"), std::string::npos) << result->pszErrBuf;
            CPLHTTPDestroyResult(result);
        }
        EXPECT_EQ(CPLGetThreadLocalConfigOption("CPL_VSIL_CURL_ALLOWED_FILENAME", nullptr), nullptr);
    }

    TEST_F(RasterArtefacts, aFileOfTheMemoryFileSystemIsAnArtefactAndOpensAsAGeoPackage)
    {
        EXPECT_TRUE(raster::isLibddbArtefact("/vsimem/ddb-abc.gpkg"));
        EXPECT_FALSE(raster::isLibddbArtefact("/vsimem/../etc/passwd"));
        EXPECT_FALSE(raster::isLibddbArtefact("/vsimemory/a.gpkg"));
        EXPECT_FALSE(raster::isLibddbArtefact("/vsicurl/http://example.com/a.tif"));

        const VsiMemFile memory = VsiMemFile::unique("artefact-test-", ".gpkg");
        {
            GDALDatasetH dataset = GDALCreate(GDALGetDriverByName("GPKG"), memory.c_str(), 0, 0, 0, GDT_Unknown, nullptr);
            ASSERT_NE(dataset, nullptr);
            GDALDatasetCreateLayer(dataset, "points", nullptr, wkbPoint, nullptr);
            GDALClose(dataset);
        }
        const auto layers = raster::openArtefactVector(io::fromUtf8(memory.path()));
        ASSERT_TRUE(layers);
        EXPECT_EQ(GDALDatasetGetLayerCount(datasetHandle(layers)), 1);
    }

    TEST_F(RasterArtefacts, aLinkedFolderInThePlaceOfARoleFolderIsNotAnArtefact)
    {
#ifdef _WIN32
        GTEST_SKIP() << "creating a link needs a privilege on Windows";
#else
        // The folder of the COG of a build is a link to a folder somebody else wrote
        const fs::path outside = area_->getPath("outside");
        makeGeoTiff(outside / CogFileName);
        fs::create_directories(build_);
        fs::create_directory_symlink(outside, build_ / CogBuildSubfolder);
        EXPECT_FALSE(raster::isLibddbArtefact(build_ / CogBuildSubfolder / CogFileName));
        EXPECT_THROW(raster::requireArtefact(build_ / CogBuildSubfolder / CogFileName), GDALException);

        // The build folder itself, and the dataset above it
        const fs::path real = makeGeoTiff(dataset_ / "real-build" / CogBuildSubfolder / CogFileName);
        fs::create_directory_symlink(dataset_ / "real-build", dataset_ / DDB_FOLDER / DDB_BUILD_PATH / "linked");
        EXPECT_FALSE(raster::isLibddbArtefact(dataset_ / DDB_FOLDER / DDB_BUILD_PATH / "linked" / CogBuildSubfolder / CogFileName));
        EXPECT_FALSE(raster::isLibddbArtefact(real));
#endif
    }

    TEST_F(RasterArtefacts, aPathThatClimbsOutOfTheBuildFolderIsJudgedByWhereItLeads)
    {
        const fs::path planted = makeGeoTiff(area_->getPath("outside") / "x" / CogBuildSubfolder / CogFileName);
        // The role path of a build, reached from another build by dot segments: that build's
        EXPECT_TRUE(raster::isLibddbArtefact(build_ / ".." / kHash / CogBuildSubfolder / CogFileName));
        // Out of the build root into a folder that only looks like one
        EXPECT_FALSE(raster::isLibddbArtefact(build_ / ".." / ".." / ".." / ".." / "outside" / "x" / CogBuildSubfolder / CogFileName));
        EXPECT_FALSE(raster::isLibddbArtefact(build_ / CogBuildSubfolder / ".." / ".." / ".." / ".." / ".." / "outside" / "x" / CogBuildSubfolder / CogFileName));
        EXPECT_FALSE(raster::isLibddbArtefact(planted));
        EXPECT_THROW(raster::requireArtefact(planted), GDALException);
    }

    TEST_F(RasterArtefacts, aFileTheHelperJustWroteIsCheckedWhereverItIs)
    {
        // Not an artefact by place, and not refused for it: it is what the helper wrote just now
        const fs::path written = makeGeoTiff(area_->getPath("export.tif"));
        EXPECT_THROW(raster::requireArtefact(written), GDALException);
        EXPECT_TRUE(raster::writtenRasterOpens(written));

        // Only a regular file that is a TIFF
        EXPECT_FALSE(raster::writtenRasterOpens(area_->getPath("missing.tif")));
        EXPECT_FALSE(raster::writtenRasterOpens(area_->getPath("outside")));
        writeFile(area_->getPath("list.vrt"), "<VRTDataset rasterXSize=\"1\" rasterYSize=\"1\"/>");
        EXPECT_FALSE(raster::writtenRasterOpens(area_->getPath("list.vrt")));
        writeFile(area_->getPath("truncated.tif"), std::string("II*\0\x08\0\0\0", 8));
        EXPECT_FALSE(raster::writtenRasterOpens(area_->getPath("truncated.tif")));
#ifndef _WIN32
        fs::create_symlink(written, area_->getPath("link.tif"));
        EXPECT_FALSE(raster::writtenRasterOpens(area_->getPath("link.tif")));
#endif
    }

    // The check of what the helper wrote leaves the file closed: the caller renames it next, which
    // Windows refuses while a process holds it open
    TEST_F(RasterArtefacts, theCheckOfAWrittenRasterLeavesItClosed)
    {
        const fs::path written = makeGeoTiff(area_->getPath("produced.tif"));
        ASSERT_TRUE(raster::writtenRasterOpens(written));
        if (testutil::openDescriptorsOf(written) >= 0)
        {
            EXPECT_EQ(testutil::openDescriptorsOf(written), 0);
        }
        std::error_code ec;
        fs::rename(written, area_->getPath("published.tif"), ec);
        EXPECT_FALSE(ec) << ec.message();
        EXPECT_TRUE(raster::writtenRasterOpens(area_->getPath("published.tif")));
    }

    // ------------------------------------------------------------------ names and folders

    TEST_F(RasterArtefacts, aRequestFolderIsPrivateInTheRequestsFolderAndGoneWithItsOwner)
    {
        fs::path folder;
        {
            const raster::RequestFolder request("test-");
            folder = request.path();
            EXPECT_EQ(folder.parent_path(), raster::requestsDir());
            EXPECT_TRUE(raster::isLibddbArtefact(folder / "out.tif"));
#ifndef _WIN32
            EXPECT_EQ(fs::status(folder).permissions() & fs::perms::all, fs::perms::owner_all);
#endif
            EXPECT_TRUE(fs::is_directory(folder));
        }
        EXPECT_FALSE(fs::exists(folder));
        EXPECT_FALSE(raster::isLibddbArtefact(folder / "out.tif"));
    }

    TEST_F(RasterArtefacts, publishingReplacesTheTargetWithTheWholeFile)
    {
        const fs::path target = artefacts() / "target.tif";
        writeFile(target, "old");
        const raster::RequestFolder request("publish-");
        writeFile(request.path() / "new.tif", "new content");

        raster::publishArtefact(request.path() / "new.tif", target);

        EXPECT_EQ(readFile(target), "new content");
        EXPECT_FALSE(fs::exists(request.path() / "new.tif"));
        EXPECT_THROW(raster::publishArtefact(request.path() / "missing.tif", target), FSException);
        EXPECT_EQ(readFile(target), "new content") << "a failed publish leaves the target as it was";
    }

    // ------------------------------------------------------------------ the tiler

    // Stands in for the raster helper: a file of a user is whatever the test names, the answer to a
    // probe is a GeoRaster, and the COG is a prepared one that is copied to where the host asks.
    // Every request is recorded. Nothing reads the file of the user, so the tiler cannot have
    // made its tiles from it unless it opened it itself.
    class ConvertingHelper : public raster::IRasterHelper
    {
      public:
        explicit ConvertingHelper(fs::path cog) : cog_(std::move(cog)) {}

        raster::ProbeResult probe(const fs::path &path, const raster::ProbeParams &) override
        {
            record("probe", path);
            raster::ProbeResult result;
            result.type = "GeoRaster";
            return result;
        }
        PointCloudInfo pointCloudInfo(const fs::path &) override
        {
            ADD_FAILURE() << "no point cloud info is asked for";
            return PointCloudInfo();
        }
        void thumbnail(const fs::path &, const fs::path &, const raster::ThumbnailParams &) override
        {
            ADD_FAILURE() << "no thumbnail is asked for";
        }
        // An opaque tile of the size asked for, in the format asked for
        void photoTile(const fs::path &path, const fs::path &out, const raster::PhotoTileParams &params) override
        {
            record("photoTile", path);
            lastTileOut = out;
            lastTileParams = params;
            RasterImage image(params.tileSize, params.tileSize, 3, false);
            std::fill(image.color.begin(), image.color.end(), uint8_t{200});
            EncodeOptions options;
            options.format = params.format;
            TileEncoder::write(image, options, io::toUtf8(out));
        }
        void normalize(const fs::path &, const fs::path &, const json &) override
        {
            ADD_FAILURE() << "no normalization is asked for";
        }
        void geoproject(const fs::path &, const fs::path &, const json &) override
        {
            ADD_FAILURE() << "no photo is projected";
        }
        void buildCog(const fs::path &path, const fs::path &out, const json &params, const raster::ProgressCallback &) override
        {
            record("cog", path);
            lastCogOut = out;
            lastCogParams = params;
            fs::copy_file(cog_, out, fs::copy_options::overwrite_existing);
        }
        json buildCopc(const fs::path &, const fs::path &, const json &, const raster::ProgressCallback &) override
        {
            ADD_FAILURE() << "no point cloud is built";
            return json::object();
        }
        void buildVector(const fs::path &, const fs::path &, const json &, const raster::ProgressCallback &) override
        {
            ADD_FAILURE() << "no vector is built";
        }
        void sampleCloud(const fs::path &, const fs::path &, const json &, const raster::ProgressCallback &) override
        {
            ADD_FAILURE() << "no cloud is sampled";
        }
        json operate(const char *op, const fs::path &, const fs::path &, const json &,
                     const raster::ProgressCallback &) override
        {
            ADD_FAILURE() << "no operation: " << op;
            return json::object();
        }

        size_t count(const std::string &op) const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t n = 0;
            for (const auto &[name, path] : requests_)
                n += name == op;
            return n;
        }
        fs::path pathOf(const std::string &op) const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &[name, path] : requests_)
                if (name == op)
                    return path;
            return {};
        }

        fs::path lastCogOut;
        json lastCogParams;
        fs::path lastTileOut;
        raster::PhotoTileParams lastTileParams;

      private:
        void record(const std::string &op, const fs::path &path)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requests_.emplace_back(op, path);
        }

        fs::path cog_;
        mutable std::mutex mutex_;
        std::vector<std::pair<std::string, fs::path>> requests_;
    };

    // The tile at the deepest zoom of the middle of the raster `tiler` reads, asked of `source`
    TileRequest middleTile(const fs::path &source, Tiler &tiler, bool force = false)
    {
        const int z = tiler.getMinMaxZ().max;
        const auto bounds = tiler.getMinMaxCoordsForZ(z);
        return testTile(source, z, (bounds.min.x + bounds.max.x) / 2, (bounds.min.y + bounds.max.y) / 2, 256, false, force);
    }

    // The same, from the artefact itself
    TileRequest middleTile(const fs::path &source, const fs::path &artefact)
    {
        RasterTiler tiler(io::toUtf8(artefact), "", 256);
        return middleTile(source, tiler);
    }

    std::vector<uint8_t> memoryTile(TileRequest request)
    {
        uint8_t *buffer = nullptr;
        int size = 0;
        request.outBuffer = &buffer;
        request.outBufferSize = &size;
        TilerHelper::getTile(request);
        return testutils::takeBuffer(buffer, size);
    }

    TEST_F(RasterArtefacts, aRawRasterIsTiledFromTheCogOfARequestAndNeverOpenedByTheTiler)
    {
        const fs::path preparedCog = makeGeoTiff(area_->getPath("prepared") / "cog.tif");
        // A file GDAL cannot open: only the helper (here, the stand-in) converts it
        const fs::path raw = area_->getPath("raw.tif");
        writeFile(raw, "bytes that no driver of GDAL opens");
        ConvertingHelper helper(preparedCog);
        const raster::ScopedRasterHelper installed(helper);

        auto tiler = TilerHelper::tilerFor(raw, "", 256);

        EXPECT_EQ(helper.count("cog"), 1u);
        EXPECT_EQ(helper.pathOf("cog"), raw);
        // The helper wrote into the folder of a request, which the tiler reads and keeps
        const fs::path cog = helper.lastCogOut;
        EXPECT_EQ(cog.parent_path().parent_path(), raster::requestsDir());
        EXPECT_TRUE(raster::isLibddbArtefact(cog));
        EXPECT_TRUE(helper.lastCogParams.contains("threads"));

        // The tiles come from the COG: the tiler of the raw file refuses it, the helper's COG serves
        EXPECT_THROW(RasterTiler(io::toUtf8(raw), "", 256), GDALException);
        const TileRequest request = middleTile(raw, *tiler);
        tiler.reset();
        EXPECT_FALSE(fs::exists(cog.parent_path())) << "the COG outlived its tiler";

        // The tiles of a request: one more COG, for the tiler the tiles keep while they are asked for
        const std::vector<uint8_t> tile = memoryTile(request);
        EXPECT_FALSE(tile.empty());
        EXPECT_EQ(tile, memoryTile(request));
        EXPECT_EQ(helper.count("cog"), 2u);

        // A forced tile is converted again
        TileRequest forced = request;
        forced.source.forceRecreate = true;
        EXPECT_EQ(memoryTile(forced), tile);
        EXPECT_EQ(helper.count("cog"), 3u);
        RasterCache::instance().clear();
        EXPECT_TRUE(requestFolders().empty()) << "a COG outlived its tiler";
        EXPECT_FALSE(fs::exists(cache_ / "artefacts")) << "a COG was kept";
    }

    TEST_F(RasterArtefacts, theTilesOfARawRasterAreTheTilesOfItsCog)
    {
        // The real program: the COG it builds is the one the tiles come from
        const fs::path raw = makeGeoTiff(area_->getPath("raw.tif"), 32632);
        const fs::path cog = artefacts() / "cog.tif";
        buildCog(io::toUtf8(raw), io::toUtf8(cog));

        const auto tiler = TilerHelper::tilerFor(raw, "", 256);
        const TileRequest request = middleTile(raw, *tiler);
        EXPECT_EQ(memoryTile(request), memoryTile(middleTile(cog, cog)))
            << "the tiles of the raw file and of the COG are the same";
    }

    // The files below the artefacts folder of the cache (none when there is no such folder)
    std::vector<fs::path> filesInArtefacts(const fs::path &cache)
    {
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(cache / "artefacts", ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file())
                files.push_back(it->path());
        return files;
    }

    // The photo of the tests of its tiles, with the georeference its EXIF gives it
    struct TestPhoto
    {
        fs::path path;
        raster::PhotoGeoreference georeference;
    };

    TestPhoto downloadPhoto(TestArea &area)
    {
        TestPhoto photo;
        photo.path = area.downloadTestAsset(testDataUrl("images/DJI_0018.JPG"), "DJI_0018.JPG");
        std::string problem;
        const auto georeference = photoGeoreferenceOf(photo.path, problem);
        if (!georeference)
            throw AppException("the test photo has no footprint: " + problem);
        photo.georeference = *georeference;
        return photo;
    }

    // The 256 px tile (TMS row) of zoom z that holds the point (x, y) of EPSG:3857
    TileInfo tileAt(double x, double y, int z)
    {
        const Projected2Di t = GlobalMercator(256).metersToTile(x, y, z);
        return TileInfo(t.x, t.y, z);
    }

    // The 256 px tile (TMS row) in the middle of what the tiler shows at zoom z
    TileInfo middleOf(const Tiler &tiler, int z)
    {
        const BoundingBox<Projected2D> content = *tiler.contentBounds();
        return tileAt((content.min.x + content.max.x) / 2, (content.min.y + content.max.y) / 2, z);
    }

    std::vector<uint8_t> tileOf(Tiler &tiler, const TileInfo &t)
    {
        uint8_t *buffer = nullptr;
        int size = 0;
        tiler.tile(t.tz, t.tx, t.ty, ImageFormat::Png, &buffer, &size);
        return testutils::takeBuffer(buffer, size);
    }

    // Which tiles hold some of a footprint: one inside it (no corner of either inside the other), one across an
    // edge, one that only comes within the margin; not one beside it, nor one in the corner of the box of a
    // diamond that the diamond does not reach
    TEST(PhotoTileGeometry, aBoxMeetsTheFootprintWhereverTheyOverlap)
    {
        raster::PhotoGeoreference diamond;
        diamond.width = 100;
        diamond.height = 100;
        diamond.footprint = {{{0.0, 0.001}, {-0.001, 0.0}, {0.0, -0.001}, {0.001, 0.0}}};
        const auto corners = raster::photoCornersInMeters(diamond);
        const double r = corners[3].x; // the half diagonal in metres (111 m)
        const auto box = [](double x0, double y0, double x1, double y1) {
            return BoundingBox<Projected2D>(Projected2D(x0, y0), Projected2D(x1, y1));
        };
        EXPECT_TRUE(raster::footprintMeetsBox(diamond, box(-1, -1, 1, 1), 0)) << "inside";
        EXPECT_TRUE(raster::footprintMeetsBox(diamond, box(-r, -r, r, r), 0)) << "around";
        EXPECT_TRUE(raster::footprintMeetsBox(diamond, box(r / 2 - 1, -1, r, 1), 0)) << "across an edge";
        EXPECT_FALSE(raster::footprintMeetsBox(diamond, box(r + 1, -1, r + 2, 1), 0)) << "beside";
        EXPECT_TRUE(raster::footprintMeetsBox(diamond, box(r + 1, -1, r + 2, 1), 1.5)) << "within the margin";
        EXPECT_FALSE(raster::footprintMeetsBox(diamond, box(0.8 * r, 0.8 * r, r, r), 0)) << "the corner of the box";
        EXPECT_NEAR(raster::photoResolution(diamond), 2 * r / std::hypot(100.0, 100.0), 1e-9);
    }

    // A photo is tiled from itself, one tile per request of the helper: no COG of it is built, and nothing
    // lands in the artefacts of the cache, through the tile requests or a run of the tiler
    TEST_F(RasterArtefacts, aPhotoIsTiledFromItselfAndNothingOfItIsKept)
    {
        const TestPhoto photo = downloadPhoto(*area_);
        const PhotoTiler tiler(photo.path, "", 256, false, photo.georeference);
        const int z = tiler.getMinMaxZ().max;
        const TileInfo middle = middleOf(tiler, z);

        const std::vector<uint8_t> tile = memoryTile(testTile(photo.path, z, middle.tx, middle.ty, 256, false, false));
        const auto image = testutils::decodeImage(tile);
        EXPECT_EQ(image.width, 256);
        EXPECT_GT(std::count(image.alpha().begin(), image.alpha().end(), 255), 1000) << "the photo is in the tile";
        EXPECT_EQ(memoryTile(testTile(photo.path, z, middle.tx, middle.ty, 256, false, false)), tile)
            << "drawn again the same";

        std::ostringstream listed;
        TilerRun run;
        run.zRange = std::to_string(z - 2);
        TilerHelper::runTiler(photo.path, area_->getFolder("tiles"), listed, run);
        EXPECT_FALSE(listed.str().empty());

        const std::vector<fs::path> kept = filesInArtefacts(cache_);
        EXPECT_TRUE(kept.empty()) << io::toUtf8(kept.front());
    }

    // The tile is asked of the helper with the photo, its footprint and the tile; the helper writes it in a
    // folder of the request, which is gone with the request. A tile that holds nothing of the footprint is the
    // blank tile, made without the helper.
    TEST_F(RasterArtefacts, aPhotoTileIsAskedOfTheHelperOnlyWhereThePhotoIs)
    {
        const TestPhoto photo = downloadPhoto(*area_);
        ConvertingHelper helper(makeGeoTiff(area_->getPath("prepared") / "cog.tif"));
        const raster::ScopedRasterHelper installed(helper);
        const PhotoTiler tiler(photo.path, "", 256, false, photo.georeference);
        const int z = tiler.getMinMaxZ().max;
        const TileInfo middle = middleOf(tiler, z);

        uint8_t *buffer = nullptr;
        int size = 0;
        TileRequest request = testTile(photo.path, z, middle.tx, middle.ty, 256, false, false);
        request.format = "webp";
        request.outBuffer = &buffer;
        request.outBufferSize = &size;
        TilerHelper::getTile(request);
        const std::vector<uint8_t> tile = testutils::takeBuffer(buffer, size);

        EXPECT_EQ(helper.count("photoTile"), 1u);
        EXPECT_EQ(helper.count("cog"), 0u) << "no COG of the photo";
        EXPECT_EQ(helper.pathOf("photoTile"), photo.path);
        const raster::PhotoTileParams &sent = helper.lastTileParams;
        EXPECT_EQ(sent.width, photo.georeference.width);
        EXPECT_EQ(sent.height, photo.georeference.height);
        EXPECT_EQ(sent.footprint, photo.georeference.footprint);
        EXPECT_EQ(sent.z, z);
        EXPECT_EQ(sent.x, middle.tx);
        EXPECT_EQ(sent.y, middle.ty);
        EXPECT_TRUE(sent.tms) << "a request whose flag is false names a TMS row";
        EXPECT_EQ(sent.format, ImageFormat::Webp);
        EXPECT_EQ(testutils::decodeImage(tile).width, 256) << "the bytes the helper wrote";
        EXPECT_FALSE(fs::exists(helper.lastTileOut.parent_path())) << "the folder of the request is gone";

        // Far from the photo: blank, and the helper is not asked
        const std::vector<uint8_t> away =
            memoryTile(testTile(photo.path, z, middle.tx + 50, middle.ty, 256, false, false));
        const auto blank = testutils::decodeImage(away);
        EXPECT_EQ(std::count(blank.alpha().begin(), blank.alpha().end(), 0), 256 * 256);
        EXPECT_EQ(helper.count("photoTile"), 1u);
        EXPECT_TRUE(filesInArtefacts(cache_).empty());
    }

    // The five bands of the MicaSense capture IMG_0180 merged into one file: a GeoImage (a TIFF without a
    // georeference of its own, placed by the position of its camera) whose five bands a formula or a band
    // choice can use
    TestPhoto mergedCapture(TestArea &area)
    {
        std::vector<std::string> bands;
        for (int i = 1; i <= 5; i++)
        {
            const std::string name = "IMG_0180_" + std::to_string(i) + ".tif";
            bands.push_back(io::toUtf8(area.downloadTestAsset(testDataUrl("multispectral/" + name), name)));
        }
        TestPhoto photo;
        photo.path = area.getPath("IMG_0180_merged.tif");
        mergeMultispectral(bands, io::toUtf8(photo.path));
        std::string problem;
        const auto georeference = photoGeoreferenceOf(photo.path, problem);
        if (!georeference)
            throw AppException("the merged capture has no footprint: " + problem);
        photo.georeference = *georeference;
        return photo;
    }

    ThumbVisParams visualization(const std::string &formula, const std::string &colormap = "",
                                 const std::string &bands = "", const std::string &rescale = "")
    {
        ThumbVisParams vis;
        vis.formula = formula;
        vis.colormap = colormap;
        vis.bands = bands;
        vis.rescale = rescale;
        return vis;
    }

    std::vector<uint8_t> styledTile(const fs::path &source, int z, const TileInfo &t, const ThumbVisParams &vis)
    {
        TileRequest request = testTile(source, z, t.tx, t.ty, 256, false, false);
        request.visParams = vis;
        return memoryTile(request);
    }

    // What a call does, as the exception it throws is told (its type and its message)
    template <typename Call> std::string outcomeOf(const Call &call)
    {
        try
        {
            call();
        }
        catch (const std::exception &e)
        {
            return std::string(typeid(e).name()) + ": " + e.what();
        }
        return "";
    }

    std::vector<uint8_t> styledTileOf(Tiler &tiler, const TileInfo &t, const ThumbVisParams &vis)
    {
        uint8_t *buffer = nullptr;
        int size = 0;
        tiler.tile(t.tz, t.tx, t.ty, vis, ImageFormat::Png, &buffer, &size);
        return testutils::takeBuffer(buffer, size);
    }

    // The tiler of a COG of the photo that the test makes itself, in a folder of its own that goes with the tiler: the
    // path the tiles of a GeoRaster take
    std::unique_ptr<RasterTiler> cogTilerOf(const TestPhoto &photo)
    {
        auto request = std::make_unique<raster::RequestFolder>("test-cog-");
        const fs::path cog = request->path() / "cog.tif";
        buildCogInPrivateFolder(io::toUtf8(photo.path), cog, {}, photo.georeference);
        auto tiler = std::make_unique<RasterTiler>(io::toUtf8(cog), "", 256);
        tiler->keep(std::move(request));
        return tiler;
    }

    // The raster helper of the program, which counts the COGs it is asked for and fails as many of the next ones
    // as the test says
    class CogCountingHelper : public testutils::RealRasterHelper
    {
      public:
        void buildCog(const fs::path &path, const fs::path &out, const json &params,
                      const raster::ProgressCallback &progress) override
        {
            builds++;
            if (failing > 0)
            {
                failing--;
                throw GDALException("The COG build fails, as the test asks");
            }
            RealRasterHelper::buildCog(path, out, params, progress);
        }

        std::atomic<int> builds{0};
        std::atomic<int> failing{0};
    };

    // The colors of the pixels of a tile that are not transparent
    std::set<std::array<uint8_t, 3>> opaqueColors(const std::vector<uint8_t> &tile)
    {
        const auto image = testutils::decodeImage(tile);
        std::set<std::array<uint8_t, 3>> colors;
        for (size_t i = 0; i < image.alpha().size(); i++)
            if (image.alpha()[i] != 0)
                colors.insert({image.bands[0][i], image.bands[1][i], image.bands[2][i]});
        return colors;
    }

    std::array<uint8_t, 3> rgbOf(const ColormapEntry &entry)
    {
        return {entry.r, entry.g, entry.b};
    }

    // The visualization parameters apply to the tile of a GeoImage as they do to the tile of a GeoRaster: the
    // formula with its colormap, the choice of bands, and no parameter at all is the plain tile
    TEST_F(RasterArtefacts, theTileOfAGeoImageIsDrawnWithTheVisualizationParameters)
    {
        const TestPhoto photo = mergedCapture(*area_);
        const PhotoTiler tiler(photo.path, "", 256, false, photo.georeference);
        const int z = tiler.getMinMaxZ().max;
        const TileInfo middle = middleOf(tiler, z);

        const std::vector<uint8_t> plain = memoryTile(testTile(photo.path, z, middle.tx, middle.ty, 256, false, false));
        const std::vector<uint8_t> ndvi = styledTile(photo.path, z, middle, visualization("NDVI", "rdylgn"));
        const std::vector<uint8_t> vari = styledTile(photo.path, z, middle, visualization("VARI"));
        const std::vector<uint8_t> falseColor = styledTile(photo.path, z, middle, visualization("", "", "4,3,1"));
        const std::vector<uint8_t> rescaled = styledTile(photo.path, z, middle, visualization("NDVI", "rdylgn", "", "0,0.5"));

        // Four requests that differ in a parameter give four images; the rescale changes the range of the colors
        const std::vector<std::vector<uint8_t>> tiles = {plain, ndvi, vari, falseColor};
        for (size_t a = 0; a < tiles.size(); a++)
        {
            EXPECT_FALSE(tiles[a].empty()) << a;
            for (size_t b = a + 1; b < tiles.size(); b++)
                EXPECT_NE(tiles[a], tiles[b]) << "the tiles " << a << " and " << b << " are the same image";
        }
        EXPECT_NE(rescaled, ndvi) << "the rescale was not applied";

        // The photo is in the tile, drawn in the colors of the colormap: the plain tile is the first three bands
        const auto image = testutils::decodeImage(ndvi);
        EXPECT_EQ(image.width, 256);
        EXPECT_GT(std::count(image.alpha().begin(), image.alpha().end(), 255), 1000) << "the photo is in the tile";
        const Colormap *rdylgn = VegetationEngine::instance().getColormap("rdylgn");
        ASSERT_NE(rdylgn, nullptr);
        std::set<std::array<uint8_t, 3>> ramp;
        for (const ColormapEntry &entry : rdylgn->entries)
            ramp.insert(rgbOf(entry));
        const auto colors = opaqueColors(ndvi);
        EXPECT_GT(colors.size(), 10u) << "the NDVI of a field varies";
        for (const auto &color : colors)
            EXPECT_TRUE(ramp.contains(color)) << "a pixel is not a color of rdylgn: " << int(color[0]) << ","
                                              << int(color[1]) << "," << int(color[2]);

        // An NDVI is between -1 and 1: below a range that starts at 2 every pixel is the first color of the ramp
        // (the red end), above one that ends at -2 the last (the green end)
        using Colors = std::set<std::array<uint8_t, 3>>;
        EXPECT_EQ(opaqueColors(styledTile(photo.path, z, middle, visualization("NDVI", "rdylgn", "", "2,3"))),
                  Colors{rgbOf(rdylgn->entries[0])});
        EXPECT_EQ(opaqueColors(styledTile(photo.path, z, middle, visualization("NDVI", "rdylgn", "", "-3,-2"))),
                  Colors{rgbOf(rdylgn->entries[255])});

        // No parameter set is the plain tile, whether the request has no visualization or an empty one
        EXPECT_EQ(styledTile(photo.path, z, middle, ThumbVisParams()), plain);
    }

    // The tile of a GeoImage with parameters is the tile the COG of the same photo gives with them, which is the
    // path a GeoRaster takes, and a parameter the raster tiles refuse is refused in the same way
    TEST_F(RasterArtefacts, theTileOfAGeoImageIsThatOfItsCogWithTheSameParameters)
    {
        const TestPhoto photo = mergedCapture(*area_);
        const PhotoTiler tiler(photo.path, "", 256, false, photo.georeference);
        const int z = tiler.getMinMaxZ().max;
        const TileInfo middle = middleOf(tiler, z);

        const auto reference = cogTilerOf(photo);
        const auto referenceTile = [&](const ThumbVisParams &vis) { return styledTileOf(*reference, middle, vis); };

        for (const ThumbVisParams &vis : {visualization("NDVI", "rdylgn"), visualization("VARI"),
                                          visualization("", "", "4,3,1"),
                                          visualization("NDVI", "rdylgn", "", "0,0.5")})
            EXPECT_EQ(styledTile(photo.path, z, middle, vis), referenceTile(vis))
                << vis.formula << " " << vis.colormap << " " << vis.bands << " " << vis.rescale;

        for (const ThumbVisParams &bad : {visualization("NOT_A_FORMULA"), visualization("", "", "9")})
        {
            const std::string expected = outcomeOf([&] { referenceTile(bad); });
            ASSERT_FALSE(expected.empty()) << "the raster tiles accept " << bad.formula << " " << bad.bands;
            EXPECT_EQ(outcomeOf([&] { styledTile(photo.path, z, middle, bad); }), expected);
        }
    }

    // The COG a styled tile is drawn from is made once for the tiler and goes with it
    TEST_F(RasterArtefacts, theCogOfAGeoImageIsMadeOnceForTheTilesWithParametersAndGoesWithTheirTiler)
    {
        const TestPhoto photo = mergedCapture(*area_);
        const PhotoTiler tiler(photo.path, "", 256, false, photo.georeference);
        const int z = tiler.getMinMaxZ().max;
        const TileInfo middle = middleOf(tiler, z);

        memoryTile(testTile(photo.path, z, middle.tx, middle.ty, 256, false, false));
        EXPECT_TRUE(requestFolders().empty()) << "a plain tile needs no COG";

        styledTile(photo.path, z, middle, visualization("NDVI", "rdylgn"));
        EXPECT_EQ(requestFolders().size(), 1u);
        styledTile(photo.path, z, middle, visualization("VARI"));
        styledTile(photo.path, z, middle, visualization("", "", "4,3,1"));
        EXPECT_EQ(requestFolders().size(), 1u) << "the COG is made once";
        EXPECT_TRUE(filesInArtefacts(cache_).empty());

        RasterCache::instance().clear();
        EXPECT_TRUE(requestFolders().empty()) << "the COG outlived its tiler";
    }

    // The tiler cache hands each request a tiler of its own, so a map that asks many styled tiles of a photo at once
    // gets as many tilers of it: they wait for one COG of the photo, built once, and draw their tiles from it
    TEST_F(RasterArtefacts, theStyledTilesOfAPhotoAskedAtOnceWaitForOneCogOfIt)
    {
        const TestPhoto photo = mergedCapture(*area_);
        const PhotoTiler probe(photo.path, "", 256, false, photo.georeference);
        const int z = probe.getMinMaxZ().max;
        const TileInfo middle = middleOf(probe, z);
        const ThumbVisParams ndvi = visualization("NDVI", "rdylgn");
        const std::vector<uint8_t> expected = styledTileOf(*cogTilerOf(photo), middle, ndvi);

        CogCountingHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        constexpr int requests = 12;
        std::barrier start(requests);
        std::vector<std::vector<uint8_t>> tiles(requests);
        std::vector<std::string> errors(requests);
        std::vector<std::thread> threads;
        for (int i = 0; i < requests; i++)
            threads.emplace_back([&, i] {
                start.arrive_and_wait();
                errors[i] = outcomeOf([&] { tiles[i] = styledTile(photo.path, z, middle, ndvi); });
            });
        for (std::thread &thread : threads)
            thread.join();

        EXPECT_EQ(helper.builds, 1) << "the COG of the photo was built once per request";
        for (int i = 0; i < requests; i++)
        {
            EXPECT_EQ(errors[i], "") << i;
            EXPECT_EQ(tiles[i], expected) << i;
        }
        EXPECT_EQ(requestFolders().size(), 1u) << "the tilers of the photo hold more than one COG of it";

        RasterCache::instance().clear();
        EXPECT_TRUE(requestFolders().empty()) << "the COG outlived the tilers of the photo";
    }

    // Every tiler of a photo draws its styled tiles from the same COG, which goes with the last of them; the next
    // styled tile makes it again
    TEST_F(RasterArtefacts, theTilersOfAPhotoShareItsCogWhichGoesWithTheLastOfThem)
    {
        const TestPhoto photo = mergedCapture(*area_);
        CogCountingHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        auto first = std::make_unique<PhotoTiler>(photo.path, "", 256, false, photo.georeference);
        auto second = std::make_unique<PhotoTiler>(photo.path, "", 256, false, photo.georeference);
        const int z = first->getMinMaxZ().max;
        const TileInfo middle = middleOf(*first, z);
        const ThumbVisParams ndvi = visualization("NDVI", "rdylgn");

        const std::vector<uint8_t> tile = styledTileOf(*first, middle, ndvi);
        EXPECT_EQ(styledTileOf(*second, middle, ndvi), tile);
        EXPECT_EQ(helper.builds, 1);
        ASSERT_EQ(requestFolders().size(), 1u);
        const fs::path folder = requestFolders().front();

        first.reset();
        EXPECT_TRUE(fs::exists(folder)) << "the COG went while a tiler of the photo holds it";
        EXPECT_FALSE(styledTileOf(*second, middle, visualization("VARI")).empty());
        EXPECT_EQ(helper.builds, 1);

        second.reset();
        EXPECT_TRUE(requestFolders().empty()) << "the COG outlived the tilers of the photo";

        PhotoTiler third(photo.path, "", 256, false, photo.georeference);
        EXPECT_EQ(styledTileOf(third, middle, ndvi), tile);
        EXPECT_EQ(helper.builds, 2) << "the COG was not made again for the next styled tile";
        EXPECT_EQ(requestFolders().size(), 1u);
        EXPECT_TRUE(filesInArtefacts(cache_).empty());
    }

    // A photo that changed is another photo: its styled tiles come from a COG of the new file, and the COG of the
    // earlier one goes with the tilers that still hold it
    TEST_F(RasterArtefacts, aChangedPhotoGetsACogOfItsOwn)
    {
        const TestPhoto photo = mergedCapture(*area_);
        CogCountingHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        auto earlier = std::make_unique<PhotoTiler>(photo.path, "", 256, false, photo.georeference);
        const int z = earlier->getMinMaxZ().max;
        const TileInfo middle = middleOf(*earlier, z);
        const ThumbVisParams ndvi = visualization("NDVI", "rdylgn");
        const std::vector<uint8_t> tile = styledTileOf(*earlier, middle, ndvi);

        fs::last_write_time(photo.path, fs::last_write_time(photo.path) + std::chrono::seconds(10));
        PhotoTiler later(photo.path, "", 256, false, photo.georeference);
        EXPECT_EQ(styledTileOf(later, middle, ndvi), tile);
        EXPECT_EQ(helper.builds, 2) << "the changed photo was served the COG of the earlier file";
        EXPECT_EQ(requestFolders().size(), 2u);

        earlier.reset();
        EXPECT_EQ(requestFolders().size(), 1u) << "the COG of the earlier file outlived its tiler";
    }

    // A COG build that fails leaves nothing behind, and the next styled tile builds it again
    TEST_F(RasterArtefacts, aStyledTileWhoseCogFailsLeavesNothingAndTheNextOneBuildsItAgain)
    {
        const TestPhoto photo = mergedCapture(*area_);
        CogCountingHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        PhotoTiler tiler(photo.path, "", 256, false, photo.georeference);
        const int z = tiler.getMinMaxZ().max;
        const TileInfo middle = middleOf(tiler, z);
        const ThumbVisParams ndvi = visualization("NDVI", "rdylgn");

        helper.failing = 1;
        EXPECT_EQ(outcomeOf([&] { styledTileOf(tiler, middle, ndvi); }),
                  std::string(typeid(GDALException).name()) + ": The COG build fails, as the test asks");
        EXPECT_TRUE(requestFolders().empty()) << "a failed build left its folder";

        PhotoTiler other(photo.path, "", 256, false, photo.georeference);
        const std::vector<uint8_t> tile = styledTileOf(other, middle, ndvi);
        EXPECT_EQ(styledTileOf(tiler, middle, ndvi), tile);
        EXPECT_EQ(helper.builds, 2);
        EXPECT_EQ(requestFolders().size(), 1u);
    }

    // A copy of the JPEG `from` without its Multi-Picture Format segment (APP2 "MPF"): the copy has no preview,
    // and keeps its EXIF (with the EXIF thumbnail) and the main image
    fs::path withoutPreview(const fs::path &from, const fs::path &to)
    {
        const std::string bytes = readFile(from);
        std::string out = bytes.substr(0, 2);
        size_t at = 2;
        while (at + 4 <= bytes.size() && static_cast<unsigned char>(bytes[at]) == 0xFF)
        {
            const auto marker = static_cast<unsigned char>(bytes[at + 1]);
            const size_t length = (static_cast<unsigned char>(bytes[at + 2]) << 8) | static_cast<unsigned char>(bytes[at + 3]);
            if (marker == 0xDA) // the scan: the rest is the image
                break;
            if (!(marker == 0xE2 && bytes.compare(at + 4, 4, std::string("MPF\0", 4)) == 0))
                out += bytes.substr(at, length + 2);
            at += length + 2;
        }
        out += bytes.substr(at);
        writeFile(to, out);
        return to;
    }

    // The tiles a photo had when they came from the COG of the photo (warped from its footprint by the
    // builder): the same zoom levels and tiles, the photo where it was, and its colours within the
    // difference of the resampling (bilinear from the photo, against the nearest pixel of the averaged
    // levels of a lossy COG). That difference grows where the photo is a few dozen pixels wide: the
    // nearest pixel of foliage at 1/64 of its size is any of its colours. The colours on average are the
    // same at every zoom: a tile drawn from the wrong level (the 4:3 EXIF thumbnail of the 16:9 photo, with
    // its black bands, which GDAL lists among the overviews of a JPEG) or a shifted photo is not. The photo
    // is tiled as it is (its small tiles come from its preview) and without its preview (from its overviews).
    TEST_F(RasterArtefacts, theTilesOfAPhotoAreThoseOfItsCogWithinTheResampling)
    {
        const TestPhoto photo = downloadPhoto(*area_);
        // The COG is built where the helper writes on Windows too: a request folder, which gets the low
        // integrity label the confined helper needs (a folder made by the test has none)
        const raster::RequestFolder request("photo-cog-");
        const fs::path cog = request.path() / CogFileName;
        buildCogInPrivateFolder(io::toUtf8(photo.path), cog, {}, photo.georeference);
        RasterTiler fromCog(io::toUtf8(cog), "", 256, false);
        const int maxZ = fromCog.getMinMaxZ().max;
        const BoundingBox<Projected2D> content = *fromCog.contentBounds();

        for (const fs::path &file : {photo.path, withoutPreview(photo.path, area_->getPath("no-preview.jpg"))})
        {
            SCOPED_TRACE(io::toUtf8(file.filename()));
            PhotoTiler fromPhoto(file, "", 256, false, photo.georeference);
            ASSERT_EQ(fromPhoto.getMinMaxZ().min, fromCog.getMinMaxZ().min);
            ASSERT_EQ(fromPhoto.getMinMaxZ().max, maxZ);
            for (int z = std::max(0, maxZ - 6); z <= maxZ + 1; z++)
            {
                SCOPED_TRACE("zoom " + std::to_string(z));
                ASSERT_EQ(fromPhoto.getTilesForZoomLevel(z).size(), fromCog.getTilesForZoomLevel(z).size());
                ASSERT_EQ(fromPhoto.getMinMaxCoordsForZ(z).min.x, fromCog.getMinMaxCoordsForZ(z).min.x);
                ASSERT_EQ(fromPhoto.getMinMaxCoordsForZ(z).max.y, fromCog.getMinMaxCoordsForZ(z).max.y);

                // The middle of the photo and the tiles of the corners of its box, which hold its edges
                size_t opaque = 0, mismatch = 0, inside = 0;
                double difference = 0;
                std::array<double, 3> bias{};
                const double x0 = content.min.x + 0.01, x1 = content.max.x - 0.01;
                const double y0 = content.min.y + 0.01, y1 = content.max.y - 0.01;
                for (const TileInfo &t : {middleOf(fromCog, z), tileAt(x0, y0, z), tileAt(x0, y1, z),
                                          tileAt(x1, y0, z), tileAt(x1, y1, z)})
                {
                    const auto a = testutils::decodeImage(tileOf(fromCog, t));
                    const auto b = testutils::decodeImage(tileOf(fromPhoto, t));
                    ASSERT_EQ(a.width, b.width);
                    for (size_t i = 0; i < a.alpha().size(); i++)
                    {
                        opaque += a.alpha()[i] > 0;
                        mismatch += (a.alpha()[i] > 0) != (b.alpha()[i] > 0);
                        // The colours of the edge of the footprint mix with the transparency around it
                        if (a.alpha()[i] < 255 || b.alpha()[i] < 255)
                            continue;
                        inside++;
                        for (size_t band = 0; band < 3; band++)
                        {
                            const int d = int(a.bands[band][i]) - int(b.bands[band][i]);
                            difference += std::abs(d);
                            bias[band] += d;
                        }
                    }
                }
                // The edge of the footprint moves by a pixel at most; inside, the colours differ by a few levels
                ASSERT_GT(inside, 0u);
                EXPECT_LE(mismatch, opaque / 50 + 256) << "of " << opaque;
                EXPECT_LT(difference / (3.0 * static_cast<double>(inside)), z >= maxZ - 3 ? 12.0 : 20.0);
                for (const double sum : bias)
                    EXPECT_LT(std::abs(sum / static_cast<double>(inside)), 3.0) << "the colours on average";
            }

            // Far from the footprint both are blank
            const TileInfo middle = middleOf(fromCog, maxZ);
            const TileInfo far(middle.tx + 50, middle.ty, maxZ);
            EXPECT_EQ(tileOf(fromPhoto, far), tileOf(fromCog, far));
        }
    }

    TEST_F(RasterArtefacts, aCogOfABuildIsTiledAsItIs)
    {
        const fs::path built = makeGeoTiff(build_ / CogBuildSubfolder / CogFileName);
        ConvertingHelper helper(built);
        const raster::ScopedRasterHelper installed(helper);

        const auto tiler = TilerHelper::tilerFor(built, "", 256);
        EXPECT_FALSE(memoryTile(middleTile(built, *tiler)).empty());
        EXPECT_EQ(helper.count("cog"), 0u) << "a file libddb wrote is not converted";
        EXPECT_EQ(helper.count("probe"), 0u);
        EXPECT_TRUE(requestFolders().empty());
    }

    TEST_F(RasterArtefacts, aConversionThatFailsLeavesNothing)
    {
        ConvertingHelper helper(area_->getPath("missing.tif"));
        const raster::ScopedRasterHelper installed(helper);
        const fs::path raw = area_->getPath("raw.tif");
        writeFile(raw, "bytes");

        // The stand-in cannot write its COG: nothing is left behind
        EXPECT_THROW(TilerHelper::tilerFor(raw, "", 256), std::exception);
        EXPECT_TRUE(requestFolders().empty());
    }

    TEST_F(RasterArtefacts, aFileThatIsNoCogIsNotTiled)
    {
        // The clean-up of the cache runs on the way (it looks at the folders, makes none)
        const ScopedCacheCleanupChanceForTesting always(1);
        const fs::path notACog = area_->getPath("prepared") / "cog.tif";
        writeFile(notACog, "this is not a GeoTIFF");
        ConvertingHelper helper(notACog);
        const raster::ScopedRasterHelper installed(helper);
        const fs::path raw = area_->getPath("raw.tif");
        writeFile(raw, "bytes");

        EXPECT_THROW(TilerHelper::tilerFor(raw, "", 256), GDALException);
        EXPECT_TRUE(requestFolders().empty());
    }

    TEST_F(RasterArtefacts, aRemoteRasterIsDownloadedAndThenConverted)
    {
        const std::string url = testDataUrl("ortho/edge/utm.tif");
        const fs::path preparedCog = makeGeoTiff(area_->getPath("prepared") / "cog.tif");
        ConvertingHelper helper(preparedCog);
        const raster::ScopedRasterHelper installed(helper);

        const auto tiler = TilerHelper::tilerFor(url, "", 256);

        // The download is a file of somebody else, kept in the tiles of the cache, and it is what
        // the helper converts; the artefact is the COG of the request
        const fs::path converted = helper.pathOf("cog");
        EXPECT_EQ(converted.parent_path(), UserProfile::get()->getTilesDir());
        EXPECT_FALSE(raster::isLibddbArtefact(converted));
        EXPECT_TRUE(raster::isLibddbArtefact(helper.lastCogOut));
    }

    // ------------------------------------------------------------------ the COG of an output

    // The stand-in that also writes the statistics next to the COG, as the helper does, and notes
    // the access of the folder it was told to write in
    class StatsWritingHelper : public ConvertingHelper
    {
      public:
        using ConvertingHelper::ConvertingHelper;

        void buildCog(const fs::path &path, const fs::path &out, const json &params,
                      const raster::ProgressCallback &progress) override
        {
            outFolderPerms = fs::status(out.parent_path()).permissions();
            ConvertingHelper::buildCog(path, out, params, progress);
            writeFile(statsSidecarOf(out), R"({"bands":{}})");
        }

        fs::perms outFolderPerms = fs::perms::unknown;
    };

    // The folder of an output is the caller's and holds other files (on Windows, a folder the
    // confined helper may write in gets a label that the files already in it take as well): the
    // helper writes the COG and its statistics into a private folder made beside the output,
    // and they are moved to their names
    TEST_F(RasterArtefacts, aCogIsBuiltInAPrivateFolderBesideItsOutputAndMovedToItsName)
    {
        StatsWritingHelper helper(makeGeoTiff(area_->getPath("prepared") / "cog.tif"));
        const raster::ScopedRasterHelper installed(helper);
        const fs::path folder = area_->getFolder("outputs");
        const fs::path other = folder / "program.exe";
        writeFile(other, "a file of the user");
        const fs::path input = area_->getPath("raw.tif");
        writeFile(input, "bytes");
        const fs::path out = folder / "x.tif";

        buildCog(io::toUtf8(input), io::toUtf8(out));

        ASSERT_EQ(helper.count("cog"), 1u);
        EXPECT_EQ(helper.pathOf("cog"), input);
        const fs::path staging = helper.lastCogOut.parent_path();
        EXPECT_NE(staging, folder) << "the helper never writes into the folder of the output";
        EXPECT_EQ(staging.parent_path(), folder);
#ifndef _WIN32
        EXPECT_EQ(helper.outFolderPerms, fs::perms::owner_all) << "a folder only this user enters";
#endif
        EXPECT_FALSE(fs::exists(staging)) << "the private folder is removed";

        EXPECT_TRUE(raster::writtenRasterOpens(out));
        EXPECT_EQ(readFile(statsSidecarOf(out)), R"({"bands":{}})");
        std::vector<fs::path> entries;
        for (const auto &entry : fs::directory_iterator(folder))
            entries.push_back(entry.path());
        std::sort(entries.begin(), entries.end());
        EXPECT_EQ(entries, (std::vector<fs::path>{other, out, statsSidecarOf(out)}));
    }

    // A COG built again without statistics leaves none of the COG it replaced next to it
    TEST_F(RasterArtefacts, aCogBuiltWithoutStatisticsRemovesTheStatisticsOfTheCogItReplaces)
    {
        ConvertingHelper helper(makeGeoTiff(area_->getPath("prepared") / "cog.tif"));
        const raster::ScopedRasterHelper installed(helper);
        const fs::path out = area_->getFolder("outputs") / "x.tif";
        writeFile(out, "the COG of before");
        writeFile(statsSidecarOf(out), "the statistics of the COG of before");
        const fs::path input = area_->getPath("raw.tif");
        writeFile(input, "bytes");

        buildCog(io::toUtf8(input), io::toUtf8(out));

        EXPECT_TRUE(raster::writtenRasterOpens(out));
        EXPECT_FALSE(fs::exists(statsSidecarOf(out)));
    }

    // A COG the helper wrote that does not open is not moved to its name, and its folder goes
    TEST_F(RasterArtefacts, aCogThatDoesNotOpenIsNotMovedToTheOutput)
    {
        const fs::path notACog = area_->getPath("prepared") / "cog.tif";
        writeFile(notACog, "this is not a GeoTIFF");
        ConvertingHelper helper(notACog);
        const raster::ScopedRasterHelper installed(helper);
        const fs::path folder = area_->getFolder("outputs");
        const fs::path input = area_->getPath("raw.tif");
        writeFile(input, "bytes");

        EXPECT_THROW(buildCog(io::toUtf8(input), io::toUtf8(folder / "x.tif")), GDALException);
        EXPECT_TRUE(fs::is_empty(folder));
    }
}

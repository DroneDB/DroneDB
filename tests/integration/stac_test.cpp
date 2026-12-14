/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "dbops.h"
#include "stac.h"
#include "raster_test_utils.h"
#include "ddb.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"

#include <cmath>
#include <fstream>

namespace
{

    using namespace ddb;

    class StacTest : public ::testing::Test
    {
    protected:
        std::unique_ptr<TestArea> ta;
        fs::path orthoPath;
        fs::path imagePath;

        void SetUp() override
        {
            ta = std::make_unique<TestArea>(TEST_NAME, true);

            // Download a GeoRaster (has geotransform + projection, no captureTime)
            orthoPath = ta->downloadTestAsset(
                testDataUrl("brighton/odm_orthophoto.tif"),
                "ortho.tif");

            // Download a GeoImage (has captureTime from EXIF)
            imagePath = ta->downloadTestAsset(
                testDataUrl("images/DJI_0018.JPG"),
                "DJI_0018.JPG");
        }
    };

    // The exact Item, Collection and ItemCollection of a dataset are contract fixtures
    // (ContractFixtures.Stac); the tests below are the cases its dataset does not have.

    TEST_F(StacTest, itemOfARasterHasAFlatBboxAndTypedAssets)
    {
        ddb::initIndex(ta->getFolder().string());
        auto db = ddb::open(ta->getFolder().string(), true);
        ddb::addToIndex(db.get(), {orthoPath.string()});

        const auto j = generateStac(ta->getFolder().string(), "ortho.tif", "https://example.com/orgs/test/ds/test");

        // #440: [minX, minY, maxX, maxY], not [[...]]
        const auto &bbox = j.at("bbox");
        EXPECT_EQ(bbox.size(), 4u) << bbox.dump();
        for (const auto &value : bbox)
            EXPECT_TRUE(value.is_number()) << bbox.dump();

        // #441: the data asset and the thumbnail have a role and a media type
        const auto &data = j.at("assets").at("ortho.tif");
        EXPECT_EQ(data.at("roles"), json::array({"data"}));
        EXPECT_EQ(data.at("type"), "image/tiff");
        const auto &thumbnail = j.at("assets").at("thumbnail");
        EXPECT_EQ(thumbnail.at("roles"), json::array({"thumbnail"}));
        EXPECT_EQ(thumbnail.at("type"), "image/webp");
        EXPECT_TRUE(thumbnail.contains("href"));
    }

    // The extent of a dataset whose only entry has no captureTime (a GeoRaster)
    TEST_F(StacTest, collectionExtentFallsBackToTheMtime)
    {
        ddb::initIndex(ta->getFolder().string());
        auto db = ddb::open(ta->getFolder().string(), true);
        ddb::addToIndex(db.get(), {orthoPath.string()});

        const auto extent = generateStac(ta->getFolder().string()).at("extent");

        const auto &interval = extent.at("temporal").at("interval").at(0);
        EXPECT_TRUE(interval.at(0).is_string()) << extent.dump();
        EXPECT_TRUE(interval.at(1).is_string()) << extent.dump();

        // Regression: unlike the bbox of an Item, it is an array of arrays [[minX, minY, maxX, maxY]]
        const auto &bbox = extent.at("spatial").at("bbox").at(0);
        ASSERT_TRUE(bbox.is_array()) << extent.dump();
        EXPECT_EQ(bbox.size(), 4u);
        for (const auto &value : bbox)
            EXPECT_TRUE(value.is_number()) << extent.dump();
    }

    // ItemCollection paging via limit/offset
    TEST_F(StacTest, itemCollectionPaging)
    {
        ddb::initIndex(ta->getFolder().string());
        auto db = ddb::open(ta->getFolder().string(), true);
        ddb::addToIndex(db.get(), {orthoPath.string(), imagePath.string()});

        // One item per page, in the order of the paths, then a page past the end
        const std::vector<std::vector<std::string>> pages = {{"DJI_0018.JPG"}, {"ortho.tif"}, {}};
        for (size_t i = 0; i < pages.size(); i++)
        {
            SCOPED_TRACE("offset " + std::to_string(i));
            const auto page = generateStacItemCollection(ta->getFolder().string(), ".", "acme/brighton", "",
                                                         {.limit = 1, .offset = static_cast<int>(i)});
            std::vector<std::string> titles;
            for (const auto &feature : page.at("features"))
                titles.push_back(feature.at("properties").at("title").get<std::string>());
            EXPECT_EQ(titles, pages[i]);
            EXPECT_EQ(page.at("numberReturned"), pages[i].size());
            EXPECT_EQ(page.at("numberMatched"), 2);
        }
    }

    // #442: STAC Item asset href must be URL-encoded
    TEST_F(StacTest, itemAssetHrefIsUrlEncoded)
    {
        ddb::initIndex(ta->getFolder().string());
        auto db = ddb::open(ta->getFolder().string(), true);

        // Copy ortho to a path with spaces
        fs::path spacePath = ta->getFolder() / "ortho with spaces.tif";
        fs::copy_file(orthoPath, spacePath);
        ddb::addToIndex(db.get(), {spacePath.string()});

        auto j = generateStac(ta->getFolder().string(), "ortho with spaces.tif",
                               "https://example.com/orgs/test/ds/test");

        ASSERT_TRUE(j.contains("assets"));
        ASSERT_TRUE(j["assets"].contains("ortho with spaces.tif"));

        auto &asset = j["assets"]["ortho with spaces.tif"];
        ASSERT_TRUE(asset.contains("href"));
        std::string href = asset["href"];

        // href must not contain raw spaces
        EXPECT_EQ(href.find(' '), std::string::npos)
            << "Asset href should not contain raw spaces: " << href;

        // href should contain URL-encoded spaces
        EXPECT_NE(href.find("%20"), std::string::npos)
            << "Asset href should contain %20 for spaces: " << href;

        // Thumbnail href should also be encoded (already was, but verify)
        if (j["assets"].contains("thumbnail"))
        {
            auto &thumbAsset = j["assets"]["thumbnail"];
            ASSERT_TRUE(thumbAsset.contains("href"));
            std::string thumbHref = thumbAsset["href"];
            EXPECT_EQ(thumbHref.find(' '), std::string::npos)
                << "Thumbnail href should not contain raw spaces: " << thumbHref;
        }
    }

    // ItemCollection bbox filtering
    TEST_F(StacTest, itemCollectionBboxFilter)
    {
        ddb::initIndex(ta->getFolder().string());
        auto db = ddb::open(ta->getFolder().string(), true);
        ddb::addToIndex(db.get(), {orthoPath.string(), imagePath.string()});

        // Bbox that covers nothing (remote ocean area) → 0 features
        auto fcEmpty = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                   {.bbox = {-179.0, -89.0, -178.0, -88.0}});
        EXPECT_EQ(fcEmpty["numberReturned"].get<size_t>(), 0)
            << "Bbox covering no data should return 0 features";
        EXPECT_EQ(fcEmpty["numberMatched"].get<long long>(), 0);

        // World bbox → should return all geometry-bearing features
        auto fcWorld = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                   {.bbox = {-180.0, -90.0, 180.0, 90.0}});
        EXPECT_GE(fcWorld["numberReturned"].get<size_t>(), 1)
            << "World bbox should return at least one feature";
        EXPECT_EQ(fcWorld["numberReturned"], fcWorld["numberMatched"]);
    }

    // ItemCollection datetime filtering (including open-ended intervals)
    TEST_F(StacTest, itemCollectionDatetimeFilter)
    {
        ddb::initIndex(ta->getFolder().string());
        auto db = ddb::open(ta->getFolder().string(), true);
        ddb::addToIndex(db.get(), {orthoPath.string(), imagePath.string()});

        // Far-future interval → 0 features
        auto fcFuture = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                    {.datetimeStart = "2099-01-01T00:00:00Z", .datetimeEnd = "2099-12-31T23:59:59Z"});
        EXPECT_EQ(fcFuture["numberMatched"].get<long long>(), 0)
            << "Future datetime range should return 0 features";

        // Open-ended start (../now+future): everything before far-future end
        auto fcOpenStart = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                       {.datetimeEnd = "2099-12-31T23:59:59Z"});
        EXPECT_GE(fcOpenStart["numberMatched"].get<long long>(), 1)
            << "Open-start range ending in far future should return all features";

        // Open-ended end (epoch start/..): everything after epoch
        auto fcOpenEnd = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                     {.datetimeStart = "1970-01-01T00:00:00Z"});
        EXPECT_GE(fcOpenEnd["numberMatched"].get<long long>(), 1)
            << "Open-end range starting at epoch should return all features";

        // Timezone offset handling: same instant expressed differently should give same count
        auto fcUtc  = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                  {.datetimeStart = "1970-01-01T00:00:00Z", .datetimeEnd = "2099-01-01T00:00:00+00:00"});
        auto fcOff  = generateStacItemCollection(ta->getFolder().string(), ".", "", "",
                                                  {.datetimeStart = "1970-01-01T00:00:00Z", .datetimeEnd = "2099-01-01T02:00:00+02:00"});
        EXPECT_EQ(fcUtc["numberMatched"], fcOff["numberMatched"])
            << "Equivalent datetime with timezone offset should give the same result";
    }

    // The files of a user keep the type of their extension, whatever the folders they are in are called: the
    // declared types of the build artifacts are for the files of a build folder
    TEST(StacMediaType, theAssetOfAUserFileInAFolderNamedLikeAnArtifactIsTheTypeOfItsExtension)
    {
        TestArea ta(TEST_NAME, true);
        fs::create_directories(ta.getFolder() / "ortho" / "cog");
        testutils::GeoRasterSpec spec;
        spec.width = spec.height = 32;
        testutils::createGeoRaster(ta.getFolder() / "ortho" / "cog" / "cog.tif", spec);
        ddb::initIndex(ta.getFolder().string());
        auto db = ddb::open(ta.getFolder().string(), true);
        ddb::addToIndex(db.get(), {(ta.getFolder() / "ortho" / "cog" / "cog.tif").string()});

        auto j = generateStac(ta.getFolder().string(), "ortho/cog/cog.tif");
        ASSERT_TRUE(j["assets"].contains("ortho/cog/cog.tif")) << j.dump();
        EXPECT_EQ(j["assets"]["ortho/cog/cog.tif"]["type"], "image/tiff");
    }

    // AC-017 (FR-SHR-03): a dataset with an orthophoto in UTM 15N and vectors in the same UTM zone has
    // a collection extent in degrees, whatever the vectors say about their coordinate system
    TEST(StacExtent, aUtmDatasetHasADegreesExtentWhateverItsVectorsSay)
    {
        TestArea ta(TEST_NAME, true);

        testutils::GeoRasterSpec spec;
        spec.width = spec.height = 64;
        spec.epsg = 32615;
        spec.originX = 576700.0;
        spec.originY = 5188400.0;
        testutils::createGeoRaster(ta.getFolder() / "ortho.tif", spec);

        const auto polygon = [](const char *crs) {
            std::string crsMember = crs != nullptr
                                        ? std::string(R"("crs":{"type":"name","properties":{"name":")") + crs + R"("}},)"
                                        : std::string();
            return std::string(R"({"type":"FeatureCollection",)") + crsMember +
                   R"("features":[{"type":"Feature","properties":{},"geometry":{"type":"Polygon","coordinates":)"
                   R"([[[576764.77,5188207.22],[576864.77,5188207.22],[576864.77,5188307.22],[576764.77,5188207.22]]]}}]})";
        };
        std::ofstream(ta.getFolder() / "with_crs.geojson") << polygon("urn:ogc:def:crs:EPSG::32615");
        std::ofstream(ta.getFolder() / "without_crs.geojson") << polygon(nullptr);

        ddb::initIndex(ta.getFolder().string());
        auto db = ddb::open(ta.getFolder().string(), true);
        ddb::addToIndex(db.get(), {(ta.getFolder() / "ortho.tif").string(), (ta.getFolder() / "with_crs.geojson").string(),
                                   (ta.getFolder() / "without_crs.geojson").string()});

        const auto collection = generateStac(ta.getFolder().string());
        const auto bbox = collection["extent"]["spatial"]["bbox"];
        ASSERT_EQ(bbox.size(), 1u) << collection.dump();
        ASSERT_EQ(bbox[0].size(), 4u) << collection.dump();
        for (size_t i = 0; i < 4; i++)
        {
            const double v = bbox[0][i].get<double>();
            const double limit = i % 2 == 0 ? 180.0 : 90.0; // [minX, minY, maxX, maxY]
            EXPECT_GE(v, -limit) << "bbox[" << i << "] of " << collection.dump();
            EXPECT_LE(v, limit) << "bbox[" << i << "] of " << collection.dump();
        }

        // The extent is the one of the orthophoto and the vector in degrees: 4 values, around
        // (-91.99, 46.84), spanning less than 0.01 degrees
        EXPECT_NEAR(bbox[0][0].get<double>(), -91.99, 0.01);
        EXPECT_NEAR(bbox[0][1].get<double>(), 46.84, 0.01);
        EXPECT_NEAR(bbox[0][2].get<double>(), -91.99, 0.01);
        EXPECT_NEAR(bbox[0][3].get<double>(), 46.84, 0.01);

        // The vector entries without a footprint are no items; the orthophoto is
        const auto items = generateStacItemCollection(ta.getFolder().string());
        for (const auto &item : items["features"])
            for (const auto &v : item["bbox"])
                EXPECT_LE(std::abs(v.get<double>()), 180.0) << item.dump();
        // The orthophoto and the vector with a crs (reprojected) are items; the vector without one has no footprint
        EXPECT_EQ(items["numberMatched"].get<int>(), 2) << items.dump();
    }

} // namespace

// ---- C API tests for DDBStacItemCollection ----------------------------------

TEST(stacCApi, invalidArguments) {
    char *output = nullptr;
    EXPECT_NE(DDBStacItemCollection(nullptr, ".", "", "", nullptr, nullptr, 10, 0, &output), DDBERR_NONE);
    EXPECT_NE(DDBStacItemCollection("", ".", "", "", nullptr, nullptr, 10, 0, &output), DDBERR_NONE);
    EXPECT_NE(DDBStacItemCollection("some_path", ".", "", "", nullptr, nullptr, 10, 0, nullptr), DDBERR_NONE);

    // A bbox is refused for what it is, before the dataset (which does not exist) is opened
    for (const char *bbox : {"abc,2,3,4", "1.0,2.0,3.0"}) {
        EXPECT_NE(DDBStacItemCollection("some_path", ".", "", "", bbox, nullptr, 10, 0, &output), DDBERR_NONE) << bbox;
        EXPECT_NE(std::string(DDBGetLastError()).find("bbox"), std::string::npos) << DDBGetLastError();
    }
    EXPECT_EQ(output, nullptr);
}

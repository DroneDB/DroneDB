/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "entry.h"
#include "json.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include <cmath>
#include <fstream>

namespace
{

    using namespace ddb;

    TEST(calculateFootprint, Normal)
    {
        SensorSize sensorSize(36, 24);
        Focal focal(50, 0);
        double relAltitude = 100.0;
        CameraOrientation cameraOri(-60, 0, 30);
        GeoLocation geo(46.842607, -91.99456, 198.31);
        BasicPolygonGeometry geom;
        calculateFootprint(sensorSize, geo, focal, cameraOri, relAltitude, geom);

        EXPECT_STREQ(geom.toWkt().c_str(), "POLYGONZ ((-91.99491327769 46.84372930851 98.31, -91.99519434873 46.8430992506 98.31, -91.99432015597 46.84274422896 98.31, -91.99388521878 46.84315459155 98.31, -91.99491327769 46.84372930851 98.31))");
    }

    TEST(parseJsonGeometries, Normal)
    {
        Entry e;
        e.parsePointGeometry("[1, 2, 3]");
        EXPECT_EQ(e.point_geom.size(), 1);

        e.parsePolygonGeometry("[[[1, 2], [3,4]]]");
        EXPECT_EQ(e.polygon_geom.size(), 2);
    }

    // The centre and the footprint (upper left, upper right, lower right, lower left, upper left)
    // of an orthophoto, in WGS84 whatever its coordinate system
    TEST(parseEntry, OrthophotoFootprintIsWgs84)
    {
        struct Case
        {
            const char *file;
            double centre[2];
            double corners[4][2];
        };
        const Case cases[] = {
            // EPSG:2193, New Zealand Transverse Mercator
            {"wro.tif",
             {175.403526, -41.066254},
             {{175.4029416126, -41.06584339802},
              {175.4040791346, -41.06581965903},
              {175.4041099344, -41.06666483358},
              {175.4029723979, -41.06668857327}}},
            // EPSG:32611, UTM zone 11N
            {"copr.tif",
             {-119.880199, 34.408498},
             {{-119.8804248213, 34.40867109444},
              {-119.8799862706, 34.40868142837},
              {-119.8799740521, 34.40832520577},
              {-119.8804126009, 34.40831487198}}},
            // EPSG:4326, geographic
            {"mygla.tif",
             {18.873164, 49.593847},
             {{18.87265311725, 49.59426247208},
              {18.87363777003, 49.59428057246},
              {18.87367465697, 49.59343247122},
              {18.87269002125, 49.59341437138}}},
            // EPSG:31370, Belgian Lambert 72, on another datum
            {"vo.tif",
             {4.343966, 50.691592},
             {{4.342762755994, 50.69212694232},
              {4.345168867205, 50.69212743836},
              {4.345169386691, 50.69105730148},
              {4.342763330072, 50.69105680545}}},
        };

        TestArea ta(TEST_NAME);
        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.file);
            Entry e;
            parseEntry(ta.downloadTestAsset(testDataUrl(std::string("ortho/") + c.file), c.file), ta.getFolder(), e, false);

            EXPECT_EQ(e.point_geom.size(), 1);
            EXPECT_EQ(e.polygon_geom.size(), 5);
            if (e.point_geom.size() != 1 || e.polygon_geom.size() != 5)
                continue;
            EXPECT_NEAR(e.point_geom.getPoint(0).x, c.centre[0], 1e-5);
            EXPECT_NEAR(e.point_geom.getPoint(0).y, c.centre[1], 1e-5);
            for (int i = 0; i < 5; i++)
            {
                EXPECT_NEAR(e.polygon_geom.getPoint(i).x, c.corners[i % 4][0], 1e-9) << "corner " << i;
                EXPECT_NEAR(e.polygon_geom.getPoint(i).y, c.corners[i % 4][1], 1e-9) << "corner " << i;
            }
        }
    }

    // A model with a georeferencing sidecar must be indexed as georeferenced, with a
    // point_geom at the origin and a WGS84 footprint derived from its local bounds.
    TEST(parseEntry, ModelGeoreferencedFootprint)
    {
        TestArea ta(TEST_NAME);
        const fs::path obj = ta.getPath("model.obj");
        {
            std::ofstream o(obj.string());
            o << "v 0 0 0\n"
              << "v 10 0 0\n"
              << "v 0 20 0\n"
              << "v 0 0 5\n"
              << "f 1 2 3\n"
              << "f 1 4 2\n";
        }
        // ODM-style origin sidecar next to the model.
        {
            std::ofstream o(ta.getPath("reference_lla.json").string());
            o << R"({"latitude": 45.0, "longitude": 9.0, "altitude": 100.0})";
        }

        Entry e;
        parseEntry(obj, ta.getFolder(), e, false);

        ASSERT_TRUE(e.properties.contains("georeferenced"));
        EXPECT_TRUE(e.properties["georeferenced"].get<bool>());

        // Origin point (lon, lat).
        ASSERT_EQ(e.point_geom.size(), 1);
        EXPECT_NEAR(e.point_geom.getPoint(0).x, 9.0, 1e-9);
        EXPECT_NEAR(e.point_geom.getPoint(0).y, 45.0, 1e-9);

        // Footprint: 5-point closed ring. Local X in [0,10] East, Y in [0,20] North.
        ASSERT_EQ(e.polygon_geom.size(), 5);
        const double mPerDegLat = 111320.0;
        const double mPerDegLon = 111320.0 * std::cos(45.0 * 0.017453292519943295);
        EXPECT_NEAR(e.polygon_geom.getPoint(0).x, 9.0, 1e-9);                      // west
        EXPECT_NEAR(e.polygon_geom.getPoint(0).y, 45.0, 1e-9);                     // south
        EXPECT_NEAR(e.polygon_geom.getPoint(1).x, 9.0 + 10.0 / mPerDegLon, 1e-9);  // east
        EXPECT_NEAR(e.polygon_geom.getPoint(2).y, 45.0 + 20.0 / mPerDegLat, 1e-9); // north
    }

    // A model without any sidecar must be indexed as NOT georeferenced and carry no
    // footprint (it renders in local space, with no globe in the unified viewer).
    TEST(parseEntry, ModelLocalNoFootprint)
    {
        TestArea ta(TEST_NAME);
        const fs::path obj = ta.getPath("model.obj");
        {
            std::ofstream o(obj.string());
            o << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
        }

        Entry e;
        parseEntry(obj, ta.getFolder(), e, false);

        ASSERT_TRUE(e.properties.contains("georeferenced"));
        EXPECT_FALSE(e.properties["georeferenced"].get<bool>());
        EXPECT_EQ(e.point_geom.size(), 0);
        EXPECT_EQ(e.polygon_geom.size(), 0);
    }

    // ========================================================================
    // Image dimensions tests: width/height should be extracted even without EXIF
    // ========================================================================

    TEST(parseEntry, ImageWithoutExif_HasDimensions)
    {
        // test.png is a plain PNG with no EXIF/XMP metadata.
        // Width and height should still be extracted from the file structure.
        TestArea ta(TEST_NAME);
        fs::path imagePath = ta.downloadTestAsset(
            testDataUrl("images/test.png"),
            "test.png");

        ASSERT_TRUE(fs::exists(imagePath)) << "Test image not found";

        Entry entry;
        parseEntry(imagePath, ta.getFolder(), entry, false);

        EXPECT_EQ(entry.type, EntryType::Image);
        EXPECT_TRUE(entry.point_geom.empty()) << "An image without GPS has no position";

        // Properties must not be empty - at least width/height should be present
        EXPECT_FALSE(entry.properties.empty()) << "Properties should contain at least width and height";

        ASSERT_TRUE(entry.properties.contains("width")) << "Width should be extracted even without EXIF tags";
        ASSERT_TRUE(entry.properties.contains("height")) << "Height should be extracted even without EXIF tags";

        EXPECT_EQ(entry.properties["width"].get<int>(), 1086);
        EXPECT_EQ(entry.properties["height"].get<int>(), 815);
    }

    TEST(parseEntry, GeoImageWithExif_StillHasDimensions)
    {
        // Regression test: GeoImage (with EXIF) must still have width/height
        TestArea ta(TEST_NAME);
        fs::path imagePath = ta.downloadTestAsset(
            testDataUrl("images/DJI_0018.JPG"),
            "DJI_0018.JPG");

        ASSERT_TRUE(fs::exists(imagePath)) << "Test image not found";

        Entry entry;
        parseEntry(imagePath, ta.getFolder(), entry, false);

        EXPECT_EQ(entry.type, EntryType::GeoImage);
        EXPECT_FALSE(entry.point_geom.empty());

        ASSERT_TRUE(entry.properties.contains("width")) << "Width must be present for GeoImage";
        ASSERT_TRUE(entry.properties.contains("height")) << "Height must be present for GeoImage";

        EXPECT_GT(entry.properties["width"].get<int>(), 0);
        EXPECT_GT(entry.properties["height"].get<int>(), 0);

        // Other EXIF properties must still be extracted
        EXPECT_TRUE(entry.properties.contains("make"));
        EXPECT_TRUE(entry.properties.contains("model"));
        EXPECT_TRUE(entry.properties.contains("captureTime"));
    }

}

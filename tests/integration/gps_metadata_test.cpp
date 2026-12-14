/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "entry.h"
#include "exif.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"

namespace
{
    using namespace ddb;

    // ========================================================================
    // GpsAccuracy struct unit tests
    // ========================================================================

    TEST(GpsAccuracy, HasDataPartial)
    {
        EXPECT_FALSE(GpsAccuracy().hasData());

        // Only XY accuracy set
        GpsAccuracy acc1;
        acc1.xyAccuracy = 5.0;
        EXPECT_TRUE(acc1.hasData());

        // Only Z accuracy set
        GpsAccuracy acc2;
        acc2.zAccuracy = 3.0;
        EXPECT_TRUE(acc2.hasData());

        // Only DOP set
        GpsAccuracy acc3;
        acc3.dop = 1.5;
        EXPECT_TRUE(acc3.hasData());
    }

    // ========================================================================
    // parseEntry integration tests: DJI images without GPS accuracy
    // ========================================================================

    TEST(parseEntry, DJI_NoGPSAccuracy)
    {
        // Standard DJI images should NOT have GPS accuracy properties
        TestArea ta(TEST_NAME);
        fs::path imagePath = ta.downloadTestAsset(
            testDataUrl("images/DJI_0018.JPG"),
            "DJI_0018.JPG");

        ASSERT_TRUE(fs::exists(imagePath)) << "Test image not found";

        Entry entry;
        parseEntry(imagePath, ta.getFolder(), entry, false);

        EXPECT_EQ(entry.type, EntryType::GeoImage);

        // GPS accuracy properties should NOT be present for standard DJI (non-RTK)
        EXPECT_FALSE(entry.properties.contains("gpsXYAccuracy"))
            << "Standard DJI should not have gpsXYAccuracy";
        EXPECT_FALSE(entry.properties.contains("gpsZAccuracy"))
            << "Standard DJI should not have gpsZAccuracy";
        EXPECT_FALSE(entry.properties.contains("gpsDop"))
            << "Standard DJI should not have gpsDop";

        // The capture time comes from the EXIF date and time: this image has no GPSDateStamp nor GPSTimeStamp
        ASSERT_TRUE(entry.properties.contains("captureTime"));
        EXPECT_GT(entry.properties["captureTime"].get<double>(), 0.0);
    }

    // ========================================================================
    // parseEntry integration: GPS accuracy + other properties coexistence
    // ========================================================================

    TEST(parseEntry, SenseFly_AllPropertiesPresent)
    {
        // images-gps-acc contains senseFly/Parrot images with Xmp.Camera.GPSXYAccuracy/GPSZAccuracy
        TestArea ta(TEST_NAME);
        fs::path imagePath = ta.downloadTestAsset(
            testDataUrl("images-gps-acc/IMG_1297_RGB.jpg"),
            "IMG_1297_RGB.jpg");

        ASSERT_TRUE(fs::exists(imagePath)) << "Test image not found";

        Entry entry;
        parseEntry(imagePath, ta.getFolder(), entry, false);

        EXPECT_EQ(entry.type, EntryType::GeoImage);

        // Standard properties should still be present
        EXPECT_TRUE(entry.properties.contains("width"));
        EXPECT_TRUE(entry.properties.contains("height"));
        ASSERT_TRUE(entry.properties.contains("captureTime"));
        EXPECT_GT(entry.properties["captureTime"].get<double>(), 0.0);
        EXPECT_TRUE(entry.properties.contains("make"));
        EXPECT_TRUE(entry.properties.contains("model"));

        // GPS accuracy properties, with the values ExifTool reads:
        // GPSXYAccuracy = 5.348000049591064
        // GPSZAccuracy = 6.131999969482422
        ASSERT_TRUE(entry.properties.contains("gpsXYAccuracy"));
        ASSERT_TRUE(entry.properties.contains("gpsZAccuracy"));
        EXPECT_NEAR(entry.properties["gpsXYAccuracy"].get<double>(), 5.348, 0.01);
        EXPECT_NEAR(entry.properties["gpsZAccuracy"].get<double>(), 6.132, 0.01);

        // gpsDop should NOT be present (not in XMP Camera tags)
        EXPECT_FALSE(entry.properties.contains("gpsDop"));

        // Camera orientation should be present (XMP Camera namespace)
        EXPECT_TRUE(entry.properties.contains("cameraYaw"));
        EXPECT_TRUE(entry.properties.contains("cameraPitch"));
        EXPECT_TRUE(entry.properties.contains("cameraRoll"));

        // GPS coordinates should be present
        EXPECT_FALSE(entry.point_geom.empty());
    }

}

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
    // FlightSpeed struct unit tests
    // ========================================================================

    TEST(FlightSpeed, HorizontalSpeed)
    {
        // Classic 3-4-5 right triangle
        FlightSpeed speed(3.0, 4.0, 0.0);
        EXPECT_DOUBLE_EQ(speed.horizontal(), 5.0);

        // Vertical component should not affect horizontal speed
        FlightSpeed speed2(3.0, 4.0, 10.0);
        EXPECT_DOUBLE_EQ(speed2.horizontal(), 5.0);

        // Nor should the direction
        EXPECT_DOUBLE_EQ(FlightSpeed(-3.0, -4.0, 0.0).horizontal(), 5.0);
    }

    TEST(FlightSpeed, Magnitude3D)
    {
        // sqrt(1^2 + 2^2 + 2^2) = sqrt(9) = 3
        FlightSpeed speed(1.0, 2.0, 2.0);
        EXPECT_DOUBLE_EQ(speed.magnitude(), 3.0);

        // With zero vertical: magnitude == horizontal
        FlightSpeed speed2(3.0, 4.0, 0.0);
        EXPECT_DOUBLE_EQ(speed2.magnitude(), speed2.horizontal());
    }

    // ========================================================================
    // parseEntry integration tests: hasCameraOrientation flag
    // ========================================================================

    TEST(parseEntry, DJI_HasCameraOrientation)
    {
        TestArea ta(TEST_NAME);
        fs::path imagePath = ta.downloadTestAsset(
            testDataUrl("images/DJI_0018.JPG"),
            "DJI_0018.JPG");

        ASSERT_TRUE(fs::exists(imagePath)) << "Test image not found";

        Entry entry;
        parseEntry(imagePath, ta.getFolder(), entry, false);

        // Should be detected as GeoImage
        EXPECT_EQ(entry.type, EntryType::GeoImage);

        // hasCameraOrientation should be true for DJI images with XMP gimbal tags
        ASSERT_TRUE(entry.properties.contains("hasCameraOrientation"));
        EXPECT_TRUE(entry.properties["hasCameraOrientation"].get<bool>());

        // Camera orientation values should be present
        ASSERT_TRUE(entry.properties.contains("cameraYaw"));
        ASSERT_TRUE(entry.properties.contains("cameraPitch"));
        ASSERT_TRUE(entry.properties.contains("cameraRoll"));

        // DJI_0018: GimbalYaw=+45.00, GimbalPitch=-89.90, GimbalRoll=+0.00
        EXPECT_NEAR(entry.properties["cameraYaw"].get<double>(), 45.0, 0.5);
        EXPECT_NEAR(entry.properties["cameraPitch"].get<double>(), -89.9, 0.5);
        EXPECT_NEAR(entry.properties["cameraRoll"].get<double>(), 0.0, 0.5);
    }

    // ========================================================================
    // parseEntry integration: verify all expected properties are present
    // ========================================================================

    TEST(parseEntry, DJI_AllExpectedProperties)
    {
        TestArea ta(TEST_NAME);
        fs::path imagePath = ta.downloadTestAsset(
            testDataUrl("images/DJI_0022.JPG"),
            "DJI_0022.JPG");

        ASSERT_TRUE(fs::exists(imagePath)) << "Test image not found";

        Entry entry;
        parseEntry(imagePath, ta.getFolder(), entry, false);

        EXPECT_EQ(entry.type, EntryType::GeoImage);

        // Standard properties
        EXPECT_TRUE(entry.properties.contains("width"));
        EXPECT_TRUE(entry.properties.contains("height"));
        EXPECT_TRUE(entry.properties.contains("make"));
        EXPECT_TRUE(entry.properties.contains("model"));
        EXPECT_TRUE(entry.properties.contains("captureTime"));

        // Camera orientation properties (should always be present for images)
        EXPECT_TRUE(entry.properties.contains("cameraYaw"));
        EXPECT_TRUE(entry.properties.contains("cameraPitch"));
        EXPECT_TRUE(entry.properties.contains("cameraRoll"));
        EXPECT_TRUE(entry.properties.contains("hasCameraOrientation"));

        // Make and model
        EXPECT_EQ(entry.properties["make"].get<std::string>(), "DJI");
        EXPECT_EQ(entry.properties["model"].get<std::string>(), "FC300S");

        // GPS coordinates should be present
        EXPECT_FALSE(entry.point_geom.empty());

        // This image does not have XMP FlightXSpeed tags, so flightSpeed properties should NOT be written
        for (const char *key : {"flightSpeed", "flightSpeed3D", "flightSpeedX", "flightSpeedY", "flightSpeedZ"})
            EXPECT_FALSE(entry.properties.contains(key)) << key;
    }

    // ========================================================================
    // parseEntry integration: DJI XMP FlightXSpeed/YSpeed/ZSpeed (Priority 1)
    // ========================================================================

    TEST(parseEntry, DJI_FlightSpeed)
    {
        TestArea ta(TEST_NAME);

        struct Expected
        {
            const char *name;
            double x, y, z;    // the XMP FlightXSpeed/YSpeed/ZSpeed tags
            double horizontal; // sqrt(x^2 + y^2)
            double speed3D;    // sqrt(x^2 + y^2 + z^2)
        };
        // No vertical speed, then one: the 3D speed is above the horizontal one
        for (const Expected &expected : {Expected{"DJI_0164.JPG", -4.8, -0.2, 0.0, 4.804, 4.804},
                                         Expected{"DJI_0166.JPG", -4.7, -0.1, 0.1, 4.701, 4.702}})
        {
            SCOPED_TRACE(expected.name);
            const fs::path imagePath =
                ta.downloadTestAsset(testDataUrl(std::string("images-flight-speed/") + expected.name), expected.name);

            Entry entry;
            parseEntry(imagePath, ta.getFolder(), entry, false);

            EXPECT_EQ(entry.type, EntryType::GeoImage);
            EXPECT_EQ(entry.properties.value("make", ""), "DJI");
            EXPECT_EQ(entry.properties.value("model", ""), "FC300S");

            for (const char *key : {"flightSpeed", "flightSpeed3D", "flightSpeedX", "flightSpeedY", "flightSpeedZ"})
                EXPECT_TRUE(entry.properties.contains(key)) << key;
            EXPECT_NEAR(entry.properties.value("flightSpeedX", 0.0), expected.x, 0.01);
            EXPECT_NEAR(entry.properties.value("flightSpeedY", 0.0), expected.y, 0.01);
            EXPECT_NEAR(entry.properties.value("flightSpeedZ", 0.0), expected.z, 0.01);
            const double horizontal = entry.properties.value("flightSpeed", 0.0);
            const double speed3D = entry.properties.value("flightSpeed3D", 0.0);
            EXPECT_NEAR(horizontal, expected.horizontal, 0.01);
            EXPECT_NEAR(speed3D, expected.speed3D, 0.01);
            if (expected.z != 0.0)
            {
                EXPECT_GT(speed3D, horizontal);
            }

            // Camera orientation should also be present
            EXPECT_TRUE(entry.properties.value("hasCameraOrientation", false));
            EXPECT_NEAR(entry.properties.value("cameraPitch", 0.0), -90.0, 0.5);
        }
    }

    // ========================================================================
    // parseEntry integration: EXIF GPSSpeed (Priority 2)
    // ========================================================================

    TEST(parseEntry, GPSSpeed)
    {
        // Parrot Sequoia images with EXIF GPSSpeed tag, in km/h
        TestArea ta(TEST_NAME);

        struct Expected
        {
            const char *name;
            double speed; // m/s
        };
        for (const Expected &expected : {Expected{"IMG_161122_163234_0000_RGB.JPG", 12.63},
                                         Expected{"IMG_161122_163249_0003_RGB.JPG", 9.96}})
        {
            SCOPED_TRACE(expected.name);
            const fs::path imagePath =
                ta.downloadTestAsset(testDataUrl(std::string("images-gps-speed/") + expected.name), expected.name);

            Entry entry;
            parseEntry(imagePath, ta.getFolder(), entry, false);

            EXPECT_EQ(entry.type, EntryType::GeoImage);
            EXPECT_EQ(entry.properties.value("make", ""), "Parrot");
            EXPECT_EQ(entry.properties.value("model", ""), "Sequoia");

            // GPSSpeed is scalar: stored as x=speed, y=0, z=0, so horizontal == 3D == X
            for (const char *key : {"flightSpeed", "flightSpeed3D", "flightSpeedX", "flightSpeedY", "flightSpeedZ"})
                EXPECT_TRUE(entry.properties.contains(key)) << key;
            EXPECT_NEAR(entry.properties.value("flightSpeed", 0.0), expected.speed, 0.1);
            EXPECT_DOUBLE_EQ(entry.properties.value("flightSpeed3D", 0.0), entry.properties.value("flightSpeed", 0.0));
            EXPECT_DOUBLE_EQ(entry.properties.value("flightSpeedX", 0.0), entry.properties.value("flightSpeed", 0.0));
            EXPECT_DOUBLE_EQ(entry.properties.value("flightSpeedY", -1.0), 0.0);
            EXPECT_DOUBLE_EQ(entry.properties.value("flightSpeedZ", -1.0), 0.0);

            // Camera orientation should be present (Parrot Sequoia has XMP tags)
            EXPECT_TRUE(entry.properties.value("hasCameraOrientation", false));
        }
    }

} // namespace

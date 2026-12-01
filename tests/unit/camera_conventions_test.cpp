/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The table of what a make writes differently: the convention of the angles of Xmp.Camera.* and the zone of
// the EXIF date and time.

#include "camera_conventions.h"
#include "gtest/gtest.h"

namespace
{
    using namespace ddb;

    TEST(CameraConventions, theTagsOfADroneAreAlwaysTheGimbalAngles)
    {
        for (const char *make : {"DJI", "Parrot", "unknown", ""})
            for (const char *tag : {"Xmp.drone-dji.GimbalPitchDegree", "Xmp.drone-dji.GimbalRollDegree"})
                EXPECT_EQ(angleConventionOf(tag, make), AngleConvention::Gimbal) << make << " " << tag;
    }

    TEST(CameraConventions, theCameraTagsAreTheBodyAnglesExceptForTheCamerasOfDji)
    {
        for (const char *tag : {"Xmp.Camera.Pitch", "Xmp.Camera.Roll"})
        {
            for (const char *make : {"Parrot", "Sentera", "SONY", "Canon", "senseFly", "MicaSense", "unknown", ""})
                EXPECT_EQ(angleConventionOf(tag, make), AngleConvention::Body) << make << " " << tag;
            // The make is trimmed and compared without case
            for (const char *make : {"DJI", "dji", " Hasselblad", "HASSELBLAD\n"})
                EXPECT_EQ(angleConventionOf(tag, make), AngleConvention::Gimbal) << make << " " << tag;
        }
    }

    TEST(CameraConventions, onlyMicaSenseWritesUtc)
    {
        for (const char *make : {"MicaSense", "micasense", " MICASENSE "})
            EXPECT_TRUE(writesUtcCaptureTime(make)) << make;
        for (const char *make : {"DJI", "Parrot", "Sentera", "SONY", "unknown", ""})
            EXPECT_FALSE(writesUtcCaptureTime(make)) << make;
    }
}

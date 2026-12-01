/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The footprint an image gets from its EXIF and XMP. Its exact numbers are pinned: the camera
// model that the footprint and the coverage search share must not move a corner of it.

#include <string>

#include "entry.h"
#include "golden_support.h"
#include "gtest/gtest.h"
#include "json.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"

namespace
{
    using namespace ddb;

    std::string footprintWkt(double pitch, double yaw, double roll, const GeoLocation &geo, double relAltitude,
                             RollAxis rollAxis = RollAxis::Optical)
    {
        BasicPolygonGeometry geom;
        calculateFootprint(SensorSize(36, 24), geo, Focal(50, 0), CameraOrientation(pitch, yaw, roll, rollAxis), relAltitude, geom);
        return geom.toWkt();
    }

    // A tilted and rolled camera of a drone that flies at 100 m over a ground 98.31 m above the sea
    TEST(footprintFixed, Roll)
    {
        EXPECT_EQ(footprintWkt(-60, 30, 15, GeoLocation(46.842607, -91.99456, 198.31), 100.0), "POLYGONZ ((-91.99427319918 46.84365282415 98.31, -91.99478170487 46.84312266873 98.31, -91.99410457069 46.84264364567 98.31, -91.99345850485 46.84297241012 98.31, -91.99427319918 46.84365282415 98.31))");
    }

    // The camera of the flight axis: its pitch and its roll are the converted ones, and a roll to the right is positive
    TEST(footprintFixed, RollAboutTheFlightAxis)
    {
        const GeoLocation geo(46.842607, -91.99456, 198.31);
        // The same nadir as the camera of a gimbal
        EXPECT_EQ(footprintWkt(-90, 30, 0, geo, 100.0, RollAxis::Forward), footprintWkt(-90, 30, 0, geo, 100.0));
        // Tilted 30 degrees forward, looking north
        EXPECT_EQ(footprintWkt(-60, 0, 0, geo, 100.0, RollAxis::Forward), footprintWkt(-60, 0, 0, geo, 100.0));
        // A roll to the right looks east; about the optical axis it only turns the image
        EXPECT_NE(footprintWkt(-90, 0, 20, geo, 100.0, RollAxis::Forward), footprintWkt(-90, 0, 20, geo, 100.0));
    }

    // A camera that looks closer to the horizon than 10 degrees (a corner of the image does) has no footprint: it is not
    // taken as nadir
    TEST(footprintFixed, PitchNearTheHorizonHasNoFootprint)
    {
        const GeoLocation geo(46.842607, -91.99456, 198.31);
        BasicPolygonGeometry geom;
        EXPECT_EQ(calculateFootprint(SensorSize(36, 24), geo, Focal(50, 0), CameraOrientation(-10, 30, 0), 100.0, geom),
                  FootprintRefusal::NearHorizon);
        EXPECT_TRUE(geom.empty());
        EXPECT_EQ(footprintWkt(-10, 30, 0, geo, 100.0), "");
        // -30 degrees, which was the limit of the rectangle, is a tilted camera
        EXPECT_EQ(footprintWkt(-30, 30, 0, geo, 100.0), "POLYGONZ ((-91.99368704561 46.84578407915 98.31, -91.99442695065 46.84365605212 98.31, -91.99328036123 46.84318829209 98.31, -91.99090896888 46.84465072726 98.31, -91.99368704561 46.84578407915 98.31))");
    }

    // A camera that is not above the ground has no footprint, and says why
    TEST(footprintFixed, NoHeightHasNoFootprint)
    {
        const GeoLocation geo(46.842607, -91.99456, 198.31);
        for (const double relAltitude : {0.0, -4.0})
        {
            BasicPolygonGeometry geom;
            EXPECT_EQ(calculateFootprint(SensorSize(36, 24), geo, Focal(50, 0), CameraOrientation(-90, 30, 0), relAltitude, geom),
                      FootprintRefusal::NoHeight);
            EXPECT_TRUE(geom.empty());
        }
    }

    // A GPS altitude of 0 (no altitude in the tags) puts the ground at the relative altitude
    TEST(footprintFixed, NoGpsAltitude)
    {
        EXPECT_EQ(footprintWkt(-90, 135, 0, GeoLocation(46.842607, -91.99456, 0.0), 80.0), "POLYGONZ ((-91.99411379058 46.84266416732 80, -91.99446528764 46.84291160752 80, -91.9950062085 46.84254983093 80, -91.99465471127 46.84230239237 80, -91.99411379058 46.84266416732 80))");
    }

    // The southern hemisphere (a zone with a false northing) and the east, a yaw beyond 180
    TEST(footprintFixed, SouthernHemisphere)
    {
        EXPECT_EQ(footprintWkt(-75, -200, -8, GeoLocation(-33.8688, 151.2093, 120.5), 60.0), "POLYGONZ ((151.2096618743 -33.86897045553 60.5, 151.2094865314 -33.86873589032 60.5, 151.2090804999 -33.86890684499 60.5, 151.2092049086 -33.86917182754 60.5, 151.2096618743 -33.86897045553 60.5))");
    }

    TEST(footprintFixed, DroneImages)
    {
        TestArea ta(TEST_NAME);
        json footprints = json::object();
        json wkts = json::object();
        for (int number = 18; number <= 35; number++)
        {
            const std::string name = "DJI_00" + std::to_string(number) + ".JPG";
            const fs::path image = ta.downloadTestAsset(testDataUrl("images/" + name), name);
            Entry entry;
            parseEntry(image, ta.getFolder(), entry, false);
            ASSERT_EQ(entry.polygon_geom.size(), 5) << name;

            json ring = json::array();
            for (const auto &p : entry.polygon_geom.points)
                ring.push_back({p.x, p.y, p.z});
            footprints[name] = {{"ring", ring},
                                {"point", {entry.point_geom.points.at(0).x, entry.point_geom.points.at(0).y, entry.point_geom.points.at(0).z}}};
            wkts[name] = entry.polygon_geom.toWkt();
        }
        golden::expectGolden("footprint_drone_images", footprints);
        // The WKT the index stores, compared as strings: exactly, digit by digit
        golden::expectGolden("footprint_drone_images_wkt", wkts);
    }
}

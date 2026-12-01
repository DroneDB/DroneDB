/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The camera model that the footprint of an image and the position of a ground point in it share: a
// corner of the ground it sees is a corner of the image, and the point under a nadir camera is the
// middle of the image. The footprint is where the rays through the corners of the sensor meet the flat
// ground, so an oblique camera has a trapezoid and a roll turns the image.

#include <array>
#include <cmath>
#include <vector>

#include "camera_model.h"
#include "geo.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mathutil.h"

namespace
{
    using namespace ddb;

    constexpr int Width = 5472;
    constexpr int Height = 3648;
    constexpr double SensorWidth = 13.2;
    constexpr double SensorHeight = 8.8;
    constexpr double FocalLength = 8.8;

    CameraModel modelOf(double pitch, double yaw, double roll, double relAltitude = 100.0,
                        RollAxis rollAxis = RollAxis::Optical)
    {
        CameraModel model(SensorSize(SensorWidth, SensorHeight), Focal(FocalLength, 24.0),
                          CameraOrientation(pitch, yaw, roll, rollAxis), relAltitude);
        model.setImageSize(Width, Height);
        return model;
    }

    // The corners of the image, in the order of the footprint: upper left, lower left, lower right, upper right
    const double ImageCorners[4][2] = {{0, 0}, {0, Height}, {Width, Height}, {Width, 0}};

    void expectImagePosition(const CameraModel &model, const Projected2D &ground, double x, double y,
                             double tolerance = 1e-6)
    {
        const auto position = model.imagePosition(ground.x, ground.y);
        ASSERT_TRUE(position.has_value());
        EXPECT_NEAR(position->x, x, tolerance);
        EXPECT_NEAR(position->y, y, tolerance);
    }

    // What the footprint of a nadir camera was before the model took the whole attitude into account: the
    // rectangle of the angles of the field of view, turned by the yaw. It is the reference of the cameras
    // that look straight down and are not rolled.
    std::array<Projected2D, 4> nadirRectangle(double yaw, double relAltitude)
    {
        const double xView = 2.0 * std::atan(SensorWidth / (2.0 * FocalLength));
        const double yView = 2.0 * std::atan(SensorHeight / (2.0 * FocalLength));
        const double bottom = relAltitude * std::tan(-0.5 * yView);
        const double top = relAltitude * std::tan(0.5 * yView);
        const double left = relAltitude * std::tan(-0.5 * xView);
        const double right = relAltitude * std::tan(0.5 * xView);
        std::array<Projected2D, 4> corners = {Projected2D(left, top), Projected2D(left, bottom),
                                              Projected2D(right, bottom), Projected2D(right, top)};
        for (auto &corner : corners)
            corner.rotate(Projected2D(0.0, 0.0), -yaw);
        return corners;
    }

    TEST(CameraModel, NadirCameraHasTheRectangleOfItsFieldOfView)
    {
        for (const double yaw : {0.0, 90.0, -135.0, 311.0})
            for (const double relAltitude : {100.0, 12.25})
            {
                const auto footprint = modelOf(-90, yaw, 0, relAltitude).footprint();
                ASSERT_EQ(footprint.refusal, FootprintRefusal::None);
                const auto expected = nadirRectangle(yaw, relAltitude);
                for (size_t i = 0; i < 4; i++)
                {
                    EXPECT_NEAR(footprint.corners[i].x, expected[i].x, 0.01) << yaw << " " << i;
                    EXPECT_NEAR(footprint.corners[i].y, expected[i].y, 0.01) << yaw << " " << i;
                }
            }
    }

    TEST(CameraModel, GroundCornersAreImageCorners)
    {
        // Nadir, tilted, rolled, turned and upside down cameras. A camera that is rolled about the flight axis
        // looks to the side, and one that is rolled a lot has the horizon in its image: it has no footprint
        const std::vector<std::array<double, 3>> optical = {{-90, 0, 0},   {-90, 135, 0}, {-60, 30, 15},  {-45, -200, -8}, {-50, 270, 5},
                                     {-90, 20, 180}, {-60, 70, 180}, {-50, 10, -170}, {-90, 0, 90},   {-70, 0, 60}};
        const std::vector<std::array<double, 3>> forward = {{-90, 0, 0},  {-90, 135, 0}, {-60, 30, 15}, {-45, -200, -8},
                                     {-80, 270, 5}, {-90, 20, 25},  {-60, 70, -20}};
        for (const auto axis : {RollAxis::Optical, RollAxis::Forward})
            for (const auto &o : axis == RollAxis::Optical ? optical : forward)
            {
                const auto model = modelOf(o[0], o[1], o[2], 100.0, axis);
                SCOPED_TRACE("pitch " + std::to_string(o[0]) + " yaw " + std::to_string(o[1]) + " roll " +
                             std::to_string(o[2]) + (axis == RollAxis::Forward ? " forward" : " optical"));
                const auto footprint = model.footprint();
                ASSERT_EQ(footprint.refusal, FootprintRefusal::None);
                for (size_t i = 0; i < 4; i++)
                    expectImagePosition(model, footprint.corners[i], ImageCorners[i][0], ImageCorners[i][1], 0.01);
            }
    }

    double distance(const Projected2D &a, const Projected2D &b)
    {
        return std::hypot(a.x - b.x, a.y - b.y);
    }

    TEST(CameraModel, ObliqueCameraHasATrapezoidThatIsLongerAtTheFarEdge)
    {
        // 45 degrees below the horizon, looking north: the top of the image is the far edge
        const auto footprint = modelOf(-45, 0, 0).footprint();
        ASSERT_EQ(footprint.refusal, FootprintRefusal::None);
        const auto &[upperLeft, lowerLeft, lowerRight, upperRight] = footprint.corners;
        EXPECT_GT(distance(upperLeft, upperRight), distance(lowerLeft, lowerRight) * 1.5);
        // Symmetric about the line of sight, and the far edge is north of the near one
        EXPECT_NEAR(upperLeft.x, -upperRight.x, 1e-9);
        EXPECT_NEAR(lowerLeft.x, -lowerRight.x, 1e-9);
        EXPECT_GT(upperLeft.y, lowerLeft.y);
        // The near and far edges are where the rays through the middles of the top and bottom meet the ground
        const double halfView = std::atan(0.5 * SensorHeight / FocalLength);
        EXPECT_NEAR(lowerLeft.y, 100.0 * std::tan(deg2rad(45.0) - halfView), 1e-6);
        EXPECT_NEAR(upperLeft.y, 100.0 * std::tan(deg2rad(45.0) + halfView), 1e-6);
    }

    TEST(CameraModel, ARollOf180DegreesTurnsTheImageUpsideDown)
    {
        const auto upright = modelOf(-90, 30, 0).footprint();
        const auto turned = modelOf(-90, 30, 180).footprint();
        ASSERT_EQ(turned.refusal, FootprintRefusal::None);
        // The same ground, the corners the other way round: the upper left is where the lower right was
        for (size_t i = 0; i < 4; i++)
        {
            EXPECT_NEAR(turned.corners[i].x, upright.corners[(i + 2) % 4].x, 1e-9) << i;
            EXPECT_NEAR(turned.corners[i].y, upright.corners[(i + 2) % 4].y, 1e-9) << i;
        }
        // A point of the ground is found in the image, at the opposite place
        const auto model = modelOf(-90, 30, 180);
        const auto normal = modelOf(-90, 30, 0);
        const auto a = normal.imagePosition(10.0, 5.0);
        const auto b = model.imagePosition(10.0, 5.0);
        ASSERT_TRUE(a && b);
        EXPECT_NEAR(a->x + b->x, Width, 1e-6);
        EXPECT_NEAR(a->y + b->y, Height, 1e-6);
    }

    TEST(CameraModel, ARollOfTheOpticalAxisTurnsTheNadirImageClockwise)
    {
        // The right of the image is now the south and the top is the east
        const auto model = modelOf(-90, 0, 90);
        const auto east = model.imagePosition(10.0, 0.0);
        const auto south = model.imagePosition(0.0, -10.0);
        ASSERT_TRUE(east && south);
        EXPECT_NEAR(east->x, Width / 2.0, 1e-6);
        EXPECT_LT(east->y, Height / 2.0);
        EXPECT_NEAR(south->y, Height / 2.0, 1e-6);
        EXPECT_GT(south->x, Width / 2.0);
    }

    TEST(CameraModel, PointUnderNadirCameraIsTheMiddle)
    {
        for (const auto axis : {RollAxis::Optical, RollAxis::Forward})
            for (const double yaw : {0.0, 90.0, -135.0, 311.0})
                expectImagePosition(modelOf(-90, yaw, 0, 100.0, axis), Projected2D(0.0, 0.0), Width / 2.0, Height / 2.0);
    }

    TEST(CameraModel, AxisOfATiltedCameraIsTheMiddle)
    {
        // The ground the optical axis meets: pitch -60 is 30 degrees from the nadir, along the yaw (north,
        // with the yaw of 0). A roll about the optical axis does not move it
        const double along = 100.0 * std::tan(deg2rad(30.0));
        expectImagePosition(modelOf(-60, 0, 0), Projected2D(0.0, along), Width / 2.0, Height / 2.0);
        expectImagePosition(modelOf(-60, 0, 15), Projected2D(0.0, along), Width / 2.0, Height / 2.0);
        // With a yaw of 90 it is east of the point under the camera
        expectImagePosition(modelOf(-60, 90, 0), Projected2D(along, 0.0), Width / 2.0, Height / 2.0);
    }

    TEST(CameraModel, ACameraOfTheFlightRollAxisTiltsToItsSide)
    {
        // Of the flight axis the pitch is -90 for the nadir and 30 degrees more is a camera that looks 30
        // degrees forward, and a roll to the right looks to the right of the flight (the east when it flies north)
        const double slope = 100.0 * std::tan(deg2rad(30.0));
        expectImagePosition(modelOf(-60, 0, 0, 100.0, RollAxis::Forward), Projected2D(0.0, slope), Width / 2.0,
                            Height / 2.0);
        expectImagePosition(modelOf(-90, 0, 30, 100.0, RollAxis::Forward), Projected2D(slope, 0.0), Width / 2.0,
                            Height / 2.0);
        // Not so for the roll of the optical axis, which turns the image
        expectImagePosition(modelOf(-90, 0, 30), Projected2D(0.0, 0.0), Width / 2.0, Height / 2.0);
        EXPECT_NE(modelOf(-90, 0, 30).footprint().corners[0].x, modelOf(-90, 0, 30, 100.0, RollAxis::Forward).footprint().corners[0].x);
    }

    TEST(CameraModel, TheNadirIsTheSameForBothRollAxes)
    {
        const auto optical = modelOf(-90, 40, 0).footprint();
        const auto forward = modelOf(-90, 40, 0, 100.0, RollAxis::Forward).footprint();
        for (size_t i = 0; i < 4; i++)
        {
            EXPECT_NEAR(optical.corners[i].x, forward.corners[i].x, 1e-9);
            EXPECT_NEAR(optical.corners[i].y, forward.corners[i].y, 1e-9);
        }
    }

    TEST(CameraModel, ImageSidesAreTheGroundEdges)
    {
        const auto model = modelOf(-90, 0, 0);
        const auto footprint = model.footprint();
        const double top = footprint.corners[0].y;
        const double left = footprint.corners[0].x;
        // North up: the middle of the top edge, then of the left one
        expectImagePosition(model, Projected2D(0.0, top), Width / 2.0, 0);
        expectImagePosition(model, Projected2D(left, 0.0), 0, Height / 2.0);
        // East is to the right, and south is down
        const auto east = model.imagePosition(10.0, 0.0);
        const auto south = model.imagePosition(0.0, -10.0);
        ASSERT_TRUE(east && south);
        EXPECT_GT(east->x, Width / 2.0);
        EXPECT_GT(south->y, Height / 2.0);
    }

    TEST(CameraModel, YawTurnsTheImage)
    {
        // A camera that looks east has the east at the top of its image
        const auto model = modelOf(-90, 90, 0);
        const auto east = model.imagePosition(10.0, 0.0);
        ASSERT_TRUE(east.has_value());
        EXPECT_NEAR(east->x, Width / 2.0, 1e-6);
        EXPECT_LT(east->y, Height / 2.0);
    }

    TEST(CameraModel, PointsOutsideTheImageHaveNoPosition)
    {
        const auto model = modelOf(-90, 0, 0);
        const auto footprint = model.footprint();
        EXPECT_FALSE(model.imagePosition(footprint.corners[2].x * 1.01, 0.0).has_value());
        EXPECT_FALSE(model.imagePosition(0.0, footprint.corners[2].y * 1.01).has_value());
        EXPECT_FALSE(model.imagePosition(1.0e6, 1.0e6).has_value());
        EXPECT_FALSE(model.imagePosition(std::nan(""), 0.0).has_value());
    }

    TEST(CameraModel, PointsBehindTheImagePlaneHaveNoPosition)
    {
        // A camera 60 degrees below the horizon looking north does not see the ground far south of it, which is
        // behind the plane of the sensor
        const auto model = modelOf(-60, 0, 0);
        EXPECT_FALSE(model.imagePosition(0.0, -1000.0).has_value());
        EXPECT_FALSE(model.imagePosition(0.0, -50.0).has_value());
    }

    TEST(CameraModel, NoPositionWithoutImageSizeOrHeight)
    {
        CameraModel noSize(SensorSize(13.2, 8.8), Focal(8.8, 24.0), CameraOrientation(-90, 0, 0), 100.0);
        EXPECT_FALSE(noSize.imagePosition(0.0, 0.0).has_value());
        EXPECT_FALSE(modelOf(-90, 0, 0, 0.0).imagePosition(0.0, 0.0).has_value());
        EXPECT_FALSE(modelOf(-90, 0, 0, -5.0).imagePosition(0.0, 0.0).has_value());
    }

    TEST(CameraModel, NoFootprintWhenTheCameraIsNotAboveTheGround)
    {
        for (const double relAltitude : {0.0, -5.0})
        {
            const auto footprint = modelOf(-90, 0, 0, relAltitude).footprint();
            EXPECT_EQ(footprint.refusal, FootprintRefusal::NoHeight) << relAltitude;
        }
        EXPECT_EQ(modelOf(-90, 0, 0, 0.01).footprint().refusal, FootprintRefusal::None);
    }

    // The rays of a camera with a narrow sensor (0.2 mm wide) are those of the vertical plane to 0.65 degrees,
    // so the corner that is the nearest to the horizon looks, below it, about as much as the pitch less the
    // half of the vertical field of view (26.565 degrees)
    TEST(CameraModel, NoFootprintWhenACornerLooksLessThanTenDegreesBelowTheHorizon)
    {
        const auto narrow = [](double pitch)
        {
            return CameraModel(SensorSize(0.2, 8.8), Focal(8.8, 0.0), CameraOrientation(pitch, 0, 0), 100.0);
        };
        // The top corners are 9 degrees below the horizon
        EXPECT_EQ(narrow(-35.6).footprint().refusal, FootprintRefusal::NearHorizon);
        // The top corners are 11 degrees below it
        const auto footprint = narrow(-37.6).footprint();
        EXPECT_EQ(footprint.refusal, FootprintRefusal::None);
        EXPECT_NEAR(footprint.corners[0].y, 100.0 / std::tan(deg2rad(37.6) - std::atan(0.5)), 0.5);
        // Above the horizon and below the plane of the sensor
        EXPECT_EQ(narrow(-10).footprint().refusal, FootprintRefusal::NearHorizon);
        EXPECT_EQ(narrow(30).footprint().refusal, FootprintRefusal::NearHorizon);
    }

    TEST(CameraModel, GroundHeightAndRelAltitudeAreInverse)
    {
        for (const double gps : {198.31, 0.0, -3.5})
            for (const double rel : {100.0, 12.25})
            {
                const double ground = CameraModel::groundHeight(gps, rel);
                EXPECT_NEAR(CameraModel::relAltitudeOf(gps, ground), rel, 1e-9) << gps << " " << rel;
            }
        // No GPS altitude: the ground is at the height above ground
        EXPECT_EQ(CameraModel::groundHeight(0.0, 80.0), 80.0);
        EXPECT_EQ(CameraModel::groundHeight(198.31, 100.0), 198.31 - 100.0);
    }

    json fullProperties()
    {
        return json{{"width", Width},
                    {"height", Height},
                    {"sensorWidth", 13.2},
                    {"sensorHeight", 8.8},
                    {"focalLength", 8.8},
                    {"cameraYaw", 20.0},
                    {"cameraPitch", -90.0},
                    {"cameraRoll", 0.0},
                    {"hasCameraOrientation", true}};
    }

    TEST(CameraModel, FromProperties)
    {
        const auto model = CameraModel::fromProperties(fullProperties(), 100.0);
        ASSERT_TRUE(model.has_value());
        EXPECT_EQ(model->imageWidth(), Width);
        EXPECT_EQ(model->imageHeight(), Height);
        EXPECT_EQ(model->orientation().yaw, 20.0);
        EXPECT_EQ(model->orientation().rollAxis, RollAxis::Optical);
        const auto middle = model->imagePosition(0.0, 0.0);
        ASSERT_TRUE(middle.has_value());
        EXPECT_NEAR(middle->x, Width / 2.0, 1e-6);
        EXPECT_NEAR(middle->y, Height / 2.0, 1e-6);
    }

    TEST(CameraModel, FromPropertiesReadsTheRollAxis)
    {
        json forward = fullProperties();
        forward["cameraRollAxis"] = "forward";
        const auto model = CameraModel::fromProperties(forward, 100.0);
        ASSERT_TRUE(model.has_value());
        EXPECT_EQ(model->orientation().rollAxis, RollAxis::Forward);

        // An axis that is not known is not a camera: the footprint it makes is not the one of this model
        json unknown = fullProperties();
        unknown["cameraRollAxis"] = "sideways";
        EXPECT_FALSE(CameraModel::fromProperties(unknown, 100.0).has_value());
        unknown["cameraRollAxis"] = 3;
        EXPECT_FALSE(CameraModel::fromProperties(unknown, 100.0).has_value());
    }

    // An image of senseFly that was indexed before the axis of the roll was stored has the converted angles; the
    // ones of the other makes were not converted
    TEST(CameraModel, FromPropertiesOfAnOlderVersionHaveTheFlightRollAxisOnlyForSenseFly)
    {
        json properties = fullProperties();
        properties["make"] = "senseFly";
        auto model = CameraModel::fromProperties(properties, 100.0);
        ASSERT_TRUE(model.has_value());
        EXPECT_EQ(model->orientation().rollAxis, RollAxis::Forward);
        for (const json &make : {json("DJI"), json("SONY"), json("Parrot"), json(""), json(nullptr), json(3)})
        {
            properties["make"] = make;
            model = CameraModel::fromProperties(properties, 100.0);
            ASSERT_TRUE(model.has_value()) << make.dump();
            EXPECT_EQ(model->orientation().rollAxis, RollAxis::Optical) << make.dump();
        }
    }

    TEST(CameraModel, FromPropertiesNeedsEveryParameter)
    {
        for (const char *missing : {"width", "height", "sensorWidth", "sensorHeight", "focalLength", "cameraYaw",
                                    "cameraPitch", "cameraRoll", "hasCameraOrientation"})
        {
            json properties = fullProperties();
            properties.erase(missing);
            EXPECT_FALSE(CameraModel::fromProperties(properties, 100.0).has_value()) << missing;
        }

        // An orientation the tags did not give is a guess, not a camera
        json guessed = fullProperties();
        guessed["hasCameraOrientation"] = false;
        EXPECT_FALSE(CameraModel::fromProperties(guessed, 100.0).has_value());

        // A size or a focal length of 0, a number that is a string, a document that is not an object
        json zero = fullProperties();
        zero["focalLength"] = 0;
        EXPECT_FALSE(CameraModel::fromProperties(zero, 100.0).has_value());
        json text = fullProperties();
        text["sensorWidth"] = "13.2";
        EXPECT_FALSE(CameraModel::fromProperties(text, 100.0).has_value());
        EXPECT_FALSE(CameraModel::fromProperties(json::array(), 100.0).has_value());
    }
}

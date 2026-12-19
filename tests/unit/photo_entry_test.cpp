/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// What the index keeps of the camera of a photo: its orientation and the axis of its roll, the footprint of
// an oblique or rolled camera, the photo that has none and why, the band of a multispectral photo, and what
// a photo whose XMP packet is damaged keeps of all that and says about it. The metadata of the photo is
// given by a reader of the test (as exif_callers_test does), so each case is the tags of a camera and
// nothing else.

#include <algorithm>
#include <cmath>
#include <fstream>
#include <string>
#include <vector>

#include "camera_model.h"
#include "debug_log.h"
#include "entry.h"
#include "gdal_inc.h"
#include "exif_metadata.h"
#include "exif_tag_builders.h"
#include "geoproject.h"
#include "gtest/gtest.h"
#include "image_with_packet.h"
#include "json.h"
#include "odm_project_support.h"
#include "test.h"
#include "testarea.h"

namespace
{
    using namespace ddb;
    using namespace ddb::testtags;
    using exif::ImageMetadata;
    using exif::Tag;

    constexpr int Width = 4000;
    constexpr int Height = 3000;

    // The tags of a camera of 6.2 mm over 4000 pixels with a lens of 4.7 mm, at 46.84 N and -91.99 E, 100 m
    // above the ground and 198.31 m above the sea
    std::vector<Tag> cameraExif(const std::string &make)
    {
        return {asciiTag("Exif.Image.Make", make),
                asciiTag("Exif.Image.Model", "Test"),
                shortTag("Exif.Photo.FocalPlaneResolutionUnit", 4),
                rationalTag("Exif.Photo.FocalPlaneXResolution", {{40000, 62}}),
                rationalTag("Exif.Photo.FocalPlaneYResolution", {{40000, 62}}),
                rationalTag("Exif.Photo.FocalLength", {{47, 10}}),
                rationalTag("Exif.GPSInfo.GPSLatitude", {{46, 1}, {50, 1}, {3300, 100}}),
                asciiTag("Exif.GPSInfo.GPSLatitudeRef", "N"),
                rationalTag("Exif.GPSInfo.GPSLongitude", {{91, 1}, {59, 1}, {4400, 100}}),
                asciiTag("Exif.GPSInfo.GPSLongitudeRef", "W"),
                rationalTag("Exif.GPSInfo.GPSAltitude", {{19831, 100}}),
                shortTag("Exif.GPSInfo.GPSAltitudeRef", 0)};
    }

    // The photo of a camera with the metadata a reader of the test gives: its entry, and the reader that gives
    // its metadata for as long as the photo lives
    class Photo
    {
    public:
        Photo(TestArea &ta, ImageMetadata metadata, const std::string &name = "photo.jpg")
            : reader_(std::move(metadata)), scope_(reader_)
        {
            path = ta.getPath(name);
            testutils::writeJpeg(path, 32, 24);
            parseEntry(path, ta.getFolder(), entry, false);
        }

        // Over `relAltitude` metres of ground, with the XMP tags that it writes
        Photo(TestArea &ta, const std::string &make, std::vector<Tag> xmp, double relAltitude = 100.0)
            : Photo(ta, ImageMetadata(Width, Height, cameraExif(make), withHeight(std::move(xmp), relAltitude)))
        {
        }

        Entry entry;
        fs::path path;

        // Why geoproject refuses the photo, empty when it does not
        std::string problem() const
        {
            std::string problem;
            return photoGeoreferenceOf(path, problem).has_value() ? "" : problem;
        }

    private:
        static std::vector<Tag> withHeight(std::vector<Tag> xmp, double relAltitude)
        {
            xmp.push_back(xmpNumber("Xmp.drone-dji.RelativeAltitude", relAltitude));
            return xmp;
        }

        FixedReader reader_;
        exif::ScopedMetadataReader scope_;
    };

    Entry parsePhoto(TestArea &ta, const std::string &make, std::vector<Tag> xmp, double relAltitude = 100.0)
    {
        return Photo(ta, make, std::move(xmp), relAltitude).entry;
    }

    std::vector<Tag> gimbalTags(double pitch, double yaw, double roll)
    {
        return {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", pitch), xmpNumber("Xmp.drone-dji.GimbalYawDegree", yaw),
                xmpNumber("Xmp.drone-dji.GimbalRollDegree", roll)};
    }

    std::vector<Tag> bodyTags(double pitch, double yaw, double roll)
    {
        return {xmpNumber("Xmp.Camera.Pitch", pitch), xmpNumber("Xmp.Camera.Yaw", yaw),
                xmpNumber("Xmp.Camera.Roll", roll)};
    }

    double length(BasicPolygonGeometry polygon, int from, int to)
    {
        const Point a = polygon.getPoint(from);
        const Point b = polygon.getPoint(to);
        // Metres, near 46.84 N
        return std::hypot((a.x - b.x) * 111195.0 * std::cos(deg2rad(46.84)), (a.y - b.y) * 111195.0);
    }

    TEST(PhotoEntry, aGimbalPhotoKeepsItsAnglesAndHasNoRollAxis)
    {
        TestArea ta(TEST_NAME, true);
        const Entry entry = parsePhoto(ta, "DJI", gimbalTags(-90.0, 120.0, 180.0));
        ASSERT_EQ(entry.type, EntryType::GeoImage);
        EXPECT_TRUE(entry.properties.at("hasCameraOrientation").get<bool>());
        EXPECT_DOUBLE_EQ(entry.properties.at("cameraPitch").get<double>(), -90.0);
        EXPECT_DOUBLE_EQ(entry.properties.at("cameraRoll").get<double>(), 180.0);
        EXPECT_FALSE(entry.properties.contains("cameraRollAxis"));
        EXPECT_EQ(entry.polygon_geom.size(), 5);
        EXPECT_EQ(entry.footprintRefusal, FootprintRefusal::None);
    }

    TEST(PhotoEntry, aPhotoThatHasNoOrientationHasNoRollAxis)
    {
        TestArea ta(TEST_NAME, true);
        const Entry entry = parsePhoto(ta, "DJI", {});
        ASSERT_EQ(entry.type, EntryType::GeoImage);
        EXPECT_FALSE(entry.properties.at("hasCameraOrientation").get<bool>());
        EXPECT_FALSE(entry.properties.contains("cameraRollAxis"));
    }

    TEST(PhotoEntry, aBodyPhotoHasConvertedAnglesAndSaysWhichAxisTheRollIsAbout)
    {
        TestArea ta(TEST_NAME, true);
        const Entry entry = parsePhoto(ta, "Parrot", bodyTags(0.0, 45.0, 0.0));
        ASSERT_EQ(entry.type, EntryType::GeoImage);
        EXPECT_DOUBLE_EQ(entry.properties.at("cameraPitch").get<double>(), -90.0);
        EXPECT_EQ(entry.properties.at("cameraRollAxis").get<std::string>(), "forward");

        // Of the same camera looking 30 degrees forward and rolled to the left by 5 degrees
        const Entry tilted = parsePhoto(ta, "Parrot", bodyTags(30.0, 45.0, 5.0));
        EXPECT_DOUBLE_EQ(tilted.properties.at("cameraPitch").get<double>(), -60.0);
        EXPECT_DOUBLE_EQ(tilted.properties.at("cameraRoll").get<double>(), -5.0);
        EXPECT_EQ(tilted.properties.at("cameraRollAxis").get<std::string>(), "forward");
        ASSERT_EQ(tilted.polygon_geom.size(), 5);

        // The same camera of a make that writes the gimbal angles there is a gimbal
        const Entry dji = parsePhoto(ta, "DJI", bodyTags(-60.0, 45.0, 5.0));
        EXPECT_DOUBLE_EQ(dji.properties.at("cameraPitch").get<double>(), -60.0);
        EXPECT_FALSE(dji.properties.contains("cameraRollAxis"));
    }

    TEST(PhotoEntry, anObliquePhotoHasATrapezoidThatKeepsTheOrderOfTheCorners)
    {
        TestArea ta(TEST_NAME, true);
        // Looking north from 100 m, 45 degrees below the horizon
        const Entry entry = parsePhoto(ta, "DJI", gimbalTags(-45.0, 0.0, 0.0));
        ASSERT_EQ(entry.polygon_geom.size(), 5);
        // Upper left, lower left, lower right, upper right, upper left
        const auto &points = entry.polygon_geom.points;
        EXPECT_EQ(points[0].x, points[4].x);
        EXPECT_EQ(points[0].y, points[4].y);
        EXPECT_GT(points[0].y, points[1].y);
        EXPECT_GT(points[3].y, points[2].y);
        EXPECT_LT(points[0].x, points[3].x);
        EXPECT_LT(points[1].x, points[2].x);
        // The far edge (the top of the image) is longer than the near one
        EXPECT_GT(length(entry.polygon_geom, 0, 3), 1.5 * length(entry.polygon_geom, 1, 2));
        // The ground is at the height of the photo less the height above ground
        EXPECT_NEAR(points[0].z, 198.31 - 100.0, 1e-9);
    }

    TEST(PhotoEntry, aPhotoHasNoFootprintWhenItIsNotAboveTheGround)
    {
        TestArea ta(TEST_NAME, true);
        for (const double relAltitude : {0.0, -3.0})
        {
            const Photo photo(ta, "DJI", gimbalTags(-90.0, 0.0, 0.0), relAltitude);
            const Entry &entry = photo.entry;
            // It has its position, and its type is the one of a photo with a position
            ASSERT_EQ(entry.type, EntryType::GeoImage) << relAltitude;
            EXPECT_EQ(entry.point_geom.size(), 1) << relAltitude;
            EXPECT_TRUE(entry.polygon_geom.empty()) << relAltitude;
            EXPECT_EQ(entry.footprintRefusal, FootprintRefusal::NoHeight) << relAltitude;

            // Geoproject and the tiles of a photo say why they refuse it
            EXPECT_NE(photo.problem().find("not above the ground"), std::string::npos) << photo.problem();
        }
    }

    TEST(PhotoEntry, aPhotoHasNoFootprintWhenItLooksNearTheHorizon)
    {
        TestArea ta(TEST_NAME, true);
        // 15 degrees below the horizon: the top of the image is above it
        const Photo photo(ta, "DJI", gimbalTags(-15.0, 0.0, 0.0));
        const Entry &entry = photo.entry;
        ASSERT_EQ(entry.type, EntryType::GeoImage);
        EXPECT_EQ(entry.point_geom.size(), 1);
        EXPECT_TRUE(entry.polygon_geom.empty());
        EXPECT_EQ(entry.footprintRefusal, FootprintRefusal::NearHorizon);

        EXPECT_NE(photo.problem().find("less than 10 degrees below"), std::string::npos) << photo.problem();
    }

    TEST(PhotoEntry, aPhotoWithAFootprintIsGeoreferencedByIt)
    {
        TestArea ta(TEST_NAME, true);
        auto xmp = gimbalTags(-90.0, 0.0, 180.0);
        xmp.push_back(xmpNumber("Xmp.drone-dji.RelativeAltitude", 100.0));
        FixedReader reader(ImageMetadata(Width, Height, cameraExif("DJI"), std::move(xmp)));
        exif::ScopedMetadataReader scope(reader);
        const fs::path photo = ta.getPath("photo.jpg");
        testutils::writeJpeg(photo, 32, 24);

        std::string problem;
        const auto georeference = photoGeoreferenceOf(photo, problem);
        ASSERT_TRUE(georeference.has_value()) << problem;
        EXPECT_EQ(georeference->width, Width);
        EXPECT_EQ(georeference->height, Height);
    }

    TEST(PhotoEntry, aSingleBandPhotoHasItsBandAndAMultiBandOneHasNone)
    {
        TestArea ta(TEST_NAME, true);
        const Entry band = parsePhoto(ta, "Sentera", {xmpText("Xmp.Camera.BandName", " NIR "),
                                                      xmpText("Xmp.Camera.CentralWavelength", "842")});
        ASSERT_EQ(band.type, EntryType::GeoImage);
        EXPECT_EQ(band.properties.at("bandName").get<std::string>(), "NIR");
        EXPECT_DOUBLE_EQ(band.properties.at("centralWavelength").get<double>(), 842.0);
        // The sensor is the one of the make and the model, whatever the band
        EXPECT_EQ(band.properties.at("sensor").get<std::string>(), "sentera test");

        const Entry named = parsePhoto(ta, "Sentera", {xmpText("Xmp.Camera.BandName", "Red")});
        EXPECT_EQ(named.properties.at("bandName").get<std::string>(), "Red");
        EXPECT_FALSE(named.properties.contains("centralWavelength"));

        // A wavelength alone is not a band
        const Entry wavelength = parsePhoto(ta, "Sentera", {xmpText("Xmp.Camera.CentralWavelength", "842")});
        EXPECT_FALSE(wavelength.properties.contains("bandName"));
        EXPECT_FALSE(wavelength.properties.contains("centralWavelength"));

        // Several bands: a sequence of names, or the names in one text
        const std::vector<Tag> several[] = {{xmpSequence("Xmp.Camera.BandName", {"Red", "Green", "Blue"}),
                                             xmpSequence("Xmp.Camera.CentralWavelength", {"668", "560", "475"})},
                                            {xmpText("Xmp.Camera.BandName", "Red,Green,Blue"),
                                             xmpText("Xmp.Camera.CentralWavelength", "668,560,475")}};
        for (const auto &tags : several)
        {
            const Entry merged = parsePhoto(ta, "Sentera", tags);
            EXPECT_FALSE(merged.properties.contains("bandName"));
            EXPECT_FALSE(merged.properties.contains("centralWavelength"));
            EXPECT_EQ(merged.properties.at("sensor").get<std::string>(), "sentera test");
        }

        EXPECT_FALSE(parsePhoto(ta, "Sentera", {}).properties.contains("bandName"));
    }

    // ------------------------------------------------------------------ a damaged XMP packet

    // The tags of a photo whose XMP packet is damaged are the fields the helper recovered from its text: a
    // field whose text is not a number (xmpText) says so with its `ok` member
    Photo damagedPhoto(TestArea &ta, std::vector<Tag> xmp, std::vector<Tag> exif = cameraExif("DJI"),
                       int width = Width, int height = Height)
    {
        return Photo(ta, ImageMetadata(width, height, std::move(exif), std::move(xmp), true));
    }

    std::vector<Tag> join(std::vector<Tag> first, const std::vector<Tag> &second)
    {
        first.insert(first.end(), second.begin(), second.end());
        return first;
    }

    // The tags of the camera without what tells its sensor and its lens
    std::vector<Tag> exifWithoutLens(const std::string &make)
    {
        auto tags = cameraExif(make);
        tags.erase(std::remove_if(tags.begin(), tags.end(),
                                  [](const Tag &tag) {
                                      return tag.key().rfind("Exif.Photo.Focal", 0) == 0;
                                  }),
                   tags.end());
        return tags;
    }

    TEST(PhotoEntry, theAnglesOfADamagedPacketAreUsedOnlyWhenAllThreeComeFromOneSource)
    {
        struct Row
        {
            const char *what;
            std::vector<Tag> tags;
            bool oriented;
            double pitch;
        };
        const std::vector<Row> rows = {
            {"the gimbal", gimbalTags(-90.0, 120.0, 180.0), true, -90.0},
            {"the yaw of the flight is no yaw of the camera",
             {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -90.0), xmpNumber("Xmp.drone-dji.GimbalRollDegree", 0.0),
              xmpNumber("Xmp.drone-dji.FlightYawDegree", -63.0)},
             false, 0.0},
            {"a yaw that is not a number",
             {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -90.0), xmpNumber("Xmp.drone-dji.GimbalRollDegree", 0.0),
              xmpText("Xmp.drone-dji.GimbalYawDegree", "117.3x")},
             false, 0.0},
            {"the camera source when the gimbal one is not complete",
             join({xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -80.0), xmpNumber("Xmp.drone-dji.GimbalRollDegree", 0.0)},
                  bodyTags(-60.0, 45.0, 5.0)),
             true, -60.0},
            {"angles of two sources",
             {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -90.0), xmpNumber("Xmp.drone-dji.GimbalRollDegree", 0.0),
              xmpNumber("Xmp.Camera.Yaw", 45.0)},
             false, 0.0},
            {"two complete sources: the gimbal first", join(gimbalTags(-90.0, 120.0, 0.0), bodyTags(-60.0, 45.0, 5.0)),
             true, -90.0}};

        TestArea ta(TEST_NAME, true);
        for (const auto &row : rows)
        {
            const Photo photo = damagedPhoto(ta, join(row.tags, {xmpNumber("Xmp.drone-dji.RelativeAltitude", 100.0)}));
            const Entry &entry = photo.entry;
            ASSERT_EQ(entry.type, EntryType::GeoImage) << row.what;
            EXPECT_EQ(entry.properties.at("hasCameraOrientation").get<bool>(), row.oriented) << row.what;
            if (row.oriented)
            {
                EXPECT_DOUBLE_EQ(entry.properties.at("cameraPitch").get<double>(), row.pitch) << row.what;
                EXPECT_EQ(entry.polygon_geom.size(), 5) << row.what;
                EXPECT_EQ(entry.footprintRefusal, FootprintRefusal::None) << row.what;
            }
            else
            {
                // The photo stays on the map as a point
                EXPECT_EQ(entry.point_geom.size(), 1) << row.what;
                EXPECT_TRUE(entry.polygon_geom.empty()) << row.what;
                EXPECT_EQ(entry.footprintRefusal, FootprintRefusal::XmpDamaged) << row.what;
            }
        }

        // An intact packet is read as it always was: the angles of two sources, the yaw of the flight
        const auto mixed = parsePhoto(ta, "DJI", {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -90.0),
                                                  xmpNumber("Xmp.drone-dji.GimbalRollDegree", 0.0),
                                                  xmpNumber("Xmp.Camera.Yaw", 45.0)});
        EXPECT_TRUE(mixed.properties.at("hasCameraOrientation").get<bool>());
        EXPECT_DOUBLE_EQ(mixed.properties.at("cameraYaw").get<double>(), 45.0);
        const auto flight = parsePhoto(ta, "DJI", {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -90.0),
                                                   xmpNumber("Xmp.drone-dji.GimbalRollDegree", 0.0),
                                                   xmpNumber("Xmp.drone-dji.FlightYawDegree", -63.0)});
        EXPECT_TRUE(flight.properties.at("hasCameraOrientation").get<bool>());
        EXPECT_DOUBLE_EQ(flight.properties.at("cameraYaw").get<double>(), -63.0);
    }

    TEST(PhotoEntry, theHeightOfADamagedPacketIsItsRelativeAltitudeAlone)
    {
        TestArea ta(TEST_NAME, true);
        const auto angles = gimbalTags(-90.0, 120.0, 0.0);

        // Without it, the height is not the altitude above the sea less the one of the terrain
        const Photo noHeight = damagedPhoto(ta, angles);
        ASSERT_EQ(noHeight.entry.type, EntryType::GeoImage);
        EXPECT_EQ(noHeight.entry.point_geom.size(), 1);
        EXPECT_TRUE(noHeight.entry.polygon_geom.empty());
        EXPECT_EQ(noHeight.entry.footprintRefusal, FootprintRefusal::XmpDamaged);

        // geoproject says why it refuses the photo, and names the damaged metadata
        EXPECT_NE(noHeight.problem().find("XMP metadata of the photo is damaged"), std::string::npos)
            << noHeight.problem();

        // A height that is not a number is no height
        const Photo textHeight = damagedPhoto(ta, join(angles, {xmpText("Xmp.drone-dji.RelativeAltitude", "25.0x")}));
        EXPECT_TRUE(textHeight.entry.polygon_geom.empty());
        EXPECT_EQ(textHeight.entry.footprintRefusal, FootprintRefusal::XmpDamaged);

        // An intact packet without it keeps the height of the terrain estimate: the result does not change
        const Entry intact = parsePhoto(ta, "DJI", angles);
        EXPECT_EQ(intact.polygon_geom.size(), 5);
        EXPECT_EQ(intact.footprintRefusal, FootprintRefusal::None);
    }

    TEST(PhotoEntry, aDamagedPacketMovesThePhotoOnlyWithANumberForBothCoordinates)
    {
        // The EXIF position of cameraExif: 46 50 33 N, 91 59 44 W, 198.31 m
        constexpr double exifLatitude = 46.0 + 50.0 / 60.0 + 33.0 / 3600.0;
        constexpr double exifLongitude = -(91.0 + 59.0 / 60.0 + 44.0 / 3600.0);

        struct Row
        {
            const char *what;
            std::vector<Tag> tags;
            double latitude, longitude, altitude;
        };
        const std::vector<Row> rows = {
            {"a latitude that is not a number", {xmpText("Xmp.drone-dji.Latitude", "37x4455"), xmpNumber("Xmp.drone-dji.Longitude", 11.5)},
             exifLatitude, exifLongitude, 198.31},
            {"a latitude without a longitude", {xmpNumber("Xmp.drone-dji.Latitude", 37.25)}, exifLatitude, exifLongitude,
             198.31},
            {"two numbers", {xmpNumber("Xmp.drone-dji.Latitude", 37.25), xmpNumber("Xmp.drone-dji.Longitude", 11.5)}, 37.25,
             11.5, 198.31},
            {"an altitude that is not a number",
             {xmpNumber("Xmp.drone-dji.Latitude", 37.25), xmpNumber("Xmp.drone-dji.Longitude", 11.5),
              xmpText("Xmp.drone-dji.AbsoluteAltitude", "150.7x")},
             37.25, 11.5, 198.31},
            {"an altitude", {xmpNumber("Xmp.drone-dji.AbsoluteAltitude", 150.5)}, exifLatitude, exifLongitude, 150.5}};

        TestArea ta(TEST_NAME, true);
        for (const auto &row : rows)
        {
            const Photo photo = damagedPhoto(ta, row.tags);
            ASSERT_EQ(photo.entry.point_geom.size(), 1) << row.what;
            const Point point = photo.entry.point_geom.points.front();
            EXPECT_NEAR(point.y, row.latitude, 1e-6) << row.what;
            EXPECT_NEAR(point.x, row.longitude, 1e-6) << row.what;
            EXPECT_NEAR(point.z, row.altitude, 1e-3) << row.what;
        }

        // Without an EXIF position the coordinates of the XMP are the position, when both are numbers
        const Photo xmpOnly = damagedPhoto(ta, {xmpNumber("Xmp.drone-dji.Latitude", 37.25), xmpNumber("Xmp.drone-dji.Longitude", 11.5)},
                                           {asciiTag("Exif.Image.Make", "DJI")});
        EXPECT_EQ(xmpOnly.entry.type, EntryType::GeoImage);
        const Photo textLongitude = damagedPhoto(ta, {xmpNumber("Xmp.drone-dji.Latitude", 37.25), xmpText("Xmp.drone-dji.Longitude", "11.5x")},
                                                 {asciiTag("Exif.Image.Make", "DJI")});
        EXPECT_EQ(textLongitude.entry.type, EntryType::Image);
        EXPECT_TRUE(textLongitude.entry.point_geom.empty());
    }

    TEST(PhotoEntry, theCaptureTimeOfADamagedPacketIsReplacedOnlyByAFullDate)
    {
        auto exif = cameraExif("DJI");
        exif.push_back(asciiTag("Exif.Photo.DateTimeOriginal", "2024:05:01 10:20:30"));

        TestArea ta(TEST_NAME, true);
        const auto captureTime = [&](const std::vector<Tag> &xmp) {
            return damagedPhoto(ta, xmp, exif).entry.properties.at("captureTime").get<double>();
        };
        const double fromExif = captureTime({});
        ASSERT_GT(fromExif, 0.0);

        // A date that is not whole is no time, and the good time of the EXIF stays
        EXPECT_EQ(captureTime({xmpText("Xmp.drone-dji.UTCAtExposure", "2024-05-01T10:20:3x")}), fromExif);
        // Nor is a zone that no clock has
        EXPECT_EQ(captureTime({xmpText("Xmp.drone-dji.UTCAtExposure", "2024-05-01T10:20:35+82:00")}), fromExif);
        // A whole date is one
        EXPECT_NE(captureTime({xmpText("Xmp.drone-dji.UTCAtExposure", "2024-05-01T10:20:35")}), fromExif);
    }

    TEST(PhotoEntry, aPhotoWithADamagedPacketSaysSoAndSaysWhenItHasNoFootprintBecauseOfIt)
    {
        const std::string noFootprint = "; no footprint: the flight height or the camera angles are missing";
        const auto height = xmpNumber("Xmp.drone-dji.RelativeAltitude", 100.0);

        struct Row
        {
            const char *what;
            std::vector<Tag> xmp;
            std::vector<Tag> exif;
            int width;
            std::string warning;
            FootprintRefusal refusal;
        };
        const std::vector<Row> rows = {
            {"nothing recovered, no EXIF", {}, {}, Width, "XMP metadata damaged: no field could be read", FootprintRefusal::None},
            {"one field and no position", {xmpText("Xmp.dc.title", "Quarry")}, {asciiTag("Exif.Image.Make", "DJI")}, Width,
             "XMP metadata damaged: 1 field recovered", FootprintRefusal::None},
            {"every field of the footprint", join(gimbalTags(-90.0, 120.0, 0.0), {height}), cameraExif("DJI"), Width,
             "XMP metadata damaged: 4 fields recovered", FootprintRefusal::None},
            {"no height", gimbalTags(-90.0, 120.0, 0.0), cameraExif("DJI"), Width,
             "XMP metadata damaged: 3 fields recovered" + noFootprint, FootprintRefusal::XmpDamaged},
            {"no angles and nothing else", {height}, cameraExif("DJI"), Width,
             "XMP metadata damaged: 1 field recovered" + noFootprint, FootprintRefusal::XmpDamaged},
            {"no angles, the sensor and the lens unknown", {height}, exifWithoutLens("DJI"), Width,
             "XMP metadata damaged: 1 field recovered" + noFootprint, FootprintRefusal::XmpDamaged},
            {"everything but the sensor and the lens", join(gimbalTags(-90.0, 120.0, 0.0), {height}), exifWithoutLens("DJI"),
             Width, "XMP metadata damaged: 4 fields recovered", FootprintRefusal::None},
            {"a panorama", {height}, cameraExif("DJI"), 2 * Height, "XMP metadata damaged: 1 field recovered",
             FootprintRefusal::None},
            {"a camera that looks near the horizon", join(gimbalTags(-15.0, 0.0, 0.0), {height}), cameraExif("DJI"), Width,
             "XMP metadata damaged: 4 fields recovered", FootprintRefusal::NearHorizon}};

        TestArea ta(TEST_NAME, true);
        for (const auto &row : rows)
        {
            const Photo photo(ta, ImageMetadata(row.width, Height, row.exif, row.xmp, true));
            const Entry &entry = photo.entry;
            EXPECT_EQ(entry.properties.value("warning", ""), row.warning) << row.what;
            EXPECT_EQ(entry.properties.value("warningCode", ""), "xmp-damaged") << row.what;
            EXPECT_EQ(entry.footprintRefusal, row.refusal) << row.what;
        }

        // A video has no footprint to lose and no packet to speak of: it never gets the warning
        const Photo video(ta, ImageMetadata(Width, Height, cameraExif("DJI"), {xmpText("Xmp.xmp.Nickname", "Quarry")}, true),
                          "clip.mp4");
        EXPECT_FALSE(video.entry.properties.is_object() && video.entry.properties.contains("warningCode"));

        // An intact packet, or a photo without one, has no warning
        EXPECT_FALSE(parsePhoto(ta, "DJI", gimbalTags(-90.0, 120.0, 0.0)).properties.contains("warning"));
        const Photo intactWithoutTags(ta, ImageMetadata(Width, Height, {}, {}));
        EXPECT_FALSE(intactWithoutTags.entry.properties.contains("warning"));
        EXPECT_FALSE(intactWithoutTags.entry.properties.contains("warningCode"));
    }

    // A reader that finds no metadata in any file, with a reason that has a path in it
    class NoMetadataReader : public exif::IMetadataReader
    {
    public:
        exif::ReadResult read(const fs::path &file) override
        {
            exif::ReadResult result;
            result.message = "cannot read " + io::toUtf8(file);
            return result;
        }

        exif::WriteResult write(const fs::path &, const exif::TagAssignments &) override
        {
            return {};
        }
    };

    // A TIFF without a projection, which is an image (a valid BigTIFF raster is one the reader cannot read)
    void writeTiff(const fs::path &path, bool bigTiff = false)
    {
        char **options = bigTiff ? CSLSetNameValue(nullptr, "BIGTIFF", "YES") : nullptr;
        GDALDatasetH dataset = GDALCreate(GDALGetDriverByName("GTiff"), path.string().c_str(), 8, 8, 1, GDT_Byte, options);
        CSLDestroy(options);
        ASSERT_NE(dataset, nullptr);
        GDALClose(dataset);
    }

    TEST(PhotoEntry, metadataThatCannotBeReadIsReportedOnlyForTheFormatsTheReaderKnows)
    {
        TestArea ta(TEST_NAME, true);
        NoMetadataReader reader;
        exif::ScopedMetadataReader scope(reader);

        // A TIFF may be a valid BigTIFF raster that the reader cannot read: it is no problem of the file
        for (const char *name : {"a.jpg", "b.jpeg", "c.dng", "d.png", "e.gif", "f.webp", "G.JPG", "a.tif", "b.tiff", "c.mp4"})
        {
            const fs::path path = ta.getPath(name);
            const std::string extension = io::lowerExtension(path);
            if (extension == "tif" || extension == "tiff")
                writeTiff(path);
            else
                testutils::writeJpeg(path, 32, 24);
            Entry entry;
            parseEntry(path, ta.getFolder(), entry, false);

            const bool expected = extension != "tif" && extension != "tiff" && extension != "mp4";
            const auto property = [&](const char *key) -> std::string {
                return entry.properties.is_object() ? entry.properties.value(key, "") : "";
            };
            EXPECT_EQ(property("warningCode"), expected ? "metadata-unreadable" : "") << name;
            // No path in it: it goes to the clients of the index
            EXPECT_EQ(property("warning"), expected ? "Image metadata could not be read" : "") << name;
        }
    }
    // ------------------------------------------------------------------ real files, read by the real helper

    std::string readBytes(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    void writeBytes(const fs::path &file, const std::string &bytes)
    {
        std::ofstream(file, std::ios::binary) << bytes;
    }

    // A JPEG of 32 x 24 pixels with the camera of cameraExif in its EXIF tags (a sensor of 6.2 mm) and the XMP
    // packet that the test gives, indexed with the reader of the process
    Entry indexRealPhoto(TestArea &ta, const std::string &name, const std::string &packet)
    {
        const fs::path path = ta.getPath(name);
        testutils::writeJpeg(path, 32, 24);
        writeBytes(path, testimage::jpegWithPacket(readBytes(path), packet));
        const auto written = exif::metadataReader().write(
            path, {{"Exif.Image.Make", "DJI"},
                   {"Exif.Image.Model", "Test"},
                   {"Exif.Photo.FocalPlaneResolutionUnit", "4"},
                   {"Exif.Photo.FocalPlaneXResolution", "320/62"},
                   {"Exif.Photo.FocalPlaneYResolution", "320/62"},
                   {"Exif.Photo.FocalLength", "47/10"},
                   {"Exif.GPSInfo.GPSLatitude", "46/1 50/1 3300/100"},
                   {"Exif.GPSInfo.GPSLatitudeRef", "N"},
                   {"Exif.GPSInfo.GPSLongitude", "91/1 59/1 4400/100"},
                   {"Exif.GPSInfo.GPSLongitudeRef", "W"},
                   {"Exif.GPSInfo.GPSAltitude", "19831/100"},
                   {"Exif.GPSInfo.GPSAltitudeRef", "0"}});
        EXPECT_TRUE(written.ok) << written.message;
        Entry entry;
        parseEntry(path, ta.getFolder(), entry, false);
        return entry;
    }

    TEST(PhotoEntry, aDamagedPacketOfARealFileGivesTheCameraAndTheFootprintOfTheIntactFile)
    {
        TestArea ta(TEST_NAME, true);
        const std::string declaration = " xmlns:drone-dji=\"http://www.dji.com/drone-dji/1.0/\""
                                        " xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\"";
        const std::string attributes = " drone-dji:GimbalPitchDegree=\"-90.00\" drone-dji:GimbalYawDegree=\"+117.30\""
                                       " drone-dji:GimbalRollDegree=\"+0.00\" drone-dji:RelativeAltitude=\"+100.00\"";
        const std::string intactPacket =
            testimage::xmpPacket(declaration, attributes, "<xmp:Nickname>Quarry</xmp:Nickname>\n");
        // A misspelled closing tag: the XML is not well formed, every field is still readable
        const std::string damagedPacket = intactPacket.substr(0, intactPacket.find("</xmp:Nickname>")) + "</xmp:Nick>" +
                                          intactPacket.substr(intactPacket.find("</xmp:Nickname>") + 15);

        const Entry intact = indexRealPhoto(ta, "intact.jpg", intactPacket);
        const Entry damaged = indexRealPhoto(ta, "damaged.jpg", damagedPacket);

        ASSERT_EQ(intact.type, EntryType::GeoImage);
        ASSERT_EQ(intact.polygon_geom.size(), 5) << "the intact photo has a footprint";
        EXPECT_FALSE(intact.properties.contains("warningCode"));

        EXPECT_EQ(damaged.type, EntryType::GeoImage);
        EXPECT_EQ(damaged.footprintRefusal, FootprintRefusal::None);
        ASSERT_EQ(damaged.polygon_geom.size(), intact.polygon_geom.size());
        for (int i = 0; i < intact.polygon_geom.size(); i++)
        {
            EXPECT_DOUBLE_EQ(damaged.polygon_geom.points[i].x, intact.polygon_geom.points[i].x) << i;
            EXPECT_DOUBLE_EQ(damaged.polygon_geom.points[i].y, intact.polygon_geom.points[i].y) << i;
            EXPECT_DOUBLE_EQ(damaged.polygon_geom.points[i].z, intact.polygon_geom.points[i].z) << i;
        }
        ASSERT_EQ(damaged.point_geom.size(), 1);
        EXPECT_DOUBLE_EQ(damaged.point_geom.points[0].x, intact.point_geom.points[0].x);
        EXPECT_DOUBLE_EQ(damaged.point_geom.points[0].y, intact.point_geom.points[0].y);

        // The camera properties are the same: the only difference is the warning, which names the 5 fields
        auto withoutWarning = [](json properties) {
            properties.erase("warning");
            properties.erase("warningCode");
            return properties;
        };
        EXPECT_TRUE(intact.properties.at("hasCameraOrientation").get<bool>());
        EXPECT_EQ(withoutWarning(damaged.properties), withoutWarning(intact.properties));
        EXPECT_EQ(damaged.properties.value("warningCode", ""), "xmp-damaged");
        EXPECT_EQ(damaged.properties.value("warning", ""), "XMP metadata damaged: 5 fields recovered");
    }

    TEST(PhotoEntry, aTruncatedJpegHasNoMetadataAndTheWarningHasNoPathButTheLogHasTheReason)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path path = ta.getPath("truncated.jpg");
        testutils::writeJpeg(path, 32, 24);
        writeBytes(path, readBytes(path).substr(0, 30));

        testtools::DebugLog log;
        Entry entry;
        parseEntry(path, ta.getFolder(), entry, false);

        EXPECT_EQ(entry.type, EntryType::Image);
        EXPECT_EQ(entry.properties.value("warningCode", ""), "metadata-unreadable");
        const std::string warning = entry.properties.value("warning", "");
        EXPECT_EQ(warning, "Image metadata could not be read");
        EXPECT_EQ(warning.find(io::toUtf8(ta.getFolder())), std::string::npos);
        EXPECT_EQ(warning.find("truncated"), std::string::npos);

        // The log says which file and why: what the helper said follows the path in parentheses
        const auto records = log.matching("Cannot read EXIF data: ");
        ASSERT_FALSE(records.empty());
        const size_t reason = records.front().find(" (", records.front().find("truncated.jpg"));
        ASSERT_NE(reason, std::string::npos) << records.front();
        EXPECT_GT(records.front().size() - reason, 5u) << records.front();
    }

    TEST(PhotoEntry, aValidBigTiffWithoutAProjectionIsAnImageWithoutAMetadataWarning)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path path = ta.getPath("big.tif");
        writeTiff(path, true);

        Entry entry;
        parseEntry(path, ta.getFolder(), entry, false);
        EXPECT_EQ(entry.type, EntryType::Image);
        EXPECT_FALSE(entry.properties.contains("warningCode"));
        EXPECT_FALSE(entry.properties.contains("warning"));
    }
}

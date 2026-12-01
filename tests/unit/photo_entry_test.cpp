/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// What the index keeps of the camera of a photo: its orientation and the axis of its roll, the footprint of
// an oblique or rolled camera, the photo that has none and why, and the band of a multispectral photo. The
// metadata of the photo is given by a reader of the test (as exif_callers_test does), so each case is the
// tags of a camera and nothing else.

#include <cmath>
#include <string>
#include <vector>

#include "camera_model.h"
#include "entry.h"
#include "exif_metadata.h"
#include "exif_tag_builders.h"
#include "geoproject.h"
#include "gtest/gtest.h"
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

    // A reader that answers every file with the same metadata
    class FixedReader : public exif::IMetadataReader
    {
    public:
        explicit FixedReader(ImageMetadata metadata) : metadata_(std::move(metadata)) {}

        exif::ReadResult read(const fs::path &) override
        {
            exif::ReadResult result;
            result.metadata = metadata_;
            return result;
        }

        exif::WriteResult write(const fs::path &, const exif::TagAssignments &) override
        {
            exif::WriteResult result;
            result.ok = true;
            return result;
        }

    private:
        ImageMetadata metadata_;
    };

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

    // The photo of a camera over `relAltitude` metres of ground, with the XMP tags that it writes: its entry,
    // and the reader that gives its metadata for as long as the photo lives
    class Photo
    {
    public:
        Photo(TestArea &ta, const std::string &make, std::vector<Tag> xmp, double relAltitude = 100.0)
            : reader_(ImageMetadata(Width, Height, cameraExif(make), withHeight(std::move(xmp), relAltitude))),
              scope_(reader_)
        {
            path = ta.getPath("photo.jpg");
            testutils::writeJpeg(path, 32, 24);
            parseEntry(path, ta.getFolder(), entry, false);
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
}

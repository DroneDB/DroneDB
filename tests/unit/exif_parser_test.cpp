/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// ExifParser over the neutral tag model (exif_metadata.h): the lookups return a tag or nullptr, the
// extractors keep their defaults and their quirks, a tag with too few components throws
// std::out_of_range as the library behind the metadata helper does, and the parser keeps what it
// reads alive. The metadata is built by hand, so none of this needs a helper program.

#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "exif.h"
#include "exif_tag_builders.h"
#include "gtest/gtest.h"

namespace
{
    using namespace ddb;
    using exif::ImageMetadata;
    using exif::Tag;

    using namespace ddb::testtags;

    // Metadata with a parser over it
    struct Parsed
    {
        ImageMetadata metadata;
        ExifParser parser;

        Parsed(int width, int height, std::vector<Tag> exif, std::vector<Tag> xmp)
            : metadata(width, height, std::move(exif), std::move(xmp)), parser(metadata)
        {
        }
    };

    TEST(ExifParser, lookupsReturnTheFirstTagOfTheListOrNullptr)
    {
        const ImageMetadata metadata(64, 32, {asciiTag("Exif.Image.Make", "DJI"), asciiTag("Exif.Image.Model", "FC220")},
                                     {xmpText("Xmp.Camera.BandName", "Green")});
        ExifParser parser(metadata);

        ASSERT_NE(parser.findExifKey("Exif.Image.Make"), nullptr);
        EXPECT_EQ(parser.findExifKey("Exif.Image.Make")->toString(), "DJI");
        EXPECT_EQ(parser.findExifKey("Exif.Image.Orientation"), nullptr);
        // The order of the list decides, not the order of the tags
        EXPECT_EQ(parser.findExifKey({"Exif.Image.Model", "Exif.Image.Make"})->toString(), "FC220");
        EXPECT_EQ(parser.findExifKey({"Exif.Image.Orientation", "Exif.Image.Make"})->toString(), "DJI");
        EXPECT_EQ(parser.findExifKey({"Exif.Image.Orientation", "Exif.Image.Software"}), nullptr);

        EXPECT_EQ(parser.findXmpKey("Xmp.Camera.BandName")->toString(), "Green");
        EXPECT_EQ(parser.findXmpKey("Xmp.Camera.Nothing"), nullptr);
        // A key that is not a valid XMP key is not found, it does not throw
        EXPECT_EQ(parser.findXmpKey("not a key"), nullptr);
        EXPECT_EQ(parser.findXmpKey({"", "Xmp.Camera.BandName"})->toString(), "Green");

        EXPECT_TRUE(parser.hasExif());
        EXPECT_TRUE(parser.hasXmp());
        EXPECT_TRUE(parser.hasTags());
    }

    TEST(ExifParser, withoutTagsEveryExtractorGivesItsDefault)
    {
        const ImageMetadata metadata(100, 50, {}, {});
        ExifParser parser(metadata);

        EXPECT_FALSE(parser.hasTags());
        EXPECT_EQ(parser.extractMake(), "unknown");
        EXPECT_EQ(parser.extractModel(), "unknown");
        EXPECT_EQ(parser.extractImageOrientation(), 1);
        EXPECT_EQ(parser.extractCaptureTime(), 0.0);

        GeoLocation geo;
        EXPECT_FALSE(parser.extractGeo(geo));
        CameraOrientation orientation;
        EXPECT_FALSE(parser.extractCameraOrientation(orientation));
        EXPECT_EQ(orientation.pitch, -90);
        FlightSpeed speed;
        EXPECT_FALSE(parser.extractFlightSpeed(speed));
        GpsAccuracy accuracy;
        EXPECT_FALSE(parser.extractGpsAccuracy(accuracy));
        GpsDirection direction;
        EXPECT_FALSE(parser.extractGpsDirection(direction));
    }

    TEST(ExifParser, theImageSizeIsTheOneTheReaderReported)
    {
        const ImageMetadata metadata(4000, 3000, {}, {});
        ExifParser parser(metadata);
        const auto size = parser.extractImageSize();
        EXPECT_EQ(size.width, 4000);
        EXPECT_EQ(size.height, 3000);

        // 0x0 where the format does not say; the panorama defaults take it as it is
        const ImageMetadata unknown(0, 0, {}, {});
        PanoramaInfo info;
        ASSERT_TRUE(ExifParser(unknown).extractPanoramaInfo(info));
        EXPECT_EQ(info.croppedWidth, 0);
        EXPECT_EQ(info.croppedHeight, 0);
        EXPECT_EQ(info.projectionType, "equirectangular");
    }

    TEST(ExifParser, theGpsTagsGiveThePositionWithItsSigns)
    {
        const ImageMetadata metadata(
            8, 8,
            {rationalTag("Exif.GPSInfo.GPSLatitude", {{46, 1}, {30, 1}, {0, 1}}), asciiTag("Exif.GPSInfo.GPSLatitudeRef", "S"),
             rationalTag("Exif.GPSInfo.GPSLongitude", {{11, 1}, {15, 1}, {36, 1}}), asciiTag("Exif.GPSInfo.GPSLongitudeRef", "w"),
             rationalTag("Exif.GPSInfo.GPSAltitude", {{100, 2}}), shortTag("Exif.GPSInfo.GPSAltitudeRef", 1)},
            {});
        GeoLocation geo;
        ASSERT_TRUE(ExifParser(metadata).extractGeo(geo));
        EXPECT_DOUBLE_EQ(geo.latitude, -46.5);
        EXPECT_DOUBLE_EQ(geo.longitude, -(11.0 + 15.0 / 60.0 + 36.0 / 3600.0));
        EXPECT_DOUBLE_EQ(geo.altitude, -50.0);
    }

    TEST(ExifParser, theDjiXmpTagsRefineTheExifPositionOrStandAlone)
    {
        const std::vector<Tag> gps = {rationalTag("Exif.GPSInfo.GPSLatitude", {{46, 1}, {0, 1}, {0, 1}}),
                                      rationalTag("Exif.GPSInfo.GPSLongitude", {{11, 1}, {0, 1}, {0, 1}}),
                                      rationalTag("Exif.GPSInfo.GPSAltitude", {{10, 1}})};
        const std::vector<Tag> dji = {xmpNumber("Xmp.drone-dji.Latitude", 46.25), xmpNumber("Xmp.drone-dji.Longitude", 11.5),
                                      xmpNumber("Xmp.drone-dji.AbsoluteAltitude", 321.5)};

        GeoLocation refined;
        ASSERT_TRUE(Parsed(8, 8, gps, dji).parser.extractGeo(refined));
        EXPECT_DOUBLE_EQ(refined.latitude, 46.25);
        EXPECT_DOUBLE_EQ(refined.longitude, 11.5);
        EXPECT_DOUBLE_EQ(refined.altitude, 321.5);

        // Some models write XMP only
        GeoLocation alone;
        ASSERT_TRUE(Parsed(8, 8, {}, dji).parser.extractGeo(alone));
        EXPECT_DOUBLE_EQ(alone.latitude, 46.25);
        EXPECT_DOUBLE_EQ(alone.altitude, 321.5);

        // A latitude without a longitude is no position
        GeoLocation none;
        EXPECT_FALSE(Parsed(8, 8, {gps[0]}, {}).parser.extractGeo(none));
    }

    TEST(ExifParser, aVideoPositionIsParsedFromItsXmpText)
    {
        const ImageMetadata metadata(0, 0, {}, {xmpText("Xmp.video.GPSCoordinates", "+46.839139-91.999828+25.700")});
        GeoLocation geo;
        ASSERT_TRUE(ExifParser(metadata).extractGeo(geo));
        EXPECT_DOUBLE_EQ(geo.latitude, 46.839139);
        EXPECT_DOUBLE_EQ(geo.longitude, -91.999828);
        EXPECT_DOUBLE_EQ(geo.altitude, 25.7);
    }

    // A latitude of two numbers: the third component does not exist, as for the library behind the helper
    TEST(ExifParser, aCoordinateWithTooFewComponentsThrowsOutOfRange)
    {
        const ImageMetadata metadata(8, 8,
                                     {shortRationalTag("Exif.GPSInfo.GPSLatitude", {{46, 1}, {30, 1}}),
                                      rationalTag("Exif.GPSInfo.GPSLongitude", {{11, 1}, {15, 1}, {0, 1}})},
                                     {});
        GeoLocation geo;
        EXPECT_THROW(ExifParser(metadata).extractGeo(geo), std::out_of_range);
    }

    TEST(ExifParser, theCaptureTimePrefersTheGpsStampThenTheDateTime)
    {
        // GPS date and time stamp (UTC) win over the local date and time
        const ImageMetadata withStamp(
            8, 8,
            {asciiTag("Exif.GPSInfo.GPSDateStamp", "2024:05:01"),
             rationalTag("Exif.GPSInfo.GPSTimeStamp", {{10, 1}, {20, 1}, {30, 1}}),
             asciiTag("Exif.Photo.DateTimeOriginal", "2020:01:01 00:00:00")},
            {});
        EXPECT_EQ(ExifParser(withStamp).extractCaptureTime(), 1714558830000.0);

        // The date and time with an offset
        const ImageMetadata withOffset(8, 8,
                                       {asciiTag("Exif.Photo.DateTimeOriginal", "2023:03:02 06:05:06"),
                                        asciiTag("Exif.Photo.OffsetTimeOriginal", "+02:00")},
                                       {});
        EXPECT_EQ(ExifParser(withOffset).extractCaptureTime(), 1677729906000.0);

        // Without position or offset the date and time is taken as UTC
        const ImageMetadata naive(8, 8, {asciiTag("Exif.Image.DateTime", "2023:03:02 04:05:06")}, {});
        EXPECT_EQ(ExifParser(naive).extractCaptureTime(), 1677729906000.0);
    }

    TEST(ExifParser, theSenseFlyCameraOrientationIsCorrected)
    {
        const std::vector<Tag> xmp = {xmpNumber("Xmp.Camera.Pitch", 0.0), xmpNumber("Xmp.Camera.Yaw", 45.0),
                                      xmpNumber("Xmp.Camera.Roll", 5.0)};
        CameraOrientation plain;
        ASSERT_TRUE(Parsed(8, 8, {asciiTag("Exif.Image.Make", "DJI")}, xmp).parser.extractCameraOrientation(plain));
        EXPECT_DOUBLE_EQ(plain.pitch, 0.0);
        EXPECT_DOUBLE_EQ(plain.roll, 5.0);

        CameraOrientation senseFly;
        ASSERT_TRUE(Parsed(8, 8, {asciiTag("Exif.Image.Make", "senseFly")}, xmp).parser.extractCameraOrientation(senseFly));
        EXPECT_DOUBLE_EQ(senseFly.pitch, -90.0);
        EXPECT_DOUBLE_EQ(senseFly.yaw, 45.0);
        EXPECT_DOUBLE_EQ(senseFly.roll, -5.0);
    }

    TEST(ExifParser, theGpsSpeedIsConvertedFromItsUnit)
    {
        FlightSpeed kmh;
        ASSERT_TRUE(Parsed(8, 8, {rationalTag("Exif.GPSInfo.GPSSpeed", {{36, 1}})}, {}).parser.extractFlightSpeed(kmh));
        EXPECT_DOUBLE_EQ(kmh.x, 10.0);

        FlightSpeed knots;
        ASSERT_TRUE(Parsed(8, 8,
                           {rationalTag("Exif.GPSInfo.GPSSpeed", {{1944, 1000}}), asciiTag("Exif.GPSInfo.GPSSpeedRef", "N")},
                           {})
                        .parser.extractFlightSpeed(knots));
        EXPECT_NEAR(knots.x, 1.0, 1e-9);
    }

    // The parser built from a shared pointer keeps the metadata, so a parser can leave the scope
    // of the code that read the file; the fingerprint context depends on it
    TEST(ExifParser, aParserThatOwnsItsMetadataOutlivesTheCodeThatMadeIt)
    {
        std::unique_ptr<ExifParser> parser;
        {
            auto metadata = std::make_shared<const ImageMetadata>(
                320, 200, std::vector<Tag>{asciiTag("Exif.Image.Make", "Parrot")}, std::vector<Tag>{});
            parser = std::make_unique<ExifParser>(metadata);
        }
        EXPECT_EQ(parser->extractMake(), "Parrot");
        EXPECT_EQ(parser->extractImageSize().width, 320);

        // Moving the context that holds the parser does not move the metadata
        FingerprintContext first;
        first.parser = std::move(parser);
        FingerprintContext second = std::move(first);
        ASSERT_NE(second.parser, nullptr);
        EXPECT_EQ(second.parser->extractMake(), "Parrot");
    }

    // ------------------------------------------------------------------ camera orientation

    // The orientation that the XMP tags of an image of `make` give
    struct Oriented
    {
        bool read;
        CameraOrientation orientation;
    };

    Oriented orientationOf(const std::string &make, const std::vector<Tag> &xmp)
    {
        Oriented result{false, {}};
        result.read = Parsed(8, 8, {asciiTag("Exif.Image.Make", make)}, xmp).parser.extractCameraOrientation(result.orientation);
        return result;
    }

    std::vector<Tag> cameraTags(double pitch, double yaw, double roll)
    {
        return {xmpNumber("Xmp.Camera.Pitch", pitch), xmpNumber("Xmp.Camera.Yaw", yaw),
                xmpNumber("Xmp.Camera.Roll", roll)};
    }

    TEST(ExifParser, theAnglesOfADroneAreTheOnesOfItsGimbal)
    {
        const auto dji = orientationOf("DJI", {xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -45.5),
                                               xmpNumber("Xmp.drone-dji.GimbalYawDegree", 120.0),
                                               xmpNumber("Xmp.drone-dji.GimbalRollDegree", 180.0)});
        ASSERT_TRUE(dji.read);
        EXPECT_DOUBLE_EQ(dji.orientation.pitch, -45.5);
        EXPECT_DOUBLE_EQ(dji.orientation.yaw, 120.0);
        EXPECT_DOUBLE_EQ(dji.orientation.roll, 180.0);
        EXPECT_EQ(dji.orientation.rollAxis, RollAxis::Optical);

        // The gimbal tags win over Xmp.Camera.* of the same image, whatever the make
        auto both = cameraTags(10.0, 20.0, 5.0);
        both.push_back(xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -80.0));
        both.push_back(xmpNumber("Xmp.drone-dji.GimbalRollDegree", 1.5));
        const auto mixed = orientationOf("Parrot", both);
        ASSERT_TRUE(mixed.read);
        EXPECT_DOUBLE_EQ(mixed.orientation.pitch, -80.0);
        EXPECT_DOUBLE_EQ(mixed.orientation.roll, 1.5);
        EXPECT_EQ(mixed.orientation.rollAxis, RollAxis::Optical);
        // The yaw is the one of Xmp.Camera.Yaw
        EXPECT_DOUBLE_EQ(mixed.orientation.yaw, 20.0);
    }

    TEST(ExifParser, theCameraTagsAreTheBodyAnglesOfEveryMakeButDjiAndHasselblad)
    {
        // The pitch of a camera that looks down is 0, and a roll to the left is positive: the orientation has
        // -90 and the opposite roll, and it says so
        for (const char *make : {"Parrot", "Sentera", "SONY", "Canon", "senseFly", "unknown"})
        {
            const auto result = orientationOf(make, cameraTags(28.5, 45.0, 6.0));
            ASSERT_TRUE(result.read) << make;
            EXPECT_DOUBLE_EQ(result.orientation.pitch, -61.5) << make;
            EXPECT_DOUBLE_EQ(result.orientation.yaw, 45.0) << make;
            EXPECT_DOUBLE_EQ(result.orientation.roll, -6.0) << make;
            EXPECT_EQ(result.orientation.rollAxis, RollAxis::Forward) << make;
        }

        // Anafi Thermal writes the pitch of its camera as 90.0485 where its own tag has 0.0485: it looks at the
        // horizon, and the pitch of a gimbal is what its own tag says
        const auto anafi = orientationOf("Parrot", {xmpNumber("Xmp.Camera.Pitch", 90.0485), xmpNumber("Xmp.Camera.Yaw", 12.0),
                                                    xmpNumber("Xmp.Camera.Roll", 0.0),
                                                    xmpNumber("Xmp.drone-parrot.CameraPitchDegree", 0.0485)});
        ASSERT_TRUE(anafi.read);
        EXPECT_NEAR(anafi.orientation.pitch, 0.0485, 1e-3);
        // A roll of 0 is not -0
        EXPECT_FALSE(std::signbit(anafi.orientation.roll));

        // The cameras of DJI and Hasselblad write the gimbal angles there, whatever the case or the spaces
        for (const char *make : {"DJI", "dji", " Hasselblad ", "HASSELBLAD"})
        {
            const auto result = orientationOf(make, cameraTags(-60.0, 45.0, 6.0));
            ASSERT_TRUE(result.read) << make;
            EXPECT_DOUBLE_EQ(result.orientation.pitch, -60.0) << make;
            EXPECT_DOUBLE_EQ(result.orientation.roll, 6.0) << make;
            EXPECT_EQ(result.orientation.rollAxis, RollAxis::Optical) << make;
        }
    }

    TEST(ExifParser, thePitchOfTheGimbalIsUsedWheneverTheImageHasIt)
    {
        // No roll of the gimbal: the roll is the one of the camera tags, with their sign, and the pitch is still the
        // one of the gimbal, so the roll is about the optical axis
        auto tags = cameraTags(30.0, 10.0, 4.0);
        tags.push_back(xmpNumber("Xmp.drone-dji.GimbalPitchDegree", -70.0));
        const auto other = orientationOf("Parrot", tags);
        ASSERT_TRUE(other.read);
        EXPECT_DOUBLE_EQ(other.orientation.pitch, -70.0);
        EXPECT_DOUBLE_EQ(other.orientation.roll, -4.0);
        EXPECT_EQ(other.orientation.rollAxis, RollAxis::Optical);

        const auto dji = orientationOf("DJI", tags);
        ASSERT_TRUE(dji.read);
        EXPECT_DOUBLE_EQ(dji.orientation.pitch, -70.0);
        EXPECT_DOUBLE_EQ(dji.orientation.roll, 4.0);
        EXPECT_EQ(dji.orientation.rollAxis, RollAxis::Optical);
    }

    TEST(ExifParser, theRollComesFromTheSourceOfThePitchWhenItHasOne)
    {
        // A roll of the gimbal without its pitch: the camera tags have both
        auto tags = cameraTags(30.0, 10.0, 4.0);
        tags.push_back(xmpNumber("Xmp.drone-dji.GimbalRollDegree", 1.5));
        const auto both = orientationOf("Parrot", tags);
        ASSERT_TRUE(both.read);
        EXPECT_DOUBLE_EQ(both.orientation.pitch, -60.0);
        EXPECT_DOUBLE_EQ(both.orientation.roll, -4.0);
        EXPECT_EQ(both.orientation.rollAxis, RollAxis::Forward);

        // The camera tags have no roll: the one of the gimbal, with no change
        const auto onlyGimbal = orientationOf("Parrot", {xmpNumber("Xmp.Camera.Pitch", 30.0), xmpNumber("Xmp.Camera.Yaw", 10.0),
                                                         xmpNumber("Xmp.drone-dji.GimbalRollDegree", 1.5)});
        ASSERT_TRUE(onlyGimbal.read);
        EXPECT_DOUBLE_EQ(onlyGimbal.orientation.pitch, -60.0);
        EXPECT_DOUBLE_EQ(onlyGimbal.orientation.roll, 1.5);
        EXPECT_EQ(onlyGimbal.orientation.rollAxis, RollAxis::Forward);
    }

    TEST(ExifParser, anOrientationWithoutAnAngleIsAGuess)
    {
        const auto result = orientationOf("DJI", {xmpNumber("Xmp.Camera.Pitch", 0.0), xmpNumber("Xmp.Camera.Yaw", 45.0)});
        EXPECT_FALSE(result.read);
        EXPECT_DOUBLE_EQ(result.orientation.pitch, -90.0);
        EXPECT_EQ(result.orientation.rollAxis, RollAxis::Optical);
    }

    // ------------------------------------------------------------------ capture time

    constexpr double OneSecond = 1000.0;

    std::vector<Tag> exifTime(const std::string &dateTime)
    {
        return {asciiTag("Exif.Photo.DateTimeOriginal", dateTime)};
    }

    // The position of a place in Poland (UTC+2 in the summer), for the zone of the position
    std::vector<Tag> polandGps()
    {
        return {rationalTag("Exif.GPSInfo.GPSLatitude", {{50, 1}, {58, 1}, {30, 1}}),
                asciiTag("Exif.GPSInfo.GPSLatitudeRef", "N"),
                rationalTag("Exif.GPSInfo.GPSLongitude", {{21, 1}, {25, 1}, {30, 1}}),
                asciiTag("Exif.GPSInfo.GPSLongitudeRef", "E")};
    }

    std::vector<Tag> concat(std::vector<Tag> a, const std::vector<Tag> &b)
    {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    }

    // The capture time of tags that are all there is to the image
    double captureTimeOf(std::vector<Tag> exif, std::vector<Tag> xmp = {})
    {
        return Parsed(8, 8, std::move(exif), std::move(xmp)).parser.extractCaptureTime();
    }

    TEST(ExifParser, aGpsDateStampWithoutSeparatorsIsRead)
    {
        const std::vector<Tag> time = {rationalTag("Exif.GPSInfo.GPSTimeStamp", {{10, 1}, {20, 1}, {30, 1}})};
        for (const char *stamp : {"2021:03:19", "20210319"})
        {
            const ImageMetadata metadata(8, 8, concat(time, {asciiTag("Exif.GPSInfo.GPSDateStamp", stamp)}), {});
            EXPECT_EQ(ExifParser(metadata).extractCaptureTime(), 1616149230000.0) << stamp;
        }
        // Not a date: the next source
        const ImageMetadata invalid(8, 8, concat(time, concat({asciiTag("Exif.GPSInfo.GPSDateStamp", "2021-03")},
                                                              exifTime("2023:03:02 04:05:06"))), {});
        EXPECT_EQ(ExifParser(invalid).extractCaptureTime(), 1677729906000.0);
    }

    TEST(ExifParser, aGpsTimeStampWithTooFewNumbersIsNotATime)
    {
        const std::vector<Tag> date = concat(exifTime("2023:03:02 04:05:06"), {asciiTag("Exif.GPSInfo.GPSDateStamp", "2023:03:02")});
        const char *key = "Exif.GPSInfo.GPSTimeStamp";
        // The next source is the EXIF time, in UTC as there is no position
        for (const Tag &stamp : {shortRationalTag(key, {}), shortRationalTag(key, {{10, 1}}),
                                 shortRationalTag(key, {{10, 1}, {20, 1}}), asciiTag(key, "10:20:30")})
        {
            double time = 0.0;
            EXPECT_NO_THROW(time = captureTimeOf(concat(date, {stamp}))) << stamp.toString();
            EXPECT_EQ(time, 1677729906000.0) << stamp.toString();
        }
    }

    TEST(ExifParser, theUtcTimeOfTheExposureIsReadInTheFormsOfAnXmpDate)
    {
        const struct { const char *text; double time; } forms[] = {
            {"2023-01-10T19:47:38", 1673380058000.0},
            {"2023-01-10 19:47:38", 1673380058000.0},
            {"2023-01-10 19:47:38.113748", 1673380058113.0},
            {"2023-01-10T19:47:38Z", 1673380058000.0},
            {"2023-01-10T19:47:38.5Z", 1673380058500.0},
            {"2023-01-10 19:47:38.007Z", 1673380058007.0},
            {"2023-01-10T20:47:38.25+01:00", 1673380058250.0},
            {"2023-01-10T19:47:38.", 1673380058000.0},
        };
        for (const auto &form : forms)
            EXPECT_EQ(captureTimeOf(exifTime("2022:03:02 04:05:06"), {xmpText("Xmp.drone-dji.UTCAtExposure", form.text)}),
                      form.time)
                << form.text;
    }

    TEST(ExifParser, theUtcTimeOfTheExposureIsTheCaptureTimeOfADjiCamera)
    {
        // The exposure of a P1 or a Matrice 4D, in UTC with a fraction of a second, comes before the EXIF time
        const ImageMetadata metadata(
            8, 8, concat(exifTime("2023:01:10 13:47:20"), {asciiTag("Exif.Image.Make", "DJI")}),
            {xmpText("Xmp.drone-dji.UTCAtExposure", "2023-01-10T19:47:38.113748")});
        EXPECT_EQ(ExifParser(metadata).extractCaptureTime(), 1673380058113.0);

        // The GPS time is before it
        const ImageMetadata withGps(
            8, 8,
            concat(exifTime("2023:01:10 13:47:20"),
                   {asciiTag("Exif.GPSInfo.GPSDateStamp", "2023:01:10"),
                    rationalTag("Exif.GPSInfo.GPSTimeStamp", {{19, 1}, {47, 1}, {30, 1}})}),
            {xmpText("Xmp.drone-dji.UTCAtExposure", "2023-01-10T19:47:38.113748")});
        EXPECT_EQ(ExifParser(withGps).extractCaptureTime(), 1673380050000.0);

        // An empty value, or text that is not a time, or a camera with no clock: the next source (here the
        // EXIF time in UTC, as there is no position)
        for (const char *value : {"", "exposure", "1970-01-01T00:00:00.000000"})
        {
            const ImageMetadata empty(8, 8, exifTime("2023:03:02 04:05:06"), {xmpText("Xmp.drone-dji.UTCAtExposure", value)});
            EXPECT_EQ(ExifParser(empty).extractCaptureTime(), 1677729906000.0) << value;
        }
    }

    TEST(ExifParser, theZoneOfTheCreateDateIsUsedWhenItIsTheTimeOfTheExif)
    {
        // The EXIF time is local time: the zone of CreateDate says which. It is 10:37:30 at -08:00
        const auto zoned = [](const std::string &exifLocal, const std::string &created, const std::vector<Tag> &more = {})
        {
            const ImageMetadata metadata(8, 8, concat(exifTime(exifLocal), more), {xmpText("Xmp.xmp.CreateDate", created)});
            return ExifParser(metadata).extractCaptureTime();
        };
        EXPECT_EQ(zoned("2026:05:25 10:37:30", "2026-05-25T10:37:30-08:00"), 1779734250000.0);
        // Two seconds apart still is the same time, three seconds is not: the EXIF time is then UTC (no position)
        EXPECT_EQ(zoned("2026:05:25 10:37:32", "2026-05-25T10:37:30-08:00"), 1779734252000.0);
        EXPECT_EQ(zoned("2026:05:25 10:37:28", "2026-05-25T10:37:30-08:00"), 1779734248000.0);
        EXPECT_EQ(zoned("2026:05:25 10:37:33", "2026-05-25T10:37:30-08:00"), 1779705453000.0);
        EXPECT_EQ(zoned("2026:05:25 10:37:27", "2026-05-25T10:37:30-08:00"), 1779705447000.0);
        // The fraction of the second is not compared, and the sub-second of the EXIF is kept
        EXPECT_EQ(zoned("2026:05:25 10:37:30", "2026-05-25T10:37:30.9+02:00", {asciiNumberTag("Exif.Photo.SubSecTimeOriginal", "25")}),
                  1779705450250.0 - 2 * 3600 * OneSecond);
        // No zone: the EXIF time is not moved; "Z" is UTC, which is no move either
        EXPECT_EQ(zoned("2026:05:25 10:37:30", "2026-05-25T10:37:30"), 1779705450000.0);
        EXPECT_EQ(zoned("2026:05:25 10:37:30", "2026-05-25T10:37:30Z"), 1779705450000.0);
        // A CreateDate that has no time of day
        EXPECT_EQ(zoned("2026:05:25 10:37:30", "2026-05-25"), 1779705450000.0);
        // The offset of the EXIF is before it
        EXPECT_EQ(zoned("2026:05:25 10:37:30", "2026-05-25T10:37:30-08:00", {asciiTag("Exif.Photo.OffsetTimeOriginal", "+02:00")}),
                  1779705450000.0 - 2 * 3600 * OneSecond);
    }

    TEST(ExifParser, theTimeOfAMakeThatWritesUtcIsNotMovedByThePosition)
    {
        // A place in Poland: the EXIF time of other makes is local time there, UTC+2
        const std::vector<Tag> place = concat(polandGps(), exifTime("2018:08:22 12:08:24"));
        const auto timeOf = [&](const std::string &make)
        {
            const ImageMetadata metadata(8, 8, concat(place, {asciiTag("Exif.Image.Make", make)}), {});
            return ExifParser(metadata).extractCaptureTime();
        };
        EXPECT_EQ(timeOf("MicaSense"), 1534939704000.0);
        EXPECT_EQ(timeOf(" micasense "), 1534939704000.0);
        EXPECT_EQ(timeOf("Parrot"), 1534939704000.0 - 2 * 3600 * OneSecond);
        EXPECT_EQ(timeOf("DJI"), 1534939704000.0 - 2 * 3600 * OneSecond);
        // The offset of the EXIF is before it
        const ImageMetadata offset(8, 8, concat(place, {asciiTag("Exif.Image.Make", "MicaSense"), asciiTag("Exif.Photo.OffsetTimeOriginal", "+01:00")}), {});
        EXPECT_EQ(ExifParser(offset).extractCaptureTime(), 1534939704000.0 - 3600 * OneSecond);
    }

    TEST(ExifParser, aDateOfTheEpochIsNotACaptureDate)
    {
        // A camera with no clock: the next source is used, and without one there is no time
        EXPECT_EQ(captureTimeOf(exifTime("1970:01:01 00:00:00"), {}), 0.0);
        EXPECT_EQ(captureTimeOf(exifTime("1969:12:31 23:00:00"), {}), 0.0);
        // The date of the day counts, not the instant: noon of 1970-01-01 at +02:00 is a time after the epoch
        EXPECT_EQ(captureTimeOf(concat(exifTime("1970:01:01 12:00:00"), {asciiTag("Exif.Photo.OffsetTimeOriginal", "+02:00")}), {}),
                  0.0);
        // The same with a position, whose zone would make the time of 00:00:00 negative
        EXPECT_EQ(captureTimeOf(concat(polandGps(), exifTime("1970:01:01 00:00:00")), {}), 0.0);

        // The next EXIF date and time is tried, by the offset step, by the zone of the position and by UTC
        const std::vector<Tag> two = {asciiTag("Exif.Photo.DateTimeOriginal", "1970:01:01 00:00:00"),
                                      asciiTag("Exif.Photo.DateTimeDigitized", "2023:03:02 04:05:06")};
        EXPECT_EQ(captureTimeOf(two, {}), 1677729906000.0);
        EXPECT_EQ(captureTimeOf(concat(polandGps(), two), {}), 1677729906000.0 - 3600 * OneSecond);
        EXPECT_EQ(captureTimeOf(concat(two, {asciiTag("Exif.Photo.OffsetTimeDigitized", "+01:00")}), {}),
                  1677729906000.0 - 3600 * OneSecond);

        // The GPS stamp, the exposure and the CreateDate of such a camera are not times either
        const std::vector<Tag> gps = {asciiTag("Exif.GPSInfo.GPSDateStamp", "1970:01:01"),
                                      rationalTag("Exif.GPSInfo.GPSTimeStamp", {{10, 1}, {0, 1}, {0, 1}})};
        EXPECT_EQ(captureTimeOf(concat(gps, exifTime("2023:03:02 04:05:06")), {}),
                  1677729906000.0);
        EXPECT_EQ(captureTimeOf(exifTime("2023:03:02 04:05:06"), {xmpText("Xmp.drone-dji.UTCAtExposure", "1970-01-01T10:00:00")}),
                  1677729906000.0);
        EXPECT_EQ(captureTimeOf(exifTime("1970:01:01 00:00:00"), {xmpText("Xmp.xmp.CreateDate", "1970-01-01T00:00:00+02:00")}),
                  0.0);
        // The day after the epoch is a date
        EXPECT_EQ(captureTimeOf(exifTime("1970:01:02 00:00:00"), {}), 86400000.0);
    }

    // ------------------------------------------------------------------ band

    TEST(ExifParser, theBandOfASingleBandImageIsItsNameAndItsCentralWavelength)
    {
        const auto band = Parsed(8, 8, {}, {xmpText("Xmp.Camera.BandName", "  Red edge \n"),
                                             xmpText("Xmp.Camera.CentralWavelength", "717")})
                              .parser.extractBand();
        ASSERT_TRUE(band.name.has_value());
        EXPECT_EQ(*band.name, "Red edge");
        ASSERT_TRUE(band.centralWavelength.has_value());
        EXPECT_DOUBLE_EQ(*band.centralWavelength, 717.0);

        // A sequence of one item (the cameras that write one) is a band, a number can have a fraction
        const auto sequence = Parsed(8, 8, {}, {xmpSequence("Xmp.Camera.BandName", {"NIR"}),
                                                xmpSequence("Xmp.Camera.CentralWavelength", {"842.5"})})
                                  .parser.extractBand();
        ASSERT_TRUE(sequence.name && sequence.centralWavelength);
        EXPECT_EQ(*sequence.name, "NIR");
        EXPECT_DOUBLE_EQ(*sequence.centralWavelength, 842.5);
    }

    TEST(ExifParser, theBandNeedsOnlyWhatTheCameraWrote)
    {
        const auto onlyName = Parsed(8, 8, {}, {xmpText("Xmp.Camera.BandName", "Green")}).parser.extractBand();
        EXPECT_EQ(onlyName.name, std::optional<std::string>("Green"));
        EXPECT_FALSE(onlyName.centralWavelength.has_value());

        // A wavelength that is not a number, or not positive, is none; a name of spaces is none
        for (const char *wavelength : {"green", "", "0", "-550", "nan"})
        {
            const auto band = Parsed(8, 8, {}, {xmpText("Xmp.Camera.BandName", "Green"),
                                                xmpText("Xmp.Camera.CentralWavelength", wavelength)})
                                  .parser.extractBand();
            EXPECT_FALSE(band.centralWavelength.has_value()) << wavelength;
            EXPECT_TRUE(band.name.has_value()) << wavelength;
        }
        const auto blank = Parsed(8, 8, {}, {xmpText("Xmp.Camera.BandName", "   ")}).parser.extractBand();
        EXPECT_FALSE(blank.name.has_value());
        EXPECT_FALSE(Parsed(8, 8, {}, {}).parser.extractBand().name.has_value());
    }

    TEST(ExifParser, anImageThatNamesSeveralBandsHasNoBand)
    {
        const auto merged = Parsed(8, 8, {}, {xmpSequence("Xmp.Camera.BandName", {"Red", "Green", "Blue"}),
                                              xmpSequence("Xmp.Camera.CentralWavelength", {"668", "560", "475"})})
                                .parser.extractBand();
        EXPECT_FALSE(merged.name.has_value());
        EXPECT_FALSE(merged.centralWavelength.has_value());

        // The same names as one text
        for (const char *names : {"Red,Green,Blue", "Red, Green, Blue", " Red ,NIR "})
        {
            const auto text = Parsed(8, 8, {}, {xmpText("Xmp.Camera.BandName", names),
                                                xmpText("Xmp.Camera.CentralWavelength", "668,560,475")})
                                  .parser.extractBand();
            EXPECT_FALSE(text.name.has_value()) << names;
            EXPECT_FALSE(text.centralWavelength.has_value()) << names;
        }

        // Several wavelengths are none of a band
        const auto wavelengths = Parsed(8, 8, {}, {xmpText("Xmp.Camera.BandName", "Red"),
                                                   xmpText("Xmp.Camera.CentralWavelength", "668,560,475")})
                                     .parser.extractBand();
        EXPECT_EQ(wavelengths.name, std::optional<std::string>("Red"));
        EXPECT_FALSE(wavelengths.centralWavelength.has_value());
    }
}

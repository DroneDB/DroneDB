/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "dji_telemetry.h"
#include "djmd_builder.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "mathutil.h"
#include "test.h"
#include "testarea.h"
#include "user_open_child.h"
#include "utils.h"

namespace
{
    using namespace ddb;
    using namespace testutils::djmd;

    // ---------------------------------------------------------- djmd samples

    TEST(djiTelemetry, readsTheDescriptionOfTheClip)
    {
        const Message header = Message().text(1, "dvtm_wm265t.proto").text(10, "DJI M3T");
        const std::string first = Message().message(1, Message().message(1, header)).bytes;

        const DjmdClipMeta meta = readDjmdClipMeta(first);
        EXPECT_EQ(meta.protocol, "dvtm_wm265t.proto");
        EXPECT_EQ(meta.model, "DJI M3T");

        EXPECT_EQ(readDjmdClipMeta(first.substr(0, first.size() - 3)).protocol, "");
        EXPECT_EQ(readDjmdClipMeta(sample({drone(Gps())})).protocol, "");
    }

    TEST(djiTelemetry, readsTheDroneAndTheGimbal)
    {
        const DecodedTelemetry decoded =
            decodeDjmdSample(sample({drone(Gps()), gimbal()}), "dvtm_wm265t.proto", 1.5);

        ASSERT_EQ(decoded.status, TelemetryStatus::Fix);
        const TelemetrySample &s = decoded.sample;
        EXPECT_DOUBLE_EQ(s.t, 1.5);
        EXPECT_NEAR(s.lat, 55.413910, 1e-9);
        EXPECT_NEAR(s.lon, 25.385668, 1e-9);
        EXPECT_DOUBLE_EQ(s.absAlt.value(), 294.126);
        EXPECT_NEAR(s.relAlt.value(), 100.41, 0.001);
        EXPECT_EQ(s.altitudeKind.value(), AltitudeKind::Absolute);
        EXPECT_DOUBLE_EQ(s.drone.pitch.value(), -2.7);
        EXPECT_DOUBLE_EQ(s.drone.roll.value(), 5.1);
        EXPECT_DOUBLE_EQ(s.drone.yaw.value(), -90.4);
        EXPECT_DOUBLE_EQ(s.gimbal.pitch.value(), -29.3);
        EXPECT_DOUBLE_EQ(s.gimbal.roll.value(), 0.0);
        EXPECT_DOUBLE_EQ(s.gimbal.yaw.value(), -90.0);
        EXPECT_FALSE(s.focal35 || s.zoom);
    }

    TEST(djiTelemetry, givesTheGimbalYawOfTheCheckedProductsOnly)
    {
        const std::pair<const char *, bool> protocols[] = {
            {"dvtm_wm265t.proto", true},  {"dvtm_wm265e.proto", true},
            {"dvtm_wa345t.proto", true},  {"dvtm_wa345e.proto", true},
            {"dvtm_wm260.proto", false},  {"dvtm_Mini4_Pro.proto", false},
            {"dvtm_wm265m.proto", false}, {"", false}};

        for (const auto &[protocol, hasYaw] : protocols)
        {
            SCOPED_TRACE(protocol);
            const auto s = decodeDjmdSample(sample({drone(Gps()), gimbal()}), protocol, 0).sample;
            EXPECT_EQ(s.gimbal.yaw.has_value(), hasYaw);
            EXPECT_TRUE(s.gimbal.pitch && s.gimbal.roll);
        }

        // A device with no declared type is not the gimbal
        const auto s =
            decodeDjmdSample(sample({drone(Gps()), gimbal(0)}), "dvtm_wm265t.proto", 0).sample;
        EXPECT_FALSE(s.gimbal.pitch || s.gimbal.roll || s.gimbal.yaw);
    }

    TEST(djiTelemetry, findsTheUnitOfAPosition)
    {
        struct Case
        {
            const char *protocol;
            double lat, lon;
            int unit;
            double expectedLat, expectedLon;
        };
        const Case cases[] = {
            {"dvtm_x.proto", 1.0, 2.0, 1, 1.0, 2.0},                       // states degrees
            {"dvtm_x.proto", 1.0, 2.0, 0, rad2deg(1.0), rad2deg(2.0)},     // radians
            {"dvtm_x.proto", 29.0377, -80.8951, 0, 29.0377, -80.8951},     // cannot be radians
            {"dvtm_x.proto", 1.3, 103.8, 0, 1.3, 103.8},                   // tested together
            {"dvtm_x.proto", 45.0, 1.0, 0, 45.0, 1.0},
            {"dvtm_NEO2.proto", 1.0, 2.0, 0, 1.0, 2.0},
            {"dvtm_Mavic4.proto", 1.0, 2.0, 0, 1.0, 2.0},
            {"dvtm_Mini5Pro.proto", 1.0, 2.0, 0, 1.0, 2.0},
            {"dvtm_Lito_X1.proto", 1.0, 2.0, 0, 1.0, 2.0},
            {"dvtm_NEO.proto", 1.0, 2.0, 0, rad2deg(1.0), rad2deg(2.0)}};

        for (const Case &c : cases)
        {
            SCOPED_TRACE(std::string(c.protocol) + " " + std::to_string(c.lat));
            Gps gps;
            gps.lat = c.lat;
            gps.lon = c.lon;
            gps.unit = c.unit;
            const auto decoded = decodeDjmdSample(sample({drone(gps)}), c.protocol, 0);
            ASSERT_EQ(decoded.status, TelemetryStatus::Fix);
            EXPECT_NEAR(decoded.sample.lat, c.expectedLat, 1e-9);
            EXPECT_NEAR(decoded.sample.lon, c.expectedLon, 1e-9);
        }
    }

    TEST(djiTelemetry, tellsASampleWithNoPositionFromADamagedOne)
    {
        Gps invalid;
        invalid.status = 1;
        Gps zero;
        zero.lat = zero.lon = 0.0;
        Gps outOfRange;
        outOfRange.lat = 95.0;
        outOfRange.lon = 10.0;
        outOfRange.unit = 1;
        // A position of a device that does not declare to be a drone is not used while the
        // drone has its own
        const Message other = device(0).message(2, Gps().build());

        const std::pair<const char *, std::string> noPosition[] = {
            {"status invalid", sample({drone(invalid), other})},
            {"zero", sample({drone(zero)})},
            {"latitude out of range", sample({drone(outOfRange)})},
            {"no drone device", sample({gimbal()})},
            {"a drone device with no position", sample({device(2).message(3, attitude(1, 2, 3))})},
            {"no frame", Message().message(1, Message()).bytes}};
        for (const auto &[name, bytes] : noPosition)
        {
            SCOPED_TRACE(name);
            const auto decoded = decodeDjmdSample(bytes, "dvtm_wm265t.proto", 2.0);
            EXPECT_EQ(decoded.status, TelemetryStatus::NoPosition);
            EXPECT_DOUBLE_EQ(decoded.sample.t, 2.0);
        }

        const std::string good = sample({drone(Gps())});
        const std::pair<const char *, std::string> damaged[] = {
            {"empty", ""},
            {"truncated", good.substr(0, good.size() - 1)},
            {"a device that is not a message",
             Message().message(3, Message().text(3, "\xff\xff")).bytes},
            {"over the size limit",
             Message().text(4, std::string(kMaxTelemetrySampleBytes, 'x')).bytes}};
        for (const auto &[name, bytes] : damaged)
        {
            SCOPED_TRACE(name);
            EXPECT_EQ(decodeDjmdSample(bytes, "dvtm_wm265t.proto", 0).status,
                      TelemetryStatus::Damaged);
        }
    }

    TEST(djiTelemetry, readsOnlyTheAltitudesThatAreWritten)
    {
        Gps below;
        below.altitude = -11550;
        EXPECT_DOUBLE_EQ(decodeDjmdSample(sample({drone(below)}), "", 0).sample.absAlt.value(),
                         -11.55);

        Gps none;
        none.altitude.reset();
        const auto relative = decodeDjmdSample(sample({drone(none)}), "", 0).sample;
        EXPECT_FALSE(relative.absAlt);
        EXPECT_EQ(relative.altitudeKind.value(), AltitudeKind::AboveTakeoff);
        EXPECT_DOUBLE_EQ(relative.altitude().value(), relative.relAlt.value());

        const auto bare =
            decodeDjmdSample(sample({device(2).message(4, none.build())}), "", 0).sample;
        EXPECT_FALSE(bare.altitude() || bare.altitudeKind || bare.drone.yaw);
    }

    TEST(djiTelemetry, findsThePositionOfADeviceWithNoDeclaredType)
    {
        // The GPS remote of an action camera: degrees, at a device that declares no type. The
        // text field before it is not a message.
        Gps gps;
        gps.lat = 50.890765;
        gps.lon = 6.674394;
        gps.unit = 1;
        gps.altitude = 122745;
        const Message remote = device(0).text(3, "\xff\xff").message(2, gps.build());

        const auto decoded = decodeDjmdSample(sample({remote}), "", 0);
        ASSERT_EQ(decoded.status, TelemetryStatus::Fix);
        EXPECT_DOUBLE_EQ(decoded.sample.lat, 50.890765);
        EXPECT_DOUBLE_EQ(decoded.sample.lon, 6.674394);
        EXPECT_DOUBLE_EQ(decoded.sample.absAlt.value(), 122.745);
        EXPECT_FALSE(decoded.sample.relAlt || decoded.sample.gimbal.pitch);
    }

    // ---------------------------------------------------------- captions

    constexpr std::optional<double> none = std::nullopt;

    TEST(djiCaption, readsEveryFamily)
    {
        struct Case
        {
            const char *name;
            const char *text;
            double lat, lon;
            std::optional<double> absAlt, relAlt;
            std::optional<AltitudeKind> kind;
        };
        const Case cases[] = {
            {"bracket",
             "<font size=\"28\">FrameCnt: 1\n[focal_len: 40.00] [latitude: 55.413910] "
             "[longitude: 25.385668] [rel_alt: 100.411 abs_alt: 294.126] </font>",
             55.413910, 25.385668, 294.126, 100.411, AltitudeKind::Absolute},
            {"bracket, height only", "[latitude: 10] [longitude: -20] [rel_alt: -2.400]", 10, -20,
             none, -2.4, AltitudeKind::AboveTakeoff},
            {"Air 2", "[latitude: 45.499378] [longitude: 9.040886] [altitude: 7.600000]", 45.499378,
             9.040886, 7.6, none, AltitudeKind::Unknown},
            {"Mavic 2", "[latitude : 31.452012] [longtitude : 74.398751] [altitude: 213.98]",
             31.452012, 74.398751, 213.98, none, AltitudeKind::Unknown},
            {"no altitude", "[latitude : -35.080155] [longtitude : -60.286702]", -35.080155,
             -60.286702, none, none, std::nullopt},
            {"P4 Pro, satellites",
             "F/3.2, SS 160, GPS (8.2090, 47.4692, 18), D 49.21m, H 45.60m, H.S 0.00m/s", 47.4692,
             8.2090, none, 45.6, AltitudeKind::AboveTakeoff},
            {"RTK",
             "F/3.5, RTK (126.952051, 37.455979, 28), HOME (126.952025, 37.455954, 35.78m), "
             "D 3.60m, H 16.18m, H.S 0.00m/s",
             37.455979, 126.952051, none, 16.18, AltitudeKind::AboveTakeoff},
            {"Mavic Pro",
             "HOME(149.0251,-20.2532) 2017.08.05 14:11:51\nGPS(149.0251,-20.2533,16) "
             "BAROMETER:1.9",
             -20.2533, 149.0251, none, 1.9, AltitudeKind::AboveTakeoff},
            {"Mavic Pro, no height", "GPS(149.0251,-20.2533,16) Hb:1.9 Hs:1.9", -20.2533, 149.0251,
             none, none, std::nullopt},
            {"M300, latitude first", "GPS(36.6146,-6.1120,0.0M) BAROMETER:0.3M", 36.6146, -6.1120,
             none, 0.3, AltitudeKind::AboveTakeoff}};

        for (const Case &c : cases)
        {
            SCOPED_TRACE(c.name);
            const DecodedTelemetry decoded = parseDjiCaption(c.text, 3.0);
            ASSERT_EQ(decoded.status, TelemetryStatus::Fix);
            EXPECT_DOUBLE_EQ(decoded.sample.t, 3.0);
            EXPECT_DOUBLE_EQ(decoded.sample.lat, c.lat);
            EXPECT_DOUBLE_EQ(decoded.sample.lon, c.lon);
            EXPECT_EQ(decoded.sample.absAlt, c.absAlt);
            EXPECT_EQ(decoded.sample.relAlt, c.relAlt);
            EXPECT_EQ(decoded.sample.altitudeKind, c.kind);
        }
    }

    TEST(djiCaption, readsTheAnglesAndTheLens)
    {
        const auto bracket =
            parseDjiCaption("[focal_len: 40.00] [dzoom_ratio: 1.50], [latitude: 1] [longitude: 2] "
                            "[gb_yaw: -90.0 gb_pitch: -29.3 gb_roll: 0.0]",
                            0)
                .sample;
        EXPECT_EQ(bracket.gimbal.yaw, -90.0);
        EXPECT_EQ(bracket.gimbal.pitch, -29.3);
        EXPECT_EQ(bracket.gimbal.roll, 0.0);
        EXPECT_EQ(bracket.focal35, 40.0);
        EXPECT_EQ(bracket.zoom, 1.5);

        const auto tuple = parseDjiCaption("RTK (126.9, 37.4, 28), H 16.18m, "
                                           "F.PRY (-3.3\xc2\xb0, 1.0\xc2\xb0, -165.5\xc2\xb0), "
                                           "G.PRY (-44.7\xc2\xb0, 0.5\xc2\xb0, -164.6\xc2\xb0)",
                                           0)
                               .sample;
        EXPECT_EQ(tuple.drone.pitch, -3.3);
        EXPECT_EQ(tuple.drone.roll, 1.0);
        EXPECT_EQ(tuple.drone.yaw, -165.5);
        EXPECT_EQ(tuple.gimbal.pitch, -44.7);
        EXPECT_EQ(tuple.gimbal.roll, 0.5);
        EXPECT_EQ(tuple.gimbal.yaw, -164.6);

        // Old firmware writes these in another scale, as whole numbers
        const auto scaled = parseDjiCaption("[focal_len : 240] [dzoom_ratio: 10000, delta:0] "
                                            "[latitude: 1] [longitude: 2]",
                                            0)
                                .sample;
        EXPECT_FALSE(scaled.focal35 || scaled.zoom || scaled.gimbal.yaw);
    }

    TEST(djiCaption, givesNoPositionThatIsNotThere)
    {
        const std::string longText(kMaxCaptionBytes, 'x');
        const std::pair<std::string, TelemetryStatus> cases[] = {
            {"", TelemetryStatus::NoPosition},
            {"- Where are you going?\n- North, by GPS (I hope).", TelemetryStatus::NoPosition},
            {"[iso : 100] [shutter : 1/240.0]", TelemetryStatus::NoPosition},
            {"[latitude: 0.000000] [longitude: 0.000000] [rel_alt: 0.4 abs_alt: 269.1]",
             TelemetryStatus::NoPosition},
            {"[latitude: 95.0] [longitude: 10.0]", TelemetryStatus::NoPosition},
            {"GPS(39.906217,116.391305,69.800) BAROMETER(91.2)", TelemetryStatus::NoPosition},
            {"GPS(1.0,2.0)", TelemetryStatus::NoPosition},
            {"[latitude: 45.4] [iso : 100]", TelemetryStatus::Damaged},
            {"[latitude: n/a] [longitude: 9.0]", TelemetryStatus::Damaged},
            {"GPS(149.0251,-20.2", TelemetryStatus::Damaged},
            {"[latitude: 1] [longitude: 2] " + longText, TelemetryStatus::Damaged}};

        for (const auto &[text, status] : cases)
        {
            SCOPED_TRACE(text.substr(0, 80));
            EXPECT_EQ(parseDjiCaption(text, 0).status, status);
        }
    }

    TEST(djiCaption, readsTheSampleOfATextTrack)
    {
        const std::string text = "[latitude: 1] [longitude: 2]";
        // NUL bytes after the text
        std::string filled = text + std::string(kMaxCaptionBytes * 2, '\0');
        filled.insert(0, {static_cast<char>(filled.size() >> 8),
                          static_cast<char>(filled.size() & 0xFF)});
        EXPECT_EQ(decodeTextTrackSample(filled, 0).status, TelemetryStatus::Fix);

        EXPECT_EQ(decodeTextTrackSample(std::string(2, '\0'), 0).status,
                  TelemetryStatus::NoPosition);
        EXPECT_EQ(decodeTextTrackSample("x", 0).status, TelemetryStatus::Damaged);
        // A length of 32 with 5 bytes after it
        EXPECT_EQ(decodeTextTrackSample(std::string("\0 short", 7), 0).status,
                  TelemetryStatus::Damaged);
    }

    // ---------------------------------------------------------- SRT files

    std::vector<DecodedTelemetry> readAll(const fs::path &path)
    {
        std::vector<DecodedTelemetry> cues;
        readSrtSidecar(path,
                       [&cues](const DecodedTelemetry &cue)
                       {
                           cues.push_back(cue);
                           return true;
                       });
        return cues;
    }

    fs::path writeSrt(TestArea &ta, const std::string &name, const std::string &content)
    {
        return writeFile(ta.getFolder() / name, content);
    }

    USER_OPEN_TEST(srtSidecar, streamsTheCues)
    {
        TestArea ta(TEST_NAME, true);
        const std::string position = "[latitude: 45.5] [longitude: 9.1]";
        const std::string tooLong(kMaxCaptionBytes, 'x');
        // A byte order mark and Windows line ends; the last cue has no line end
        const fs::path path = writeSrt(
            ta, "flight.SRT",
            "\xEF\xBB\xBF"
            "00:00:00,000 --> 00:00:00,033\r\n<font size=\"28\">FrameCnt: 1\r\n" +
                position + "</font>\r\n\r\n2\r\n00:01:02,500 --> 00:01:02,533\r\nno flight data\r\n"
                           "\r\n3\r\n01:00:00.250 --> 01:00:00,300\r\n" +
                position + "\r\n" + tooLong + "\r\n\r\n4\r\nxx --> yy\r\n" + position +
                "\r\n\r\n5\r\n00:00:09,000 --> 00:00:10,000\r\n" + position);

        const auto cues = readAll(path);
        ASSERT_EQ(cues.size(), 5u);
        const TelemetryStatus expected[] = {TelemetryStatus::Fix, TelemetryStatus::NoPosition,
                                            TelemetryStatus::Damaged, TelemetryStatus::Damaged,
                                            TelemetryStatus::Fix};
        for (std::size_t i = 0; i < cues.size(); i++)
            EXPECT_EQ(cues[i].status, expected[i]) << "cue " << i;
        EXPECT_DOUBLE_EQ(cues[0].sample.t, 0.0);
        EXPECT_DOUBLE_EQ(cues[1].sample.t, 62.5);
        EXPECT_DOUBLE_EQ(cues[2].sample.t, 3600.25);
        EXPECT_DOUBLE_EQ(cues[4].sample.t, 9.0);

        int seen = 0;
        readSrtSidecar(path, [&seen](const DecodedTelemetry &) { return ++seen < 2; });
        EXPECT_EQ(seen, 2);
    }

    USER_OPEN_TEST(srtSidecar, givesNoFixForOtherSubtitlesAndRefusesAHugeFile)
    {
        TestArea ta(TEST_NAME, true);
        for (const auto &cue : readAll(writeSrt(
                 ta, "movie.srt", "1\n00:00:01,000 --> 00:00:04,000\n- Where are we?\n\n")))
            EXPECT_EQ(cue.status, TelemetryStatus::NoPosition);
        EXPECT_TRUE(readAll(writeSrt(ta, "no-timecode.srt",
                                     "1\n2017.08.05 14:11:51\n[latitude : -20.2] "
                                     "[longtitude : 149.0]\n"))
                        .empty());

        const fs::path huge = writeSrt(ta, "huge.srt", "1\n");
        fs::resize_file(huge, kMaxSrtBytes + 1);
        EXPECT_THROW(readAll(huge), InvalidArgsException);
        EXPECT_THROW(readAll(ta.getFolder() / "missing.srt"), FSException);
    }

    TEST(srtSidecar, isNotReadByTheHost)
    {
        TestArea ta(TEST_NAME, true);
        EXPECT_THROW(readAll(writeSrt(ta, "flight.srt", "1\n")), std::logic_error);
    }
} // namespace

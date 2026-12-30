/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The GeoJSON file of a flight track

#include <optional>
#include <string>

#include "exceptions.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "mp4_builder.h"
#include "test.h"
#include "testarea.h"
#include "video_track.h"

namespace
{
    using namespace ddb;

    TelemetrySample at(double t, std::optional<double> absAlt, std::optional<double> relAlt = std::nullopt)
    {
        TelemetrySample s;
        s.t = t;
        s.lat = 55.413910123;
        s.lon = 25.385668987;
        s.absAlt = absAlt;
        s.relAlt = relAlt;
        if (absAlt)
            s.altitudeKind = AltitudeKind::Absolute;
        else if (relAlt)
            s.altitudeKind = AltitudeKind::AboveTakeoff;
        return s;
    }

    json documentOf(const std::vector<TelemetrySample> &samples)
    {
        Telemetry telemetry;
        telemetry.source = "djmd";
        telemetry.protocol = "dvtm_wm265t.proto";
        telemetry.samples = samples;
        telemetry.gateDropped = 2;
        return json::parse(videoTrackGeoJson(telemetry));
    }

    TEST(videoTrack, writesALineWithOneArrayPerValue)
    {
        TelemetrySample first = at(0, 294.126, 100.410656);
        first.gimbal.yaw = -90.0;
        const json track = documentOf({first, at(0.1001, 294.2)});

        EXPECT_EQ(track["type"], "Feature");
        EXPECT_EQ(track["geometry"]["type"], "LineString");
        EXPECT_EQ(track["geometry"]["coordinates"],
                  json::parse("[[25.385669, 55.4139101, 294.13], [25.385669, 55.4139101, 294.2]]"));
        const json &p = track["properties"];
        EXPECT_EQ(p["source"], "djmd");
        EXPECT_EQ(p["protocol"], "dvtm_wm265t.proto");
        EXPECT_EQ(p["altitudeKind"], "absolute");
        EXPECT_EQ(p["timeMapped"], true);
        EXPECT_EQ(p["gateDropped"], 2);
        EXPECT_EQ(p["t"], json::parse("[0.0, 0.1]"));
        EXPECT_EQ(p["relAlt"], json::parse("[100.41, null]"));
        EXPECT_EQ(p["gimbalYaw"], json::parse("[-90.0, null]"));
        EXPECT_FALSE(p.contains("gimbalPitch") || p.contains("droneYaw") || p.contains("focal35"));
    }

    TEST(videoTrack, givesThreeValuesOnlyWhenEveryPositionHasTheAltitude)
    {
        const std::vector<std::vector<TelemetrySample>> incomplete = {
            {at(0, std::nullopt), at(1, std::nullopt)},
            {at(0, 100), at(1, std::nullopt)},
            {at(0, 100), at(1, std::nullopt, 5)}}; // another kind of altitude
        for (const auto &samples : incomplete)
        {
            const json track = documentOf(samples);
            for (const json &position : track["geometry"]["coordinates"])
                EXPECT_EQ(position.size(), 2u);
            EXPECT_FALSE(track["properties"].contains("altitudeKind"));
        }
    }

    TEST(videoTrack, writesAPointForOnePosition)
    {
        const json track = documentOf({at(0, std::nullopt, 12)});
        EXPECT_EQ(track["geometry"]["type"], "Point");
        EXPECT_EQ(track["geometry"]["coordinates"], json::parse("[25.385669, 55.4139101, 12.0]"));
        EXPECT_EQ(track["properties"]["altitudeKind"], "aboveTakeoff");
        EXPECT_FALSE(track["properties"].contains("t") || track["properties"].contains("relAlt"));

        EXPECT_THROW(documentOf({}), InvalidArgsException);
    }

    TEST(videoTrack, replacesTheFileAsAWhole)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path out = ta.getPath("track.geojson");
        testutils::mp4::writeBytes(out, "old");

        Telemetry telemetry;
        telemetry.source = "srt";
        telemetry.samples = {at(0, 1), at(1, 2)};
        writeVideoTrack(telemetry, out);

        std::ifstream in(out);
        EXPECT_EQ(json::parse(in)["geometry"]["coordinates"].size(), 2u);
        EXPECT_EQ(std::distance(fs::directory_iterator(out.parent_path()), fs::directory_iterator()), 1);
        EXPECT_THROW(writeVideoTrack(telemetry, ta.getPath("no/such/folder.geojson")), FSException);
    }
} // namespace

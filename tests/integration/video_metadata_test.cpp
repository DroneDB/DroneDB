/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// What is read of the videos of real drones

#include <string>
#include <vector>

#include "bmff.h"
#include "build.h"
#include "contract_fixtures.h"
#include "dbops.h"
#include "entry_handler.h"
#include "gtest/gtest.h"
#include "json.h"
#include "json_schema_check.h"
#include "mio.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "thumbs.h"
#include "user_open_child.h"
#include "utils.h"
#include "video_metadata.h"
#include "video_mutations.h"
#include "video_track.h"

namespace
{
    using namespace ddb;
    namespace ts = ddb::telemetry_source;

    fs::path asset(TestArea &ta, const std::string &name)
    {
        return ta.downloadTestAsset(testDataUrl("video/" + name), name);
    }

    struct Row
    {
        const char *file;
        const char *srt; // next to the video, or nullptr
        const char *source;
        const char *model;
        AltitudeKind altitude;
        bool thermal, cover;
    };
    const Row kVideos[] = {
        {"DJI_20250214223919_0002_T.MP4", "DJI_20250214223919_0002_T.SRT", ts::kDjmd, "M3T",
         AltitudeKind::Absolute, true, true},
        // Its djmd track has no position
        {"DJI_0100.MP4", "DJI_0100.SRT", ts::kSrt, "Mavic3", AltitudeKind::Absolute, false, true},
        {"p4rtk.MOV", "p4rtk.SRT", ts::kSubtitle, "", AltitudeKind::AboveTakeoff, false, false},
        {"DJI_20250821121352_0001_T.MP4", nullptr, ts::kDjmd, "Matrice 4T", AltitudeKind::Absolute, true,
         true},
        {"DJI_20250821121352_0001_V.MP4", nullptr, ts::kDjmd, "Matrice 4T", AltitudeKind::Absolute, false,
         true},
        {"DJI_20250821121352_0001_S.MP4", nullptr, ts::kSubtitle, "Matrice 4T", AltitudeKind::Absolute, false,
         true},
        {"DJI_20240802183101_0025_D.MP4", nullptr, ts::kDjmd, "Mini4 Pro", AltitudeKind::Absolute, false,
         true}};

    USER_OPEN_TEST(videoSamples, describesAndLocatesTheVideosOfDrones)
    {
        TestArea ta(TEST_NAME, true);
        for (const Row &row : kVideos)
        {
            SCOPED_TRACE(row.file);
            const fs::path video = asset(ta, row.file);
            if (row.srt)
                asset(ta, row.srt);
            const auto srt = srtSidecarOf(video);
            EXPECT_EQ(srt.has_value(), row.srt != nullptr);

            const VideoInfo info = readVideoInfo(video);
            EXPECT_EQ(info.model, row.model);
            EXPECT_EQ(info.hasCover, row.cover);
            EXPECT_EQ(readVideoCover(video, 512).has_value(), row.cover);
            EXPECT_EQ(isThermalVideo(video, info.make, info.model), row.thermal);
            EXPECT_TRUE(info.width > 0 && info.height > 0 && info.duration && info.captureTime);
            EXPECT_FALSE(info.frameRate); // the files have no picture data

            const TelemetryDetection found = detectTelemetry(info, srt);
            ASSERT_EQ(found.source, row.source);
            ASSERT_TRUE(found.fix);
            EXPECT_EQ(found.fix->altitudeKind, row.altitude);

            const Telemetry track = readTelemetry(video, srt, found.source, kMaxTrackRateHz);
            ASSERT_FALSE(track.samples.empty());
            EXPECT_EQ(track.damaged, 0u);
            for (std::size_t i = 1; i < track.samples.size(); i++)
                ASSERT_GT(track.samples[i].t, track.samples[i - 1].t);
        }
    }

    // The same videos as the program sees them: read by gdal-util, indexed, built and shown
    TEST(videoSamples, areIndexedBuiltAndShownThroughTheHelper)
    {
        TestArea ta(TEST_NAME, true);
        testutils::JsonSchemaCheck schema(contract::contractDir() / "schemas");

        for (const Row &row : kVideos)
        {
            SCOPED_TRACE(row.file);
            IndexFixture fx(std::string(TEST_NAME) + "-" + row.file);
            const fs::path video = fx.root / row.file;
            fs::copy_file(asset(ta, row.file), video);
            if (row.srt)
                fs::copy_file(asset(ta, row.srt), fx.root / row.srt);
            addToIndex(fx.db.get(), {io::toUtf8(fx.root / row.file)});

            const auto entry = getEntry(fx.db.get(), row.file);
            ASSERT_TRUE(entry);
            EXPECT_EQ(entry->type, EntryType::GeoVideo);
            EXPECT_EQ(entry->properties.value("telemetry", ""), row.source);
            EXPECT_EQ(entry->properties.value("model", ""), row.model);
            EXPECT_EQ(entry->properties.value("sensorCategory", ""), row.thermal ? "thermal" : "");
            EXPECT_EQ(entry->properties.value("hasCover", !row.cover), row.cover);
            EXPECT_FALSE(entry->properties.contains("warning")) << entry->properties.dump();
            EXPECT_EQ(entry->point_geom.points.size(), 1u);

            build(fx.db.get(), row.file, "");
            const fs::path track = fx.db->buildDirectory() /
                                   entryHandler(entry->type).buildKey(*entry) / "video" / "track.geojson";
            const json document = json::parse(io::readAllBytes(track));
            EXPECT_EQ(document.at("geometry").at("type"), "LineString");
            const auto errors = schema.validate(document, "video-track.schema.json");
            EXPECT_TRUE(errors.empty()) << json(errors).dump(2);

            if (row.cover)
            {
                const fs::path thumbnail = ta.getFolder("thumbnails") / (std::string(row.file) + ".webp");
                generateThumb(video, 256, thumbnail, true);
                EXPECT_GT(fs::file_size(thumbnail), 0u);
            }
        }
    }

    USER_OPEN_TEST(videoSamples, readsTheTrackOfTheMavic3T)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path video = asset(ta, "DJI_20250214223919_0002_T.MP4");

        const Telemetry track = readTelemetry(video, std::nullopt, ts::kDjmd, kMaxTrackRateHz);
        EXPECT_EQ(track.samples.size(), 436u); // every third of 1306
        EXPECT_EQ(track.protocol, "dvtm_wm265t.proto");
        EXPECT_EQ(track.gateDropped, 0u);
        EXPECT_TRUE(track.timeMapped);

        const json document = json::parse(videoTrackGeoJson(track));
        EXPECT_EQ(document["geometry"]["coordinates"][0], json::parse("[25.3856682, 55.4139104, 294.13]"));
        EXPECT_EQ(document["properties"]["relAlt"][0], 100.41);
        EXPECT_EQ(document["properties"]["gimbalPitch"][0], -29.3);
        EXPECT_EQ(document["properties"]["gimbalYaw"][0], -90.0);
        EXPECT_EQ(document["properties"]["t"][0], 0.0);

        // A damaged sample is left out; a track with no sample that decodes is malformed
        std::vector<bmff::Sample> samples;
        {
            const bmff::Movie movie(video);
            for (const bmff::Track &t : movie.tracks())
                if (t.format == "djmd")
                    for (std::uint32_t i = 0; i < t.sampleCount; i++)
                        samples.push_back(t.sample(i));
        }
        ASSERT_EQ(samples.size(), 1306u);
        const auto damage = [&video](const bmff::Sample &s) {
            std::fstream out(video, std::ios::binary | std::ios::in | std::ios::out);
            out.seekp(static_cast<std::streamoff>(s.offset));
            out << std::string(s.size, '\xff');
        };

        damage(samples[3]);
        const Telemetry damaged = readTelemetry(video, std::nullopt, ts::kDjmd, kMaxTrackRateHz);
        EXPECT_EQ(damaged.samples.size(), 435u);
        EXPECT_EQ(damaged.damaged, 1u);

        for (const bmff::Sample &s : samples)
            damage(s);
        const TelemetryDetection found = detectTelemetry(readVideoInfo(video), std::nullopt);
        EXPECT_TRUE(found.source.empty());
        ASSERT_TRUE(found.error);
        EXPECT_EQ(found.error->source, ts::kDjmd);
    }

    USER_OPEN_TEST(videoSamples, keepsTheValidCuesOfASubtitleFile)
    {
        TestArea ta(TEST_NAME, true);
        const Telemetry track = readTelemetry(ta.getPath("clip.mp4"), asset(ta, "neo2_clip_nogps.SRT"), ts::kSrt,
                                              1000); // every cue
        EXPECT_EQ(track.samples.size(), 3u);
    }

    USER_OPEN_TEST(videoSamples, readsOrRefusesDamagedVideos)
    {
        TestArea ta(TEST_NAME, true);
        testutils::mutateVideo(asset(ta, "p4rtk.MOV"), asset(ta, "p4rtk.SRT"), 100);
        testutils::mutateVideo(asset(ta, "DJI_20250214223919_0002_T.MP4"), std::nullopt, 40);
    }
} // namespace

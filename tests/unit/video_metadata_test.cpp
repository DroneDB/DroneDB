/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// What is read of a video: its properties, the source of its flight data and its picture. The
// videos are built in code; those of real drones are in tests/integration.

#include <optional>
#include <string>
#include <vector>

#include "bmff.h"
#include "cad.h"
#include "djmd_builder.h"
#include "embedded_preview.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "mp4_builder.h"
#include "test.h"
#include "testarea.h"
#include "user_open_child.h"
#include "video_metadata.h"

namespace
{
    using namespace ddb;
    using namespace testutils::djmd;
    namespace mp4 = testutils::mp4;
    namespace ts = ddb::telemetry_source;

    // A djmd sample with a position `metres` north of 45 degrees
    std::string fixAt(double metres)
    {
        Gps gps;
        gps.lat = 45.0 + metres / 111320.0;
        gps.lon = 9.0;
        gps.unit = 1;
        return sample({drone(gps), gimbal()});
    }

    std::string noFix() { return sample({gimbal()}); }

    // A djmd track of `count` samples, `seconds` apart, with a position from `firstFix` on (metres
    // north: its index)
    mp4::Track djmdTrack(std::size_t count, double seconds, std::size_t firstFix = 0,
                         const std::string &protocol = "dvtm_wm265t.proto", const std::string &model = "DJI M3T")
    {
        std::vector<std::string> samples;
        for (std::size_t i = 0; i < count; i++)
        {
            const std::string frame = i >= firstFix ? fixAt(static_cast<double>(i)) : noFix();
            samples.push_back(i == 0 ? clipSample(protocol, model, frame) : frame);
        }
        return mp4::dataTrack("djmd", "meta", "DJI meta", samples, seconds);
    }

    mp4::Track captionTrack(const std::string &format, const std::string &caption)
    {
        const std::string text = mp4::textSample(caption);
        return mp4::dataTrack(format, format == "tx3g" ? "sbtl" : "text", "DJI.Subtitle", {text, text, text});
    }

    const char *const kCaption = "[latitude: 46.000000] [longitude: 10.000000] [rel_alt: 10.000 abs_alt: 110.000]";

    std::string srtOf(const std::string &caption)
    {
        return "1\n00:00:00,000 --> 00:00:00,033\n" + caption + "\n\n2\n00:00:01,500 --> 00:00:01,533\n" + caption +
               "\n\n";
    }

    fs::path writeText(TestArea &ta, const std::string &name, const std::string &content)
    {
        const fs::path path = ta.getPath(name);
        mp4::writeBytes(path, content);
        return path;
    }

    fs::path writeMovie(TestArea &ta, const std::string &name, const mp4::Movie &movie)
    {
        const fs::path path = ta.getPath(name);
        mp4::write(path, movie);
        return path;
    }

    // The header of a JPEG image of a size, with `tag` as the data of its scan
    std::string jpeg(int width, int height, const std::string &tag = "x")
    {
        return std::string("\xff\xd8\xff\xc0", 4) + mp4::be16(11) + '\x08' + mp4::be16(height) + mp4::be16(width) +
               std::string("\x01\x01\x11\x00", 4) + std::string("\xff\xda", 2) + mp4::be16(2) + tag +
               std::string("\xff\xd9", 2);
    }

    std::string bytesOf(const std::vector<std::uint8_t> &data) { return std::string(data.begin(), data.end()); }

    USER_OPEN_TEST(videoMetadata, describesTheVideoAsAPlayerShowsIt)
    {
        TestArea ta(TEST_NAME, true);
        mp4::Movie movie;
        movie.creationTime = 1739565559; // 2025-02-14 20:39:19 UTC
        movie.tracks = {mp4::videoTrack(30, 90, 3840, 2160, 90, "hvc1")};
        movie.quickTimeLocation = "+45.4977+009.1180+121.500/";

        const VideoInfo info = readVideoInfo(writeMovie(ta, "phone.mp4", movie));
        EXPECT_EQ(info.width, 2160u);
        EXPECT_EQ(info.height, 3840u);
        EXPECT_EQ(info.rotation, 90);
        EXPECT_NEAR(info.duration.value(), 3.0, 1e-3);
        EXPECT_NEAR(info.frameRate.value(), 30.0, 1e-6);
        EXPECT_EQ(info.videoCodec, "hevc");
        EXPECT_DOUBLE_EQ(info.captureTime.value(), 1739565559000.0);
        ASSERT_TRUE(info.location);
        EXPECT_DOUBLE_EQ(info.location->latitude, 45.4977);
        EXPECT_DOUBLE_EQ(info.location->altitude.value(), 121.5);
        EXPECT_TRUE(info.make.empty() && info.model.empty() && info.telemetryTracks.empty());
        EXPECT_FALSE(info.hasCover);
    }

    // ffmpeg writes the location under keys of its own, and a "location" can be the name of a place
    USER_OPEN_TEST(videoMetadata, findsTheLocationThatFfmpegWrites)
    {
        TestArea ta(TEST_NAME, true);
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 30, 1920, 1080)};
        movie.quickTimeItems = {{"title", "+10.0000+010.0000/"}, {"location", "Rome"}};
        for (const char *key : {"location", "location-eng"})
        {
            SCOPED_TRACE(key);
            movie.quickTimeLocationKey = key;
            movie.quickTimeLocation = "+41.902800+012.496400+000.000/";
            const VideoInfo info = readVideoInfo(writeMovie(ta, "a.mp4", movie));
            ASSERT_TRUE(info.location);
            EXPECT_DOUBLE_EQ(info.location->latitude, 41.9028);
            EXPECT_DOUBLE_EQ(info.location->longitude, 12.4964);
            EXPECT_EQ(detectTelemetry(info, std::nullopt).source, telemetry_source::kLocation);
        }
        movie.quickTimeLocation.clear();
        EXPECT_FALSE(readVideoInfo(writeMovie(ta, "a.mp4", movie)).location);
    }

    USER_OPEN_TEST(videoMetadata, givesNoDateOfACameraWithoutAClock)
    {
        TestArea ta(TEST_NAME, true);
        struct Case
        {
            std::optional<std::uint64_t> movie, track;
            std::optional<double> expected;
        };
        const Case cases[] = {{std::nullopt, std::nullopt, std::nullopt},
                              {1, std::nullopt, std::nullopt},                  // 1970-01-01
                              {std::nullopt, 1700000000, 1700000000000.0},      // that of the video track
                              {1, 1700000000, 1700000000000.0}};
        for (const Case &c : cases)
        {
            mp4::Movie movie;
            movie.creationTime = c.movie;
            movie.tracks = {mp4::videoTrack(30, 3)};
            movie.tracks[0].creationTime = c.track;
            EXPECT_EQ(readVideoInfo(writeMovie(ta, "a.mp4", movie)).captureTime, c.expected);
        }
    }

    USER_OPEN_TEST(videoMetadata, namesTheDroneByItsTrackElseByTheEncoder)
    {
        TestArea ta(TEST_NAME, true);
        struct Case
        {
            const char *clipModel, *tool, *make, *model;
        };
        const Case cases[] = {{"DJI M3T", "", "DJI", "M3T"},
                              {"", "DJI NEO2", "DJI", "NEO2"},
                              {"", "DJIMavic3", "DJI", "Mavic3"},
                              {"", "DJI DJI Matrice 4T", "DJI", "Matrice 4T"},
                              {"", "DJI DJIMavic3 Enterprise", "DJI", "Mavic3 Enterprise"},
                              {"DJI Mini4 Pro", "Lavf62.3.100", "DJI", "Mini4 Pro"},
                              {"", "DJI UNSPECIFIED", "DJI", ""},
                              {"", "Lavf62.3.100", "", ""}};
        for (const Case &c : cases)
        {
            SCOPED_TRACE(std::string(c.clipModel) + " / " + c.tool);
            mp4::Movie movie;
            movie.tracks = {mp4::videoTrack(30, 3), djmdTrack(3, 1.0, 0, "dvtm_wm260.proto", c.clipModel)};
            movie.tool = c.tool;
            const VideoInfo info = readVideoInfo(writeMovie(ta, "a.mp4", movie));
            EXPECT_EQ(info.make, c.make);
            EXPECT_EQ(info.model, c.model);
            EXPECT_EQ(info.protocol, "dvtm_wm260.proto");
        }
    }

    TEST(videoMetadata, tellsTheThermalStreamByItsName)
    {
        struct Case
        {
            const char *file, *make, *model;
            bool thermal;
        };
        const Case cases[] = {{"DJI_20250821121352_0001_T.MP4", "DJI", "Matrice 4T", true},
                              {"DJI_20250821121352_0001_V.MP4", "DJI", "Matrice 4T", false},
                              {"DJI_20250214223919_0002_T.MP4", "DJI", "M3T", true},
                              {"DJI_20250214223919_0002_W.MP4", "DJI", "M3T", false},
                              {"renamed.mp4", "DJI", "M3T", false},
                              {"DJI_20250214223919_0002_T.MP4", "", "", true},
                              {"clip_T.mp4", "", "", false},
                              {"a.mp4", "FLIR", "Vue Pro", true},
                              {"DJI_0001_T.MP4", "Canon", "EOS", false}};
        for (const Case &c : cases)
            EXPECT_EQ(isThermalVideo(c.file, c.make, c.model), c.thermal) << c.file << " " << c.make;
    }

    TEST(videoMetadata, findsTheSubtitleFileOfAVideo)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path video = writeText(ta, "DJI_0001.MP4", "");
        writeText(ta, "DJI_0002.srt", "");
        EXPECT_FALSE(srtSidecarOf(video));

        const fs::path srt = writeText(ta, "DJI_0001.SRT", "");
        // The same file whatever the case of the file system
        const auto found = srtSidecarOf(video);
        ASSERT_TRUE(found);
        EXPECT_TRUE(fs::equivalent(*found, srt));
        {
            cad::IgnoredSidecarScope ignored({srt});
            EXPECT_FALSE(srtSidecarOf(video));
        }
    }

    // ---------------------------------------------------------- the source

    USER_OPEN_TEST(videoMetadata, takesTheFirstSourceThatHasAPosition)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path srt = writeText(ta, "a.srt", srtOf("[latitude: 47.000000] [longitude: 11.000000]"));
        const std::string location = "+48.0000+012.0000+100.000/";

        struct Case
        {
            const char *name;
            std::vector<mp4::Track> tracks;
            bool srt, location;
            const char *source; // "" when no source gives a position
            double lat;
        };
        const Case cases[] = {
            {"the metadata track", {djmdTrack(3, 1.0), captionTrack("text", kCaption)}, true, true, ts::kDjmd, 45.0},
            {"a metadata track with no position", {djmdTrack(3, 1.0, 3)}, true, true, ts::kSrt, 47.0},
            {"a caption track", {captionTrack("text", kCaption)}, true, true, ts::kSubtitle, 46.0},
            {"a tx3g track", {djmdTrack(3, 1.0, 3), captionTrack("tx3g", kCaption)}, false, false, ts::kSubtitle,
             46.0},
            {"chapters are no captions", {captionTrack("text", "Chapter 1")}, true, true, ts::kSrt, 47.0},
            {"an Air 2 video and its subtitle file", {}, true, false, ts::kSrt, 47.0},
            {"an Android video", {}, false, true, ts::kLocation, 48.0},
            {"nothing", {djmdTrack(3, 1.0, 3)}, false, false, "", 0}};

        for (const Case &c : cases)
        {
            SCOPED_TRACE(c.name);
            mp4::Movie movie;
            movie.tracks = {mp4::videoTrack(30, 90)};
            movie.tracks.insert(movie.tracks.end(), c.tracks.begin(), c.tracks.end());
            if (c.location)
                movie.location = location;
            const fs::path path = writeMovie(ta, "a.mp4", movie);
            const std::optional<fs::path> sidecar = c.srt ? std::optional<fs::path>(srt) : std::nullopt;

            const TelemetryDetection found = detectTelemetry(readVideoInfo(path), sidecar);
            EXPECT_EQ(found.source, c.source);
            EXPECT_EQ(found.fix.has_value(), !found.source.empty());
            EXPECT_TRUE(found.notRead.empty() && !found.error);
            if (found.source.empty())
                continue;
            EXPECT_NEAR(found.fix->lat, c.lat, 1e-6);

            if (found.source == ts::kLocation) // ISO 6709 states no datum
            {
                EXPECT_EQ(found.fix->altitudeKind, AltitudeKind::Unknown);
            }
            // The build reads the source that was stored, and only that one
            const Telemetry track = readTelemetry(path, sidecar, found.source, kMaxTrackRateHz);
            EXPECT_EQ(track.source, found.source);
            ASSERT_FALSE(track.samples.empty());
            EXPECT_NEAR(track.samples.front().lat, c.lat, 1e-6);
        }
    }

    USER_OPEN_TEST(videoMetadata, readsOneSourceAndNoOtherOne)
    {
        TestArea ta(TEST_NAME, true);
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 90), djmdTrack(3, 1.0)};
        const fs::path path = writeMovie(ta, "a.mp4", movie);

        for (const char *source : {ts::kSubtitle, ts::kSrt, ts::kLocation})
            EXPECT_THROW(readTelemetry(path, std::nullopt, source, 10), AppException) << source;
        EXPECT_THROW(readTelemetry(path, std::nullopt, "gpx", 10), InvalidArgsException);
        EXPECT_THROW(readTelemetry(path, std::nullopt, ts::kDjmd, 0), InvalidArgsException);
    }

    USER_OPEN_TEST(videoMetadata, looksForAFixOverTheWholeDuration)
    {
        TestArea ta(TEST_NAME, true);
        mp4::Movie movie;
        movie.tracks = {djmdTrack(600, 1.0, 200)}; // the first position is 200 s after the start
        const TelemetryDetection found =
            detectTelemetry(readVideoInfo(writeMovie(ta, "late.mp4", movie)), std::nullopt);
        ASSERT_EQ(found.source, ts::kDjmd);
        EXPECT_DOUBLE_EQ(found.fix->t, 200.0); // one probe every 599 / 120 s
    }

    // The samples of a long video that detection spreads are seconds apart, far enough for a wrong
    // position to pass the gate, and the first one with a position can be well after it starts
    USER_OPEN_TEST(videoMetadata, startsWhereTheTrackOfALongVideoStarts)
    {
        TestArea ta(TEST_NAME, true);
        const auto captionAt = [](double metres) {
            char text[80];
            snprintf(text, sizeof(text), "[latitude: %.7f] [longitude: 9.0]", 45.0 + metres / 111320.0);
            return mp4::textSample(text);
        };
        for (const std::string source : {ts::kDjmd, ts::kSubtitle})
            for (const std::size_t firstFix : {std::size_t{0}, std::size_t{2411}})
            {
                SCOPED_TRACE(source + " from sample " + std::to_string(firstFix));
                constexpr std::size_t kCount = 6000; // 10 minutes, 10 samples a second
                mp4::Track track = djmdTrack(kCount, 0.1, firstFix);
                if (source == ts::kSubtitle)
                {
                    std::vector<std::string> captions(kCount, mp4::textSample("no position"));
                    for (std::size_t i = firstFix; i < kCount; i++)
                        captions[i] = captionAt(static_cast<double>(i));
                    track = mp4::dataTrack("text", "text", "DJI.Subtitle", captions, 0.1);
                }
                // The first position is 280 m off
                const double wrong = static_cast<double>(firstFix) + 280;
                track.samples[firstFix] = source == ts::kSubtitle ? captionAt(wrong)
                                          : firstFix == 0
                                              ? clipSample("dvtm_wm265t.proto", "DJI M3T", fixAt(wrong))
                                              : fixAt(wrong);
                mp4::Movie movie;
                movie.tracks = {track};
                const fs::path path = writeMovie(ta, "long.mp4", movie);

                const TelemetryDetection found = detectTelemetry(readVideoInfo(path), std::nullopt);
                const Telemetry flight = readTelemetry(path, std::nullopt, source, kMaxTrackRateHz);
                ASSERT_TRUE(found.fix);
                EXPECT_EQ(found.source, source);
                EXPECT_EQ(flight.gateDropped, 1u);
                EXPECT_NEAR(found.fix->t, 0.1 * static_cast<double>(firstFix + 1), 1e-6);
                EXPECT_DOUBLE_EQ(found.fix->t, flight.samples.front().t);
                EXPECT_DOUBLE_EQ(found.fix->lat, flight.samples.front().lat);
            }
    }

    USER_OPEN_TEST(videoMetadata, tellsASourceThatCannotBeRead)
    {
        TestArea ta(TEST_NAME, true);
        const std::vector<std::string> garbage(3, "\xff\xff\xff");
        const mp4::Track damaged = mp4::dataTrack("djmd", "meta", "DJI meta", garbage, 1.0);
        const fs::path srt = writeText(ta, "a.srt", srtOf(kCaption));

        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 90), damaged};
        const fs::path path = writeMovie(ta, "a.mp4", movie);
        const TelemetryDetection broken = detectTelemetry(readVideoInfo(path), std::nullopt);
        EXPECT_TRUE(broken.source.empty() && broken.notRead.empty());
        ASSERT_TRUE(broken.error);
        EXPECT_EQ(broken.error->source, ts::kDjmd);
        EXPECT_FALSE(broken.error->reason.empty());
        EXPECT_THROW(readTelemetry(path, std::nullopt, ts::kDjmd, 10), AppException);

        // Another source gives a position: nothing is told
        const TelemetryDetection other = detectTelemetry(readVideoInfo(path), srt);
        EXPECT_EQ(other.source, ts::kSrt);
        EXPECT_FALSE(other.error);
    }

    USER_OPEN_TEST(videoMetadata, tellsASourceOverALimit)
    {
        TestArea ta(TEST_NAME, true);
        const fs::path huge = writeText(ta, "a.srt", "1\n");
        fs::resize_file(huge, kMaxSrtBytes + 1); // sparse: no byte is written
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 90)};
        const VideoInfo info = readVideoInfo(writeMovie(ta, "a.mp4", movie));

        const TelemetryDetection found = detectTelemetry(info, huge);
        EXPECT_TRUE(found.source.empty() && !found.error);
        EXPECT_FALSE(found.notRead.empty());

        // A file that is not there is not read either, and the reason names no folder
        const TelemetryDetection gone = detectTelemetry(info, ta.getPath("gone.srt"));
        EXPECT_FALSE(gone.notRead.empty());
        EXPECT_EQ(gone.notRead.find(ta.getPath("gone.srt").parent_path().string()), std::string::npos);
    }

    // ---------------------------------------------------------- the track

    USER_OPEN_TEST(videoMetadata, readsTheTrackOnAGridOfTenSamplesASecond)
    {
        TestArea ta(TEST_NAME, true);
        struct Case
        {
            std::size_t samples;
            double fps;
            std::size_t expected;
        };
        // 30000/1001 and 60000/1001 frames per second read every 3rd and 6th sample
        const Case cases[] = {{1306, 30000.0 / 1001, 436}, {600, 60000.0 / 1001, 101}, {50, 24, 18}, {21, 10, 21}};
        for (const Case &c : cases)
        {
            SCOPED_TRACE(c.fps);
            mp4::Movie movie;
            movie.tracks = {djmdTrack(c.samples, 1.0 / c.fps)};
            const Telemetry track =
                readTelemetry(writeMovie(ta, "a.mp4", movie), std::nullopt, ts::kDjmd, kMaxTrackRateHz);
            EXPECT_EQ(track.samples.size(), c.expected);
            // The last sample is kept, on the grid or not
            EXPECT_NEAR(track.samples.back().lat, 45.0 + static_cast<double>(c.samples - 1) / 111320.0, 1e-9);
            EXPECT_EQ(track.gateDropped, 0u);
        }
    }

    USER_OPEN_TEST(videoMetadata, leavesOutDamagedSamplesAndThoseBeforeTheStart)
    {
        TestArea ta(TEST_NAME, true);
        mp4::Track djmd = djmdTrack(10, 0.5);
        djmd.samples[4] = "\xff\xff\xff";
        mp4::Movie movie;
        movie.tracks = {djmd};
        const fs::path path = writeMovie(ta, "a.mp4", movie);
        const Telemetry damaged = readTelemetry(path, std::nullopt, ts::kDjmd, 10);
        EXPECT_EQ(damaged.samples.size(), 9u);
        EXPECT_EQ(damaged.damaged, 1u);
        EXPECT_TRUE(damaged.timeMapped);

        // The edit list starts the video 1 s into the track: two samples are not part of it
        movie.tracks[0].edits = {{4000, 30000, 1}};
        mp4::write(path, movie);
        const Telemetry cut = readTelemetry(path, std::nullopt, ts::kDjmd, 10);
        ASSERT_EQ(cut.samples.size(), 7u);
        EXPECT_DOUBLE_EQ(cut.samples.front().t, 0.0);
        EXPECT_DOUBLE_EQ(detectTelemetry(readVideoInfo(path), std::nullopt).fix->t, 0.0);

        // An edit list that is not mapped: the times are those of the media
        movie.tracks[0].edits = {{2000, 0, 1}, {2000, 60000, 1}};
        mp4::write(path, movie);
        const Telemetry unmapped = readTelemetry(path, std::nullopt, ts::kDjmd, 10);
        EXPECT_FALSE(unmapped.timeMapped);
        EXPECT_EQ(unmapped.samples.size(), 9u);
    }

    USER_OPEN_TEST(videoMetadata, decimatesASubtitleFileAfterTheGate)
    {
        TestArea ta(TEST_NAME, true);
        // 3 s at 30 cues a second, one of them far away
        std::string srt;
        for (int i = 0; i < 90; i++)
        {
            char cue[200];
            snprintf(cue, sizeof(cue), "%d\n00:00:%02d,%03d --> 00:00:09,000\n[latitude: %.6f] [longitude: 9.0]\n\n",
                     i + 1, i / 30, (i % 30) * 100 / 3, i == 45 ? 46.0 : 45.0);
            srt += cue;
        }
        const Telemetry track =
            readTelemetry(ta.getPath("a.mp4"), writeText(ta, "a.srt", srt), ts::kSrt, kMaxTrackRateHz);
        EXPECT_EQ(track.gateDropped, 1u);
        EXPECT_EQ(track.samples.size(), 31u); // every third cue and the last one
        for (const TelemetrySample &s : track.samples)
            EXPECT_DOUBLE_EQ(s.lat, 45.0);
    }

    // ---------------------------------------------------------- the picture

    USER_OPEN_TEST(videoCover, takesThePictureThatIsLargeEnough)
    {
        TestArea ta(TEST_NAME, true);
        const std::string small = jpeg(160, 90, "tnal"), cover = jpeg(960, 540, "covr");
        const std::string low = jpeg(160, 90, "low"), high = jpeg(1280, 720, "high");
        const std::string priv = std::string(56, '\x01') + low + high;

        struct Case
        {
            const char *name;
            std::string thumbnail, cover, priv;
            int size;
            std::string expected; // "" when the video keeps no picture
        };
        const Case cases[] = {
            {"the small picture is large enough", small, cover, priv, 100, small},
            {"the cover", small, cover, priv, 512, cover},
            {"the smallest large enough", "", "", priv, 100, low},
            {"the next one", "", "", priv, 512, high},
            {"the largest", "", "", priv, 4096, high},
            {"the pictures before a small one", small, "", priv, 512, high},
            {"a small picture alone", small, "", "", 512, small},
            {"a cover that is no JPEG", "", "\x89PNG\r\n", "", 512, ""},
            {"none", "", "", "", 512, ""}};

        for (const Case &c : cases)
        {
            SCOPED_TRACE(c.name);
            mp4::Movie movie;
            movie.tracks = {mp4::videoTrack(30, 3)};
            if (!c.priv.empty())
                movie.tracks.push_back(mp4::dataTrack("priv", "meta", "DJI.Meta", {c.priv}));
            movie.thumbnail = c.thumbnail;
            movie.cover = c.cover;
            const fs::path path = writeMovie(ta, "a.mp4", movie);

            const auto found = readVideoCover(path, c.size);
            EXPECT_EQ(found ? bytesOf(found->jpeg) : std::string(), c.expected);
            EXPECT_EQ(readVideoInfo(path).hasCover, !c.expected.empty());
        }
    }

    USER_OPEN_TEST(videoCover, turnsThePictureOnlyWhenTheShapesDisagree)
    {
        TestArea ta(TEST_NAME, true);
        struct Case
        {
            int rotation, width, height, expected;
        };
        const Case cases[] = {{90, 960, 540, 90},  {270, 960, 540, 270}, {90, 540, 960, 0},
                              {180, 960, 540, 0},  {0, 540, 960, 0},     {90, 500, 500, 0}};
        for (const Case &c : cases)
        {
            SCOPED_TRACE(std::to_string(c.rotation) + " " + std::to_string(c.width));
            mp4::Movie movie;
            movie.tracks = {mp4::videoTrack(30, 3, 1920, 1080, c.rotation)};
            movie.cover = jpeg(c.width, c.height);
            EXPECT_EQ(readVideoCover(writeMovie(ta, "a.mp4", movie), 512).value().rotation, c.expected);
        }
    }

    TEST(videoMetadata, isNotReadByTheHost)
    {
        TestArea ta(TEST_NAME, true);
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 3)};
        const fs::path path = writeMovie(ta, "a.mp4", movie);

        EXPECT_THROW(readVideoInfo(path), std::logic_error);
        EXPECT_THROW(detectTelemetry(VideoInfo{}, std::nullopt), std::logic_error);
        EXPECT_THROW(readTelemetry(path, path, ts::kSrt, 10), std::logic_error);
        EXPECT_THROW(readVideoCover(path, 512), std::logic_error);
    }
} // namespace

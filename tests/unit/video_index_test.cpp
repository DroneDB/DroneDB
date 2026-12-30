/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Videos in the index: a video with flight data is a GeoVideo, whose flight track is built. The
// subtitle file next to a video is its sidecar, so it can arrive, go or move after the video and
// the video is parsed again. The videos are made in code and read by the real gdal-util.

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "build.h"
#include "build_internal.h"
#include "dbops.h"
#include "entry_handler.h"
#include "raster_ops.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mp4_builder.h"
#include "odm_project_support.h"
#include "raster_helper.h"
#include "real_raster_helper.h"
#include "stac.h"
#include "test.h"
#include "testarea.h"
#include "thumbs.h"
#include "utils.h"

namespace
{
    using namespace ddb;
    namespace mp4 = testutils::mp4;

    // Two seconds of the flight of a drone, as the subtitle file next to its video
    const char *const kSubtitles = "1\n00:00:00,000 --> 00:00:01,000\n"
                                   "[latitude: 45.499378] [longitude: 9.040886] [altitude: 7.6]\n\n"
                                   "2\n00:00:01,000 --> 00:00:02,000\n"
                                   "[latitude: 45.499478] [longitude: 9.040986] [altitude: 8.6]\n";

    // A video of 2 s; with a location as phones write it, when one is given
    mp4::Movie video(const std::string &location = std::string())
    {
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 60)};
        movie.location = location;
        return movie;
    }

    struct Dataset : IndexFixture
    {
        explicit Dataset(const std::string &name) : IndexFixture(name) {}
        ~Dataset() { setBeforePublishHookForTesting(nullptr); }

        fs::path path(const std::string &rel) const { return root / fs::path(rel); }

        void write(const std::string &rel, const std::string &content) const
        {
            fs::create_directories(path(rel).parent_path());
            std::ofstream(path(rel), std::ios::binary) << content;
        }

        void add(const std::string &rel) const { addToIndex(db.get(), {path(rel).string()}); }

        void remove(const std::string &rel) const
        {
            removeFromIndex(db.get(), {path(rel).string()});
            fs::remove(path(rel));
        }

        // As a host moves a file: on the disk, then in the index
        void move(const std::string &from, const std::string &to) const
        {
            fs::create_directories(path(to).parent_path());
            fs::rename(path(from), path(to));
            moveEntry(db.get(), from, to);
        }

        Entry entry(const std::string &rel) const
        {
            const auto e = getEntry(db.get(), rel);
            EXPECT_TRUE(e.has_value()) << rel;
            return e ? *e : Entry();
        }

        fs::path trackOf(const std::string &rel) const
        {
            const Entry e = entry(rel);
            return db->buildDirectory() / entryHandler(e.type).buildKey(e) / "video" / "track.geojson";
        }

        std::string geometryOfTrack(const std::string &rel) const
        {
            std::ifstream in(trackOf(rel), std::ios::binary);
            if (!in)
                return "no track";
            return json::parse(in).at("geometry").at("type").get<std::string>();
        }
    };

    std::string telemetryOf(const Entry &e) { return e.properties.value("telemetry", ""); }

    TEST(VideoIndex, theSubtitleFileOfAVideoMakesItAGeoVideoWhileItIsThere)
    {
        Dataset d(TEST_NAME);
        mp4::write(d.path("DJI_0316.MP4"), video());
        d.add("DJI_0316.MP4");
        EXPECT_EQ(d.entry("DJI_0316.MP4").type, EntryType::Video);
        EXPECT_FALSE(isBuildable(d.db.get(), "DJI_0316.MP4"));

        d.write("DJI_0316.SRT", kSubtitles);
        d.add("DJI_0316.SRT");
        const Entry geo = d.entry("DJI_0316.MP4");
        EXPECT_EQ(geo.type, EntryType::GeoVideo);
        EXPECT_EQ(telemetryOf(geo), "srt");
        EXPECT_EQ(geo.point_geom.points.size(), 1u);
        EXPECT_TRUE(isBuildable(d.db.get(), "DJI_0316.MP4"));

        // The build of the subtitle file is that of its video
        build(d.db.get(), "DJI_0316.SRT", "");
        EXPECT_EQ(d.geometryOfTrack("DJI_0316.MP4"), "LineString");
        const fs::path track = d.trackOf("DJI_0316.MP4");

        d.remove("DJI_0316.SRT");
        EXPECT_EQ(d.entry("DJI_0316.MP4").type, EntryType::Video);
        EXPECT_FALSE(fs::exists(track));
    }

    TEST(VideoIndex, aMovedOrRenamedVideoTakesTheSubtitleFileOfItsNewPlace)
    {
        for (const bool videoFirst : {true, false})
        {
            SCOPED_TRACE(videoFirst ? "the video moves first" : "the subtitle file moves first");
            Dataset d(std::string(TEST_NAME) + (videoFirst ? "-video" : "-srt"));
            mp4::write(d.path("a.mp4"), video());
            d.write("a.srt", kSubtitles);
            d.add("a.mp4");
            d.add("a.srt");
            build(d.db.get(), "a.mp4", "");
            const fs::path track = d.trackOf("a.mp4");

            d.move(videoFirst ? "a.mp4" : "a.srt", videoFirst ? "sub/b.mp4" : "sub/b.srt");
            // Alone, the video has no flight data, whichever of the two moved
            const std::string left = videoFirst ? "sub/b.mp4" : "a.mp4";
            EXPECT_EQ(d.entry(left).type, EntryType::Video);
            EXPECT_FALSE(fs::exists(track));

            d.move(videoFirst ? "a.srt" : "a.mp4", videoFirst ? "sub/b.srt" : "sub/b.mp4");
            EXPECT_EQ(d.entry("sub/b.mp4").type, EntryType::GeoVideo);
        }

        // A file that takes the extension of a video is read as one
        Dataset d(std::string(TEST_NAME) + "-extension");
        mp4::write(d.path("upload.bin"), video("+45.4977+009.1180/"));
        d.add("upload.bin");
        d.move("upload.bin", "upload.mp4");
        const Entry renamed = d.entry("upload.mp4");
        EXPECT_EQ(renamed.type, EntryType::GeoVideo);
        EXPECT_EQ(telemetryOf(renamed), "location");
        EXPECT_EQ(renamed.point_geom.points.size(), 1u);
    }

    // The name of a DJI video says which camera made it. A new name that says something else of it is
    // taken; one that says the same reads nothing
    TEST(VideoIndex, aRenamedVideoIsReadAgainOnlyWhenItsNameSaysAnotherCamera)
    {
        Dataset d(TEST_NAME);
        mp4::write(d.path("DJI_0001_T.MP4"), video("+45.4977+009.1180/"));
        d.add("DJI_0001_T.MP4");
        ASSERT_EQ(d.entry("DJI_0001_T.MP4").properties.value("sensorCategory", ""), "thermal");

        std::string from = "DJI_0001_T.MP4";
        for (const auto &[to, category, probes] :
             {std::tuple{"sub/DJI_0002_T.mp4", "thermal", size_t{0}}, std::tuple{"flight.MP4", "", size_t{1}},
              std::tuple{"holiday.MP4", "", size_t{0}}, std::tuple{"DJI_0003_T.MP4", "thermal", size_t{1}}})
        {
            SCOPED_TRACE(from + " -> " + to);
            testutils::ProbeCountingHelper helper;
            const raster::ScopedRasterHelper installed(helper);
            d.move(from, to);
            const Entry e = d.entry(to);
            EXPECT_EQ(e.type, EntryType::GeoVideo);
            EXPECT_EQ(e.properties.value("sensorCategory", ""), category);
            EXPECT_EQ(helper.probes, probes);
            from = to;
        }
    }

    // The same bytes twice: one copy has only the start position that the file states, the other has
    // a subtitle file next to it. Each has its own build, whichever is made first
    TEST(VideoIndex, aCopyWithASubtitleFileNeverSharesTheTrackOfACopyWithout)
    {
        for (const bool subtitledFirst : {false, true})
        {
            SCOPED_TRACE(subtitledFirst ? "the copy with the subtitle file first" : "the plain copy first");
            Dataset d(std::string(TEST_NAME) + (subtitledFirst ? "-srt" : "-plain"));
            fs::create_directories(d.path("plain"));
            fs::create_directories(d.path("flight"));
            mp4::write(d.path("plain/a.mp4"), video("+45.4977+009.1180/"));
            fs::copy_file(d.path("plain/a.mp4"), d.path("flight/a.mp4"));
            d.write("flight/a.srt", kSubtitles);
            d.add("plain/a.mp4");
            d.add("flight/a.srt");
            d.add("flight/a.mp4");
            ASSERT_EQ(d.entry("plain/a.mp4").hash, d.entry("flight/a.mp4").hash);
            EXPECT_EQ(telemetryOf(d.entry("plain/a.mp4")), "location");
            EXPECT_EQ(telemetryOf(d.entry("flight/a.mp4")), "srt");

            const std::vector<std::string> order = subtitledFirst
                                                       ? std::vector<std::string>{"flight/a.mp4", "plain/a.mp4"}
                                                       : std::vector<std::string>{"plain/a.mp4", "flight/a.mp4"};
            for (const auto &rel : order)
                build(d.db.get(), rel, "");
            EXPECT_EQ(d.geometryOfTrack("plain/a.mp4"), "Point");
            EXPECT_EQ(d.geometryOfTrack("flight/a.mp4"), "LineString");
        }
    }

    // Versions that read videos with Exiv2 indexed some as GeoVideo, with no source of flight data
    TEST(VideoIndex, aGeoVideoOfAnOldIndexIsBuiltOnceItIsReadAgain)
    {
        Dataset d(TEST_NAME);
        mp4::write(d.path("a.mp4"), video("+45.4977+009.1180/"));
        d.add("a.mp4");
        // An entry of a listing without details has no properties: they are read from the index
        Entry summary = d.entry("a.mp4");
        summary.properties = nullptr;
        EXPECT_TRUE(resolveBuildTarget(d.db.get(), summary).has_value());

        d.db->exec("UPDATE entries SET properties = '{\"captureTime\":1739565559000.0}' WHERE path = 'a.mp4'");
        ASSERT_EQ(d.entry("a.mp4").type, EntryType::GeoVideo);
        EXPECT_FALSE(isBuildable(d.db.get(), "a.mp4"));
        EXPECT_FALSE(resolveBuildTarget(d.db.get(), summary).has_value());

        rescanIndex(d.db.get(), RescanScope{});
        EXPECT_TRUE(isBuildable(d.db.get(), "a.mp4"));
        build(d.db.get(), "a.mp4", "");
        EXPECT_EQ(d.geometryOfTrack("a.mp4"), "Point");
    }

    TEST(VideoIndex, aSubtitleFileThatArrivesDuringABuildIsNotLost)
    {
        Dataset d(TEST_NAME);
        mp4::write(d.path("a.mp4"), video("+45.4977+009.1180/"));
        d.add("a.mp4");
        ASSERT_EQ(telemetryOf(d.entry("a.mp4")), "location");

        bool arrived = false;
        setBeforePublishHookForTesting([&](int)
        {
            if (arrived)
                return;
            arrived = true;
            d.write("a.srt", kSubtitles);
            d.add("a.srt");
        });
        build(d.db.get(), "a.mp4", "");
        setBeforePublishHookForTesting(nullptr);
        ASSERT_TRUE(arrived);

        // The build that ran was that of the start position, in a folder of its own: the track of
        // the subtitle file is still to build
        ASSERT_EQ(telemetryOf(d.entry("a.mp4")), "srt");
        EXPECT_FALSE(isBuildComplete(d.db.get(), "a.mp4"));
        build(d.db.get(), "a.mp4", "");
        EXPECT_EQ(d.geometryOfTrack("a.mp4"), "LineString");
    }

    TEST(VideoIndex, onlyAVideoThatKeepsAPictureHasAThumbnail)
    {
        Dataset d(TEST_NAME);
        testutils::writeJpeg(d.path("picture.jpg"), 64, 36);
        std::ifstream picture(d.path("picture.jpg"), std::ios::binary);
        mp4::Movie covered = video();
        covered.cover = std::string(std::istreambuf_iterator<char>(picture), std::istreambuf_iterator<char>());
        mp4::write(d.path("covered.mp4"), covered);
        mp4::write(d.path("bare.mp4"), video());
        d.add("covered.mp4");
        d.add("bare.mp4");

        for (const char *name : {"covered.mp4", "bare.mp4"})
        {
            SCOPED_TRACE(name);
            const bool hasCover = std::string(name) == "covered.mp4";
            EXPECT_EQ(d.entry(name).properties.value("hasCover", !hasCover), hasCover);
            const json item = generateStacData(d.root.string(), name);
            EXPECT_EQ(item.at("assets").contains("thumbnail"), hasCover) << item.dump();
        }

        // Among many files a video without a picture is skipped, asked for alone it fails
        std::vector<fs::path> made;
        generateThumbs({d.path("covered.mp4").string(), d.path("bare.mp4").string()}, d.path("thumbs"), 64, false,
                       [&made](const fs::path &thumbnail) { made.push_back(thumbnail.filename()); }, false);
        EXPECT_EQ(made, std::vector<fs::path>{"covered.webp"});
        EXPECT_THROW(generateThumbs({d.path("bare.mp4").string()}, d.path("bare.webp"), 64, false, nullptr, false),
                     raster::InvalidContentException);
    }

    TEST(VideoIndex, aVideoThatCannotBeReadOrWhoseFlightDataCannotSaysWhy)
    {
        Dataset d(TEST_NAME);
        // A recording that was cut before its moov box, which comes last
        const std::string whole = mp4::build(video("+45.4977+009.1180/"));
        d.write("cut.mp4", whole.substr(0, whole.find("moov") - 4));
        // A flight data track none of whose samples can be decoded
        mp4::Movie damaged = video();
        damaged.tracks.push_back(mp4::dataTrack("djmd", "meta", "DJI meta", {std::string(16, '\xff')}));
        mp4::write(d.path("damaged.mp4"), damaged);

        for (const auto &[name, code, start] :
             {std::tuple{"cut.mp4", "video-not-read", "video not read: "},
              std::tuple{"damaged.mp4", "video-telemetry-unreadable", "telemetry not read: djmd: "}})
        {
            SCOPED_TRACE(name);
            d.add(name);
            const Entry e = d.entry(name);
            EXPECT_EQ(e.type, EntryType::Video);
            EXPECT_EQ(e.properties.value("warningCode", ""), code);
            const std::string warning = e.properties.value("warning", "");
            EXPECT_EQ(warning.rfind(start, 0), 0u) << warning;
            EXPECT_EQ(warning.find(d.root.string()), std::string::npos) << warning;
        }
        EXPECT_EQ(d.entry("cut.mp4").properties.value("hasCover", true), false);
        // What could be read of the other one is there
        EXPECT_EQ(d.entry("damaged.mp4").properties.value("width", 0), 1920);
    }
} // namespace

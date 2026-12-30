/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include <algorithm>
#include <ctime>
#include <stdexcept>
#include <string>
#include <vector>

#include "bmff.h"
#include "gtest/gtest.h"
#include "mp4_builder.h"
#include "test.h"
#include "testarea.h"
#include "user_open_child.h"

namespace
{
    using namespace ddb;
    namespace mp4 = testutils::mp4;

    std::string text(const std::vector<uint8_t> &bytes)
    {
        return std::string(bytes.begin(), bytes.end());
    }

    std::string types(const std::vector<bmff::Box> &boxes)
    {
        std::string s;
        for (const auto &b : boxes)
            s += b.type + ' ';
        return s;
    }

    // Samples of sizes that all differ, each full of its own letter
    std::vector<std::string> letters(size_t count)
    {
        std::vector<std::string> samples;
        for (size_t i = 0; i < count; i++)
            samples.emplace_back(1 + i % 7, static_cast<char>('a' + i % 26));
        return samples;
    }

    TEST(Bmff, theHostDoesNotReadVideos)
    {
        TestArea ta(TEST_NAME);
        mp4::write(ta.getPath("a.mp4"), mp4::Movie{});
        EXPECT_THROW(bmff::Movie(ta.getPath("a.mp4")), std::logic_error);
    }

    USER_OPEN_TEST(Bmff, readsTheMovieAndItsTracks)
    {
        TestArea ta(TEST_NAME);
        mp4::Movie movie;
        movie.creationTime = 1700000000;
        movie.tracks = {mp4::videoTrack(30, 90, 1920, 1080, 90, "hvc1"),
                        mp4::dataTrack("djmd", "meta", "DJI meta", {"one", "three"}, 0.5),
                        mp4::dataTrack("text", "text", "DJI.Subtitle", {mp4::textSample("hello")})};
        movie.tracks[2].quickTimeName = true;
        movie.location = "+46.8391-091.9998/";
        movie.model = "FC6310R";
        movie.tool = "DJI M3T";
        movie.cover = "cover bytes";
        movie.thumbnail = "small";
        movie.quickTimeLocation = "+27.5916+086.5640+8850/";

        // The layouts of the top-level boxes
        const struct
        {
            const char *name;
            bool moovFirst;
            mp4::BoxSize mdat, moov;
            const char *boxes;
        } layouts[] = {
            {"moov at the end", false, mp4::BoxSize::Small, mp4::BoxSize::Small, "ftyp mdat moov "},
            {"moov first", true, mp4::BoxSize::Small, mp4::BoxSize::Small, "ftyp moov mdat "},
            {"64-bit sizes", false, mp4::BoxSize::Large, mp4::BoxSize::Large, "ftyp mdat moov "},
            {"mdat to the end", true, mp4::BoxSize::ToEnd, mp4::BoxSize::Small, "ftyp moov mdat "},
            {"moov to the end", false, mp4::BoxSize::Small, mp4::BoxSize::ToEnd, "ftyp mdat moov "},
        };
        for (const auto &layout : layouts)
        {
            SCOPED_TRACE(layout.name);
            movie.moovFirst = layout.moovFirst;
            movie.mdatSize = layout.mdat;
            movie.moovSize = layout.moov;
            mp4::write(ta.getPath("a.mp4"), movie);
            const bmff::Movie m(ta.getPath("a.mp4"));

            EXPECT_EQ(types(m.boxes()), layout.boxes);
            EXPECT_EQ(m.creationTime().value_or(0), 1700000000);
            EXPECT_DOUBLE_EQ(m.duration(), 3.0);
            ASSERT_EQ(m.tracks().size(), 3u);

            const bmff::Track *video = m.videoTrack();
            ASSERT_NE(video, nullptr);
            EXPECT_EQ(video->format, "hvc1");
            EXPECT_EQ(video->width, 1080u);
            EXPECT_EQ(video->height, 1920u);
            EXPECT_EQ(video->rotation, 90);
            EXPECT_EQ(video->sampleCount, 90u);
            EXPECT_DOUBLE_EQ(video->duration, 3.0);
            EXPECT_EQ(video->creationTime.value_or(0), 1700000000);

            const bmff::Track &data = m.tracks()[1];
            EXPECT_EQ(data.id, 2u);
            EXPECT_EQ(data.handler, "meta");
            EXPECT_EQ(data.handlerName, "DJI meta");
            EXPECT_EQ(data.format, "djmd");
            ASSERT_EQ(data.tableState, bmff::TableState::Ok) << data.tableError;
            ASSERT_EQ(data.sampleCount, 2u);
            EXPECT_EQ(text(m.readSample(data, 1, 100)), "three");
            EXPECT_DOUBLE_EQ(data.sample(1).mediaTime, 0.5);
            EXPECT_THROW(data.sample(2), bmff::BmffException);
            EXPECT_THROW(m.readSample(data, 1, 4), bmff::BmffException); // over the limit of the caller

            EXPECT_EQ(m.tracks()[2].handlerName, "DJI.Subtitle");
            EXPECT_EQ(text(m.readSample(m.tracks()[2], 0, 100)), mp4::textSample("hello"));

            const bmff::UserData &udta = m.userData();
            EXPECT_EQ(udta.location, movie.location);
            EXPECT_EQ(udta.quickTimeLocation, movie.quickTimeLocation);
            EXPECT_EQ(udta.model, "FC6310R");
            EXPECT_EQ(udta.tool, "DJI M3T");
            ASSERT_TRUE(udta.cover && udta.thumbnail);
            EXPECT_EQ(text(m.read(*udta.cover, 100)), "cover bytes");
            EXPECT_EQ(text(m.read(*udta.thumbnail, 100)), "small");
        }
    }

    // Every way the sample to chunk, size and offset tables can spell the same samples, on enough
    // samples to pass the points where the reader keeps its running totals
    USER_OPEN_TEST(Bmff, findsEverySampleWhateverTheTables)
    {
        TestArea ta(TEST_NAME);
        const struct
        {
            const char *name;
            uint32_t samplesPerChunk;
            bool co64, constantSize, varyingDurations;
        } rows[] = {
            {"one sample per chunk", 1, false, false, false},
            {"all in one chunk", 1000, false, false, false},
            {"chunks of 7 with a short one", 7, true, false, true},
            {"one size for all", 3, false, true, false},
        };
        for (const auto &row : rows)
        {
            SCOPED_TRACE(row.name);
            mp4::Track t = mp4::dataTrack("djmd", "meta", "DJI meta", letters(500), 0.1);
            if (row.constantSize)
                for (auto &s : t.samples)
                    s.resize(3, s.front());
            if (row.varyingDurations) // one run of the time table per sample
                for (size_t i = 0; i < t.samples.size(); i++)
                    t.sampleDurations.push_back(1000 + static_cast<uint32_t>(i % 2));
            t.samplesPerChunk = row.samplesPerChunk;
            t.co64 = row.co64;
            t.constantSampleSize = row.constantSize;
            mp4::Movie movie;
            movie.tracks = {t};
            mp4::write(ta.getPath("a.mp4"), movie);

            const bmff::Movie m(ta.getPath("a.mp4"));
            const bmff::Track &track = m.tracks().at(0);
            ASSERT_EQ(track.tableState, bmff::TableState::Ok) << track.tableError;
            uint64_t time = 0;
            for (uint32_t i = 0; i < t.samples.size(); i++)
            {
                ASSERT_EQ(text(m.readSample(track, i, 100)), t.samples[i]) << "sample " << i;
                ASSERT_DOUBLE_EQ(track.sample(i).mediaTime, static_cast<double>(time) / t.timescale) << i;
                time += row.varyingDurations ? t.sampleDurations[i] : t.sampleDuration;
            }
        }
    }

    USER_OPEN_TEST(Bmff, mapsTheEditListToPresentationTime)
    {
        TestArea ta(TEST_NAME);
        // Movie timescale 1000, track timescale 30000: samples at 0, 1, 2 s of media time
        const struct
        {
            const char *name;
            std::vector<mp4::Edit> edits;
            std::vector<int32_t> composition;
            bool mapped;
            double second; // presentation time of the second sample
        } rows[] = {
            {"no edit list", {}, {}, true, 1},
            {"empty list entry of no edit", {{2500, -1}}, {}, true, 3.5},
            {"empty edit then the media", {{500, -1}, {3000, 0}}, {}, true, 1.5},
            {"one media edit shifts", {{3000, 6000}}, {}, true, 0.8},
            {"composition offsets", {{3000, 3000}}, {3000, 3000, -3000}, true, 1.0},
            {"two media edits", {{1000, 0}, {1000, 30000}}, {}, false, 1},
            {"another rate", {{3000, 0, 2}}, {}, false, 1},
        };
        for (const auto &row : rows)
        {
            SCOPED_TRACE(row.name);
            mp4::Movie movie;
            movie.tracks = {mp4::dataTrack("djmd", "meta", "DJI meta", {"a", "b", "c"}, 1)};
            movie.tracks[0].edits = row.edits;
            movie.tracks[0].compositionOffsets = row.composition;
            mp4::write(ta.getPath("a.mp4"), movie);

            const bmff::Movie m(ta.getPath("a.mp4"));
            const bmff::Track &track = m.tracks().at(0);
            EXPECT_EQ(track.timeMapped, row.mapped);
            EXPECT_DOUBLE_EQ(track.presentationTime(track.sample(1).mediaTime), row.second);
        }
    }

    // A crafted file names many keys and holds many items: a search of the items for each key takes
    // the reader minutes of cpu time, one pass over both a fraction of a second
    USER_OPEN_TEST(Bmff, readsManyLocationKeysInOnePass)
    {
        TestArea ta(TEST_NAME);
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 4)};
        movie.quickTimeItems.assign(200000, {"location", "Rome"});
        movie.quickTimeLocation = "+46.8391-091.9998/";
        mp4::write(ta.getPath("a.mp4"), movie);

        const std::clock_t start = std::clock();
        const bmff::Movie m(ta.getPath("a.mp4"));
        EXPECT_LT(static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC, 10.0);
        EXPECT_EQ(m.userData().quickTimeLocation, movie.quickTimeLocation);
    }

    // What makes the whole file unreadable, and what only costs a track or a value
    USER_OPEN_TEST(Bmff, tellsWhatItCannotReadFromWhatIsAbsent)
    {
        TestArea ta(TEST_NAME);
        mp4::Movie movie;
        movie.tracks = {mp4::videoTrack(30, 4), mp4::dataTrack("djmd", "meta", "DJI meta", {"aa", "bb"})};
        movie.location = "+46.8391-091.9998/";
        const std::string good = mp4::build(movie);
        const size_t moov = good.find("moov") - 4;

        const auto open = [&](const std::string &bytes) {
            mp4::writeBytes(ta.getPath("a.mp4"), bytes);
            return bmff::Movie(ta.getPath("a.mp4"));
        };
        // Sets the 32 bits that follow the nth occurrence of a box type, past skip bytes
        const auto patched = [&](const std::string &type, int nth, size_t skip, uint32_t value) {
            size_t at = good.find(type);
            for (int i = 0; i < nth; i++)
                at = good.find(type, at + 1);
            std::string bytes = good;
            bytes.replace(at + 4 + skip, 4, mp4::be32(value));
            return bytes;
        };

        mp4::Movie tooMany;
        tooMany.tracks.assign(bmff::kMaxTracks + 1, mp4::dataTrack("djmd", "meta", "", {"a"}));

        std::string tooLarge = good.substr(0, moov) + mp4::be32(1) + "moov" + mp4::be64(bmff::kMaxMoovBytes + 17);
        const size_t head = tooLarge.size();
        tooLarge.resize(head + bmff::kMaxMoovBytes + 1);

        const std::pair<const char *, std::string> refused[] = {
            {"empty", ""},
            {"not a video", "just some text, long enough to look like a box"},
            {"cut before moov", good.substr(0, moov)},
            {"cut inside moov", good.substr(0, good.size() - 10)},
            {"broken box inside moov", patched("mvhd", 0, 0, 0).replace(moov + 8, 4, mp4::be32(3))},
            {"moov over the limit", tooLarge},
            {"too many tracks", mp4::build(tooMany)},
        };
        for (const auto &[name, bytes] : refused)
        {
            SCOPED_TRACE(name);
            EXPECT_THROW(open(bytes), bmff::BmffException);
        }

        // The sample tables of the second track, damaged: the file and the other track stay
        const struct
        {
            const char *name;
            std::string bytes;
            bmff::TableState state;
        } tables[] = {
            {"too many samples", patched("stsz", 1, 8, bmff::kMaxSamples + 1), bmff::TableState::OverLimit},
            {"more samples than sizes", patched("stsz", 1, 8, 1000), bmff::TableState::Unreadable},
            {"huge chunk count", patched("stco", 1, 4, 0xffffffff), bmff::TableState::Unreadable},
            {"chunk map from chunk 2", patched("stsc", 1, 8, 2), bmff::TableState::Unreadable},
            {"no sample per chunk", patched("stsc", 1, 12, 0), bmff::TableState::Unreadable},
            {"times for one sample", patched("stts", 1, 8, 1), bmff::TableState::Unreadable},
        };
        for (const auto &row : tables)
        {
            SCOPED_TRACE(row.name);
            const bmff::Movie m = open(row.bytes);
            ASSERT_EQ(m.tracks().size(), 2u);
            EXPECT_EQ(m.tracks()[0].tableState, bmff::TableState::Ok);
            EXPECT_EQ(m.tracks()[1].tableState, row.state);
            EXPECT_EQ(m.tracks()[1].format, "djmd");
            EXPECT_THROW(m.tracks()[1].sample(0), bmff::BmffException);
        }

        // An offset past the end of the file costs that sample alone
        const bmff::Movie far = open(patched("stco", 1, 8, 0xfffffff0));
        EXPECT_THROW(far.readSample(far.tracks()[1], 0, 100), bmff::BmffException);
        EXPECT_EQ(text(far.readSample(far.tracks()[1], 1, 100)), "bb");

        // A damaged optional box costs its own values alone
        const bmff::Movie noUserData = open(patched("udta", 0, 0, 3));
        EXPECT_TRUE(noUserData.userData().location.empty());
        EXPECT_EQ(noUserData.tracks().size(), 2u);
    }
}

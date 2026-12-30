/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The readers of videos on damaged files

#include <string>
#include <vector>

#include "djmd_builder.h"
#include "gtest/gtest.h"
#include "mp4_builder.h"
#include "test.h"
#include "testarea.h"
#include "user_open_child.h"
#include "video_mutations.h"

namespace
{
    using namespace testutils::djmd;
    namespace mp4 = testutils::mp4;

    USER_OPEN_TEST(videoMutation, readsOrRefusesDamagedFiles)
    {
        TestArea ta(TEST_NAME, true);

        std::vector<std::string> samples{
            clipSample("dvtm_wm265t.proto", "DJI M3T", sample({drone(Gps()), gimbal()}))};
        for (int i = 0; i < 5; i++)
            samples.push_back(sample({drone(Gps()), gimbal()}));
        const std::string caption = mp4::textSample("[latitude: 46.0] [longitude: 10.0] [abs_alt: 110.0]");
        const std::string picture("\xff\xd8\xff\xc0\x00\x0b\x08\x00\x5a\x00\xa0\x01\x01\x11\x00\xff\xd9", 17);

        mp4::Movie movie;
        movie.creationTime = 1739565559;
        movie.tracks = {mp4::videoTrack(30, 6, 1920, 1080, 90),
                        mp4::dataTrack("djmd", "meta", "DJI meta", samples, 0.5),
                        mp4::dataTrack("tx3g", "sbtl", "DJI.Subtitle", {caption, caption, caption}),
                        mp4::dataTrack("priv", "meta", "DJI.Meta", {std::string(56, 'h') + picture})};
        movie.tracks[1].edits = {{100, -1, 1}, {3000, 0, 1}};
        movie.tracks[1].compositionOffsets.assign(samples.size(), 10);
        movie.tracks[2].co64 = true;
        movie.tracks[2].samplesPerChunk = 2;
        movie.location = "+46.8391-091.9998+25.7/";
        movie.quickTimeLocation = "+46.8391-091.9998/";
        movie.tool = "DJI M3T";
        movie.cover = picture;
        movie.thumbnail = picture;

        const fs::path video = ta.getPath("a.mp4");
        const fs::path srt = ta.getPath("a.srt");
        mp4::write(video, movie);
        mp4::writeBytes(srt, "1\n00:00:00,000 --> 00:00:00,033\n[latitude: 47.0] [longitude: 11.0]\n\n"
                             "2\n00:00:01,500 --> 00:00:01,533\nGPS(11.0,47.0,12) BAROMETER:1.9\n\n");

        testutils::mutateVideo(video, srt, 600);
    }
} // namespace

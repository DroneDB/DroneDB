/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include <string>

#include "bmff.h"
#include "gtest/gtest.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "user_open_child.h"

namespace
{
    using namespace ddb;

    // The reader on the files of real drones
    TEST(BmffSamples, readsTheTracksAndUserDataOfDroneVideos)
    {
        struct Row
        {
            const char *file;
            const char *format; // of the flight data track
            uint32_t samples;
            double lastTime;    // presentation time of its last sample
            const char *location;
            const char *model;
            const char *tool;
            bool pictures;      // covr and tnal
        };
        const Row rows[] = {
            {"DJI_20250214223919_0002_T.MP4", "djmd", 1306, 43.5435, "", "", "DJI M3T", true},
            {"p4rtk.MOV", "text", 254, 253.0, "+37.455979+126.952051+16.100", "FC6310R", "", false},
            {"DJI_0100.MP4", "djmd", 40, -1, "", "", "DJIMavic3", true},
            {"DJI_20250821121352_0001_S.MP4", "tx3g", 300, 9.976633, "", "", "DJI DJI Matrice 4T", true},
        };

        TestArea ta(TEST_NAME);
        std::vector<fs::path> files;
        for (const Row &row : rows)
            files.push_back(ta.downloadTestAsset(testDataUrl(std::string("video/") + row.file), row.file));

        testutils::runWithUserFileOpens([&] {
            for (size_t i = 0; i < files.size(); i++)
            {
                const Row &row = rows[i];
                SCOPED_TRACE(row.file);
                const bmff::Movie movie(files[i]);

                const bmff::Track *track = nullptr;
                for (const auto &t : movie.tracks())
                    if (t.format == row.format)
                        track = &t;
                ASSERT_NE(track, nullptr);
                ASSERT_EQ(track->tableState, bmff::TableState::Ok) << track->tableError;
                ASSERT_EQ(track->sampleCount, row.samples);
                EXPECT_TRUE(track->timeMapped);
                // Every sample is where the tables say
                for (uint32_t s = 0; s < track->sampleCount; s++)
                    ASSERT_FALSE(movie.readSample(*track, s, 64 * 1024).empty()) << "sample " << s;
                if (row.lastTime >= 0)
                {
                    const double last = track->presentationTime(track->sample(row.samples - 1).mediaTime);
                    EXPECT_NEAR(last, row.lastTime, 1e-4);
                }

                ASSERT_NE(movie.videoTrack(), nullptr);
                EXPECT_GT(movie.videoTrack()->width, 0u);
                EXPECT_TRUE(movie.creationTime().has_value());

                const bmff::UserData &udta = movie.userData();
                EXPECT_EQ(udta.location, row.location);
                EXPECT_EQ(udta.model, row.model);
                EXPECT_EQ(udta.tool, row.tool);
                ASSERT_EQ(udta.cover.has_value(), row.pictures);
                ASSERT_EQ(udta.thumbnail.has_value(), row.pictures);
                if (row.pictures)
                {
                    for (const auto &span : {*udta.cover, *udta.thumbnail})
                    {
                        const auto jpeg = movie.read(span, bmff::kMaxCoverBytes);
                        ASSERT_GE(jpeg.size(), 2u);
                        EXPECT_EQ(jpeg[0], 0xff);
                        EXPECT_EQ(jpeg[1], 0xd8);
                    }
                }
            }
        });
    }
}

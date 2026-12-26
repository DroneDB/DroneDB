/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef VIDEO_MUTATIONS_H
#define VIDEO_MUTATIONS_H

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "exceptions.h"
#include "fs.h"
#include "gtest/gtest.h"
#include "mp4_builder.h"
#include "video_metadata.h"
#include "video_track.h"

// Damages a video (and the subtitle file next to it) in a deterministic way and reads each result
// with every function that parses it. A damaged file is refused with an AppException or read for
// what it still states: anything else (a crash, another exception, a sanitizer report) fails.
namespace testutils
{
    // Everything that parses the files; the refusals of each step do not stop the other ones
    inline void readAllOfVideo(const fs::path &video, const std::optional<fs::path> &srt)
    {
        const auto attempt = [](const std::function<void()> &step) {
            try
            {
                step();
            }
            catch (const ddb::AppException &)
            {
            }
        };

        attempt([&] { ddb::detectTelemetry(ddb::readVideoInfo(video), srt); });
        for (const char *source : {ddb::telemetry_source::kDjmd, ddb::telemetry_source::kSubtitle,
                                   ddb::telemetry_source::kSrt})
            attempt([&] {
                const ddb::Telemetry t = ddb::readTelemetry(video, srt, source, ddb::kMaxTrackRateHz);
                ddb::videoTrackGeoJson(t);
            });
        attempt([&] { ddb::readVideoCover(video, 512); });
    }

    // Where the boxes of the file start: the containers on the paths the reader follows
    inline std::vector<std::size_t> boxOffsets(const std::string &bytes)
    {
        std::vector<std::size_t> offsets;
        const std::function<void(std::size_t, std::size_t)> walk = [&](std::size_t pos, std::size_t end) {
            const auto number = [&bytes](std::size_t at, int size) {
                std::uint64_t value = 0;
                for (int i = 0; i < size; i++)
                    value = value << 8 | static_cast<std::uint8_t>(bytes[at + i]);
                return value;
            };
            while (pos + 8 <= end)
            {
                std::uint64_t size = number(pos, 4);
                const std::string type = bytes.substr(pos + 4, 4);
                std::size_t header = 8;
                if (size == 1 && pos + 16 <= end)
                {
                    size = number(pos + 8, 8);
                    header = 16;
                }
                else if (size == 0)
                    size = end - pos;
                if (size < header || size > end - pos)
                    return;
                offsets.push_back(pos);
                for (const char *container : {"moov", "trak", "edts", "mdia", "minf", "stbl", "udta", "ilst"})
                    if (type == container)
                        walk(pos + header, pos + size);
                if (type == "meta") // a full box in MP4
                    walk(pos + header + 4, pos + size);
                pos += static_cast<std::size_t>(size);
            }
        };
        walk(0, bytes.size());
        return offsets;
    }

    // Box sizes and the first words of each box (the counts and sizes of the tables) set to 0, 1
    // and the largest value; the file cut at every box; `flips` rounds of random bit flips in the
    // boxes, the samples and the subtitle file
    inline void mutateVideo(const fs::path &video, const std::optional<fs::path> &srt, int flips)
    {
        const auto load = [](const fs::path &p) {
            std::ifstream in(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const std::string original = load(video);
        const std::vector<std::size_t> boxes = boxOffsets(original);
        ASSERT_FALSE(boxes.empty());

        // Writes bytes of the file in place, and puts the original ones back after the reads
        const auto patched = [&](std::size_t offset, const std::string &bytes) {
            const auto put = [&](const std::string &value) {
                std::fstream out(video, std::ios::binary | std::ios::in | std::ios::out);
                out.seekp(static_cast<std::streamoff>(offset));
                out.write(value.data(), static_cast<std::streamsize>(value.size()));
            };
            put(bytes);
            readAllOfVideo(video, srt);
            put(original.substr(offset, bytes.size()));
        };

        for (const std::size_t box : boxes)
            // size, version and flags, then the next words
            for (const std::size_t field : {0u, 8u, 12u, 16u, 20u})
                if (box + field + 4 <= original.size())
                    for (const std::uint32_t value : {0u, 1u, 0xffffffffu})
                        patched(box + field, mp4::be32(value));

        for (const std::size_t box : boxes)
            for (const std::size_t cut : {box, box + 8, box + 20})
                if (cut < original.size())
                {
                    mp4::writeBytes(video, original.substr(0, cut));
                    readAllOfVideo(video, srt);
                }
        mp4::writeBytes(video, original);

        const std::string subtitles = srt ? load(*srt) : std::string();
        std::mt19937 random(20261226); // the same damage in every run
        const auto below = [&random](std::size_t limit) { return static_cast<std::size_t>(random() % limit); };
        for (int round = 0; round < flips; round++)
        {
            std::string bytes = original;
            for (std::size_t i = 0, count = 1 + below(8); i < count; i++)
            {
                // Mostly in the boxes, which follow one another from the first of them on
                const std::size_t box = boxes[below(boxes.size())];
                const std::size_t at =
                    round % 4 == 0 ? below(bytes.size()) : std::min(box + below(64), bytes.size() - 1);
                bytes[at] = static_cast<char>(bytes[at] ^ (1 << below(8)));
            }
            mp4::writeBytes(video, bytes);
            if (!subtitles.empty())
            {
                std::string damaged = subtitles;
                for (std::size_t i = 0, count = 1 + below(8); i < count; i++)
                {
                    const std::size_t at = below(damaged.size());
                    damaged[at] = static_cast<char>(damaged[at] ^ (1 << below(8)));
                }
                mp4::writeBytes(*srt, round % 7 == 0 ? damaged.substr(0, below(damaged.size())) : damaged);
            }
            readAllOfVideo(video, srt);
        }
        mp4::writeBytes(video, original);
    }
} // namespace testutils

#endif // VIDEO_MUTATIONS_H

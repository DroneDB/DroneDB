/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <cmath>
#include <vector>

#include "dji_telemetry.h"
#include "gtest/gtest.h"

namespace
{
    using namespace ddb;

    constexpr double kMetresPerDegree = 111320.0; // of latitude

    // A fix at time t, `metres` north of the start of the flight
    TelemetrySample at(double t, double metres)
    {
        TelemetrySample sample;
        sample.t = t;
        sample.lat = 45.0 + metres / kMetresPerDegree;
        sample.lon = 9.0;
        return sample;
    }

    // Frames at `rate` per second from `from` to `to` seconds, flying north at 10 m/s
    std::vector<TelemetrySample> flight(double from, double to, double rate = 30.0)
    {
        std::vector<TelemetrySample> samples;
        for (int i = static_cast<int>(std::lround(from * rate)); i < std::lround(to * rate); i++)
            samples.push_back(at(i / rate, 10.0 * i / rate));
        return samples;
    }

    TEST(glitchGate, keepsAPositionThatIsRepeatedAndThenJumps)
    {
        // 10 m/s, written as a step of 2.5 m every quarter of second: 75 m/s from one frame to
        // the next
        std::vector<TelemetrySample> samples;
        for (int i = 0; i < 300; i++)
            samples.push_back(at(i / 30.0, 2.5 * ((i * 4) / 30)));

        const GatedTrack track = gateGlitches(samples);
        EXPECT_EQ(track.samples.size(), samples.size());
        EXPECT_EQ(track.dropped, 0u);
    }

    TEST(glitchGate, dropsAJumpUntilTheDistanceFitsTheTime)
    {
        std::vector<TelemetrySample> samples = flight(0, 15);
        // One wrong frame, then an offset of 300 m that stays
        samples[100].lat += 500 / kMetresPerDegree;
        for (std::size_t i = 150; i < samples.size(); i++)
            samples[i].lat += 300 / kMetresPerDegree;

        const GatedTrack track = gateGlitches(samples);
        EXPECT_GT(track.dropped, 1u);
        EXPECT_EQ(track.samples.size() + track.dropped, samples.size());
        // The offset is followed once 60 m/s reaches it, about 6 s later
        EXPECT_DOUBLE_EQ(track.samples.back().t, samples.back().t);
        for (const TelemetrySample &kept : track.samples)
            EXPECT_TRUE(kept.t < 5.0 || kept.t > 10.0) << kept.t;
    }

    TEST(glitchGate, skipsAGlitchThatIsTheFirstFix)
    {
        // 300 m off at the start of 40 s: a fix far later in the clip would be within 60 m/s
        std::vector<TelemetrySample> samples = flight(0, 40);
        samples[0].lat += 300 / kMetresPerDegree;

        std::vector<double> kept;
        GlitchGate gate([&kept](const TelemetrySample &fix) { kept.push_back(fix.t); });
        std::size_t pushed = 0;
        while (kept.empty() && pushed < samples.size())
            gate.push(samples[pushed++]);

        // Decided as soon as a fix 1 s after the first good one is there
        ASSERT_FALSE(kept.empty());
        EXPECT_DOUBLE_EQ(kept.front(), samples[1].t);
        EXPECT_EQ(pushed, 32u);
        EXPECT_EQ(gate.dropped(), 1u);

        const GatedTrack track = gateGlitches(samples);
        EXPECT_DOUBLE_EQ(track.samples.front().t, samples[1].t);
        EXPECT_EQ(track.samples.size(), samples.size() - 1);
    }

    TEST(glitchGate, keepsTheFirstFixWhenNoneComesAWindowLater)
    {
        const GatedTrack shortClip = gateGlitches({at(0, 0), at(0.5, 300)});
        ASSERT_EQ(shortClip.samples.size(), 1u);
        EXPECT_DOUBLE_EQ(shortClip.samples.front().t, 0.0);
        EXPECT_EQ(shortClip.dropped, 1u);

        EXPECT_EQ(gateGlitches({at(0, 0)}).samples.size(), 1u);
        EXPECT_TRUE(gateGlitches({}).samples.empty());
    }

    TEST(decimateTrack, keepsTheRateAndBothEnds)
    {
        // 30 per second to 10: every third frame, and the last one
        const auto frames = flight(0, 2);
        const auto kept = decimateTrack(frames, 10.0);
        ASSERT_EQ(kept.size(), 21u);
        for (std::size_t i = 0; i < 20; i++)
            EXPECT_DOUBLE_EQ(kept[i].t, frames[i * 3].t);
        EXPECT_DOUBLE_EQ(kept.back().t, frames.back().t);

        // A track already on the grid passes as it is
        const auto grid = flight(0, 2, 10.0);
        EXPECT_EQ(decimateTrack(grid, 10.0).size(), grid.size());

        // Cues with the same time stamp give one sample: the times of a track increase
        const auto same = decimateTrack({at(0, 0), at(0, 1), at(1, 10), at(1, 11)}, 10.0);
        ASSERT_EQ(same.size(), 2u);
        EXPECT_DOUBLE_EQ(same[1].t, 1.0);
        EXPECT_TRUE(decimateTrack({}, 10.0).empty());
    }
} // namespace

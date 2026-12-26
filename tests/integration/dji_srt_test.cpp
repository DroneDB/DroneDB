/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The SRT files of DJI drones: the captions of each family and the glitches of real flights

#include <string>
#include <vector>

#include "dji_telemetry.h"
#include "gtest/gtest.h"
#include "mathutil.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "user_open_child.h"

namespace
{
    using namespace ddb;

    struct Flight
    {
        std::size_t cues = 0;
        std::vector<TelemetrySample> fixes;
        GatedTrack track;
    };

    Flight readFlight(TestArea &ta, const std::string &name)
    {
        Flight flight;
        readSrtSidecar(ta.downloadTestAsset(testDataUrl("video/" + name), name),
                       [&flight](const DecodedTelemetry &cue)
                       {
                           EXPECT_NE(cue.status, TelemetryStatus::Damaged) << cue.sample.t;
                           ++flight.cues;
                           if (cue.status == TelemetryStatus::Fix)
                               flight.fixes.push_back(cue.sample);
                           return true;
                       });
        flight.track = gateGlitches(flight.fixes);
        return flight;
    }

    USER_OPEN_TEST(djiSrt, fixesAndGlitchesOfRealFiles)
    {
        TestArea ta(TEST_NAME, true);
        struct Case
        {
            const char *file;
            std::size_t fixes;
            std::size_t dropped;
        };
        const Case cases[] = {{"m2zoom.SRT", 7113, 0},
                              {"mavic_2pro_new.SRT", 8952, 248},
                              {"matrice_300.srt", 381, 0},
                              {"mix_p4rtk_mavic2pro.srt", 12, 6},
                              {"p4_rtk.SRT", 55, 0},
                              {"neo2_clip_nogps.SRT", 3, 0},
                              {"mavic_2_style.SRT", 0, 0},
                              {"avata2_clip.SRT", 0, 0}};

        for (const Case &c : cases)
        {
            SCOPED_TRACE(c.file);
            const Flight flight = readFlight(ta, c.file);
            EXPECT_EQ(flight.fixes.size(), c.fixes);
            EXPECT_EQ(flight.track.dropped, c.dropped);
            EXPECT_EQ(flight.track.samples.size(), c.fixes - c.dropped);
        }
        EXPECT_EQ(readFlight(ta, "neo2_clip_nogps.SRT").cues, 6u);
    }

    USER_OPEN_TEST(djiSrt, latitudeFirstAndBarometerOfTheM300)
    {
        TestArea ta(TEST_NAME, true);
        const Flight flight = readFlight(ta, "matrice_300.srt");
        ASSERT_FALSE(flight.fixes.empty());
        const TelemetrySample &first = flight.fixes.front();
        EXPECT_DOUBLE_EQ(first.lat, 36.6146);
        EXPECT_DOUBLE_EQ(first.lon, -6.112);
        EXPECT_EQ(first.relAlt, 0.3);
        EXPECT_FALSE(first.absAlt);
        EXPECT_EQ(first.altitudeKind, AltitudeKind::AboveTakeoff);
    }

    USER_OPEN_TEST(djiSrt, theTrackOfAFlightWithJumpsHasNoImpossibleStep)
    {
        TestArea ta(TEST_NAME, true);
        const auto samples = readFlight(ta, "mavic_2pro_new.SRT").track.samples;
        ASSERT_FALSE(samples.empty());

        int gaps = 0;
        std::size_t older = 0; // the last sample at least 1 s before the current one
        for (std::size_t i = 1; i < samples.size(); i++)
        {
            const TelemetrySample &sample = samples[i];
            if (sample.t - samples[i - 1].t > 3.0)
                ++gaps;
            while (older + 1 < i && sample.t - samples[older + 1].t >= 1.0)
                ++older;
            const double seconds = std::max(sample.t - samples[older].t, 1.0);
            ASSERT_LE(haversineMeters(samples[older].lon, samples[older].lat, sample.lon,
                                      sample.lat),
                      kGateMaxSpeed * seconds)
                << sample.t;
        }
        EXPECT_EQ(gaps, 2);
    }
} // namespace

/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include <optional>
#include <string>

#include "gtest/gtest.h"
#include "iso6709.h"

namespace
{
    using namespace ddb;
    using namespace std::string_literals;

    struct Row
    {
        std::string text;
        bool parsed;
        double latitude;
        double longitude;
        std::optional<double> altitude;
    };

    TEST(Iso6709, theFormsOfVideoFiles)
    {
        const Row rows[] = {
            // DJI QuickTime, with and without the final '/'
            {"+37.455979+126.952051+16.100", true, 37.455979, 126.952051, 16.1},
            {"+46.8391-091.9998/", true, 46.8391, -91.9998, std::nullopt},
            {"-33.8688+151.2093+58.0/", true, -33.8688, 151.2093, 58.0},
            // No altitude and a NUL at the end
            {"+55.413910+025.385668\0"s, true, 55.41391, 25.385668, std::nullopt},
            // The XT2: the altitude follows the longitude with no sign
            {"+42.380394+141.0343930.000", true, 42.380394, 141.034393, std::nullopt},
            // The name of a reference system is not part of the altitude
            {"+27.5916+086.5640+8850CRSWGS_84/", true, 27.5916, 86.564, 8850.0},
            {"", false, 0, 0, std::nullopt},
            {"46.8+091.9", false, 0, 0, std::nullopt},
            {"+46.8/", false, 0, 0, std::nullopt},
            {"++091.9", false, 0, 0, std::nullopt},
            {"+" + std::string(400, '9') + "+1", false, 0, 0, std::nullopt},
        };
        for (const Row &row : rows)
        {
            SCOPED_TRACE(row.text);
            const auto position = parseIso6709(row.text);
            EXPECT_EQ(position.has_value(), row.parsed);
            if (!position || !row.parsed)
                continue;
            EXPECT_NEAR(position->latitude, row.latitude, 1e-7);
            EXPECT_NEAR(position->longitude, row.longitude, 1e-7);
            EXPECT_EQ(position->altitude.has_value(), row.altitude.has_value());
            if (position->altitude && row.altitude)
            {
                EXPECT_NEAR(*position->altitude, *row.altitude, 1e-9);
            }
        }
    }
}

/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The search of the images that see a place, on the images of a real flight (DJI_0018..DJI_0035) that the
// index holds with their footprints and cameras

#include <memory>
#include <string>
#include <vector>

#include "coverage.h"
#include "dbops.h"
#include "gtest/gtest.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"

namespace
{
    using namespace ddb;

    class CoverageFlight : public ::testing::Test
    {
    protected:
        std::unique_ptr<TestArea> ta;
        std::unique_ptr<Database> db;
        std::vector<Entry> entries;

        void SetUp() override
        {
            ta = std::make_unique<TestArea>(TEST_NAME, true);
            std::vector<std::string> files;
            for (int number = 18; number <= 35; number++)
            {
                const std::string name = "DJI_00" + std::to_string(number) + ".JPG";
                files.push_back(ta->downloadTestAsset(testDataUrl("images/" + name), name).string());
            }
            initIndex(ta->getFolder().string());
            db = open(ta->getFolder().string(), true);
            addToIndex(db.get(), files);

            for (const auto &name : imageNames())
            {
                auto entry = getEntry(db.get(), name);
                ASSERT_TRUE(entry.has_value()) << name;
                entries.push_back(std::move(*entry));
            }
            ASSERT_EQ(entries.size(), 18u);
        }

        static std::vector<std::string> imageNames()
        {
            std::vector<std::string> paths;
            for (int number = 18; number <= 35; number++)
                paths.push_back("DJI_00" + std::to_string(number) + ".JPG");
            return paths;
        }
    };

    // Every image intersects its own camera position: the camera of an image is at the middle of its footprint
    // for a nadir camera, so the image is the best for that point, and the pixel is near the middle of the image
    TEST_F(CoverageFlight, TheCameraPositionIsTheMiddleOfItsImage)
    {
        int nadir = 0;
        for (const auto &entry : entries)
        {
            if (entry.properties.value("cameraPitch", 0.0) > -89.0)
                continue;
            nadir++;
            const Point at = entry.point_geom.points.front();
            CoverageGeometry point;
            point.kind = CoverageGeometry::Kind::Point;
            point.parts.push_back({Point(at.x, at.y)});

            const auto matches = findCoverage(db.get(), point, {});
            ASSERT_FALSE(matches.empty()) << entry.path;
            EXPECT_EQ(matches.front().path, entry.path);
            EXPECT_LT(matches.front().score, 0.05) << entry.path;
            ASSERT_TRUE(matches.front().pixel.has_value()) << entry.path;
            const int width = entry.properties["width"].get<int>();
            const int height = entry.properties["height"].get<int>();
            // The camera sits at a position that the index keeps to 0.1 m
            EXPECT_NEAR(matches.front().pixel->first, width / 2.0, width * 0.02) << entry.path;
            EXPECT_NEAR(matches.front().pixel->second, height / 2.0, height * 0.02) << entry.path;
        }
        EXPECT_GT(nadir, 0);
    }
}

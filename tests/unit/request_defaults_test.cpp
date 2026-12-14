/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The library reports the thumbnails it makes and prints none of them, and a row of the index
// parses into an entry.

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "entry.h"
#include "gtest/gtest.h"
#include "mio.h"
#include "raster_test_utils.h"
#include "test.h"
#include "testarea.h"
#include "thumbs.h"

namespace
{
    using namespace ddb;

    // Writing a thumbnail is not printing it: the CLI prints what the library reports
    TEST(RequestDefaults, GenerateThumbsReportsTheThumbnailsAndPrintsNothing)
    {
        TestArea ta(TEST_NAME, true);
        testutils::GeoRasterSpec spec;
        spec.width = spec.height = 64;
        const auto raster = testutils::createGeoRaster(ta.getPath("ortho.tif"), spec);

        std::ostringstream captured;
        std::streambuf *previous = std::cout.rdbuf(captured.rdbuf());
        std::vector<fs::path> reported;
        try
        {
            generateThumbs({io::toUtf8(raster)}, ta.getFolder("thumbs"), 32, false,
                           [&](const fs::path &thumb) { reported.push_back(thumb); });
        }
        catch (...)
        {
            std::cout.rdbuf(previous);
            throw;
        }
        std::cout.rdbuf(previous);

        EXPECT_TRUE(captured.str().empty()) << captured.str();
        ASSERT_EQ(reported.size(), 1u);
        EXPECT_TRUE(fs::exists(reported[0]));
        EXPECT_EQ(reported[0].extension(), ".webp");

        // Without a callback it just writes
        std::ostringstream again;
        previous = std::cout.rdbuf(again.rdbuf());
        generateThumbs({io::toUtf8(raster)}, ta.getFolder("thumbs2"), 32, false);
        std::cout.rdbuf(previous);
        EXPECT_TRUE(again.str().empty());
        EXPECT_TRUE(fs::exists(ta.getPath("thumbs2") / "ortho.webp"));
    }

    TEST(RequestDefaults, AnIndexRowParsesIntoAnEntry)
    {
        Entry::Row row;
        row.path = "a/b.jpg";
        row.hash = "abc";
        row.type = static_cast<int>(EntryType::GeoImage);
        row.propertiesJson = R"({"width":4,"height":3})";
        row.mtime = 1234;
        row.size = 99;
        row.depth = 1;
        row.pointCoordinatesJson = "[10.5,20.5,30]";
        row.polyCoordinatesJson = "[[[0,0],[1,0],[1,1],[0,0]]]";
        row.metaJson = R"({"title":{"id":"x","data":"t","mtime":1}})";

        Entry e;
        e.parseFields(row);
        EXPECT_EQ(e.path, "a/b.jpg");
        EXPECT_EQ(e.hash, "abc");
        EXPECT_EQ(e.type, EntryType::GeoImage);
        EXPECT_EQ(e.properties["width"], 4);
        EXPECT_EQ(e.mtime, 1234);
        EXPECT_EQ(e.size, 99u);
        EXPECT_EQ(e.depth, 1);
        EXPECT_FALSE(e.point_geom.empty());
        EXPECT_EQ(e.polygon_geom.size(), 4u);
        EXPECT_TRUE(e.meta.contains("title"));

        // The levels a row does not carry stay empty
        Entry summary;
        summary.parseFields(Entry::Row{"p", "h", static_cast<int>(EntryType::Generic), "{}", 1, 2, 0, "", "", ""});
        EXPECT_TRUE(summary.point_geom.empty());
        EXPECT_TRUE(summary.polygon_geom.empty());
    }
}

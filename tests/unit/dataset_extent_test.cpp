/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The spatial extent of a dataset: the box of the footprints and of the points of its entries. An image that
// has a position and no footprint (it looks near the horizon, or at the ground it is not above) is in it by
// its point.

#include <string>
#include <vector>

#include "database.h"
#include "gtest/gtest.h"
#include "json.h"
#include "test.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    void insertRow(Database *db, const std::string &path, const std::string &pointWkt, const std::string &polygonWkt)
    {
        auto q = db->query("INSERT INTO entries (path, hash, type, properties, mtime, size, depth, point_geom, polygon_geom) "
                           "VALUES (?, ?, 3, '{}', 0, 1, 0, " +
                           std::string(pointWkt.empty() ? "NULL" : "GeomFromText(?, 4326)") + ", " +
                           std::string(polygonWkt.empty() ? "NULL" : "GeomFromText(?, 4326)") + ")");
        int index = 1;
        q->bind(index++, path);
        q->bind(index++, path);
        if (!pointWkt.empty())
            q->bind(index++, pointWkt);
        if (!polygonWkt.empty())
            q->bind(index++, polygonWkt);
        q->execute();
    }

    TEST(DatasetExtent, isTheBoxOfTheFootprintsAndThePoints)
    {
        struct Image
        {
            std::string point, polygon;
        };
        struct Row
        {
            const char *name;
            std::vector<Image> images;
            std::vector<double> bbox;
        };
        const std::vector<Row> rows = {
            {"points only", {{"POINT Z (10.0 45.0 0)", ""}, {"POINT Z (10.5 45.25 0)", ""}}, {10.0, 45.0, 10.5, 45.25}},
            {"an image without a footprint beside one that has it",
             {{"POINT Z (10.0 45.0 0)", "POLYGON Z ((9.99 44.99 0, 9.99 45.01 0, 10.01 45.01 0, 10.01 44.99 0, 9.99 44.99 0))"},
              {"POINT Z (10.2 45.3 0)", ""}},
             {9.99, 44.99, 10.2, 45.3}},
            // An oblique camera is not above its footprint
            {"a point outside its footprint",
             {{"POINT Z (10.0 45.0 0)", "POLYGON Z ((10.1 45.1 0, 10.1 45.2 0, 10.2 45.2 0, 10.2 45.1 0, 10.1 45.1 0))"}},
             {10.0, 45.0, 10.2, 45.2}},
            // The empty box has the heights too
            {"nothing on the map", {{"", ""}}, {0.0, 0.0, 0.0, 0.0, 0.0, 0.0}},
        };
        for (const auto &row : rows)
        {
            SCOPED_TRACE(row.name);
            IndexFixture index(TEST_NAME);
            int n = 0;
            for (const auto &image : row.images)
                insertRow(index.db.get(), std::to_string(n++) + ".jpg", image.point, image.polygon);

            const json bbox = index.db->getExtent().at("spatial").at("bbox").at(0);
            ASSERT_EQ(bbox.size(), row.bbox.size());
            for (size_t i = 0; i < row.bbox.size(); i++)
                EXPECT_DOUBLE_EQ(bbox[i].get<double>(), row.bbox[i]) << "bbox[" << i << "]";
        }
    }
}

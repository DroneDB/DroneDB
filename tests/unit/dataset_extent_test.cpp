/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The spatial extent of a dataset: the box of the footprints and of the points of its entries. An image that
// has a position and no footprint (it looks near the horizon, or at the ground it is not above) is in it by
// its point.

#include <string>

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

    json bboxOf(Database *db)
    {
        return db->getExtent().at("spatial").at("bbox").at(0);
    }

    TEST(DatasetExtent, aDatasetOfPointsHasTheBoxOfThePoints)
    {
        IndexFixture index(TEST_NAME);
        insertRow(index.db.get(), "a.jpg", "POINT Z (10.0 45.0 0)", "");
        insertRow(index.db.get(), "b.jpg", "POINT Z (10.5 45.25 0)", "");

        const json bbox = bboxOf(index.db.get());
        EXPECT_DOUBLE_EQ(bbox[0].get<double>(), 10.0);
        EXPECT_DOUBLE_EQ(bbox[1].get<double>(), 45.0);
        EXPECT_DOUBLE_EQ(bbox[2].get<double>(), 10.5);
        EXPECT_DOUBLE_EQ(bbox[3].get<double>(), 45.25);
    }

    TEST(DatasetExtent, anImageWithoutFootprintIsInTheExtentOfOthersByItsPoint)
    {
        IndexFixture index(TEST_NAME);
        insertRow(index.db.get(), "footprint.jpg", "POINT Z (10.0 45.0 0)",
                  "POLYGON Z ((9.99 44.99 0, 9.99 45.01 0, 10.01 45.01 0, 10.01 44.99 0, 9.99 44.99 0))");
        insertRow(index.db.get(), "oblique.jpg", "POINT Z (10.2 45.3 0)", "");

        const json bbox = bboxOf(index.db.get());
        EXPECT_DOUBLE_EQ(bbox[0].get<double>(), 9.99);
        EXPECT_DOUBLE_EQ(bbox[1].get<double>(), 44.99);
        EXPECT_DOUBLE_EQ(bbox[2].get<double>(), 10.2);
        EXPECT_DOUBLE_EQ(bbox[3].get<double>(), 45.3);
    }

    TEST(DatasetExtent, thePointOfAnImageIsInTheExtentWhenItsFootprintIsNotAroundIt)
    {
        IndexFixture index(TEST_NAME);
        // An oblique camera is not above its footprint
        insertRow(index.db.get(), "oblique.jpg", "POINT Z (10.0 45.0 0)",
                  "POLYGON Z ((10.1 45.1 0, 10.1 45.2 0, 10.2 45.2 0, 10.2 45.1 0, 10.1 45.1 0))");

        const json bbox = bboxOf(index.db.get());
        EXPECT_DOUBLE_EQ(bbox[0].get<double>(), 10.0);
        EXPECT_DOUBLE_EQ(bbox[1].get<double>(), 45.0);
        EXPECT_DOUBLE_EQ(bbox[2].get<double>(), 10.2);
        EXPECT_DOUBLE_EQ(bbox[3].get<double>(), 45.2);
    }

    TEST(DatasetExtent, anIndexWithNothingOnTheMapHasAnEmptyBox)
    {
        IndexFixture index(TEST_NAME);
        insertRow(index.db.get(), "a.jpg", "", "");
        const json bbox = bboxOf(index.db.get());
        for (const auto &value : bbox)
            EXPECT_EQ(value.get<double>(), 0.0);
    }
}

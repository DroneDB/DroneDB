/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "build.h"
#include "build_layout.h"
#include "cog_build_policy.h"
#include "dbops.h"
#include "ddb.h"
#include "gtest/gtest.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace ddb;

// What a build of each type must have written to be complete. The entries are rows of the index
// (insertEntry): the rule reads their path, hash and type, and the build folder.
TEST(isBuildComplete, needsTheArtifactsOfTheType) {
    using Files = std::vector<std::pair<std::string, std::string>>;  // path in the build folder, content
    struct Case {
        const char* name;
        const char* path;
        EntryType type;
        Files files;
        bool complete;
    };
    // A COG of this release: its record beside it (one built before is read to check it, CogBuildPolicy)
    const std::string record = "<record>";
    const std::vector<Case> cases = {
        {"a file that is not built", "readme.txt", EntryType::Generic, {}, false},

        // Generic types: a non-empty file in the output folder, at any depth
        {"raster, no folder", "ortho.tif", EntryType::GeoRaster, {}, false},
        {"raster, empty file", "ortho.tif", EntryType::GeoRaster, {{"cog/cog.tif", ""}}, false},
        {"raster, COG", "ortho.tif", EntryType::GeoRaster, {{"cog/cog.tif", "COG"}, {"cog/build.json", record}}, true},
        {"point cloud, COPC", "cloud.laz", EntryType::PointCloud, {{"copc/cloud.copc.laz", "COPC"}}, true},
        {"point cloud, nested file", "cloud.laz", EntryType::PointCloud, {{"copc/nested/deeper/file.bin", "x"}}, true},

        // Vector: both source.gpkg and mvt/metadata.json, non-empty
        {"vector, no MVT", "roads.geojson", EntryType::Vector, {{"vec/source.gpkg", "gpkg"}}, false},
        {"vector, no GPKG", "roads.geojson", EntryType::Vector, {{"mvt/metadata.json", "{}"}}, false},
        // Pre-migration installations have vec/vector.fgb but neither source.gpkg
        // nor mvt/. This is exactly the case the artifact checker must detect.
        {"vector, legacy FGB only", "roads.geojson", EntryType::Vector, {{"vec/vector.fgb", "fgb"}}, false},
        {"vector, empty MVT metadata", "roads.geojson", EntryType::Vector,
         {{"vec/source.gpkg", "gpkg"}, {"mvt/metadata.json", ""}}, false},
        {"vector, both", "roads.geojson", EntryType::Vector,
         {{"vec/source.gpkg", "gpkg"}, {"mvt/metadata.json", "{\"name\":\"layer\"}"}}, true},

        // Model: the bm3d; the 3D Tiles are optional
        {"model, no folder", "model.obj", EntryType::Model, {}, false},
        {"model, empty bm3d", "model.obj", EntryType::Model, {{"bm3d/model.bm3d", ""}}, false},
        {"model, bm3d", "model.obj", EntryType::Model, {{"bm3d/model.bm3d", "bm3d"}}, true},
        {"model, bm3d and 3D Tiles", "model.obj", EntryType::Model,
         {{"bm3d/model.bm3d", "bm3d"}, {"3dtiles/tileset.json", "{}"}}, true},
        {"model, 3D Tiles only", "model.obj", EntryType::Model, {{"3dtiles/tileset.json", "{}"}}, false},
        // A model built before bm3d (nxs/, with or without 3D Tiles) is incomplete: it is rebuilt
        {"model, legacy nxs", "model.obj", EntryType::Model, {{"nxs/model.nxz", "NXZ"}}, false},
        {"model, legacy nxs and 3D Tiles", "model.obj", EntryType::Model,
         {{"nxs/model.nxz", "NXZ"}, {"3dtiles/tileset.json", "{}"}}, false},
        {"model, legacy nxs and bm3d", "model.obj", EntryType::Model,
         {{"nxs/model.nxz", "NXZ"}, {"bm3d/model.bm3d", "bm3d"}}, true},
    };

    IndexFixture index(TEST_NAME);
    for (size_t i = 0; i < cases.size(); i++) {
        const auto& c = cases[i];
        SCOPED_TRACE(c.name);
        // A row of its own for each case, with a build folder of its own
        const std::string path = std::to_string(i) + "/" + c.path;
        std::string hash(64, 'a');
        hash.replace(0, 2, std::to_string(10 + i));
        insertEntry(index.db.get(), path, hash, c.type);
        const fs::path base = index.db->buildDirectory() / hash;
        for (const auto& [file, content] : c.files) {
            if (content == record)
                writeCogBuildRecord(base / file, CogBuildRecord{});
            else
                writeFile(base / file, content);
        }
        EXPECT_EQ(isBuildComplete(index.db.get(), path), c.complete);
    }

    EXPECT_FALSE(isBuildComplete(index.db.get(), "no_such_file.tif"));

    // An output folder with nothing in it
    insertEntry(index.db.get(), "empty.tif", std::string(64, 'b'), EntryType::GeoRaster);
    fs::create_directories(index.db->buildDirectory() / std::string(64, 'b') / "cog");
    EXPECT_FALSE(isBuildComplete(index.db.get(), "empty.tif"));
}

// Indexes a dependency-free OBJ and returns its relative path.
std::string addModel(Database* db, const fs::path& dbPath) {
    const fs::path obj = dbPath / "model.obj";
    std::ofstream(obj) << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
    ddb::addToIndex(db, {obj.string()});
    Entry e;
    EXPECT_TRUE(loadEntry(db, "model.obj", e));
    EXPECT_EQ(e.type, EntryType::Model);
    return "model.obj";
}

TEST(isBuildComplete, modelSwapExceptionIsNarrowAndReadOnly) {
    TestArea ta(TEST_NAME, true);
    const fs::path root = ta.getFolder();
    initIndex(root.string());
    auto db = ddb::open(root.string(), true);
    const auto rel = addModel(db.get(), root);
    Entry entry;
    ASSERT_TRUE(loadEntry(db.get(), rel, entry));
    const fs::path base = db->buildDirectory() / entry.hash;
    const fs::path tiles = base / "3dtiles";
    const fs::path old = base / "3dtiles-old";
    fs::create_directories(base / "bm3d");
    std::ofstream(base / "bm3d" / "model.bm3d") << "existing bm3d";
    const auto check = [&](bool expected) {
        bool complete = !expected;
        ASSERT_EQ(DDBIsBuildComplete(root.string().c_str(), rel.c_str(), &complete), DDBERR_NONE);
        EXPECT_EQ(complete, expected);
        EXPECT_FALSE(fs::exists(tiles.string() + ".building"));
    };
    check(true); // no optional tiles at all
    fs::create_directory(old);
    std::ofstream(old / "tileset.json");
    check(true); // empty backup cannot identify a recoverable swap
    std::ofstream(old / "tileset.json") << "{}";
    check(false);
    EXPECT_TRUE(fs::exists(old / "tileset.json"));
    EXPECT_FALSE(fs::exists(tiles));
    fs::create_directory(tiles);
    std::ofstream(tiles / "tileset.json");
    check(false);
    EXPECT_EQ(fs::file_size(tiles / "tileset.json"), 0u);
    std::ofstream(tiles / "tileset.json") << "{}";
    check(true); // both usable: ordinary completeness is restored
    EXPECT_TRUE(fs::exists(old / "tileset.json")); // no cleanup during observation
}

TEST(isBuildComplete, cApiRefusesMissingArguments) {
    // A real dataset: without one the call fails whatever the arguments are
    const std::string root = makeIndex(TEST_NAME).string();
    bool complete = false;
    EXPECT_EQ(DDBIsBuildComplete(nullptr, "ortho.tif", &complete), DDBERR_EXCEPTION);
    EXPECT_EQ(DDBIsBuildComplete(root.c_str(), nullptr, &complete), DDBERR_EXCEPTION);
    EXPECT_EQ(DDBIsBuildComplete(root.c_str(), "ortho.tif", nullptr), DDBERR_EXCEPTION);
}

}  // namespace

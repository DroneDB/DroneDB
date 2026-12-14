/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// C ABI tests for the exports of ddb.h that had no direct test. They pin the behaviour
// of today's ABI (1.0), offline, with inputs made by the test:
//
//  - null and invalid arguments return DDBERR_EXCEPTION and set a non-empty DDBGetLastError(),
//    without crashing;
//  - a minimal call succeeds (a fresh index, a small GeoTIFF), and every output is released
//    with the function the header names (DDBFree for strings, DDBVSIFree for buffers).
//
// c_abi.ExportsHaveTests (tests/c_abi_coverage.cmake) fails when an export of ddb.h is not called
// by any test.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include "ddb.h"
#include "gdal_inc.h"
#include "raster_artefacts.h"
#include "raster_input.h"
#include "raster_tiler.h"
#include "tilerhelper.h"
#include "gtest/gtest.h"
#include "json.h"
#include "raster_test_utils.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;
    using testutils::GeoRasterSpec;

    // Expects the call to fail with DDBERR_EXCEPTION (exports of 1.x keep it for an invalid
    // argument in 2.0, see ddb.h) and a message of its own in DDBGetLastError(): the call
    // replaces a stale message
#define EXPECT_DDB_INVALID(call)                                       \
    do                                                                 \
    {                                                                  \
        DDBSetLastError("stale");                                      \
        EXPECT_EQ((call), DDBERR_EXCEPTION) << #call;                  \
        EXPECT_STRNE(DDBGetLastError(), "") << #call;                  \
        EXPECT_STRNE(DDBGetLastError(), "stale") << #call;             \
    } while (0)

    // Expects the call to succeed, printing the last error otherwise
#define ASSERT_DDB_OK(call) ASSERT_EQ((call), DDBERR_NONE) << #call << ": " << DDBGetLastError()

    // Copies a string returned by the library and frees it with DDBFree
    std::string take(char *s)
    {
        std::string copy = s != nullptr ? s : "";
        EXPECT_EQ(DDBFree(s), DDBERR_NONE);
        return copy;
    }

    // Copies a buffer returned by the library and frees it with DDBVSIFree
    std::vector<uint8_t> takeBuffer(uint8_t *buffer, int size)
    {
        std::vector<uint8_t> copy;
        if (buffer != nullptr && size > 0)
            copy.assign(buffer, buffer + size);
        EXPECT_EQ(DDBVSIFree(buffer), DDBERR_NONE);
        return copy;
    }

    // Deterministic broadband value in [0, 1): texture that alignment can lock on
    double noise(int x, int y)
    {
        uint32_t h = static_cast<uint32_t>(y) * 73856093u ^ static_cast<uint32_t>(x) * 19349663u;
        h ^= h >> 13;
        h *= 0x85ebca6bu;
        h ^= h >> 16;
        return static_cast<double>(h & 0xFFFFFFu) / static_cast<double>(0x1000000u);
    }

    // A small textured 8-bit GeoTIFF (EPSG:3857)
    fs::path smallRaster(const fs::path &path, int bands = 3, int size = 128)
    {
        GeoRasterSpec spec;
        spec.width = size;
        spec.height = size;
        spec.bands = bands;
        spec.value = [](int band, int x, int y) { return 20.0 + 200.0 * noise(x + band * 7, y); };
        return testutils::createGeoRaster(path, spec);
    }

    // An index with a.txt ("alpha") added; the fixture's connection stays open
    struct Dataset : IndexFixture
    {
        explicit Dataset(const std::string &name) : IndexFixture(name)
        {
            add("a.txt", "alpha");
        }

        void add(const std::string &rel, const std::string &content)
        {
            writeFile(root / rel, content);
            addToIndex(db.get(), {(root / rel).string()});
        }

        std::string path() const { return root.string(); }
    };

    class CAbi : public ::testing::Test
    {
    protected:
        void SetUp() override { DDBRegisterProcess(false); }
    };

    // ------------------------------------------------------------------ files and index

    TEST_F(CAbi, Info)
    {
        TestArea ta(TEST_NAME, true);
        const auto file = writeFile(ta.getPath("a.txt"), "alpha").string();
        const char *paths[] = {file.c_str()};
        const char *nullPath[] = {nullptr};
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBInfo(nullptr, 1, &out, "json", false, 0, "auto", false, true));
        EXPECT_DDB_INVALID(DDBInfo(paths, 0, &out, "json", false, 0, "auto", false, true));
        EXPECT_DDB_INVALID(DDBInfo(paths, -1, &out, "json", false, 0, "auto", false, true));
        EXPECT_DDB_INVALID(DDBInfo(nullPath, 1, &out, "json", false, 0, "auto", false, true));
        EXPECT_DDB_INVALID(DDBInfo(paths, 1, nullptr, "json", false, 0, "auto", false, true));
        EXPECT_DDB_INVALID(DDBInfo(paths, 1, &out, nullptr, false, 0, "auto", false, true));
        EXPECT_DDB_INVALID(DDBInfo(paths, 1, &out, "json", false, 0, nullptr, false, true));
        EXPECT_DDB_INVALID(DDBInfo(paths, 1, &out, "json", false, -1, "auto", false, true));

        ASSERT_DDB_OK(DDBInfo(paths, 1, &out, "json", false, 0, "auto", false, true));
        const auto j = json::parse(take(out));
        ASSERT_TRUE(j.is_array());
        ASSERT_EQ(j.size(), 1u);
        EXPECT_EQ(j[0]["size"], 5);
    }

    TEST_F(CAbi, Remove)
    {
        Dataset ds(TEST_NAME);
        const auto file = (ds.root / "a.txt").string();
        const char *paths[] = {file.c_str()};
        const char *nullPath[] = {nullptr};

        EXPECT_DDB_INVALID(DDBRemove(nullptr, paths, 1));
        EXPECT_DDB_INVALID(DDBRemove("", paths, 1));
        EXPECT_DDB_INVALID(DDBRemove(ds.path().c_str(), nullptr, 1));
        EXPECT_DDB_INVALID(DDBRemove(ds.path().c_str(), paths, 0));
        EXPECT_DDB_INVALID(DDBRemove(ds.path().c_str(), nullPath, 1));

        ASSERT_DDB_OK(DDBRemove(ds.path().c_str(), paths, 1));
        char *out = nullptr;
        EXPECT_EQ(DDBGet(ds.path().c_str(), "a.txt", &out), DDBERR_NOTFOUND);
        DDBFree(out);
    }

    TEST_F(CAbi, Search)
    {
        Dataset ds(TEST_NAME);
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBSearch(nullptr, "*", &out, "json"));
        EXPECT_DDB_INVALID(DDBSearch(ds.path().c_str(), nullptr, &out, "json"));
        EXPECT_DDB_INVALID(DDBSearch(ds.path().c_str(), "*", nullptr, "json"));
        EXPECT_DDB_INVALID(DDBSearch(ds.path().c_str(), "*", &out, nullptr));
        EXPECT_DDB_INVALID(DDBSearch(ds.path().c_str(), "*", &out, ""));
        EXPECT_DDB_INVALID(DDBSearch(ds.path().c_str(), "*", &out, "geojson"));
        EXPECT_DDB_INVALID(DDBSearch(ds.path().c_str(), "*", &out, "xml"));

        ASSERT_DDB_OK(DDBSearch(ds.path().c_str(), "*.txt", &out, "json"));
        const auto j = json::parse(take(out));
        ASSERT_EQ(j.size(), 1u);
        EXPECT_EQ(j[0]["path"], "a.txt");
    }

    TEST_F(CAbi, Status)
    {
        Dataset ds(TEST_NAME);
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBStatus(nullptr, &out));
        EXPECT_DDB_INVALID(DDBStatus(" ", &out));
        EXPECT_DDB_INVALID(DDBStatus(ds.path().c_str(), nullptr));

        ASSERT_DDB_OK(DDBStatus(ds.path().c_str(), &out));
        EXPECT_EQ(take(out), "");

        // Today the C API writes the status marker of each change, not its path
        writeFile(ds.root / "b.txt", "bravo");
        ASSERT_DDB_OK(DDBStatus(ds.path().c_str(), &out));
        EXPECT_EQ(take(out), "?\t");
    }

    TEST_F(CAbi, MoveEntry)
    {
        Dataset ds(TEST_NAME);

        EXPECT_DDB_INVALID(DDBMoveEntry(nullptr, "a.txt", "b.txt"));
        EXPECT_DDB_INVALID(DDBMoveEntry(ds.path().c_str(), nullptr, "b.txt"));
        EXPECT_DDB_INVALID(DDBMoveEntry(ds.path().c_str(), "a.txt", nullptr));
        EXPECT_DDB_INVALID(DDBMoveEntry(ds.path().c_str(), "", "b.txt"));
        EXPECT_DDB_INVALID(DDBMoveEntry(ds.path().c_str(), "missing.txt", "b.txt"));

        ASSERT_DDB_OK(DDBMoveEntry(ds.path().c_str(), "a.txt", "b.txt"));
        char *out = nullptr;
        ASSERT_DDB_OK(DDBGet(ds.path().c_str(), "b.txt", &out));
        EXPECT_EQ(json::parse(take(out))["path"], "b.txt");
        out = nullptr;
        EXPECT_EQ(DDBGet(ds.path().c_str(), "a.txt", &out), DDBERR_NOTFOUND);
        DDBFree(out);
        // The index entry moves; the file is left where it is (the caller moves it)
        EXPECT_TRUE(fs::exists(ds.root / "a.txt"));
        EXPECT_FALSE(fs::exists(ds.root / "b.txt"));
    }

    TEST_F(CAbi, Rescan)
    {
        Dataset ds(TEST_NAME);
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBRescan(nullptr, &out, "", true));
        EXPECT_DDB_INVALID(DDBRescan(ds.path().c_str(), nullptr, "", true));
        EXPECT_DDB_INVALID(DDBRescan(ds.path().c_str(), &out, "nosuchtype", true));

        ASSERT_DDB_OK(DDBRescan(ds.path().c_str(), &out, nullptr, true));
        const auto j = json::parse(take(out));
        ASSERT_EQ(j.size(), 1u);
        EXPECT_EQ(j[0]["path"], "a.txt");
        EXPECT_EQ(j[0]["success"], true);
    }

    TEST_F(CAbi, Chattr)
    {
        Dataset ds(TEST_NAME);
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBChattr(nullptr, R"({"public":true})", &out));
        EXPECT_DDB_INVALID(DDBChattr(ds.path().c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBChattr(ds.path().c_str(), R"({"public":true})", nullptr));
        EXPECT_DDB_INVALID(DDBChattr(ds.path().c_str(), "not json", &out));
        EXPECT_DDB_INVALID(DDBChattr(ds.path().c_str(), R"({"nosuchattr":1})", &out));

        ASSERT_DDB_OK(DDBChattr(ds.path().c_str(), R"({"public":true})", &out));
        EXPECT_TRUE(json::parse(take(out)).is_object());
    }

    // ------------------------------------------------------------------ passwords

    TEST_F(CAbi, Passwords)
    {
        Dataset ds(TEST_NAME);
        bool verified = false;

        EXPECT_DDB_INVALID(DDBAppendPassword(nullptr, "secret"));
        EXPECT_DDB_INVALID(DDBAppendPassword(ds.path().c_str(), nullptr));
        EXPECT_DDB_INVALID(DDBAppendPassword(ds.path().c_str(), ""));
        EXPECT_DDB_INVALID(DDBVerifyPassword(nullptr, "secret", &verified));
        EXPECT_DDB_INVALID(DDBVerifyPassword(ds.path().c_str(), nullptr, &verified));
        EXPECT_DDB_INVALID(DDBVerifyPassword(ds.path().c_str(), "secret", nullptr));
        EXPECT_DDB_INVALID(DDBClearPasswords(nullptr));
        EXPECT_DDB_INVALID(DDBClearPasswords(""));

        // No password: the empty one verifies
        ASSERT_DDB_OK(DDBVerifyPassword(ds.path().c_str(), "", &verified));
        EXPECT_TRUE(verified);

        ASSERT_DDB_OK(DDBAppendPassword(ds.path().c_str(), "secret"));
        ASSERT_DDB_OK(DDBVerifyPassword(ds.path().c_str(), "secret", &verified));
        EXPECT_TRUE(verified);
        ASSERT_DDB_OK(DDBVerifyPassword(ds.path().c_str(), "wrong", &verified));
        EXPECT_FALSE(verified);
        ASSERT_DDB_OK(DDBVerifyPassword(ds.path().c_str(), "", &verified));
        EXPECT_FALSE(verified);

        ASSERT_DDB_OK(DDBClearPasswords(ds.path().c_str()));
        ASSERT_DDB_OK(DDBVerifyPassword(ds.path().c_str(), "", &verified));
        EXPECT_TRUE(verified);
    }

    // ------------------------------------------------------------------ tags

    TEST_F(CAbi, Tags)
    {
        Dataset ds(TEST_NAME);
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBSetTag(nullptr, "org/ds"));
        EXPECT_DDB_INVALID(DDBSetTag(ds.path().c_str(), nullptr));
        EXPECT_DDB_INVALID(DDBSetTag(ds.path().c_str(), "not a tag"));
        EXPECT_DDB_INVALID(DDBGetTag(nullptr, &out));
        EXPECT_DDB_INVALID(DDBGetTag(ds.path().c_str(), nullptr));

        ASSERT_DDB_OK(DDBGetTag(ds.path().c_str(), &out));
        EXPECT_EQ(take(out), "");

        ASSERT_DDB_OK(DDBSetTag(ds.path().c_str(), "org/ds"));
        ASSERT_DDB_OK(DDBGetTag(ds.path().c_str(), &out));
        EXPECT_NE(take(out).find("org/ds"), std::string::npos);
    }

    // ------------------------------------------------------------------ delta

    TEST_F(CAbi, DeltaAndLocals)
    {
        Dataset source(TEST_NAME + "-source");
        IndexFixture target(TEST_NAME + "-target");
        char *out = nullptr;

        ASSERT_DDB_OK(DDBGetStamp(source.path().c_str(), &out));
        const auto sourceStamp = take(out);
        ASSERT_DDB_OK(DDBGetStamp(target.root.string().c_str(), &out));
        const auto targetStamp = take(out);

        EXPECT_DDB_INVALID(DDBDelta(nullptr, targetStamp.c_str(), &out, "json"));
        EXPECT_DDB_INVALID(DDBDelta(sourceStamp.c_str(), nullptr, &out, "json"));
        EXPECT_DDB_INVALID(DDBDelta(sourceStamp.c_str(), targetStamp.c_str(), nullptr, "json"));
        EXPECT_DDB_INVALID(DDBDelta(sourceStamp.c_str(), targetStamp.c_str(), &out, nullptr));
        EXPECT_DDB_INVALID(DDBDelta(sourceStamp.c_str(), targetStamp.c_str(), &out, ""));
        // an unknown format is an error, not an empty answer
        EXPECT_DDB_INVALID(DDBDelta(sourceStamp.c_str(), targetStamp.c_str(), &out, "xml"));
        EXPECT_DDB_INVALID(DDBDelta("not json", targetStamp.c_str(), &out, "json"));

        // What the target needs to become the source: add a.txt
        ASSERT_DDB_OK(DDBDelta(sourceStamp.c_str(), targetStamp.c_str(), &out, "json"));
        const auto delta = take(out);
        const auto d = json::parse(delta);
        ASSERT_EQ(d["adds"].size(), 1u);
        EXPECT_EQ(d["adds"][0]["path"], "a.txt");
        const std::string hash = d["adds"][0]["hash"];

        EXPECT_DDB_INVALID(DDBComputeDeltaLocals(nullptr, source.path().c_str(), "", &out));
        EXPECT_DDB_INVALID(DDBComputeDeltaLocals(delta.c_str(), nullptr, "", &out));
        EXPECT_DDB_INVALID(DDBComputeDeltaLocals(delta.c_str(), source.path().c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBComputeDeltaLocals(delta.c_str(), source.path().c_str(), "", nullptr));
        EXPECT_DDB_INVALID(DDBComputeDeltaLocals("not json", source.path().c_str(), "", &out));

        // The source holds the added file; the empty target does not
        ASSERT_DDB_OK(DDBComputeDeltaLocals(delta.c_str(), source.path().c_str(), "", &out));
        EXPECT_TRUE(json::parse(take(out)).contains(hash));
        ASSERT_DDB_OK(DDBComputeDeltaLocals(delta.c_str(), target.root.string().c_str(), "", &out));
        EXPECT_TRUE(json::parse(take(out)).empty());
    }

    // ------------------------------------------------------------------ build queries

    TEST_F(CAbi, BuildQueries)
    {
        Dataset ds(TEST_NAME);
        smallRaster(ds.root / "ortho.tif");
        addToIndex(ds.db.get(), {(ds.root / "ortho.tif").string()});
        bool flag = true;

        EXPECT_DDB_INVALID(DDBIsBuildable(nullptr, "a.txt", &flag));
        EXPECT_DDB_INVALID(DDBIsBuildable(ds.path().c_str(), nullptr, &flag));
        EXPECT_DDB_INVALID(DDBIsBuildable(ds.path().c_str(), "a.txt", nullptr));
        EXPECT_DDB_INVALID(DDBIsBuildPending(nullptr, &flag));
        EXPECT_DDB_INVALID(DDBIsBuildPending(ds.path().c_str(), nullptr));
        EXPECT_DDB_INVALID(DDBIsBuildActive(nullptr, "a.txt", &flag));
        EXPECT_DDB_INVALID(DDBIsBuildActive(ds.path().c_str(), nullptr, &flag));
        EXPECT_DDB_INVALID(DDBIsBuildActive(ds.path().c_str(), "", &flag));
        EXPECT_DDB_INVALID(DDBIsBuildActive(ds.path().c_str(), "a.txt", nullptr));

        ASSERT_DDB_OK(DDBIsBuildable(ds.path().c_str(), "a.txt", &flag));
        EXPECT_FALSE(flag);
        ASSERT_DDB_OK(DDBIsBuildable(ds.path().c_str(), "ortho.tif", &flag));
        EXPECT_TRUE(flag);

        flag = true;
        ASSERT_DDB_OK(DDBIsBuildPending(ds.path().c_str(), &flag));
        EXPECT_FALSE(flag);

        flag = true;
        ASSERT_DDB_OK(DDBIsBuildActive(ds.path().c_str(), "ortho.tif", &flag));
        EXPECT_FALSE(flag);
    }

    // ------------------------------------------------------------------ metadata

    TEST_F(CAbi, MetaInvalidArguments)
    {
        Dataset ds(TEST_NAME);
        const auto p = ds.path();
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBMetaAdd(nullptr, "", "annotations", "{}", &out));
        EXPECT_DDB_INVALID(DDBMetaAdd(p.c_str(), nullptr, "annotations", "{}", &out));
        EXPECT_DDB_INVALID(DDBMetaAdd(p.c_str(), "", nullptr, "{}", &out));
        EXPECT_DDB_INVALID(DDBMetaAdd(p.c_str(), "", "annotations", nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaAdd(p.c_str(), "", "annotations", "{}", nullptr));
        EXPECT_DDB_INVALID(DDBMetaAdd(p.c_str(), "", "no-such-key", "{}", &out));

        EXPECT_DDB_INVALID(DDBMetaSet(nullptr, "", "visibility", "1", &out));
        EXPECT_DDB_INVALID(DDBMetaSet(p.c_str(), nullptr, "visibility", "1", &out));
        EXPECT_DDB_INVALID(DDBMetaSet(p.c_str(), "", nullptr, "1", &out));
        EXPECT_DDB_INVALID(DDBMetaSet(p.c_str(), "", "visibility", nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaSet(p.c_str(), "", "visibility", "1", nullptr));

        EXPECT_DDB_INVALID(DDBMetaRemove(nullptr, "id", &out));
        EXPECT_DDB_INVALID(DDBMetaRemove(p.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaRemove(p.c_str(), "id", nullptr));

        EXPECT_DDB_INVALID(DDBMetaGet(nullptr, "", "visibility", &out));
        EXPECT_DDB_INVALID(DDBMetaGet(p.c_str(), nullptr, "visibility", &out));
        EXPECT_DDB_INVALID(DDBMetaGet(p.c_str(), "", nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaGet(p.c_str(), "", "visibility", nullptr));
        EXPECT_DDB_INVALID(DDBMetaGet(p.c_str(), "", "visibility", &out)); // not set

        EXPECT_DDB_INVALID(DDBMetaUnset(nullptr, "", "visibility", &out));
        EXPECT_DDB_INVALID(DDBMetaUnset(p.c_str(), nullptr, "visibility", &out));
        EXPECT_DDB_INVALID(DDBMetaUnset(p.c_str(), "", nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaUnset(p.c_str(), "", "visibility", nullptr));

        EXPECT_DDB_INVALID(DDBMetaList(nullptr, "", &out));
        EXPECT_DDB_INVALID(DDBMetaList(p.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaList(p.c_str(), "", nullptr));

        EXPECT_DDB_INVALID(DDBMetaDump(nullptr, "[]", &out));
        EXPECT_DDB_INVALID(DDBMetaDump(p.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaDump(p.c_str(), "[]", nullptr));
        EXPECT_DDB_INVALID(DDBMetaDump(p.c_str(), "not json", &out));

        EXPECT_DDB_INVALID(DDBMetaRestore(nullptr, "[]", &out));
        EXPECT_DDB_INVALID(DDBMetaRestore(p.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBMetaRestore(p.c_str(), "[]", nullptr));
        EXPECT_DDB_INVALID(DDBMetaRestore(p.c_str(), "not json", &out));
    }

    TEST_F(CAbi, MetaLifecycle)
    {
        Dataset ds(TEST_NAME);
        const auto p = ds.path();
        char *out = nullptr;

        // Add (list key) and Set (single key) on an entry and on the dataset
        ASSERT_DDB_OK(DDBMetaAdd(p.c_str(), "a.txt", "annotations", R"({"note":"x"})", &out));
        const auto added = json::parse(take(out));
        const std::string id = added["id"];
        EXPECT_EQ(added["data"]["note"], "x");

        ASSERT_DDB_OK(DDBMetaSet(p.c_str(), "", "visibility", "1", &out));
        EXPECT_EQ(json::parse(take(out))["data"], 1);

        ASSERT_DDB_OK(DDBMetaGet(p.c_str(), "a.txt", "annotations", &out));
        const auto got = json::parse(take(out));
        ASSERT_TRUE(got.is_array());
        ASSERT_EQ(got.size(), 1u);
        EXPECT_EQ(got[0]["id"], id);

        ASSERT_DDB_OK(DDBMetaList(p.c_str(), "a.txt", &out));
        const auto list = json::parse(take(out));
        ASSERT_EQ(list.size(), 1u);
        EXPECT_EQ(list[0]["key"], "annotations");
        EXPECT_EQ(list[0]["count"], 1);

        // Dump everything, remove, restore
        ASSERT_DDB_OK(DDBMetaDump(p.c_str(), "[]", &out));
        const auto dump = take(out);
        EXPECT_EQ(json::parse(dump).size(), 2u);

        ASSERT_DDB_OK(DDBMetaRemove(p.c_str(), id.c_str(), &out));
        EXPECT_EQ(json::parse(take(out))["removed"], 1);
        ASSERT_DDB_OK(DDBMetaUnset(p.c_str(), "", "visibility", &out));
        EXPECT_EQ(json::parse(take(out))["removed"], 1);

        ASSERT_DDB_OK(DDBMetaRestore(p.c_str(), dump.c_str(), &out));
        EXPECT_EQ(json::parse(take(out))["restored"], 2);
        ASSERT_DDB_OK(DDBMetaGet(p.c_str(), "a.txt", "annotations", &out));
        EXPECT_EQ(json::parse(take(out))[0]["id"], id);
    }

    // ------------------------------------------------------------------ STAC

    TEST_F(CAbi, Stac)
    {
        Dataset ds(TEST_NAME);
        smallRaster(ds.root / "ortho.tif");
        addToIndex(ds.db.get(), {(ds.root / "ortho.tif").string()});
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBStac(nullptr, nullptr, nullptr, nullptr, nullptr, &out));
        EXPECT_DDB_INVALID(DDBStac("", nullptr, nullptr, nullptr, nullptr, &out));
        EXPECT_DDB_INVALID(DDBStac(ds.path().c_str(), nullptr, nullptr, nullptr, nullptr, nullptr));

        // The optional arguments may be null: the dataset's collection
        ASSERT_DDB_OK(DDBStac(ds.path().c_str(), nullptr, nullptr, nullptr, nullptr, &out));
        EXPECT_EQ(json::parse(take(out))["type"], "Collection");

        ASSERT_DDB_OK(DDBStac(ds.path().c_str(), "ortho.tif", "", "", "", &out));
        EXPECT_EQ(json::parse(take(out))["type"], "Feature");
    }

    // ------------------------------------------------------------------ thumbnails and tiles

    TEST_F(CAbi, Thumbnails)
    {
        TestArea ta(TEST_NAME, true);
        const auto raster = smallRaster(ta.getPath("ortho.tif")).string();
        const auto thumb = ta.getPath("thumb.webp").string();
        uint8_t *buf = nullptr;
        int size = 0;

        EXPECT_DDB_INVALID(DDBGenerateThumbnail(nullptr, 64, thumb.c_str()));
        EXPECT_DDB_INVALID(DDBGenerateThumbnail(raster.c_str(), 64, nullptr));
        EXPECT_DDB_INVALID(DDBGenerateThumbnail(raster.c_str(), -1, thumb.c_str()));
        EXPECT_DDB_INVALID(DDBGenerateThumbnail(ta.getPath("missing.tif").string().c_str(), 64, thumb.c_str()));

        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnail(nullptr, 64, &buf, &size));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnail(raster.c_str(), -1, &buf, &size));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnail(raster.c_str(), 64, nullptr, &size));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnail(raster.c_str(), 64, &buf, nullptr));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnail(raster.c_str(), 0, &buf, &size));

        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnailEx(nullptr, 64, nullptr, nullptr, nullptr, nullptr,
                                                        nullptr, nullptr, &buf, &size));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnailEx(raster.c_str(), -1, nullptr, nullptr, nullptr, nullptr,
                                                        nullptr, nullptr, &buf, &size));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnailEx(raster.c_str(), 64, nullptr, nullptr, nullptr, nullptr,
                                                        nullptr, nullptr, nullptr, &size));
        EXPECT_DDB_INVALID(DDBGenerateMemoryThumbnailEx(raster.c_str(), 64, nullptr, nullptr, nullptr, nullptr,
                                                        nullptr, nullptr, &buf, nullptr));

        ASSERT_DDB_OK(DDBGenerateThumbnail(raster.c_str(), 64, thumb.c_str()));
        EXPECT_GT(fs::file_size(thumb), 0u);

        ASSERT_DDB_OK(DDBGenerateMemoryThumbnail(raster.c_str(), 64, &buf, &size));
        const auto image = testutils::decodeImage(takeBuffer(buf, size));
        EXPECT_EQ(std::max(image.width, image.height), 64);

        // Every visualization parameter is optional (null)
        buf = nullptr;
        size = 0;
        ASSERT_DDB_OK(DDBGenerateMemoryThumbnailEx(raster.c_str(), 64, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                   nullptr, &buf, &size));
        EXPECT_FALSE(takeBuffer(buf, size).empty());
    }

    TEST_F(CAbi, Tiles)
    {
        TestArea ta(TEST_NAME, true);
        // DDBTile writes into the tile cache: this test's own, so it neither sees the tiles of
        // other runs nor leaves its own in the user's profile
        const ScopedProcessConfig cache(json{{"cacheDir", ta.getPath("cache").string()}}.dump());
        const auto raster = smallRaster(ta.getPath("ortho.tif"), 3, 512).string();
        const auto tiler = TilerHelper::tilerFor(raster, "", 256);
        const int z = tiler->getMinMaxZ().max;
        const auto bounds = tiler->getMinMaxCoordsForZ(z);
        const int x = bounds.min.x;
        const int y = bounds.min.y;
        char *tilePath = nullptr;
        uint8_t *buf = nullptr;
        int size = 0;

        EXPECT_DDB_INVALID(DDBTile(nullptr, z, x, y, &tilePath, 256, false, false));
        EXPECT_DDB_INVALID(DDBTile(raster.c_str(), z, x, y, nullptr, 256, false, false));
        EXPECT_DDB_INVALID(DDBTile(raster.c_str(), z, x, y, &tilePath, -1, false, false));
        EXPECT_DDB_INVALID(DDBTile(raster.c_str(), -1, x, y, &tilePath, 256, false, false));
        EXPECT_DDB_INVALID(DDBTile(raster.c_str(), z, -1, y, &tilePath, 256, false, false));

        EXPECT_DDB_INVALID(DDBMemoryTile(nullptr, z, x, y, &buf, &size, 256, false, false, ""));
        EXPECT_DDB_INVALID(DDBMemoryTile(raster.c_str(), z, x, y, nullptr, &size, 256, false, false, ""));
        EXPECT_DDB_INVALID(DDBMemoryTile(raster.c_str(), z, x, y, &buf, nullptr, 256, false, false, ""));
        EXPECT_DDB_INVALID(DDBMemoryTile(raster.c_str(), z, x, y, &buf, &size, -1, false, false, ""));
        EXPECT_DDB_INVALID(DDBMemoryTile(raster.c_str(), z, x, -1, &buf, &size, 256, false, false, ""));
        EXPECT_DDB_INVALID(DDBMemoryTile(raster.c_str(), z, x, y, &buf, &size, 0, false, false, "")); // not a power of 2
        EXPECT_DDB_INVALID(DDBTile(ta.getPath("missing.tif").string().c_str(), z, x, y, &tilePath, 256, false, false));
        EXPECT_EQ(tilePath, nullptr) << "a failed DDBTile leaves the output untouched";

        ASSERT_DDB_OK(DDBTile(raster.c_str(), z, x, y, &tilePath, 256, false, false));
        const auto path = take(tilePath);
        EXPECT_TRUE(fs::exists(path)) << path;

        // The hash is optional (null)
        ASSERT_DDB_OK(DDBMemoryTile(raster.c_str(), z, x, y, &buf, &size, 256, false, false, nullptr));
        const auto tile = testutils::decodeImage(takeBuffer(buf, size));
        EXPECT_EQ(tile.width, 256);
        EXPECT_EQ(tile.height, 256);
    }

    // ------------------------------------------------------------------ raster analysis

    TEST_F(CAbi, GetRasterMetadata)
    {
        TestArea ta(TEST_NAME, true);
        const auto raster = smallRaster(ta.getPath("ortho.tif")).string();
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBGetRasterMetadata(nullptr, nullptr, nullptr, &out));
        EXPECT_DDB_INVALID(DDBGetRasterMetadata(raster.c_str(), nullptr, nullptr, nullptr));
        EXPECT_DDB_INVALID(DDBGetRasterMetadata(ta.getPath("missing.tif").string().c_str(), nullptr, nullptr, &out));

        // formula and band filter are optional (null)
        ASSERT_DDB_OK(DDBGetRasterMetadata(raster.c_str(), nullptr, nullptr, &out));
        EXPECT_TRUE(json::parse(take(out)).is_object());
    }

    TEST_F(CAbi, MaskBorders)
    {
        TestArea ta(TEST_NAME, true);
        GeoRasterSpec spec;
        spec.width = 128;
        spec.height = 128;
        // A data square inside a black border
        spec.value = [](int, int x, int y) { return x >= 16 && x < 112 && y >= 16 && y < 112 ? 128.0 : 0.0; };
        const auto input = testutils::createGeoRaster(ta.getPath("ortho.tif"), spec).string();
        const auto output = ta.getPath("masked.tif").string();

        EXPECT_DDB_INVALID(DDBMaskBorders(nullptr, output.c_str(), 15, false));
        EXPECT_DDB_INVALID(DDBMaskBorders(input.c_str(), nullptr, 15, false));
        EXPECT_DDB_INVALID(DDBMaskBorders(input.c_str(), "", 15, false));
        EXPECT_DDB_INVALID(DDBMaskBorders(ta.getPath("missing.tif").string().c_str(), output.c_str(), 15, false));

        ASSERT_DDB_OK(DDBMaskBorders(input.c_str(), output.c_str(), 15, false));
        EXPECT_TRUE(fs::exists(output));
    }

    // The raster helper masks the user's raster itself: the host makes no normalized copy of it, and
    // a raster masking does not cover is invalid arguments, as when the host masked it
    TEST_F(CAbi, MaskBordersReadsTheUsersRasterInTheHelper)
    {
        TestArea ta(TEST_NAME, true);
        GeoRasterSpec spec;
        spec.width = spec.height = 64;
        spec.value = [](int, int x, int y) { return x >= 8 && x < 56 && y >= 8 && y < 56 ? 128.0 : 0.0; };
        const auto input = testutils::createGeoRaster(ta.getPath("ortho.tif"), spec).string();
        spec.bands = 2;
        const auto twoBands = testutils::createGeoRaster(ta.getPath("two.tif"), spec).string();
        // RGB and near infrared: GDAL takes a fourth Byte band for alpha unless the file says otherwise
        spec.bands = 4;
        const auto fourBands = testutils::createGeoRaster(ta.getPath("four.tif"), spec).string();
        GDALDatasetH ds = GDALOpen(fourBands.c_str(), GA_Update);
        ASSERT_NE(ds, nullptr);
        GDALSetRasterColorInterpretation(GDALGetRasterBand(ds, 4), GCI_Undefined);
        GDALClose(ds);

        const uint64_t before = raster::inputCopiesMade();
        ASSERT_DDB_OK(DDBMaskBorders(input.c_str(), ta.getPath("masked.tif").string().c_str(), 15, false));
        EXPECT_EQ(raster::inputCopiesMade(), before) << "the host made a copy of the input";

        DDBMaskBordersOptions options{};
        options.structSize = sizeof(options);
        EXPECT_EQ(DDBMaskBordersEx(twoBands.c_str(), ta.getPath("two-masked.tif").string().c_str(), 15, false, &options),
                  DDBERR_INVALIDARGS);
        EXPECT_NE(std::string(DDBGetLastError()).find("1-band"), std::string::npos) << DDBGetLastError();
        EXPECT_FALSE(fs::exists(ta.getPath("two-masked.tif")));
        EXPECT_EQ(DDBMaskBordersEx(fourBands.c_str(), ta.getPath("four-masked.tif").string().c_str(), 15, false, &options),
                  DDBERR_INVALIDARGS);
    }

    // Calls `write(input, output)` with every form of an output path that names the input (the
    // same path, a dotted and a relative form, a symlink, a hard link): each call must fail
    // and leave the input as it was. Writers that replace an existing output deleted or
    // truncated their input before reading it.
    template <typename Write>
    void expectRejectsOutputThatIsTheInput(TestArea &ta, const fs::path &input, Write write)
    {
        const auto original = calculateHash(input);

        std::vector<fs::path> aliases = {input, ta.getFolder() / "." / input.filename(),
                                         fs::relative(input, fs::current_path())};
        std::error_code ec;
        const auto symlink = ta.getPath("symlink" + input.extension().string());
        fs::create_symlink(input, symlink, ec);
        if (!ec)
            aliases.push_back(symlink);
        const auto hardlink = ta.getPath("hardlink" + input.extension().string());
        fs::create_hard_link(input, hardlink, ec);
        if (!ec)
            aliases.push_back(hardlink);

        for (const auto &alias : aliases)
        {
            EXPECT_DDB_INVALID(write(input.string(), alias.string()));
            ASSERT_TRUE(fs::exists(input)) << alias;
            EXPECT_EQ(calculateHash(input), original) << alias;
        }
    }

    TEST_F(CAbi, MaskBordersRejectsOutputThatIsTheInput)
    {
        TestArea ta(TEST_NAME, true);
        expectRejectsOutputThatIsTheInput(ta, smallRaster(ta.getPath("ortho.tif")),
                                          [](const std::string &in, const std::string &out)
                                          { return DDBMaskBorders(in.c_str(), out.c_str(), 15, false); });
    }

    TEST_F(CAbi, ExportRasterRejectsOutputThatIsTheInput)
    {
        TestArea ta(TEST_NAME, true);
        expectRejectsOutputThatIsTheInput(ta, smallRaster(ta.getPath("ortho.tif")),
                                          [](const std::string &in, const std::string &out)
                                          {
                                              return DDBExportRaster(in.c_str(), out.c_str(), nullptr, nullptr, nullptr,
                                                                     nullptr, nullptr, nullptr);
                                          });
    }

    TEST_F(CAbi, GenerateThumbnailRejectsOutputThatIsTheInput)
    {
        TestArea ta(TEST_NAME, true);
        expectRejectsOutputThatIsTheInput(ta, smallRaster(ta.getPath("ortho.tif")),
                                          [](const std::string &in, const std::string &out)
                                          { return DDBGenerateThumbnail(in.c_str(), 64, out.c_str()); });
    }

    // ------------------------------------------------------------------ multispectral

    // Single-band rasters on the same grid, as a multispectral camera writes them
    std::vector<std::string> bandFiles(TestArea &ta, int count)
    {
        std::vector<std::string> files;
        for (int i = 0; i < count; i++)
            files.push_back(smallRaster(ta.getPath("band" + std::to_string(i + 1) + ".tif"), 1, 64).string());
        return files;
    }

    std::vector<const char *> cStrings(const std::vector<std::string> &strings)
    {
        std::vector<const char *> out;
        for (const auto &s : strings)
            out.push_back(s.c_str());
        return out;
    }

    TEST_F(CAbi, MergeMultispectral)
    {
        TestArea ta(TEST_NAME, true);
        const auto files = bandFiles(ta, 3);
        auto paths = cStrings(files);
        const auto merged = ta.getPath("merged.tif").string();
        char *out = nullptr;
        uint8_t *buf = nullptr;
        int size = 0;

        EXPECT_DDB_INVALID(DDBValidateMergeMultispectral(nullptr, 3, &out));
        EXPECT_DDB_INVALID(DDBValidateMergeMultispectral(paths.data(), 0, &out));
        EXPECT_DDB_INVALID(DDBValidateMergeMultispectral(paths.data(), 3, nullptr));

        EXPECT_DDB_INVALID(DDBPreviewMergeMultispectral(nullptr, 3, nullptr, 64, &buf, &size));
        EXPECT_DDB_INVALID(DDBPreviewMergeMultispectral(paths.data(), 0, nullptr, 64, &buf, &size));
        EXPECT_DDB_INVALID(DDBPreviewMergeMultispectral(paths.data(), 3, nullptr, 64, nullptr, &size));
        EXPECT_DDB_INVALID(DDBPreviewMergeMultispectral(paths.data(), 3, nullptr, 64, &buf, nullptr));
        EXPECT_DDB_INVALID(DDBPreviewMergeMultispectral(paths.data(), 3, "1,x,3", 64, &buf, &size));

        EXPECT_DDB_INVALID(DDBMergeMultispectral(nullptr, 3, merged.c_str()));
        EXPECT_DDB_INVALID(DDBMergeMultispectral(paths.data(), 1, merged.c_str()));
        EXPECT_DDB_INVALID(DDBMergeMultispectral(paths.data(), 3, nullptr));
        EXPECT_DDB_INVALID(DDBMergeMultispectral(paths.data(), 3, ""));

        // Null elements are skipped: nothing left to merge
        const char *nulls[] = {nullptr, nullptr, nullptr};
        EXPECT_DDB_INVALID(DDBPreviewMergeMultispectral(nulls, 3, nullptr, 64, &buf, &size));
        EXPECT_DDB_INVALID(DDBMergeMultispectral(nulls, 3, merged.c_str()));
        ASSERT_DDB_OK(DDBValidateMergeMultispectral(nulls, 3, &out));
        EXPECT_EQ(json::parse(take(out))["ok"], false);

        ASSERT_DDB_OK(DDBValidateMergeMultispectral(paths.data(), 3, &out));
        const auto validation = json::parse(take(out));
        EXPECT_EQ(validation["ok"], true) << validation.dump();
        EXPECT_EQ(validation["summary"]["totalBands"], 3);

        ASSERT_DDB_OK(DDBPreviewMergeMultispectral(paths.data(), 3, nullptr, 64, &buf, &size));
        EXPECT_FALSE(takeBuffer(buf, size).empty());

        ASSERT_DDB_OK(DDBMergeMultispectral(paths.data(), 3, merged.c_str()));
        GDALDatasetUniquePtr ds(GDALDataset::Open(merged.c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY));
        ASSERT_TRUE(ds);
        EXPECT_EQ(ds->GetRasterCount(), 3);
    }

    // ------------------------------------------------------------------ alignment

    TEST_F(CAbi, AlignRaster)
    {
        TestArea ta(TEST_NAME, true);
        const auto reference = smallRaster(ta.getPath("reference.tif"), 3, 256).string();
        const auto source = smallRaster(ta.getPath("source.tif"), 3, 256).string();
        const auto aligned = ta.getPath("aligned.tif").string();
        char *out = nullptr;

        EXPECT_DDB_INVALID(DDBValidateAlignRaster(nullptr, reference.c_str(), &out));
        EXPECT_DDB_INVALID(DDBValidateAlignRaster(source.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBValidateAlignRaster(source.c_str(), reference.c_str(), nullptr));

        EXPECT_DDB_INVALID(DDBAlignRaster(nullptr, reference.c_str(), aligned.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBAlignRaster(source.c_str(), nullptr, aligned.c_str(), nullptr, &out));
        EXPECT_DDB_INVALID(DDBAlignRaster(source.c_str(), reference.c_str(), nullptr, nullptr, &out));
        EXPECT_DDB_INVALID(DDBAlignRaster(source.c_str(), reference.c_str(), aligned.c_str(), nullptr, nullptr));
        EXPECT_DDB_INVALID(DDBAlignRaster(source.c_str(), reference.c_str(), aligned.c_str(), "nosuchmode", &out));

        ASSERT_DDB_OK(DDBValidateAlignRaster(source.c_str(), reference.c_str(), &out));
        EXPECT_TRUE(json::parse(take(out)).is_object());

        ASSERT_DDB_OK(DDBAlignRaster(source.c_str(), reference.c_str(), aligned.c_str(), "translation", &out));
        EXPECT_TRUE(json::parse(take(out)).is_object());
        EXPECT_TRUE(fs::exists(aligned));
    }

    // ------------------------------------------------------------------ outputs that exist

    // Expects the call to fail with `code` and a message of its own
#define EXPECT_DDB_FAILS(code, call)                                   \
    do                                                                 \
    {                                                                  \
        DDBSetLastError("stale");                                      \
        EXPECT_EQ((call), (code)) << #call;                            \
        EXPECT_STRNE(DDBGetLastError(), "") << #call;                  \
        EXPECT_STRNE(DDBGetLastError(), "stale") << #call;             \
    } while (0)

    // The options of an Ex variant that writes one output: every byte zero but these
    template <typename Options>
    Options writeOptions(bool overwrite)
    {
        Options options{};
        options.structSize = sizeof(Options);
        options.overwrite = overwrite;
        return options;
    }

    // Whether a private folder of a writer (".<command>-stage-...") is left in folder
    bool hasStagingFolder(const fs::path &folder)
    {
        for (const auto &entry : fs::directory_iterator(folder))
            if (entry.path().filename().string().find("-stage-") != std::string::npos)
                return true;
        return false;
    }

    // Over an output that exists: the export of 2.0 refuses it, and so does its Ex variant without
    // overwrite, both leaving it as it was; options the variant does not know are refused; with
    // overwrite the variant replaces it, and leaves no private folder behind
    template <typename Options, typename Old, typename Ex>
    void expectReplacedOnlyWithOverwrite(const fs::path &output, Old oldCall, Ex exCall)
    {
        std::ofstream(output, std::ios::binary) << "an output that exists";
        const auto original = calculateHash(output);

        EXPECT_DDB_INVALID(oldCall());
        EXPECT_NE(std::string(DDBGetLastError()).find("already exists"), std::string::npos) << DDBGetLastError();
        const Options keep = writeOptions<Options>(false);
        EXPECT_DDB_FAILS(DDBERR_EXCEPTION, exCall(&keep));
        EXPECT_NE(std::string(DDBGetLastError()).find("already exists"), std::string::npos) << DDBGetLastError();

        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, exCall(nullptr));
        Options tooSmall = writeOptions<Options>(true);
        tooSmall.structSize = 4;
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, exCall(&tooSmall));
        Options reservedSet = writeOptions<Options>(true);
        reservedSet.reserved[2] = 1;
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, exCall(&reservedSet));
        // A struct of a later ABI that sets a field this library does not know
        struct Later
        {
            Options known;
            uint64_t unknown;
        } later{};
        later.known = writeOptions<Options>(true);
        later.known.structSize = sizeof(Later);
        later.unknown = 1;
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, exCall(&later.known));
        EXPECT_EQ(calculateHash(output), original);

        const Options replace = writeOptions<Options>(true);
        ASSERT_DDB_OK(exCall(&replace));
        EXPECT_NE(calculateHash(output), original);
        EXPECT_FALSE(hasStagingFolder(output.parent_path()));
    }

    TEST_F(CAbi, MaskBordersExReplacesAnExistingOutputOnlyWithOverwrite)
    {
        TestArea ta(TEST_NAME, true);
        const auto input = smallRaster(ta.getPath("ortho.tif"));
        const auto output = ta.getPath("masked.tif");
        const auto inputText = input.string();
        const auto outputText = output.string();
        // A mask of an earlier run that GDAL kept outside the raster: it goes with the raster
        std::ofstream(output.string() + ".msk", std::ios::binary) << "a stale external mask";

        expectReplacedOnlyWithOverwrite<DDBMaskBordersOptions>(
            output, [&] { return DDBMaskBorders(inputText.c_str(), outputText.c_str(), 15, false); },
            [&](const DDBMaskBordersOptions *options)
            { return DDBMaskBordersEx(inputText.c_str(), outputText.c_str(), 15, false, options); });
        EXPECT_FALSE(fs::exists(output.string() + ".msk"));

        const auto keep = writeOptions<DDBMaskBordersOptions>(true);
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMaskBordersEx(nullptr, outputText.c_str(), 15, false, &keep));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMaskBordersEx(inputText.c_str(), "", 15, false, &keep));

        // The input is never the output, with overwrite too
        const auto original = calculateHash(input);
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMaskBordersEx(inputText.c_str(), inputText.c_str(), 15, false, &keep));
        EXPECT_EQ(calculateHash(input), original);
    }

    TEST_F(CAbi, MergeMultispectralExReplacesAnExistingOutputOnlyWithOverwrite)
    {
        TestArea ta(TEST_NAME, true);
        const auto files = bandFiles(ta, 3);
        auto paths = cStrings(files);
        const auto output = ta.getPath("merged.tif");
        const auto outputText = output.string();

        expectReplacedOnlyWithOverwrite<DDBMergeMultispectralOptions>(
            output, [&] { return DDBMergeMultispectral(paths.data(), 3, outputText.c_str()); },
            [&](const DDBMergeMultispectralOptions *options)
            { return DDBMergeMultispectralEx(paths.data(), 3, outputText.c_str(), options); });

        const auto keep = writeOptions<DDBMergeMultispectralOptions>(true);
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMergeMultispectralEx(nullptr, 3, outputText.c_str(), &keep));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMergeMultispectralEx(paths.data(), 1, outputText.c_str(), &keep));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMergeMultispectralEx(paths.data(), 3, "", &keep));

        // A band is never the output, with overwrite too
        const auto original = calculateHash(files[1]);
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBMergeMultispectralEx(paths.data(), 3, files[1].c_str(), &keep));
        EXPECT_EQ(calculateHash(files[1]), original);
    }

    TEST_F(CAbi, AlignRasterExReplacesAnExistingOutputOnlyWithOverwrite)
    {
        TestArea ta(TEST_NAME, true);
        const auto reference = smallRaster(ta.getPath("reference.tif"), 3, 256).string();
        const auto source = smallRaster(ta.getPath("source.tif"), 3, 256).string();
        const auto output = ta.getPath("aligned.tif");
        const auto outputText = output.string();
        char *out = nullptr;

        expectReplacedOnlyWithOverwrite<DDBAlignRasterOptions>(
            output,
            [&] { return DDBAlignRaster(source.c_str(), reference.c_str(), outputText.c_str(), "translation", &out); },
            [&](const DDBAlignRasterOptions *options)
            {
                const DDBErr err = DDBAlignRasterEx(source.c_str(), reference.c_str(), outputText.c_str(), "translation",
                                                    options, &out);
                if (err == DDBERR_NONE) {
                    EXPECT_TRUE(json::parse(take(out)).is_object());
                }
                return err;
            });

        const auto keep = writeOptions<DDBAlignRasterOptions>(true);
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS,
                         DDBAlignRasterEx(nullptr, reference.c_str(), outputText.c_str(), nullptr, &keep, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS,
                         DDBAlignRasterEx(source.c_str(), reference.c_str(), outputText.c_str(), nullptr, &keep, nullptr));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS,
                         DDBAlignRasterEx(source.c_str(), reference.c_str(), outputText.c_str(), "nosuchmode", &keep, &out));

        // The source and the reference are never the output, with overwrite too
        const auto original = calculateHash(reference);
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS,
                         DDBAlignRasterEx(source.c_str(), reference.c_str(), reference.c_str(), nullptr, &keep, &out));
        EXPECT_EQ(calculateHash(reference), original);
    }
    TEST_F(CAbi, RescanEx2)
    {
        Dataset ds(TEST_NAME);
        ds.add("docs/b.md", "# b");
        char *out = nullptr;
        const char *aPath[] = {"a.txt"};

        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(nullptr, &out, aPath, 1, "", "", true));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), nullptr, aPath, 1, "", "", true));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), &out, aPath, -1, "", "", true));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), &out, nullptr, 1, "", "", true));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), &out, aPath, 1, "nosuchtype", "", true));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), &out, aPath, 1, "", "*.md", true));
        const char *refused[] = {"../a.txt"};
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), &out, refused, 1, "", "", true));
        const char *root[] = {""};
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBRescanEx2(ds.path().c_str(), &out, root, 1, "", "", true));
        const char *unknown[] = {"nope.txt"};
        EXPECT_DDB_FAILS(DDBERR_NOTFOUND, DDBRescanEx2(ds.path().c_str(), &out, unknown, 1, "", "", true));

        // No paths: the whole index
        ASSERT_DDB_OK(DDBRescanEx2(ds.path().c_str(), &out, nullptr, 0, nullptr, nullptr, true));
        EXPECT_EQ(json::parse(take(out)).size(), 2u);

        // A path in its other spelling is the entry; a folder is the entries below it
        const char *paths[] = {"docs\\", "./a.txt", "nope.txt"};
        ASSERT_DDB_OK(DDBRescanEx2(ds.path().c_str(), &out, paths, 3, "", "", false));
        const auto j = json::parse(take(out));
        ASSERT_EQ(j.size(), 3u);
        EXPECT_EQ(j[0]["path"], "nope.txt");
        EXPECT_EQ(j[0]["success"], false);
        EXPECT_EQ(j[0]["error"], "Not in index: nope.txt");
        EXPECT_EQ(j[1]["path"], "a.txt");
        EXPECT_EQ(j[1]["success"], true);
        EXPECT_TRUE(j[1].contains("buildKey"));
        EXPECT_EQ(j[2]["path"], "docs/b.md");
        EXPECT_EQ(j[2]["success"], true);
    }

    TEST_F(CAbi, FindCoverage)
    {
        Dataset ds(TEST_NAME);
        char *out = nullptr;
        const char *point = R"({"type":"Point","coordinates":[9.0005,45.0003]})";

        // Every argument that is wrong is DDBERR_INVALIDARGS
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(nullptr, point, nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage("", point, nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, nullptr, nullptr));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), nullptr, nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), "", nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), "{", nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), R"({"type":"MultiPoint","coordinates":[[9,45]]})", nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), R"({"type":"Point","coordinates":[9,91]})", nullptr, &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, "{", &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, "[]", &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, R"({"limit":0})", &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, R"({"limit":101})", &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, R"({"limit":"3"})", &out));
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS, DDBFindCoverage(ds.path().c_str(), point, R"({"limits":3})", &out));
        // A valid polygon across the antimeridian: its box goes around the world
        EXPECT_DDB_FAILS(DDBERR_INVALIDARGS,
                         DDBFindCoverage(ds.path().c_str(), R"({"type":"Polygon","coordinates":[[[179.9,44],[-179.9,44],[-179.9,46],[179.9,46],[179.9,44]]]})",
                                         nullptr, &out));
        EXPECT_NE(std::string(DDBGetLastError()).find("antimeridian"), std::string::npos);
        EXPECT_EQ(out, nullptr);

        // A dataset with no images, with the default options in any of their spellings
        for (const char *options : {static_cast<const char *>(nullptr), "", "{}", R"({"limit":20})"})
        {
            ASSERT_DDB_OK(DDBFindCoverage(ds.path().c_str(), point, options, &out));
            EXPECT_EQ(take(out), "[]");
        }

        // Two images whose footprints are rectangles of 0.001 degrees around their centres, one beside the other
        const auto insert = [&](const char *path, double lon)
        {
            auto q = ds.db->query("INSERT INTO entries (path, hash, type, properties, mtime, size, depth, point_geom, polygon_geom) "
                                  "VALUES (?, ?, 3, '{}', 0, 1, 0, GeomFromText(?, 4326), GeomFromText(?, 4326))");
            q->bind(1, std::string(path));
            q->bind(2, std::string(path));
            const auto number = [](double v) { return std::to_string(v); };
            q->bind(3, "POINT Z (" + number(lon) + " 45.0003 300)");
            q->bind(4, "POLYGONZ ((" + number(lon - 0.0005) + " 45.0008 200, " + number(lon - 0.0005) + " 44.9998 200, " +
                           number(lon + 0.0005) + " 44.9998 200, " + number(lon + 0.0005) + " 45.0008 200, " +
                           number(lon - 0.0005) + " 45.0008 200))");
            q->execute();
        };
        insert("far.jpg", 9.0007);
        insert("near.jpg", 9.0004);

        ASSERT_DDB_OK(DDBFindCoverage(ds.path().c_str(), point, nullptr, &out));
        const auto j = json::parse(take(out));
        ASSERT_EQ(j.size(), 2u);
        for (const auto &element : j)
        {
            EXPECT_EQ(element.size(), 4u);
            EXPECT_TRUE(element["path"].is_string());
            EXPECT_TRUE(element["score"].is_number());
            EXPECT_EQ(element["overlap"], 1.0);
            // The camera parameters are not in the properties
            EXPECT_TRUE(element["pixel"].is_null());
        }
        EXPECT_EQ(j[0]["path"], "near.jpg");
        EXPECT_EQ(j[1]["path"], "far.jpg");
        EXPECT_LT(j[0]["score"].get<double>(), j[1]["score"].get<double>());

        // The limit, and a polygon that holds only one of them
        ASSERT_DDB_OK(DDBFindCoverage(ds.path().c_str(), point, R"({"limit":1})", &out));
        EXPECT_EQ(json::parse(take(out)).size(), 1u);
        const char *polygon = R"({"type":"Polygon","coordinates":[[[9.0010,45.0002],[9.0012,45.0002],[9.0012,45.0004],[9.0010,45.0004]]]})";
        ASSERT_DDB_OK(DDBFindCoverage(ds.path().c_str(), polygon, nullptr, &out));
        const auto onlyFar = json::parse(take(out));
        ASSERT_EQ(onlyFar.size(), 1u);
        EXPECT_EQ(onlyFar[0]["path"], "far.jpg");
        EXPECT_GT(onlyFar[0]["overlap"].get<double>(), 0.0);
        EXPECT_LE(onlyFar[0]["overlap"].get<double>(), 1.0);

        // Nothing there
        ASSERT_DDB_OK(DDBFindCoverage(ds.path().c_str(), R"({"type":"Point","coordinates":[10,46]})", nullptr, &out));
        EXPECT_EQ(take(out), "[]");
    }

}

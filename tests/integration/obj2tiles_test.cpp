/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "3d.h"
#include "fs.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "obj2tiles_runner.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"


namespace {

using namespace ddb;

// A path that cannot exist as an executable; used to force "binary unavailable".
#ifdef _WIN32
constexpr const char* kBogusBinary = "Z:\\nonexistent\\Obj2Tiles_missing.exe";
#else
constexpr const char* kBogusBinary = "/nonexistent/Obj2Tiles_missing";
#endif

TEST(obj2tiles, seededOutputRejectedBeforeToolRuns) {
    TestArea ta(TEST_NAME, true);
    const fs::path output = ta.getFolder("out");
    writeFile(output / "tileset.json", "old tileset");
    writeFile(output / "keep.bin", "old artifact");
    obj2tiles::Obj2TilesOptions opts;
    std::string error;
    // A bogus executable/input proves validation precedes any tool launch.
    EXPECT_FALSE(obj2tiles::runObj2Tiles("missing.obj", output, opts, error, kBogusBinary));
    EXPECT_NE(error.find("must be absent or empty"), std::string::npos) << error;
    const auto content = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    EXPECT_EQ(content(output / "tileset.json"), "old tileset");
    EXPECT_EQ(content(output / "keep.bin"), "old artifact");
    EXPECT_EQ(fs::file_size(output / "tileset.json"), 11u);
    EXPECT_EQ(fs::file_size(output / "keep.bin"), 12u);
    EXPECT_EQ(std::distance(fs::directory_iterator(output), fs::directory_iterator()), 2);
}

// End-to-end LOCAL (non-georeferenced) generation: with no sidecar the tileset
// must use the identity transform. Disabled on CI (needs the Obj2Tiles binary).
MANUAL_TEST(obj2tiles, endToEndGeneration) {
    if (ddb::obj2tiles::findObj2TilesBinary(true).empty())
        GTEST_SKIP() << "Obj2Tiles binary not available";

    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");

    const fs::path out = ta.getPath("out3dtiles");
    const std::string tileset = ddb::buildModel3DTiles(obj.string(), out.string(), {.overwrite = true});
    ASSERT_TRUE(fs::exists(tileset));
    ASSERT_TRUE(fs::exists(out / "tileset.json"));

    std::ifstream in(tileset);
    json j;
    in >> j;
    ASSERT_TRUE(j.contains("root") && j["root"].contains("transform"));
    const auto t = j["root"]["transform"];
    ASSERT_EQ(t.size(), 16u);
    // Local mode -> identity transform: zero translation column (indices 12,13,14).
    const double tx = t[12].get<double>(), ty = t[13].get<double>(), tz = t[14].get<double>();
    EXPECT_NEAR(std::abs(tx) + std::abs(ty) + std::abs(tz), 0.0, 1e-9);
}

// A model georeferenced by a projected CRS and an offset (ODM's coords.txt) is placed at the WGS84
// position of the offset point: the translation of the root transform is its ECEF position, which
// PROJ gives as (-152070.337, -4367817.964, 4629817.481) for EPSG:32615 (576705, 5188170).
// Disabled on CI (needs the Obj2Tiles binary).
MANUAL_TEST(obj2tiles, endToEndGenerationWithAProjectedGeoref) {
    if (ddb::obj2tiles::findObj2TilesBinary(true).empty())
        GTEST_SKIP() << "Obj2Tiles binary not available";

    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
    writeFile(ta.getPath("coords.txt"), "WGS84 UTM 15N\n576705 5188170\n");

    const std::string tileset = ddb::buildModel3DTiles(obj.string(), ta.getPath("out3dtiles").string(), {.overwrite = true});
    std::ifstream in(tileset);
    json j;
    in >> j;
    const auto t = j["root"]["transform"];
    ASSERT_EQ(t.size(), 16u);
    EXPECT_NEAR(t[12].get<double>(), -152070.337, 0.01);
    EXPECT_NEAR(t[13].get<double>(), -4367817.964, 0.01);
    EXPECT_NEAR(t[14].get<double>(), 4629817.481, 0.01);
}

// --- Georeferencing detection (CI-safe: pure function, no binary needed) ---

TEST(obj2tiles, detectGeorefFromAJsonSidecarWithAnOrigin) {
    struct Case {
        const char *sidecar, *content;
        double latitude, longitude, altitude;
    };
    const std::vector<Case> cases = {
        {"georef.json", R"({"latitude": 45.5, "longitude": 9.25, "altitude": 120.0})", 45.5, 9.25, 120.0},
        // ODM convention; altitude omitted -> defaults to 0.
        {"reference_lla.json", R"({"latitude": -33.86, "longitude": 151.21})", -33.86, 151.21, 0.0},
        // <stem>.geo.json uses short keys.
        {"model.geo.json", R"({"lat": 10.0, "lon": 20.0, "alt": 5.0})", 10.0, 20.0, 5.0},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.sidecar);
        TestArea ta(TEST_NAME, true);
        const fs::path obj = ta.getPath("model.obj");
        writeFile(obj, "v 0 0 0\n");
        writeFile(ta.getPath(c.sidecar), c.content);

        const auto g = detectLocalFrameGeoref(obj.string());
        EXPECT_TRUE(g.has_value());
        if (!g.has_value()) continue;
        EXPECT_NEAR(g->origin.latitude, c.latitude, 1e-9);
        EXPECT_NEAR(g->origin.longitude, c.longitude, 1e-9);
        EXPECT_NEAR(g->origin.altitude, c.altitude, 1e-9);
    }

    // An origin that is not on the Earth is none
    TestArea ta(TEST_NAME, true);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, "v 0 0 0\n");
    writeFile(ta.getPath("georef.json"), R"({"latitude": 999.0, "longitude": 9.0})");
    EXPECT_FALSE(detectLocalFrameGeoref(obj.string()).has_value());
}

// getModelInfo reads a model's local-space bounding box (used to derive a
// georeferenced model's WGS84 footprint). A simple OBJ with known vertices must
// yield exactly those bounds.
TEST(obj2tiles, getModelInfoBounds) {
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("box.obj");
    writeFile(obj,
                 "v 0 0 0\n"
                 "v 10 0 0\n"
                 "v 0 20 0\n"
                 "v 0 0 5\n"
                 "f 1 2 3\n"
                 "f 1 4 2\n");

    ModelInfo info;
    ASSERT_TRUE(getModelInfo(obj.string(), info));
    EXPECT_TRUE(info.hasBounds);
    EXPECT_NEAR(info.minX, 0.0, 1e-6);
    EXPECT_NEAR(info.maxX, 10.0, 1e-6);
    EXPECT_NEAR(info.minY, 0.0, 1e-6);
    EXPECT_NEAR(info.maxY, 20.0, 1e-6);
    EXPECT_NEAR(info.minZ, 0.0, 1e-6);
    EXPECT_NEAR(info.maxZ, 5.0, 1e-6);
}

// A missing / unreadable model must fail gracefully (false, no throw) so indexing
// proceeds without a footprint instead of aborting.
TEST(obj2tiles, getModelInfoMissingReturnsFalse) {
    TestArea ta(TEST_NAME);
    ModelInfo info;
    EXPECT_FALSE(getModelInfo(ta.getPath("does_not_exist.obj").string(), info));
}

// The tile hierarchy a face count gives, at both sides of the bounds of its bands: above a single tile, an
// octree of one division whose levels keep a quarter of the triangles, as deep as keeps the finest tiles at
// 100K triangles or fewer
TEST(obj2tiles, computeOptsOfEachBandOfFaceCounts) {
    struct Band {
        uint64_t faces;
        int lods, divisions;
        bool octree;
        int ktx2Threads;  // the encoder gets its own threads while the finest tiles are 16 at most
    };
    const std::vector<Band> bands = {
        {9999, 1, 0, false, 4},  // a single tile
        {10000, 1, 1, true, 4},
        {400000, 1, 1, true, 4},
        {400001, 2, 1, true, 4},
        {1600000, 2, 1, true, 4},
        {1600001, 3, 1, true, 0},  // 64 finest tiles already keep the cores busy
        {6400000, 3, 1, true, 0},
        {6400001, 4, 1, true, 0},
        {25600000, 4, 1, true, 0},
        {25600001, 5, 1, true, 0},
        {102400000, 5, 1, true, 0},
        {102400001, 6, 1, true, 0},
        {UINT64_MAX, 6, 1, true, 0},
    };
    for (const auto& band : bands) {
        SCOPED_TRACE(band.faces);
        ModelInfo info;
        info.faceCount = band.faces;
        const auto opts = computeObj2TilesOpts(info);
        EXPECT_EQ(opts.lods, band.lods);
        EXPECT_EQ(opts.divisions, band.divisions);
        EXPECT_EQ(opts.octree, band.octree);
        EXPECT_EQ(opts.lodRatio, band.octree ? std::optional<double>(0.25) : std::nullopt);
        EXPECT_EQ(opts.ktx2Threads, band.ktx2Threads);
        EXPECT_EQ(opts.textureFormat, "Ktx2");
        EXPECT_EQ(opts.ktx2Quality, 192);
        EXPECT_EQ(opts.splitStrategy, "VertexMedian");
        // The depth never exceeds 6, 4096 finest tiles
        EXPECT_LE(opts.octree ? opts.lods + opts.divisions - 1 : opts.divisions, 6);
    }
}

// ---------------------------------------------------------------------------
// DDB_OBJ2TILES_MAX_CORES -> DOTNET_PROCESSOR_COUNT in the child only.
// A fake Obj2Tiles (POSIX shell script) dumps its environment; the tests check
// only the child's environment (the runtime effect is measured manually).
// ---------------------------------------------------------------------------

#ifdef _WIN32
#define SKIP_WITHOUT_POSIX_SHELL() GTEST_SKIP() << "fake Obj2Tiles is a POSIX shell script"
#else
#define SKIP_WITHOUT_POSIX_SHELL() \
    do {                           \
    } while (0)
#endif

// Writes a fake Obj2Tiles that records its environment in <out>/env.txt and
// writes a tileset.json (argv: input output ...).
fs::path writeEnvDumpingObj2Tiles(const fs::path& dir) {
    const fs::path script = dir / "fake_obj2tiles_env.sh";
    writeFile(script,
                 "#!/bin/sh\n"
                 "out=\"$2\"\n"
                 "mkdir -p \"$out\"\n"
                 "env > \"$out/env.txt\"\n"
                 "echo '{\"asset\":{\"version\":\"1.0\"},\"geometricError\":0,\"root\":{}}' > "
                 "\"$out/tileset.json\"\n");
    fs::permissions(script, fs::perms::owner_all, fs::perm_options::replace);
    return script;
}

// Runs the fake binary with DDB_OBJ2TILES_MAX_CORES = cap and returns every
// DOTNET_PROCESSOR_COUNT value seen by the child.
std::vector<std::string> childProcessorCounts(TestArea& ta, const std::string& label, const std::string& cap) {
    setEnv("DDB_OBJ2TILES_MAX_CORES", cap);

    const fs::path dir = ta.getFolder("env_" + label);
    const fs::path script = writeEnvDumpingObj2Tiles(dir);
    const fs::path obj = dir / "model.obj";
    writeFile(obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
    const fs::path out = dir / "out";
    io::assureIsRemoved(out);

    obj2tiles::Obj2TilesOptions opts;
    std::string err;
    const bool ok = obj2tiles::runObj2Tiles(obj, out, opts, err, script);
    EXPECT_TRUE(ok) << label << ": " << err;

    std::vector<std::string> values;
    std::ifstream in((out / "env.txt").string());
    std::string line;
    const std::string key = "DOTNET_PROCESSOR_COUNT=";
    while (std::getline(in, line))
        if (line.rfind(key, 0) == 0) values.push_back(line.substr(key.size()));
    return values;
}

TEST(obj2tiles, maxCoresOverridesInheritedValue) {
    SKIP_WITHOUT_POSIX_SHELL();
    EnvVarGuard capGuard("DDB_OBJ2TILES_MAX_CORES");
    EnvVarGuard dotnetGuard("DOTNET_PROCESSOR_COUNT");
    setEnv("DOTNET_PROCESSOR_COUNT", "64");
    TestArea ta(TEST_NAME);

    // Exactly one DOTNET_PROCESSOR_COUNT entry, with the cap's value.
    EXPECT_EQ(childProcessorCounts(ta, "override", "1"), std::vector<std::string>{"1"});
    // The parent's value is untouched.
    ASSERT_NE(std::getenv("DOTNET_PROCESSOR_COUNT"), nullptr);
    EXPECT_STREQ(std::getenv("DOTNET_PROCESSOR_COUNT"), "64");
}

TEST(obj2tiles, maxCoresClampedToHardwareConcurrency) {
    SKIP_WITHOUT_POSIX_SHELL();
    const unsigned int hw = std::thread::hardware_concurrency();
    if (hw == 0) GTEST_SKIP() << "hardware_concurrency() unknown: no clamp applies";
    EnvVarGuard capGuard("DDB_OBJ2TILES_MAX_CORES");
    EnvVarGuard dotnetGuard("DOTNET_PROCESSOR_COUNT");
    unsetEnv("DOTNET_PROCESSOR_COUNT");
    TestArea ta(TEST_NAME);

    EXPECT_EQ(childProcessorCounts(ta, "above", std::to_string(hw + 7)),
              std::vector<std::string>{std::to_string(hw)});
    EXPECT_EQ(childProcessorCounts(ta, "exact", std::to_string(hw)),
              std::vector<std::string>{std::to_string(hw)});
    EXPECT_EQ(childProcessorCounts(ta, "huge", "1000000"),
              std::vector<std::string>{std::to_string(hw)});
}

// Failures carry the exit code or signal number and the output tail.
TEST(obj2tiles, runReportsExitCodeSignalAndTail) {
    SKIP_WITHOUT_POSIX_SHELL();
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");

    const fs::path failing = ta.getPath("fake_fail.sh");
    writeFile(failing, "#!/bin/sh\necho 'first line'\necho 'fake Obj2Tiles failure' >&2\nexit 3\n");
    fs::permissions(failing, fs::perms::owner_all, fs::perm_options::replace);

    obj2tiles::Obj2TilesOptions opts;
    std::string err;
    EXPECT_FALSE(obj2tiles::runObj2Tiles(obj, ta.getPath("out_fail"), opts, err, failing));
    EXPECT_NE(err.find("exited with code 3"), std::string::npos) << err;
    EXPECT_NE(err.find("fake Obj2Tiles failure"), std::string::npos) << err;

    const fs::path killed = ta.getPath("fake_killed.sh");
    writeFile(killed, "#!/bin/sh\necho 'about to die'\nkill -9 $$\n");
    fs::permissions(killed, fs::perms::owner_all, fs::perm_options::replace);
    err.clear();
    EXPECT_FALSE(obj2tiles::runObj2Tiles(obj, ta.getPath("out_killed"), opts, err, killed));
    EXPECT_NE(err.find("signal 9"), std::string::npos) << err;
    EXPECT_NE(err.find("about to die"), std::string::npos) << err;

    // Exit 0 without a tileset is still a failure, and reports the output tail.
    const fs::path noTileset = ta.getPath("fake_no_tileset.sh");
    writeFile(noTileset, "#!/bin/sh\necho 'Loading model'\necho 'Unhandled: could not write tiles' >&2\nexit 0\n");
    fs::permissions(noTileset, fs::perms::owner_all, fs::perm_options::replace);
    err.clear();
    EXPECT_FALSE(obj2tiles::runObj2Tiles(obj, ta.getPath("out_none"), opts, err, noTileset));
    EXPECT_NE(err.find("tileset.json is missing"), std::string::npos) << err;
    EXPECT_NE(err.find("Loading model"), std::string::npos) << err;
    EXPECT_NE(err.find("Unhandled: could not write tiles"), std::string::npos) << err;
}

}  // namespace

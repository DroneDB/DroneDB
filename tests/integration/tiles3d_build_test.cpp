/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// 3D Tiles integration: safe tiles rebuild, the Model build producing
// bm3d + best-effort tiles and the input dispatch of buildModel3DTiles
// for PLY and glTF.
//
// The safe-rebuild tests drive buildModel3DTiles with a fake Obj2Tiles (a POSIX shell
// script that records its arguments and writes a tileset, or fails), so they do
// not depend on the real binary; they are skipped on Windows. Tests that need the
// real Obj2Tiles are skipped when it is not available.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "3d.h"
#include "build.h"
#include "build_layout.h"
#include "build_manifest.h"
#include "buildlock.h"
#include "dbops.h"
#include "ddb.h"
#include "entry.h"
#include "exceptions.h"
#include "fake_model_tools.h"
#include "fs.h"
#include "gtest/gtest.h"
#include "json.h"
#include "logger.h"
#include "obj2tiles_runner.h"
#include "plyconv.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "utils.h"


namespace {

using namespace ddb;

#ifdef _WIN32
constexpr const char* kBogusBinary = "Z:\\nonexistent\\Obj2Tiles_missing.exe";
#else
constexpr const char* kBogusBinary = "/nonexistent/Obj2Tiles_missing";
#endif

// Refreshes the Obj2Tiles discovery cache on entry and exit, and unsets
// DDB_OBJ2TILES_PATH on exit, so a test never leaks its binary to the next one.
struct Obj2TilesEnvReset {
    Obj2TilesEnvReset() { obj2tiles::findObj2TilesBinary(true); }
    ~Obj2TilesEnvReset() {
        unsetEnv("DDB_OBJ2TILES_PATH");
        obj2tiles::findObj2TilesBinary(true);
    }
};

void usePath(const fs::path& binary) {
    setEnv("DDB_OBJ2TILES_PATH", binary.string());
    obj2tiles::findObj2TilesBinary(true);
}

std::string readText(const fs::path& p) {
    std::ifstream in(p.string(), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> readLines(const fs::path& p) {
    std::ifstream in(p.string(), std::ios::binary);
    std::vector<std::string> lines;
    std::string l;
    while (std::getline(in, l))
        lines.push_back(l);
    return lines;
}

// Fake Obj2Tiles (POSIX shell). "ok" records its arguments and a copy of its
// input in the output folder and writes a tileset.json; "fail" exits non-zero.
fs::path writeFakeObj2Tiles(const fs::path& dir, bool succeed) {
    const fs::path script = dir / (succeed ? "fake_obj2tiles_ok.sh" : "fake_obj2tiles_fail.sh");
    if (succeed)
        writeFile(script,
                  "#!/bin/sh\n"
                  "out=\"$2\"\n"
                  "mkdir -p \"$out\"\n"
                  "printf '%s\\n' \"$@\" > \"$out/args.txt\"\n"
                  "cp \"$1\" \"$out/input.copy\"\n"
                  "echo '{\"asset\":{\"version\":\"1.0\"},\"geometricError\":0,\"root\":{}}' > "
                  "\"$out/tileset.json\"\n");
    else
        writeFile(script,
                  "#!/bin/sh\n"
                  "echo 'fake Obj2Tiles failure' >&2\n"
                  "exit 3\n");
    fs::permissions(script, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec,
                    fs::perm_options::replace);
    return script;
}

#ifdef _WIN32
#define SKIP_WITHOUT_POSIX_SHELL() GTEST_SKIP() << "fake Obj2Tiles is a POSIX shell script"
#else
#define SKIP_WITHOUT_POSIX_SHELL() \
    do {                           \
    } while (0)
#endif

#define SKIP_WITHOUT_OBJ2TILES()                                  \
    do {                                                          \
        if (obj2tiles::findObj2TilesBinary(true).empty())         \
            GTEST_SKIP() << "Obj2Tiles binary not available";     \
    } while (0)

// n x n grid of vertices (2 (n-1)^2 triangles) as a dependency-free OBJ.
std::string gridObj(int n = 4) {
    std::ostringstream o;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
            o << "v " << i << " " << j << " " << ((i + j) % 3) * 0.25 << "\n";
    for (int j = 0; j + 1 < n; ++j)
        for (int i = 0; i + 1 < n; ++i) {
            const int a = j * n + i + 1, b = a + 1, c = a + n + 1, d = a + n;
            o << "f " << a << " " << b << " " << c << "\nf " << a << " " << c << " " << d << "\n";
        }
    return o.str();
}

// n x n grid as an ASCII PLY mesh with uchar vertex colours (the shape of an untextured PLY with colours).
std::string gridPly(int n = 6) {
    std::ostringstream o;
    o << "ply\nformat ascii 1.0\ncomment synthetic\n"
      << "element vertex " << n * n << "\n"
      << "property float x\nproperty float y\nproperty float z\n"
      << "property uchar red\nproperty uchar green\nproperty uchar blue\n"
      << "element face " << 2 * (n - 1) * (n - 1) << "\n"
      << "property list uchar int vertex_indices\nend_header\n";
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
            o << i * 0.5 << " " << j * 0.5 << " " << std::sin(i * 0.3) << " " << (i * 40) % 256 << " "
              << (j * 40) % 256 << " " << 128 << "\n";
    for (int j = 0; j + 1 < n; ++j)
        for (int i = 0; i + 1 < n; ++i) {
            const int a = j * n + i, b = a + 1, c = a + n + 1, d = a + n;
            o << "3 " << a << " " << b << " " << c << "\n3 " << a << " " << c << " " << d << "\n";
        }
    return o.str();
}

// A glTF quad (2 triangles) with POSITION + COLOR_0 and no TEXCOORD, external .bin.
void writeNoUvGltf(const fs::path& gltf) {
    const float pos[] = {0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0.5f};
    const float col[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0};
    const uint16_t idx[] = {0, 1, 2, 0, 2, 3};
    std::string bin;
    bin.append(reinterpret_cast<const char*>(pos), sizeof(pos));
    bin.append(reinterpret_cast<const char*>(col), sizeof(col));
    bin.append(reinterpret_cast<const char*>(idx), sizeof(idx));
    const fs::path binPath = fs::path(gltf).replace_extension(".bin");
    writeFile(binPath, bin);

    json j;
    j["asset"] = {{"version", "2.0"}};
    j["scene"] = 0;
    j["scenes"] = json::array({{{"nodes", json::array({0})}}});
    j["nodes"] = json::array({{{"mesh", 0}}});
    j["meshes"] = json::array(
        {{{"primitives",
           json::array({{{"attributes", {{"POSITION", 0}, {"COLOR_0", 1}}}, {"indices", 2}, {"mode", 4}}})}}});
    j["buffers"] = json::array({{{"uri", binPath.filename().string()}, {"byteLength", bin.size()}}});
    j["bufferViews"] = json::array({{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 48}, {"target", 34962}},
                                    {{"buffer", 0}, {"byteOffset", 48}, {"byteLength", 48}, {"target", 34962}},
                                    {{"buffer", 0}, {"byteOffset", 96}, {"byteLength", 12}, {"target", 34963}}});
    j["accessors"] = json::array({{{"bufferView", 0},
                                   {"componentType", 5126},
                                   {"count", 4},
                                   {"type", "VEC3"},
                                   {"min", json::array({0, 0, 0})},
                                   {"max", json::array({1, 1, 0.5})}},
                                  {{"bufferView", 1}, {"componentType", 5126}, {"count", 4}, {"type", "VEC3"}},
                                  {{"bufferView", 2}, {"componentType", 5123}, {"count", 6}, {"type", "SCALAR"}}});
    writeFile(gltf, j.dump(2));
}

// Folder names inside dir (non-recursive).
std::vector<std::string> folderNames(const fs::path& dir) {
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.is_directory())
            names.push_back(e.path().filename().string());
    return names;
}

// True when a .b3dm under dir declares a COLOR_0 vertex attribute (glTF JSON chunk).
bool anyB3dmHasColor(const fs::path& dir) {
    for (const auto& e : fs::recursive_directory_iterator(dir))
        if (e.path().extension() == ".b3dm" && readText(e.path()).find("\"COLOR_0\"") != std::string::npos)
            return true;
    return false;
}

// No "-temp-" sibling, no "-old" sibling and no lock file left next to outDir.
void expectNoLeftovers(const fs::path& outDir) {
    const std::string name = outDir.filename().string();
    for (const auto& f : folderNames(outDir.parent_path())) {
        EXPECT_EQ(f.find(name + "-temp-"), std::string::npos) << "leftover " << f;
        EXPECT_NE(f, name + "-old") << "leftover " << f;
    }
    EXPECT_FALSE(fs::exists(outDir.string() + ".building"));
}

// ---------------------------------------------------------------------------
// Safe tiles rebuild
// ---------------------------------------------------------------------------

TEST(tiles3dBuild, failedRebuildKeepsPreviousTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    ASSERT_EQ(buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}), (out / "tileset.json").string());
    writeFile(out / "marker.txt", "previous");

    usePath(writeFakeObj2Tiles(ta.getFolder(), false));
    EXPECT_THROW(buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}), Obj2TilesException);

    EXPECT_EQ(readText(out / "marker.txt"), "previous");
    EXPECT_TRUE(fs::exists(out / "tileset.json"));
    expectNoLeftovers(out);

    // Missing binary: fails fast and leaves the tiles alone too.
    usePath(kBogusBinary);
    EXPECT_THROW(buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}), Obj2TilesException);
    EXPECT_EQ(readText(out / "marker.txt"), "previous");

    // Invalid input (missing MTL): the previous tiles stay as well.
    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    const fs::path broken = ta.getPath("broken.obj");
    writeFile(broken, "mtllib broken.mtl\n" + gridObj());
    EXPECT_THROW(buildModel3DTiles(broken.string(), out.string(), {.overwrite = true}), BuildDepMissingException);
    EXPECT_EQ(readText(out / "marker.txt"), "previous");
    expectNoLeftovers(out);
}

TEST(tiles3dBuild, successfulRebuildReplacesTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");
    writeFile(out / "tileset.json", "{}");
    writeFile(out / "marker.txt", "previous");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    buildModel3DTiles(obj.string(), out.string(), {.overwrite = true});

    EXPECT_FALSE(fs::exists(out / "marker.txt"));
    EXPECT_TRUE(fs::exists(out / "args.txt"));
    expectNoLeftovers(out);

    // overwrite = false keeps refusing a non-empty output folder.
    EXPECT_THROW(buildModel3DTiles(obj.string(), out.string()), AppException);
    EXPECT_TRUE(fs::exists(out / "args.txt"));
}

TEST(tiles3dBuild, restoresOldWhenOnlyOldExists) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");
    const fs::path old = ta.getPath("3dtiles-old");
    // A crash between the two renames of the swap.
    writeFile(old / "tileset.json", "{}");
    writeFile(old / "marker.txt", "previous");

    // The restore happens under the lock before Obj2Tiles runs, so it holds even
    // when the rebuild then fails.
    usePath(writeFakeObj2Tiles(ta.getFolder(), false));
    EXPECT_THROW(buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}), Obj2TilesException);

    EXPECT_EQ(readText(out / "marker.txt"), "previous");
    EXPECT_FALSE(fs::exists(old));
    expectNoLeftovers(out);
}

TEST(tiles3dBuild, deletesOldWhenBothExistThenRebuildSucceeds) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");
    const fs::path old = ta.getPath("3dtiles-old");
    // A crash before the final delete of the swap: out is the newer tileset.
    writeFile(out / "tileset.json", "{}");
    writeFile(out / "marker.txt", "newer");
    writeFile(old / "tileset.json", "{}");
    writeFile(old / "marker.txt", "older");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    buildModel3DTiles(obj.string(), out.string(), {.overwrite = true});

    EXPECT_FALSE(fs::exists(old));
    EXPECT_TRUE(fs::exists(out / "args.txt"));
    EXPECT_FALSE(fs::exists(out / "marker.txt"));
    expectNoLeftovers(out);
}

TEST(tiles3dBuild, bothExistAndRebuildFailsKeepsNewerTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");
    const fs::path old = ta.getPath("3dtiles-old");
    writeFile(out / "tileset.json", "{}");
    writeFile(old / "tileset.json", "{}");
    writeFile(out / "marker.txt", "newer");
    writeFile(old / "marker.txt", "older");

    usePath(writeFakeObj2Tiles(ta.getFolder(), false));
    EXPECT_THROW(buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}), Obj2TilesException);
    EXPECT_EQ(readText(out / "marker.txt"), "newer");
    EXPECT_FALSE(fs::exists(old));
}

TEST(tiles3dBuild, trailingSeparatorOutputDir) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    const std::string tileset = buildModel3DTiles(obj.string(), out.string() + "/", {.overwrite = true});
    EXPECT_EQ(fs::path(tileset), out / "tileset.json");
    EXPECT_TRUE(fs::exists(out / "tileset.json"));
    writeFile(out / "marker.txt", "previous");

    // The siblings are derived from the folder name, not created inside it.
    usePath(writeFakeObj2Tiles(ta.getFolder(), false));
    EXPECT_THROW(buildModel3DTiles(obj.string(), out.string() + "//", {.overwrite = true}), Obj2TilesException);
    EXPECT_EQ(readText(out / "marker.txt"), "previous");
    EXPECT_TRUE(folderNames(out).empty()) << "nothing may be created inside the output folder";
    expectNoLeftovers(out);

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    buildModel3DTiles(obj.string(), out.string() + "/", {.overwrite = true});
    EXPECT_FALSE(fs::exists(out / "marker.txt"));
    EXPECT_TRUE(fs::exists(out / "tileset.json"));
    expectNoLeftovers(out);
}

TEST(tiles3dBuild, busyTilesLockLeavesOutputAlone) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, gridObj());
    const fs::path out = ta.getPath("3dtiles");
    writeFile(out / "marker.txt", "previous");
    writeFile(ta.getPath("3dtiles-temp-0123456789abcdef/partial"), "in flight");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    {
        BuildLock other(out.string());
        EXPECT_THROW(buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}), BuildInProgressException);
    }
    EXPECT_EQ(readText(out / "marker.txt"), "previous");
    EXPECT_TRUE(fs::exists(ta.getPath("3dtiles-temp-0123456789abcdef/partial")));
}

// ---------------------------------------------------------------------------
// Input dispatch (PLY, no-UV glTF)
// ---------------------------------------------------------------------------

// A PLY reaches Obj2Tiles as the converter's OBJ, with options computed from the
// converter's face count.
TEST(tiles3dBuild, plyIsConvertedToObjForTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path ply = ta.getPath("mesh  with  spaces.ply");
    writeFile(ply, gridPly(6));
    const fs::path out = ta.getPath("3dtiles");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    buildModel3DTiles(ply.string(), out.string(), {.overwrite = true});

    const auto args = readLines(out / "args.txt");
    ASSERT_GE(args.size(), 2u);
    EXPECT_EQ(fs::path(args[0]).extension(), ".obj");
    EXPECT_EQ(fs::path(args[0]).filename(), "model.obj");
    EXPECT_NE(fs::path(args[0]).parent_path(), ply.parent_path()) << "converted in a temp folder";
    EXPECT_FALSE(fs::exists(args[0])) << "the conversion temp folder is removed";

    // The OBJ carries the vertex colours (v x y z r g b) and every face.
    size_t v = 0, f = 0;
    for (const auto& l : readLines(out / "input.copy")) {
        if (l.rfind("v ", 0) == 0) {
            ++v;
            std::istringstream iss(l.substr(2));
            std::vector<double> vals;
            double d;
            while (iss >> d)
                vals.push_back(d);
            EXPECT_EQ(vals.size(), 6u) << l;
        } else if (l.rfind("f ", 0) == 0) {
            ++f;
        }
    }
    EXPECT_EQ(v, 36u);
    EXPECT_EQ(f, 50u);

    ModelInfo info;
    info.faceCount = 50;
    const auto expected = computeObj2TilesOpts(info);
    const auto argAfter = [&args](const std::string& flag) -> std::string {
        for (size_t i = 0; i + 1 < args.size(); ++i)
            if (args[i] == flag)
                return args[i + 1];
        return "";
    };
    EXPECT_EQ(argAfter("--divisions"), std::to_string(expected.divisions));
    EXPECT_EQ(argAfter("--lods"), std::to_string(expected.lods));
    expectNoLeftovers(out);
}

// A glTF with vertex colours and without texture coordinates becomes an OBJ (not a PLY)
// for the tiles path and for bm3d, and the OBJ exporter keeps its vertex colours.
TEST(tiles3dBuild, noUvGltfConvertsToColouredObj) {
    TestArea ta(TEST_NAME);
    const fs::path gltf = ta.getPath("quad.gltf");
    writeNoUvGltf(gltf);

    std::string geom, mtl;
    convertGltfTo3dModel(gltf.string(), ta.getPath("out/quad").string(), geom, mtl, false, false);
    ASSERT_EQ(fs::path(geom).extension(), ".obj");

    size_t v = 0, f = 0;
    double colourSum = 0;
    for (const auto& l : readLines(geom)) {
        if (l.rfind("v ", 0) == 0) {
            ++v;
            std::istringstream iss(l.substr(2));
            std::vector<double> vals;
            double d;
            while (iss >> d)
                vals.push_back(d);
            ASSERT_EQ(vals.size(), 6u) << "vertex colour lost: " << l;
            colourSum += vals[3] + vals[4] + vals[5];
        } else if (l.rfind("f ", 0) == 0) {
            ++f;
        }
    }
    EXPECT_GE(v, 4u);
    EXPECT_EQ(f, 2u);
    EXPECT_GT(colourSum, 0.0);

    // The bm3d path too: Assimp's PLY of a scene with vertex colours and no UVs does not
    // declare the colours its rows hold, so that a reader cannot read it.
    std::string geomBm3d, mtlBm3d;
    convertGltfTo3dModel(gltf.string(), ta.getPath("out2/quad").string(), geomBm3d, mtlBm3d, false, true);
    EXPECT_EQ(fs::path(geomBm3d).extension(), ".obj");
}

TEST(tiles3dBuild, noUvGltfReachesObj2TilesAsObj) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    const fs::path gltf = ta.getPath("quad.gltf");
    writeNoUvGltf(gltf);
    const fs::path out = ta.getPath("3dtiles");

    usePath(writeFakeObj2Tiles(ta.getFolder(), true));
    buildModel3DTiles(gltf.string(), out.string(), {.overwrite = true});

    const auto args = readLines(out / "args.txt");
    ASSERT_FALSE(args.empty());
    EXPECT_EQ(fs::path(args[0]).extension(), ".obj");
}

// Real Obj2Tiles: tiles from a PLY and from a no-UV glTF.
// ---------------------------------------------------------------------------
// The axes of a georeferenced model
// ---------------------------------------------------------------------------

// A box of 10 m (x) by 40 m (y) by 3 m (z) whose floor is at z = 100, as an OBJ.
std::string boxObj() {
    std::ostringstream o;
    for (const int z : {100, 103})
        o << "v 0 0 " << z << "\nv 10 0 " << z << "\nv 10 40 " << z << "\nv 0 40 " << z << "\n";
    o << "f 1 3 2\nf 1 4 3\nf 5 6 7\nf 5 7 8\nf 1 2 6\nf 1 6 5\n"
      << "f 2 3 7\nf 2 7 6\nf 3 4 8\nf 3 8 7\nf 4 1 5\nf 4 5 8\n";
    return o.str();
}

constexpr const char* kBoxGeoref = R"({"latitude": 45.46, "longitude": 9.19, "altitude": 0.0})";

using Vec3d = std::array<double, 3>;

// m (16 numbers, column by column) applied to p
Vec3d transformed(const json& m, const Vec3d& p) {
    Vec3d r{};
    for (size_t row = 0; row < 3; ++row)
        r[row] = m.at(row).get<double>() * p[0] + m.at(4 + row).get<double>() * p[1] +
                 m.at(8 + row).get<double>() * p[2] + m.at(12 + row).get<double>();
    return r;
}

struct Range {
    double min = std::numeric_limits<double>::max();
    double max = std::numeric_limits<double>::lowest();
    void add(double v) {
        min = std::min(min, v);
        max = std::max(max, v);
    }
};

// Where the tiles put a model, in metres to the east, north and above a WGS84 point.
struct EnuExtent {
    Range east, north, up;
};

// Reads the root tile as a 3D Tiles renderer does: the glTF content (Y up) is turned by 90 degrees about
// X, then the root transform takes it to Earth-centred coordinates. The axes at the point come from its
// latitude and longitude, not from the tileset.
EnuExtent rootTileExtent(const fs::path& tilesetFolder, double latitude, double longitude) {
    const json tileset = json::parse(readText(tilesetFolder / "tileset.json"));
    const json& root = tileset.at("root");
    const json& transform = root.at("transform");

    // b3dm: a header of 28 bytes with the lengths of the four tables between it and the GLB
    const std::string b3dm = readText(tilesetFolder / root.at("content").at("uri").get<std::string>());
    const auto u32 = [&b3dm](size_t at) {
        uint32_t v = 0;
        std::memcpy(&v, b3dm.data() + at, sizeof(v));
        return v;
    };
    const size_t glb = size_t{28} + u32(12) + u32(16) + u32(20) + u32(24);
    const json gltf = json::parse(b3dm.substr(glb + 20, u32(glb + 12)));

    constexpr double degree = 0.017453292519943295;
    const double sinLat = std::sin(latitude * degree), cosLat = std::cos(latitude * degree);
    const double sinLon = std::sin(longitude * degree), cosLon = std::cos(longitude * degree);
    const Vec3d east{-sinLon, cosLon, 0.0};
    const Vec3d north{-cosLon * sinLat, -sinLon * sinLat, cosLat};
    const Vec3d up{cosLat * cosLon, cosLat * sinLon, sinLat};
    const Vec3d origin = transformed(transform, {0.0, 0.0, 0.0});
    const auto along = [&origin](const Vec3d& p, const Vec3d& axis) {
        return (p[0] - origin[0]) * axis[0] + (p[1] - origin[1]) * axis[1] + (p[2] - origin[2]) * axis[2];
    };

    EnuExtent extent;
    for (const json& node : gltf.at("nodes")) {
        const Vec3d shift = node.value("translation", Vec3d{});
        for (const json& primitive : gltf.at("meshes").at(node.at("mesh").get<size_t>()).at("primitives")) {
            const json& position =
                gltf.at("accessors").at(primitive.at("attributes").at("POSITION").get<size_t>());
            const auto low = position.at("min").get<Vec3d>(), high = position.at("max").get<Vec3d>();
            for (int corner = 0; corner < 8; ++corner) {
                const double x = (corner & 1 ? high : low)[0] + shift[0];
                const double y = (corner & 2 ? high : low)[1] + shift[1];
                const double z = (corner & 4 ? high : low)[2] + shift[2];
                const Vec3d p = transformed(transform, {x, -z, y});
                extent.east.add(along(p, east));
                extent.north.add(along(p, north));
                extent.up.add(along(p, up));
            }
        }
    }
    return extent;
}

// Obj2Tiles is told that the Z axis of a georeferenced model is up, and nothing of a model without a place
// on the Earth, whose axes are not known.
TEST(tiles3dBuild, onlyAGeoreferencedModelIsTiledAsZUp) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    usePath(writeFakeObj2Tiles(ta.getFolder("bin"), true));
    const auto saysZUp = [&ta](const std::string& folder) {
        const fs::path out = ta.getPath(folder + "/3dtiles");
        buildModel3DTiles(ta.getPath(folder + "/model.obj").string(), out.string(), {.overwrite = true});
        const auto args = readLines(out / "args.txt");
        return std::find(args.begin(), args.end(), "--y-up-to-z-up") != args.end();
    };

    writeFile(ta.getFolder("local") / "model.obj", boxObj());
    EXPECT_FALSE(saysZUp("local"));

    writeFile(ta.getFolder("enu") / "model.obj", boxObj());
    writeFile(ta.getPath("enu/georef.json"), kBoxGeoref);
    EXPECT_TRUE(saysZUp("enu"));

    writeFile(ta.getFolder("projected") / "model.obj", boxObj());
    writeFile(ta.getPath("projected/coords.txt"), "WGS84 UTM 32N\n514855 5034020\n");
    EXPECT_TRUE(saysZUp("projected"));
}

// The box stands on the Earth with its x to the east, its y to the north and its z along the vertical. Made
// without the axis, its tiles are 40 m high (its length to the north) and go 100 m to the south.
TEST(tiles3dBuild, realObj2TilesStandsAGeoreferencedModelUpright) {
    SKIP_WITHOUT_OBJ2TILES();
    TestArea ta(TEST_NAME);
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, boxObj());
    writeFile(ta.getPath("georef.json"), kBoxGeoref);
    const fs::path out = ta.getPath("3dtiles");
    buildModel3DTiles(obj.string(), out.string(), {.overwrite = true});

    const EnuExtent extent = rootTileExtent(out, 45.46, 9.19);
    EXPECT_NEAR(extent.east.min, 0.0, 0.01);
    EXPECT_NEAR(extent.east.max, 10.0, 0.01);
    EXPECT_NEAR(extent.north.min, 0.0, 0.01);
    EXPECT_NEAR(extent.north.max, 40.0, 0.01);
    EXPECT_NEAR(extent.up.min, 100.0, 0.01);
    EXPECT_NEAR(extent.up.max, 103.0, 0.01);
}

TEST(tiles3dBuild, realObj2TilesFromPly) {
    Obj2TilesEnvReset reset;
    SKIP_WITHOUT_OBJ2TILES();
    TestArea ta(TEST_NAME);
    const fs::path ply = ta.getPath("mesh.ply");
    writeFile(ply, gridPly(12));
    const fs::path out = ta.getPath("3dtiles");

    const std::string tileset = buildModel3DTiles(ply.string(), out.string(), {.overwrite = true});
    ASSERT_TRUE(fs::exists(tileset));
    bool anyB3dm = false;
    for (const auto& e : fs::recursive_directory_iterator(out))
        if (e.path().extension() == ".b3dm")
            anyB3dm = true;
    EXPECT_TRUE(anyB3dm);
    EXPECT_TRUE(anyB3dmHasColor(out)) << "PLY vertex colours must reach the tiles";
    expectNoLeftovers(out);
}

// Real Obj2Tiles (v1.10.0 or later) with --progress: the stages it reports fill the part of the
// fraction of a model build after bm3d, from 0.3 up to the end
TEST(tiles3dBuild, realObj2TilesReportsItsProgress) {
    Obj2TilesEnvReset reset;
    SKIP_WITHOUT_OBJ2TILES();
    TestArea ta(TEST_NAME);
    const fs::path ply = ta.getPath("mesh.ply");
    writeFile(ply, gridPly(12));

    std::vector<std::pair<double, std::string>> reports;
    Tiles3DOptions options;
    options.overwrite = true;
    options.build.progress = [&reports](double fraction, std::string_view phase) {
        reports.emplace_back(fraction, std::string(phase));
    };
    ASSERT_TRUE(fs::exists(buildModel3DTiles(ply.string(), ta.getPath("3dtiles").string(), options)));

    ASSERT_GE(reports.size(), 2u);
    double last = 0.0;
    for (const auto& [fraction, phase] : reports) {
        EXPECT_EQ(phase, "model");
        EXPECT_GE(fraction, 0.3 - 1e-12);
        EXPECT_LE(fraction, 1.0);
        EXPECT_GE(fraction, last);
        last = fraction;
    }
    EXPECT_NEAR(reports.front().first, 0.3, 0.2) << "the first stage starts at the end of bm3d";
    EXPECT_NEAR(reports.back().first, 1.0, 1e-9) << "the line that ends the run";
}

TEST(tiles3dBuild, realObj2TilesFromNoUvGltf) {
    Obj2TilesEnvReset reset;
    SKIP_WITHOUT_OBJ2TILES();
    TestArea ta(TEST_NAME);
    const fs::path gltf = ta.getPath("quad.gltf");
    writeNoUvGltf(gltf);
    const fs::path out = ta.getPath("3dtiles");

    const std::string tileset = buildModel3DTiles(gltf.string(), out.string(), {.overwrite = true});
    ASSERT_TRUE(fs::exists(tileset));
    EXPECT_TRUE(anyB3dmHasColor(out)) << "glTF vertex colours must reach the tiles";
    expectNoLeftovers(out);
}

// The textured OBJ of ODM indents its material library with a tab and ends its lines with CRLF
// ("\tmtllib odm_textured_model_geo.mtl\r\n"). Obj2Tiles before v1.10.4 dropped that library from
// the levels it decimated, then failed on their first usemtl ("Material material0000 not found").
TEST(tiles3dBuild, realObj2TilesFromAnOdmTexturedObj) {
    Obj2TilesEnvReset reset;
    SKIP_WITHOUT_OBJ2TILES();
    TestArea ta(TEST_NAME);
    // 10082 faces: past the 10K faces under which the model is tiled without decimated levels.
    constexpr int n = 72;
    std::ostringstream o;
    o << "\tmtllib model.mtl\r\n";
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
            o << "v " << i << " " << j << " " << ((i + j) % 3) * 0.25 << "\r\n";
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
            o << "vt " << i / double(n - 1) << " " << j / double(n - 1) << "\r\n";
    // The lower rows of the grid take the first material, the upper ones the second.
    for (const auto& [material, rows] : {std::pair{0, std::pair{0, n / 2}}, std::pair{1, std::pair{n / 2, n - 1}}}) {
        o << "usemtl material000" << material << "\r\n";
        for (int j = rows.first; j < rows.second; ++j)
            for (int i = 0; i + 1 < n; ++i) {
                const int a = j * n + i + 1, b = a + 1, c = a + n + 1, d = a + n;
                o << "f " << a << "/" << a << " " << b << "/" << b << " " << c << "/" << c << "\r\n"
                  << "f " << a << "/" << a << " " << c << "/" << c << " " << d << "/" << d << "\r\n";
            }
    }
    const fs::path obj = ta.getPath("model.obj");
    writeFile(obj, o.str());
    writeFile(ta.getPath("model.mtl"),
              "newmtl material0000\r\n\tKd 1.000000 0.000000 0.000000\r\n"
              "newmtl material0001\r\n\tKd 0.000000 1.000000 0.000000\r\n");
    const fs::path out = ta.getPath("3dtiles");

    std::string tileset;
    ASSERT_NO_THROW(tileset = buildModel3DTiles(obj.string(), out.string(), {.overwrite = true}));
    EXPECT_TRUE(fs::exists(tileset));
    expectNoLeftovers(out);
}

// Heavy: the 772K-face brighton.ply through the real Obj2Tiles.
MANUAL_TEST(tiles3dBuild, realObj2TilesFromBrightonPly) {
    Obj2TilesEnvReset reset;
    SKIP_WITHOUT_OBJ2TILES();
    TestArea ta(TEST_NAME);
    const fs::path ply = ta.downloadTestAsset(
        testDataUrl("3d/brighton.ply"), "brighton.ply");
    const fs::path out = ta.getPath("3dtiles");

    const std::string tileset = buildModel3DTiles(ply.string(), out.string(), {.overwrite = true});
    ASSERT_TRUE(fs::exists(tileset));
    expectNoLeftovers(out);
}

// ---------------------------------------------------------------------------
// buildInternal for a Model (bm3d + best-effort tiles)
// ---------------------------------------------------------------------------

struct ModelDataset : IndexFixture {
    explicit ModelDataset(const std::string& name) : IndexFixture(name, "") {}

    void add(const std::string& rel, const std::string& content) {
        writeFile(root / rel, content);
        ddb::addToIndex(db.get(), {(root / rel).string()});
        Entry e;
        ASSERT_TRUE(loadEntry(db.get(), rel, e));
        ASSERT_EQ(e.type, EntryType::Model) << rel;
        hashes[rel] = e.hash;
    }

    fs::path out(const std::string& rel) const { return db->buildDirectory() / hashes.at(rel); }

    std::map<std::string, std::string> hashes;
};

TEST(tiles3dBuild, completeModelRecoversTilesBeforeReturningWithoutTools) {
    Obj2TilesEnvReset reset;
    usePath(kBogusBinary);
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    const fs::path base = ds.out("model.obj");
    const fs::path bm3dFile = base / "bm3d" / "model.bm3d";
    const fs::path tiles = base / "3dtiles";
    const fs::path old = base / "3dtiles-old";
    writeFile(bm3dFile, "existing bm3d bytes");
    const auto bm3dTime = fs::last_write_time(bm3dFile);

    // Recovery is reached through the public API, even with no converter tool.
    for (const std::string state : {"missing", "empty", "partial", "sentinel-directory"}) {
        SCOPED_TRACE(state);
        fs::remove_all(tiles);
        writeFile(old / "tileset.json", "{}");
        writeFile(old / "marker", "usable backup");
        if (state == "empty")
            writeFile(tiles / "tileset.json", "");
        else if (state == "partial")
            writeFile(tiles / "unfinished.bin", "partial");
        else if (state == "sentinel-directory")
            fs::create_directories(tiles / "tileset.json");
        bool complete = true;
        ASSERT_EQ(DDBIsBuildComplete(ds.root.string().c_str(), "model.obj", &complete), DDBERR_NONE);
        EXPECT_FALSE(complete);
        EXPECT_TRUE(fs::exists(old / "marker")); // completeness is read-only
        ASSERT_EQ(DDBBuild(ds.root.string().c_str(), "model.obj", nullptr, false, false), DDBERR_NONE)
            << DDBGetLastError();
        EXPECT_EQ(readText(tiles / "marker"), "usable backup");
        EXPECT_FALSE(fs::exists(old));
        ASSERT_EQ(DDBIsBuildComplete(ds.root.string().c_str(), "model.obj", &complete), DDBERR_NONE);
        EXPECT_TRUE(complete);
        EXPECT_EQ(readText(bm3dFile), "existing bm3d bytes");
        EXPECT_EQ(fs::last_write_time(bm3dFile), bm3dTime);
    }

    // A complete final wins; ordinary bm3d-only models remain complete.
    writeFile(tiles / "marker", "newer");
    writeFile(old / "tileset.json", "{}");
    ASSERT_EQ(DDBBuild(ds.root.string().c_str(), "model.obj", nullptr, false, false), DDBERR_NONE);
    EXPECT_EQ(readText(tiles / "marker"), "newer");
    EXPECT_FALSE(fs::exists(old));
    fs::remove_all(tiles);
    EXPECT_TRUE(isBuildComplete(ds.db.get(), "model.obj"));
}

TEST(tiles3dBuild, completeModelDefersRecoveryUnderLiveTilesLock) {
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    const fs::path base = ds.out("model.obj");
    const fs::path tiles = base / "3dtiles";
    const fs::path old = base / "3dtiles-old";
    writeFile(base / "bm3d" / "model.bm3d", "existing bm3d");
    writeFile(old / "tileset.json", "{}");
    writeFile(old / "marker", "previous");
    writeFile(tiles / "unfinished", "in flight");
    const fs::path pending = pendingMarkerPath(ds.db->buildDirectory(), ds.hashes.at("model.obj"), "model.obj");
    writeFile(pending, "original marker\n");
    {
        BuildLock holder(tiles.string());
        EXPECT_THROW(build(ds.db.get(), "model.obj", "", false), BuildInProgressException);
        EXPECT_EQ(DDBBuild(ds.root.string().c_str(), "model.obj", nullptr, false, false), DDBERR_BUILDINPROGRESS);
        EXPECT_EQ(readText(old / "marker"), "previous");
        EXPECT_EQ(readText(tiles / "unfinished"), "in flight");
        EXPECT_EQ(readText(pending), "original marker\n");
        EXPECT_FALSE(isBuildComplete(ds.db.get(), "model.obj"));
    }
    EXPECT_NO_THROW(build(ds.db.get(), "model.obj", "", false));
    EXPECT_EQ(readText(tiles / "marker"), "previous");
    EXPECT_TRUE(isBuildComplete(ds.db.get(), "model.obj"));
}

TEST(tiles3dBuild, recoveryInspectionErrorPreservesUsableBackup) {
    TestArea ta(TEST_NAME, true);
    const fs::path tiles = ta.getFolder("3dtiles");
    const fs::path old = ta.getPath("3dtiles-old");
    writeFile(old / "tileset.json", "{}");
    writeFile(old / "marker", "last usable copy");
    std::error_code error;
    fs::create_symlink("tileset.json", tiles / "tileset.json", error);
    if (error)
        GTEST_SKIP() << "cannot create error-inducing symlink: " << error.message();
    EXPECT_THROW(recoverModel3DTilesSwap(tiles.string()), fs::filesystem_error);
    EXPECT_EQ(readText(old / "marker"), "last usable copy");
    EXPECT_EQ(readText(old / "tileset.json"), "{}");
    EXPECT_TRUE(fs::is_symlink(tiles / "tileset.json"));
    EXPECT_FALSE(fs::exists(tiles.string() + ".building"));
}

TEST(tiles3dBuild, modelBuildProducesBm3dAndTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());

    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), true));
    ddb::build(ds.db.get(), "model.obj", "", false);

    EXPECT_TRUE(fs::exists(ds.out("model.obj") / "bm3d" / "model.bm3d"));
    EXPECT_TRUE(fs::exists(ds.out("model.obj") / "3dtiles" / "tileset.json"));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "model.obj"));
    expectNoLeftovers(ds.out("model.obj") / "3dtiles");

    // A forced rebuild whose tiles step fails still publishes bm3d and keeps the
    // previous tiles.
    writeFile(ds.out("model.obj") / "3dtiles" / "marker.txt", "previous");
    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), false));
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", true));
    EXPECT_TRUE(fs::exists(ds.out("model.obj") / "bm3d" / "model.bm3d"));
    EXPECT_EQ(readText(ds.out("model.obj") / "3dtiles" / "marker.txt"), "previous");
    expectNoLeftovers(ds.out("model.obj") / "3dtiles");
}

// The warning the index has for an entry, and its code ("" without)
std::pair<std::string, std::string> entryWarning(Database* db, const std::string& rel) {
    const auto e = getEntry(db, rel);
    if (!e)
        return {};
    return {e->properties.value("warning", ""), e->properties.value("warningCode", "")};
}

// A fake Obj2Tiles that fails as the real one does on a model it cannot tile: it reports the
// exception among the lines of its pipeline
fs::path writeObj2TilesReportingAnException(const fs::path& dir) {
    const fs::path script = dir / "fake_obj2tiles_exception.sh";
    writeFile(script,
              "#!/bin/sh\n"
              "echo ' => Splitting stage with 0 divisions'\n" +
                  testtools::failAsObj2Tiles("Vertex color count (40) does not match vertex count (48)."));
    fs::permissions(script, fs::perms::owner_all, fs::perm_options::add);
    return script;
}

// A model whose 3D Tiles the tiler cannot make is built (bm3d), and its entry says why the 3D Tiles
// are missing, in the words of the tiler: a rebuild fails the same way, so the viewers tell the
// people who use the dataset instead of offering it. The warning stays while the file is the same
// (a rescan parses it again: its build is the same), and a build that makes the tiles removes it.
TEST(tiles3dBuild, aModelWhoseTilesCannotBeMadeSaysWhyOnItsEntry) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());

    usePath(writeObj2TilesReportingAnException(ds.ta.getFolder()));
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", false));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "model.obj"));
    EXPECT_FALSE(fs::exists(ds.out("model.obj") / "3dtiles"));
    const auto notGenerated = std::make_pair(
        std::string("3D Tiles not generated: Vertex color count (40) does not match vertex count (48)."),
        std::string(warning_code::TilesNotGenerated));
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"), notGenerated);

    // A rescan parses the file again: its content is the same, so is its build, and the warning stays
    ddb::rescanIndex(ds.db.get(), {EntryType::Model}, {});
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"), notGenerated);

    // A tiler that fails without saying why
    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), false));
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", true));
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"),
              std::make_pair(std::string("3D Tiles not generated: Obj2Tiles failed on this model"),
                             std::string(warning_code::TilesNotGenerated)));

    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), true));
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", true));
    EXPECT_TRUE(fs::exists(ds.out("model.obj") / "3dtiles" / "tileset.json"));
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"), std::make_pair(std::string(), std::string()));

    // A rebuild whose tiles fail keeps the tiles of the earlier build, which still show the
    // model: no warning
    usePath(writeObj2TilesReportingAnException(ds.ta.getFolder()));
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", true));
    EXPECT_TRUE(fs::exists(ds.out("model.obj") / "3dtiles" / "tileset.json"));
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"), std::make_pair(std::string(), std::string()));
}

// FakeModelTools is POSIX only (fake_model_tools.h); on Windows this test does not exist
#ifndef _WIN32
// The lines for programs that Obj2Tiles prints (its progress, and the JSON line that repeats the reason at
// the end) are not in the output the build keeps, so the entry says why the tiles are missing, also when the
// reason is long: they would push the exception out of the tail the message holds
TEST(tiles3dBuild, theReasonOfAFailedTilerIsNotPushedOutByItsProgressLines) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    const std::string reason = "The mesh has no faces: " + std::string(420, 'x') + ".";
    testtools::FakeModelTools tools(ds.ta, "",
                                    "i=0\n"
                                    "while [ $i -lt 200 ]; do\n"
                                    "  echo \"{\\\"stage\\\":\\\"tiling\\\",\\\"done\\\":$i,\\\"total\\\":200,\\\"percent\\\":$((i / 2)).0}\"\n"
                                    "  i=$((i + 1))\n"
                                    "done\n" + testtools::failAsObj2Tiles(reason));

    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", false));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "model.obj"));
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"),
              std::make_pair("3D Tiles not generated: " + reason,
                             std::string(warning_code::TilesNotGenerated)));
}
#endif // _WIN32

// A file whose content changed is indexed with the warnings of its own parse: the warning of the
// build of the earlier content is not carried over
TEST(tiles3dBuild, aChangedFileDropsTheWarningOfTheBuildOfItsEarlierContent) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    usePath(writeObj2TilesReportingAnException(ds.ta.getFolder()));
    ddb::build(ds.db.get(), "model.obj", "", false);
    ASSERT_EQ(entryWarning(ds.db.get(), "model.obj").second, warning_code::TilesNotGenerated);

    ds.add("model.obj", gridObj(5));
    EXPECT_EQ(entryWarning(ds.db.get(), "model.obj"), std::make_pair(std::string(), std::string()));
}

// The roles an entry lists, in order
std::vector<std::string> listedRoles(Database* db, const std::string& rel) {
    std::vector<std::string> roles;
    const json listing = getBuildArtifactsJson(db, {rel});
    for (const auto& artifact : listing.at(0).at("build").at("artifacts"))
        roles.push_back(artifact.at("role").get<std::string>());
    return roles;
}

// A model built before bm3d: the Nexus file in nxs/, and 3D Tiles
void seedLegacyNexusBuild(const fs::path& base) {
    writeFile(base / "nxs" / "model.nxz", "Nexus file of an older build");
    writeFile(base / "3dtiles" / "tileset.json", "{}");
}

// A model with only the legacy build is served as it is until the rebuild, and incomplete; the
// rebuild publishes bm3d/ and then removes nxs/
TEST(tiles3dBuild, bm3dBuildReplacesTheLegacyNexusBuild) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), true));
    const fs::path base = ds.out("model.obj");
    seedLegacyNexusBuild(base);

    using Roles = std::vector<std::string>;
    EXPECT_EQ(listedRoles(ds.db.get(), "model.obj"), (Roles{"model.nexus", "model.3dtiles"}));
    EXPECT_FALSE(ddb::isBuildComplete(ds.db.get(), "model.obj"));

    ddb::build(ds.db.get(), "model.obj", "", false);

    EXPECT_GT(fs::file_size(base / "bm3d" / "model.bm3d"), 0u);
    EXPECT_FALSE(fs::exists(base / "nxs")) << "the legacy build goes once bm3d/ is published";
    EXPECT_TRUE(fs::exists(base / "3dtiles" / "tileset.json"));
    EXPECT_EQ(listedRoles(ds.db.get(), "model.obj"), (Roles{"model.bm3d", "model.3dtiles"}));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "model.obj"));
}

// bm3d refuses the model (exit code 2): nothing is published, so the legacy build stays and
// model.nexus is still listed. The input is invalid for the build, not a missing dependency.
TEST(tiles3dBuild, failedBm3dBuildKeepsTheLegacyNexusBuild) {
    Obj2TilesEnvReset reset;
    usePath(kBogusBinary);
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", "this is not a mesh\n");
    const fs::path base = ds.out("model.obj");
    seedLegacyNexusBuild(base);

    EXPECT_THROW(ddb::build(ds.db.get(), "model.obj", "", true), InvalidArgsException);

    EXPECT_EQ(readText(base / "nxs" / "model.nxz"), "Nexus file of an older build");
    EXPECT_FALSE(fs::exists(base / "bm3d"));
    EXPECT_EQ(listedRoles(ds.db.get(), "model.obj"),
              (std::vector<std::string>{"model.nexus", "model.3dtiles"}));
    EXPECT_FALSE(ddb::isBuildComplete(ds.db.get(), "model.obj"));
}

// Stress test for the lock order shared by builds and cleanupBuild (primary
// "bm3d" lock, then "3dtiles"). A cleanup thread keeps seeding a stale
// "3dtiles-temp-*" leftover and collecting it (which takes both locks for the
// rename) while forced Model builds run on the main thread. Invariant: a build
// that returns normally has replaced the tiles (the stale marker is gone and
// tileset.json exists). Before the fix cleanup could hold the "3dtiles" lock
// alone, the build swallowed BuildInProgress as a best-effort tiles failure and
// returned normally with the old tiles still in place. A build refused on its
// primary lock is the allowed, benign outcome.
TEST(tiles3dBuild, cleanupNeverStripsTilesFromConcurrentModelBuild) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), true));

    const fs::path base = ds.out("model.obj");
    const fs::path tiles = base / "3dtiles";
    ddb::build(ds.db.get(), "model.obj", "", false);
    ASSERT_TRUE(fs::exists(tiles / "tileset.json"));

    // Second connection for the cleanup thread: a Database is not shared across threads.
    auto cleanupDb = ddb::open(ds.root.string(), true);
    std::atomic<bool> stop{false};
    std::atomic<int> cleanups{0};
    // The cleaner can hold the primary lock at every attempt of the builds (one CPU, or a loaded machine):
    // after kMaxRefused refusals in a row the main thread pauses it, builds once it is idle, then resumes
    // it, so builds happen whatever the scheduling and every other attempt still runs against it
    constexpr int kMaxRefused = 3;
    std::mutex gate;
    std::condition_variable changed;
    bool pauseWanted = false, cleanerIdle = false;
    std::thread cleaner([&]() {
        while (!stop.load()) {
            {
                std::unique_lock<std::mutex> lock(gate);
                if (pauseWanted) {
                    cleanerIdle = true;
                    changed.notify_all();
                    changed.wait(lock, [&] { return !pauseWanted || stop.load(); });
                    cleanerIdle = false;
                    continue;
                }
            }
            std::error_code ec;
            fs::create_directories(base / "3dtiles-temp-0123456789abcdef", ec);
            std::ofstream((base / "3dtiles-temp-0123456789abcdef" / "x.b3dm").string()) << "x";
            try {
                ddb::cleanupBuild(cleanupDb.get(), "");
            } catch (const std::exception&) {
                // Lock/IO contention is not what this test is about.
            }
            ++cleanups;
        }
    });
    const auto pauseCleaner = [&]() {
        std::unique_lock<std::mutex> lock(gate);
        pauseWanted = true;
        changed.wait(lock, [&] { return cleanerIdle; });
    };
    const auto resumeCleaner = [&]() {
        {
            std::lock_guard<std::mutex> lock(gate);
            pauseWanted = false;
        }
        changed.notify_all();
    };

    int refused = 0, built = 0, refusedInARow = 0, builtPaused = 0;
    for (int i = 0; i < 20; ++i) {
        writeFile(tiles / "stale.marker", "iteration " + std::to_string(i));
        const bool paused = refusedInARow >= kMaxRefused;
        if (paused) pauseCleaner();
        try {
            ddb::build(ds.db.get(), "model.obj", "", true);
        } catch (const BuildInProgressException&) {
            if (paused) resumeCleaner();
            // Cleanup held the primary lock: benign, the previous tiles stay intact.
            // (an ASSERT would leave the cleaner running when the test ends)
            EXPECT_FALSE(paused) << "iteration " << i << ": refused with the cleaner idle";
            ++refused;
            ++refusedInARow;
            EXPECT_TRUE(fs::exists(tiles / "stale.marker"));
            EXPECT_TRUE(fs::exists(tiles / "tileset.json"));
            continue;
        }
        if (paused) resumeCleaner();
        refusedInARow = 0;
        ++built;
        builtPaused += paused ? 1 : 0;
        EXPECT_TRUE(fs::exists(base / "bm3d" / "model.bm3d")) << "iteration " << i;
        EXPECT_TRUE(fs::exists(tiles / "tileset.json")) << "iteration " << i;
        EXPECT_FALSE(fs::exists(tiles / "stale.marker"))
            << "iteration " << i << ": build returned normally without replacing the tiles";
    }
    {
        std::lock_guard<std::mutex> lock(gate);
        stop.store(true);
    }
    changed.notify_all();
    cleaner.join();

    EXPECT_GT(built, 0);
    EXPECT_GT(cleanups.load(), 0);
    LOGD << "cleanupNeverStripsTilesFromConcurrentModelBuild: " << built << " built (" << builtPaused
         << " with the cleaner paused), " << refused
         << " refused on the primary lock, " << cleanups.load() << " cleanups";

    // Nothing is held after the run and the leftovers of the last cleanup pass
    // are collectable.
    std::error_code ec;
    fs::remove_all(base / "3dtiles-temp-0123456789abcdef", ec);
    expectNoLeftovers(tiles);
    EXPECT_NO_THROW({ BuildLock probe((base / "bm3d").string(), false); });
}

TEST(tiles3dBuild, modelBuildBm3dOnlyWithoutObj2Tiles) {
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());

    usePath(kBogusBinary);
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", false));

    EXPECT_TRUE(fs::exists(ds.out("model.obj") / "bm3d" / "model.bm3d"));
    EXPECT_FALSE(fs::exists(ds.out("model.obj") / "3dtiles"));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "model.obj"));
    EXPECT_FALSE(ddb::isBuildPending(ds.db.get()));
}

TEST(tiles3dBuild, modelBuildWithRealObj2Tiles) {
    Obj2TilesEnvReset reset;
    SKIP_WITHOUT_OBJ2TILES();
    ModelDataset ds(TEST_NAME);
    ds.add("sub/mesh.ply", gridPly(8));

    ddb::build(ds.db.get(), "sub/mesh.ply", "", false);
    EXPECT_TRUE(fs::exists(ds.out("sub/mesh.ply") / "bm3d" / "model.bm3d"));
    EXPECT_TRUE(fs::exists(ds.out("sub/mesh.ply") / "3dtiles" / "tileset.json"));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "sub/mesh.ply"));
    expectNoLeftovers(ds.out("sub/mesh.ply") / "3dtiles");
}

// An untextured PLY still goes to bm3d as is and builds through build().
TEST(tiles3dBuild, untexturedPlyBuildsBm3d) {
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("mesh.ply", gridPly(6));

    usePath(kBogusBinary);
    ddb::build(ds.db.get(), "mesh.ply", "", false);
    EXPECT_TRUE(fs::exists(ds.out("mesh.ply") / "bm3d" / "model.bm3d"));
    EXPECT_GT(fs::file_size(ds.out("mesh.ply") / "bm3d" / "model.bm3d"), 0u);
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "mesh.ply"));
}

// ---- Untextured and unordered PLY inputs ----

// An untextured PLY is handed to bm3d as is. A PLY whose element order the
// converter forbids (face before vertex) fails inside bm3d ("Could not build
// bm3d file"), not in the converter, which proves no conversion preceded bm3d.
TEST(tiles3dBuild, untexturedPlyGoesToBm3dUnconverted) {
    TestArea ta(TEST_NAME, true);
    const fs::path ply = ta.getPath("mesh.ply");
    writeFile(ply,
              "ply\nformat ascii 1.0\nelement face 1\nproperty list uchar int vertex_indices\n"
              "element vertex 3\nproperty float x\nproperty float y\nproperty float z\nend_header\n"
              "3 0 1 2\n0 0 0\n1 0 0\n0 1 0\n");
    EXPECT_THROW(convertPlyToObj(ply.string(), ta.getPath("c/m").string()), AppException)
        << "precondition: the converter rejects this element order";
    try {
        buildBm3d(ply.string(), ta.getPath("a.bm3d").string(), false);
        FAIL() << "bm3d is expected to reject this file";
    } catch (const AppException& e) {
        EXPECT_NE(std::string(e.what()).find("Could not build bm3d file"), std::string::npos)
            << e.what();
    }
}

// Captures log messages (POSIX narrow strings). plog cannot remove an appender,
// so a single instance lives for the whole process and is only active while a
// Scope exists.
class CaptureAppender : public plog::IAppender {
public:
    static CaptureAppender& instance() {
        static CaptureAppender* inst = [] {
            auto* a = new CaptureAppender();  // intentionally leaked: plog keeps the pointer
            plog::get()->addAppender(a);
            return a;
        }();
        return *inst;
    }
    void write(const plog::Record& r) override {
#ifndef _WIN32
        if (active_)
            messages.push_back(r.getMessage());
#endif
    }
    bool contains(const std::string& needle) const {
        for (const auto& m : messages)
            if (m.find(needle) != std::string::npos)
                return true;
        return false;
    }
    std::vector<std::string> messages;
    bool active_ = false;
};

struct CaptureScope {
    explicit CaptureScope(plog::Severity level)
        : cap(CaptureAppender::instance()), prev_(plog::get()->getMaxSeverity()) {
        cap.messages.clear();
        cap.active_ = true;
        plog::get()->setMaxSeverity(level);
    }
    ~CaptureScope() {
        cap.active_ = false;
        plog::get()->setMaxSeverity(prev_);
    }
    bool contains(const std::string& n) const { return cap.contains(n); }
    CaptureAppender& cap;
    plog::Severity prev_;
};

#ifndef _WIN32
// A process that died between the publish of bm3d/ and the removal of nxs/ left both: the next
// build finds the output complete, does not run bm3d again and removes the stale Nexus build
TEST(tiles3dBuild, completeBuildRemovesTheLeftoverLegacyNexusBuild) {
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    testtools::FakeModelTools tools(ds.ta);
    const fs::path base = ds.out("model.obj");
    seedLegacyNexusBuild(base);
    writeFile(base / "bm3d" / "model.bm3d", "bm3d file of an earlier build");

    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", false));

    EXPECT_FALSE(fs::exists(base / "nxs")) << "the superseded build is removed by the next build";
    EXPECT_FALSE(fs::exists(tools.bm3dLog)) << "a complete build is not run again";
    EXPECT_EQ(readText(base / "bm3d" / "model.bm3d"), "bm3d file of an earlier build");
    EXPECT_EQ(listedRoles(ds.db.get(), "model.obj"),
              (std::vector<std::string>{"model.bm3d", "model.3dtiles"}));
}

// The removal of the superseded nxs/ fails after bm3d/ is published: the build still succeeds,
// with a warning, and the next build removes nxs/
TEST(tiles3dBuild, undeletableLegacyNexusBuildDoesNotFailThePublishedBuild) {
    if (geteuid() == 0)
        GTEST_SKIP() << "root removes files from a read-only folder";
    ModelDataset ds(TEST_NAME);
    ds.add("model.obj", gridObj());
    testtools::FakeModelTools tools(ds.ta);
    const fs::path base = ds.out("model.obj");
    seedLegacyNexusBuild(base);
    const fs::path nxs = base / "nxs";
    fs::permissions(nxs, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
    struct PermissionsRestore {
        fs::path folder;
        ~PermissionsRestore() {
            std::error_code ignored;
            fs::permissions(folder, fs::perms::owner_all, fs::perm_options::replace, ignored);
        }
    } restore{nxs};

    {
        CaptureScope cap(plog::warning);
        EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", false));
        EXPECT_TRUE(cap.contains("Cannot remove the superseded build output"));
        EXPECT_TRUE(cap.contains(nxs.string()));
    }
    EXPECT_TRUE(fs::exists(tools.bm3dLog)) << "the build ran";
    EXPECT_TRUE(fs::exists(base / "bm3d" / "model.bm3d"));
    EXPECT_TRUE(fs::exists(nxs / "model.nxz"));
    EXPECT_EQ(listedRoles(ds.db.get(), "model.obj"),
              (std::vector<std::string>{"model.bm3d", "model.3dtiles"}));
    EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), "model.obj"));

    fs::permissions(nxs, fs::perms::owner_all, fs::perm_options::replace);
    EXPECT_NO_THROW(ddb::build(ds.db.get(), "model.obj", "", false));
    EXPECT_FALSE(fs::exists(nxs));
}
#endif

// When the converter supplies face count and bounds, getModelInfo (Assimp)
// is not consulted for a PLY (it still is for an OBJ). The decision is visible in
// the debug log: "(from the converter)" vs the Assimp-based message.
TEST(tiles3dBuild, converterInfoSkipsGetModelInfo) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    usePath(writeFakeObj2Tiles(ta.getFolder(), true));

    const fs::path ply = ta.getPath("mesh.ply");
    writeFile(ply, gridPly(6));
    {
        CaptureScope cap(plog::debug);
        buildModel3DTiles(ply.string(), ta.getPath("t_ply").string(), {.overwrite = true});
        EXPECT_TRUE(cap.contains("from the converter"));
        EXPECT_FALSE(cap.contains("getModelInfo failed"));
    }
    const fs::path obj = ta.getPath("mesh.obj");
    writeFile(obj, gridObj(6));
    {
        CaptureScope cap(plog::debug);
        buildModel3DTiles(obj.string(), ta.getPath("t_obj").string(), {.overwrite = true});
        EXPECT_FALSE(cap.contains("from the converter")) << "an OBJ has no converter stats";
        EXPECT_TRUE(cap.contains("K faces"));
    }
}

// ---- STL inputs ----

// Number of vertex and face lines in an OBJ
std::pair<size_t, size_t> objCounts(const fs::path& obj) {
    size_t v = 0, f = 0;
    for (const auto& l : readLines(obj)) {
        if (l.rfind("v ", 0) == 0)
            ++v;
        else if (l.rfind("f ", 0) == 0)
            ++f;
    }
    return {v, f};
}

// Obj2Tiles reads OBJ only: an STL, ASCII or binary, reaches it as an OBJ with every triangle,
// written in a temp folder that is gone afterwards.
TEST(tiles3dBuild, stlIsConvertedToObjForTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    TestArea ta(TEST_NAME);
    usePath(writeFakeObj2Tiles(ta.getFolder(), true));

    for (const bool binary : {false, true}) {
        const std::string name = binary ? "binary" : "ascii";
        const fs::path stl = ta.getPath(name + ".stl");
        writeFile(stl, gridStl(6, binary));
        const fs::path out = ta.getPath("3dtiles_" + name);

        buildModel3DTiles(stl.string(), out.string(), {.overwrite = true});

        const auto args = readLines(out / "args.txt");
        ASSERT_GE(args.size(), 2u) << name;
        EXPECT_EQ(fs::path(args[0]).extension(), ".obj") << name;
        EXPECT_NE(fs::path(args[0]).parent_path(), stl.parent_path())
            << "converted in a temp folder";
        EXPECT_FALSE(fs::exists(args[0])) << "the conversion temp folder is removed";

        const auto [v, f] = objCounts(out / "input.copy");
        EXPECT_EQ(f, 50u) << name;
        EXPECT_EQ(v, 36u) << name << ": the triangles share their vertices";
        expectNoLeftovers(out);
    }
}

// The log capture reads narrow POSIX strings only (CaptureAppender), so this one is not run on
// Windows
#ifndef _WIN32
// What bm3d gets is the STL itself, and no converted copy is made for it
TEST(tiles3dBuild, stlGoesToBm3dUnconverted) {
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("model.stl", gridStl(6, true));
    usePath(kBogusBinary);

    CaptureScope cap(plog::debug);
    ddb::build(ds.db.get(), "model.stl", "", false);
    EXPECT_TRUE(cap.contains("STL, handing it to bm3d as is"));
    EXPECT_FALSE(cap.contains("converting"));
}
#endif

// A dataset with an STL (ASCII or binary): Model, built into bm3d plus 3D Tiles
TEST(tiles3dBuild, stlModelBuildProducesBm3dAndTiles) {
    SKIP_WITHOUT_POSIX_SHELL();
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);
    ds.add("ascii.stl", gridStl(6, false));
    ds.add("sub/binary.stl", gridStl(6, true));
    usePath(writeFakeObj2Tiles(ds.ta.getFolder(), true));

    for (const std::string rel : {"ascii.stl", "sub/binary.stl"}) {
        ddb::build(ds.db.get(), rel, "", false);

        EXPECT_GT(fs::file_size(ds.out(rel) / "bm3d" / "model.bm3d"), 0u) << rel;
        EXPECT_TRUE(fs::exists(ds.out(rel) / "3dtiles" / "tileset.json")) << rel;
        EXPECT_EQ(objCounts(ds.out(rel) / "3dtiles" / "input.copy").second, 50u) << rel;
        EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), rel)) << rel;
        expectNoLeftovers(ds.out(rel) / "3dtiles");
    }
}

// The test files of the test-data repository: real STLs (MeshLab ASCII, binary) are Models, Assimp
// reads them and they build through the real bm3d builder and Obj2Tiles.
TEST(tiles3dBuild, stlFixturesBuild) {
    Obj2TilesEnvReset reset;
    ModelDataset ds(TEST_NAME);

    struct Fixture {
        const char* asset;
        const char* rel;
    };
    for (const Fixture& fx :
         {Fixture{"3d/stl_ascii.stl", "ascii.stl"}, Fixture{"3d/stl_binary.stl", "binary.stl"}}) {
        const fs::path file = ds.ta.downloadTestAsset(testDataUrl(fx.asset), fx.rel);
        EXPECT_EQ(fingerprint(file), EntryType::Model) << fx.rel;

        ModelInfo info;
        ASSERT_TRUE(getModelInfo(file.string(), info)) << fx.rel;
        EXPECT_GT(info.faceCount, 0u) << fx.rel;

        ds.add(fx.rel, readText(file));
        ddb::build(ds.db.get(), fx.rel, "", false);
        EXPECT_GT(fs::file_size(ds.out(fx.rel) / "bm3d" / "model.bm3d"), 0u) << fx.rel;
        EXPECT_TRUE(ddb::isBuildComplete(ds.db.get(), fx.rel)) << fx.rel;
        if (!obj2tiles::findObj2TilesBinary(true).empty()) {
            EXPECT_TRUE(fs::exists(ds.out(fx.rel) / "3dtiles" / "tileset.json")) << fx.rel;
        }
    }
}

}  // namespace

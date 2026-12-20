/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The glTF to OBJ conversion (gltf.h, gltf_to_obj.h): which triangles, colours and materials the OBJ has for
// what a glTF may contain, the files it refuses, and the memory it takes. The expected triangles are written
// out: nothing here compares the converter with itself.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../../vendor/base64/base64.h"
#include "3d.h"
#include "exceptions.h"
#include "gltf.h"
#include "gtest/gtest.h"
#include "json.h"
#include "raster_helper.h"
#include "real_raster_helper.h"
#include "sanitizer_hooks.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace {

using namespace ddb;

// Builds a glTF: the data of its accessors in one buffer
class GltfBuilder {
  public:
    json document = {{"asset", {{"version", "2.0"}}}};

    GltfBuilder() {
        for (const char* name : {"accessors", "bufferViews", "meshes", "nodes"})
            document[name] = json::array();
    }

    template <typename T> size_t accessor(const std::vector<T>& values, const char* type, int componentType,
                                          size_t components, bool normalized = false) {
        while (bytes_.size() % 4 != 0)
            bytes_.push_back('\0');
        const size_t offset = bytes_.size();
        bytes_.append(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(T));
        document["bufferViews"].push_back(
            {{"buffer", 0}, {"byteOffset", offset}, {"byteLength", values.size() * sizeof(T)}});
        json a = {{"bufferView", document["bufferViews"].size() - 1},
                  {"componentType", componentType},
                  {"count", values.size() / components},
                  {"type", type}};
        if (normalized)
            a["normalized"] = true;
        document["accessors"].push_back(a);
        return document["accessors"].size() - 1;
    }
    size_t positions(const std::vector<float>& xyz) { return accessor(xyz, "VEC3", 5126, 3); }

    // A mesh of one primitive
    size_t mesh(const json& primitive) {
        document["meshes"].push_back({{"primitives", {primitive}}});
        return document["meshes"].size() - 1;
    }
    void node(const json& node) { document["nodes"].push_back(node); }

    const std::string& bytes() const { return bytes_; }

    std::string glb() const {
        json d = document;
        d["buffers"] = {{{"byteLength", bytes_.size()}}};
        std::string text = d.dump(), bin = bytes_;
        text.resize((text.size() + 3) / 4 * 4, ' ');
        bin.resize((bin.size() + 3) / 4 * 4, '\0');
        const auto u32 = [](size_t v) {
            const auto n = static_cast<uint32_t>(v);
            return std::string(reinterpret_cast<const char*>(&n), 4);
        };
        return u32(0x46546C67) + u32(2) + u32(28 + text.size() + bin.size()) + u32(text.size()) + u32(0x4E4F534A) +
               text + u32(bin.size()) + u32(0x004E4942) + bin;
    }
    std::string gltf(const std::string& uri) const {
        json d = document;
        d["buffers"] = {{{"byteLength", bytes_.size()}, {"uri", uri}}};
        return d.dump();
    }

  private:
    std::string bytes_;
};

// What an OBJ shows, by the values of its vertices
struct Obj {
    struct Corner {
        std::vector<float> vertex; // x y z, and r g b when it has them
        std::vector<float> uv;
        bool operator==(const Corner&) const = default;
    };
    struct Triangle {
        std::string material;
        std::array<Corner, 3> corners;
    };
    std::vector<Triangle> triangles;
    size_t vertices = 0;
    std::map<std::string, std::map<std::string, std::string>> materials;

    explicit Obj(const ConvertedModel& model) {
        std::vector<std::vector<float>> v, vt;
        std::string line, material;
        std::ifstream in(model.objPath);
        while (std::getline(in, line)) {
            std::istringstream words(line);
            std::string keyword;
            words >> keyword;
            if (keyword == "v" || keyword == "vt") {
                std::vector<float> numbers;
                for (float n; words >> n;)
                    numbers.push_back(n);
                (keyword == "v" ? v : vt).push_back(numbers);
            } else if (keyword == "usemtl") {
                material = line.substr(7);
            } else if (keyword == "f") {
                Triangle t;
                t.material = material;
                for (auto& corner : t.corners) {
                    std::string word;
                    words >> word;
                    const size_t slash = word.find('/');
                    corner.vertex = v.at(std::stoul(word) - 1);
                    if (slash != std::string::npos && word.at(slash + 1) != '/')
                        corner.uv = vt.at(std::stoul(word.substr(slash + 1)) - 1);
                }
                triangles.push_back(t);
            }
        }
        vertices = v.size();
        std::ifstream mtl(model.mtlPath);
        while (std::getline(mtl, line)) {
            const size_t space = line.find(' ');
            if (space == std::string::npos)
                continue;
            if (line.starts_with("newmtl "))
                material = line.substr(7);
            else
                materials[material][line.substr(0, space)] = line.substr(space + 1);
        }
    }

    // The first coordinate of the corners of each triangle: enough to tell the vertices of these tests apart
    std::vector<std::array<float, 3>> xs() const {
        std::vector<std::array<float, 3>> result;
        for (const auto& t : triangles)
            result.push_back({t.corners[0].vertex.at(0), t.corners[1].vertex.at(0), t.corners[2].vertex.at(0)});
        return result;
    }
};

using Xs = std::vector<std::array<float, 3>>;

class GltfToObj : public ::testing::Test {
  protected:
    TestArea ta{TEST_NAME, true};

    Obj convert(const std::string& content, const std::string& name = "model.glb") {
        const fs::path file = writeFile(ta.getPath(name), content);
        return Obj(convertModelToObj(file, ta.getPath("out/model.obj")));
    }
};

// Five vertices at x = 0 to 4, on a zigzag
std::vector<float> zigzag() {
    return {0, 0, 0, 1, 1, 0, 2, 0, 0, 3, 1, 0, 4, 0, 0};
}

TEST_F(GltfToObj, trianglesOfEveryModeAndIndexType) {
    struct Case {
        const char* name;
        int mode;
        int indexType; // 0: no indices
        std::vector<uint32_t> indices;
        Xs expected;
    };
    const std::vector<Case> cases = {
        {"list", 4, 5125, {0, 1, 2, 2, 1, 3}, {{0, 1, 2}, {2, 1, 3}}},
        {"list of bytes", 4, 5121, {4, 3, 2}, {{4, 3, 2}}},
        {"list of shorts, with two indices left over", 4, 5123, {0, 1, 2, 3, 4}, {{0, 1, 2}}},
        {"list without indices", 4, 0, {}, {{0, 1, 2}}},
        // Every other triangle of a strip goes round the other way
        {"strip", 5, 5123, {0, 1, 2, 3, 4}, {{0, 1, 2}, {1, 3, 2}, {2, 3, 4}}},
        // Two strips joined by triangles of two corners
        {"joined strips", 5, 5123, {0, 1, 2, 2, 1, 1, 3, 4}, {{0, 1, 2}, {1, 4, 3}}},
        {"fan", 6, 5123, {0, 1, 2, 3}, {{0, 1, 2}, {0, 2, 3}}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        GltfBuilder g;
        json primitive = {{"attributes", {{"POSITION", g.positions(zigzag())}}}, {"mode", c.mode}};
        if (c.indexType == 5121)
            primitive["indices"] = g.accessor(std::vector<uint8_t>(c.indices.begin(), c.indices.end()), "SCALAR", 5121, 1);
        else if (c.indexType == 5123)
            primitive["indices"] = g.accessor(std::vector<uint16_t>(c.indices.begin(), c.indices.end()), "SCALAR", 5123, 1);
        else if (c.indexType == 5125)
            primitive["indices"] = g.accessor(c.indices, "SCALAR", 5125, 1);
        g.node({{"mesh", g.mesh(primitive)}});
        EXPECT_EQ(convert(g.glb()).xs(), c.expected);
    }
}

// A triangle with corners at x = 0, 1 and 2
json triangle(GltfBuilder& g) {
    return {{"attributes", {{"POSITION", g.positions({0, 0, 0, 1, 1, 0, 2, 0, 0})}}}};
}

TEST_F(GltfToObj, nodesPlaceTheirMeshes) {
    struct Case {
        const char* name;
        json nodes;
        std::vector<int> roots;
        Xs expected;
    };
    const std::vector<Case> cases = {
        {"a translation, kept however small", {{{"mesh", 0}, {"translation", {0.0003, 0, 0}}}}, {0},
         {{0.0003f, 1.0003f, 2.0003f}}},
        {"a child in a scaled parent",
         {{{"children", {1}}, {"scale", {2, 2, 2}}}, {{"mesh", 0}, {"translation", {10, 0, 0}}}}, {0},
         {{20, 22, 24}}},
        {"a mesh shown twice", {{{"mesh", 0}}, {{"mesh", 0}, {"translation", {5, 0, 0}}}}, {0, 1},
         {{0, 1, 2}, {5, 6, 7}}},
        // A mirrored mesh would show its back
        {"a mirror turns the faces over", {{{"mesh", 0}, {"scale", {-1, 1, 1}}}}, {0}, {{0, -2, -1}}},
        {"a matrix is written by columns",
         {{{"mesh", 0}, {"matrix", {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 7, 0, 0, 1}}}}, {0}, {{7, 8, 9}}},
        {"a node outside the scene is not shown", {{{"mesh", 0}}, {{"mesh", 0}, {"translation", {5, 0, 0}}}}, {0},
         {{0, 1, 2}}},
        {"a node that is its own child ends", {{{"mesh", 0}, {"children", {0}}}}, {0}, {{0, 1, 2}}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        GltfBuilder g;
        g.mesh(triangle(g));
        g.document["nodes"] = c.nodes;
        g.document["scenes"] = {{{"nodes", c.roots}}};
        EXPECT_EQ(convert(g.glb()).xs(), c.expected);
    }
}

// The vertices of the OBJ are the different positions of the whole file, so a surface in several parts stays
// connected, as the tools that simplify it need; the texture coordinates do not split them
TEST_F(GltfToObj, equalPositionsAreOneVertex) {
    GltfBuilder g;
    g.document["materials"] = {{{"name", "a"}}, {{"name", "b"}}};
    for (int part = 0; part < 2; part++) {
        // Two triangles with no vertex in common in the file, on the same four corners
        const size_t positions = g.positions({0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 1, 0});
        const size_t uvs = g.accessor(std::vector<float>{0, 0, .5f, 0, .5f, .5f, 0, 0, .5f, .5f, 0, float(part)}, "VEC2", 5126, 2);
        g.node({{"mesh", g.mesh({{"attributes", {{"POSITION", positions}, {"TEXCOORD_0", uvs}}}, {"material", part}})}});
    }
    const Obj obj = convert(g.glb());
    EXPECT_EQ(obj.vertices, 4u);
    ASSERT_EQ(obj.triangles.size(), 4u);
    EXPECT_EQ(obj.triangles[0].material, "a");
    EXPECT_EQ(obj.triangles[3].material, "b");
    // v goes up in an OBJ and down in a glTF
    EXPECT_EQ(obj.triangles[0].corners[2].uv, (std::vector<float>{.5f, .5f}));
    EXPECT_EQ(obj.triangles[1].corners[2].uv, (std::vector<float>{0, 1}));
    EXPECT_EQ(obj.triangles[3].corners[2].uv, (std::vector<float>{0, 0}));
}

TEST_F(GltfToObj, numbersOfEveryKindAndInterleavedOnes) {
    GltfBuilder g;
    const size_t positions = g.positions({0, 0, 0, 1, 1, 0, 2, 0, 0});
    const size_t bytes = g.accessor(std::vector<uint8_t>{255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 51, 255}, "VEC4", 5121, 4, true);
    g.node({{"mesh", g.mesh({{"attributes", {{"POSITION", positions}, {"COLOR_0", bytes}}}})}});
    // Fractions of the largest number, also where the file forgets to say "normalized"
    const size_t shorts = g.accessor(std::vector<uint16_t>{65535, 0, 0, 0, 0, 65535, 0, 0, 0, 0, 13107, 0}, "VEC3", 5123, 4);
    g.document["accessors"][shorts]["count"] = 3;
    g.document["bufferViews"].back()["byteStride"] = 8;
    g.node({{"mesh", g.mesh({{"attributes", {{"POSITION", positions}, {"COLOR_0", shorts}}}})}});

    const Obj obj = convert(g.glb());
    ASSERT_EQ(obj.triangles.size(), 2u);
    for (const auto& t : obj.triangles) {
        EXPECT_EQ(t.corners[0].vertex, (std::vector<float>{0, 0, 0, 1, 0, 0}));
        EXPECT_EQ(t.corners[1].vertex, (std::vector<float>{1, 1, 0, 0, 1, 0}));
        EXPECT_EQ(t.corners[2].vertex, (std::vector<float>{2, 0, 0, 0, 0, .2f}));
    }
}

TEST_F(GltfToObj, theBufferIsInTheGlbInAFileOrInADataUri) {
    GltfBuilder g;
    g.node({{"mesh", g.mesh(triangle(g))}});
    const Xs expected = {{0, 1, 2}};
    EXPECT_EQ(convert(g.glb()).xs(), expected);
    writeFile(ta.getPath("data/geometry.bin"), g.bytes());
    EXPECT_EQ(convert(g.gltf("data/geometry.bin"), "file.gltf").xs(), expected);
    EXPECT_EQ(convert(g.gltf("data:application/octet-stream;base64," + Base64::encode(g.bytes())), "uri.gltf").xs(), expected);
}

// Materials with one name would be one material in an MTL, and a name is one line
TEST_F(GltfToObj, everyMaterialHasANameOfItsOwn) {
    GltfBuilder g;
    g.document["materials"] = json::array();
    const std::vector<json> names = {"wood", "wood", "two\nlines", nullptr};
    for (size_t i = 0; i < names.size(); i++) {
        json material = {{"pbrMetallicRoughness", {{"baseColorFactor", {0.25 * double(i), 0, 0, 1}}}}};
        if (!names[i].is_null())
            material["name"] = names[i];
        g.document["materials"].push_back(material);
        json primitive = triangle(g);
        primitive["material"] = i;
        g.node({{"mesh", g.mesh(primitive)}});
    }
    const Obj obj = convert(g.glb());
    ASSERT_EQ(obj.triangles.size(), names.size());
    std::set<std::string> used;
    for (size_t i = 0; i < names.size(); i++) {
        const std::string& name = obj.triangles[i].material;
        used.insert(name);
        ASSERT_TRUE(obj.materials.count(name)) << name;
        EXPECT_FLOAT_EQ(std::stof(obj.materials.at(name).at("Kd")), 0.25f * float(i)) << name;
    }
    EXPECT_EQ(used.size(), names.size());
}

// Points and lines are no surface; a sparse accessor is read by Assimp
TEST_F(GltfToObj, whatIsNotATriangleIsLeftOutAndSparseAccessorsAreRead) {
    GltfBuilder g;
    g.node({{"mesh", g.mesh({{"attributes", {{"POSITION", g.positions(zigzag())}}}, {"mode", 0}})}});
    g.node({{"mesh", g.mesh(triangle(g))}});
    EXPECT_EQ(convert(g.glb()).xs(), (Xs{{0, 1, 2}}));

    GltfBuilder sparse;
    const json primitive = triangle(sparse);
    const size_t indices = sparse.accessor(std::vector<uint16_t>{2}, "SCALAR", 5123, 1);
    const size_t values = sparse.positions({9, 0, 0});
    const auto viewOf = [&](size_t accessor) { return sparse.document["accessors"][accessor]["bufferView"]; };
    sparse.document["accessors"][0]["sparse"] = {
        {"count", 1}, {"indices", {{"bufferView", viewOf(indices)}, {"componentType", 5123}}}, {"values", {{"bufferView", viewOf(values)}}}};
    sparse.node({{"mesh", sparse.mesh(primitive)}});
    sparse.document["scenes"] = {{{"nodes", {0}}}};
    sparse.document["scene"] = 0;
    EXPECT_EQ(convert(sparse.glb()).xs(), (Xs{{0, 1, 9}}));
}

// A file that is not what it says is refused, and leaves no OBJ that looks whole
TEST_F(GltfToObj, damagedFilesAreRefused) {
    const auto with = [](const std::function<void(GltfBuilder&)>& damage) {
        GltfBuilder g;
        json primitive = triangle(g);
        primitive["indices"] = g.accessor(std::vector<uint16_t>{0, 1, 2}, "SCALAR", 5123, 1);
        g.node({{"mesh", g.mesh(primitive)}});
        damage(g);
        return g.glb();
    };
    const std::string whole = with([](GltfBuilder&) {});
    const std::map<std::string, std::string> files = {
        {"a face of a vertex that is not there", with([](GltfBuilder& g) {
             g.document["meshes"][0]["primitives"][0]["indices"] = g.accessor(std::vector<uint16_t>{0, 1, 3}, "SCALAR", 5123, 1);
         })},
        {"more vertices than data", with([](GltfBuilder& g) { g.document["accessors"][0]["count"] = 4; })},
        {"a count that overflows", with([](GltfBuilder& g) { g.document["accessors"][0]["count"] = uint64_t{1} << 63; })},
        {"a negative offset", with([](GltfBuilder& g) { g.document["bufferViews"][0]["byteOffset"] = -4; })},
        {"a view past the buffer", with([](GltfBuilder& g) { g.document["bufferViews"][0]["byteLength"] = 1 << 20; })},
        {"a mesh that is not there", with([](GltfBuilder& g) { g.document["nodes"][0]["mesh"] = 7; })},
        {"a member of another type", with([](GltfBuilder& g) { g.document["nodes"][0]["translation"] = {"a", 0, 0}; })},
        {"no positions", with([](GltfBuilder& g) { g.document["meshes"][0]["primitives"][0]["attributes"] = json::object(); })},
        {"no triangles", with([](GltfBuilder& g) { g.document["meshes"][0]["primitives"][0]["mode"] = 1; })},
        {"a compression that is not read", with([](GltfBuilder& g) {
             g.document["bufferViews"][0]["extensions"] = {{"EXT_meshopt_compression", json::object()}};
         })},
        {"a file that ends early", whole.substr(0, whole.size() - 12)},
        {"no file at all", ""},
    };
    for (const auto& [name, content] : files) {
        SCOPED_TRACE(name);
        EXPECT_THROW(convert(content), AppException);
    }
}

// The bounds and the triangles of a glTF come from its document, at the place its nodes give it
TEST_F(GltfToObj, modelInfoReadsTheDocument) {
    GltfBuilder g;
    json primitive = triangle(g);
    g.document["accessors"][0]["min"] = {0, 0, 0};
    g.document["accessors"][0]["max"] = {2, 1, 0};
    g.mesh(primitive);
    g.node({{"mesh", 0}, {"translation", {10, 20, 30}}});
    g.node({{"mesh", 0}, {"scale", {2, 2, 2}}});
    ModelInfo info;
    ASSERT_TRUE(getModelInfo(writeFile(ta.getPath("m.glb"), g.glb()).string(), info));
    EXPECT_EQ(info.faceCount, 2u);
    EXPECT_EQ((std::array<double, 6>{info.minX, info.minY, info.minZ, info.maxX, info.maxY, info.maxZ}),
              (std::array<double, 6>{0, 0, 0, 12, 21, 30}));
}

// Polygons count as the triangles they make; blanks, comments, line ends of Windows and faces that go on in the
// next line are read; a vertex may have a colour
TEST_F(GltfToObj, modelInfoReadsAnObj) {
    const fs::path obj = writeFile(ta.getPath("m.obj"),
                                   "# v 900 900 900\r\nmtllib m.mtl\r\n  v\t-1 +2 3.5e0 0.1 0.2 0.3\r\nv 4 5 6\nv 0 0 0\nv 1 1 1\n"
                                   "vn 99 99 99\nvt 99 99\nf 1/1/1 2/2/2 3/3/3\r\nf 1 2 3 4\nf 1 2 \\\n 3 4 1\nf 1 2\nf -1 -2 -3 # end\n");
    ModelInfo info;
    ASSERT_TRUE(getModelInfo(obj.string(), info));
    EXPECT_EQ(info.faceCount, 1u + 2u + 3u + 1u);
    EXPECT_EQ((std::array<double, 6>{info.minX, info.minY, info.minZ, info.maxX, info.maxY, info.maxZ}),
              (std::array<double, 6>{-1, 0, 0, 4, 5, 6}));
}

#ifdef __linux__
// A value of /proc/self/status, in bytes
size_t processStatus(const std::string& name) {
    std::ifstream in("/proc/self/status");
    for (std::string line; std::getline(in, line);)
        if (line.starts_with(name + ":"))
            return std::stoull(line.substr(name.size() + 1)) * 1024;
    return 0;
}

// The conversion of a model that is all geometry takes less memory than the file has bytes: read whole by a
// scene library, such a model took 27 times its size and the process of the host with it
TEST_F(GltfToObj, aDenseModelTakesLessMemoryThanItsFile) {
    SKIP_UNDER_SANITIZER("the memory of an instrumented process is not that of the conversion");
    constexpr uint32_t side = 1000;
    std::vector<float> xyz, uv;
    std::vector<uint8_t> colours;
    std::vector<uint32_t> indices;
    for (uint32_t y = 0; y < side; y++)
        for (uint32_t x = 0; x < side; x++) {
            xyz.insert(xyz.end(), {float(x), float(y), float((x * 7919 + y * 104729) % 1000) * 0.001f});
            uv.insert(uv.end(), {float(x) / side, float(y) / side});
            colours.insert(colours.end(), {uint8_t(x), uint8_t(y), uint8_t(x + y), 255});
            if (x + 1 < side && y + 1 < side) {
                const uint32_t i = y * side + x;
                indices.insert(indices.end(), {i, i + 1, i + side, i + 1, i + side + 1, i + side});
            }
        }
    const fs::path file = ta.getPath("dense.glb");
    {
        GltfBuilder g;
        const size_t p = g.positions(xyz), c = g.accessor(colours, "VEC4", 5121, 4, true), t = g.accessor(uv, "VEC2", 5126, 2);
        g.node({{"mesh", g.mesh({{"attributes", {{"POSITION", p}, {"COLOR_0", c}, {"TEXCOORD_0", t}}},
                                 {"indices", g.accessor(indices, "SCALAR", 5125, 1)}})}});
        writeFile(file, g.glb());
    }
    xyz = {}, uv = {}, colours = {}, indices = {};

    // The peak starts again from what the process has now
    std::ofstream("/proc/self/clear_refs") << 5 << std::flush;
    const size_t before = processStatus("VmRSS");
    if (processStatus("VmHWM") > before + (size_t{8} << 20))
        GTEST_SKIP() << "the peak of the process cannot be reset here";
    const ConvertedModel model = convertModelToObj(file, ta.getPath("out/dense.obj"));
    const size_t taken = processStatus("VmHWM") - before;
    EXPECT_LT(taken, fs::file_size(file)) << taken / 1048576 << " MiB";
    ModelInfo info;
    ASSERT_TRUE(getModelInfo(model.objPath, info));
    EXPECT_EQ(info.faceCount, uint64_t{2} * (side - 1) * (side - 1));
}
#endif

// The build converts a glTF in the raster helper: what happens to that process is a failed build, not the end of
// the host
TEST_F(GltfToObj, aBuildConvertsInTheHelper) {
    class Helper : public testutils::RealRasterHelper {
      public:
        json operate(const char* op, const fs::path&, const fs::path&, const json&, const raster::ProgressCallback&) override {
            ops.push_back(op);
            throw raster::RasterNotReadException(raster::ErrorCode::Limit, "not enough memory");
        }
        std::vector<std::string> ops;
    };
    GltfBuilder g;
    g.node({{"mesh", g.mesh(triangle(g))}});
    const fs::path file = writeFile(ta.getPath("m.glb"), g.glb());
    Helper helper;
    const raster::ScopedRasterHelper installed(helper);
    EXPECT_THROW(buildBm3d(file.string(), ta.getPath("m.bm3d").string(), false), raster::RasterNotReadException);
    EXPECT_EQ(helper.ops, std::vector<std::string>{raster::op::kConvertModel});
    EXPECT_FALSE(fs::exists(ta.getPath("m.bm3d")));
}

}  // namespace

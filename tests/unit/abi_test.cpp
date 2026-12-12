/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The ABI handshake. The library, the C ABI and the release have one version, the
// "version" of package.json: ddb_version.h is generated from it, and the ABI is its MAJOR and
// MINOR. DDBGetAbiVersion() encodes DDB_ABI_MAJOR/DDB_ABI_MINOR, and
// DDBGetCapabilities() returns the version, the error codes, the cancellable exports and the
// symbol manifest (src/include/ddb.symbols, embedded at build time). Both are exempt accessors:
// they never change the last error. scripts/check-abi.py checks the same manifest against the
// symbols the built library exports (CI); the capabilities JSON shape is a contract fixture
// (ContractFixturesCapabilities, tests/contract).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "ddb.h"
#include "gtest/gtest.h"
#include "json.h"

namespace
{
    struct Manifest
    {
        std::vector<std::string> symbols; // in file order
    };

    // src/include/ddb.symbols (DDB_SYMBOLS_MANIFEST, tests/CMakeLists.txt)
    Manifest readManifest()
    {
        Manifest manifest;
        std::ifstream in(DDB_SYMBOLS_MANIFEST);
        EXPECT_TRUE(in.good()) << DDB_SYMBOLS_MANIFEST;
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty())
                continue;
            if (line[0] == '#')
                continue;
            manifest.symbols.push_back(line);
        }
        return manifest;
    }

    json capabilities()
    {
        const char *text = DDBGetCapabilities();
        EXPECT_NE(text, nullptr);
        return json::parse(text != nullptr ? text : "null");
    }

    TEST(AbiVersion, encodesTheHeaderVersion)
    {
        const uint32_t version = DDBGetAbiVersion();
        EXPECT_EQ(version >> 16, static_cast<uint32_t>(DDB_ABI_MAJOR));
        EXPECT_EQ(version & 0xFFFFu, static_cast<uint32_t>(DDB_ABI_MINOR));
    }

    // Pinned: 2.0.0 is the first release with the handshake and the C ABI of the one version; 2.4
    // is the ABI after 2.0.1 and adds DDBAlignRasterEx, DDBMaskBordersEx, DDBMergeMultispectralEx,
    // DDBRasterOptions with the raster value exports (DDBGetRasterValueInfoEx,
    // DDBGetRasterPointValueEx, DDBGetRasterPointValuePixelEx, DDBGetRasterAreaStatsEx,
    // DDBGetRasterAreaStatsPixelEx, DDBGetRasterProfileEx, DDBGenerateContoursEx,
    // DDBGenerateMemoryThumbnailEx2, DDBMemoryTileEx2, DDBExportRaster3), the build key members,
    // DDBBuildEx2, DDBGenerateContoursEx2, DDBRasterOptions.rescaleUnit and the window
    // of DDBExportRaster3 (DDB_RASTER_OPT_BBOX); 2.5 adds DDBMemoryTileEx3 (the visualization
    // tile in a chosen format) and DDBRenderRasterRegionEx2 and DDBRenderRasterIndexEx (a region and an
    // index render over a background, DDBRenderOptions, or as their RGBA pixels); 2.6 adds no export (the
    // tiles and builds of ddb-tilers, the artefactCacheMb setting of the configuration); 2.7 adds no export
    // (the renders, reads and operations of rasters through ddb-tilers and the raster helper); 2.8 adds no
    // export (point clouds in any coordinate system: the crsStatus property, the crs of the pointcloud.copc
    // artifact, the completeness of COPCs built before 2.8, bounded point-cloud tiles); 2.9 adds DDBRescanEx2
    // (the rescan of the entries a list of paths names); 2.10 adds DDBFindCoverage (the images whose footprint
    // covers a geometry); 2.11 adds DDBBuildRasterStatistics (the statistics of a built COG written next to it,
    // the statistics member of the raster.cog artifact, the formulas of DDBGetRasterInfo); 2.12 adds
    // DDBGetRasterValueInfoEx2 (the value info of an entry, with the statistics its COG build counted in the
    // uploaded file, the sourceStatistics member of the raster.cog artifact); 2.13 adds DDBCleanupCache (the
    // removal of what the cache and the temporary folder kept past an age; no artefact cache any more); 2.14
    // adds no export (the cameraRollAxis, bandName and centralWavelength properties of a photo, its footprint
    // from the corners of the image); 2.15 adds no export (the phase "model" of DDBBuildEx2, with the fraction of
    // a model build); 2.16 adds no export (the rescans are cancellable; the statistics count only opaque pixels).
    // A new minor or major release changes this on purpose, together with the capabilities
    // fixture (tests/contract/fixtures/capabilities.json).
    TEST(AbiVersion, is2_16)
    {
        EXPECT_EQ(DDB_ABI_MAJOR, 2);
        EXPECT_EQ(DDB_ABI_MINOR, 16);
        EXPECT_EQ(DDBGetAbiVersion(), 0x00020010u);
    }

    // The one source of the version is package.json: the macros ddb_version.h generates from it
    // (CMake, at configure time) are the same numbers, and the ABI is the MAJOR and the MINOR
    TEST(AbiVersion, macrosEqualPackageJson)
    {
        std::ifstream in(DDB_PACKAGE_JSON);
        ASSERT_TRUE(in.good()) << DDB_PACKAGE_JSON;
        const std::string version = json::parse(in)["version"];
        int major = -1, minor = -1, patch = -1;
        ASSERT_EQ(std::sscanf(version.c_str(), "%d.%d.%d", &major, &minor, &patch), 3) << version;
        EXPECT_EQ(DDB_VERSION_MAJOR, major);
        EXPECT_EQ(DDB_VERSION_MINOR, minor);
        EXPECT_EQ(DDB_VERSION_PATCH, patch);
        EXPECT_EQ(std::string(DDB_VERSION_STRING), version);
        EXPECT_EQ(DDB_ABI_MAJOR, major);
        EXPECT_EQ(DDB_ABI_MINOR, minor);
        // The loaded library reports the version it was built from (DDBGetVersion adds the commit)
        EXPECT_EQ(std::string(DDBGetVersion()).rfind(version, 0), 0u) << DDBGetVersion();
    }

    TEST(Capabilities, reportsTheAbiAndVersion)
    {
        const json caps = capabilities();
        ASSERT_TRUE(caps.is_object()) << caps.dump();
        EXPECT_EQ(caps["abi"], json({{"major", DDB_ABI_MAJOR}, {"minor", DDB_ABI_MINOR}}));
        EXPECT_EQ(caps["version"], DDBGetVersion());
    }

    TEST(Capabilities, symbolsEqualTheManifest)
    {
        const json caps = capabilities();
        const Manifest manifest = readManifest();
        ASSERT_FALSE(manifest.symbols.empty());
        EXPECT_EQ(caps["symbols"], json(manifest.symbols));
        // The handshake exports list themselves
        const std::set<std::string> symbols(manifest.symbols.begin(), manifest.symbols.end());
        EXPECT_EQ(symbols.size(), manifest.symbols.size()) << "duplicate symbols";
        EXPECT_EQ(symbols.count("DDBGetAbiVersion"), 1u);
        EXPECT_EQ(symbols.count("DDBGetCapabilities"), 1u);
    }

    TEST(Capabilities, errorCodesMatchTheEnum)
    {
        json expected = json::object();
#define EXPECT_CODE(name) expected[#name] = DDBERR_##name
        EXPECT_CODE(NONE);
        EXPECT_CODE(EXCEPTION);
        EXPECT_CODE(BUILDDEPMISSING);
        EXPECT_CODE(BUILDINPROGRESS);
        EXPECT_CODE(CANCELED);
        EXPECT_CODE(BUSY);
        EXPECT_CODE(NOTFOUND);
        EXPECT_CODE(INVALIDARGS);
        EXPECT_CODE(RETRYABLE);
        EXPECT_CODE(SHUTDOWN);
#undef EXPECT_CODE
        EXPECT_EQ(capabilities()["errorCodes"], expected);
    }

    // The reasons DDBGetLastErrorReason returns (new in 2.0): sorted, unique, the documented names
    TEST(Capabilities, errorReasonsAreTheDocumentedNames)
    {
        const json reasons = capabilities()["errorReasons"];
        ASSERT_TRUE(reasons.is_array()) << reasons.dump();
        EXPECT_EQ(reasons, json({"idleTimeout", "invalidContent", "lowDiskSpace", "noSpaceOnDevice"}));
    }

    // The exports that honour a cancel token (each one is called with a canceled token in
    // c_abi_cancel_test.cpp): exports, sorted, DDBExportRaster2 (progress callback) among them
    TEST(Capabilities, cancellableAreSortedExports)
    {
        const json caps = capabilities();
        const auto &symbols = caps["symbols"];
        ASSERT_TRUE(caps["cancellable"].is_array());
        for (const auto &name : caps["cancellable"])
            EXPECT_NE(std::find(symbols.begin(), symbols.end(), name), symbols.end()) << name;
        EXPECT_TRUE(std::is_sorted(caps["cancellable"].begin(), caps["cancellable"].end()));
        EXPECT_NE(std::find(caps["cancellable"].begin(), caps["cancellable"].end(), "DDBExportRaster2"),
                  caps["cancellable"].end());
    }

    // Built once: every call and every thread gets the same string, valid for the process
    TEST(Capabilities, sameStringOnEveryThread)
    {
        constexpr int kThreads = 8;
        std::vector<const char *> seen(kThreads, nullptr);
        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; i++)
            threads.emplace_back([&seen, i] { seen[static_cast<size_t>(i)] = DDBGetCapabilities(); });
        for (auto &t : threads)
            t.join();
        ASSERT_NE(seen[0], nullptr);
        for (const char *p : seen)
            EXPECT_EQ(p, seen[0]);
        EXPECT_EQ(DDBGetCapabilities(), seen[0]);
    }

    // Exempt accessors: a caller reads the handshake between a failing call and DDBGetLastError()
    TEST(Capabilities, accessorsKeepTheLastError)
    {
        char *out = nullptr;
        ASSERT_EQ(DDBInit(nullptr, &out), DDBERR_EXCEPTION);
        const std::string error = DDBGetLastError();
        ASSERT_FALSE(error.empty());

        EXPECT_NE(DDBGetAbiVersion(), 0u);
        EXPECT_NE(DDBGetCapabilities(), nullptr);
        EXPECT_EQ(DDBGetLastError(), error);
        // A second call (the string is built already) does not touch it either
        EXPECT_NE(DDBGetCapabilities(), nullptr);
        EXPECT_EQ(DDBGetLastError(), error);
    }
}

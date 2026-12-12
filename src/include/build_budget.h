/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef BUILD_BUDGET_H
#define BUILD_BUDGET_H

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>


namespace ddb {

// Receives how far a build is: the fraction of its work done from 0 to 1, or -1 when that is not known,
// and the phase it is in (a short token, empty when it has none). Called from any thread of the build, and
// possibly at the same time (the C API serializes them); it must not throw.
using BuildProgressCallback = std::function<void(double fraction, std::string_view phase)>;

// What a caller asks of one build, besides what to build. Passed by value down the build path
// (DDBBuildEx, ddb build, ddb::build / buildAll / buildPending, BuildContext, the builders): no
// process-wide state, so concurrent builds keep their own.
struct BuildOptions {
    // The most threads this build may use; it only lowers. The GDAL warps of a raster build,
    // bm3d and the COPC build of a point cloud get the lower of it and the DDB_BUILD_THREADS
    // budget (BuildResourceBudget::fromConfig). Obj2Tiles is not under that budget: it runs on the
    // lowest of it, DDB_OBJ2TILES_MAX_CORES (else an inherited DOTNET_PROCESSOR_COUNT) and the
    // host cores, and a cap that does not lower that count is no cap (obj2tiles_runner.h).
    // Nothing: each tool as without a cap. build-lod (splats) has no thread option: the cap does
    // not bound it.
    std::optional<int> threads;

    // Where the build reports its progress (DDBBuildEx2); empty: nowhere. A build of several entries
    // (buildAll, buildPending) reports the fraction of the entries done plus the fraction of the one it builds
    // (forSlice); a build of one entry the phases of that entry: a COG build "warping", "overviews",
    // "compressing" and "statistics", a model build "model" (0 to 0.3 bm3d, 0.3 to 1 the 3D Tiles), any other build
    // the type of the entry (-1 until it is done). The fraction a build reports never goes down.
    BuildProgressCallback progress;

    // Reports to progress when there is one
    void reportProgress(double fraction, std::string_view phase = {}) const {
        if (progress)
            progress(fraction, phase);
    }

    // Called by a builder that publishes its own output (a vector build, the 3D Tiles of a model) right before it
    // does, with its output complete and nothing of it published yet. The build of an entry (build_dispatch.cpp)
    // checks there that the files the build read are still the ones it found, and throws
    // BuildInputsChangedException when they are not: the builder then publishes nothing. Empty: nothing to check.
    std::function<void()> beforePublish;

    // Calls beforePublish when there is one
    void confirmBeforePublish() const {
        if (beforePublish)
            beforePublish();
    }

    // These options for one part of a larger build: what it reports (0 to 1) is mapped into [begin, end] of the
    // fraction of the whole (an unknown fraction is begin)
    BuildOptions forSlice(double begin, double end) const;

    // The options of a build capped to `threads` threads; throws InvalidArgsException unless
    // 1 <= threads <= MaxThreads
    static BuildOptions withThreads(int64_t threads);
    // What withThreads refuses, as a sentence ("threads must be an integer from 1 to 4096")
    static std::string threadsRule();

    // Largest cap accepted (the CPU pool itself is limited to this many tokens)
    static constexpr int MaxThreads = 4096;
};

// Resources one build may use. Read in one place from the config
// options below (environment variables or CPLSetConfigOption):
//   DDB_COG_CACHE_MB    with DDB_WARP_MEMORY_MB, the memory of a raster (COG) build: the COG
//                       builder of ddb-tilers is given their sum (default 1024)
//   DDB_WARP_MEMORY_MB  the rest of that memory (default 512)
//   DDB_BUILD_THREADS   threads one build wants: the COG builder's for a raster build, bm3d's for a
//                       model build, the COPC builder's for a point cloud build; 0 = all cores
//                       (default min(8, cores)).
//                       The CPU token pool (parallel.h) decides how many run.
// A BuildOptions cap lowers the threads: the one place that decides how many threads a build
// asks the pool for.
struct BuildResourceBudget {
    int64_t cacheBytes;
    int warpMemoryMb;
    int threads;  // >= 1

    static BuildResourceBudget fromConfig(const BuildOptions& options = {});
};

// Applies the gdalCacheMb setting (process_config.h) to GDAL's process-wide block cache (GDAL
// default: 5% of RAM). Set with DDBConfigure, it is the size of the cache: exactly that, at once.
// From DDB_GDAL_CACHE_MB or the default (1024 MB) it is a bound: it lowers the
// cache, never raises it, and does nothing when GDAL_CACHEMAX is set explicitly. The setting put
// back to null undoes what DDBConfigure did, then bounds the cache as above.
// Called by ddb::registerProcess, and by ProcessConfig::configure when the setting changes.
void applyGdalCacheSetting();

}  // namespace ddb

#endif  // BUILD_BUDGET_H

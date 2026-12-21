/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef OBJ2TILES_RUNNER_H
#define OBJ2TILES_RUNNER_H

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include "build_budget.h"
#include "fs.h"
#include "process_runner.h"
#include "tool_progress.h"

namespace ddb
{

    namespace obj2tiles
    {

        // Options forwarded to the Obj2Tiles CLI. Defaults mirror the Obj2Tiles
        // CLI defaults (divisions=2, lods=3, lodTextureScale=0.5). When localMode is
        // true the model is tiled with an identity transform (no ECEF georeferencing)
        // and lat/lon/alt are ignored. octree/lodTextureScale are supported since
        // v1.5.0 (OpenDroneMap/Obj2Tiles#95); textureFormat/ktx2Quality since v1.6.0
        // (OpenDroneMap/Obj2Tiles#97); splitStrategy since v1.4.0
        // (OpenDroneMap/Obj2Tiles#92); ktx2Threads since v1.8.0 (OpenDroneMap/Obj2Tiles#102); lodRatio
        // since v1.13.0 (OpenDroneMap/Obj2Tiles#119).
        // All of these flags are emitted only when set to a non-default (or non-empty)
        // value, so callers targeting an older Obj2Tiles binary can simply leave them unset.
        struct Obj2TilesOptions
        {
            int lods = 3;                  // --lods
            int divisions = 2;             // --divisions
            bool localMode = true;         // --local (identity matrix, non-georeferenced)
            std::optional<double> lat;     // --lat  (ignored when localMode)
            std::optional<double> lon;     // --lon  (ignored when localMode)
            double alt = 0.0;              // --alt  (ignored when localMode)
            // --y-up-to-z-up (ignored when localMode): set it when the Z axis of the model is up.
            // The content of a tile is glTF, whose Y axis is up, so a renderer turns it by 90
            // degrees about X; Obj2Tiles writes the coordinates of the OBJ as they are, and this
            // flag puts the turn back in the root transform. Despite the name of the flag, a model
            // whose Y axis is up needs none.
            bool zUpInput = false;
            bool octree = false;           // --octree (since v1.5.0)
            double lodTextureScale = 0.5;  // --lod-texture-scale (since v1.5.0; Obj2Tiles default)
            std::string textureFormat;     // --texture-format (since v1.6.0; "Ktx2"/"Webp"/"Jpeg", empty = Obj2Tiles default "Jpeg")
            int ktx2Quality = 128;         // --ktx2-quality (since v1.6.0; 1-255, only emitted when textureFormat == "Ktx2")
            int ktx2Threads = 0;           // --ktx2-threads (since v1.8.0; 0 = single-threaded encoder, only emitted when textureFormat == "Ktx2" and no core cap applies)
            // --lod-ratio (since v1.13.0): each level keeps this share of the triangles of the level
            // below it; empty = the Obj2Tiles default
            std::optional<double> lodRatio;
            std::string splitStrategy;     // --split-strategy (since v1.4.0; "VertexMedian"/"VertexBaricenter"/"AbsoluteCenter", empty = Obj2Tiles default)
            std::optional<int> maxCores;   // the cores the child may use at most (the cap of a build, build_budget.h): lowers DDB_OBJ2TILES_MAX_CORES, an inherited DOTNET_PROCESSOR_COUNT or the host cores, never raises them, and is no cap at all when it does not lower them; not an Obj2Tiles flag
            // Receives the progress of the conversion as a fraction of a whole model build, from model_progress::Bm3dShare
            // to 1 (the part after bm3d), with the phase model_progress::Phase; it never goes down. Empty: not reported
            // (the tool is started with --progress all the same). Not an Obj2Tiles flag
            BuildProgressCallback progress;
        };

        // What part of the conversion each stage of Obj2Tiles is (--progress, Obj2Tiles v1.10.0 and
        // later): the fraction of the conversion is the spans of the stages done plus the span of the
        // stage it is in, in the order below. A stage that Obj2Tiles does not report is passed over.
        // The spans add up to 1. They are the medians of the shares of the stages in the time of the
        // conversion, normalised to 1, of seven models converted with Obj2Tiles v1.11.0.
        struct StageSpan
        {
            std::string_view stage;
            double span;
        };
        inline constexpr std::array<StageSpan, 4> kStageSpans{{{"decimation", 0.04},
                                                               {"splitting", 0.20},
                                                               {"root", 0.02},
                                                               {"tiling", 0.74}}};

        // The fraction of the conversion, 0 to 1, when `stage` has done `stageFraction` (0 to 1) of
        // itself. The stage "done" is the end. nullopt for a stage that is not in kStageSpans.
        std::optional<double> conversionFraction(std::string_view stage, double stageFraction);

        // Reads a line of Obj2Tiles's output as a progress line: a JSON object with the "stage" and
        // the "percent" (0 to 100) of that stage, which is the fraction (0 to 1) of the line and
        // the stage its phase. No other field is read. A line that does not start with "{" is
        // another line (the log of Obj2Tiles never does). The line of the stage "error", the last
        // one of a run that failed, repeats the reason that Obj2Tiles has already printed in words
        // (" !> Exception: ..." and the like), so it is Omitted: in the kept output it would push
        // that line out. A line that starts with "{" and is not a JSON object with a stage and a
        // percent from 0 to 100, or has more than tools::MaxProgressLineLength bytes, cannot be
        // read. None of them fails a conversion.
        tools::ProgressLine parseProgressLine(std::string_view line);

        // The folder, next to the Obj2Tiles executable, that holds the libktx of Obj2Tiles
        // (ktx.dll, libktx.so or libktx.dylib). It has a folder of its own because on Windows ddb.dll
        // links the libktx of vcpkg, a different build also called ktx.dll: next to Obj2Tiles.exe, in
        // the folder of ddb.dll, one of the two would replace the other and each program would run with
        // a library it was not built for. scripts/download-obj2tiles.* and the packaging scripts
        // put the library of the Obj2Tiles archive in a folder of this name.
        inline constexpr std::string_view kKtxFolderName = "obj2tiles-ktx";

        // The folder of the libktx of Obj2Tiles next to `binary` (kKtxFolderName), or an empty path when
        // there is none: an Obj2Tiles that sits with its libktx, as in older installs, needs no
        // option to find it.
        fs::path ktxFolderOf(const fs::path &binary);

        // Locates the Obj2Tiles executable with tools::findTool (see tool_locator.h for the
        // search order); DDB_OBJ2TILES_PATH, when non-empty, is authoritative.
        // Returns an empty path if no usable binary is found. The result is cached
        // for the lifetime of the process; pass forceRefresh=true to bypass the cache.
        fs::path findObj2TilesBinary(bool forceRefresh = false);

        /**
         * @brief Convert a single OBJ to an OGC 3D Tiles tileset with Obj2Tiles.
         *
         * The destination must be absent or an empty directory. A pre-existing
         * nonempty destination is rejected before launching the tool, with its
         * files preserved. Intentional rebuilds must use a fresh staging directory
         * (buildModel3DTiles provides staging and publication of a replacement).
         *
         * The child uses process::run supervision (null stdin, isolated descriptors,
         * idle timeout and orphan protection). Output is logged at debug level;
         * failures include the exit/signal diagnostic and output tail.
         * DDB_OBJ2TILES_MAX_CORES is read on each call: a positive decimal integer
         * sets DOTNET_PROCESSOR_COUNT in the child only, capped to known hardware
         * concurrency. Empty/unset inherits the environment; invalid values are
         * logged and ignored. libktx encoder threads are native and ignore
         * DOTNET_PROCESSOR_COUNT, so opts.ktx2Threads is dropped whenever a core
         * cap applies (DDB_OBJ2TILES_MAX_CORES, opts.maxCores or an inherited
         * DOTNET_PROCESSOR_COUNT). opts.maxCores, the cap of a build, sets DOTNET_PROCESSOR_COUNT
         * like the variable does when it is below the cores the child gets without it (the
         * variable, else an inherited DOTNET_PROCESSOR_COUNT, else the host cores); otherwise it
         * limits nothing and the run is that of no cap (opts.ktx2Threads kept).
         *
         * @param inputObj Source OBJ file.
         * @param outDir Absent or empty destination for tileset.json and LOD-* tiles.
         * @param opts Options forwarded to the tool. A request for KTX2 textures also names the folder
         *        of its own libktx (--ktx-path, ktxFolderOf) when the executable has one next to it. The
         *        tool is started with --progress (v1.10.0
         *        or later: an older one refuses it and the run fails): its progress lines go to
         *        opts.progress and are not in errorOut; every other line of its output is written
         *        to the debug log after "[Obj2Tiles]", the JSON line of the stage "error" included,
         *        which is not in errorOut either.
         * @param errorOut Actionable failure diagnostic; cleared on entry.
         * @param binary Explicit executable, or empty to use findObj2TilesBinary().
         * @param runner Starts the child (process::systemProcessRunner() by default; a test
         *        passes a fake).
         * @return true when the child exits successfully and produces tileset.json;
         *         false on invalid destination, missing tool/input or tool failure.
         */
        bool runObj2Tiles(const fs::path &inputObj,
                          const fs::path &outDir,
                          const Obj2TilesOptions &opts,
                          std::string &errorOut,
                          const fs::path &binary = fs::path(),
                          const process::IProcessRunner &runner = process::systemProcessRunner());

        /**
         * The message of the exception Obj2Tiles reported in its output (its line
         * " !> Exception: <message>", the last one), or "" when the output has none. It says why
         * the tool failed on the model, without a path of the server.
         */
        std::string reportedException(const std::string &output);

    } // namespace obj2tiles

} // namespace ddb

#endif // OBJ2TILES_RUNNER_H

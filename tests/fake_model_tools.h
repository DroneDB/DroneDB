/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef FAKE_MODEL_TOOLS_H
#define FAKE_MODEL_TOOLS_H

// The tools of a model build (bm3d, Obj2Tiles) as shell scripts that record how they were
// started, and a dataset with one model to build with them. POSIX only (the tools are sh scripts),
// but for what Obj2Tiles prints when it fails and the shell text that prints it.

#include <string>
#include <vector>

namespace testtools
{
    // The last lines of an Obj2Tiles 1.11.0 that was started with --progress and fails with an
    // exception: the reason, the end of its pipeline and the reason again as the last JSON line.
    // `message` has no character that JSON escapes.
    inline std::vector<std::string> failureLinesOfObj2Tiles(const std::string &message)
    {
        return {" !> Exception: " + message,
                "",
                " => Pipeline failed in 00:00:00.0376772",
                " => Cleaning up",
                " ?> Cleaning up ok",
                R"({"stage":"error","message":")" + message + R"("})"};
    }

    // The shell text that prints those lines and fails. `message` has no single quote.
    inline std::string failAsObj2Tiles(const std::string &message)
    {
        std::string body;
        for (const auto &line : failureLinesOfObj2Tiles(message))
            body += "printf '%s\\n' '" + line + "'\n";
        return body + "exit 1\n";
    }
}

#ifndef _WIN32

#include <fstream>
#include <iterator>

#include "bm3d_runner.h"
#include "dbops.h"
#include "fs.h"
#include "obj2tiles_runner.h"
#include "testarea.h"
#include "utils.h"

namespace testtools
{
    inline std::string readText(const fs::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }

    // An executable sh script bin/<name> in the test area
    inline fs::path writeFakeTool(TestArea &ta, const std::string &name, const std::string &body)
    {
        const fs::path path = ta.getPath("bin/" + name);
        fs::create_directories(path.parent_path());
        std::ofstream(path) << "#!/bin/sh\n" << body;
        fs::permissions(path, fs::perms::owner_all, fs::perm_options::add);
        return path;
    }


    // bm3d records its arguments in bm3dLog and writes the file named by its last one;
    // Obj2Tiles records its DOTNET_PROCESSOR_COUNT in tilesLog and its arguments in tilesArgsLog
    // and writes tileset.json in its output folder. Both take the options of a current tool
    // (--progress among them, which an old tool refuses). What they print is the shell text of the
    // constructor, run after the records and before the output is written, so a text that ends
    // with `exit 1` fails the tool. The tool paths and core variables are put back when it ends.
    struct FakeModelTools
    {
        TestArea &ta;
        fs::path bm3dLog, tilesLog, tilesArgsLog;
        EnvVarGuard bm3dPath{ddb::bm3d::kBm3dEnv}, tilesPath{"DDB_OBJ2TILES_PATH"},
            dotnet{"DOTNET_PROCESSOR_COUNT"}, cores{"DDB_OBJ2TILES_MAX_CORES"};

        explicit FakeModelTools(TestArea& area, const std::string& bm3dPrints = "", const std::string& tilesPrints = "")
            : ta(area),
              bm3dLog(ta.getPath("bm3d.log")),
              tilesLog(ta.getPath("tiles.log")),
              tilesArgsLog(ta.getPath("tiles-args.log")) {
            unsetEnv("DOTNET_PROCESSOR_COUNT");
            unsetEnv("DDB_OBJ2TILES_MAX_CORES");
            const auto bm3d = writeFakeTool(ta,
                                            ddb::bm3d::kBm3dName,
                                            "echo \"$@\" > '" + bm3dLog.string() +
                                                "'\n" + bm3dPrints +
                                                "\nfor last; do :; done\nprintf bm3d > \"$last\"\n");
            const auto tiles = writeFakeTool(ta, "Obj2Tiles",
                                             "echo \"count=$DOTNET_PROCESSOR_COUNT\" > '" + tilesLog.string() + "'\n"
                                             "echo \"$@\" > '" + tilesArgsLog.string() + "'\n" + tilesPrints +
                                             "\nprintf '{}' > \"$2/tileset.json\"\n");
            setEnv(ddb::bm3d::kBm3dEnv, bm3d.string());
            setEnv("DDB_OBJ2TILES_PATH", tiles.string());
            ddb::bm3d::findBm3dBinary(true);
            ddb::obj2tiles::findObj2TilesBinary(true);
        }

        ~FakeModelTools()
        {
            bm3dPath.restore();
            tilesPath.restore();
            ddb::bm3d::findBm3dBinary(true);
            ddb::obj2tiles::findObj2TilesBinary(true);
        }
    };

    // A dataset with one model, a single triangle (model.obj)
    struct ModelDataset
    {
        IndexFixture index;
        explicit ModelDataset(const std::string &name) : index(name, "")
        {
            const fs::path model = index.root / "model.obj";
            std::ofstream(model) << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
            ddb::addToIndex(index.db.get(), {model.string()});
        }
        std::string root() const { return index.root.string(); }
    };

} // namespace testtools

#endif

#endif // FAKE_MODEL_TOOLS_H

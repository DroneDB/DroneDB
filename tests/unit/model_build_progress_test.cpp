/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The progress of a model build through DDBBuildEx2, end to end:
//
//  - with fake tools: bm3d that fails with exit code 2, Obj2Tiles that fails with exit code 2 after its
//    progress, a cancel by the callback while bm3d or Obj2Tiles runs (the child is gone, nothing is published);
//  - with the real bm3d (1.2.0 or later) and Obj2Tiles: the fractions never go down, have the phase model and end
//    at 1, and a cancel in the tiles leaves nothing.

#ifndef _WIN32

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/types.h>
#include <unistd.h>

#include "bm3d_runner.h"
#include "debug_log.h"
#include "ddb.h"
#include "fake_model_tools.h"
#include "gtest/gtest.h"
#include "obj2tiles_runner.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace {

using namespace ddb;
namespace fs = std::filesystem;

struct Report {
    double fraction;
    std::string phase;
};

struct Recorder {
    std::vector<Report> reports;
    double cancelAbove = 2.0;  // cancel from the first "model" report with a fraction above this
    bool canceled = false;
};

int record(double fraction, const char* phase, void* userData) {
    auto* r = static_cast<Recorder*>(userData);
    r->reports.push_back({fraction, phase != nullptr ? phase : "<null>"});
    if (phase != nullptr && std::string(phase) == "model" && fraction > r->cancelAbove) {
        r->canceled = true;
        return 1;
    }
    return 0;
}

struct ModelDataset {
    TestArea area;
    fs::path root;

    explicit ModelDataset(const std::string& name, const std::string& obj) : area(name, true), root(area.getFolder("ds")) {
        char* out = nullptr;
        EXPECT_EQ(DDBInit(root.string().c_str(), &out), DDBERR_NONE) << DDBGetLastError();
        DDBFree(out);
        const fs::path file = root / "m.obj";
        std::ofstream(file) << obj;
        const std::string path = file.string();
        const char* paths[] = {path.c_str()};
        EXPECT_EQ(DDBAdd(root.string().c_str(), paths, 1, &out, false), DDBERR_NONE) << DDBGetLastError();
        DDBFree(out);
    }

    DDBErr build(Recorder& r) {
        return DDBBuildEx2(root.string().c_str(), "m.obj", nullptr, true, false, nullptr, &record, &r);
    }

    bool complete() {
        bool c = false;
        EXPECT_EQ(DDBIsBuildComplete(root.string().c_str(), "m.obj", &c), DDBERR_NONE) << DDBGetLastError();
        return c;
    }

    // The folder of the build of m.obj, wherever it is: any bm3d or 3dtiles file below the dataset's .ddb
    bool hasBuiltFile(const std::string& name) const {
        std::error_code ec;
        for (const auto& e : fs::recursive_directory_iterator(root / ".ddb", ec))
            if (e.path().filename() == name)
                return true;
        return false;
    }
};

std::string gridObj(int n) {
    std::ostringstream o;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i)
            o << "v " << i << " " << j << " " << ((i + j) % 3) * 0.25 << "\n";
    for (int j = 0; j + 1 < n; ++j)
        for (int i = 0; i + 1 < n; ++i) {
            const int a = j * n + i + 1;
            o << "f " << a << " " << a + 1 << " " << a + n + 1 << "\nf " << a << " " << a + n + 1 << " " << a + n << "\n";
        }
    return o.str();
}

bool processExists(pid_t pid) {
    if (kill(pid, 0) != 0)
        return false;
    // A zombie counts as gone
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    std::getline(stat, line);
    const auto close = line.rfind(')');
    return !(close != std::string::npos && close + 2 < line.size() && line[close + 2] == 'Z');
}

// Waits a short while for a child that was killed to be reaped
bool goneSoon(pid_t pid) {
    for (int i = 0; i < 50; ++i) {
        if (!processExists(pid))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void expectModelFractions(const std::vector<Report>& reports) {
    ASSERT_GE(reports.size(), 3u);
    EXPECT_EQ(reports.front().fraction, -1.0);
    EXPECT_EQ(reports.front().phase, "model");
    double last = -1.0;
    for (const auto& r : reports) {
        if (last >= 0.0) {
            EXPECT_GE(r.fraction, last) << "went down at " << r.phase;
        }
        last = std::max(last, r.fraction);
        EXPECT_LE(r.fraction, 1.0);
    }
}

// The real tools are found as everywhere else (DDB_BM3D_PATH, DDB_OBJ2TILES_PATH, the folder of the build); a
// missing bm3d fails the test, a missing Obj2Tiles skips it as in the other real-tool tests
#define SKIP_WITHOUT_OBJ2TILES()                              \
    do {                                                      \
        if (ddb::obj2tiles::findObj2TilesBinary(true).empty()) \
            GTEST_SKIP() << "Obj2Tiles binary not available"; \
    } while (0)

// A bm3d that fails with exit code 2 (an input it refuses) after some progress: the build fails, the message has
// its reason and no progress line, the entry has no build and the fractions went up to what bm3d reported
TEST(ModelBuildProgress, aBm3dThatExitsWithCode2FailsTheBuildWithItsReason) {
    ModelDataset ds("ModelBuildProgress-bm3d-exit2", gridObj(4));
    testtools::FakeModelTools tools(ds.area,
                                    "echo 'bm3d: progress 0.2500 reading-mesh'\n"
                                    "echo 'bm3d: progress 0.5000 building-levels'\n"
                                    "echo 'bm3d: the mesh is refused'\n"
                                    "exit 2\n");
    Recorder r;
    EXPECT_NE(ds.build(r), DDBERR_NONE);
    const std::string message = DDBGetLastError();
    EXPECT_NE(message.find("the mesh is refused"), std::string::npos) << message;
    EXPECT_EQ(message.find("bm3d: progress"), std::string::npos) << message;
    EXPECT_FALSE(ds.complete());
    EXPECT_FALSE(ds.hasBuiltFile("model.bm3d"));
    EXPECT_FALSE(ds.hasBuiltFile("tileset.json"));
    double top = 0;
    for (const auto& x : r.reports)
        top = std::max(top, x.fraction);
    EXPECT_NEAR(top, 0.5 * 0.3, 1e-9) << "bm3d share is 0.3";
    EXPECT_NE(r.reports.back().phase, "<null>") << "a failed build never reports the end";
}

// An Obj2Tiles that reports progress and refuses the model (exit 2) does not fail the build: bm3d is published,
// the 3D Tiles are not, and the fraction never goes down
TEST(ModelBuildProgress, anObj2TilesThatExitsWithCode2AfterProgressLeavesTheBm3dBuild) {
    ModelDataset ds("ModelBuildProgress-tiles-exit2", gridObj(4));
    testtools::FakeModelTools tools(ds.area, "echo 'bm3d: progress 1.0000 saving'\n",
                                    "echo '{\"stage\":\"decimation\",\"done\":1,\"total\":1,\"percent\":100.0}'\n"
                                    "echo '{\"stage\":\"splitting\",\"done\":1,\"total\":4,\"percent\":25.0}'\n"
                                    "echo ' !> Exception: the model is refused'\n"
                                    "echo '{\"stage\":\"error\",\"message\":\"the model is refused\"}'\n"
                                    "exit 2\n");
    Recorder r;
    ASSERT_EQ(ds.build(r), DDBERR_NONE) << DDBGetLastError();
    expectModelFractions(r.reports);
    EXPECT_EQ(r.reports.back().fraction, 1.0);
    EXPECT_TRUE(ds.complete());
    EXPECT_TRUE(ds.hasBuiltFile("model.bm3d"));
    EXPECT_FALSE(ds.hasBuiltFile("tileset.json"));
    // The stage spans: decimation ends at 0.3 + 0.7 * 0.04, splitting a quarter in at + 0.2 * 0.25 * 0.7
    bool sawSplitting = false;
    for (const auto& x : r.reports)
        if (x.phase == "model" && x.fraction > 0.3 + 0.7 * 0.04 + 1e-9 && x.fraction < 0.3 + 0.7 * 0.24)
            sawSplitting = true;
    EXPECT_TRUE(sawSplitting) << "no report from the splitting stage";
}

// A cancel while bm3d runs: the child is killed and has finished when the call returns, nothing is published and
// a later build is not affected
TEST(ModelBuildProgress, aCancelWhileBm3dRunsStopsItsChildAndPublishesNothing) {
    ModelDataset ds("ModelBuildProgress-cancel-bm3d", gridObj(4));
    const fs::path pidFile = ds.area.getPath("bm3d.pid");
    testtools::FakeModelTools tools(ds.area, "echo $$ > '" + pidFile.string() + "'\n"
                                             "echo 'bm3d: progress 0.5000 building-levels'\n"
                                             "exec sleep 60\n");
    Recorder r;
    r.cancelAbove = 0.0;
    EXPECT_EQ(ds.build(r), DDBERR_CANCELED);
    EXPECT_TRUE(r.canceled);
    ASSERT_TRUE(fs::exists(pidFile));
    const pid_t pid = static_cast<pid_t>(std::stol(testtools::readText(pidFile)));
    EXPECT_TRUE(goneSoon(pid)) << "bm3d is still running";
    EXPECT_FALSE(ds.complete());
    EXPECT_FALSE(ds.hasBuiltFile("model.bm3d"));
    EXPECT_FALSE(ds.hasBuiltFile("tileset.json"));
}

// A cancel while Obj2Tiles runs: its child is gone, the 3D Tiles are not published and the build is not complete
TEST(ModelBuildProgress, aCancelWhileObj2TilesRunsStopsItsChildAndPublishesNoTiles) {
    ModelDataset ds("ModelBuildProgress-cancel-tiles", gridObj(4));
    const fs::path pidFile = ds.area.getPath("tiles.pid");
    testtools::FakeModelTools tools(ds.area, "echo 'bm3d: progress 1.0000 saving'\n",
                                    "echo $$ > '" + pidFile.string() + "'\n"
                                    "echo '{\"stage\":\"decimation\",\"done\":1,\"total\":1,\"percent\":100.0}'\n"
                                    "exec sleep 60\n");
    Recorder r;
    r.cancelAbove = 0.3;  // the first report of the tiles
    EXPECT_EQ(ds.build(r), DDBERR_CANCELED);
    EXPECT_TRUE(r.canceled);
    ASSERT_TRUE(fs::exists(pidFile));
    const pid_t pid = static_cast<pid_t>(std::stol(testtools::readText(pidFile)));
    EXPECT_TRUE(goneSoon(pid)) << "Obj2Tiles is still running";
    EXPECT_FALSE(ds.complete());
    EXPECT_FALSE(ds.hasBuiltFile("tileset.json"));
    EXPECT_FALSE(ds.hasBuiltFile("model.bm3d")) << "a canceled build publishes nothing";
}

// The real bm3d and the real Obj2Tiles on a small OBJ
TEST(ModelBuildProgress, aRealBuildReportsMonotonicFractionsWithThePhaseModelAndEndsAtOne) {
    SKIP_WITHOUT_OBJ2TILES();
    ModelDataset ds("ModelBuildProgress-real", gridObj(20));
    testtools::DebugLog log;

    Recorder r;
    ASSERT_EQ(ds.build(r), DDBERR_NONE) << DDBGetLastError();
    expectModelFractions(r.reports);
    EXPECT_EQ(r.reports.back().fraction, 1.0);
    EXPECT_EQ(r.reports.back().phase, "<null>");
    EXPECT_EQ(r.reports[r.reports.size() - 2].phase, "publishing");
    bool below = false, above = false;
    for (size_t i = 1; i + 2 < r.reports.size(); ++i) {
        EXPECT_EQ(r.reports[i].phase, "model");
        EXPECT_LT(r.reports[i].fraction, 1.0);
        below = below || r.reports[i].fraction < 0.3;
        above = above || r.reports[i].fraction > 0.3;
    }
    EXPECT_TRUE(below) << "no report of bm3d";
    EXPECT_TRUE(above) << "no report of Obj2Tiles";
    EXPECT_TRUE(ds.complete());
    EXPECT_TRUE(ds.hasBuiltFile("model.bm3d"));
    EXPECT_TRUE(ds.hasBuiltFile("tileset.json"));
    EXPECT_FALSE(log.has("bm3d: progress 0.")) << "progress lines are not in the debug log";
}

// A real build canceled when the tiles start leaves nothing and no child
TEST(ModelBuildProgress, aRealBuildCanceledInTheTilesLeavesNothing) {
    SKIP_WITHOUT_OBJ2TILES();
    ModelDataset ds("ModelBuildProgress-real-cancel", gridObj(20));
    Recorder r;
    r.cancelAbove = 0.3;
    EXPECT_EQ(ds.build(r), DDBERR_CANCELED);
    EXPECT_FALSE(ds.complete());
    EXPECT_FALSE(ds.hasBuiltFile("tileset.json"));
    EXPECT_FALSE(ds.hasBuiltFile("model.bm3d"));
}

}  // namespace

#endif

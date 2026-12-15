/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// DDBClipPointCloud (new in 2.17): the points of a built point cloud inside or outside boxes, as a LAZ
// file. Which points a box holds, the fields of a point and the bytes of the file are the matter of
// ddb-tilers (its tests); this file tests what libddb adds: the entry and its build, the arguments, the
// output rules, the progress, the cancellation and the codes. The build lock of the entry is not taken, the
// output appears whole or not at all, and a file over maxBytes is DDBERR_INVALIDARGS with the reason
// "outputTooLarge".

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "build_layout.h"
#include "buildlock.h"
#include "dbops.h"
#include "ddb.h"
#include "entry_handler.h"
#include "gtest/gtest.h"
#include "json.h"
#include "las_test_writer.h"
#include "mio.h"
#include "pointcloud.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    constexpr int kSide = 20;
    constexpr int kPoints = kSide * kSide;

#define ASSERT_DDB_OK(call) ASSERT_EQ((call), DDBERR_NONE) << #call << ": " << DDBGetLastError()

    // The options of a clip of the points with x below 9.5: 10 of the 20 columns of the cloud
    json westHalf(const char *keep = "inside")
    {
        return {{"keep", keep},
                {"boxes", json::array({{{"center", {4.5, 9.5, 1.0}}, {"axes", {{10, 0, 0}, {0, 20, 0}, {0, 0, 4}}}}})}};
    }

    // What the host's progress callback saw, and whether it stops the clip at its first fraction above 0
    // (a node is read: the file is made by then), by its return or by canceling `cancel` and going on
    struct Progress
    {
        std::vector<double> fractions;
        std::vector<std::string> phases;
        bool stop = false;
        DDBCancelToken *cancel = nullptr;

        static int record(double fraction, const char *phase, void *self)
        {
            auto *progress = static_cast<Progress *>(self);
            progress->fractions.push_back(fraction);
            progress->phases.push_back(phase != nullptr ? phase : "<null>");
            if (fraction <= 0.0)
                return 0;
            if (progress->cancel != nullptr)
                DDBCancel(progress->cancel);
            return progress->stop ? 1 : 0;
        }
    };

    // A dataset with cloud.las (a grid of kSide x kSide points) built, notBuilt.las indexed and not
    // built, legacy.las with an EPT build only, and a.txt
    struct Dataset
    {
        IndexFixture index;
        std::string root;
        fs::path folder;

        explicit Dataset(const std::string &name) : index(name), root(index.root.string()), folder(index.root / "out")
        {
            writeCloud("cloud.las", 0.0);
            // Not the same bytes as cloud.las: an entry with the same content shares its build
            writeCloud("notBuilt.las", 100.0);
            writeCloud("legacy.las", 200.0);
            writeFile(index.root / "a.txt", "alpha");
            addToIndex(index.db.get(), {(index.root / "cloud.las").string(), (index.root / "notBuilt.las").string(),
                                        (index.root / "legacy.las").string(), (index.root / "a.txt").string()});
            // A build of an earlier version: an EPT folder, which is no source of a clip
            const auto legacy = getEntry(index.db.get(), "legacy.las");
            writeFile(fs::absolute(index.db->buildDirectory()) / entryHandler(legacy->type).buildKey(*legacy) /
                          LegacyEptBuildSubfolder / LegacyEptFileName,
                      "{}");
            fs::create_directories(folder);
            EXPECT_EQ(DDBBuild(root.c_str(), "cloud.las", nullptr, false, false), DDBERR_NONE) << DDBGetLastError();
        }

        ~Dataset() { DDBReleaseConnections(root.c_str(), nullptr); }

        void writeCloud(const char *name, double height) const
        {
            std::vector<testutils::LasPoint> points;
            for (int x = 0; x < kSide; ++x)
                for (int y = 0; y < kSide; ++y)
                    points.push_back({static_cast<double>(x), static_cast<double>(y), height + (x + y) % 3});
            testutils::writeLas14(index.root / name, "", points);
        }

        fs::path output(const char *name = "clip.laz") const { return folder / name; }

        DDBErr clip(const char *entry, const fs::path &out, const char *options, json &result,
                    Progress *progress = nullptr) const
        {
            char *text = nullptr;
            const DDBErr code = DDBClipPointCloud(root.c_str(), entry, out.string().c_str(), options,
                                                  progress != nullptr ? Progress::record : nullptr, progress, &text);
            result = text != nullptr ? json::parse(text) : json();
            DDBFree(text);
            return code;
        }

        DDBErr clip(const json &options, json &result, Progress *progress = nullptr) const
        {
            return clip("cloud.las", output(), options.dump().c_str(), result, progress);
        }

        // The output folder holds nothing but what the test put in it: no half file, no staging folder
        void expectFolderHolds(const std::vector<std::string> &names) const
        {
            std::vector<std::string> found;
            for (const auto &entry : fs::directory_iterator(folder))
                found.push_back(entry.path().filename().string());
            std::sort(found.begin(), found.end());
            EXPECT_EQ(found, names);
        }
    };

    std::string contentOf(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    uint64_t pointsOf(const fs::path &file)
    {
        PointCloudInfo info;
        EXPECT_TRUE(getPointCloudInfo(file.string(), info)) << file;
        return info.pointCount;
    }

    TEST(CAbiClipPointCloud, writesThePointsInsideAndOutsideTheBoxesAndReportsItsProgress)
    {
        Dataset d(TEST_NAME);
        json inside, outside;
        Progress progress;
        ASSERT_DDB_OK(d.clip("cloud.las", d.output("in.laz"), westHalf().dump().c_str(), inside, &progress));
        ASSERT_DDB_OK(d.clip("cloud.las", d.output("out.laz"), westHalf("outside").dump().c_str(), outside));

        EXPECT_EQ(inside["points"], kPoints / 2);
        EXPECT_EQ(inside["sourcePoints"], kPoints);
        EXPECT_EQ(inside["bytes"], fs::file_size(d.output("in.laz")));
        EXPECT_EQ(outside["points"], kPoints / 2);
        EXPECT_EQ(pointsOf(d.output("in.laz")), static_cast<uint64_t>(kPoints / 2));
        EXPECT_EQ(pointsOf(d.output("out.laz")), static_cast<uint64_t>(kPoints / 2));
        d.expectFolderHolds({"in.laz", "out.laz"});

        // One phase, the fractions of the points read: never down, from 0 to 1
        ASSERT_FALSE(progress.fractions.empty());
        for (const auto &phase : progress.phases)
            EXPECT_EQ(phase, "clipping");
        for (size_t i = 1; i < progress.fractions.size(); ++i)
            EXPECT_GE(progress.fractions[i], progress.fractions[i - 1]);
        EXPECT_EQ(progress.fractions.front(), 0.0);
        EXPECT_EQ(progress.fractions.back(), 1.0);
    }

    // The arguments, and what makes no clip: the code, the reason (only a file over its limit has one)
    // and the message that tells a host what to do
    TEST(CAbiClipPointCloud, refusesWhatItCannotClipAndLeavesNoFile)
    {
        struct Row
        {
            const char *what;
            const char *entry;
            const char *options;
            DDBErr code;
            const char *message;  // a part of the message of the failure
            std::string output = {};  // the output path, when it is not the default one
        };
        Dataset d(TEST_NAME);
        const std::string valid = westHalf().dump();
        json overwriteOptions = westHalf();
        overwriteOptions["overwrite"] = true;
        const std::string overwrite = overwriteOptions.dump();
        const std::vector<Row> rows = {
            {"an entry path that is NULL", nullptr, valid.c_str(), DDBERR_INVALIDARGS, "No entry path"},
            {"an entry path that is empty", "", valid.c_str(), DDBERR_INVALIDARGS, "No entry path"},
            {"an entry path that leaves the dataset", "../cloud.las", valid.c_str(), DDBERR_INVALIDARGS, ""},
            {"options that are NULL", "cloud.las", nullptr, DDBERR_INVALIDARGS, "No clip options"},
            {"options that are empty", "cloud.las", "", DDBERR_INVALIDARGS, "No clip options"},
            {"options that are not an object", "cloud.las", "[1]", DDBERR_INVALIDARGS, "JSON object"},
            {"options that are not JSON", "cloud.las", "{", DDBERR_INVALIDARGS, ""},
            {"an option that is unknown", "cloud.las", R"({"keep":"inside","colour":1})", DDBERR_INVALIDARGS,
             "unknown option colour"},
            {"threads, which the clip takes from the process", "cloud.las", R"({"keep":"inside","threads":1})",
             DDBERR_INVALIDARGS, "\"threads\" is not taken"},
            {"an overwrite that is not a boolean", "cloud.las", R"({"overwrite":"yes"})", DDBERR_INVALIDARGS,
             "overwrite"},
            {"no keep", "cloud.las", R"({"boxes":[]})", DDBERR_INVALIDARGS, ""},
            {"a box with a zero edge", "cloud.las", R"({"keep":"inside","boxes":[{"center":[0,0,0],"axes":[[1,0,0],[0,1,0],[0,0,0]]}]})",
             DDBERR_INVALIDARGS, ""},
            {"an entry that is not in the dataset", "missing.las", valid.c_str(), DDBERR_NOTFOUND, "missing.las"},
            {"an entry that is not a point cloud", "a.txt", valid.c_str(), DDBERR_INVALIDARGS, "not a point cloud"},
            {"a point cloud that is not built", "notBuilt.las", valid.c_str(), DDBERR_NOTFOUND, "not built"},
            {"a point cloud that has only an EPT build", "legacy.las", valid.c_str(), DDBERR_NOTFOUND, "not built"},
            {"boxes that hold no point", "cloud.las",
             R"({"keep":"inside","boxes":[{"center":[100,100,100],"axes":[[1,0,0],[0,1,0],[0,0,1]]}]})",
             DDBERR_INVALIDARGS, "No point of the cloud matches"},
            {"the outside of boxes that hold every point", "cloud.las",
             R"({"keep":"outside","boxes":[{"center":[10,10,1],"axes":[[100,0,0],[0,100,0],[0,0,100]]}]})",
             DDBERR_INVALIDARGS, "nothing is left to export"},
            {"an output that ends with a separator", "cloud.las", valid.c_str(), DDBERR_INVALIDARGS,
             "Not the path of a file", (d.folder / "sub").string() + "/"},
            {"an output that is a folder, with overwrite", "cloud.las", overwrite.c_str(), DDBERR_INVALIDARGS,
             "Not the path of a file", d.folder.string()},
        };
        for (const auto &row : rows)
        {
            SCOPED_TRACE(row.what);
            json result;
            const fs::path output = row.output.empty() ? d.output() : fs::path(row.output);
            EXPECT_EQ(d.clip(row.entry, output, row.options, result), row.code) << DDBGetLastError();
            EXPECT_NE(std::string(DDBGetLastError()).find(row.message), std::string::npos) << DDBGetLastError();
            EXPECT_STREQ(DDBGetLastErrorReason(), "");
            EXPECT_TRUE(result.is_null());
            d.expectFolderHolds({});
        }

        // The other arguments: the dataset, the output path and the output
        char *text = nullptr;
        const std::string output = d.output().string();
        EXPECT_EQ(DDBClipPointCloud(nullptr, "cloud.las", output.c_str(), valid.c_str(), nullptr, nullptr, &text),
                  DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBClipPointCloud(d.root.c_str(), "cloud.las", nullptr, valid.c_str(), nullptr, nullptr, &text),
                  DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBClipPointCloud(d.root.c_str(), "cloud.las", output.c_str(), valid.c_str(), nullptr, nullptr, nullptr),
                  DDBERR_INVALIDARGS);
        const std::string noFolder = (d.folder / "missing" / "clip.laz").string();
        EXPECT_EQ(DDBClipPointCloud(d.root.c_str(), "cloud.las", noFolder.c_str(), valid.c_str(), nullptr, nullptr, &text),
                  DDBERR_INVALIDARGS);
        EXPECT_EQ(text, nullptr);
        d.expectFolderHolds({});
    }

    TEST(CAbiClipPointCloud, replacesAnOutputThatExistsOnlyWithOverwrite)
    {
        Dataset d(TEST_NAME);
        writeFile(d.output(), "a file that exists");
        json result;

        EXPECT_EQ(d.clip(westHalf(), result), DDBERR_INVALIDARGS);
        EXPECT_NE(std::string(DDBGetLastError()).find("already exists"), std::string::npos) << DDBGetLastError();
        EXPECT_STREQ(DDBGetLastErrorReason(), "");
        EXPECT_EQ(contentOf(d.output()), "a file that exists");

        json replace = westHalf();
        replace["overwrite"] = false;
        EXPECT_EQ(d.clip(replace, result), DDBERR_INVALIDARGS);
        EXPECT_EQ(contentOf(d.output()), "a file that exists");

        replace["overwrite"] = true;
        ASSERT_DDB_OK(d.clip(replace, result));
        EXPECT_EQ(pointsOf(d.output()), static_cast<uint64_t>(kPoints / 2));
        d.expectFolderHolds({"clip.laz"});
    }

    // The clip only reads the COPC, which a build replaces in one step: it works while a build holds the lock
    TEST(CAbiClipPointCloud, isNotBlockedByABuildOfTheEntry)
    {
        Dataset d(TEST_NAME);
        const auto entry = getEntry(d.index.db.get(), "cloud.las");
        ASSERT_TRUE(entry.has_value());
        const fs::path outputFolder =
            fs::absolute(d.index.db->buildDirectory()) / entryHandler(entry->type).buildKey(*entry) / CopcBuildSubfolder;
        BuildLock lock(io::toUtf8(outputFolder));
        ASSERT_TRUE(BuildLock::isHeld(io::toUtf8(outputFolder)));

        json result;
        ASSERT_DDB_OK(d.clip(westHalf(), result));
        EXPECT_EQ(result["points"], kPoints / 2);
    }

    TEST(CAbiClipPointCloud, aFileOverTheLimitIsInvalidArgumentsWithItsReasonAndLeavesNoFile)
    {
        Dataset d(TEST_NAME);
        json options = westHalf();
        options["maxBytes"] = 1;
        json result;
        EXPECT_EQ(d.clip(options, result), DDBERR_INVALIDARGS);
        EXPECT_STREQ(DDBGetLastErrorReason(), "outputTooLarge");
        d.expectFolderHolds({});

        // The same clip with room for the file
        options["maxBytes"] = uint64_t{1} << 30;
        ASSERT_DDB_OK(d.clip(options, result));
        EXPECT_STREQ(DDBGetLastErrorReason(), "");
        d.expectFolderHolds({"clip.laz"});
    }

    // Stopped once it has written (the file is made before the first fraction above 0 is reported, and a box
    // that holds every point copies the node as it is read), by the progress callback or the host's token
    TEST(CAbiClipPointCloud, stopsWhenItsProgressCallbackAsksOrTheHostCancelsAndKeepsTheFileItWouldReplace)
    {
        Dataset d(TEST_NAME);
        writeFile(d.output(), "a file that exists");
        const json options = {
            {"keep", "inside"},
            {"overwrite", true},
            {"boxes", json::array({{{"center", {9.5, 9.5, 1.0}}, {"axes", {{40, 0, 0}, {0, 40, 0}, {0, 0, 10}}}}})}};
        for (const bool byToken : {false, true})
        {
            SCOPED_TRACE(byToken ? "the host cancels its token" : "the progress callback returns non-zero");
            DDBCancelToken *token = nullptr;
            Progress progress;
            if (byToken)
            {
                ASSERT_DDB_OK(DDBCreateCancelToken(&token));
                ASSERT_DDB_OK(DDBSetThreadCancelToken(token));
                progress.cancel = token;
            }
            else
                progress.stop = true;
            json result;
            EXPECT_EQ(d.clip(options, result, &progress), DDBERR_CANCELED) << DDBGetLastError();
            DDBFreeCancelToken(token);
            ASSERT_FALSE(progress.fractions.empty());
            EXPECT_GT(progress.fractions.back(), 0.0) << "stopped before the file was made: the test checks nothing";
            // The file it was to replace is as it was, and nothing else is there
            EXPECT_EQ(contentOf(d.output()), "a file that exists");
            d.expectFolderHolds({"clip.laz"});
        }
    }
}  // namespace

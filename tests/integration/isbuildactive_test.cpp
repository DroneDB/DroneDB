/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "build.h"
#include "buildlock.h"
#include "dbops.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "utils.h"

#include <chrono>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>
#include <atomic>

namespace {

using namespace ddb;

// Test suite for isBuildActive function
class IsBuildActiveTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create a unique test area for each test
        testArea = std::make_unique<TestArea>("IsBuildActiveTest-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

        // Create and initialize a test database
        dbPath = testArea->getPath("");  // Use the directory, not a file
        ddb::initIndex(dbPath.string());
        db = ddb::open(dbPath.string(), true);

        // Download real test files
        orthoPath = testArea->downloadTestAsset(
            testDataUrl("brighton/odm_orthophoto.tif"),
            "ortho.tif");

        pointCloudPath = testArea->downloadTestAsset(
            testDataUrl("brighton/point_cloud.laz"),
            "point_cloud.laz");

        // Create a non-buildable test file
        testNonBuildablePath = testArea->getPath("test_text.txt");
        std::ofstream(testNonBuildablePath) << "test content";

        // Add the files to the database index
        ddb::addToIndex(db.get(), {orthoPath.string(), pointCloudPath.string(), testNonBuildablePath.string()});
    }

    void TearDown() override {
        db.reset();
        testArea.reset();
    }

    std::unique_ptr<TestArea> testArea;
    fs::path dbPath;
    std::unique_ptr<Database> db;
    fs::path orthoPath;
    fs::path pointCloudPath;
    fs::path testNonBuildablePath;
};

TEST_F(IsBuildActiveTest, NothingToBuildIsNotActive) {
    EXPECT_FALSE(ddb::isBuildActive(db.get(), "non_existent_file.tif"));

    // An indexed file of a type that is not built
    const auto relativePath = fs::relative(testNonBuildablePath, dbPath).string();
    Entry entry;
    ASSERT_TRUE(loadEntry(db.get(), relativePath, entry));
    EXPECT_FALSE(ddb::isBuildActive(db.get(), relativePath));
}

TEST_F(IsBuildActiveTest, ActiveWhileTheLockOfTheOutputFolderIsHeld) {
    const std::vector<std::pair<fs::path, std::string>> cases = {{orthoPath, "cog"}, {pointCloudPath, "copc"}};
    for (const auto& [file, outputFolder] : cases) {
        SCOPED_TRACE(outputFolder);
        const auto relativePath = fs::relative(file, dbPath).string();
        Entry entry;
        ASSERT_TRUE(loadEntry(db.get(), relativePath, entry));
        const fs::path outputPath = db->buildDirectory() / entry.hash / outputFolder;
        fs::create_directories(outputPath.parent_path());

        EXPECT_FALSE(ddb::isBuildActive(db.get(), relativePath));
        {
            BuildLock activeBuild(outputPath.string());
            EXPECT_TRUE(ddb::isBuildActive(db.get(), relativePath));
            // The check leaves the lock of a live build alone
            EXPECT_TRUE(ddb::isBuildActive(db.get(), relativePath));
        }
        EXPECT_FALSE(ddb::isBuildActive(db.get(), relativePath));
    }
}

TEST_F(IsBuildActiveTest, RealBuildInThread) {
    // A real build in another thread is seen while it runs: the build reports its progress while it holds
    // its lock, and its first report waits until the test has looked, so the test looks at a running build
    // however fast the build is (no timing)
    Entry orthoEntry;
    fs::path relativePath = fs::relative(orthoPath, dbPath);
    EXPECT_TRUE(loadEntry(db.get(), relativePath.string(), orthoEntry));
    EXPECT_FALSE(ddb::isBuildActive(db.get(), relativePath.string()));

    fs::path buildOutputPath = db->buildDirectory();
    fs::create_directories(buildOutputPath);

    std::promise<void> running, looked;
    std::shared_future<void> lookedDone = looked.get_future().share();
    std::once_flag first;
    BuildOptions options;
    options.progress = [&](double, std::string_view) {
        std::call_once(first, [&] {
            running.set_value();
            lookedDone.wait();
        });
    };
    std::exception_ptr buildException;
    std::thread buildThread([&]() {
        try {
            ddb::build(db.get(), relativePath.string(), buildOutputPath.string(), false, options);
        } catch (...) {
            buildException = std::current_exception();
        }
        // A build that reported nothing must not leave the test waiting
        std::call_once(first, [&] { running.set_value(); });
    });

    running.get_future().wait();
    const bool isActive = ddb::isBuildActive(db.get(), relativePath.string());
    looked.set_value();
    buildThread.join();

    if (buildException)
        std::rethrow_exception(buildException);
    EXPECT_TRUE(isActive) << "isBuildActive should have detected the running build";
    // The build released its lock when it returned
    EXPECT_FALSE(ddb::isBuildActive(db.get(), relativePath.string()));
}

TEST_F(IsBuildActiveTest, StaleLockFileIsCleanedUp) {
    // Test that isBuildActive detects and cleans up stale lock files
    // (lock files left by crashed processes with dead PIDs)
    Entry orthoEntry;
    fs::path relativePath = fs::relative(orthoPath, dbPath);
    ASSERT_TRUE(loadEntry(db.get(), relativePath.string(), orthoEntry));

    // Construct the build lock file path (matches what build.cpp uses)
    std::string buildPath = db->buildDirectory().string();
    fs::path orthoOutputPath = fs::path(buildPath) / orthoEntry.hash / "cog";
    fs::create_directories(orthoOutputPath.parent_path());
    std::string lockFile = orthoOutputPath.string() + ".building";

    // Create a stale lock file with a dead PID (PID 99 should not be running)
    {
        std::ofstream f(lockFile);
        f << "PID: 99\nProcess: Simulated crashed build\n";
    }
    ASSERT_TRUE(fs::exists(lockFile));

    // isBuildActive should detect the stale lock, clean it up, and return false
    EXPECT_FALSE(ddb::isBuildActive(db.get(), relativePath.string()));

    // The stale lock file should have been removed
    EXPECT_FALSE(fs::exists(lockFile));
}

} // anonymous namespace

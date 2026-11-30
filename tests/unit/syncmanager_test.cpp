/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// SyncManager: the stamp of the last sync with each dataset of each Registry. A dataset that was
// never synced has none, and what it reports instead is the empty dataset.

#include "dbops.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "syncmanager.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    constexpr const char *Registry = "https://registry.test";
    const TagComponents Dataset{Registry, "org", "ds"};

    TEST(SyncManager, AnEmptyStampIsTheChecksumOfAnIndexWithNothingInIt)
    {
        IndexFixture f(TEST_NAME);
        const auto empty = Database::emptyStamp();
        EXPECT_EQ(empty, f.db->getStamp());
        EXPECT_EQ(empty["checksum"].get<std::string>(), f.db->getStampChecksum());
        EXPECT_TRUE(empty["entries"].empty());
        EXPECT_TRUE(empty["meta"].empty());
    }

    // The baseline of a first pull and the checksum of a first push
    TEST(SyncManager, NeverSyncedIsTheEmptyDatasetEvenWhenTheDatasetHasFiles)
    {
        IndexFixture f(TEST_NAME);
        writeFile(f.root / "a.txt", "alpha");
        addToIndex(f.db.get(), {(f.root / "a.txt").string()});
        ASSERT_NE(f.db->getStampChecksum(), Database::emptyStamp()["checksum"].get<std::string>());

        SyncManager sync(f.db.get());
        EXPECT_EQ(sync.getLastStamp(Dataset), Database::emptyStamp());
        EXPECT_EQ(sync.getPullBase(Dataset, f.db->getStamp()).stamp, Database::emptyStamp());
        EXPECT_EQ(sync.getPushBaseChecksum(Dataset), Database::emptyStamp()["checksum"].get<std::string>());
    }

    TEST(SyncManager, ReadingTheLastStampWritesNothing)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        sync.getLastStamp(Dataset);
        sync.getPullBase(Dataset, Database::emptyStamp());
        sync.getPushBaseChecksum(Dataset);
        EXPECT_FALSE(fs::exists(f.db->ddbDirectory() / SYNCFILE));
    }

    TEST(SyncManager, EveryDatasetOfEveryRegistryHasItsOwnLastStamp)
    {
        IndexFixture f(TEST_NAME);
        writeFile(f.root / "a.txt", "alpha");
        addToIndex(f.db.get(), {(f.root / "a.txt").string()});
        SyncManager sync(f.db.get());

        sync.setLastStamp(Dataset, f.db->getStamp());

        EXPECT_EQ(sync.getLastStamp(Dataset), f.db->getStamp());
        for (const auto &other : {TagComponents{Registry, "org", "other"}, TagComponents{Registry, "other", "ds"},
                                  TagComponents{"https://other.test", "org", "ds"}})
        {
            EXPECT_EQ(sync.getLastStamp(other), Database::emptyStamp()) << other.fullTag();
            EXPECT_EQ(sync.getPullBase(other, f.db->getStamp()).stamp, Database::emptyStamp()) << other.fullTag();
            EXPECT_EQ(sync.getPushBaseChecksum(other), Database::emptyStamp()["checksum"].get<std::string>());
        }

        sync.setLastStamp(Dataset, json{{"checksum", "x"}});
        EXPECT_EQ(sync.getLastStamp(Dataset)["checksum"], "x");
    }

    // A stamp keyed by the Registry alone, as older versions wrote it
    TEST(SyncManager, AStampOfTheRegistryAloneIsABaselineOnlyForItsOwnChecksum)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        const json older{{"checksum", "older"}, {"entries", json::array()}, {"meta", json::array()}};
        writeFile(f.db->ddbDirectory() / SYNCFILE, json{{Registry, older}}.dump());

        const auto same = sync.getPullBase(Dataset, json{{"checksum", "older"}});
        EXPECT_EQ(same.stamp, older);
        EXPECT_FALSE(same.unprovenSyncIgnored);

        for (const json &remote : {json{{"checksum", "newer"}}, json::object()})
        {
            const auto base = sync.getPullBase(Dataset, remote);
            EXPECT_EQ(base.stamp, Database::emptyStamp());
            EXPECT_TRUE(base.unprovenSyncIgnored);
        }

        EXPECT_EQ(sync.getPushBaseChecksum(Dataset), "older");
        EXPECT_EQ(sync.getLastStamp(Dataset), Database::emptyStamp());

        // The stamp of the dataset itself comes first, and the older one is not touched
        sync.setLastStamp(Dataset, json{{"checksum", "own"}});
        EXPECT_EQ(sync.getPullBase(Dataset, json{{"checksum", "older"}}).stamp["checksum"], "own");
        EXPECT_EQ(sync.getPushBaseChecksum(Dataset), "own");
        EXPECT_EQ(sync.getPushBaseChecksum({Registry, "org", "other"}), "older");
    }

    // No checksum on either side proves nothing
    TEST(SyncManager, AStampOfTheRegistryAloneWithoutAChecksumIsNoBaseline)
    {
        IndexFixture f(TEST_NAME);
        writeFile(f.db->ddbDirectory() / SYNCFILE, json{{Registry, json::object()}}.dump());
        EXPECT_TRUE(SyncManager(f.db.get()).getPullBase(Dataset, json::object()).unprovenSyncIgnored);
    }

    TEST(SyncManager, ARegistryAndADatasetAreRequired)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        for (const auto &target : {TagComponents{"", "org", "ds"}, TagComponents{Registry, "", ""}})
        {
            EXPECT_THROW(sync.getLastStamp(target), InvalidArgsException);
            EXPECT_THROW(sync.getPullBase(target, json::object()), InvalidArgsException);
            EXPECT_THROW(sync.getPushBaseChecksum(target), InvalidArgsException);
            EXPECT_THROW(sync.setLastStamp(target, json::object()), InvalidArgsException);
        }
    }
}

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

    json stampOf(const std::string &checksum)
    {
        return {{"checksum", checksum}, {"entries", json::array()}, {"meta", json::array()}};
    }

    // A baseline with no entry and no metadata: no file is taken as deleted on the Registry
    void expectEmpty(const PullBase &base)
    {
        EXPECT_EQ(base.stamp["entries"], json::array()) << base.stamp.dump();
        EXPECT_EQ(base.stamp["meta"], json::array()) << base.stamp.dump();
    }

    TEST(SyncManager, AnEmptyStampIsTheChecksumOfAnIndexWithNothingInIt)
    {
        IndexFixture f(TEST_NAME);
        const auto empty = Database::emptyStamp();
        EXPECT_EQ(empty, f.db->getStamp());
        EXPECT_EQ(empty["checksum"].get<std::string>(), f.db->getStampChecksum());
        EXPECT_EQ(Database::stampChecksum(empty), f.db->getStampChecksum());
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
        f.db->getMetaManager()->add("notes", "\"x\"", "", f.root.string());
        EXPECT_EQ(Database::stampChecksum(f.db->getStamp()), f.db->getStampChecksum());

        SyncManager sync(f.db.get());
        EXPECT_EQ(sync.getLastStamp(Dataset), Database::emptyStamp());
        EXPECT_EQ(sync.getPushBase(Dataset, Dataset)["checksum"], Database::emptyStamp()["checksum"]);
    }

    // The index has a.txt, b.txt and a key; the Registry has the same a.txt, another b.txt and r.txt
    TEST(SyncManager, TheBaselineOfAFirstPullIsWhatTheIndexAndTheRegistryHaveInCommon)
    {
        IndexFixture f(TEST_NAME);
        writeFile(f.root / "a.txt", "alpha");
        writeFile(f.root / "b.txt", "bravo");
        addToIndex(f.db.get(), {(f.root / "a.txt").string(), (f.root / "b.txt").string()});
        f.db->getMetaManager()->set("mine", "1");
        const auto local = f.db->getStamp();
        const auto hashA = getEntry(f.db.get(), "a.txt")->hash;

        const json remote{{"checksum", "remote"},
                          {"entries", json::array({json::object({{"a.txt", hashA}}), json::object({{"b.txt", "other"}}),
                                                   json::object({{"r.txt", "r"}})})},
                          {"meta", json::array({local["meta"][0], "theirs"})}};

        const auto base = SyncManager(f.db.get()).getPullBase(Dataset, Dataset, remote);

        EXPECT_FALSE(base.unprovenSyncIgnored);
        EXPECT_EQ(base.stamp["entries"], json::array({json::object({{"a.txt", hashA}})}));
        EXPECT_EQ(base.stamp["meta"], json::array({local["meta"][0]}));

        expectEmpty(SyncManager(f.db.get()).getPullBase(Dataset, Dataset, Database::emptyStamp()));
    }

    TEST(SyncManager, ReadingTheLastStampWritesNothing)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        sync.getLastStamp(Dataset);
        sync.getPullBase(Dataset, Dataset, Database::emptyStamp());
        sync.getPushBase(Dataset, Dataset);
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
            expectEmpty(sync.getPullBase(other, other, stampOf("remote")));
            EXPECT_EQ(sync.getPushBase(other, other)["checksum"], Database::emptyStamp()["checksum"]);
        }

        sync.setLastStamp(Dataset, json{{"checksum", "x"}});
        EXPECT_EQ(sync.getLastStamp(Dataset)["checksum"], "x");
    }

    // A stamp keyed by the Registry alone, as older versions wrote it
    TEST(SyncManager, AStampOfTheRegistryAloneIsABaselineOnlyForItsOwnChecksum)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        const auto older = stampOf("older");
        writeFile(f.db->ddbDirectory() / SYNCFILE, json{{Registry, older}}.dump());

        const auto same = sync.getPullBase(Dataset, Dataset, json{{"checksum", "older"}});
        EXPECT_EQ(same.stamp, older);
        EXPECT_FALSE(same.unprovenSyncIgnored);

        for (const auto &remote : {stampOf("newer"), stampOf("")})
        {
            const auto base = sync.getPullBase(Dataset, Dataset, remote);
            expectEmpty(base);
            EXPECT_TRUE(base.unprovenSyncIgnored);
        }

        EXPECT_EQ(sync.getPushBase(Dataset, Dataset)["checksum"], "older");
        EXPECT_EQ(sync.getLastStamp(Dataset), Database::emptyStamp());

        // The stamp of the dataset itself comes first, and the older one is not touched
        sync.setLastStamp(Dataset, json{{"checksum", "own"}});
        EXPECT_EQ(sync.getPullBase(Dataset, Dataset, json{{"checksum", "older"}}).stamp["checksum"], "own");
        EXPECT_EQ(sync.getPushBase(Dataset, Dataset)["checksum"], "own");
        const TagComponents other{Registry, "org", "other"};
        EXPECT_EQ(sync.getPushBase(other, other)["checksum"], "older");
    }

    // Older versions recorded a sync with another Registry (--remote) for the Registry of the tag
    TEST(SyncManager, AStampOfTheRegistryOfTheTagMayBeOfASyncWithAnotherRegistry)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        const TagComponents tag{"https://elsewhere.test", "org", "ds"};
        const auto syncFile = f.db->ddbDirectory() / SYNCFILE;
        const auto older = stampOf("older");
        writeFile(syncFile, json{{tag.registryUrl, older}}.dump());

        const auto same = sync.getPullBase(Dataset, tag, stampOf("older"));
        EXPECT_EQ(same.stamp, older);
        EXPECT_FALSE(same.unprovenSyncIgnored);
        EXPECT_TRUE(sync.getPullBase(Dataset, tag, stampOf("newer")).unprovenSyncIgnored);
        EXPECT_EQ(sync.getPushBase(Dataset, tag)["checksum"], "older");

        // A Registry that is neither the one of the tag nor the one contacted has no say
        EXPECT_FALSE(sync.getPullBase(Dataset, Dataset, stampOf("newer")).unprovenSyncIgnored);
        EXPECT_EQ(sync.getPushBase(Dataset, Dataset)["checksum"], Database::emptyStamp()["checksum"]);

        // Recorded for both: either may prove itself to a pull, a push sends the one of the tag
        writeFile(syncFile, json{{tag.registryUrl, older}, {Registry, stampOf("contacted")}}.dump());
        for (const char *checksum : {"older", "contacted"})
            EXPECT_EQ(sync.getPullBase(Dataset, tag, stampOf(checksum)).stamp["checksum"], checksum);
        EXPECT_TRUE(sync.getPullBase(Dataset, tag, stampOf("newer")).unprovenSyncIgnored);
        EXPECT_EQ(sync.getPushBase(Dataset, tag)["checksum"], "older");
    }

    // No checksum on either side proves nothing
    TEST(SyncManager, AStampOfTheRegistryAloneWithoutAChecksumIsNoBaseline)
    {
        IndexFixture f(TEST_NAME);
        writeFile(f.db->ddbDirectory() / SYNCFILE, json{{Registry, json::object()}}.dump());
        EXPECT_TRUE(SyncManager(f.db.get()).getPullBase(Dataset, Dataset, stampOf("")).unprovenSyncIgnored);
    }

    TEST(SyncManager, ARegistryAndADatasetAreRequired)
    {
        IndexFixture f(TEST_NAME);
        SyncManager sync(f.db.get());
        for (const auto &target : {TagComponents{"", "org", "ds"}, TagComponents{Registry, "", ""}})
        {
            EXPECT_THROW(sync.getLastStamp(target), InvalidArgsException);
            EXPECT_THROW(sync.getPullBase(target, Dataset, Database::emptyStamp()), InvalidArgsException);
            EXPECT_THROW(sync.getPushBase(target, Dataset), InvalidArgsException);
            EXPECT_THROW(sync.setLastStamp(target, json::object()), InvalidArgsException);
        }
    }
    // The id the Registry gives its dataset: a dataset deleted and created again at the address has
    // another one, and what the last sync deleted there says nothing about it
    TEST(SyncManager, TheIdOfADatasetIsAMemberOfItsStamp)
    {
        EXPECT_EQ(datasetIdOf(stampOf("a")), "");
        EXPECT_EQ(datasetIdOf(withDatasetId(stampOf("a"), "id-1")), "id-1");
        EXPECT_EQ(datasetIdOf(json{{"datasetId", 7}}), ""); // not an id
        EXPECT_EQ(datasetIdOf(withDatasetId(withDatasetId(stampOf("a"), "id-1"), "")), "");
        EXPECT_EQ(withDatasetId(stampOf("a"), "id-1")["checksum"], "a");
    }

    struct DatasetIds : testing::Test
    {
        IndexFixture f{TEST_NAME};
        std::string hashA;

        DatasetIds()
        {
            writeFile(f.root / "a.txt", "alpha");
            addToIndex(f.db.get(), {(f.root / "a.txt").string()});
            hashA = getEntry(f.db.get(), "a.txt")->hash;
        }

        // The last sync, with the dataset of `id` ("" for a stamp that has none): it has a.txt
        void synced(const std::string &id) { SyncManager(f.db.get()).setLastStamp(Dataset, withDatasetId(f.db->getStamp(), id)); }

        // The Registry now: empty (the dataset was created again) and with the id `id`
        json registry(const std::string &id) const { return withDatasetId(stampOf("recreated"), id); }
    };

    TEST_F(DatasetIds, AnotherDatasetAtTheAddressIsAFirstPull)
    {
        synced("id-1");

        const auto base = SyncManager(f.db.get()).getPullBase(Dataset, Dataset, registry("id-2"));

        EXPECT_TRUE(base.datasetChanged);
        EXPECT_FALSE(base.unprovenSyncIgnored);
        expectEmpty(base); // a.txt is not in common with the empty dataset: nothing is taken as deleted
        EXPECT_EQ(base.stamp, commonStamp(f.db->getStamp(), registry("id-2")));
    }

    TEST_F(DatasetIds, TheSameDatasetKeepsItsLastSync)
    {
        synced("id-1");

        const auto base = SyncManager(f.db.get()).getPullBase(Dataset, Dataset, registry("id-1"));

        EXPECT_FALSE(base.datasetChanged);
        EXPECT_EQ(datasetIdOf(base.stamp), "id-1");
        EXPECT_EQ(base.stamp["entries"], f.db->getStamp()["entries"]); // a.txt: deleted on the Registry
    }

    // A Registry that sends no id, or a last sync that has none, is v2.13.3
    TEST_F(DatasetIds, WithoutAnIdOnOneSideTheLastSyncIsTheBaseline)
    {
        for (const auto &[recorded, current] : {std::pair<std::string, std::string>{"id-1", ""}, {"", "id-2"}, {"", ""}})
        {
            SCOPED_TRACE(recorded + "/" + current);
            synced(recorded);
            const auto base = SyncManager(f.db.get()).getPullBase(Dataset, Dataset, registry(current));
            EXPECT_FALSE(base.datasetChanged);
            EXPECT_EQ(base.stamp["entries"], f.db->getStamp()["entries"]);
        }
    }

    // A stamp of an older version is a proof of a checksum, not of a dataset
    TEST_F(DatasetIds, AnOlderStampHasNoId)
    {
        writeFile(f.db->ddbDirectory() / SYNCFILE, json{{Registry, withDatasetId(stampOf("same"), "")}}.dump());
        const auto base = SyncManager(f.db.get()).getPullBase(Dataset, Dataset, registry("id-2"));
        EXPECT_TRUE(base.unprovenSyncIgnored);
        EXPECT_FALSE(base.datasetChanged);
    }
}

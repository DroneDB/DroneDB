/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// A folder that holds a dataset of its own (a .ddb) is an entry of type DroneDB. When the parent
// indexed the files of that folder, the parent has rows below it, and every operation that works
// on a folder (listing, removal, rescan, move, the repair of folder rows) works on that entry as it
// does on a directory.

#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "dbops.h"
#include "ddb.h"
#include "entry_types.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "index_sql.h"
#include "json.h"
#include "metamanager.h"
#include "test.h"
#include "utils.h"

namespace
{
    using namespace ddb;
    using Paths = std::vector<std::string>;

    // A dataset that holds a nested dataset `test` (a.txt, sub/b.txt) and a folder `other`; the parent
    // added everything, so it has the rows of the nested files too.
    class NestedDataset : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            fixture = std::make_unique<IndexFixture>(TEST_NAME);
            root = fixture->root;
            db = fixture->db.get();

            writeFile(root / "top.txt", "top");
            writeFile(root / "other" / "o.txt", "o");
            writeFile(root / "test" / "a.txt", "a");
            writeFile(root / "test" / "sub" / "b.txt", "b");

            initIndex((root / "test").string());
            const auto nested = ddb::open((root / "test").string(), false);
            addToIndex(nested.get(), {(root / "test").string()});

            addToIndex(db, {root.string()});
        }

        Paths allPaths()
        {
            Paths result;
            const auto q = db->query("SELECT path FROM entries ORDER BY path");
            while (q->fetch())
                result.push_back(q->getText(0));
            return result;
        }

        Paths listed(const EntryQuery &query)
        {
            Paths result;
            for (const auto &e : listEntries(db, query))
                result.push_back(e.path);
            return result;
        }

        int metaRowsUnder(const std::string &folder)
        {
            const auto q = db->query("SELECT COUNT(*) FROM entries_meta WHERE path = ? OR path LIKE ?");
            q->bind(1, folder);
            q->bind(2, folder + "/%");
            q->fetch();
            return q->getInt(0);
        }

        std::unique_ptr<IndexFixture> fixture;
        std::filesystem::path root;
        Database *db = nullptr;
    };

    TEST_F(NestedDataset, theParentHoldsTheFilesOfTheNestedDatasetBelowItsEntry)
    {
        EXPECT_EQ(allPaths(), (Paths{"other", "other/o.txt", "test", "test/a.txt", "test/sub", "test/sub/b.txt", "top.txt"}));
        EXPECT_EQ(getEntry(db, "test")->type, EntryType::DroneDB);
    }

    TEST_F(NestedDataset, listEntriesExpandsANestedDatasetAsItExpandsAFolder)
    {
        EntryQuery children;
        children.folder = "test";
        children.recursive = false;
        children.withDetails = false;
        EXPECT_EQ(listed(children), (Paths{"test/a.txt", "test/sub"}));

        EntryQuery all;
        all.folder = "test";
        all.withDetails = false;
        EXPECT_EQ(listed(all), (Paths{"test/a.txt", "test/sub", "test/sub/b.txt"}));

        // As the same query of a folder that is not a dataset
        EntryQuery other;
        other.folder = "other";
        other.withDetails = false;
        EXPECT_EQ(listed(other), (Paths{"other/o.txt"}));
    }

    TEST_F(NestedDataset, theFiltersOfListEntriesWorkInANestedDataset)
    {
        EntryQuery types;
        types.folder = "test";
        types.withDetails = false;
        types.types = {EntryType::Directory};
        EXPECT_EQ(listed(types), (Paths{"test/sub"}));

        EntryQuery name;
        name.folder = "test";
        name.withDetails = false;
        name.namePattern = "B.*";
        EXPECT_EQ(listed(name), (Paths{"test/sub/b.txt"}));
        name.recursive = false;
        EXPECT_EQ(listed(name), Paths{});

        // The nested dataset itself is an entry of the root
        EntryQuery datasets;
        datasets.withDetails = false;
        datasets.types = {EntryType::DroneDB};
        EXPECT_EQ(listed(datasets), (Paths{"test"}));
    }

    TEST_F(NestedDataset, aDatasetNestedInANestedOneIsAFolderOfItsEntries)
    {
        writeFile(root / "test" / "inner" / "i.txt", "i");
        initIndex((root / "test" / "inner").string());
        addToIndex(db, {(root / "test").string()});
        ASSERT_EQ(getEntry(db, "test/inner")->type, EntryType::DroneDB);

        EntryQuery inner;
        inner.folder = "test/inner";
        inner.withDetails = false;
        EXPECT_EQ(listed(inner), (Paths{"test/inner/i.txt"}));

        moveEntry(db, "test/inner", "inner");
        EXPECT_TRUE(getEntry(db, "inner/i.txt"));
        EXPECT_FALSE(getEntry(db, "test/inner/i.txt"));

        moveEntry(db, "inner", "test/inner");
        removeFromIndex(db, {(root / "test").string()});
        EXPECT_EQ(allPaths(), (Paths{"other", "other/o.txt", "top.txt"}));
    }

    TEST_F(NestedDataset, listIndexListsTheFilesOfANestedDatasetNotItsEntry)
    {
        std::ostringstream out;
        listIndex(db, {(root / "test").string()}, out, OutputFormat::Text, true, 0);
        EXPECT_EQ(out.str(), "test/a.txt\ntest/sub\ntest/sub/b.txt\n");

        // The root, not expanded, shows the nested dataset as one entry
        std::ostringstream flat;
        listIndex(db, {root.string()}, flat, OutputFormat::Text, false, 0);
        EXPECT_EQ(flat.str(), "other\ntest\ntop.txt\n");
    }

    TEST_F(NestedDataset, theListOfTheCApiExpandsANestedDatasetToo)
    {
        char *output = nullptr;
        ASSERT_EQ(DDBListEntries(root.string().c_str(), "test", true, "", "", false, &output), DDBERR_NONE) << DDBGetLastError();
        Paths found;
        for (const auto &e : json::parse(output))
            found.push_back(e.at("path"));
        DDBFree(output);
        EXPECT_EQ(found, (Paths{"test/a.txt", "test/sub", "test/sub/b.txt"}));
    }

    TEST_F(NestedDataset, removingANestedDatasetRemovesTheEntriesBelowItAndTheirMetadata)
    {
        MetaManager meta(db);
        meta.add("annotations", R"({"a":1})", "test/a.txt", root.string());
        meta.add("annotations", R"({"a":2})", "test/sub/b.txt", root.string());
        meta.add("annotations", R"({"a":3})", "other/o.txt", root.string());
        ASSERT_EQ(metaRowsUnder("test"), 2);

        removeFromIndex(db, {(root / "test").string()});

        EXPECT_EQ(allPaths(), (Paths{"other", "other/o.txt", "top.txt"}));
        EXPECT_EQ(metaRowsUnder("test"), 0);
        EXPECT_EQ(metaRowsUnder("other"), 1) << "the metadata of other entries stays";
    }

    TEST_F(NestedDataset, aRescanOfANestedDatasetIncludesTheEntriesBelowIt)
    {
        std::set<std::string> rescanned;
        rescanIndex(db, RescanScope{{}, {}, {"test"}}, true, [&](const Entry &e, bool success, const std::string &)
                    {
                        EXPECT_TRUE(success) << e.path;
                        rescanned.insert(e.path);
                        return true; });

        EXPECT_EQ(rescanned, (std::set<std::string>{"test", "test/a.txt", "test/sub/b.txt"}));

        // Narrowed to a path below it, only that path
        rescanned.clear();
        rescanIndex(db, RescanScope{{}, {}, {"test/sub"}}, true, [&](const Entry &e, bool, const std::string &)
                    {
                        rescanned.insert(e.path);
                        return true; });
        EXPECT_EQ(rescanned, (std::set<std::string>{"test/sub/b.txt"}));
    }

    TEST_F(NestedDataset, movingANestedDatasetMovesTheEntriesBelowItAndTheirMetadata)
    {
        MetaManager meta(db);
        meta.add("annotations", R"({"a":1})", "test/a.txt", root.string());
        const auto idOf = [&](const std::string &path)
        {
            const auto q = db->query("SELECT id FROM entries_meta WHERE path = ?");
            q->bind(1, path);
            return q->fetch() ? q->getText(0) : std::string("<none>");
        };
        const std::string id = idOf("test/a.txt");
        ASSERT_NE(id, "<none>");

        moveEntry(db, "test", "moved");

        EXPECT_EQ(allPaths(), (Paths{"moved", "moved/a.txt", "moved/sub", "moved/sub/b.txt", "other", "other/o.txt", "top.txt"}));
        EXPECT_EQ(getEntry(db, "moved")->type, EntryType::DroneDB);
        EXPECT_EQ(idOf("moved/a.txt"), id);
        EXPECT_EQ(idOf("test/a.txt"), "<none>");
    }

    TEST_F(NestedDataset, aFolderMovesWhenTheParentHoldsTheFilesOfANestedDataset)
    {
        // The nested dataset entry was not a folder for the repair of the folder rows, which then
        // made a second row of the same path
        ASSERT_NO_THROW(moveEntry(db, "other", "other2"));
        EXPECT_EQ(allPaths(), (Paths{"other2", "other2/o.txt", "test", "test/a.txt", "test/sub", "test/sub/b.txt", "top.txt"}));

        // And a file into the nested dataset, which is a folder to put it in
        ASSERT_NO_THROW(moveEntry(db, "top.txt", "test/top.txt"));
        EXPECT_TRUE(getEntry(db, "test/top.txt"));
    }

    TEST_F(NestedDataset, aFileCannotReplaceANestedDatasetNorTheOtherWayRound)
    {
        EXPECT_THROW(moveEntry(db, "top.txt", "test"), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "test", "top.txt"), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "test", "other"), InvalidArgsException);
        EXPECT_EQ(allPaths().size(), 7u);
    }

    TEST(FolderTypes, theDirectoryAndTheNestedDatasetAreTheFolders)
    {
        std::set<EntryType> folders;
        for (int value = 0; value <= 16; value++)
            if (isFolderType(static_cast<EntryType>(value)))
                folders.insert(static_cast<EntryType>(value));
        EXPECT_EQ(folders, (std::set<EntryType>{EntryType::Directory, EntryType::DroneDB}));

        // The SQL asks the same list
        EXPECT_EQ(folderTypeCondition("e.type", true), "e.type IN (1, 7)");
        EXPECT_EQ(folderTypeCondition("type", false), "type NOT IN (1, 7)");
    }
}

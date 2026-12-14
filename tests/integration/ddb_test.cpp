/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <algorithm>
#include <sstream>

#include "gtest/gtest.h"
#include "dbops.h"
#include "exceptions.h"
#include "metamanager.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "utils.h"
#include "constants.h"

namespace
{

    using namespace ddb;

    TEST(getIndexPathList, includeDirs)
    {

        TestArea ta(TEST_NAME);

        auto dataPath = ta.getFolder("data");
        createTestTree(dataPath);

        auto pathList = ddb::getIndexPathList(dataPath, {(dataPath / "folderA" / "test.txt").string()}, true);
        EXPECT_EQ(pathList.size(), 2);
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath / "folderA" / "test.txt") != pathList.end());
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath / "folderA") != pathList.end());

        pathList = ddb::getIndexPathList(ta.getFolder(), {(dataPath / "folderA" / "test.txt").string(), (dataPath / "folderA" / "folderB" / "test.txt").string()}, true);

        EXPECT_EQ(pathList.size(), 5);
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath / "folderA" / "test.txt") != pathList.end());
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath / "folderA" / "folderB" / "test.txt") != pathList.end());
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath / "folderA") != pathList.end());
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath) != pathList.end());
        EXPECT_TRUE(std::find(pathList.begin(), pathList.end(), dataPath / "folderA" / "folderB") != pathList.end());

        EXPECT_THROW(
            pathList = ddb::getIndexPathList("otherRoot", {
                                                              (dataPath / "folderA" / "test.txt").string(),
                                                          },
                                             true),
            FSException);

        pathList = ddb::getIndexPathList(dataPath, {(dataPath / "folderA" / "test.txt").string()}, false);
        EXPECT_EQ(pathList, std::vector<fs::path>{dataPath / "folderA" / "test.txt"});
    }

    // An open index with the 24 entries of the ddb-remove-test dataset (the files are not on the
    // disk), in the folder `folder` of the test area
    struct RemoveTestIndex
    {
        fs::path root;
        std::unique_ptr<Database> db;

        explicit RemoveTestIndex(const std::string &testArea, const std::string &folder = "test")
        {
            TestArea ta(testArea);
            const auto sqlite = ta.downloadTestAsset(testDataUrl("ddb-remove-test/.ddb/dbase.sqlite"), DDB_DATABASE_FILE);
            root = ta.getFolder(folder);
            create_directory(root / ".ddb");
            fs::copy(sqlite.string(), root / ".ddb", fs::copy_options::overwrite_existing);
            db = ddb::open(root.string(), false);
        }

        // The methods take paths relative to the root, an empty one is the root
        std::string absolute(const fs::path &path) const { return (path.empty() ? root : root / path).string(); }

        void remove(const fs::path &path) { removeFromIndex(db.get(), {absolute(path)}); }

        // The text listing: one entry path per line
        std::string list(const fs::path &path, bool recursive = false, int maxDepth = 0)
        {
            std::ostringstream out;
            listIndex(db.get(), {absolute(path)}, out, OutputFormat::Text, recursive, maxDepth);
            return out.str();
        }

        std::vector<std::string> paths()
        {
            std::istringstream lines(list("*", true));
            std::vector<std::string> result;
            for (std::string line; std::getline(lines, line);)
                result.push_back(line);
            return result;
        }
    };

    int countRows(Database *db, const std::string &table, const std::string &path)
    {
        auto q = db->query("SELECT COUNT(*) FROM " + table + " WHERE path = ?");
        q->bind(1, path);
        q->fetch();
        return q->getInt(0);
    }

    TEST(deleteFromIndex, removesTheEntriesThePathNames)
    {
        struct Case
        {
            const char *name;
            fs::path path;
            std::vector<std::string> removed;
        };
        const std::vector<Case> cases = {
            // Lookups are case-sensitive: the index stores "pics.JPG". The folder "pics" stays.
            {"file", "pics.JPG", {"pics.JPG"}},
            {"file in a folder", "pics/IMG_20160826_181309.jpg", {"pics/IMG_20160826_181309.jpg"}},
            {"folder", "pics",
             {"pics", "pics/IMG_20160826_181302.jpg", "pics/IMG_20160826_181305.jpg",
              "pics/IMG_20160826_181309.jpg", "pics/IMG_20160826_181314.jpg",
              "pics/IMG_20160826_181317.jpg", "pics/pics2", "pics/pics2/IMG_20160826_181305.jpg",
              "pics/pics2/IMG_20160826_181309.jpg"}},
            {"folder in a folder", "pics/pics2",
             {"pics/pics2", "pics/pics2/IMG_20160826_181305.jpg", "pics/pics2/IMG_20160826_181309.jpg"}},
            {"wildcard", "1JI*", {"1JI_0064.JPG", "1JI_0065.JPG"}},
            {"wildcard in a folder", "pics/IMG*",
             {"pics/IMG_20160826_181302.jpg", "pics/IMG_20160826_181305.jpg", "pics/IMG_20160826_181309.jpg",
              "pics/IMG_20160826_181314.jpg", "pics/IMG_20160826_181317.jpg"}},
            {"dot in the path", "./1JI_0065.JPG", {"1JI_0065.JPG"}},
            {"dot dot in the path", "pics/../1JI_0065.JPG", {"1JI_0065.JPG"}},
        };

        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.name);
            RemoveTestIndex index(TEST_NAME, c.name);

            std::vector<std::string> expected = index.paths();
            EXPECT_EQ(expected.size(), 24u);
            for (const auto &path : c.removed)
                EXPECT_EQ(std::erase(expected, path), 1u) << path << " was not indexed";

            index.remove(c.path);

            EXPECT_EQ(index.paths(), expected);
        }
    }

    TEST(deleteFromIndex, deletesAssociatedMetadata)
    {
        RemoveTestIndex index(TEST_NAME);
        MetaManager manager(index.db.get());

        const std::string file = "1JI_0065.JPG";
        const std::vector<std::string> photos = {"pics/IMG_20160826_181302.jpg", "pics/IMG_20160826_181305.jpg",
                                                 "pics/IMG_20160826_181309.jpg"};
        manager.add("annotations", R"({"test": "value1"})", file, index.root.string());
        manager.add("annotations", R"({"test": "value2"})", file, index.root.string());
        for (const auto &photo : photos)
            manager.add("annotations", R"({"note": "photo"})", photo, index.root.string());
        EXPECT_EQ(countRows(index.db.get(), "entries_meta", file), 2);

        // A file: all its rows, and those of no other entry
        index.remove(file);
        EXPECT_EQ(countRows(index.db.get(), "entries", file), 0);
        EXPECT_EQ(countRows(index.db.get(), "entries_meta", file), 0);
        for (const auto &photo : photos)
            EXPECT_EQ(countRows(index.db.get(), "entries_meta", photo), 1) << photo;

        // A folder: those of the entries below it
        index.remove("pics");
        for (const auto &photo : photos)
            EXPECT_EQ(countRows(index.db.get(), "entries_meta", photo), 0) << photo;
    }

    TEST(deleteFromIndex, deletesBuildFolders)
    {
        RemoveTestIndex index(TEST_NAME);
        const auto buildDir = index.db->buildDirectory();

        // A build folder with some content for every entry the condition selects
        const auto makeBuildFolders = [&](const std::string &condition)
        {
            std::vector<fs::path> folders;
            auto q = index.db->query("SELECT DISTINCT hash FROM entries WHERE hash != '' AND " + condition);
            while (q->fetch())
            {
                folders.push_back(buildDir / q->getText(0));
                fs::create_directories(folders.back());
                fileWriteAllText(folders.back() / "thumb.jpg", "fake thumbnail content");
                fileWriteAllText(folders.back() / "preview.webp", "fake preview content");
            }
            return folders;
        };
        const auto ofFile = makeBuildFolders("path = '1JI_0065.JPG'");
        const auto ofFolder = makeBuildFolders("path LIKE 'pics/%'");
        ASSERT_EQ(ofFile.size(), 1u);
        ASSERT_GT(ofFolder.size(), 1u);

        // pics.JPG is a copy of the file, and pics2 has copies of those of pics: a build goes with the
        // last entry that has its content
        index.remove("1JI_0065.JPG");
        EXPECT_TRUE(fs::exists(ofFile[0]));
        index.remove("pics.JPG");
        EXPECT_FALSE(fs::exists(ofFile[0]));

        index.remove("pics");
        for (const auto &folder : ofFolder)
            EXPECT_TRUE(fs::exists(folder)) << folder;
        // The folders are deleted in parallel
        index.remove("pics2");
        for (const auto &folder : ofFolder)
            EXPECT_FALSE(fs::exists(folder)) << folder;
    }

    TEST(listIndex, listsWhatThePathSelects)
    {
        const std::string picsFiles = "pics/IMG_20160826_181302.jpg\npics/IMG_20160826_181305.jpg\n"
                                      "pics/IMG_20160826_181309.jpg\npics/IMG_20160826_181314.jpg\n"
                                      "pics/IMG_20160826_181317.jpg\n";
        const std::string picsPics2Files =
            "pics/pics2/IMG_20160826_181305.jpg\npics/pics2/IMG_20160826_181309.jpg\n";
        const std::string pics2Files = "pics2/IMG_20160826_181305.jpg\npics2/IMG_20160826_181309.jpg\n";
        const std::string belowPics2Pics =
            "pics2/pics/IMG_20160826_181302.jpg\npics2/pics/IMG_20160826_181305.jpg\n"
            "pics2/pics/IMG_20160826_181309.jpg\npics2/pics/IMG_20160826_181314.jpg\n"
            "pics2/pics/IMG_20160826_181317.jpg\npics2/pics/pics2\n"
            "pics2/pics/pics2/IMG_20160826_181305.jpg\npics2/pics/pics2/IMG_20160826_181309.jpg\n";

        struct Case
        {
            const char *name;
            fs::path path;
            bool recursive;
            int maxDepth;
            std::string expected;
        };
        const std::vector<Case> cases = {
            {"file", "1JI_0065.JPG", false, 0, "1JI_0065.JPG\n"},
            {"file in a folder", "pics/IMG_20160826_181314.jpg", false, 0, "pics/IMG_20160826_181314.jpg\n"},
            {"path with . and ..", "pics2/../pics/./IMG_20160826_181314.jpg", false, 0,
             "pics/IMG_20160826_181314.jpg\n"},
            {"root", ".", false, 0, "1JI_0064.JPG\n1JI_0065.JPG\npics\npics.JPG\npics2\n"},
            {"folder", "pics", false, 0, picsFiles + "pics/pics2\n"},
            {"folder in a folder", "pics/pics2", false, 0, picsPics2Files},
            {"wildcard", "*", false, 0,
             "1JI_0064.JPG\n1JI_0065.JPG\npics\npics.JPG\n" + picsFiles + "pics/pics2\npics2\n" + pics2Files +
                 "pics2/pics\n"},
            {"root, recursive", "", true, 0,
             "1JI_0064.JPG\n1JI_0065.JPG\npics\npics.JPG\n" + picsFiles + "pics/pics2\n" + picsPics2Files +
                 "pics2\n" + pics2Files + "pics2/pics\n" + belowPics2Pics},
            {"folder, recursive", "pics", true, 0, picsFiles + "pics/pics2\n" + picsPics2Files},
            {"folder, 2 levels", "pics", true, 2, picsFiles + "pics/pics2\n"},
            {"wildcard, recursive", "pics*", true, 0,
             "pics\npics.JPG\n" + picsFiles + "pics/pics2\n" + picsPics2Files + "pics2\n" + pics2Files +
                 "pics2/pics\n" + belowPics2Pics},
            {"wildcard, 2 levels", "pics*", true, 2,
             "pics\npics.JPG\n" + picsFiles + "pics/pics2\npics2\n" + pics2Files + "pics2/pics\n"},
        };

        RemoveTestIndex index(TEST_NAME);
        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.name);
            EXPECT_EQ(index.list(c.path, c.recursive, c.maxDepth), c.expected);
        }
    }

    // An index that is opened from a folder below its root lists the same paths
    TEST(listIndex, indexOpenedFromASubfolder)
    {
        const RemoveTestIndex index(TEST_NAME);
        const auto db = ddb::open((index.root / "pics").string(), true);

        std::ostringstream out;
        listIndex(db.get(), {(index.root / "pics" / "pics2").string()}, out, OutputFormat::Text);

        EXPECT_EQ(out.str(), "pics/pics2/IMG_20160826_181305.jpg\npics/pics2/IMG_20160826_181309.jpg\n");
    }

    TEST(moveEntry, renamesTheEntryAndEverythingBelowIt)
    {
        struct Case
        {
            const char *name;
            std::string source, dest;
        };
        const std::vector<Case> cases = {
            {"file into a folder", "pics.JPG", "pics2/pics/asd.jpg"},
            {"folder", "pics2", "pics3"},
            {"folder up to the root", "pics2/pics", "pics3"},
        };

        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.name);
            RemoveTestIndex index(TEST_NAME, c.name);

            size_t moved = 0;
            std::vector<std::string> expected = index.paths();
            for (auto &path : expected)
                if (path == c.source || path.starts_with(c.source + "/"))
                {
                    path = c.dest + path.substr(c.source.size());
                    moved++;
                }
            std::sort(expected.begin(), expected.end());
            EXPECT_GT(moved, 0u);

            moveEntry(index.db.get(), c.source, c.dest);

            EXPECT_EQ(index.paths(), expected);
        }
    }

    TEST(moveEntry, refusesInvalidMoves)
    {
        struct Case
        {
            const char *name;
            std::string source, dest;
        };
        const std::vector<Case> cases = {
            {"folder on a folder", "pics2/pics", "pics2"},
            {"folder on a file", "pics2", "pics.JPG"},
            {"file on a folder", "pics/IMG_20160826_181314.jpg", "pics2/pics"},
            {"source ends with a separator", "pics2/pics/", "pics3"},
            {"dest ends with a separator", "pics2/pics", "pics3/"},
            {"source with ..", "../pics2/pics", "pics3"},
            {"dest with ..", "pics2/pics", "pics2/.."},
        };

        RemoveTestIndex index(TEST_NAME);
        const auto before = index.paths();
        for (const auto &c : cases)
        {
            SCOPED_TRACE(c.name);
            EXPECT_THROW(moveEntry(index.db.get(), c.source, c.dest), InvalidArgsException);
            EXPECT_EQ(index.paths(), before);
        }
    }

}

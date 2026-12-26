/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Moving files and folders of a dataset: moveEntry (the index) and moveIndexedPath (the disk and
// the index, what `ddb mv` does), and what syncIndex does with a file renamed outside ddb.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "build_layout.h"
#include "cad.h"
#include "databasepool.h"
#include "dataset_move.h"
#include "dbops.h"
#include "ddb.h"
#include "entry_handler.h"
#include "entry_types.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "metamanager.h"
#include "raster_helper.h"
#include "real_raster_helper.h"
#include "status.h"
#include "test.h"
#include "utils.h"

namespace
{
    using namespace ddb;
    using Paths = std::vector<std::string>;
    namespace fs = std::filesystem;

    std::string readText(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }

    // A dataset with a file, a folder with a file, and a folder with a subfolder, all indexed
    class MoveDataset : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            fixture = std::make_unique<IndexFixture>(TEST_NAME);
            root = fixture->root;
            db = fixture->db.get();

            writeFile(root / "a.txt", "alpha");
            writeFile(root / "d" / "x.txt", "x");
            writeFile(root / "dir" / "one.txt", "one");
            writeFile(root / "dir" / "sub" / "two.txt", "two");
            addToIndex(db, {root.string()});
        }

        std::string path(const std::string &relative) const { return (root / relative).string(); }

        Paths indexPaths()
        {
            Paths result;
            const auto q = db->query("SELECT path FROM entries ORDER BY path");
            while (q->fetch())
                result.push_back(q->getText(0));
            return result;
        }

        // The files and folders on the disk, relative to the root, without .ddb
        Paths diskPaths()
        {
            Paths result;
            for (const auto &entry : fs::recursive_directory_iterator(root))
            {
                const auto relative = entry.path().lexically_relative(root).generic_string();
                if (relative.rfind(".ddb", 0) != 0)
                    result.push_back(relative);
            }
            std::sort(result.begin(), result.end());
            return result;
        }

        std::string metaIdAt(const std::string &entryPath)
        {
            const auto q = db->query("SELECT id FROM entries_meta WHERE path = ?");
            q->bind(1, entryPath);
            return q->fetch() ? q->getText(0) : std::string("<none>");
        }

        std::string addMeta(const std::string &entryPath)
        {
            MetaManager(db).add("annotations", R"({"a":1})", entryPath, root.string());
            return metaIdAt(entryPath);
        }

        // Expects the move to be refused with nothing changed, on the disk and in the index
        void expectRefused(const std::string &source, const std::string &dest, const std::string &why)
        {
            const auto indexBefore = indexPaths();
            const auto diskBefore = diskPaths();
            EXPECT_THROW(moveIndexedPath(db, source, dest), AppException) << why;
            EXPECT_EQ(indexPaths(), indexBefore) << why;
            EXPECT_EQ(diskPaths(), diskBefore) << why;
        }

        std::unique_ptr<IndexFixture> fixture;
        fs::path root;
        Database *db = nullptr;
    };

    // ------------------------------------------------------------------ the move of the disk and the index

    TEST_F(MoveDataset, aFileMovesOnTheDiskAndInTheIndexWithItsMetadata)
    {
        const auto id = addMeta("a.txt");
        ASSERT_NE(id, "<none>");

        const auto moved = moveIndexedPath(db, path("a.txt"), path("b.txt"));

        ASSERT_EQ(moved.size(), 1u);
        EXPECT_EQ(moved[0].from, "a.txt");
        EXPECT_EQ(moved[0].to, "b.txt");
        EXPECT_FALSE(fs::exists(root / "a.txt"));
        EXPECT_EQ(readText(root / "b.txt"), "alpha");
        EXPECT_FALSE(getEntry(db, "a.txt"));
        ASSERT_TRUE(getEntry(db, "b.txt"));
        EXPECT_EQ(metaIdAt("b.txt"), id);
        EXPECT_EQ(metaIdAt("a.txt"), "<none>");
    }

    TEST_F(MoveDataset, aFolderMovesWithItsEntriesItsMetadataAndTheFilesThatAreNotIndexed)
    {
        const auto id = addMeta("dir/sub/two.txt");
        writeFile(root / "dir" / "sub" / "untracked.txt", "not indexed");

        const auto moved = moveIndexedPath(db, path("dir"), path("renamed"));

        // One entry for each moved row: the folders as well
        Paths from, to;
        for (const auto &entry : moved)
        {
            from.push_back(entry.from);
            to.push_back(entry.to);
        }
        EXPECT_EQ(from, (Paths{"dir", "dir/one.txt", "dir/sub", "dir/sub/two.txt"}));
        EXPECT_EQ(to, (Paths{"renamed", "renamed/one.txt", "renamed/sub", "renamed/sub/two.txt"}));

        EXPECT_EQ(indexPaths(), (Paths{"a.txt", "d", "d/x.txt", "renamed", "renamed/one.txt", "renamed/sub", "renamed/sub/two.txt"}));
        EXPECT_EQ(diskPaths(), (Paths{"a.txt", "d", "d/x.txt", "renamed", "renamed/one.txt", "renamed/sub", "renamed/sub/two.txt",
                                      "renamed/sub/untracked.txt"}));
        EXPECT_EQ(metaIdAt("renamed/sub/two.txt"), id);
    }

    TEST_F(MoveDataset, anExistingFolderTakesTheSourceIn)
    {
        moveIndexedPath(db, path("a.txt"), path("d"));
        EXPECT_TRUE(getEntry(db, "d/a.txt"));
        EXPECT_FALSE(getEntry(db, "a.txt"));
        EXPECT_TRUE(fs::exists(root / "d" / "a.txt"));

        // A folder into a folder, and the dataset root as the destination
        moveIndexedPath(db, path("dir/sub"), path("d"));
        EXPECT_TRUE(getEntry(db, "d/sub/two.txt"));
        moveIndexedPath(db, path("d/x.txt"), root.string());
        EXPECT_TRUE(getEntry(db, "x.txt"));
        EXPECT_TRUE(fs::exists(root / "x.txt"));
    }

    TEST_F(MoveDataset, aRelativePathIsRelativeToTheWorkingDirectory)
    {
        struct Cwd
        {
            fs::path previous = fs::current_path();
            ~Cwd() { fs::current_path(previous); }
        } restore;
        fs::current_path(root / "dir");

        moveIndexedPath(db, "one.txt", "../d/uno.txt");

        EXPECT_TRUE(getEntry(db, "d/uno.txt"));
        EXPECT_TRUE(fs::exists(root / "d" / "uno.txt"));
    }

    TEST_F(MoveDataset, theFoldersOfTheDestinationAreMadeInTheIndexToo)
    {
        moveIndexedPath(db, path("a.txt"), path("x/y/z/a.txt"));

        EXPECT_EQ(indexPaths(), (Paths{"d", "d/x.txt", "dir", "dir/one.txt", "dir/sub", "dir/sub/two.txt", "x", "x/y", "x/y/z", "x/y/z/a.txt"}));
        EXPECT_EQ(getEntry(db, "x/y")->type, EntryType::Directory);
    }

    TEST_F(MoveDataset, aSymbolicLinkMovesItselfNotItsTarget)
    {
#ifdef _WIN32
        GTEST_SKIP() << "symbolic links need a privilege on Windows";
#else
        std::error_code ec;
        fs::create_symlink(root / "a.txt", root / "link.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        insertEntry(db, "link.txt", "h", EntryType::Generic);

        moveIndexedPath(db, path("link.txt"), path("moved-link.txt"));

        EXPECT_TRUE(fs::is_symlink(root / "moved-link.txt"));
        EXPECT_TRUE(fs::exists(root / "a.txt")) << "the file it points to stays";
        EXPECT_TRUE(getEntry(db, "moved-link.txt"));
        EXPECT_TRUE(getEntry(db, "a.txt"));
#endif
    }

    TEST_F(MoveDataset, aNestedDatasetMovesWithItsOwnIndex)
    {
        writeFile(root / "test" / "n.txt", "n");
        initIndex((root / "test").string());
        {
            const auto nested = ddb::open((root / "test").string(), false);
            addToIndex(nested.get(), {(root / "test").string()});
        }
        addToIndex(db, {root.string()});
        ASSERT_EQ(getEntry(db, "test")->type, EntryType::DroneDB);
        // Closed here, but its connection is idle in the pool with the file open
        ddb::open((root / "test").string(), false);
        const auto idleBefore = DatabasePool::instance().stats().idle;
        ASSERT_GT(idleBefore, 0u);

        moveIndexedPath(db, path("test"), path("moved"));

        EXPECT_LT(DatabasePool::instance().stats().idle, idleBefore) << "no connection holds the files of a moved dataset";

        EXPECT_TRUE(fs::exists(root / "moved" / ".ddb" / "dbase.sqlite"));
        EXPECT_FALSE(fs::exists(root / "test"));
        EXPECT_EQ(getEntry(db, "moved")->type, EntryType::DroneDB);
        EXPECT_TRUE(getEntry(db, "moved/n.txt"));
        EXPECT_FALSE(getEntry(db, "test/n.txt"));
    }

    TEST_F(MoveDataset, aDatasetNestedInANestedOneMovesWithIt)
    {
        writeFile(root / "test" / "n.txt", "n");
        writeFile(root / "test" / "inner" / "i.txt", "i");
        for (const std::string folder : {"test/inner", "test"})
        {
            initIndex(path(folder));
            const auto nested = ddb::open(path(folder), false);
            addToIndex(nested.get(), {path(folder)});
        }
        addToIndex(db, {root.string()});
        ASSERT_EQ(getEntry(db, "test/inner")->type, EntryType::DroneDB);

        moveIndexedPath(db, path("test"), path("d"));

        EXPECT_EQ(getEntry(db, "d/test")->type, EntryType::DroneDB);
        EXPECT_EQ(getEntry(db, "d/test/inner")->type, EntryType::DroneDB);
        EXPECT_TRUE(getEntry(db, "d/test/inner/i.txt"));
        {
            // Closed before the next move: an open file keeps its folder from being renamed on Windows
            const auto inner = ddb::open(path("d/test/inner"), false);
            EXPECT_TRUE(getEntry(inner.get(), "i.txt")) << "its own index is as it was";
        }

        // The inner dataset alone, out of the other one
        moveIndexedPath(db, path("d/test/inner"), path("inner"));
        EXPECT_EQ(getEntry(db, "inner")->type, EntryType::DroneDB);
        EXPECT_TRUE(getEntry(db, "inner/i.txt"));
        EXPECT_TRUE(getEntry(db, "d/test/n.txt"));
    }

    // A path that ends with a separator names a folder: a file is not renamed to that name
    TEST_F(MoveDataset, aFileIsNotMovedToAFolderThatDoesNotExist)
    {
        expectRefused(path("a.txt"), path("nowhere") + "/", "a folder that does not exist");
        moveIndexedPath(db, path("a.txt"), path("d") + "/");
        EXPECT_TRUE(getEntry(db, "d/a.txt"));
        // A folder may be written with one
        moveIndexedPath(db, path("d") + "/", path("e") + "/");
        EXPECT_TRUE(getEntry(db, "e/a.txt"));
    }

    // ------------------------------------------------------------------ links and spellings

#ifndef _WIN32 // symbolic links need a privilege on Windows
    TEST_F(MoveDataset, aSymbolicLinkToAFolderIsThatFolderAndLeadsNeitherOutOfTheDatasetNorIntoItsDdbFolder)
    {
        const auto outside = fixture->ta.getFolder("outside");
        fs::create_directory_symlink(outside, root / "out");
        fs::create_directory_symlink(root / ".ddb", root / "meta");
        fs::create_directory_symlink(root / "d", root / "inside");
        fs::create_directory_symlink(root / "nowhere", root / "dangling");

        for (const std::string link : {"out", "out/", "out/b.txt", "meta", "meta/b.txt", "dangling"})
        {
            EXPECT_THROW(moveIndexedPath(db, path("a.txt"), path(link)), AppException) << link;
            EXPECT_TRUE(fs::exists(root / "a.txt")) << link;
            EXPECT_TRUE(getEntry(db, "a.txt")) << link;
        }
        EXPECT_TRUE(fs::is_empty(outside));
        EXPECT_FALSE(fs::exists(root / ".ddb" / "a.txt"));

        // Inside the dataset: the entry is at the folder, not at the link
        moveIndexedPath(db, path("a.txt"), path("inside"));
        EXPECT_TRUE(getEntry(db, "d/a.txt"));
        EXPECT_FALSE(getEntry(db, "inside/a.txt"));
        EXPECT_FALSE(getEntry(db, "inside"));

        // The dataset itself, by a link to it
        fs::create_directory_symlink(root, fixture->ta.getPath("linked"));
        moveIndexedPath(db, path("d/a.txt"), fixture->ta.getPath("linked").string());
        EXPECT_TRUE(getEntry(db, "a.txt"));
    }

    TEST_F(MoveDataset, aLinkThatLeadsNowhereButToItselfIsAnErrorOfTheMove)
    {
        fs::create_symlink(root / "loop", root / "loop");
        expectRefused(path("a.txt"), path("loop/a.txt"), "a folder that cannot be resolved");
    }

    // A rename to the same name in other letters is told from a second name of the file: this
    // file system has both names, so neither is a spelling of the other
    TEST_F(MoveDataset, anotherNameOfTheSourceIsADestinationThatExists)
    {
        fs::create_hard_link(root / "a.txt", root / "hard.txt");
        fs::create_symlink(root / "a.txt", root / "soft.txt");
        expectRefused(path("a.txt"), path("hard.txt"), "a hard link to the source");
        expectRefused(path("a.txt"), path("soft.txt"), "a symbolic link to the source");

        // Also when their names only differ in the case
        std::error_code ec;
        fs::create_hard_link(root / "a.txt", root / "A.TXT", ec);
        if (!ec)
        {
            fs::create_symlink(root / "a.txt", root / "A.txt");
            fs::create_directory_symlink(root / "dir", root / "Dir");
            expectRefused(path("a.txt"), path("A.TXT"), "a hard link with the name in other letters");
            expectRefused(path("a.txt"), path("A.txt"), "a symbolic link with the name in other letters");
            expectRefused(path("dir"), path("Dir"), "a folder, and a link to it with the name in other letters");
        }
    }
#endif

    TEST_F(MoveDataset, theCaseOfANameCanChange)
    {
        moveIndexedPath(db, path("a.txt"), path("A.TXT"));
        moveIndexedPath(db, path("dir"), path("DIR"));

        EXPECT_EQ(indexPaths(), (Paths{"A.TXT", "DIR", "DIR/one.txt", "DIR/sub", "DIR/sub/two.txt", "d", "d/x.txt"}));
        EXPECT_EQ(diskPaths(), indexPaths()) << "the disk has the letters of the index";
    }

    TEST_F(MoveDataset, aRenameReplacesNothing)
    {
        writeFile(root / "other.txt", "other");
        fs::create_directories(root / "empty");

        EXPECT_TRUE(renameNoReplace(root / "a.txt", root / "other.txt"));
        EXPECT_EQ(readText(root / "other.txt"), "other");
        EXPECT_EQ(readText(root / "a.txt"), "alpha");
        // rename() replaces an empty folder
        EXPECT_TRUE(renameNoReplace(root / "dir", root / "empty"));
        EXPECT_TRUE(fs::exists(root / "dir" / "one.txt"));
        EXPECT_TRUE(renameNoReplace(root / "missing.txt", root / "new.txt"));

        EXPECT_FALSE(renameNoReplace(root / "a.txt", root / "new.txt"));
        EXPECT_EQ(readText(root / "new.txt"), "alpha");
    }

    // ------------------------------------------------------------------ what it refuses

    TEST_F(MoveDataset, refusesWhatCannotBeMovedAndChangesNothing)
    {
        writeFile(root / "free.txt", "on the disk only");
        writeFile(root / "d" / "a.txt", "a file of the folder that is not indexed");
        fs::create_directories(root / "d" / "dir");

        expectRefused(path("a.txt"), path("dir/one.txt"), "a destination file that is indexed");
        expectRefused(path("a.txt"), path("free.txt"), "a destination file that is on the disk only");
        expectRefused(path("a.txt"), path("d"), "an existing folder that has a file of that name");
        expectRefused(path("dir"), path("d"), "an existing folder that has a folder of that name");
        expectRefused(path("free.txt"), path("new/deep/free.txt"), "a source that is not indexed");
        expectRefused(path("missing.txt"), path("new/deep/missing.txt"), "a source that does not exist");
        expectRefused(path("a.txt"), path("a.txt"), "the same path");
        expectRefused(path("dir"), path("dir"), "the same folder");
        expectRefused(path("dir/one.txt"), path("dir"), "the folder it is in");
        expectRefused("", path("b.txt"), "no source");
        expectRefused(path("a.txt"), "", "no destination");
        expectRefused(root.string(), path("elsewhere"), "the dataset itself");
        expectRefused(path("dir"), path("dir/sub/dir"), "a destination inside the source");
        expectRefused(path("a.txt"), path("d/x.txt/y.txt"), "a destination below a file that is indexed");
        expectRefused(path("a.txt"), path("free.txt/y.txt"), "a destination below a file that is on the disk only");
        expectRefused(path("a.txt"), (root.parent_path() / "outside.txt").string(), "a destination outside the dataset");
        expectRefused(path("a.txt"), path("../outside.txt"), "a destination outside the dataset, with ..");
        expectRefused((root.parent_path() / "outside.txt").string(), path("o.txt"), "a source outside the dataset");
        expectRefused(path("a.txt"), path(".ddb/a.txt"), "a destination in .ddb");
        expectRefused(path("a.txt"), path("new/.ddb/a.txt"), "a destination in a .ddb below a folder");
        expectRefused(path(".ddb/dbase.sqlite"), path("db.sqlite"), "a source in .ddb");

        EXPECT_FALSE(fs::exists(root / "new")) << "no folder is left from the refused moves";
    }

    TEST_F(MoveDataset, theFilesGoBackAndTheFoldersItMadeGoWhenTheIndexCannotBeUpdated)
    {
        // An index that refuses to change a path
        db->query("CREATE TRIGGER no_moves BEFORE UPDATE OF path ON entries "
                  "BEGIN SELECT RAISE(ABORT, 'the index cannot be written'); END")->execute();

        const auto indexBefore = indexPaths();
        const auto diskBefore = diskPaths();

        EXPECT_THROW(moveIndexedPath(db, path("a.txt"), path("x/y/a.txt")), AppException);
        EXPECT_THROW(moveIndexedPath(db, path("dir"), path("p/q/dir")), AppException);

        EXPECT_EQ(indexPaths(), indexBefore);
        EXPECT_EQ(diskPaths(), diskBefore);
        EXPECT_EQ(readText(root / "a.txt"), "alpha");
        EXPECT_FALSE(fs::exists(root / "x"));
        EXPECT_FALSE(fs::exists(root / "p"));
    }

    // ------------------------------------------------------------------ moveEntry, the index only

    TEST_F(MoveDataset, moveEntryRefusesAnEmptyPathADestinationInsideTheSourceAndOneBelowAFile)
    {
        EXPECT_THROW(moveEntry(db, "", "b.txt"), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "a.txt", ""), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "dir", "dir/sub/dir"), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "a.txt", "a.txt/b"), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "a.txt", "d/x.txt/y"), InvalidArgsException);
        EXPECT_THROW(moveEntry(db, "dir", "a.txt/dir"), InvalidArgsException);

        // A folder whose name only starts with the name of the source is not inside it
        EXPECT_NO_THROW(moveEntry(db, "dir", "dir2"));
        EXPECT_TRUE(getEntry(db, "dir2/sub/two.txt"));
    }

    TEST_F(MoveDataset, moveEntryMakesTheRowsOfTheFoldersAboveTheMovedFile)
    {
        moveEntry(db, "a.txt", "x/y/a.txt");
        EXPECT_EQ(getEntry(db, "x")->type, EntryType::Directory);
        EXPECT_EQ(getEntry(db, "x")->depth, 0);
        EXPECT_EQ(getEntry(db, "x/y")->type, EntryType::Directory);
        EXPECT_EQ(getEntry(db, "x/y")->depth, 1);
        EXPECT_EQ(getEntry(db, "x/y/a.txt")->depth, 2);

        // A folder moved to a new place makes the folders above it
        moveEntry(db, "dir", "m/n/dir");
        EXPECT_TRUE(getEntry(db, "m"));
        EXPECT_TRUE(getEntry(db, "m/n"));
        EXPECT_TRUE(getEntry(db, "m/n/dir/sub/two.txt"));
    }

    TEST_F(MoveDataset, theMoveOfAFileLooksAtTheFoldersAboveItOnly)
    {
        // Rows that contradict each other, in a part of the index the move has nothing to do with: a file
        // with an entry below it, whose folder row cannot be made
        insertEntry(db, "broken", "h1", EntryType::Generic);
        insertEntry(db, "broken/x.txt", "h2", EntryType::Generic);
        insertEntry(db, "orphan/y.txt", "h3", EntryType::Generic);

        moveEntry(db, "a.txt", "x/y/a.txt");

        EXPECT_TRUE(getEntry(db, "x/y/a.txt"));
        EXPECT_TRUE(getEntry(db, "x/y"));
        EXPECT_TRUE(getEntry(db, "x"));
        EXPECT_FALSE(getEntry(db, "orphan")) << "the rest of the index is not repaired";
    }

    TEST_F(MoveDataset, moveEntryStillReplacesAnExistingDestinationFile)
    {
        const auto id = addMeta("a.txt");
        addMeta("d/x.txt");

        moveEntry(db, "a.txt", "d/x.txt");

        EXPECT_FALSE(getEntry(db, "a.txt"));
        EXPECT_EQ(getEntry(db, "d/x.txt")->hash, calculateHash(root / "a.txt"));
        EXPECT_EQ(metaIdAt("d/x.txt"), id) << "the metadata of the replaced entry went with it";
    }

    TEST_F(MoveDataset, thePathsOfCApiMoveFollowTheSameRules)
    {
        EXPECT_EQ(DDBMoveEntry(root.string().c_str(), "dir", "dir/sub/inner"), DDBERR_INVALIDARGS);
        ASSERT_EQ(DDBMoveEntry(root.string().c_str(), "a.txt", "x/a.txt"), DDBERR_NONE) << DDBGetLastError();
        EXPECT_TRUE(getEntry(db, "x"));
    }

    // ------------------------------------------------------------------ the .prj of a drawing

    // A DXF with one point at UTM coordinates of zone 32N: with or without the .prj that says so
    const std::string kDrawing = "0\nSECTION\n2\nHEADER\n0\nENDSEC\n0\nSECTION\n2\nENTITIES\n0\nPOINT\n8\n0\n10\n500000.0\n20\n"
                                 "5000000.0\n30\n0.0\n0\nENDSEC\n0\nEOF\n";

    std::string crsSourceOf(Database *db, const std::string &path)
    {
        const auto entry = getEntry(db, path);
        return entry ? entry->properties["vector"]["crs"]["source"].get<std::string>() : "<not indexed>";
    }

    TEST_F(MoveDataset, aMovedPrjGivesItsDrawingsTheProjectionAtTheNewPathAndTakesItFromTheOldOne)
    {
        writeFile(root / "a" / "d.dxf", kDrawing);
        writeFile(root / "a" / "d.prj", cad::prjContent("EPSG:32632"));
        writeFile(root / "b" / "d.dxf", kDrawing);
        addToIndex(db, {path("a"), path("b")});
        ASSERT_EQ(crsSourceOf(db, "a/d.dxf"), "prj");
        ASSERT_EQ(crsSourceOf(db, "b/d.dxf"), "none");

        moveIndexedPath(db, path("a/d.prj"), path("b"));

        EXPECT_EQ(crsSourceOf(db, "a/d.dxf"), "none") << "the drawing lost its .prj";
        EXPECT_EQ(crsSourceOf(db, "b/d.dxf"), "prj") << "the drawing next to the moved .prj has it";
    }

    // The drawings are parsed again, and their content is not read: the index must not take the time of
    // one that was edited and not added, or the edit shows nowhere and the next pull writes over it
    TEST_F(MoveDataset, aMovedPrjLeavesTheEditsOfItsDrawingsModified)
    {
        writeFile(root / "a" / "d.dxf", kDrawing);
        writeFile(root / "a" / "d.prj", cad::prjContent("EPSG:32632"));
        writeFile(root / "b" / "d.dxf", kDrawing);
        addToIndex(db, {path("a"), path("b")});
        for (const std::string folder : {"a", "b"})
        {
            writeFile(root / folder / "d.dxf", "999\nan edit\n" + kDrawing);
            io::Path drawing(root / folder / "d.dxf");
            drawing.setModifiedTimePrecise(drawing.getModifiedTimePrecise() + 10.25);
        }

        moveIndexedPath(db, path("a/d.prj"), path("b"));

        ASSERT_EQ(crsSourceOf(db, "a/d.dxf"), "none") << "the drawing was not parsed again";
        ASSERT_EQ(crsSourceOf(db, "b/d.dxf"), "prj") << "the drawing was not parsed again";
        std::set<std::string> modified;
        statusIndex(db, [&modified](const FileStatus status, const std::string &file)
                    { if (status == FileStatus::Modified) modified.insert(file); });
        EXPECT_EQ(modified, (std::set<std::string>{"a/d.dxf", "b/d.dxf"}));
    }

    TEST_F(MoveDataset, aDrawingAndItsPrjThatMoveInAFolderKeepWhatIsBuilt)
    {
        writeFile(root / "cad" / "d.dxf", kDrawing);
        writeFile(root / "cad" / "d.prj", cad::prjContent("EPSG:32632"));
        addToIndex(db, {path("cad")});
        ASSERT_EQ(crsSourceOf(db, "cad/d.dxf"), "prj");
        const auto entry = getEntry(db, "cad/d.dxf");
        const auto &handler = entryHandler(entry->type);
        const fs::path build = db->buildDirectory() / handler.buildKey(*entry);
        for (const auto &folder : handler.artifactFolders(true))
            writeFile(build / folder / "built.bin", "built");

        moveIndexedPath(db, path("cad"), path("d"));

        EXPECT_EQ(crsSourceOf(db, "d/cad/d.dxf"), "prj");
        EXPECT_EQ(getEntry(db, "d/cad/d.dxf")->mtime, entry->mtime);
        for (const auto &folder : handler.artifactFolders(true))
            EXPECT_TRUE(fs::exists(build / folder / "built.bin")) << folder;
    }

    TEST_F(MoveDataset, aMoveThatIsInTheIndexIsNotAFailureWhenWhatFollowsFails)
    {
        writeFile(root / "a" / "d.dxf", kDrawing);
        writeFile(root / "a" / "d.prj", cad::prjContent("EPSG:32632"));
        addToIndex(db, {path("a")});
        // The refresh reads the drawing next to the .prj, and cannot (its point is a line); the move does
        // not read it
        db->query("DROP TRIGGER ggu_entries_point_geom")->execute();
        db->query("UPDATE entries SET point_geom = GeomFromText('LINESTRING(0 0, 1 1)', 4326) WHERE path = 'a/d.dxf'")->execute();
        ASSERT_ANY_THROW(getEntry(db, "a/d.dxf"));
        // And the pending marker of the moved file cannot be put where it goes: a folder has its name
        const auto entry = getEntry(db, "a/d.prj");
        const auto &handler = entryHandler(entry->type);
        const auto key = handler.buildKey(*entry);
        writeFile(pendingMarkerPath(db->buildDirectory(), key, "a/d.prj"), "0\n");
        fs::create_directories(pendingMarkerPath(db->buildDirectory(), key, "d/d.prj"));

        EXPECT_NO_THROW(moveIndexedPath(db, path("a/d.prj"), path("d")));

        EXPECT_TRUE(getEntry(db, "d/d.prj"));
        EXPECT_FALSE(getEntry(db, "a/d.prj"));
        EXPECT_TRUE(fs::exists(root / "d" / "d.prj"));
        EXPECT_FALSE(fs::exists(root / "a" / "d.prj")) << "the file is not moved back from under the index";
    }

    // Nothing a parse reads changed, so nothing is parsed: the entries stay as they are even where the
    // files cannot be read any more (no DWG converter, a helper that runs out of time). The files here
    // are such ones: a parse would leave them with a warning and no layers
    TEST_F(MoveDataset, aMovedVectorFileWithoutSidecarsKeepsItsEntryAndIsNotRead)
    {
        const EnvVarGuard noConverter("DDB_DWG2DXF_PATH", path("missing/dwg2dxf"));
        testutils::ProbeCountingHelper helper;
        const raster::ScopedRasterHelper installed(helper);
        const std::string properties = R"({"vector":{"layers":[{"name":"walls"}]}})";
        for (const std::string extension : {"dxf", "dwg", "shp", "gml"})
        {
            const std::string name = "plan." + extension;
            writeFile(root / name, "AC1024 not a drawing " + extension);
            insertEntry(db, name, "hash-" + extension, EntryType::Vector);
            const auto update = db->query("UPDATE entries SET properties = ?, "
                                          "point_geom = GeomFromText('POINT Z (9 45 0)', 4326), "
                                          "polygon_geom = GeomFromText('POLYGON Z ((9 45 0, 10 45 0, 10 46 0, 9 45 0))', 4326) "
                                          "WHERE path = ?");
            update->bind(1, properties);
            update->bind(2, name);
            update->execute();
            const auto before = getEntry(db, name);
            ASSERT_TRUE(before);
            ASSERT_FALSE(before->polygon_geom.empty());

            // To another folder, to another name, to another case of its extension
            std::string upper = extension;
            for (char &c : upper)
                c = static_cast<char>(c - 'a' + 'A');
            std::string from = name;
            for (const std::string &to : {"x/" + name, "x/renamed." + extension, "x/renamed." + upper})
            {
                SCOPED_TRACE(from + " -> " + to);
                moveIndexedPath(db, path(from), path(to));
                const auto after = getEntry(db, to);
                ASSERT_TRUE(after);
                EXPECT_EQ(after->type, EntryType::Vector);
                EXPECT_EQ(after->properties, before->properties);
                EXPECT_EQ(after->point_geom.toWkt(), before->point_geom.toWkt());
                EXPECT_EQ(after->polygon_geom.toWkt(), before->polygon_geom.toWkt());
                from = to;
            }
        }
        EXPECT_EQ(helper.probes, 0u);
    }

    TEST_F(MoveDataset, aMovedDrawingTakesThePrjOfItsNewPlaceAndLeavesThatOfTheOldOne)
    {
        writeFile(root / "a" / "d.dxf", kDrawing);
        writeFile(root / "a" / "d.prj", cad::prjContent("EPSG:32632"));
        addToIndex(db, {path("a")});
        ASSERT_EQ(crsSourceOf(db, "a/d.dxf"), "prj");

        moveIndexedPath(db, path("a/d.dxf"), path("b/d.dxf"));
        EXPECT_EQ(crsSourceOf(db, "b/d.dxf"), "none") << "its .prj was left behind";

        moveIndexedPath(db, path("b/d.dxf"), path("a/d.dxf"));
        EXPECT_EQ(crsSourceOf(db, "a/d.dxf"), "prj") << "a .prj is at the new place";
    }

    // The extension says what reads the file: a new one parses it again
    TEST_F(MoveDataset, aDrawingRenamedToItsExtensionIsParsed)
    {
        writeFile(root / "upload.bin", kDrawing);
        addToIndex(db, {path("upload.bin")});
        ASSERT_EQ(getEntry(db, "upload.bin")->type, EntryType::Generic);

        moveIndexedPath(db, path("upload.bin"), path("upload.dxf"));
        EXPECT_EQ(getEntry(db, "upload.dxf")->type, EntryType::Vector);
        EXPECT_EQ(crsSourceOf(db, "upload.dxf"), "none");
    }

    // ------------------------------------------------------------------ the sync, which does not detect renames

    TEST_F(MoveDataset, syncIndexRemovesTheOldEntryOfARenamedFileAndDoesNotAddTheNewFile)
    {
        MetaManager(db).add("annotations", R"({"a":1})", "a.txt", root.string());
        fs::rename(root / "a.txt", root / "renamed.txt");
        writeFile(root / "d" / "x.txt", "x changed");

        std::vector<std::pair<bool, std::string>> events;
        syncIndex(db, [&](bool removed, const std::string &path)
                  { events.emplace_back(removed, path); });

        EXPECT_FALSE(getEntry(db, "a.txt"));
        EXPECT_FALSE(getEntry(db, "renamed.txt")) << "a renamed file is a file that is not indexed";
        EXPECT_EQ(metaIdAt("a.txt"), "<none>") << "the metadata of the old path goes with its entry";
        EXPECT_EQ(metaIdAt("renamed.txt"), "<none>");
        EXPECT_EQ(getEntry(db, "d/x.txt")->hash, calculateHash(root / "d" / "x.txt")) << "a changed file is read again";

        std::sort(events.begin(), events.end());
        EXPECT_EQ(events, (std::vector<std::pair<bool, std::string>>{{false, "d/x.txt"}, {true, "a.txt"}}));
    }
}

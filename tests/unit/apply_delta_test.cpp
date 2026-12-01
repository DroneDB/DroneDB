/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// applyDelta() moves the added files instead of copying them, indexes them with
// the hashes of the delta in one transaction, and removes entries in one transaction.
//
//  - a file is renamed into the dataset unless it has other hard links (computeDeltaLocals
//    links local copies into the source folder): those are copied, never shared;
//  - with verifyHashes the added files are checked before anything changes; without it the
//    files are not read again and the index stores the delta's hashes;
//  - conflict handling (DontMerge / KeepOurs / KeepTheirs) is unchanged.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "gtest/gtest.h"

#include "cad.h"
#include "dbops.h"
#include "ddb.h"
#include "delta.h"
#include "exceptions.h"
#include "hash.h"
#include "mio.h"
#include "delta_apply.h"
#include "status.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    std::string readFile(const fs::path &p)
    {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

#ifndef _WIN32
    ino_t inode(const fs::path &p)
    {
        struct stat st {};
        EXPECT_EQ(stat(p.string().c_str(), &st), 0) << p;
        return st.st_ino;
    }
#endif

    // Calls `onLine` for every line written to it
    class LineHook : public std::streambuf
    {
        std::string line;
        std::function<void(const std::string &)> onLine;

    protected:
        int overflow(int c) override
        {
            if (c == '\n')
            {
                onLine(line);
                line.clear();
            }
            else if (c != EOF)
                line += static_cast<char>(c);
            return c;
        }

    public:
        explicit LineHook(std::function<void(const std::string &)> onLine) : onLine(std::move(onLine)) {}
    };

    struct Fixture : IndexFixture
    {
        fs::path source; // like the Registry push folder: inside .ddb/tmp, same volume

        explicit Fixture(const std::string &name) : IndexFixture(name)
        {
            source = root / ".ddb" / "tmp" / "push-test" / "add";
            fs::create_directories(source);

            writeFile(root / "keep.txt", "keep");
            writeFile(root / "old.txt", "old");
            writeFile(root / "dir" / "gone.txt", "gone");
            addToIndex(db.get(), {(root / "keep.txt").string(), (root / "old.txt").string(),
                                  (root / "dir").string()});
        }

        // A file the remote side adds, staged in the source folder
        AddAction stage(const std::string &rel, const std::string &content) const
        {
            writeFile(source / rel, content);
            return AddAction(rel, Hash::fileSHA256((source / rel).string()));
        }

        std::vector<Conflict> apply(const Delta &d, MergeStrategy strategy = MergeStrategy::KeepTheirs,
                                    bool verify = true, std::ostream &out = std::cout)
        {
            DeltaApplication application;
            application.sourcePath = source;
            application.mergeStrategy = strategy;
            application.verifyHashes = verify;
            return applyDelta(d, db.get(), application, out);
        }

        // applyDelta for a caller that verified `verified` itself
        std::vector<Conflict> applyVerified(const Delta &d, const VerifiedHashes &verified, bool verify = true)
        {
            std::ostringstream out;
            DeltaApplication application;
            application.sourcePath = source;
            application.mergeStrategy = MergeStrategy::KeepTheirs;
            application.verifyHashes = verify;
            application.verifiedHashes = verified;
            return applyDelta(d, db.get(), application, out);
        }

        // DDBApplyDeltaEx on this dataset (the fixture's connection is closed first); the
        // conflicts (JSON text) go to *conflicts when it succeeds
        DDBErr applyEx(const Delta &d, const char *verifiedHashesJson, std::string *conflicts = nullptr)
        {
            db->close();
            const auto deltaJson = json(d).dump();
            char *out = nullptr;
            const DDBErr err = DDBApplyDeltaEx(deltaJson.c_str(), source.string().c_str(), root.string().c_str(),
                                               MergeStrategy::KeepTheirs, "[]", verifiedHashesJson, &out);
            if (out != nullptr && conflicts != nullptr)
                *conflicts = out;
            DDBFree(out);
            db = ddb::open(root.string(), false);
            return err;
        }
    };

#ifdef __linux__
    // Bytes this process read with read(2) and friends so far, all threads (/proc/self/io
    // rchar): page-cache hits included, so it counts what a cold cache reads from the disk
    unsigned long long bytesReadByProcess()
    {
        std::ifstream io("/proc/self/io");
        std::string key;
        unsigned long long value = 0;
        while (io >> key >> value)
            if (key == "rchar:")
                return value;
        ADD_FAILURE() << "no rchar in /proc/self/io";
        return 0;
    }
#endif

    TEST(ApplyDeltaFiles, addsRemovesAndUpdates)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(AddAction("new", ""));
        d.adds.push_back(f.stage("new/a.txt", "alpha"));
        d.adds.push_back(f.stage("old.txt", "old, modified"));
        d.removes.push_back(RemoveAction("dir/gone.txt", hashOf(f.db.get(), "dir/gone.txt")));
        d.removes.push_back(RemoveAction("dir", ""));

        std::ostringstream out;
        const auto conflicts = f.apply(d, MergeStrategy::KeepTheirs, true, out);
        EXPECT_TRUE(conflicts.empty());

        EXPECT_EQ(readFile(f.root / "new" / "a.txt"), "alpha");
        EXPECT_EQ(readFile(f.root / "old.txt"), "old, modified");
        EXPECT_FALSE(fs::exists(f.root / "dir"));

        EXPECT_EQ(hashOf(f.db.get(), "new"), "");
        EXPECT_EQ(hashOf(f.db.get(), "new/a.txt"), Hash::fileSHA256((f.root / "new" / "a.txt").string()));
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), Hash::fileSHA256((f.root / "old.txt").string()));
        EXPECT_EQ(hashOf(f.db.get(), "dir"), "<missing>");
        EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
        EXPECT_NE(hashOf(f.db.get(), "keep.txt"), "<missing>");

        const auto log = out.str();
        EXPECT_NE(log.find("D\tdir/gone.txt\n"), std::string::npos) << log;
        EXPECT_NE(log.find("D\tdir\n"), std::string::npos) << log;
        EXPECT_NE(log.find("A\tnew/a.txt\n"), std::string::npos) << log;
        EXPECT_NE(log.find("U\told.txt\n"), std::string::npos) << log;
    }

    TEST(ApplyDeltaFiles, movesFilesWhenSameVolume)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(f.stage("photo.jpg", std::string(256 * 1024, 'x')));
#ifndef _WIN32
        const auto sourceInode = inode(f.source / "photo.jpg");
#endif

        f.apply(d);

        EXPECT_FALSE(fs::exists(f.source / "photo.jpg"));
        EXPECT_EQ(readFile(f.root / "photo.jpg"), std::string(256 * 1024, 'x'));
#ifndef _WIN32
        EXPECT_EQ(inode(f.root / "photo.jpg"), sourceInode) << "the file was copied, not renamed";
#endif
    }

    TEST(ApplyDeltaFiles, hardLinkedLocalFileIsCopied)
    {
        // A local file with the hash of an add is hard-linked into the source folder
        // (computeDeltaLocals): it must not end up sharing its data with the original.
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(AddAction("copy-of-keep.txt", hashOf(f.db.get(), "keep.txt")));
        computeDeltaLocals(d, f.db.get(), f.source.string());
        ASSERT_TRUE(fs::exists(f.source / "copy-of-keep.txt"));

        f.apply(d);

        EXPECT_EQ(readFile(f.root / "copy-of-keep.txt"), "keep");
        EXPECT_EQ(readFile(f.root / "keep.txt"), "keep");
        EXPECT_EQ(fs::hard_link_count(f.root / "keep.txt"), 1u);
        EXPECT_EQ(fs::hard_link_count(f.root / "copy-of-keep.txt"), 1u);
        EXPECT_EQ(hashOf(f.db.get(), "copy-of-keep.txt"), hashOf(f.db.get(), "keep.txt"));
    }

    // In the index and not on the disk (deleted without ddb rm): its content has to come from elsewhere
    TEST(ComputeDeltaLocals, aFileThatIsNotOnTheDiskHasNoLocalContent)
    {
        Fixture f(TEST_NAME);
        const auto hash = hashOf(f.db.get(), "keep.txt");
        fs::remove(f.root / "keep.txt");
        Delta d;
        d.adds.push_back(AddAction("copy-of-keep.txt", hash));

        EXPECT_TRUE(computeDeltaLocals(d, f.db.get(), f.source.string()).empty());
        EXPECT_FALSE(fs::exists(f.source / "copy-of-keep.txt"));
    }

    TEST(ApplyDeltaFiles, doesNotRehashWithoutVerification)
    {
        // The index stores the delta's hash: the file is not read again.
        Fixture f(TEST_NAME);
        writeFile(f.source / "a.txt", "alpha");
        Delta d;
        d.adds.push_back(AddAction("a.txt", "declared-hash"));

        f.apply(d, MergeStrategy::KeepTheirs, false);

        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), "declared-hash");
    }

    TEST(ApplyDeltaFiles, verificationRejectsMismatchBeforeAnyChange)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(f.stage("a.txt", "alpha"));
        writeFile(f.source / "b.txt", "bravo");
        d.adds.push_back(AddAction("b.txt", "not-the-hash-of-bravo"));
        d.removes.push_back(RemoveAction("keep.txt", hashOf(f.db.get(), "keep.txt")));

        EXPECT_THROW(f.apply(d), AppException);

        // Nothing changed: no add moved or indexed, no remove applied
        EXPECT_TRUE(fs::exists(f.source / "a.txt"));
        EXPECT_FALSE(fs::exists(f.root / "a.txt"));
        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), "<missing>");
        EXPECT_TRUE(fs::exists(f.root / "keep.txt"));
        EXPECT_NE(hashOf(f.db.get(), "keep.txt"), "<missing>");
    }

    TEST(ApplyDeltaFiles, addsInOneTransaction)
    {
        Fixture f(TEST_NAME);
        Delta d;
        for (int i = 0; i < 20; i++)
            d.adds.push_back(f.stage("f" + std::to_string(i) + ".txt", "content " + std::to_string(i)));

        // While applyDelta reports the adds, another connection must not see any of them
        SqliteDatabase reader;
        reader.open((f.root / DDB_FOLDER / DDB_DATABASE_FILE).string());
        int reported = 0, visibleWhileReporting = 0;
        LineHook hook([&](const std::string &line)
                      {
                          if (line.rfind("A\t", 0) != 0) return;
                          reported++;
                          auto q = reader.query("SELECT COUNT(*) FROM entries WHERE path LIKE 'f%.txt'");
                          q->fetch();
                          visibleWhileReporting = std::max(visibleWhileReporting, q->getInt(0)); });
        std::ostream out(&hook);

        f.apply(d, MergeStrategy::KeepTheirs, true, out);

        EXPECT_EQ(reported, 20);
        EXPECT_EQ(visibleWhileReporting, 0) << "adds were committed one by one";
        auto q = reader.query("SELECT COUNT(*) FROM entries WHERE path LIKE 'f%.txt'");
        q->fetch();
        EXPECT_EQ(q->getInt(0), 20);
    }

    TEST(ApplyDeltaFiles, indexesOnlyDeltaPaths)
    {
        // Adding a folder indexes the folder, not whatever else sits in it on disk
        Fixture f(TEST_NAME);
        writeFile(f.root / "new" / "unrelated.txt", "not part of the push");
        Delta d;
        d.adds.push_back(AddAction("new", ""));
        d.adds.push_back(f.stage("new/a.txt", "alpha"));

        f.apply(d);

        EXPECT_EQ(hashOf(f.db.get(), "new"), "");
        EXPECT_NE(hashOf(f.db.get(), "new/a.txt"), "<missing>");
        EXPECT_EQ(hashOf(f.db.get(), "new/unrelated.txt"), "<missing>");
    }

    TEST(IndexPathList, eachFileOnceAndOptionalRecursion)
    {
        TestArea ta(TEST_NAME, true);
        const auto root = ta.getFolder("ds");
        writeFile(root / "f" / "a.txt", "a");
        writeFile(root / "f" / "g" / "b.txt", "b");

        const auto count = [](const std::vector<fs::path> &list, const fs::path &p)
        { return std::count(list.begin(), list.end(), p); };

        // Listed explicitly and found again under its folder
        auto list = getIndexPathList(root, {(root / "f").string(), (root / "f" / "a.txt").string()}, true);
        EXPECT_EQ(count(list, root / "f" / "a.txt"), 1);
        EXPECT_EQ(count(list, root / "f" / "g" / "b.txt"), 1);
        EXPECT_EQ(list.size(), 4u); // f, f/g, f/a.txt, f/g/b.txt

        list = getIndexPathList(root, {(root / "f").string(), (root / "f" / "a.txt").string()}, true, false);
        EXPECT_EQ(count(list, root / "f"), 1);
        EXPECT_EQ(count(list, root / "f" / "a.txt"), 1);
        EXPECT_EQ(list.size(), 2u);
    }

    TEST(ApplyDeltaFiles, unsortedRemoves)
    {
        // A hand-made delta may list a folder before its content
        Fixture f(TEST_NAME);
        Delta d;
        d.removes.push_back(RemoveAction("dir", ""));
        d.removes.push_back(RemoveAction("dir/gone.txt", hashOf(f.db.get(), "dir/gone.txt")));

        EXPECT_TRUE(f.apply(d).empty());
        EXPECT_FALSE(fs::exists(f.root / "dir"));
        EXPECT_EQ(hashOf(f.db.get(), "dir"), "<missing>");
        EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
    }

    TEST(ApplyDeltaFiles, typeFlipFolderToFile)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.removes.push_back(RemoveAction("dir/gone.txt", hashOf(f.db.get(), "dir/gone.txt")));
        d.removes.push_back(RemoveAction("dir", ""));
        d.adds.push_back(f.stage("dir", "now a file"));

        const auto conflicts = f.apply(d, MergeStrategy::DontMerge);

        EXPECT_TRUE(conflicts.empty());
        EXPECT_TRUE(fs::is_regular_file(f.root / "dir"));
        EXPECT_EQ(hashOf(f.db.get(), "dir"), Hash::fileSHA256((f.root / "dir").string()));
        EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
    }

    TEST(ApplyDeltaFiles, conflicts)
    {
        // The remote side changed old.txt and removed keep.txt, but its base hashes differ
        // from ours (both were modified locally)
        const auto makeDelta = [](Fixture &f)
        {
            Delta d;
            d.adds.push_back(f.stage("old.txt", "theirs"));
            d.removes.push_back(RemoveAction("keep.txt", "remote-base-hash"));
            return d;
        };

        {
            Fixture f(TEST_NAME + "-dontmerge");
            const auto ours = hashOf(f.db.get(), "old.txt");
            const auto conflicts = f.apply(makeDelta(f), MergeStrategy::DontMerge);
            ASSERT_EQ(conflicts.size(), 2u);
            EXPECT_EQ(conflicts[0].path, "keep.txt");
            EXPECT_EQ(conflicts[0].type, ConflictType::RemoteDeleteLocalModified);
            EXPECT_EQ(conflicts[1].path, "old.txt");
            EXPECT_EQ(conflicts[1].type, ConflictType::BothModified);
            EXPECT_EQ(readFile(f.root / "old.txt"), "old");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), ours);
            EXPECT_TRUE(fs::exists(f.root / "keep.txt"));
        }
        {
            Fixture f(TEST_NAME + "-keepours");
            const auto conflicts = f.apply(makeDelta(f), MergeStrategy::KeepOurs);
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(readFile(f.root / "old.txt"), "old");
            EXPECT_TRUE(fs::exists(f.root / "keep.txt"));
        }
        {
            Fixture f(TEST_NAME + "-keeptheirs");
            const auto conflicts = f.apply(makeDelta(f), MergeStrategy::KeepTheirs);
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(readFile(f.root / "old.txt"), "theirs");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), Hash::fileSHA256((f.root / "old.txt").string()));
            EXPECT_FALSE(fs::exists(f.root / "keep.txt"));
            EXPECT_EQ(hashOf(f.db.get(), "keep.txt"), "<missing>");
        }
    }

    // The remote adds mine.txt, and the dataset has another mine.txt that is not in the index
    struct UnindexedFile : testing::Test
    {
        Fixture f{TEST_NAME};
        std::ostringstream out;

        std::vector<Conflict> apply(MergeStrategy strategy, const std::string &theirs = "theirs", bool protect = true,
                                    const std::optional<std::string> &baseHash = std::nullopt)
        {
            writeFile(f.root / "mine.txt", "mine");
            Delta d;
            d.adds.push_back(f.stage("mine.txt", theirs));
            d.adds.back().baseHash = baseHash;
            DeltaApplication application;
            application.sourcePath = f.source;
            application.mergeStrategy = strategy;
            application.protectLocalFiles = protect;
            return applyDelta(d, f.db.get(), application, out);
        }

        std::string content() const { return readFile(f.root / "mine.txt"); }
        std::string indexedHash() const { return hashOf(f.db.get(), "mine.txt"); }
        std::string diskHash() const { return Hash::fileSHA256((f.root / "mine.txt").string()); }
    };

    TEST_F(UnindexedFile, withAnotherContentIsAConflict)
    {
        const auto conflicts = apply(MergeStrategy::DontMerge);
        ASSERT_EQ(conflicts.size(), 1u);
        EXPECT_EQ(conflicts[0].path, "mine.txt");
        EXPECT_EQ(conflicts[0].type, ConflictType::UnindexedLocal);
        EXPECT_EQ(content(), "mine");
        EXPECT_EQ(indexedHash(), "<missing>");
    }

    // Not indexed, the next push would delete the one of the remote
    TEST_F(UnindexedFile, isIndexedByKeepOurs)
    {
        EXPECT_TRUE(apply(MergeStrategy::KeepOurs).empty());
        EXPECT_EQ(content(), "mine");
        EXPECT_EQ(indexedHash(), diskHash());
        EXPECT_NE(out.str().find("A\tmine.txt"), std::string::npos) << out.str();
    }

    TEST_F(UnindexedFile, isReplacedByKeepTheirs)
    {
        EXPECT_TRUE(apply(MergeStrategy::KeepTheirs).empty());
        EXPECT_EQ(content(), "theirs");
        EXPECT_EQ(indexedHash(), diskHash());
    }

    TEST_F(UnindexedFile, withTheSameContentIsNoConflict)
    {
        EXPECT_TRUE(apply(MergeStrategy::DontMerge, "mine").empty());
        EXPECT_EQ(content(), "mine");
        EXPECT_EQ(indexedHash(), diskHash());
    }

    // Removed from the index and not changed since: only the remote changed it
    TEST_F(UnindexedFile, withTheContentOfTheBaseIsNoConflict)
    {
        EXPECT_TRUE(apply(MergeStrategy::DontMerge, "theirs", true, Hash::strSHA256("mine")).empty());
        EXPECT_EQ(content(), "theirs");
    }

    // The default, for a Registry that applies a push
    TEST_F(UnindexedFile, isReplacedWhenItIsNotProtected)
    {
        EXPECT_TRUE(apply(MergeStrategy::DontMerge, "theirs", false).empty());
        EXPECT_EQ(content(), "theirs");
        EXPECT_EQ(indexedHash(), diskHash());
    }

    // The remote deleted the folder tree: tree/a.txt, tree/sub/b.txt and tree/other/c.txt. Next to it,
    // names that sort around it.
    struct RemovedFolder : testing::Test
    {
        Fixture f{TEST_NAME};
        Delta d;
        std::ostringstream out;

        void SetUp() override
        {
            for (const char *p : {"tree/a.txt", "tree/sub/b.txt", "tree/other/c.txt", "tree-1/x.txt", "tree0/y.txt"})
            {
                writeFile(f.root / p, p);
                index(p);
            }
            for (const char *p : {"tree/sub/b.txt", "tree/sub", "tree/other/c.txt", "tree/other", "tree/a.txt", "tree"})
                d.removes.push_back(RemoveAction(p, hashOf(f.db.get(), p)));
        }

        void index(const std::string &p) { addToIndex(f.db.get(), {(f.root / p).string()}); }
        void edit(const std::string &p) { writeFile(f.root / p, "an edit of " + p); }
        bool onDisk(const std::string &p) const { return fs::exists(f.root / p); }
        bool indexed(const std::string &p) const { return getEntry(f.db.get(), p).has_value(); }

        std::vector<std::string> apply(MergeStrategy strategy, bool protect = true)
        {
            DeltaApplication application;
            application.sourcePath = f.source;
            application.mergeStrategy = strategy;
            application.protectLocalFiles = protect;
            std::vector<std::string> paths;
            for (const auto &conflict : applyDelta(d, f.db.get(), application, out))
                paths.push_back(conflict.path);
            return paths;
        }

        void expectGone(const std::string &p) const
        {
            EXPECT_FALSE(onDisk(p)) << p;
            EXPECT_FALSE(indexed(p)) << p;
        }

        void expectHere(const std::string &p) const
        {
            EXPECT_TRUE(onDisk(p)) << p;
            EXPECT_TRUE(indexed(p)) << p;
        }
    };

    TEST_F(RemovedFolder, isRemovedWithItsContent)
    {
        for (const bool protect : {true, false})
        {
            SCOPED_TRACE(protect);
            EXPECT_TRUE(apply(MergeStrategy::DontMerge, protect).empty());
            expectGone("tree");
            expectGone("tree/sub/b.txt");
            expectHere("tree-1/x.txt");
            expectHere("tree0/y.txt");

            SetUp(); // again, for the other value
        }
    }

    TEST_F(RemovedFolder, staysWithTheFileThatIsAConflict)
    {
        edit("tree/sub/b.txt");
        index("tree/sub/b.txt");

        EXPECT_EQ(apply(MergeStrategy::DontMerge), (std::vector<std::string>{"tree/sub/b.txt"}));

        EXPECT_EQ(readFile(f.root / "tree/sub/b.txt"), "an edit of tree/sub/b.txt");
        for (const char *p : {"tree", "tree/sub", "tree/sub/b.txt"})
            expectHere(p);
        for (const char *p : {"tree/a.txt", "tree/other", "tree/other/c.txt"})
            expectGone(p);
    }

    TEST_F(RemovedFolder, staysWithTheFileKeepOursKeeps)
    {
        edit("tree/sub/b.txt");
        index("tree/sub/b.txt");

        EXPECT_TRUE(apply(MergeStrategy::KeepOurs, false).empty()); // the index alone decides

        EXPECT_EQ(readFile(f.root / "tree/sub/b.txt"), "an edit of tree/sub/b.txt");
        for (const char *p : {"tree", "tree/sub", "tree/sub/b.txt"})
            expectHere(p);
        expectGone("tree/other");
    }

    TEST_F(RemovedFolder, isRemovedWithTheConflictByKeepTheirs)
    {
        edit("tree/sub/b.txt");
        index("tree/sub/b.txt");
        EXPECT_TRUE(apply(MergeStrategy::KeepTheirs).empty());
        expectGone("tree");
        expectGone("tree/sub/b.txt");
    }

    // Added here since the last sync: no conflict, the remote does not know it
    TEST_F(RemovedFolder, staysWithAFileTheDeltaDoesNotName)
    {
        for (const auto strategy : {MergeStrategy::DontMerge, MergeStrategy::KeepOurs, MergeStrategy::KeepTheirs})
        {
            SCOPED_TRACE(strategy);
            writeFile(f.root / "tree/sub/new.txt", "new");
            index("tree/sub/new.txt");
            EXPECT_TRUE(apply(strategy, false).empty());
            for (const char *p : {"tree", "tree/sub", "tree/sub/new.txt"})
                expectHere(p);
            for (const char *p : {"tree/a.txt", "tree/sub/b.txt", "tree/other"})
                expectGone(p);

            removeFromIndex(f.db.get(), {(f.root / "tree").string()});
            d.removes.clear();
            SetUp();
        }
    }

    TEST_F(RemovedFolder, leavesTheFilesThatAreNotInTheIndexOnTheDisk)
    {
        writeFile(f.root / "tree/sub/untracked.txt", "untracked");

        EXPECT_TRUE(apply(MergeStrategy::DontMerge).empty());

        EXPECT_EQ(readFile(f.root / "tree/sub/untracked.txt"), "untracked");
        for (const char *p : {"tree", "tree/sub"}) // on the disk only
        {
            EXPECT_TRUE(onDisk(p));
            EXPECT_FALSE(indexed(p));
        }
        EXPECT_FALSE(indexed("tree/sub/untracked.txt"));
        for (const char *p : {"tree/a.txt", "tree/sub/b.txt", "tree/other"})
            expectGone(p);
        EXPECT_NE(out.str().find("D\ttree/sub (kept on the disk: not in the index)\n"), std::string::npos) << out.str();
    }

    // The default, for a Registry that applies a push
    TEST_F(RemovedFolder, isRemovedWithTheFilesThatAreNotInTheIndexWhenTheyAreNotProtected)
    {
        writeFile(f.root / "tree/sub/untracked.txt", "untracked");
        EXPECT_TRUE(apply(MergeStrategy::DontMerge, false).empty());
        expectGone("tree");
    }

    TEST_F(RemovedFolder, isRemovedWithTheFoldersThatHaveNoFiles)
    {
        fs::create_directories(f.root / "tree/empty/too");
        EXPECT_TRUE(apply(MergeStrategy::DontMerge).empty());
        expectGone("tree");
    }

    // ddb rm left it on the disk: with another content it is the user's, with the same it is what the
    // remote deleted
    TEST_F(RemovedFolder, leavesAFileRemovedFromTheIndexAndEdited)
    {
        removeFromIndex(f.db.get(), {(f.root / "tree/a.txt").string(), (f.root / "tree/other/c.txt").string()});
        edit("tree/a.txt");

        EXPECT_TRUE(apply(MergeStrategy::DontMerge).empty());

        EXPECT_EQ(readFile(f.root / "tree/a.txt"), "an edit of tree/a.txt");
        EXPECT_FALSE(indexed("tree/a.txt"));
        expectGone("tree/other");
        expectGone("tree/sub");
    }

    // The entry of a folder, or of a file, the disk does not have any more
    TEST_F(RemovedFolder, isRemovedFromTheIndexWhenItIsNotOnTheDisk)
    {
        fs::remove_all(f.root / "tree");
        EXPECT_TRUE(apply(MergeStrategy::DontMerge).empty());
        expectGone("tree");
        expectGone("tree/sub/b.txt");
    }

    TEST_F(RemovedFolder, isNotRemovedFromTheDiskWhenAFileTookItsPlace)
    {
        fs::remove_all(f.root / "tree");
        writeFile(f.root / "tree", "a file");
        EXPECT_TRUE(apply(MergeStrategy::DontMerge).empty());
        EXPECT_EQ(readFile(f.root / "tree"), "a file");
        EXPECT_FALSE(indexed("tree"));
    }

    // The remote has a file where the folder was. Each strategy on a dataset no other one was applied to.
    TEST_F(RemovedFolder, withAFileThatStaysIsAConflictWithAFileInItsPlace)
    {
        const std::string untracked = "tree/untracked.txt";
        const std::string added = "tree/added.txt";
        for (const auto &mine : {untracked, added})
            for (const auto strategy : {MergeStrategy::DontMerge, MergeStrategy::KeepOurs, MergeStrategy::KeepTheirs})
            {
                SCOPED_TRACE(mine + " " + std::to_string(strategy));
                writeFile(f.root / mine, "mine");
                if (mine == added)
                    index(mine);

                const auto theirs = f.stage("tree", "now a file");
                d.adds = {AddAction("tree", theirs.hash, "")}; // as getDelta gives it: the base is the folder
                switch (strategy)
                {
                case MergeStrategy::DontMerge:
                    EXPECT_EQ(apply(strategy), (std::vector<std::string>{"tree"}));
                    break;
                case MergeStrategy::KeepOurs:
                    // Ours is the folder, in the index as well: the next push would delete the file of the remote
                    EXPECT_TRUE(apply(strategy).empty());
                    EXPECT_EQ(hashOf(f.db.get(), "tree"), "");
                    break;
                case MergeStrategy::KeepTheirs:
                    EXPECT_THROW(apply(strategy), FSException);
                    break;
                }
                EXPECT_EQ(readFile(f.root / mine), "mine");
                EXPECT_EQ(indexed(mine), mine == added);

                fs::remove_all(f.root / "tree");
                if (indexed("tree"))
                    removeFromIndex(f.db.get(), {(f.root / "tree").string()});
                d.removes.clear();
                d.adds.clear();
                SetUp();
            }
    }

    TEST(ApplyDelta, remoteChangeOfAnUnchangedLocalFileIsNoConflict)
    {
        // The delta of a pull is computed against the last synced stamp: a file modified on
        // the remote and unchanged locally since then is no conflict
        Fixture f(TEST_NAME);
        const auto base = hashOf(f.db.get(), "old.txt");
        auto add = f.stage("old.txt", "remote edit");
        add.baseHash = base;
        Delta d;
        d.adds.push_back(add);

        EXPECT_TRUE(f.apply(d, MergeStrategy::DontMerge).empty());
        EXPECT_EQ(readFile(f.root / "old.txt"), "remote edit");
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), add.hash);
    }

    TEST(ApplyDelta, localChangeSinceTheBaseIsAConflict)
    {
        Fixture f(TEST_NAME);
        auto add = f.stage("old.txt", "remote edit");
        add.baseHash = "hash-at-last-sync";
        Delta d;
        d.adds.push_back(add);

        const auto conflicts = f.apply(d, MergeStrategy::DontMerge);
        ASSERT_EQ(conflicts.size(), 1u);
        EXPECT_EQ(conflicts[0].type, ConflictType::BothModified);
        EXPECT_EQ(readFile(f.root / "old.txt"), "old");
    }

    TEST(ApplyDelta, rootEntryIsNeverRemoved)
    {
        // A stamp from an older version may list the root as "": removing it must not
        // delete the dataset folder
        Fixture f(TEST_NAME);
        Delta d;
        d.removes.push_back(RemoveAction("", ""));
        d.adds.push_back(AddAction("", ""));

        EXPECT_TRUE(f.apply(d).empty());
        EXPECT_TRUE(fs::exists(f.root / "keep.txt"));
        EXPECT_TRUE(fs::exists(f.root / DDB_FOLDER));
        EXPECT_EQ(hashOf(f.db.get(), ""), "<missing>");
    }

    TEST(ApplyDelta, pathsOutsideTheDatasetAreRejected)
    {
        Fixture f(TEST_NAME);
        for (const std::string bad : {"../outside.txt", "dir/../../outside.txt", "/etc/passwd"})
        {
            Delta d;
            d.removes.push_back(RemoveAction("keep.txt", hashOf(f.db.get(), "keep.txt")));
            d.removes.push_back(RemoveAction(bad, "h"));
            EXPECT_THROW(f.apply(d, MergeStrategy::KeepTheirs, false), InvalidArgsException) << bad;
            EXPECT_TRUE(fs::exists(f.root / "keep.txt")) << "nothing changes";

            Delta a;
            a.adds.push_back(AddAction(bad, "h"));
            EXPECT_THROW(f.apply(a, MergeStrategy::KeepTheirs, false), InvalidArgsException) << bad;
        }
    }

    TEST(ApplyDeltaFiles, cApiVerifiesHashes)
    {
        Fixture f(TEST_NAME);
        writeFile(f.source / "a.txt", "alpha");
        Delta d;
        d.adds.push_back(AddAction("a.txt", "not-the-hash"));
        const auto deltaJson = json(d).dump();
        const auto root = f.root.string();
        const auto source = f.source.string();
        f.db->close();

        char *conflicts = nullptr;
        EXPECT_NE(DDBApplyDelta(deltaJson.c_str(), source.c_str(), root.c_str(), MergeStrategy::KeepTheirs, "[]", &conflicts),
                  DDBERR_NONE);
        EXPECT_NE(std::string(DDBGetLastError()).find("Hash mismatch for a.txt"), std::string::npos)
            << DDBGetLastError();
        EXPECT_TRUE(fs::exists(f.source / "a.txt"));
    }

    // ------------------------------------------------------------------ verified hashes

    TEST(ApplyDeltaVerifiedHashes, verifiedFilesAreNotReadAgain)
    {
        // b.txt does not have the hash the delta declares: trusted, it is indexed with the
        // delta's hash, so its bytes were never read
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(f.stage("a.txt", "alpha"));
        writeFile(f.source / "b.txt", "not what the caller verified");
        const auto declared = Hash::strSHA256("bravo");
        d.adds.push_back(AddAction("b.txt", declared));

        EXPECT_TRUE(f.applyVerified(d, {{"b.txt", declared}}).empty());

        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), d.adds[0].hash);
        EXPECT_EQ(hashOf(f.db.get(), "b.txt"), declared);
    }

    TEST(ApplyDeltaVerifiedHashes, filesNotListedAreStillHashed)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(f.stage("a.txt", "alpha"));
        writeFile(f.source / "b.txt", "bravo");
        d.adds.push_back(AddAction("b.txt", Hash::strSHA256("not bravo")));

        try
        {
            f.applyVerified(d, {{"a.txt", d.adds[0].hash}});
            FAIL() << "the unlisted b.txt was not hashed";
        }
        catch (const AppException &e)
        {
            EXPECT_NE(std::string(e.what()).find("Hash mismatch for b.txt"), std::string::npos) << e.what();
        }
        EXPECT_TRUE(fs::exists(f.source / "a.txt")) << "nothing changes";
        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), "<missing>");
    }

    TEST(ApplyDeltaVerifiedHashes, verifiedHashMustBeTheDeltaHash)
    {
        // The caller verified other bytes than the delta declares: rejected before any change,
        // with or without the hash check of the other files
        for (const bool verify : {true, false})
        {
            Fixture f(TEST_NAME + (verify ? "-verify" : "-noverify"));
            Delta d;
            d.adds.push_back(f.stage("a.txt", "alpha"));
            d.removes.push_back(RemoveAction("keep.txt", hashOf(f.db.get(), "keep.txt")));

            try
            {
                f.applyVerified(d, {{"a.txt", Hash::strSHA256("something else")}}, verify);
                FAIL() << "a different verified hash was trusted";
            }
            catch (const InvalidArgsException &e)
            {
                EXPECT_NE(std::string(e.what()).find("Verified hash mismatch for a.txt"), std::string::npos)
                    << e.what();
            }
            EXPECT_TRUE(fs::exists(f.source / "a.txt"));
            EXPECT_EQ(hashOf(f.db.get(), "a.txt"), "<missing>");
            EXPECT_TRUE(fs::exists(f.root / "keep.txt"));
            EXPECT_NE(hashOf(f.db.get(), "keep.txt"), "<missing>");
        }
    }

    TEST(ApplyDeltaVerifiedHashes, verifiedHashOfAPathTheDeltaDoesNotAddIsRejected)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(AddAction("new", ""));
        d.adds.push_back(f.stage("new/a.txt", "alpha"));
        const auto h = d.adds[1].hash;

        // Another file, a folder add (no hash), a name that differs by its case (the paths are
        // compared byte for byte). "new\\a.txt" is the delta's "new/a.txt": both
        // are normalized before they are compared (c_abi_entry_path_test.cpp)
        for (const VerifiedHashes &bad : {VerifiedHashes{{"other.txt", h}}, VerifiedHashes{{"new", ""}},
                                          VerifiedHashes{{"new/A.txt", h}}})
        {
            EXPECT_THROW(f.applyVerified(d, bad), InvalidArgsException) << bad.begin()->first;
            EXPECT_THROW(f.applyVerified(d, bad, false), InvalidArgsException) << bad.begin()->first;
            EXPECT_TRUE(fs::exists(f.source / "new" / "a.txt"));
        }

        // Also for a delta without file operations
        EXPECT_THROW(f.applyVerified(Delta(), {{"new/a.txt", h}}), InvalidArgsException);
    }

    TEST(ApplyDeltaEx, nullVerifiedHashesIsDDBApplyDelta)
    {
        Fixture f(TEST_NAME);
        writeFile(f.source / "a.txt", "alpha");
        Delta d;
        d.adds.push_back(AddAction("a.txt", Hash::strSHA256("not alpha")));

        // Every file hashed: the same failure as DDBApplyDelta
        EXPECT_EQ(f.applyEx(d, nullptr), DDBERR_EXCEPTION);
        EXPECT_NE(std::string(DDBGetLastError()).find("Hash mismatch for a.txt"), std::string::npos)
            << DDBGetLastError();
        EXPECT_TRUE(fs::exists(f.source / "a.txt"));

        // DDB_VERIFY_PUSH_HASHES=0 still skips the check when no hashes are given
        EnvVarGuard noVerify("DDB_VERIFY_PUSH_HASHES", "0");
        std::string conflicts;
        EXPECT_EQ(f.applyEx(d, nullptr, &conflicts), DDBERR_NONE) << DDBGetLastError();
        EXPECT_EQ(conflicts, "[]");
        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), d.adds[0].hash);
    }

    TEST(ApplyDeltaEx, explicitHashesIgnoreTheEnvironment)
    {
        // An empty object: the caller verified nothing, every file is hashed even with
        // DDB_VERIFY_PUSH_HASHES=0
        Fixture f(TEST_NAME);
        EnvVarGuard noVerify("DDB_VERIFY_PUSH_HASHES", "0");
        writeFile(f.source / "a.txt", "alpha");
        Delta d;
        d.adds.push_back(AddAction("a.txt", Hash::strSHA256("not alpha")));

        EXPECT_EQ(f.applyEx(d, "{}"), DDBERR_EXCEPTION);
        EXPECT_NE(std::string(DDBGetLastError()).find("Hash mismatch for a.txt"), std::string::npos)
            << DDBGetLastError();
        EXPECT_TRUE(fs::exists(f.source / "a.txt"));
    }

    TEST(ApplyDeltaEx, trustsTheVerifiedFiles)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(f.stage("a.txt", "alpha"));
        writeFile(f.source / "b.txt", "bytes nobody reads");
        d.adds.push_back(AddAction("b.txt", Hash::strSHA256("bravo")));
        const json verified = {{"b.txt", d.adds[1].hash}};

        std::string conflicts;
        EXPECT_EQ(f.applyEx(d, verified.dump().c_str(), &conflicts), DDBERR_NONE) << DDBGetLastError();
        EXPECT_EQ(conflicts, "[]");
        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), d.adds[0].hash);
        EXPECT_EQ(hashOf(f.db.get(), "b.txt"), d.adds[1].hash);
        EXPECT_FALSE(fs::exists(f.source / "b.txt"));
    }

    TEST(ApplyDeltaEx, invalidVerifiedHashesAreInvalidArgs)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.adds.push_back(f.stage("a.txt", "alpha"));
        const auto h = d.adds[0].hash;
        std::string upper = h;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return std::toupper(c); });

        const std::vector<std::string> bad = {
            "not json",
            "[\"a.txt\"]",
            json({{"a.txt", 1}}).dump(),
            json({{"a.txt", nullptr}}).dump(),
            json({{"a.txt", Hash::strSHA256("other")}}).dump(), // not the delta's hash
            json({{"a.txt", upper}}).dump(),                     // exactly the delta's hash only
            json({{"a.txt", h}, {"b.txt", h}}).dump(),           // b.txt is not in the delta
        };
        for (const auto &v : bad)
        {
            EXPECT_EQ(f.applyEx(d, v.c_str()), DDBERR_INVALIDARGS) << v << ": " << DDBGetLastError();
            EXPECT_TRUE(fs::exists(f.source / "a.txt")) << v;
            EXPECT_EQ(hashOf(f.db.get(), "a.txt"), "<missing>") << v;
        }

        // The other arguments: as DDBApplyDelta, with the 2.0 code
        const auto deltaJson = json(d).dump();
        const auto root = f.root.string();
        const auto source = f.source.string();
        const auto verified = json({{"a.txt", h}}).dump();
        char *out = nullptr;
        EXPECT_EQ(DDBApplyDeltaEx(deltaJson.c_str(), source.c_str(), root.c_str(), MergeStrategy::KeepTheirs, "[]",
                                  verified.c_str(), nullptr),
                  DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBApplyDeltaEx(nullptr, source.c_str(), root.c_str(), MergeStrategy::KeepTheirs, "[]",
                                  verified.c_str(), &out),
                  DDBERR_INVALIDARGS);
        EXPECT_EQ(DDBApplyDeltaEx(deltaJson.c_str(), source.c_str(), root.c_str(), -1, "[]", verified.c_str(), &out),
                  DDBERR_INVALIDARGS);
        EXPECT_EQ(out, nullptr);
        EXPECT_TRUE(fs::exists(f.source / "a.txt"));
    }

#ifdef __linux__
    TEST(ApplyDeltaEx, pushReadsEachFileOnce)
    {
        // A push of N files: DDBApplyDelta reads every added byte again to hash it, the
        // caller that hashed the stream passes the hashes and libddb reads none of them
        constexpr int kFiles = 16;
        constexpr size_t kFileSize = 1024 * 1024;
        constexpr unsigned long long kPushBytes = static_cast<unsigned long long>(kFiles) * kFileSize;

        const auto stagePush = [&](Fixture &f, Delta &d, json &verified)
        {
            d.adds.push_back(AddAction("push", ""));
            for (int i = 0; i < kFiles; i++)
            {
                const auto add = f.stage("push/f" + std::to_string(i) + ".bin",
                                         std::string(kFileSize, static_cast<char>('a' + i)));
                d.adds.push_back(add);
                verified[add.path] = add.hash;
            }
        };
        const auto measure = [](Fixture &f, const Delta &d, const char *verifiedHashesJson)
        {
            const auto before = bytesReadByProcess();
            EXPECT_EQ(f.applyEx(d, verifiedHashesJson), DDBERR_NONE) << DDBGetLastError();
            return bytesReadByProcess() - before;
        };

        Fixture hashed(TEST_NAME + "-hashed");
        Delta hashedDelta;
        json unused = json::object();
        stagePush(hashed, hashedDelta, unused);
        const auto readHashing = measure(hashed, hashedDelta, nullptr);

        Fixture trusted(TEST_NAME + "-verified");
        Delta trustedDelta;
        json verified = json::object();
        stagePush(trusted, trustedDelta, verified);
        const auto readVerified = measure(trusted, trustedDelta, verified.dump().c_str());

        std::cout << "push of " << kFiles << " x " << kFileSize << " bytes (" << kPushBytes
                  << "): read " << readHashing << " bytes when libddb hashes, " << readVerified
                  << " with verified hashes" << std::endl;
        RecordProperty("pushBytes", std::to_string(kPushBytes));
        RecordProperty("bytesReadHashing", std::to_string(readHashing));
        RecordProperty("bytesReadVerified", std::to_string(readVerified));

        EXPECT_GE(readHashing, kPushBytes) << "every added byte is read once to hash it";
        EXPECT_LT(readVerified, kFileSize) << "a verified file was read again";
        for (const auto &add : trustedDelta.adds)
            EXPECT_EQ(hashOf(trusted.db.get(), add.path), add.hash);
    }
#endif

    // ------------------------------------------------------------------ local edits (a pull)

    // A dataset the user works in, where a delta is applied with protectLocalFiles (a pull): what the
    // user edited and did not add counts with the content it has, not the one of the index
    template <class Param>
    struct LocalEditsBase : testing::TestWithParam<Param>
    {
        // A parameterized name has a "/", which is no folder name
        static std::string areaName()
        {
            auto name = TEST_NAME;
            std::replace(name.begin(), name.end(), '/', '-');
            return name;
        }

        Fixture f{areaName()};
        std::ostringstream out;

        // The modified time the index has for `rel`
        double storedMtime(const std::string &rel) const
        {
            auto q = f.db->query("SELECT mtime FROM entries WHERE path = ?");
            q->bind(1, rel);
            EXPECT_TRUE(q->fetch()) << rel;
            return q->getDouble(0);
        }

        // Writes `rel`, with a modified time in the same second as the one the index has for it: the
        // edit is told by its sub-second time alone
        void edit(const std::string &rel, const std::string &content)
        {
            const double stored = storedMtime(rel);
            writeFile(f.root / rel, content);
            io::Path(f.root / rel).setModifiedTimePrecise(stored + (stored - std::floor(stored) < 0.5 ? 0.25 : -0.25));
        }

        // Writes `rel`, with a later modified time however fast this is
        void editLater(const std::string &rel, const std::string &content)
        {
            io::Path file(f.root / rel);
            const double before = file.getModifiedTimePrecise();
            writeFile(file.get(), content);
            file.setModifiedTimePrecise(before + 10.25);
        }

        // What the remote has made of `rel`, as the delta of a pull gives it: the base is what the index has
        AddAction theirs(const std::string &rel, const std::string &content = "theirs") const
        {
            auto add = f.stage(rel, content);
            add.baseHash = hashOf(f.db.get(), rel);
            return add;
        }

        RemoveAction removed(const std::string &rel) const { return RemoveAction(rel, hashOf(f.db.get(), rel)); }

        std::vector<Conflict> apply(const Delta &d, MergeStrategy strategy, const json &metaDump = json::array(),
                                    std::ostream *output = nullptr)
        {
            DeltaApplication application;
            application.sourcePath = f.source;
            application.mergeStrategy = strategy;
            application.protectLocalFiles = true;
            application.sourceMetaDump = metaDump;
            return applyDelta(d, f.db.get(), application, output != nullptr ? *output : out);
        }

        std::string content(const std::string &rel) const { return readFile(f.root / rel); }
        std::string diskHash(const std::string &rel) const { return Hash::fileSHA256((f.root / rel).string()); }

        // `ddb status` says the file is modified
        bool showsAsModified(const std::string &rel) const
        {
            bool modified = false;
            statusIndex(f.db.get(), [&](const FileStatus status, const std::string &file)
                        { modified = modified || (file == rel && status == FileStatus::Modified); });
            return modified;
        }
    };

    struct EditedFile : LocalEditsBase<MergeStrategy>
    {
        MergeStrategy strategy() const { return GetParam(); }
    };

    std::string strategyName(const MergeStrategy strategy)
    {
        return strategy == MergeStrategy::DontMerge ? "DontMerge" : strategy == MergeStrategy::KeepOurs ? "KeepOurs" : "KeepTheirs";
    }

    INSTANTIATE_TEST_SUITE_P(, EditedFile,
                             testing::Values(MergeStrategy::DontMerge, MergeStrategy::KeepOurs, MergeStrategy::KeepTheirs),
                             [](const auto &suite) { return strategyName(suite.param); });

    TEST_P(EditedFile, theRemoteChangedIt)
    {
        const auto before = hashOf(f.db.get(), "old.txt");
        edit("old.txt", "an edit");
        Delta d;
        d.adds.push_back(theirs("old.txt"));

        const auto conflicts = apply(d, strategy());

        switch (strategy())
        {
        case MergeStrategy::DontMerge:
            ASSERT_EQ(conflicts.size(), 1u);
            EXPECT_EQ(conflicts[0].path, "old.txt");
            EXPECT_EQ(conflicts[0].type, ConflictType::EditedRemoteChanged);
            EXPECT_EQ(conflicts[0].description(), "changed on the remote, and edited here and not added");
            EXPECT_EQ(content("old.txt"), "an edit");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), before); // the edit is not in the index, as the user left it
            break;
        case MergeStrategy::KeepOurs:
            // The next push would send the old content, or the Registry refuse it
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(content("old.txt"), "an edit");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), diskHash("old.txt"));
            EXPECT_NE(out.str().find("U\told.txt\n"), std::string::npos) << out.str();
            EXPECT_FALSE(showsAsModified("old.txt"));
            break;
        case MergeStrategy::KeepTheirs:
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(content("old.txt"), "theirs");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), diskHash("old.txt"));
            break;
        }
    }

    TEST_P(EditedFile, theRemoteDeletedIt)
    {
        const auto before = hashOf(f.db.get(), "old.txt");
        edit("old.txt", "an edit");
        Delta d;
        d.removes.push_back(removed("old.txt"));

        const auto conflicts = apply(d, strategy());

        switch (strategy())
        {
        case MergeStrategy::DontMerge:
            ASSERT_EQ(conflicts.size(), 1u);
            EXPECT_EQ(conflicts[0].type, ConflictType::EditedRemoteDeleted);
            EXPECT_EQ(conflicts[0].description(), "deleted on the remote, and edited here and not added");
            EXPECT_EQ(content("old.txt"), "an edit");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), before);
            break;
        case MergeStrategy::KeepOurs:
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(content("old.txt"), "an edit");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), diskHash("old.txt"));
            break;
        case MergeStrategy::KeepTheirs:
            EXPECT_TRUE(conflicts.empty());
            EXPECT_FALSE(fs::exists(f.root / "old.txt"));
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), "<missing>");
            break;
        }
    }

    // The folder of the file goes with it, unless the file stays
    TEST_P(EditedFile, theRemoteDeletedItWithItsFolder)
    {
        edit("dir/gone.txt", "an edit");
        Delta d;
        d.removes.push_back(removed("dir/gone.txt"));
        d.removes.push_back(removed("dir"));

        const auto conflicts = apply(d, strategy());

        if (strategy() == MergeStrategy::KeepTheirs)
        {
            EXPECT_TRUE(conflicts.empty());
            EXPECT_FALSE(fs::exists(f.root / "dir"));
            return;
        }
        EXPECT_EQ(conflicts.size(), strategy() == MergeStrategy::DontMerge ? 1u : 0u);
        EXPECT_EQ(content("dir/gone.txt"), "an edit");
        EXPECT_NE(hashOf(f.db.get(), "dir"), "<missing>");
        EXPECT_NE(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
        if (strategy() == MergeStrategy::KeepOurs)
        {
            EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), diskHash("dir/gone.txt"));
        }
    }

    // Nobody has anything to settle: both have the same content
    TEST_P(EditedFile, itHasTheContentOfTheRemote)
    {
        edit("old.txt", "theirs");
        Delta d;
        d.adds.push_back(theirs("old.txt"));

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_EQ(content("old.txt"), "theirs");
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), diskHash("old.txt"));
    }

    // A pull that stopped on a conflict applied the file, and was not recorded: the next one
    // finds the file the remote has in the index, and the edit that came after it
    TEST_P(EditedFile, theIndexHasTheContentTheDeltaAddsAndTheFileWasEditedAfterIt)
    {
        const auto before = hashOf(f.db.get(), "old.txt");
        auto add = f.stage("old.txt", "old"); // what the index has
        add.baseHash = "the-hash-before-the-pull-that-stopped";
        edit("old.txt", "an edit");
        Delta d;
        d.adds.push_back(add);

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_EQ(content("old.txt"), "an edit");
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), before);
        EXPECT_TRUE(showsAsModified("old.txt")); // the edit was not hidden by the time of the index
    }

    TEST_P(EditedFile, aFileThatIsNotEditedIsAppliedAsBefore)
    {
        Delta d;
        d.adds.push_back(theirs("old.txt"));
        d.removes.push_back(removed("keep.txt"));

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_EQ(content("old.txt"), "theirs");
        EXPECT_FALSE(fs::exists(f.root / "keep.txt"));
    }

    // The delta makes a folder where the dataset has a file: P is a folder on the remote, with a
    // folder and a file in it
    struct FileInTheWayOfAFolder : LocalEditsBase<std::tuple<MergeStrategy, std::string>>
    {
        static constexpr const char *Path = "old.txt";

        MergeStrategy strategy() const { return std::get<0>(GetParam()); }
        const std::string &kind() const { return std::get<1>(GetParam()); }

        // The file at Path: edited and not added, edited and added, a file the index does not have
        // (a new place), or not edited (the delta removes it)
        std::string path() const { return kind() == "notInTheIndex" ? "mine.txt" : Path; }

        Delta delta()
        {
            if (kind() == "edited")
                edit(Path, "an edit");
            else if (kind() == "added")
            {
                writeFile(f.root / Path, "an edit, added");
                addToIndex(f.db.get(), {(f.root / Path).string()});
            }
            else if (kind() == "notInTheIndex")
                writeFile(f.root / path(), "mine");

            Delta d;
            if (kind() != "notInTheIndex")
                d.removes.push_back(RemoveAction(Path, kind() == "added" ? "the-hash-of-the-last-sync" : hashOf(f.db.get(), Path)));
            d.adds.push_back(AddAction(path(), "", d.removes.empty() ? std::nullopt : std::optional<std::string>(d.removes[0].hash)));
            d.adds.push_back(AddAction(path() + "/sub", ""));
            d.adds.push_back(f.stage(path() + "/sub/x.txt", "remote one"));
            return d;
        }
    };

    INSTANTIATE_TEST_SUITE_P(, FileInTheWayOfAFolder,
                             testing::Combine(testing::Values(MergeStrategy::DontMerge, MergeStrategy::KeepOurs,
                                                              MergeStrategy::KeepTheirs),
                                              testing::Values("edited", "added", "notInTheIndex", "notEdited")),
                             [](const auto &suite)
                             { return strategyName(std::get<0>(suite.param)) + "_" + std::get<1>(suite.param); });

    TEST_P(FileInTheWayOfAFolder, theStrategyDecides)
    {
        const auto d = delta();
        const bool kept = kind() != "notEdited";
        const auto mine = kind() == "edited" ? "an edit" : kind() == "added" ? "an edit, added" : "mine";

        std::vector<Conflict> conflicts;
        ASSERT_NO_THROW(conflicts = apply(d, strategy()));

        if (!kept || strategy() == MergeStrategy::KeepTheirs)
        {
            EXPECT_TRUE(conflicts.empty());
            EXPECT_TRUE(fs::is_directory(f.root / path()));
            EXPECT_EQ(content(path() + "/sub/x.txt"), "remote one");
            EXPECT_EQ(hashOf(f.db.get(), path()), "");
            EXPECT_NE(hashOf(f.db.get(), path() + "/sub/x.txt"), "<missing>");
            return;
        }

        // The file stays, and nothing of the folder is written below it
        EXPECT_EQ(content(path()), mine);
        EXPECT_FALSE(fs::exists(f.root / (path() + "/sub")));
        EXPECT_EQ(hashOf(f.db.get(), path() + "/sub/x.txt"), "<missing>");
        if (strategy() == MergeStrategy::DontMerge)
        {
            // One conflict for the path, whatever number of entries of the delta meet it
            ASSERT_EQ(conflicts.size(), 1u);
            EXPECT_EQ(conflicts[0].path, path());
            EXPECT_EQ(conflicts[0].type, ConflictType::LocalFileRemoteFolder);
            EXPECT_EQ(conflicts[0].description(), "a folder on the remote, and a file here");
        }
        else
        {
            // The index has the file as it is: the next push replaces the folder of the remote with it
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(hashOf(f.db.get(), path()), diskHash(path()));
        }
    }

    // The index has the folder, and the user made a file in its place
    TEST_P(EditedFile, aFolderTheUserReplacedByAFile)
    {
        fs::remove_all(f.root / "dir");
        writeFile(f.root / "dir", "a file");
        Delta d;
        d.adds.push_back(f.stage("dir/new.txt", "remote one"));

        std::vector<Conflict> conflicts;
        ASSERT_NO_THROW(conflicts = apply(d, strategy()));

        switch (strategy())
        {
        case MergeStrategy::DontMerge:
            ASSERT_EQ(conflicts.size(), 1u);
            EXPECT_EQ(conflicts[0].path, "dir");
            EXPECT_EQ(conflicts[0].type, ConflictType::LocalFileRemoteFolder);
            EXPECT_EQ(content("dir"), "a file");
            break;
        case MergeStrategy::KeepOurs:
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(content("dir"), "a file");
            EXPECT_EQ(hashOf(f.db.get(), "dir"), diskHash("dir"));
            // A file has no content below it: the entries of the folder go with it
            EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
            break;
        case MergeStrategy::KeepTheirs:
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(content("dir/new.txt"), "remote one");
            EXPECT_EQ(hashOf(f.db.get(), "dir"), "");
            EXPECT_NE(hashOf(f.db.get(), "dir/new.txt"), "<missing>");
            // The delta does not name it: still in the index, and not on the disk as the user left it. Out
            // of the index, the next push would delete it on the remote.
            EXPECT_NE(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
            EXPECT_FALSE(fs::exists(f.root / "dir" / "gone.txt"));
            break;
        }
    }

    // The index has the folder, and the user and the remote each made a file in its place. With `added`,
    // the index also has a file of the folder that the remote never had: its folder stays in the index.
    TEST_P(EditedFile, aFolderTheUserAndTheRemoteReplacedByAFile)
    {
        for (const bool added : {false, true})
        {
            SCOPED_TRACE(added);
            if (added)
            {
                writeFile(f.root / "dir" / "added.txt", "added");
                addToIndex(f.db.get(), {(f.root / "dir" / "added.txt").string()});
            }
            Delta d;
            d.removes.push_back(removed("dir/gone.txt"));
            d.removes.push_back(removed("dir"));
            d.adds.push_back(theirs("dir"));
            fs::remove_all(f.root / "dir");
            writeFile(f.root / "dir", "mine");

            std::vector<Conflict> conflicts;
            ASSERT_NO_THROW(conflicts = apply(d, strategy()));

            EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
            if (strategy() == MergeStrategy::DontMerge)
            {
                ASSERT_EQ(conflicts.size(), 1u);
                EXPECT_EQ(conflicts[0].path, "dir");
                EXPECT_EQ(content("dir"), "mine");
            }
            else
            {
                EXPECT_TRUE(conflicts.empty());
                EXPECT_EQ(content("dir"), strategy() == MergeStrategy::KeepOurs ? "mine" : "theirs");
                EXPECT_EQ(hashOf(f.db.get(), "dir"), diskHash("dir"));
                EXPECT_EQ(hashOf(f.db.get(), "dir/added.txt"), "<missing>");
            }

            fs::remove_all(f.root / "dir");
            if (getEntry(f.db.get(), "dir"))
                removeFromIndex(f.db.get(), {(f.root / "dir").string()});
            writeFile(f.root / "dir" / "gone.txt", "gone");
            addToIndex(f.db.get(), {(f.root / "dir").string()});
        }
    }

    TEST_P(EditedFile, aFolderTheUserAndTheRemoteReplacedByTheSameFile)
    {
        Delta d;
        d.removes.push_back(removed("dir/gone.txt"));
        d.removes.push_back(removed("dir"));
        d.adds.push_back(theirs("dir"));
        fs::remove_all(f.root / "dir");
        writeFile(f.root / "dir", "theirs");

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_EQ(content("dir"), "theirs");
        EXPECT_EQ(hashOf(f.db.get(), "dir"), diskHash("dir"));
    }

    // Both replaced the folder by a file, here in the index as well: the same file is nothing to settle
    TEST_P(EditedFile, aFolderTheIndexAndTheRemoteReplacedByTheSameFile)
    {
        Delta d;
        d.removes.push_back(removed("dir/gone.txt"));
        d.removes.push_back(removed("dir"));
        d.adds.push_back(theirs("dir"));
        fs::remove_all(f.root / "dir");
        removeFromIndex(f.db.get(), {(f.root / "dir").string()});
        writeFile(f.root / "dir", "theirs");
        addToIndex(f.db.get(), {(f.root / "dir").string()});

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_EQ(content("dir"), "theirs");
        EXPECT_EQ(hashOf(f.db.get(), "dir"), diskHash("dir"));
    }

    // The disk does not have the file the index has, and the remote has a folder of its name: the
    // version of the index counts, and nothing goes below it
    TEST_P(EditedFile, aFileOnlyTheIndexHasWhereTheRemoteMadeAFolder)
    {
        const auto base = hashOf(f.db.get(), "old.txt");
        writeFile(f.root / "old.txt", "an edit, added");
        addToIndex(f.db.get(), {(f.root / "old.txt").string()});
        const auto ours = hashOf(f.db.get(), "old.txt");
        fs::remove(f.root / "old.txt");
        Delta d;
        d.removes.push_back(RemoveAction("old.txt", base));
        d.adds.push_back(AddAction("old.txt", "", base));
        d.adds.push_back(f.stage("old.txt/x.txt", "remote one"));

        std::vector<Conflict> conflicts;
        ASSERT_NO_THROW(conflicts = apply(d, strategy()));

        if (strategy() == MergeStrategy::KeepTheirs)
        {
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(content("old.txt/x.txt"), "remote one");
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), "");
            return;
        }
        EXPECT_FALSE(fs::exists(f.root / "old.txt"));
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), ours);
        EXPECT_EQ(hashOf(f.db.get(), "old.txt/x.txt"), "<missing>");
        if (strategy() == MergeStrategy::DontMerge)
        {
            ASSERT_EQ(conflicts.size(), 1u);
            EXPECT_EQ(conflicts[0].path, "old.txt");
            EXPECT_EQ(conflicts[0].type, ConflictType::LocalFileRemoteFolder);
        }
        else
            EXPECT_TRUE(conflicts.empty());
    }

    // The disk does not have the folder, and the index has an addition in it: the remote made a file of it
    TEST_P(EditedFile, aFolderOnlyTheIndexHasWhereTheRemoteMadeAFile)
    {
        writeFile(f.root / "dir" / "added.txt", "added");
        addToIndex(f.db.get(), {(f.root / "dir" / "added.txt").string()});
        Delta d;
        d.removes.push_back(removed("dir/gone.txt"));
        d.removes.push_back(removed("dir"));
        d.adds.push_back(theirs("dir"));
        fs::remove_all(f.root / "dir");

        const auto conflicts = apply(d, strategy());

        if (strategy() == MergeStrategy::KeepTheirs)
        {
            EXPECT_EQ(content("dir"), "theirs");
            EXPECT_EQ(hashOf(f.db.get(), "dir"), diskHash("dir"));
            EXPECT_EQ(hashOf(f.db.get(), "dir/added.txt"), "<missing>");
            return;
        }
        EXPECT_EQ(conflicts.size(), strategy() == MergeStrategy::DontMerge ? 1u : 0u);
        EXPECT_EQ(hashOf(f.db.get(), "dir"), "");
        EXPECT_NE(hashOf(f.db.get(), "dir/added.txt"), "<missing>");
        EXPECT_FALSE(fs::exists(f.root / "dir"));
    }

    // The user made a folder of a file that was changed and added, and the remote deleted the file: what is
    // kept is the folder, so the index has no file there that the next push could not send
    TEST_P(EditedFile, aFolderInThePlaceOfAnAddedFileTheRemoteDeleted)
    {
        Delta d;
        d.removes.push_back(removed("old.txt"));
        writeFile(f.root / "old.txt", "an edit, added");
        addToIndex(f.db.get(), {(f.root / "old.txt").string()});
        fs::remove(f.root / "old.txt");
        writeFile(f.root / "old.txt" / "mine.txt", "mine");

        const auto conflicts = apply(d, strategy());

        EXPECT_EQ(content("old.txt/mine.txt"), "mine");
        EXPECT_EQ(conflicts.size(), strategy() == MergeStrategy::DontMerge ? 1u : 0u);
        if (strategy() != MergeStrategy::DontMerge)
        {
            EXPECT_EQ(hashOf(f.db.get(), "old.txt"), strategy() == MergeStrategy::KeepOurs ? "" : "<missing>");
        }
    }

    // A new name that is the old file until it goes, as a name that differs by its case is on a file system
    // that ignores the case (here a link): what was read of it before is not there any more
    TEST_P(EditedFile, aNewNameOfTheFileTheRemoteRenamed)
    {
#ifdef _WIN32
        GTEST_SKIP() << "symbolic links";
#else
        fs::create_symlink("old.txt", f.root / "Old.txt");
        Delta d;
        d.removes.push_back(removed("old.txt"));
        d.adds.push_back(f.stage("Old.txt", "renamed, and changed"));

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_FALSE(fs::exists(f.root / "old.txt"));
        EXPECT_EQ(content("Old.txt"), "renamed, and changed");
        EXPECT_EQ(hashOf(f.db.get(), "Old.txt"), diskHash("Old.txt"));
#endif
    }

    // A file that is edited after it was read, here as soon as the first file goes, is not removed: it was
    // not told from the one the delta removes. Its entry and its folders stay with it.
    TEST_P(EditedFile, aFileEditedWhileTheRemovesApplyStays)
    {
        Delta d;
        d.removes.push_back(removed("old.txt"));
        d.removes.push_back(removed("keep.txt"));
        d.removes.push_back(removed("dir/gone.txt"));
        d.removes.push_back(removed("dir"));
        const auto keepHash = hashOf(f.db.get(), "keep.txt");
        LineHook hook([this](const std::string &line)
                      {
                          if (line != "D\told.txt") return;
                          edit("keep.txt", "an edit");
                          edit("dir/gone.txt", "an edit too"); });
        std::ostream hooked(&hook);

        const auto conflicts = apply(d, strategy(), json::array(), &hooked);

        ASSERT_EQ(conflicts.size(), 2u);
        for (const auto &conflict : conflicts)
            EXPECT_EQ(conflict.type, ConflictType::ChangedWhileApplying) << conflict.path;
        EXPECT_EQ(content("keep.txt"), "an edit");
        EXPECT_EQ(content("dir/gone.txt"), "an edit too");
        EXPECT_EQ(hashOf(f.db.get(), "keep.txt"), keepHash);
        EXPECT_EQ(hashOf(f.db.get(), "dir"), "");
        EXPECT_NE(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
        EXPECT_TRUE(showsAsModified("keep.txt"));
        EXPECT_FALSE(fs::exists(f.root / "old.txt"));
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), "<missing>");
    }

    // One that is not in the index goes when its content is the one the remote deleted, as it is now
    TEST_P(EditedFile, aFileThatIsNotInTheIndexAndIsEditedWhileTheRemovesApplyStays)
    {
        Delta d;
        d.removes.push_back(removed("old.txt"));
        d.removes.push_back(removed("keep.txt"));
        removeFromIndex(f.db.get(), {(f.root / "keep.txt").string()});
        LineHook hook([this](const std::string &line)
                      { if (line == "D\told.txt") writeFile(f.root / "keep.txt", "an edit"); });
        std::ostream hooked(&hook);

        EXPECT_TRUE(apply(d, strategy(), json::array(), &hooked).empty());

        EXPECT_EQ(content("keep.txt"), "an edit");
    }

    // The same before a file is replaced, and before a file that was not there is
    TEST_P(EditedFile, aFileEditedWhileTheRemovesApplyIsNotReplaced)
    {
        Delta d;
        d.removes.push_back(removed("old.txt"));
        d.adds.push_back(theirs("keep.txt"));
        d.adds.push_back(f.stage("new.txt", "theirs"));
        LineHook hook([this](const std::string &line)
                      {
                          if (line != "D\told.txt") return;
                          edit("keep.txt", "an edit");
                          writeFile(f.root / "new.txt", "mine"); });
        std::ostream hooked(&hook);

        const auto conflicts = apply(d, strategy(), json::array(), &hooked);

        EXPECT_EQ(content("keep.txt"), "an edit");
        EXPECT_EQ(content("new.txt"), "mine");
        if (strategy() == MergeStrategy::KeepOurs)
        {
            EXPECT_TRUE(conflicts.empty());
            EXPECT_EQ(hashOf(f.db.get(), "keep.txt"), diskHash("keep.txt"));
            EXPECT_EQ(hashOf(f.db.get(), "new.txt"), diskHash("new.txt"));
            return;
        }
        ASSERT_EQ(conflicts.size(), 2u);
        const bool asked = strategy() == MergeStrategy::DontMerge;
        EXPECT_EQ(conflicts[0].type, asked ? ConflictType::EditedRemoteChanged : ConflictType::ChangedWhileApplying);
        EXPECT_EQ(conflicts[1].type, asked ? ConflictType::UnindexedLocal : ConflictType::ChangedWhileApplying);
    }

    // The metadata of a path that no entry has is not restored: a push does not carry it, so the
    // dataset would not match the Registry again
    TEST_P(EditedFile, theMetadataOfWhatWasNotAddedIsNotRestored)
    {
        edit("old.txt", "an edit");
        Delta d;
        d.removes.push_back(removed("old.txt"));
        d.adds.push_back(AddAction("old.txt", "", hashOf(f.db.get(), "old.txt")));
        d.adds.push_back(f.stage("old.txt/x.txt", "remote one"));
        d.metaAdds.push_back("remote-meta");
        const json dump = json::array({{{"id", "remote-meta"}, {"path", "old.txt/x.txt"}, {"key", "notes"},
                                        {"data", "\"x\""}, {"mtime", 1}}});

        ASSERT_NO_THROW(apply(d, strategy(), dump));

        auto q = f.db->query("SELECT COUNT(*) FROM entries_meta WHERE path = 'old.txt/x.txt'");
        ASSERT_TRUE(q->fetch());
        EXPECT_EQ(q->getInt(0), strategy() == MergeStrategy::KeepTheirs ? 1 : 0);
    }

    // The metadata of a file the remote deleted goes with it, but not when the file stays
    TEST_P(EditedFile, theMetadataOfAFileThatStaysStays)
    {
        const auto meta = f.db->getMetaManager()->add("notes", "\"mine\"", "old.txt", f.root.string());
        edit("old.txt", "an edit");
        Delta d;
        d.removes.push_back(removed("old.txt"));
        d.metaRemoves.push_back(meta["id"].get<std::string>());

        apply(d, strategy());

        auto q = f.db->query("SELECT COUNT(*) FROM entries_meta WHERE path = 'old.txt'");
        ASSERT_TRUE(q->fetch());
        EXPECT_EQ(q->getInt(0), strategy() == MergeStrategy::KeepTheirs ? 0 : 1);
    }

    // Between the move of a file of the delta and its indexing: the content is told from the delta's
    TEST_P(EditedFile, anAppliedFileEditedBeforeItIsIndexedShowsTheEdit)
    {
        // The delta makes a folder of old.txt: the line that says it goes comes after a.txt is in its place
        Delta d;
        d.adds.push_back(f.stage("a.txt", "theirs"));
        d.adds.push_back(f.stage("old.txt/x", "x"));
        bool edited = false;
        LineHook hook([&](const std::string &line)
                      {
                          if (edited || line != "D\told.txt")
                              return;
                          ASSERT_EQ(content("a.txt"), "theirs");
                          editLater("a.txt", "EDITED"); // the same size
                          edited = true;
                      });
        std::ostream hooked(&hook);

        apply(d, strategy(), json::array(), &hooked);

        // The other strategies keep old.txt
        ASSERT_EQ(edited, strategy() == MergeStrategy::KeepTheirs);
        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), diskHash("a.txt"));
    }

    // After its indexing: the time the index has is not put on the edit, which would hide it
    TEST_P(EditedFile, anAppliedFileEditedAfterItIsIndexedShowsAsModified)
    {
        Delta d;
        d.adds.push_back(theirs("old.txt"));
        bool edited = false;
        LineHook hook([&](const std::string &line)
                      {
                          if (line != "U\told.txt")
                              return;
                          editLater("old.txt", "EDITED");
                          edited = true;
                      });
        std::ostream hooked(&hook);

        EXPECT_TRUE(apply(d, strategy(), json::array(), &hooked).empty());

        ASSERT_TRUE(edited);
        EXPECT_EQ(content("old.txt"), "EDITED");
        EXPECT_TRUE(showsAsModified("old.txt"));
    }

    // The index has the content already (a pull that stopped, the file deleted since): the row is not
    // written, and the file gets its time, or every check of it would read it
    TEST_P(EditedFile, anAppliedFileTheIndexHasAlreadyGetsItsTime)
    {
        fs::remove(f.root / "old.txt");
        fs::remove(f.root / "keep.txt");
        Delta d;
        d.adds.push_back(theirs("keep.txt", "keep"));
        d.adds.push_back(theirs("old.txt", "old"));
        for (const std::string rel : {"keep.txt", "old.txt"})
        {
            io::Path staged(f.source / rel);
            staged.setModifiedTimePrecise(staged.getModifiedTimePrecise() - 1000.5);
        }
        // One that is linked to another file is copied: the other one keeps its time
        const auto other = f.source.parent_path() / "other";
        fs::create_hard_link(f.source / "keep.txt", other);
        const auto otherTime = io::Path(other).getModifiedTimePrecise();

        EXPECT_TRUE(apply(d, strategy()).empty());

        EXPECT_EQ(io::Path(other).getModifiedTimePrecise(), otherTime);
        for (const std::string rel : {"keep.txt", "old.txt"})
            EXPECT_TRUE(io::sameModifiedTime(storedMtime(rel), io::Path(f.root / rel).getModifiedTimePrecise())) << rel;
    }

    // A .prj gives a drawing next to it its projection, so the drawing is parsed again with it, and its
    // content is not read: an edit of it that was not added stays one
    struct EditedDrawing : EditedFile
    {
        // A DXF with one point at UTM coordinates of zone 32N, and a comment that tells one from another
        static std::string drawing(const std::string &comment)
        {
            return "999\n" + comment + "\n0\nSECTION\n2\nHEADER\n0\nENDSEC\n0\nSECTION\n2\nENTITIES\n0\nPOINT\n8\n0\n"
                   "10\n500000.0\n20\n5000000.0\n30\n0.0\n0\nENDSEC\n0\nEOF\n";
        }

        std::string crsSource() const
        {
            return getEntry(f.db.get(), "d.dxf")->properties["vector"]["crs"]["source"].get<std::string>();
        }

        void SetUp() override
        {
            writeFile(f.root / "d.dxf", drawing("base"));
            addToIndex(f.db.get(), {(f.root / "d.dxf").string()});
        }

        void expectTheEditStays()
        {
            EXPECT_TRUE(showsAsModified("d.dxf"));
            Delta d;
            d.adds.push_back(theirs("d.dxf", drawing("theirs")));
            expectTheEditCountsIn(d);
        }

        void expectTheEditCountsIn(const Delta &d)
        {
            const auto conflicts = apply(d, strategy());
            EXPECT_EQ(conflicts.size(), strategy() == MergeStrategy::DontMerge ? 1u : 0u);
            EXPECT_EQ(content("d.dxf"), drawing(strategy() == MergeStrategy::KeepTheirs ? "theirs" : "an edit"));
            if (strategy() == MergeStrategy::KeepOurs)
            {
                EXPECT_EQ(hashOf(f.db.get(), "d.dxf"), diskHash("d.dxf"));
            }
        }
    };

    INSTANTIATE_TEST_SUITE_P(, EditedDrawing,
                             testing::Values(MergeStrategy::DontMerge, MergeStrategy::KeepOurs, MergeStrategy::KeepTheirs),
                             [](const auto &suite) { return strategyName(suite.param); });

    TEST_P(EditedDrawing, isNotHiddenByAPullThatAddsItsPrj)
    {
        edit("d.dxf", drawing("an edit"));
        Delta d;
        d.adds.push_back(f.stage("d.prj", cad::prjContent("EPSG:32632")));

        EXPECT_TRUE(apply(d, strategy()).empty());

        ASSERT_EQ(crsSource(), "prj") << "the drawing was not parsed again";
        expectTheEditStays();
    }

    TEST_P(EditedDrawing, isNotHiddenByAPullThatRemovesItsPrjAndChangesIt)
    {
        writeFile(f.root / "d.prj", cad::prjContent("EPSG:32632"));
        addToIndex(f.db.get(), {(f.root / "d.prj").string()});
        ASSERT_EQ(crsSource(), "prj");
        edit("d.dxf", drawing("an edit"));
        Delta d;
        d.removes.push_back(removed("d.prj"));
        d.adds.push_back(theirs("d.dxf", drawing("theirs")));

        expectTheEditCountsIn(d);
    }

    TEST_P(EditedDrawing, isNotHiddenByThePullAfterTheOneThatRemovesItsPrj)
    {
        writeFile(f.root / "d.prj", cad::prjContent("EPSG:32632"));
        addToIndex(f.db.get(), {(f.root / "d.prj").string()});
        edit("d.dxf", drawing("an edit"));
        Delta d;
        d.removes.push_back(removed("d.prj"));

        EXPECT_TRUE(apply(d, strategy()).empty());

        ASSERT_EQ(crsSource(), "none") << "the drawing was not parsed again";
        expectTheEditStays();
    }

    // The files the delta touches are read before anything changes
    TEST_P(EditedFile, aFileThatCannotBeReadChangesNothing)
    {
#ifdef _WIN32
        GTEST_SKIP() << "permissions";
#else
        edit("old.txt", "an edit");
        Delta d;
        d.adds.push_back(theirs("old.txt"));
        d.adds.push_back(f.stage("new.txt", "new"));
        d.removes.push_back(removed("keep.txt"));
        fs::permissions(f.root / "old.txt", fs::perms::none);
        if (std::ifstream(f.root / "old.txt").good())
        {
            fs::permissions(f.root / "old.txt", fs::perms::owner_all);
            GTEST_SKIP() << "the file can be read in spite of its permissions (root)";
        }

        EXPECT_ANY_THROW(apply(d, strategy()));

        fs::permissions(f.root / "old.txt", fs::perms::owner_all);
        EXPECT_TRUE(fs::exists(f.source / "new.txt"));
        EXPECT_FALSE(fs::exists(f.root / "new.txt"));
        EXPECT_EQ(hashOf(f.db.get(), "new.txt"), "<missing>");
        EXPECT_TRUE(fs::exists(f.root / "keep.txt"));
        EXPECT_NE(hashOf(f.db.get(), "keep.txt"), "<missing>");
        EXPECT_EQ(content("old.txt"), "an edit");
#endif
    }

#ifdef __linux__
    // The edited file is read once to be told from the index, and not again to be added: with the size
    // and the time it had when it was read, the index trusts the hash
    TEST(ApplyDelta, aKeptFileIsReadOnce)
    {
        constexpr size_t kFileSize = 8 * 1024 * 1024;
        Fixture f(TEST_NAME);
        writeFile(f.root / "big.bin", std::string(kFileSize, 'a'));
        addToIndex(f.db.get(), {(f.root / "big.bin").string()});
        const auto base = hashOf(f.db.get(), "big.bin");
        double stored = 0;
        {
            auto q = f.db->query("SELECT mtime FROM entries WHERE path = 'big.bin'");
            ASSERT_TRUE(q->fetch());
            stored = q->getDouble(0);
        }
        writeFile(f.root / "big.bin", std::string(kFileSize, 'b'));
        io::Path(f.root / "big.bin").setModifiedTimePrecise(stored + (stored - std::floor(stored) < 0.5 ? 0.25 : -0.25));

        Delta d;
        d.adds.push_back(f.stage("big.bin", "theirs"));
        d.adds.back().baseHash = base;
        DeltaApplication application;
        application.sourcePath = f.source;
        application.mergeStrategy = MergeStrategy::KeepOurs;
        application.protectLocalFiles = true;
        application.verifyHashes = false;
        std::ostringstream out;

        const auto before = bytesReadByProcess();
        EXPECT_TRUE(applyDelta(d, f.db.get(), application, out).empty());
        const auto read = bytesReadByProcess() - before;

        EXPECT_GE(read, kFileSize) << "the edited file is hashed";
        EXPECT_LT(read, kFileSize + kFileSize / 2) << "the edited file was read more than once: " << read;
        EXPECT_EQ(hashOf(f.db.get(), "big.bin"), Hash::fileSHA256((f.root / "big.bin").string()));
    }
    // The index time tells a file that was not touched: it is not read
    TEST(ApplyDelta, aFileWithTheModifiedTimeOfTheIndexIsNotRead)
    {
        constexpr size_t kFileSize = 8 * 1024 * 1024;
        Fixture f(TEST_NAME);
        writeFile(f.root / "big.bin", std::string(kFileSize, 'a'));
        addToIndex(f.db.get(), {(f.root / "big.bin").string()});
        auto add = f.stage("big.bin", "theirs");
        add.baseHash = hashOf(f.db.get(), "big.bin");
        Delta d;
        d.adds.push_back(add);
        d.removes.push_back(RemoveAction("keep.txt", hashOf(f.db.get(), "keep.txt")));
        DeltaApplication application;
        application.sourcePath = f.source;
        application.mergeStrategy = MergeStrategy::DontMerge;
        application.protectLocalFiles = true;
        application.verifyHashes = false;
        std::ostringstream out;

        const auto before = bytesReadByProcess();
        EXPECT_TRUE(applyDelta(d, f.db.get(), application, out).empty());
        const auto read = bytesReadByProcess() - before;

        EXPECT_EQ(readFile(f.root / "big.bin"), "theirs");
        EXPECT_LT(read, kFileSize / 2) << "a file with the time of its row was read: " << read;
    }
#endif

    // ------------------------------------------------------------------ every state of one path (a pull)

    // What one side has at the path "p", by path: the content of a file, nothing for a folder
    using PathState = std::map<std::string, std::optional<std::string>>;

    const std::vector<std::pair<std::string, PathState>> &pathStates()
    {
        static const std::vector<std::pair<std::string, PathState>> states = {
            {"absent", {}},
            {"fileA", {{"p", "A"}}},
            {"fileB", {{"p", "B"}}},
            {"emptyFolder", {{"p", std::nullopt}}},
            {"folderC", {{"p", std::nullopt}, {"p/x", "C"}}},
            {"folderD", {{"p", std::nullopt}, {"p/x", "D"}}},
            {"folderCE", {{"p", std::nullopt}, {"p/x", "C"}, {"p/y", "E"}}},
        };
        return states;
    }

    // The states of the disk: those, and an edit of each file with a content that nobody else has
    const std::vector<std::pair<std::string, PathState>> &diskStates()
    {
        static const auto states = []
        {
            auto all = pathStates();
            all.push_back({"fileF", {{"p", "F"}}});
            all.push_back({"folderF", {{"p", std::nullopt}, {"p/x", "F"}}});
            return all;
        }();
        return states;
    }

    json stampOf(const PathState &state)
    {
        json stamp{{"entries", json::array()}, {"meta", json::array()}};
        for (const auto &[path, content] : state)
            stamp["entries"].push_back(json::object({{path, content ? Hash::strSHA256(*content) : ""}}));
        return stamp;
    }

    void writeState(const fs::path &root, const PathState &state)
    {
        fs::remove_all(root / "p");
        for (const auto &[path, content] : state)
            if (content)
                writeFile(root / path, *content);
            else
                fs::create_directories(root / path);
    }

    PathState readState(const fs::path &root)
    {
        PathState state;
        if (!fs::exists(root / "p"))
            return state;
        state["p"] = fs::is_directory(root / "p") ? std::nullopt : std::optional<std::string>(readFile(root / "p"));
        if (!state["p"])
            for (const auto &entry : fs::recursive_directory_iterator(root / "p"))
                state[fs::relative(entry.path(), root).generic_string()] =
                    entry.is_directory() ? std::nullopt : std::optional<std::string>(readFile(entry.path()));
        return state;
    }

    // A dataset that is put in a state again and again
    struct ModelDataset : IndexFixture
    {
        ModelDataset(const std::string &name, const std::string &folder, bool recreate)
            : IndexFixture(name, folder, recreate)
        {
            db->exec("PRAGMA synchronous=OFF");
        }

        void reset(const PathState &index, const PathState &disk)
        {
            db->exec("DELETE FROM entries");
            writeState(root, index);
            if (!index.empty())
                addToIndex(db.get(), {(root / "p").string()});
            if (disk == index)
                return;
            writeState(root, disk);
            // Not the time of the index, however fast this is
            for (const auto &[path, content] : disk)
                if (content)
                {
                    io::Path file(root / path);
                    file.setModifiedTimePrecise(file.getModifiedTimePrecise() - 10.25);
                }
        }
    };

    struct EveryStateOfAPath : testing::TestWithParam<size_t>
    {
        // A parameterized name has a "/", which is no folder name
        static std::string areaName()
        {
            auto name = TEST_NAME;
            std::replace(name.begin(), name.end(), '/', '-');
            return name;
        }

        ModelDataset local{areaName(), "local", true};
        ModelDataset remote{areaName(), "remote", false};
        std::vector<std::string> failures;
        std::string scenario;
        size_t editsChecked = 0;

        void fail(const std::string &what) { failures.push_back(scenario + ": " + what); }

        // Applies `d`; `stage` writes the files it adds in the folder it is given
        static std::vector<Conflict> apply(ModelDataset &dataset, const Delta &d, MergeStrategy strategy, bool protect,
                                           const std::function<void(const fs::path &)> &stage)
        {
            DeltaApplication application;
            application.sourcePath = dataset.root / ".ddb" / "tmp" / "model";
            application.mergeStrategy = strategy;
            application.protectLocalFiles = protect;
            fs::remove_all(application.sourcePath);
            fs::create_directories(application.sourcePath);
            stage(application.sourcePath);
            std::ostringstream out;
            return applyDelta(d, dataset.db.get(), application, out);
        }

        // A pull; nothing when it threw (an exception nobody expects is a failure)
        std::optional<std::vector<Conflict>> pull(const Delta &d, MergeStrategy strategy, const PathState &theirs)
        {
            try
            {
                return apply(local, d, strategy, true, [&](const fs::path &folder)
                             {
                                 for (const auto &add : d.adds)
                                     if (!add.isDirectory())
                                         writeFile(folder / add.path, *theirs.at(add.path));
                             });
            }
            catch (const std::exception &e)
            {
                const auto left = readState(local.root);
                const bool folderWithFiles = std::any_of(left.begin(), left.end(), [](const auto &entry)
                                                         { return entry.first != "p" && entry.second; });
                const bool fileOverIt = folderWithFiles && theirs.contains("p") && theirs.at("p");
                if (strategy != MergeStrategy::KeepTheirs || !fileOverIt ||
                    std::string(e.what()).find("Cannot replace the folder p with a file") == std::string::npos)
                    fail(std::string("threw ") + e.what());
                return std::nullopt;
            }
        }

        // What is on the disk only, and was there before the pull, is there after it
        void expectNothingLost(const PathState &before, const PathState &base, const PathState &theirs)
        {
            std::set<std::string> elsewhere;
            for (const auto &state : {base, theirs})
                for (const auto &[path, content] : state)
                    if (content)
                        elsewhere.insert(*content);
            const auto after = readState(local.root);
            for (const auto &[path, content] : before)
                if (content && !elsewhere.contains(*content))
                {
                    const auto it = after.find(path);
                    if (it == after.end() || it->second != content)
                        fail("the content " + *content + " of " + path + " is lost");
                }
        }

        // What the local dataset has before a pull: the index (path -> hash) and the disk
        struct Local
        {
            std::map<std::string, std::string> index;
            PathState disk;
        };

        Local readLocal() const
        {
            Local state{{}, readState(local.root)};
            const auto stamp = local.db->getStamp();
            for (const auto &entry : stamp["entries"])
                for (const auto &[path, hash] : entry.items())
                    state.index[path] = hash.get<std::string>();
            return state;
        }

        static std::optional<std::string> contentAt(const PathState &state, const std::string &path)
        {
            const auto it = state.find(path);
            return it == state.end() ? std::nullopt : it->second;
        }

        static std::string hashAt(const std::map<std::string, std::string> &index, const std::string &path)
        {
            const auto it = index.find(path);
            return it == index.end() ? "<missing>" : it->second;
        }

        // A push of the local dataset, over what the remote has. It sends the bytes the disk has where the
        // index has the files: one that has others is not pushed, and only what the user changed on the
        // disk before the pull, and the pull left as it was, may be so.
        void expectPushable(const PathState &theirs, const Local &before)
        {
            remote.reset(theirs, theirs);
            const auto d = getDelta(local.db->getStamp(), remote.db->getStamp());
            const auto now = readLocal();
            bool sendable = true;
            for (const auto &add : d.adds)
            {
                const auto content = contentAt(now.disk, add.path);
                if (add.isDirectory() || (content && Hash::strSHA256(*content) == add.hash))
                    continue;
                sendable = false;
                if (hashAt(before.index, add.path) != add.hash || contentAt(before.disk, add.path) != content)
                    fail("the pull left " + add.path + " with other content in the index than on the disk");
            }
            if (!sendable)
                return;
            try
            {
                const auto conflicts = apply(remote, d, MergeStrategy::KeepTheirs, false, [&](const fs::path &folder)
                                             {
                                                 for (const auto &add : d.adds)
                                                     if (!add.isDirectory())
                                                         writeFile(folder / add.path, readFile(local.root / add.path));
                                             });
                if (!conflicts.empty())
                    fail("the push has conflicts");
                if (remote.db->getStampChecksum() != local.db->getStampChecksum())
                    fail("the push gives " + remote.db->getStamp()["entries"].dump() + ", not " +
                         local.db->getStamp()["entries"].dump());
            }
            catch (const std::exception &e)
            {
                fail(std::string("the push threw ") + e.what() + " for the index " +
                     local.db->getStamp()["entries"].dump());
            }
        }

        // The files that were edited and not added, with a content of their own, that the remote changed:
        // a conflict, or kept as they are and in the index so
        void expectEditsCount(const Delta &d, MergeStrategy strategy, const PathState &base, const PathState &theirs,
                              const Local &before, const std::vector<Conflict> &conflicts)
        {
            for (const auto &add : d.adds)
            {
                const auto content = contentAt(before.disk, add.path);
                const auto indexed = hashAt(before.index, add.path);
                if (add.isDirectory() || !content || indexed.empty() || indexed == "<missing>" ||
                    Hash::strSHA256(*content) == indexed || content == contentAt(base, add.path) ||
                    content == contentAt(theirs, add.path) || indexed == add.hash)
                    continue;
                editsChecked++;
                const bool reported = std::any_of(conflicts.begin(), conflicts.end(), [&](const Conflict &conflict)
                                                  { return conflict.path == add.path; });
                if (strategy == MergeStrategy::DontMerge && !reported)
                    fail("no conflict for the edit of " + add.path);
                if (strategy == MergeStrategy::KeepOurs)
                {
                    const auto now = readLocal();
                    if (contentAt(now.disk, add.path) != content || hashAt(now.index, add.path) != Hash::strSHA256(*content))
                        fail("the edit of " + add.path + " is not kept in the index as it is on the disk");
                }
            }
        }

        void checkPull(const Delta &d, MergeStrategy strategy, const PathState &base, const PathState &theirs)
        {
            const auto before = readLocal();
            const auto conflicts = pull(d, strategy, theirs);
            if (strategy != MergeStrategy::KeepTheirs)
                expectNothingLost(before.disk, base, theirs);
            if (!conflicts)
                return;
            if (strategy != MergeStrategy::DontMerge && !conflicts->empty())
                fail("a conflict with a strategy");
            expectEditsCount(d, strategy, base, theirs, before, *conflicts);
            if (conflicts->empty())
                expectPushable(theirs, before);

            if (strategy != MergeStrategy::KeepTheirs)
                return;
            // Theirs is here, but for an edit of what the index has from them already
            for (const auto &add : d.adds)
                if (hashOf(local.db.get(), add.path) != add.hash)
                    fail("the index does not have " + add.path + " of the remote");
                else if (hashAt(before.index, add.path) != add.hash &&
                         (add.isDirectory() ? !fs::is_directory(local.root / add.path)
                                            : Hash::fileSHA256((local.root / add.path).string()) != add.hash))
                    fail("the disk does not have " + add.path + " of the remote");
        }
    };

    INSTANTIATE_TEST_SUITE_P(, EveryStateOfAPath, testing::Range<size_t>(0, pathStates().size()),
                             [](const auto &suite) { return "Base_" + pathStates()[suite.param].first; });

    // For every state of the last sync, the remote, the index and the disk, and every strategy:
    //  - without KeepTheirs, no content that is on the disk only is lost;
    //  - no exception but the one of KeepTheirs for a folder with files where the remote has a file;
    //  - a pull reports a conflict for an edit, that was not added, of a file the remote changed; KeepOurs
    //    leaves the edit, and the index has it;
    //  - after a pull with no conflict, a push sends what the disk has, applies to the remote and gives it
    //    the index of the dataset, but for what the user changed on the disk only and the pull left;
    //  - with KeepTheirs, what the remote added or changed is here;
    //  - a dataset that did not change since the last sync becomes what the remote is.
    // A pull that stops on a conflict is settled by each strategy, from what it left.
    TEST_P(EveryStateOfAPath, isPulledAndPushed)
    {
        const auto &[baseName, base] = pathStates()[GetParam()];
        for (const auto &[remoteName, theirs] : pathStates())
        {
            const auto d = getDelta(stampOf(theirs), stampOf(base));
            if (d.empty())
                continue;
            for (const auto &[indexName, index] : pathStates())
                for (const auto &[diskName, disk] : diskStates())
                    for (const auto strategy : {MergeStrategy::DontMerge, MergeStrategy::KeepOurs, MergeStrategy::KeepTheirs})
                    {
                        const auto names = "base " + baseName + ", remote " + remoteName + ", index " + indexName +
                                           ", disk " + diskName + ", ";
                        scenario = names + strategyName(strategy);
                        local.reset(index, disk);
                        checkPull(d, strategy, base, theirs);
                        if (index == base && disk == base && readState(local.root) != theirs)
                            fail("the disk is not what the remote is");

                        if (strategy == MergeStrategy::DontMerge)
                            continue;
                        scenario = names + "DontMerge, then " + strategyName(strategy);
                        local.reset(index, disk);
                        const auto conflicts = pull(d, MergeStrategy::DontMerge, theirs);
                        if (conflicts && !conflicts->empty())
                            checkPull(d, strategy, base, theirs);
                    }
        }

        std::string report;
        for (size_t i = 0; i < std::min<size_t>(failures.size(), 40); i++)
            report += failures[i] + "\n";
        EXPECT_TRUE(failures.empty()) << failures.size() << " failures\n" << report;
        EXPECT_GT(editsChecked, 0u);
    }

    // ------------------------------------------------------------------ not a pull (DDBApplyDelta)

    // The index alone decides, as before: a file edited and not added is replaced and removed
    TEST(ApplyDelta, withoutProtectingLocalFilesTheIndexDecides)
    {
        Fixture f(TEST_NAME);
        const auto base = hashOf(f.db.get(), "old.txt");
        writeFile(f.root / "old.txt", "an edit");
        writeFile(f.root / "keep.txt", "an edit");
        auto add = f.stage("old.txt", "theirs");
        add.baseHash = base;
        Delta d;
        d.adds.push_back(add);
        d.removes.push_back(RemoveAction("keep.txt", hashOf(f.db.get(), "keep.txt")));

        EXPECT_TRUE(f.apply(d, MergeStrategy::DontMerge).empty());

        EXPECT_EQ(readFile(f.root / "old.txt"), "theirs");
        EXPECT_FALSE(fs::exists(f.root / "keep.txt"));
    }

    // The array DDBApplyDelta returns has the path of each entry of the delta that is a conflict
    TEST(ApplyDelta, withoutProtectingLocalFilesEachEntryIsAConflict)
    {
        Fixture f(TEST_NAME);
        Delta d;
        d.removes.push_back(RemoveAction("old.txt", "the-hash-of-another-version"));
        d.adds.push_back(AddAction("old.txt", "", "the-hash-of-another-version"));

        EXPECT_EQ(json(f.apply(d, MergeStrategy::DontMerge)), json::array({"old.txt", "old.txt"}));
    }

    // Only what the delta applied gets the time of the index: the file that was kept shows as edited
    TEST(ApplyDelta, aFileTheStrategyKeptKeepsItsModifiedTime)
    {
        Fixture f(TEST_NAME);
        double stored = 0;
        {
            auto q = f.db->query("SELECT mtime FROM entries WHERE path = 'old.txt'");
            ASSERT_TRUE(q->fetch());
            stored = q->getDouble(0);
        }
        writeFile(f.root / "old.txt", "an edit");
        io::Path(f.root / "old.txt").setModifiedTimePrecise(stored + (stored - std::floor(stored) < 0.5 ? 0.25 : -0.25));
        auto add = f.stage("old.txt", "theirs");
        add.baseHash = "the-hash-of-another-version"; // both sides changed it: kept
        Delta d;
        d.adds.push_back(add);
        d.adds.push_back(f.stage("new.txt", "new"));

        EXPECT_TRUE(f.apply(d, MergeStrategy::KeepOurs).empty());

        EXPECT_EQ(readFile(f.root / "old.txt"), "an edit");
        FileStatus status = NotIndexed;
        statusIndex(f.db.get(), [&status](const FileStatus s, const std::string &file)
                    { if (file == "old.txt") status = s; });
        EXPECT_EQ(status, Modified);
    }

    // An entry the disk does not have is no reason to stop
    TEST(ApplyDelta, aFileThatIsNotOnTheDiskDoesNotStopTheModifiedTimes)
    {
        Fixture f(TEST_NAME);
        fs::remove(f.root / "keep.txt");
        auto add = f.stage("keep.txt", "theirs");
        add.baseHash = "the-hash-of-another-version"; // kept, and not restored
        Delta d;
        d.adds.push_back(add);
        d.adds.push_back(f.stage("new.txt", "new"));

        EXPECT_NO_THROW(f.apply(d, MergeStrategy::KeepOurs));

        EXPECT_FALSE(fs::exists(f.root / "keep.txt"));
        EXPECT_EQ(readFile(f.root / "new.txt"), "new");
    }

    TEST(RemoveFromIndex, oneTransaction)
    {
        // A path without entries rolls back the removal of the paths before it
        Fixture f(TEST_NAME);
        std::vector<std::string> removed;
        EXPECT_THROW(removeFromIndex(f.db.get(), {(f.root / "keep.txt").string(), (f.root / "missing.txt").string()},
                                     [&removed](const std::string &p)
                                     { removed.push_back(p); }),
                     FSException);
        EXPECT_NE(hashOf(f.db.get(), "keep.txt"), "<missing>");
        EXPECT_TRUE(removed.empty()) << "a rolled-back removal was reported";

        removeFromIndex(f.db.get(), {(f.root / "keep.txt").string(), (f.root / "dir").string()},
                        [&removed](const std::string &p)
                        { removed.push_back(p); });
        std::sort(removed.begin(), removed.end());
        EXPECT_EQ(removed, (std::vector<std::string>{"dir", "dir/gone.txt", "keep.txt"}));
        EXPECT_EQ(hashOf(f.db.get(), "keep.txt"), "<missing>");
        EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
    }

    TEST(RemoveFromIndex, pathListedTwiceOrInsideAListedFolder)
    {
        // Removed once; the repeat must not fail (and roll back) the whole removal
        Fixture f(TEST_NAME);
        std::vector<std::string> removed;
        removeFromIndex(f.db.get(),
                        {(f.root / "keep.txt").string(), (f.root / "keep.txt").string(),
                         (f.root / "dir").string(), (f.root / "dir" / "gone.txt").string()},
                        [&removed](const std::string &p)
                        { removed.push_back(p); });
        std::sort(removed.begin(), removed.end());
        EXPECT_EQ(removed, (std::vector<std::string>{"dir", "dir/gone.txt", "keep.txt"}));
        EXPECT_EQ(hashOf(f.db.get(), "keep.txt"), "<missing>");
        EXPECT_EQ(hashOf(f.db.get(), "dir/gone.txt"), "<missing>");
        EXPECT_NE(hashOf(f.db.get(), "old.txt"), "<missing>");
    }

    TEST(ApplyDeltaFiles, removeListedTwice)
    {
        Fixture f(TEST_NAME);
        const auto hash = hashOf(f.db.get(), "old.txt");
        Delta d;
        d.removes.push_back(RemoveAction("old.txt", hash));
        d.removes.push_back(RemoveAction("old.txt", hash));

        EXPECT_TRUE(f.apply(d).empty());
        EXPECT_FALSE(fs::exists(f.root / "old.txt"));
        EXPECT_EQ(hashOf(f.db.get(), "old.txt"), "<missing>");
    }

    TEST(ApplyDeltaFiles, failedAddStillIndexesTheFilesAlreadyMoved)
    {
        Fixture f(TEST_NAME);
        writeFile(f.root / "blocker", "a file where the delta expects a folder");
        Delta d;
        d.adds.push_back(f.stage("a.txt", "alpha"));
        d.adds.push_back(f.stage("blocker/c.txt", "charlie"));

        EXPECT_ANY_THROW(f.apply(d));

        // a.txt left the source folder: the index must describe it, or nothing could
        // bring the dataset and the index back in step
        EXPECT_FALSE(fs::exists(f.source / "a.txt"));
        EXPECT_EQ(readFile(f.root / "a.txt"), "alpha");
        EXPECT_EQ(hashOf(f.db.get(), "a.txt"), Hash::fileSHA256((f.root / "a.txt").string()));
        EXPECT_EQ(hashOf(f.db.get(), "blocker/c.txt"), "<missing>");
    }

    TEST(MoveOrCopyFile, renamesSingleLinkAndCopiesSharedData)
    {
        TestArea ta(TEST_NAME, true);
        const auto dir = ta.getFolder("files");
        writeFile(dir / "a", "a");
        writeFile(dir / "dest", "old");
        EXPECT_TRUE(io::moveOrCopy(dir / "a", dir / "dest"));
        EXPECT_FALSE(fs::exists(dir / "a"));
        EXPECT_EQ(readFile(dir / "dest"), "a");

        writeFile(dir / "b", "b");
        fs::create_hard_link(dir / "b", dir / "b-link");
        EXPECT_FALSE(io::moveOrCopy(dir / "b-link", dir / "b-copy"));
        EXPECT_FALSE(fs::exists(dir / "b-link"));
        EXPECT_EQ(readFile(dir / "b-copy"), "b");
        EXPECT_EQ(fs::hard_link_count(dir / "b"), 1u);
        EXPECT_EQ(fs::hard_link_count(dir / "b-copy"), 1u);

        EXPECT_THROW(io::moveOrCopy(dir / "missing", dir / "x"), FSException);
    }
} // namespace

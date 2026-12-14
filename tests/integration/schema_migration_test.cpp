/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "databasepool.h"
#include "dbops.h"
#include "exceptions.h"
#include "sqlite_database.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "constants.h"
#include "ddb.h"

namespace
{

    using namespace ddb;

    // Helper function to check if an index exists in the database
    bool indexExists(Database *db, const std::string &indexName)
    {
        auto q = db->query("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name=?");
        q->bind(1, indexName);
        if (q->fetch())
        {
            return q->getInt(0) == 1;
        }
        return false;
    }

    // Helper function to get index columns
    std::string getIndexInfo(Database *db, const std::string &indexName)
    {
        auto q = db->query("SELECT sql FROM sqlite_master WHERE type='index' AND name=?");
        q->bind(1, indexName);
        if (q->fetch())
        {
            return q->getText(0);
        }
        return "";
    }

    TEST(schemaMigration, newDatabaseHasAllIndexes)
    {
        TestArea ta(TEST_NAME, true);

        const auto testFolder = ta.getFolder("test");

        // Initialize a new database
        ddb::initIndex(testFolder.string());
        auto db = ddb::open(testFolder.string(), false);

        // Verify entries table indexes
        EXPECT_TRUE(indexExists(db.get(), "ix_entries_type")) << "ix_entries_type should exist";
        EXPECT_TRUE(indexExists(db.get(), "ix_entries_hash")) << "ix_entries_hash should exist";
        EXPECT_NE(getIndexInfo(db.get(), "ix_entries_hash").find("(hash)"), std::string::npos)
            << "Index should be on hash column";

        // Verify entries_meta table indexes
        EXPECT_TRUE(indexExists(db.get(), "ix_entries_meta_path_key")) << "ix_entries_meta_path_key should exist";
        EXPECT_NE(getIndexInfo(db.get(), "ix_entries_meta_path_key").find("(path, key)"), std::string::npos)
            << "Composite index should be on the path and key columns";
        EXPECT_TRUE(indexExists(db.get(), "ix_entries_meta_key")) << "ix_entries_meta_key should exist";

        // The old index is redundant: the composite index covers it
        EXPECT_FALSE(indexExists(db.get(), "ix_entries_meta_path")) << "ix_entries_meta_path should NOT exist (redundant)";
    }

    TEST(schemaMigration, existingDatabaseGetsNewIndexes)
    {
        TestArea ta(TEST_NAME, true);

        // An old database without the entries_meta table and its indexes
        const auto sqlite = ta.downloadTestAsset(
            testDataUrl("ddb-remove-test/.ddb/dbase.sqlite"),
            DDB_DATABASE_FILE);

        const auto testFolder = ta.getFolder("test");
        create_directory(testFolder / ".ddb");
        fs::copy(sqlite.string(), testFolder / ".ddb", fs::copy_options::overwrite_existing);

        // Opening the database runs ensureSchemaConsistency; the second open finds it migrated
        for (int i = 0; i < 2; i++)
        {
            SCOPED_TRACE("open " + std::to_string(i + 1));
            auto db = ddb::open(testFolder.string(), false);

            EXPECT_TRUE(db->tableExists("entries_meta")) << "entries_meta table should exist";
            EXPECT_TRUE(indexExists(db.get(), "ix_entries_hash")) << "ix_entries_hash should exist after migration";
            EXPECT_TRUE(indexExists(db.get(), "ix_entries_meta_path_key")) << "ix_entries_meta_path_key should exist after migration";
            EXPECT_TRUE(indexExists(db.get(), "ix_entries_meta_key")) << "ix_entries_meta_key should exist after migration";
            EXPECT_FALSE(indexExists(db.get(), "ix_entries_meta_path")) << "ix_entries_meta_path is redundant";
        }
    }

    TEST(schemaMigration, oldDatabaseWithPathIndexGetsMigrated)
    {
        TestArea ta(TEST_NAME, true);
        const auto testFolder = ta.getFolder("test");
        ddb::initIndex(testFolder.string());
        DatabasePool::instance().releaseConnections(testFolder);
        {
            // A database from before the schema versioning, whose entries_meta has the index on the
            // path alone instead of the composite one
            SqliteDatabase legacy;
            legacy.open((testFolder / DDB_FOLDER / DDB_DATABASE_FILE).string());
            legacy.exec("DROP INDEX ix_entries_meta_path_key");
            legacy.exec("CREATE INDEX ix_entries_meta_path ON entries_meta (path)");
            legacy.setUserVersion(0);
        }

        auto db = ddb::open(testFolder.string(), false);

        EXPECT_FALSE(indexExists(db.get(), "ix_entries_meta_path"))
            << "Old ix_entries_meta_path should be removed after migration";
        EXPECT_TRUE(indexExists(db.get(), "ix_entries_meta_path_key"))
            << "New composite index should exist after migration";
    }

}

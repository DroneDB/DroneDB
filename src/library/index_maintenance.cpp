/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
// Changing the index: removal, sync with the filesystem, rescan, and moving entries.
#include "dbops.h"
#include "index_internal.h"

#include "build.h"
#include "build_internal.h"
#include "build_layout.h"
#include "cancellation.h"
#include "entry_filters.h"
#include "entry_handler.h"
#include "entry_path.h"
#include "exceptions.h"
#include "index_sql.h"
#include "local_frame_georef.h"
#include "logger.h"
#include "mio.h"
#include "parallel.h"
#include "raster_cache.h"
#include "retrypolicy.h"
#include "sog_layout.h"
#include "status.h"
#include "transaction.h"

#include <ctime>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace ddb
{

    namespace {

    void removeBuildFolder(const fs::path &buildFolder)
    {
        if (fs::exists(buildFolder))
        {
            LOGD << "Removing " << io::toUtf8(buildFolder);
            releaseCachedFiles(buildFolder);
            io::assureIsRemoved(buildFolder);
        }
    }

    // The key of the build an entry has before a rescan (D-020, see rescanIndex): the key its index row names
    // by the rules of the build key. The folders written before the build key are named by the hash alone:
    // a row whose key is another name, with no folder of that key but a folder of its hash, still has its
    // build in the folder of its hash, and the rescan reports the move. With neither folder (a build that is
    // deferred or keeps failing) there is nothing to move: the key of the row is the key before, so the entry
    // is not reported again at every rescan.
    std::string buildKeyBeforeRescan(const fs::path &buildDirectory, const std::string &hash, EntryType type,
                                     const json &properties)
    {
        const std::string key = buildKeyOfRow(hash, type, properties);
        if (key == hash)
            return key;
        const auto isFolder = [&](const std::string &name)
        {
            std::error_code ec;
            return fs::is_directory(buildDirectory / io::fromUtf8(name), ec) && !ec;
        };
        return !isFolder(key) && isFolder(hash) ? hash : key;
    }

    // Deletes the entries matching a predicate, and their metadata, inside the caller's
    // transaction. The statements are prepared once for one predicate sql and bound again
    // for each run, so removing many paths does not prepare three statements per path.
    class RowDeleter
    {
        BuildPropertyColumns properties_;
        std::unique_ptr<Statement> metaDelete_, select_, delete_;

    public:
        RowDeleter(Database *db, const std::string &predicateSql)
            : metaDelete_(db->query("DELETE FROM entries_meta WHERE " + predicateSql)),
              select_(db->query("SELECT path, hash, type, " + properties_.sql() + " FROM entries WHERE " +
                                predicateSql)),
              delete_(db->query("DELETE FROM entries WHERE " + predicateSql))
        {
        }

        // `predicate` has the sql given to the constructor. Appends the deleted paths and
        // the build keys of those with a hash (the names of their build folders); returns the count.
        int run(const PathPredicate &predicate, std::vector<std::string> &deletedPaths,
                std::vector<std::string> &deletedKeys)
        {
            bindPathPredicate(*metaDelete_, predicate);
            metaDelete_->execute();

            bindPathPredicate(*select_, predicate);
            int count = 0;
            while (select_->fetch())
            {
                deletedPaths.push_back(select_->getText(0));
                const auto hash = select_->getText(1);
                if (!hash.empty())
                {
                    const auto type = static_cast<EntryType>(select_->getInt(2));
                    deletedKeys.push_back(buildKeyOfRow(hash, type, properties_.read(*select_, 3, type)));
                }
                count++;
            }
            select_->reset();

            if (count > 0)
            {
                bindPathPredicate(*delete_, predicate);
                delete_->execute();
            }

            return count;
        }
    };

    // Path and type of the entries `query` selects (see buildPathPredicate), without the
    // metadata and geometries getMatchingEntries() reads
    std::vector<std::pair<std::string, EntryType>> matchingPathsAndTypes(Database *db, const std::string &query)
    {
        const auto predicate = buildPathPredicate(query, false);
        auto q = db->query("SELECT path, type FROM entries" +
                           (predicate.sql.empty() ? std::string() : " WHERE " + predicate.sql));
        bindPathPredicate(*q, predicate);

        std::vector<std::pair<std::string, EntryType>> matches;
        while (q->fetch())
            matches.emplace_back(q->getText(0), static_cast<EntryType>(q->getInt(1)));
        q->reset();
        return matches;
    }

    // Removes the build folders (named by build key) of deleted entries, on the I/O threads (ioThreads),
    // outside any transaction. A folder that an entry still in the index shares with a deleted one (a copy
    // of the file) stays: without it that entry would lose its build.
    void deleteBuildFolders(Database *db, const std::vector<std::string> &deletedKeys)
    {
        if (deletedKeys.empty())
            return;

        EntriesOfBuildKey entries(db);
        std::vector<std::string> keys;
        for (const auto &key : std::set<std::string>(deletedKeys.begin(), deletedKeys.end()))
            if (entries.types(key).empty())
                keys.push_back(key);

        const auto buildDir = db->buildDirectory();
        parallel::forEachIndexIo(keys.size(), [&](size_t i)
                                 {
            try
            {
                removeBuildFolder(buildDir / io::fromUtf8(keys[i]));
            }
            catch (const std::exception &e)
            {
                LOGD << "Warning: Failed to delete build folder: " << e.what();
            } });
    }

    } // namespace

    void checkDeleteMeta(Database *db, const std::string &path)
    {
        if (!path.empty())
        {
            auto q = db->query("DELETE FROM entries_meta WHERE path = ?");
            q->bind(1, path);
            executeWithRetry([&q] { q->execute(); }, "checkDeleteMeta");
        }
    }

    void removeFromIndex(Database *db, const std::vector<std::string> &paths, RemoveCallback callback)
    {
        if (paths.empty())
        {
            // Nothing to do
            LOGD << "No paths provided";
            return;
        }

        const fs::path directory = db->rootDirectory();

        std::vector<std::string> deletedPaths, deletedKeys, removedSidecars;

        {
            // One transaction for the whole list: a path without entries removes nothing.
            Transaction tx(db);

            // Every path must match before anything is removed: a path listed twice, or
            // inside a folder also listed, is then removed once instead of failing the
            // second time. Sorted, so a folder comes before its content.
            std::map<std::string, EntryType> targets;
            for (const auto &p : paths)
            {
                LOGD << "Deleting path: " << p;

                auto relPath = io::Path(io::fromUtf8(p)).relativeTo(directory);

                LOGD << "Rel path: " << relPath.generic();

                const auto matches = matchingPathsAndTypes(db, relPath.generic());
                if (matches.empty())
                    throw FSException("No matching entries");
                targets.insert(matches.begin(), matches.end());
            }

            RowDeleter exact(db, "path = ?");
            RowDeleter descendants(db, descendantsPredicate("", "path").sql);

            for (const auto &[path, type] : targets)
            {
                const auto cnt = exact.run({"path = ?", {path}}, deletedPaths, deletedKeys);
                if (cnt > 0 && !isFolderType(type) && givesOtherEntries(path))
                    removedSidecars.push_back(path);

                // The entries below a folder, also the folder of a nested dataset; a georeference sidecar
                // among them leaves the models outside the folder that took their georeference from it
                if (isFolderType(type) && !path.empty())
                {
                    const size_t before = deletedPaths.size();
                    descendants.run(descendantsPredicate(path, "path"), deletedPaths, deletedKeys);
                    for (size_t i = before; i < deletedPaths.size(); i++)
                        if (!localFrameGeorefDependants(deletedPaths[i]).empty())
                            removedSidecars.push_back(deletedPaths[i]);
                }
            }

            tx.commit();
        }

        // Reported once committed, so a rolled-back removal is never announced
        if (callback != nullptr)
            for (const auto &path : deletedPaths)
                callback(path);

        deleteBuildFolders(db, deletedKeys);
        refreshSidecarDependants(db, directory, removedSidecars, true);
    }

    void syncIndex(Database *db, SyncCallback callback)
    {
        const fs::path directory = db->rootDirectory();

        const BuildPropertyColumns properties;
        auto q = db->query("SELECT path, mtime, hash, type, " + properties.sql() + " FROM entries");
        auto deleteQ = db->query("DELETE FROM entries WHERE path = ?");
        const auto updateQ = db->query(updateEntrySql());

        // Deliberately one IMMEDIATE transaction for the whole re-index (design choice, kept):
        // the entries table is always left in a consistent, fully re-parsed state, even for
        // consumers reading between statements. The cost is that re-index holds the sole SQLite
        // writer lock for its entire duration; concurrent addToIndexEx callers see busy and
        // retry/jitter per RetryPolicy.
        Transaction tx(db);
        std::vector<std::string> deletedKeys;

        while (q->fetch())
        {
            io::Path relPath = io::fromUtf8(q->getText(0));
            fs::path p = directory / relPath.get();
            Entry e;
            const auto mtime = q->getDouble(1);
            const auto hash = q->getText(2);
            const auto type = static_cast<EntryType>(q->getInt(3));
            const json buildProperties = properties.read(*q, 4, type);
            double fileMtime = 0;
            const auto status = checkUpdate(e, p, mtime, hash, &fileMtime);

            switch (status)
            {

            case Deleted:
                // Removed
                deleteQ->bind(1, relPath.generic());
                deleteQ->execute();
                if (!hash.empty())
                    deletedKeys.push_back(buildKeyOfRow(hash, type, buildProperties));
                checkDeleteMeta(db, relPath.generic());
                if (callback)
                    callback(true, relPath.generic());
                break;

            case Modified:

                parseEntry(p, directory, e, true);
                doUpdate(updateQ.get(), e, fileMtime);
                if (callback)
                    callback(false, e.path);
                break;

            default:; // Do nothing
            }
        }

        tx.commit();
        deleteBuildFolders(db, deletedKeys);
    }

    namespace {

    // The paths a rescan re-reads (sorted, once each) and the paths of the scope that are not in the index
    struct RescanSelection
    {
        std::vector<std::string> paths;
        std::vector<std::string> unknown;
    };

    // The rows of the scope's types (never a directory: it has no file metadata to re-read, but the
    // folder of a nested dataset has), and of `predicate` when it is not empty
    std::vector<std::string> selectRescanRows(Database *db, const std::vector<EntryType> &types,
                                              const PathPredicate &predicate)
    {
        SqlConditions conditions;
        conditions.add(typeCondition("type", "!=", EntryType::Directory));
        if (!types.empty())
            conditions.addEntryTypes("type", types);
        conditions.add(predicate);

        auto q = db->query("SELECT path FROM entries" + conditions.whereClause() + " ORDER BY path");
        conditions.bind(*q);
        std::vector<std::string> paths;
        while (q->fetch())
            paths.push_back(q->getText(0));
        q->reset();
        return paths;
    }

    RescanSelection selectRescanPaths(Database *db, const RescanScope &scope)
    {
        RescanSelection selection;
        if (scope.paths.empty())
            selection.paths = selectRescanRows(db, scope.types, {});
        else
        {
            const auto typeQ = db->query("SELECT type FROM entries WHERE path = ?");
            std::set<std::string> paths;
            for (const auto &path : scope.paths)
            {
                typeQ->bind(1, path);
                const bool indexed = typeQ->fetch();
                const bool folder = indexed && isFolderType(static_cast<EntryType>(typeQ->getInt(0)));
                typeQ->reset();
                if (!indexed)
                {
                    selection.unknown.push_back(path);
                    continue;
                }
                // A nested dataset is a row that is read again as well as the entries below it
                const PathPredicate predicate = folder ? selfAndDescendantsPredicate(path, "path")
                                                       : PathPredicate{"path = ?", {path}};
                for (auto &row : selectRescanRows(db, scope.types, predicate))
                    paths.insert(std::move(row));
            }
            selection.paths.assign(paths.begin(), paths.end());
        }

        if (!scope.extensions.empty())
            std::erase_if(selection.paths, [&](const std::string &path)
                          { return !filters::hasAnyExtension(path, scope.extensions); });
        return selection;
    }

    // Re-reads entries one at a time and tells the callbacks. Whether a row is written in the caller's
    // transaction or in one of its own is the caller's (see rescanIndex).
    class EntryRescanner
    {
        Database *db_;
        fs::path directory_;
        fs::path buildDirectory_;
        bool stopOnError_;
        RescanCallback callback_;
        RescanKeyCallback keyCallback_;
        std::unique_ptr<Statement> updateQ_;
        // What the index holds of an entry before it is re-read: the build key reads it
        BuildPropertyColumns buildProperties_;
        std::unique_ptr<Statement> beforeQ_;
        // The folders of an unbundled SOG splat are looked at once for the whole rescan
        std::shared_ptr<SogFolderCache> sogFolders_ = std::make_shared<SogFolderCache>();

        // The sidecars (givesOtherEntries) whose content the rescan changed, and the entries it wrote
        std::vector<std::string> changedSidecars_;
        std::set<std::string> written_;

        // The row of an entry before it is re-read: its hash and the key of the build it names
        struct RowBefore
        {
            std::string hash;
            std::string key;
        };

        // The row of `path` before it is re-read; nothing when the row is gone
        std::optional<RowBefore> rowBefore(const std::string &path)
        {
            beforeQ_->bind(1, path);
            std::optional<RowBefore> row;
            if (beforeQ_->fetch())
            {
                const auto type = static_cast<EntryType>(beforeQ_->getInt(1));
                const std::string hash = beforeQ_->getText(0);
                row = RowBefore{hash, buildKeyBeforeRescan(buildDirectory_, hash, type,
                                                           buildProperties_.read(*beforeQ_, 2, type))};
            }
            beforeQ_->reset();
            return row;
        }

        // `e` was written over the row `before`: a sidecar whose content changed gives its dependants something
        // else (refreshDependants)
        void noteWritten(const Entry &e, const std::optional<RowBefore> &before, bool sidecar)
        {
            written_.insert(e.path);
            if (sidecar && before && before->hash != e.hash)
                changedSidecars_.push_back(e.path);
        }

        // The entry of the file, parsed again from scratch (its hash too). The parse is the long
        // part of an entry: a cancel that comes during it stops the rescan before the entry is
        // written
        Entry parsed(const fs::path &fullPath)
        {
            Entry e;
            FingerprintContext ctx;
            ctx.sogFolders = sogFolders_;
            parseEntry(fullPath, directory_, e, true, ctx);
            cancel::throwIfCanceled();
            return e;
        }

        // Tells the callbacks of the re-read entry; false when the callback cancels
        bool written(const Entry &e, const std::string &keyBefore)
        {
            if (keyCallback_ != nullptr)
            {
                const std::string keyAfter = entryHandler(e.type).buildKey(e);
                keyCallback_(e, keyAfter, keyAfter != keyBefore);
            }
            return callback_ == nullptr || callback_(e, true, "");
        }

        // Tells the callback that `path` failed; false when it cancels
        bool reported(const std::string &path, const std::string &error)
        {
            if (callback_ == nullptr)
                return true;
            Entry e;
            e.path = path;
            return callback_(e, false, error);
        }

        // Runs `reread` on the file of `path` and reports what fails: a missing file, or what
        // `reread` throws (with stopOnError that exception goes on, so a stop throws what failed).
        // False when the callback cancels. The cancel token of the caller and the shutdown are
        // checked before each entry and after its parse; a cancel ends the whole rescan, whatever
        // stopOnError says: it is never the error of one entry, which would go on to the next one
        // (and, for the whole index, commit)
        template <typename Reread> bool rescan(const std::string &path, Reread reread)
        {
            cancel::throwIfCanceled();
            const fs::path fullPath = directory_ / io::Path(io::fromUtf8(path)).get();
            if (!fs::exists(fullPath))
                return failed(path, FSException("File not found: " + io::toUtf8(fullPath)));

            try
            {
                return reread(fullPath);
            }
            catch (const CanceledException &)
            {
                throw;
            }
            catch (const std::exception &ex)
            {
                LOGD << "Error processing " << fullPath << ": " << ex.what();
                if (!reported(path, ex.what()))
                    return false;
                if (stopOnError_)
                    throw;
                return true;
            }
        }

    public:
        EntryRescanner(Database *db, bool stopOnError, RescanCallback callback, RescanKeyCallback keyCallback)
            : db_(db), directory_(db->rootDirectory()), buildDirectory_(db->buildDirectory()),
              stopOnError_(stopOnError), callback_(std::move(callback)), keyCallback_(std::move(keyCallback)),
              updateQ_(db->query(updateEntrySql())),
              beforeQ_(db->query("SELECT hash, type, " + buildProperties_.sql() + " FROM entries WHERE path = ?"))
        {
        }

        // Once the re-read entries are written: the entries that take something from a sidecar whose content the
        // rescan changed (the .shp of a .dbf, the model of a coords.txt) are refreshed as an add of the sidecar
        // refreshes them (refreshSidecarDependants): parsed again, a stale build dropped, and told to the callbacks
        // as the re-read entries are, each once. Those the rescan re-read itself were parsed with the sidecar there
        // and are not parsed again (their stale build is dropped all the same). A rescan that changed no sidecar
        // does nothing here. The sidecars are written: this part runs whole, and the callbacks cannot stop it.
        void refreshDependants()
        {
            if (changedSidecars_.empty())
                return;
            const cancel::UninterruptibleScope whole;
            std::map<std::string, std::string> keysBefore;
            const auto refreshed =
                refreshSidecarDependants(db_, directory_, changedSidecars_, false, written_, &keysBefore);
            changedSidecars_.clear();
            for (const auto &e : refreshed)
            {
                if (keyCallback_ != nullptr)
                {
                    const std::string keyAfter = entryHandler(e.type).buildKey(e);
                    const auto before = keysBefore.find(e.path);
                    keyCallback_(e, keyAfter, before != keysBefore.end() && before->second != keyAfter);
                }
                if (callback_ != nullptr)
                    callback_(e, true, "");
            }
        }

        // Reports that `path` failed with `error`; false when the callback cancels. With stopOnError,
        // throws `error`
        template <typename Error> bool failed(const std::string &path, const Error &error)
        {
            LOGD << "Cannot rescan " << path << ": " << error.what();
            if (!reported(path, error.what()))
                return false;
            if (stopOnError_)
                throw error;
            return true;
        }

        // Re-reads `path` inside the caller's transaction; false when the callback cancels
        bool rescanInTransaction(const std::string &path)
        {
            return rescan(path, [&](const fs::path &fullPath)
            {
                const bool sidecar = givesOtherEntries(path);
                const auto before =
                    keyCallback_ != nullptr || sidecar ? rowBefore(path) : std::optional<RowBefore>();
                Entry e = parsed(fullPath);
                doUpdate(updateQ_.get(), e);
                noteWritten(e, before, sidecar);
                return written(e, before ? before->key : "");
            });
        }

        // Re-reads `path` outside the writer lock and writes it in a transaction of its own, unless its
        // file or its row changed meanwhile; false when the callback cancels
        bool rescanOwnTransaction(const std::string &path)
        {
            return rescan(path, [&](const fs::path &fullPath)
            {
                const double observedMtime = io::Path(fullPath).getState().mtime;
                Entry e = parsed(fullPath);

                Transaction tx(db_);
                if (fileChangedSince(fullPath, observedMtime, static_cast<long long>(e.size)))
                    throw FSException("Changed while it was re-read: " + io::toUtf8(fullPath));
                const auto before = rowBefore(path);
                if (!before)
                    throw EntryNotFoundException("Removed from the index while it was re-read: " + path);
                // The time the file had when it was read, with its sub-second part, as an add writes it
                doUpdate(updateQ_.get(), e, observedMtime);
                tx.commit();
                noteWritten(e, before, givesOtherEntries(path));
                return written(e, before->key);
            });
        }
    };

    } // namespace

    void rescanIndex(Database *db, const RescanScope &scope, bool stopOnError, RescanCallback callback,
                     RescanKeyCallback keyCallback)
    {
        EntryRescanner rescanner(db, stopOnError, std::move(callback), std::move(keyCallback));

        if (!scope.paths.empty())
        {
            const auto selection = selectRescanPaths(db, scope);
            for (const auto &path : selection.unknown)
                if (!rescanner.failed(path, EntryNotFoundException("Not in index: " + path)))
                    return;
            // The entries written before a cancel or a stop stay written, and so do the refreshes they call for
            try
            {
                for (const auto &path : selection.paths)
                    if (!rescanner.rescanOwnTransaction(path))
                        break;
            }
            catch (...)
            {
                // What failed is what the caller gets, not a failure of a callback told of a refreshed entry
                try
                {
                    rescanner.refreshDependants();
                }
                catch (const std::exception &e)
                {
                    LOGW << "Cannot refresh the entries of the sidecars a stopped rescan changed: " << e.what();
                }
                throw;
            }
            rescanner.refreshDependants();
            return;
        }

        // Deliberately one IMMEDIATE transaction for the whole rescan (design choice, kept): the
        // entries table is always left in a consistent, fully re-parsed state, even for consumers
        // reading between statements. The cost is that re-scan holds the sole SQLite writer lock
        // for its entire duration; concurrent addToIndexEx callers see busy and retry/jitter per
        // RetryPolicy. A cancel (CanceledException, or the callback) or a stop leaves early: tx's
        // destructor rolls back, so nothing of a canceled rescan is written.
        Transaction tx(db);
        for (const auto &path : selectRescanPaths(db, scope).paths)
            if (!rescanner.rescanInTransaction(path))
                return;
        tx.commit();

        // The markers of the layout before the build key become those of their entries, with the
        // keys the rescan gave them. The rescan is committed: a cancel from here on would report a
        // rescan that took place as canceled, so this part runs whole
        const cancel::UninterruptibleScope committed;
        migrateLegacyPendingMarkers(db, db->buildDirectory());
        rescanner.refreshDependants();
    }

    // Sets the modified times of files in the filesystem
    // to match that of the database. Optionally,
    // if a whitelist of files is specified, limits the scope of the synchronization
    // to those files only. An empty set of files indicates to update all files.
    // A file that is in the index and not on the disk is left out: there is no time to set.
    void syncLocalMTimes(Database *db, const std::vector<std::string> &files)
    {
        const fs::path directory = db->rootDirectory();
        SqlConditions conditions;
        conditions.add(typeCondition("type", "!=", EntryType::Directory));
        conditions.add(typeCondition("type", "!=", EntryType::DroneDB));
        if (!files.empty())
            conditions.addInStrings("path", files);

        auto q = db->query("SELECT path,mtime FROM entries" + conditions.whereClause());
        conditions.bind(*q);

        while (q->fetch())
        {
            io::Path fullPath = directory / io::fromUtf8(q->getText(0));
            std::error_code ec;
            if (!fs::exists(fullPath.get(), ec))
            {
                LOGD << "Not on the disk, no mtime to set: " << io::toUtf8(fullPath.get());
                continue;
            }
            if (fullPath.setModifiedTimePrecise(q->getDouble(1)))
            {
                LOGD << "Updated mtime for " << io::toUtf8(fullPath.get());
            }
        }
    }

    void deleteEntry(Database *db, const std::string &path)
    {

        auto f = db->query("DELETE FROM entries WHERE path = ?");
        f->bind(1, path);
        executeWithRetry([&f] { f->execute(); }, "deleteEntry");

        checkDeleteMeta(db, path);
    }

    void addFolder(Database *db, const std::string path, const time_t mtime)
    {
        const auto q = db->query(insertFolderSql());
        q->bind(1, path);
        q->bind(2, static_cast<long long>(mtime));
        q->bind(3, ddb::io::Path(io::fromUtf8(path)).depth());
        executeWithRetry([&q] { q->execute(); }, "addFolder");
    }

    void createMissingFolders(Database *db, const std::string &path)
    {
        const PathPredicate entries = path.empty() ? PathPredicate{} : PathPredicate{"path = ?", {path}};
        const auto q = db->query(missingFoldersSql(entries));
        bindPathPredicate(*q, entries);

        while (q->fetch())
        {

            const auto folder = q->getText(0);

            LOGD << "Creating missing folder '" << folder << "'";

            addFolder(db, folder, time(NULL));
        }
    }

    std::vector<std::string> listFolderPaths(Database *db, const std::string &path)
    {

        std::vector<std::string> res;

        if (path.empty())
            return res;

        const auto predicate = selfAndDescendantsPredicate(path, "path");
        auto q = db->query("SELECT path FROM entries WHERE " + predicate.sql);
        bindPathPredicate(*q, predicate);

        while (q->fetch())
        {

            const auto p = q->getText(0);

            res.push_back(p);
        }

        return res;
    }

    namespace
    {

        // The paths of the files below folder (folders excluded)
        std::vector<std::string> listFilePaths(Database *db, const std::string &folder)
        {
            const auto descendants = descendantsPredicate(folder, "path");
            auto q = db->query("SELECT path FROM entries WHERE " + folderTypeCondition("type", false) +
                               " AND (" + descendants.sql + ")");
            bindPathPredicate(*q, descendants, 1);
            std::vector<std::string> res;
            while (q->fetch())
                res.push_back(q->getText(0));
            return res;
        }

        // The build key the index row at path names (build_layout.h), nothing for a folder or a path not indexed
        std::optional<std::string> buildKeyAt(Database *db, const std::string &path)
        {
            const BuildPropertyColumns properties;
            auto q = db->query("SELECT hash, type, " + properties.sql() + " FROM entries WHERE path = ?");
            q->bind(1, path);
            if (!q->fetch() || q->getText(0).empty())
                return std::nullopt;
            const auto type = static_cast<EntryType>(q->getInt(1));
            return buildKeyOfRow(q->getText(0), type, properties.read(*q, 2, type));
        }

        // A file moved from oldPath (whose build key was oldKey) to newPath: its pending marker is named by its
        // path (build_layout.h), so it follows the file, or the moved entry would lose it and a cleanup would
        // remove it as the marker of no entry. The names a marker that awaits files holds are those of the old
        // place: it is released, so the next retry looks for the files of the new place and names them. A
        // marker left at the new name by an entry that had that path (replaced by the move) is of no entry now.
        // Failures are logged: the index is committed already.
        void movePendingMarker(Database *db, const std::string &oldPath, const std::optional<std::string> &oldKey,
                               const std::string &newPath)
        {
            const auto newKey = buildKeyAt(db, newPath);
            if (!newKey)
                return;
            const fs::path buildDirectory = db->buildDirectory();
            const fs::path to = pendingMarkerPath(buildDirectory, *newKey, newPath);
            std::error_code ec;
            if (oldKey && *oldKey == *newKey)
            {
                const fs::path from = pendingMarkerPath(buildDirectory, *oldKey, oldPath);
                if (fs::is_regular_file(from, ec) && !ec)
                {
                    fs::rename(from, to, ec);
                    if (ec)
                    {
                        LOGW << "Cannot move the pending marker of " << oldPath << " to " << newPath << ": "
                             << ec.message();
                        return;
                    }
                    const auto marker = readPendingMarker(to);
                    if (marker && marker->awaitsFiles())
                        releasePendingMarker(to);
                    return;
                }
            }
            if (fs::is_regular_file(to, ec) && !ec)
            {
                LOGD << "Removing the pending marker " << io::toUtf8(to.filename()) << " of the entry " << newPath
                     << " replaced by a move";
                fs::remove(to, ec);
                if (ec)
                {
                    LOGW << "Cannot remove the pending marker '" << io::toUtf8(to) << "': " << ec.message();
                }
            }
        }

    } // namespace

    void replacePath(Database *db, const std::string &source, const std::string &dest)
    {

        LOGD << "Replacing '" << source << "' to '" << dest << "'";

        const auto depth = io::Path(io::fromUtf8(dest)).depth();

        auto update = db->query("UPDATE entries SET path = ?, depth = ? WHERE path = ?");
        update->bind(1, dest);
        update->bind(2, depth);
        update->bind(3, source);
        executeWithRetry([&update] { update->execute(); }, "replacePath");

        // Move meta
        auto mq = db->query("UPDATE entries_meta SET path = ? WHERE path = ?");
        mq->bind(1, dest);
        mq->bind(2, source);
        executeWithRetry([&mq] { mq->execute(); }, "replacePath meta");
    }

    MovePlan requireMovable(Database *db, const std::string &source, const std::string &dest)
    {
        MovePlan plan;
        auto sourceFound = getEntry(db, source);

        // Ensure entry consistency: cannot move file on folder and vice-versa
        if (!sourceFound)
            throw InvalidArgsException("source path not found");
        plan.source = std::move(*sourceFound);

        // Into itself: the entries below the source would be moved below their own new path
        if (dest.size() > source.size() && dest.compare(0, source.size(), source) == 0 && dest[source.size()] == '/')
            throw RefusedArgumentException("Cannot move an entry into itself");

        // Below a file: its folder rows could not exist
        for (size_t slash = dest.find('/'); slash != std::string::npos; slash = dest.find('/', slash + 1))
        {
            const auto ancestor = getEntry(db, dest.substr(0, slash));
            if (ancestor && !isFolderType(ancestor->type))
                throw RefusedArgumentException("Cannot move an entry below a file");
        }

        plan.dest = getEntry(db, dest);

        // If dest exists
        if (plan.dest)
        {

            // If source is a folder we cannot move it on anything that exists (only new path)
            if (isFolderType(plan.source.type))
            {
                if (!isFolderType(plan.dest->type))
                    throw InvalidArgsException("Cannot move a folder on a file");

                throw InvalidArgsException("Cannot move a directory on another directory");
                // If source is a file we cannot move it on a folder
            }

            if (isFolderType(plan.dest->type))
                throw InvalidArgsException("Cannot move a file on a directory");
        }

        return plan;
    }

    void moveEntry(Database *db, const std::string &source, const std::string &dest)
    {
        if (source.empty())
            throw RefusedArgumentException("source path cannot be empty");

        if (source[source.length() - 1] == '/' || source[source.length() - 1] == '\\')
            throw InvalidArgsException("source cannot end with path separator");

        if (hasDotNotation(source))
            throw InvalidArgsException("source path cannot contain any dot notations");

        if (dest.empty())
            throw RefusedArgumentException("dest path cannot be empty");

        if (dest[dest.length() - 1] == '/' || dest[dest.length() - 1] == '\\')
            throw InvalidArgsException("dest cannot end with path separator");

        if (hasDotNotation(dest))
            throw InvalidArgsException("dest path cannot contain any dot notations");

        // Nothing to do
        if (source == dest)
            return;

        const MovePlan plan = requireMovable(db, source, dest);
        const bool destExists = plan.dest.has_value();

        const fs::path directory = db->rootDirectory();

        // The files moved (old path, new path) and their build keys before the move: their pending markers follow them
        std::vector<std::pair<std::string, std::string>> movedFiles;
        std::vector<std::optional<std::string>> movedKeys;
        // A sidecar moved alone (givesOtherEntries), where it was and where it is: the main files of a vector
        // sidecar (the shapefile of a .dbf, the drawing of a .prj) and the models near a georeference sidecar
        // change. In a folder that moves, a sidecar and its main file move together: nothing changes for them,
        // and a refresh would remove what is built of the main file; a
        // georeference sidecar in it is refreshed, since it may georeference models outside the folder, and so
        // are the models moved, which may take their georeference from another sidecar where they are now
        // (only those whose entry changes are written)
        std::vector<std::string> oldSidecars, newSidecars, movedGeoreferenced;
        const auto readsGeoref = [](EntryType type) { return entryHandler(type).readsLocalFrameGeoref(); };

        Transaction tx(db);

        // If we are moving a file
        if (!isFolderType(plan.source.type))
        {

            if (destExists)
                deleteEntry(db, dest);

            movedFiles.emplace_back(source, dest);
            movedKeys.push_back(buildKeyAt(db, source));
            if (givesOtherEntries(source))
                oldSidecars.push_back(source);
            if (givesOtherEntries(dest))
                newSidecars.push_back(dest);
            if (readsGeoref(plan.source.type))
                movedGeoreferenced.push_back(dest);
            replacePath(db, source, dest);
            // Only the folders above the file: a host moves files one by one, and neither the size of the
            // index nor rows that have nothing to do with the move are to count
            createMissingFolders(db, dest);

            // If the file extension changed, re-detect the entry type
            // (another case of the same extension is the same one)
            if (io::lowerExtension(io::fromUtf8(source)) != io::lowerExtension(io::fromUtf8(dest)))
            {
                const auto newType = fingerprint(directory / io::fromUtf8(dest));
                if (newType != plan.source.type)
                {
                    auto typeUpdate = db->query("UPDATE entries SET type = ? WHERE path = ?");
                    typeUpdate->bind(1, static_cast<int>(newType));
                    typeUpdate->bind(2, dest);
                    typeUpdate->execute();
                }
            }
        }
        else
        {
            // The folder and everything below it, a nested dataset's entries too
            const auto paths = listFolderPaths(db, source);

            for (const std::string &path : paths)
            {

                auto newPath = dest + std::string(path).substr(source.length(), std::string::npos);

                deleteEntry(db, newPath);
                if (auto key = buildKeyAt(db, path))
                {
                    movedFiles.emplace_back(path, newPath);
                    movedKeys.push_back(std::move(key));
                }
                if (!localFrameGeorefDependants(path).empty())
                    oldSidecars.push_back(path);
                if (!localFrameGeorefDependants(newPath).empty())
                    newSidecars.push_back(newPath);
                replacePath(db, path, newPath);
            }

            createMissingFolders(db);
        }

        tx.commit();

        // The index is committed: what follows is logged, never thrown, or a move that is done would be
        // reported as failed
        for (size_t i = 0; i < movedFiles.size(); i++)
        {
            try
            {
                movePendingMarker(db, movedFiles[i].first, movedKeys[i], movedFiles[i].second);
            }
            catch (const std::exception &ex)
            {
                LOGW << "Cannot move the pending marker of " << movedFiles[i].first << ": " << ex.what();
            }
        }

        try
        {
            // A file moved to a name a build waits for releases it, as an add does
            releasePendingBuildsAwaiting(db, !isFolderType(plan.source.type) ? std::vector<std::string>{dest}
                                                                              : listFilePaths(db, dest));
            // A drawing or a shapefile gets the projection of the .prj that is next to it, and loses that of
            // the one that was; a model the georeference of the sidecars where it is
            refreshSidecarDependants(db, directory, oldSidecars, true);
            refreshSidecarDependants(db, directory, newSidecars, false);
            // A file that moved or was renamed alone may have other sidecars where it is now; in a
            // folder that moved, a file and its sidecars are still together
            if (!isFolderType(plan.source.type))
                refreshMovedMain(db, directory, plan.source, dest);
            if (isFolderType(plan.source.type))
                for (const auto &path : listFilePaths(db, dest))
                    if (const auto e = getEntry(db, path); e && readsGeoref(e->type))
                        movedGeoreferenced.push_back(path);
            refreshLocalFrameGeoref(db, directory, movedGeoreferenced, dest);
        }
        catch (const std::exception &ex)
        {
            LOGW << "Cannot finish the move of " << source << ": " << ex.what();
        }
    }

    void recordBuildWarnings(Database *db, const Entry &e, const std::vector<BuildWarning> &warnings)
    {
        // The properties of the row, or nullopt when the path no longer has this content
        const auto read = [&]() -> std::optional<json>
        {
            const auto q = db->query("SELECT properties FROM entries WHERE path = ? AND hash = ?");
            q->bind(1, e.path);
            q->bind(2, e.hash);
            if (!q->fetch())
                return std::nullopt;
            json properties = json::parse(q->getText(0), nullptr, false);
            if (properties.is_discarded())
                properties = json::object();
            return std::optional<json>(std::move(properties));
        };

        // Read first: most builds report no warning and the entry has none to remove, which
        // takes no write lock
        auto properties = read();
        if (!properties || !applyBuildWarnings(*properties, warnings))
            return;

        Transaction tx(db);
        properties = read();
        if (!properties || !applyBuildWarnings(*properties, warnings))
            return;
        const auto update = db->query("UPDATE entries SET properties = ? WHERE path = ? AND hash = ?");
        update->bind(1, properties->dump());
        update->bind(2, e.path);
        update->bind(3, e.hash);
        update->execute();
        tx.commit();
    }

} // namespace ddb

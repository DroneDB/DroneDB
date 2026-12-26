/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
// Adding to the index: plan (read-only), compute (hash and parse, no transaction), commit (short
// write transaction).
#include "dbops.h"
#include "dataset_walk.h"
#include "index_internal.h"
#include "index_sql.h"
#include "sog_layout.h"

#include "build.h"
#include "build_internal.h"
#include "build_layout.h"
#include "cad.h"
#include "entry_handler.h"
#include "entry_path.h"
#include "local_frame_georef.h"
#include "exceptions.h"
#include "logger.h"
#include "mio.h"
#include "parallel.h"
#include "raster_cache.h"
#include "retrypolicy.h"
#include "status.h"
#include "transaction.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

namespace ddb
{

    void to_json(json &j, const AddItemError &error)
    {
        j = json{{"path", error.path}, {"code", error.code}, {"message", error.message}};
    }

    void to_json(json &j, const AddResult &result)
    {
        j = json::object();
        j["entries"] = json::array();
        for (const auto &[entry, isUpdate] : result.entries) {
            json item = entry;
            item["status"] = isUpdate ? "updated" : "added";
            j["entries"].push_back(std::move(item));
        }

        j["unchanged"] = json::array();
        for (const auto &path : result.unchanged)
            j["unchanged"].push_back(json{{"path", path}});

        j["errors"] = result.errors;

        j["changed"] = json::array();
        for (const auto &entry : result.changed) {
            json item = entry;
            item["status"] = "changed";
            j["changed"].push_back(std::move(item));
        }
    }

    const char *addErrorCode(const std::exception &ex) noexcept
    {
        // A helper program that cannot be used is no problem of the item: the batch stops, whatever
        // else the exception is
        if (dynamic_cast<const HelperUnavailableException *>(&ex)) return nullptr;
        if (dynamic_cast<const FSException *>(&ex)) return "FS";
        if (dynamic_cast<const GDALException *>(&ex)) return "GDAL";
        if (dynamic_cast<const PDALException *>(&ex)) return "PDAL";
        if (dynamic_cast<const JSONException *>(&ex)) return "JSON";
        if (dynamic_cast<const IndexException *>(&ex)) return "INDEX";
        return nullptr;
    }

    const std::string &updateEntrySql()
    {
        static const std::string sql = []
        {
            std::string codes;
            for (const auto &code : warning_code::buildCodes())
                codes += (codes.empty() ? "'" : ", '") + code + "'";
            // In the expressions of SET, the columns are the ones of the row before the update
            return "UPDATE entries SET hash=?1, type=?2, properties=CASE "
                   "WHEN hash IS ?1 AND json_valid(properties) "
                   "AND json_extract(properties, '$.warningCode') IN (" + codes + ") "
                   "AND json_valid(?3) AND json_type(?3, '$') = 'object' AND json_type(?3, '$.warning') IS NULL "
                   "THEN json_set(?3, '$.warning', json_extract(properties, '$.warning'), "
                   "'$.warningCode', json_extract(properties, '$.warningCode')) "
                   "ELSE ?3 END, "
                   "mtime=?4, size=?5, depth=?6, "
                   "point_geom=GeomFromText(?7, 4326), polygon_geom=GeomFromText(?8, 4326) "
                   "WHERE path=?9";
        }();
        return sql;
    }

    void doUpdate(Statement *updateQ, const Entry &e)
    {
        doUpdate(updateQ, e, static_cast<double>(e.mtime));
    }

    void doUpdate(Statement *updateQ, const Entry &e, double mtime)
    {
        // Fields (a whole-number mtime is stored as an integer, like before)
        updateQ->bind(1, e.hash);
        updateQ->bind(2, entryTypeValue(e.type));
        updateQ->bind(3, e.properties.dump());
        updateQ->bind(4, mtime);
        updateQ->bind(5, static_cast<long long>(e.size));
        updateQ->bind(6, e.depth);
        updateQ->bind(7, e.point_geom.toWkt());
        updateQ->bind(8, e.polygon_geom.toWkt());

        // Where
        updateQ->bind(9, e.path);

        updateQ->execute();
    }

    bool fileChangedSince(const fs::path &absPath, double observedMtime, long long observedSize)
    {
        try
        {
            const auto state = io::Path(absPath).getState();
            const long long size = state.directory ? observedSize : static_cast<long long>(state.size);
            return state.mtime != observedMtime || size != observedSize;
        }
        catch (const FSException &)
        {
            return true; // gone
        }
    }

    namespace {

    // Relative path -> the SHA-256 the caller already knows (and the size/mtime it saw, if any)
    using KnownHashes = std::unordered_map<std::string, KnownFile>;

    KnownHashes toKnownHashes(const std::vector<KnownFile> &files, const fs::path &directory) {
        KnownHashes known;
        for (const auto &f : files)
            if (!f.hash.empty())
                known[io::Path(io::fromUtf8(f.path)).relativeTo(directory).generic()] = f;
        return known;
    }

    std::vector<std::string> pathsOf(const std::vector<KnownFile> &files) {
        std::vector<std::string> paths;
        paths.reserve(files.size());
        for (const auto &f : files)
            paths.push_back(f.path);
        return paths;
    }

    // The known hash of `item`, or null when there is none or the file no longer has the
    // size/mtime the caller saw when it computed the hash (then the file is hashed as usual).
    // Sets `observedMtime` when it stats the file.
    const std::string *trustedHash(const KnownHashes *knownHashes, const std::string &relPath,
                                   const fs::path &absPath, std::optional<double> &observedMtime) {
        if (knownHashes == nullptr)
            return nullptr;
        const auto it = knownHashes->find(relPath);
        if (it == knownHashes->end())
            return nullptr;

        const KnownFile &known = it->second;
        if (known.size < 0 && known.mtime <= 0)
            return &known.hash;

        try {
            const auto state = io::Path(absPath).getState();
            if (state.directory ||
                (known.size >= 0 && static_cast<long long>(state.size) != known.size) ||
                (known.mtime > 0 && !io::sameModifiedTime(known.mtime, state.mtime))) {
                LOGD << "Hashing '" << relPath << "': it changed since its known hash was computed";
                return nullptr;
            }
            observedMtime = state.mtime;
        } catch (const FSException &) {
            return nullptr; // gone: the normal path reports it
        }
        return &known.hash;
    }

    // Result of the PLAN phase: what the index currently knows about a candidate path,
    // read without holding a write lock.
    struct PlannedAddItem {
        fs::path absPath;
        std::string relPath;
        bool existsInDb = false;
        double dbMtime = 0;
        std::string dbHash;
    };

    // Result of the COMPUTE phase: a fully parsed entry, ready to be written. Computed with
    // no transaction held so hashing/EXIF/GDAL/PDAL cost never blocks other writers.
    struct ComputedAddItem {
        Entry entry;
        bool isUpdate = false;
        double observedMtime = 0; // stored in the index (sub-second precision)
        long long observedSize = 0;
    };

    // PLAN: short, read-only pass over the index. No write lock is ever taken here.
    std::vector<PlannedAddItem> planAddCandidates(Database *db, const std::vector<fs::path> &pathList,
                                                  const fs::path &directory) {
        std::vector<PlannedAddItem> planned;
        planned.reserve(pathList.size());

        auto q = db->query("SELECT mtime,hash FROM entries WHERE path=?");

        for (auto &p : pathList) {
            io::Path relPath = io::Path(p).relativeTo(directory);

            if (!hasIndexableName(p)) {
                LOGD << "Skipping '" << p << "'";
                continue; // Skip file
            }

            PlannedAddItem item;
            item.absPath = p;
            item.relPath = relPath.generic();

            q->bind(1, item.relPath);
            if (q->fetch()) {
                item.existsInDb = true;
                item.dbMtime = q->getDouble(0);
                item.dbHash = q->getText(1);
            }
            q->reset();

            planned.push_back(std::move(item));
        }

        return planned;
    }

    // Threads wanted to hash and parse files while indexing (DDB_INDEX_THREADS: N, 0 = every
    // core, default min(8, cores); 1 = serial). Parsing is CPU work: the threads beyond the
    // calling one take CPU tokens (forEachIndex).
    size_t indexThreads() {
        return static_cast<size_t>(parallel::threadsOption("DDB_INDEX_THREADS", 8));
    }

    template <class T>
    void appendTo(std::vector<T> &target, std::vector<T> &&items) {
        target.insert(target.end(), std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
    }

    // What COMPUTE made of a batch of planned items, each in input order: the entries to write,
    // the item-scoped failures (only when stopOnError is false) and the paths with nothing to write
    struct ComputedBatch {
        std::vector<ComputedAddItem> computed;
        std::vector<AddItemError> errors;
        std::vector<std::string> unchanged;
    };

    // What COMPUTE did with one planned item: an entry to write, no change, or an error
    struct ComputeOutcome {
        std::optional<ComputedAddItem> computed;
        std::optional<AddItemError> error;
        bool unchanged = false;
    };

    ComputeOutcome computeAddEntry(const PlannedAddItem &item, const fs::path &directory, bool stopOnError,
                                   const KnownHashes *knownHashes,
                                   const std::shared_ptr<SogFolderCache> &sogFolders) {
        ComputeOutcome outcome;
        Entry e;
        bool add = false;
        std::optional<double> observedMtime;

        const std::string *knownHash = trustedHash(knownHashes, item.relPath, item.absPath, observedMtime);

        if (knownHash != nullptr) {
            e.hash = *knownHash;
            if (observedMtime)
                e.mtime = static_cast<time_t>(std::floor(*observedMtime));
            add = !item.existsInDb;
            if (!add && *knownHash == item.dbHash) {
                outcome.unchanged = true;
                return outcome;
            }
        } else if (item.existsInDb) {
            double fileMtime = 0;
            const auto status = checkUpdate(e, item.absPath, item.dbMtime, item.dbHash, &fileMtime);
            observedMtime = fileMtime;
            if (status == FileStatus::NotModified) {
                outcome.unchanged = true;
                return outcome;
            }
        } else {
            add = true;
        }

        const auto fail = [&](const char *code, const std::exception &ex) {
            if (stopOnError) throw;
            outcome.error = AddItemError{item.relPath, code, ex.what()};
            return outcome;
        };

        try {
            // Read before the content, so a write during the parse shows up at commit
            if (!observedMtime) {
                observedMtime = io::Path(item.absPath).getModifiedTimePrecise();
                e.mtime = static_cast<time_t>(std::floor(*observedMtime));
            }

            // parseEntry() skips re-hashing if checkUpdate() already set e.hash.
            FingerprintContext ctx;
            ctx.sogFolders = sogFolders;
            parseEntry(item.absPath, directory, e, true, ctx);
        } catch (const AppException &ex) {
            // Only item-scoped failures become an item error; anything else aborts the batch.
            const char *code = addErrorCode(ex);
            if (code == nullptr) throw;
            return fail(code, ex);
        }

        ComputedAddItem ci;
        ci.isUpdate = !add;
        ci.observedMtime = *observedMtime;
        ci.observedSize = static_cast<long long>(e.size);
        ci.entry = std::move(e);
        outcome.computed = std::move(ci);
        return outcome;
    }

    // COMPUTE: hashing, fingerprinting, EXIF/GDAL/PDAL metadata extraction. No transaction is
    // held during this phase; this is the part that used to run for the whole duration of the
    // write lock. Items are independent, so they run on indexThreads() threads; the
    // results, errors and unchanged paths keep the input order.
    //
    // Item-scoped exceptions (FSException, GDALException, PDALException, JSONException,
    // IndexException) are captured into `errors` when `stopOnError` is false; with
    // `stopOnError` true they propagate and abort the whole call, matching addToIndex()'s
    // original all-or-nothing semantics (the exception of the first failed item in input
    // order, as a serial loop would). Database-scoped exceptions (DBException,
    // DBBusyException, bad_alloc, anything else) always propagate.
    //
    // `knownHashes` (relative path -> SHA-256) holds hashes the caller already trusts: those
    // files are never hashed, and an indexed one is updated when its hash differs.
    ComputedBatch computeAddEntries(const std::vector<PlannedAddItem> &planned,
                                    const fs::path &directory, bool stopOnError,
                                    const KnownHashes *knownHashes = nullptr) {
        std::vector<ComputeOutcome> outcomes(planned.size());
        // The folders of an unbundled SOG splat are looked at once for the whole batch
        const auto sogFolders = std::make_shared<SogFolderCache>();
        parallel::forEachIndex(planned.size(), indexThreads(), [&](size_t i) {
            outcomes[i] = computeAddEntry(planned[i], directory, stopOnError, knownHashes, sogFolders);
        });

        ComputedBatch batch;
        batch.computed.reserve(planned.size());
        for (size_t i = 0; i < outcomes.size(); i++) {
            auto &outcome = outcomes[i];
            if (outcome.computed)
                batch.computed.push_back(std::move(*outcome.computed));
            else if (outcome.error)
                batch.errors.push_back(std::move(*outcome.error));
            else if (outcome.unchanged)
                batch.unchanged.push_back(planned[i].relPath);
        }

        return batch;
    }

    // What COMMIT did with the computed items: the entries written (Entry + isUpdate), the files
    // that changed under us (absolute paths, to re-plan) and the paths a concurrent writer had
    // already committed identically
    struct CommitOutcome {
        std::vector<std::pair<Entry, bool>> accepted;
        std::vector<fs::path> conflicts;
        std::vector<std::string> unchanged;
    };

    // Whether the file of a computed item changed (or is gone) since COMPUTE
    bool changedSinceCompute(const fs::path &absPath, const ComputedAddItem &ci) {
        return fileChangedSince(absPath, ci.observedMtime, ci.observedSize);
    }

    // INSERT of the entry (insertQ is the statement of commitAddEntries)
    void doInsert(Statement *insertQ, const Entry &e, double mtime) {
        insertQ->bind(1, e.path);
        insertQ->bind(2, e.hash);
        insertQ->bind(3, entryTypeValue(e.type));
        insertQ->bind(4, e.properties.dump());
        insertQ->bind(5, mtime);
        insertQ->bind(6, static_cast<long long>(e.size));
        insertQ->bind(7, e.depth);
        insertQ->bind(8, e.point_geom.toWkt());
        insertQ->bind(9, e.polygon_geom.toWkt());
        insertQ->execute();
    }

    // COMMIT: Transaction(Immediate); re-verify (mtime,size) to guard against a file that
    // changed between COMPUTE and COMMIT (TOCTOU), then
    // INSERT/UPDATE. Only row writes happen inside the lock — milliseconds, not seconds.
    // Items whose (mtime,size) changed since COMPUTE are reported via `conflicts` (absolute
    // paths) instead of being written with stale metadata; the caller decides whether to
    // re-plan them (addToIndexEx) or let them self-heal on the next add/rescan (addToIndex).
    CommitOutcome commitAddEntries(Database *db, const std::vector<ComputedAddItem> &computed,
                                   const fs::path &directory, const AddCallback &callback) {
        CommitOutcome outcome;
        if (computed.empty())
            return outcome;

        auto insertQ = db->query(
            "INSERT INTO entries (path, hash, type, properties, mtime, size, depth, "
            "point_geom, polygon_geom) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, GeomFromText(?, 4326), GeomFromText(?, "
            "4326))");
        const auto updateQ = db->query(updateEntrySql());
        const auto recheckQ = db->query("SELECT mtime,hash FROM entries WHERE path=?");

        Transaction tx(db);

        // Buffered locally and only merged into the outcome after a successful commit, so a
        // canceled/rolled-back batch never reports rolled-back writes as committed.
        std::vector<std::pair<Entry, bool>> tentative;

        for (auto &ci : computed) {
            const fs::path absPath = directory / io::Path(io::fromUtf8(ci.entry.path)).get();

            // Re-validate filesystem state (mtime/size) between COMPUTE and COMMIT, with one
            // stat. Directories use logical size (0, or aggregate for nested DroneDBs), so
            // only the size of regular files is compared.
            if (changedSinceCompute(absPath, ci)) {
                LOGD << "Skipping '" << ci.entry.path
                    << "': changed between compute and commit (will be re-detected next add)";
                outcome.conflicts.push_back(absPath);
                continue;
            }

            // Re-query under the write transaction to handle the concurrent-add race.
            // The add/update decision was made in PLAN without a lock; another writer may
            // have committed a row with the same path before this transaction.
            recheckQ->bind(1, ci.entry.path);
            const bool stillAbsent = !recheckQ->fetch();
            const double dbMtime = stillAbsent ? 0 : recheckQ->getDouble(0);
            const std::string dbHash = stillAbsent ? "" : recheckQ->getText(1);
            recheckQ->reset();

            bool actuallyInsert = !ci.isUpdate;
            if (!stillAbsent && !ci.isUpdate) {
                // Planned as INSERT but row now exists (concurrent add) — convert to UPDATE
                if (io::sameModifiedTime(dbMtime, ci.observedMtime) && dbHash == ci.entry.hash) {
                    // Unchanged — a concurrent writer already committed the identical
                    // row. Report the path (null-guarded) so the completeness contract
                    // holds: every input lands in exactly one of entries/unchanged/errors.
                    outcome.unchanged.push_back(ci.entry.path);
                    continue;
                }
                actuallyInsert = false; // treat as UPDATE instead
            } else if (stillAbsent && ci.isUpdate) {
                // Planned as UPDATE but row was deleted — re-plan via conflict retry
                LOGD << "Skipping '" << ci.entry.path
                    << "': update plan stale, row no longer exists (will be re-planned)";
                outcome.conflicts.push_back(absPath);
                continue;
            }

            if (actuallyInsert) {
                doInsert(insertQ.get(), ci.entry, ci.observedMtime);
            } else {
                doUpdate(updateQ.get(), ci.entry, ci.observedMtime);
            }

            // Both report "updated", the opposite of "inserted"
            const bool updated = !actuallyInsert;
            tentative.push_back({ci.entry, updated});

            if (callback != nullptr)
                if (!callback(ci.entry, updated)) {
                    // tx's destructor rolls back; log it explicitly so a canceled batch
                    // is never a silent loss.
                    LOGD << "Add operation canceled by callback, rolling back transaction";
                    return outcome;
                }
        }

        tx.commit();

        outcome.accepted = std::move(tentative);
        return outcome;
    }

    } // namespace

    namespace {

    // The modified time the index has for `path`, with its sub-second part (an Entry has the seconds).
    // What parses an entry again and does not read its content stores this one, not the one of the file:
    // with that, the index would say that a file edited and not added is the one it has.
    class StoredMtimes {
        std::unique_ptr<Statement> q;

    public:
        explicit StoredMtimes(Database *db) : q(db->query("SELECT mtime FROM entries WHERE path=?")) {}

        std::optional<double> operator()(const std::string &path) {
            q->bind(1, path);
            std::optional<double> mtime;
            if (q->fetch())
                mtime = q->getDouble(0);
            q->reset();
            return mtime;
        }
    };

    } // namespace

    namespace {

    // Parses again the indexed entry at `path`, whose file did not change (its hash is kept), after a change
    // to a file it takes something from, and writes it with the modified time the index has. With
    // onlyWhenChanged, an entry whose properties and geometries come out the same is not written. Returns the
    // entry as it was and as it is, when the new one was written.
    struct Reparsed {
        Entry old;
        Entry fresh;
    };

    std::optional<Reparsed> reparseUnchangedFile(Database *db, const fs::path &directory, Statement &updateQ,
                                              StoredMtimes &storedMtime, const std::string &path,
                                              bool onlyWhenChanged) {
        const auto found = getEntry(db, path);
        const auto mtime = storedMtime(path);
        if (!found || !mtime)
            return std::nullopt;
        const Entry &old = *found;

        Entry fresh;
        fresh.hash = old.hash; // content unchanged: skip re-hashing
        parseEntry(directory / io::Path(io::fromUtf8(path)).get(), directory, fresh, true);
        if (onlyWhenChanged && fresh.type == old.type && fresh.properties == old.properties &&
            fresh.point_geom.toWkt() == old.point_geom.toWkt() &&
            fresh.polygon_geom.toWkt() == old.polygon_geom.toWkt())
            return std::nullopt;

        Transaction tx(db);
        doUpdate(&updateQ, fresh, *mtime);
        tx.commit();
        return Reparsed{old, std::move(fresh)};
    }

    // Adds the entries of `more` to `entries`, each path once (the last one written wins)
    void mergeRefreshed(std::vector<Entry> &entries, std::vector<Entry> more) {
        for (auto &e : more) {
            const auto same = std::find_if(entries.begin(), entries.end(),
                                           [&](const Entry &known) { return known.path == e.path; });
            if (same != entries.end())
                *same = std::move(e);
            else
                entries.push_back(std::move(e));
        }
    }

    // The entries of the types that take their georeference from a sidecar (readsLocalFrameGeoref) that
    // the georeference sidecar at `sidecarPath` may give it to (localFrameGeorefDependants)
    std::vector<std::string> georefDependantsOf(Database *db, const std::string &sidecarPath) {
        std::vector<std::string> paths;
        const auto scopes = localFrameGeorefDependants(sidecarPath);
        if (scopes.empty())
            return paths;
        std::vector<EntryType> types;
        for (const EntryHandler *handler : entryHandlers())
            if (handler->readsLocalFrameGeoref())
                types.push_back(handler->type());
        if (types.empty())
            return paths;

        for (const auto &scope : scopes) {
            SqlConditions conditions;
            conditions.addEntryTypes("type", types);
            if (!scope.folder.empty())
                conditions.add(descendantsPredicate(scope.folder, "path"));
            const auto q = db->query("SELECT path FROM entries" + conditions.whereClause());
            conditions.bind(*q);
            while (q->fetch()) {
                std::string path = q->getText(0);
                if (scope.contains(path) && std::find(paths.begin(), paths.end(), path) == paths.end())
                    paths.push_back(std::move(path));
            }
            q->reset();
        }
        return paths;
    }

    // An entry that takes something from a sidecar, and how its build depends on the sidecar
    struct SidecarDependant {
        std::string path;
        // Its build reads the sidecar and keeps its name (a main file of a SidecarRule, built under the key of its
        // content): the build it has is stale, and the entry is written whether it changed or not. Otherwise the
        // sidecar gives the entry something its build is named by (the georeference of a model or a splat): the
        // entry is written when it changes, and its old build stays under the old name.
        bool buildReadsSidecar = false;
    };

    // The entries the file at `sidecarPath` gives something to, by the two tables of sidecars: the main files of a
    // sidecar of the entry handlers' SidecarRules (the .shx, .dbf, .prj and .cpg of a shapefile, the .prj of a
    // drawing, the .xsd and .gfs of a GML: findSidecarMains), and the models and splats a georeference sidecar may
    // georeference (localFrameGeorefDependants). Each path once.
    std::vector<SidecarDependant> sidecarDependantsOf(Database *db, const std::string &sidecarPath) {
        std::vector<SidecarDependant> dependants;
        for (auto &main : findSidecarMains(db, sidecarPath))
            dependants.push_back({std::move(main), true});
        for (auto &path : georefDependantsOf(db, sidecarPath))
            if (std::none_of(dependants.begin(), dependants.end(),
                             [&](const SidecarDependant &d) { return d.path == path; }))
                dependants.push_back({std::move(path), false});
        return dependants;
    }

    // Drops what is built of `e` (the artifacts in the folder of its build key), made with sidecars that are no
    // longer as they were: the next build makes it again, and a build without force of the entry or of any of its
    // sidecars does nothing while it is there
    void dropStaleBuild(Database *db, const Entry &e) {
        const EntryHandler &handler = entryHandler(e.type);
        // A GeoPackage kept open for WFS/OGC queries would block this on Windows
        const fs::path out = db->buildDirectory() / io::fromUtf8(handler.buildKey(e));
        releaseCachedFiles(out);
        for (const auto &folder : handler.artifactFolders(true))
            io::assureIsRemoved(out / folder);
    }

    // Parses again the entry of `dependant` after a change to `cause` (a sidecar, or the place of the entry) and
    // writes it by the rule of SidecarDependant; a stale build is dropped, so the next build (the sidecar's own,
    // or any later one) makes it again. Returns the entry as it was and as it is written. Best effort: the add,
    // rescan, removal or move is committed already and is never reported as failed.
    std::optional<Reparsed> refreshDependant(Database *db, const fs::path &directory, Statement &updateQ,
                                             StoredMtimes &storedMtime, const SidecarDependant &dependant,
                                             const std::string &cause) {
        try {
            auto reparsed = reparseUnchangedFile(db, directory, updateQ, storedMtime, dependant.path,
                                                 !dependant.buildReadsSidecar);
            if (!reparsed)
                return std::nullopt;
            if (dependant.buildReadsSidecar)
                dropStaleBuild(db, reparsed->old);
            LOGD << "Refreshed " << dependant.path << " after a change to " << cause;
            return reparsed;
        } catch (const std::exception &e) {
            LOGW << "Cannot refresh " << dependant.path << " after a change to " << cause << ": " << e.what();
            return std::nullopt;
        }
    }

    // The entry of `dependant` was written by the same add as `cause`, parsed with it there, so it is not parsed
    // again. Its build key is the one of its content, whose build may be there already, made with other sidecars: a
    // .shp put back as it was before, in the same add as a .dbf that is new, finds the build made without the .dbf.
    // It is dropped, as refreshDependant drops it, since a build without force of the .shp or of its .dbf would
    // find it complete. A model or a splat names its build by its georeference, which its entry has now. Best
    // effort, as refreshDependant.
    void dropBuildParsedWith(Database *db, const SidecarDependant &dependant, const std::string &cause) {
        if (!dependant.buildReadsSidecar)
            return;
        try {
            if (const auto e = getEntry(db, dependant.path)) {
                dropStaleBuild(db, *e);
                LOGD << "Dropped the build of " << dependant.path << " made before " << cause;
            }
        } catch (const std::exception &e) {
            LOGW << "Cannot drop the build of " << dependant.path << " after a change to " << cause << ": "
                 << e.what();
        }
    }

    } // namespace

    bool givesOtherEntries(const std::string &path) {
        return !sidecarMainExtensions(path).empty() || !localFrameGeorefDependants(path).empty();
    }

    std::vector<Entry> refreshSidecarDependants(Database *db, const fs::path &directory,
                                                const std::vector<std::string> &paths, bool removed,
                                                const std::set<std::string> &parsedWithThem,
                                                std::map<std::string, std::string> *keysBefore) {
        std::vector<Entry> refreshed;
        if (paths.empty())
            return refreshed;

        // A removed sidecar is usually still on disk at this point (hosts delete the
        // file after the index entry): it must not give anything to the other entries.
        std::vector<fs::path> ignored;
        if (removed)
            for (const auto &path : paths)
                ignored.push_back(directory / io::Path(io::fromUtf8(path)).get());
        cad::IgnoredSidecarScope ignore(ignored);

        const auto updateQ = db->query(updateEntrySql());
        StoredMtimes storedMtime(db);
        for (const auto &sidecar : paths) {
            // The files of a folder arrive in any order (an upload sends them one by one, or several at a time):
            // a shapefile indexed before its .shx has no layers, one built before its .dbf or .prj has no
            // attributes or the wrong coordinates, a model indexed before its coords.txt no georeference. The
            // sidecar's add, change or removal parses them again.
            std::vector<SidecarDependant> dependants;
            try {
                dependants = sidecarDependantsOf(db, sidecar);
            } catch (const std::exception &e) {
                LOGW << "Cannot list the entries that take something from " << sidecar << ": " << e.what();
                continue;
            }
            for (const auto &dependant : dependants) {
                if (parsedWithThem.count(dependant.path) != 0) {
                    dropBuildParsedWith(db, dependant, sidecar);
                    continue;
                }
                if (auto reparsed = refreshDependant(db, directory, *updateQ, storedMtime, dependant, sidecar)) {
                    // The key the entry had before the first refresh of this call
                    if (keysBefore != nullptr)
                        keysBefore->emplace(dependant.path, entryHandler(reparsed->old.type).buildKey(reparsed->old));
                    mergeRefreshed(refreshed, {std::move(reparsed->fresh)});
                }
            }
        }
        return refreshed;
    }

    void refreshMovedMain(Database *db, const fs::path &directory, const Entry &source, const std::string &dest) {
        // The files next to the two names that a build of either reads
        std::vector<fs::path> sidecars;
        for (const std::string &path : {source.path, dest})
            for (auto &file : sidecarFilesOf(directory / io::Path(io::fromUtf8(path)).get()))
                sidecars.push_back(std::move(file));
        if (sidecars.empty())
            return;  // neither name is that of a main file

        const bool hasSidecar = std::any_of(sidecars.begin(), sidecars.end(), [](const fs::path &file) {
            std::error_code ec;
            return fs::exists(file, ec);
        });
        if (!hasSidecar && io::lowerExtension(io::fromUtf8(source.path)) == io::lowerExtension(io::fromUtf8(dest)) &&
            !entryHandler(source.type).renameChangesMetadata(source, dest))
            return;

        const auto updateQ = db->query(updateEntrySql());
        StoredMtimes storedMtime(db);
        refreshDependant(db, directory, *updateQ, storedMtime, {dest, hasSidecar}, "its move from " + source.path);
    }

    std::vector<Entry> refreshLocalFrameGeoref(Database *db, const fs::path &directory,
                                               const std::vector<std::string> &paths, const std::string &cause) {
        std::vector<Entry> refreshed;
        if (paths.empty())
            return refreshed;
        const auto updateQ = db->query(updateEntrySql());
        StoredMtimes storedMtime(db);
        for (const auto &path : paths)
            if (auto reparsed = refreshDependant(db, directory, *updateQ, storedMtime, {path, false}, cause))
                mergeRefreshed(refreshed, {std::move(reparsed->fresh)});
        return refreshed;
    }

    namespace {

    bool isImageFamily(EntryType type) {
        return type == EntryType::Image || type == EntryType::GeoImage || type == EntryType::Panorama ||
               type == EntryType::GeoPanorama;
    }

    // The textures of an unbundled SOG splat are plain files (FR-UPL-09), but the type of a file is
    // decided when it is indexed: a texture indexed before its lod-meta.json or meta.json (a folder
    // uploaded file by file, in any order and at the same time) is an image. After an add, the
    // image-family entries that are SOG textures by the rule of sog_layout.h become Generic: those
    // below an added lod-meta.json or meta.json, and the added ones (their marker may have arrived
    // while they were read). Their pending markers and the artifacts of their old type go.
    // Runs after the add transaction; best effort: the add is never reported as failed.
    // The entries of the add that change are updated in `entries`.
    void retypeSogTextures(Database *db, const fs::path &directory, std::vector<std::pair<Entry, bool>> &entries,
                           size_t first) {
        std::set<std::string> candidates;
        std::set<std::string> markerFolders;
        for (size_t i = first; i < entries.size(); i++) {
            const Entry &e = entries[i].first;
            const fs::path path = io::Path(io::fromUtf8(e.path)).get();
            if (isImageFamily(e.type) && isSogTextureName(path))
                candidates.insert(e.path);
            else if (!isFolderType(e.type) && isSogMarkerName(path)) {
                const auto slash = e.path.rfind('/');
                markerFolders.insert(slash == std::string::npos ? std::string() : e.path.substr(0, slash));
            }
        }

        try {
            for (const auto &folder : markerFolders) {
                SqlConditions conditions;
                conditions.addEntryTypes("type", {EntryType::Image, EntryType::GeoImage, EntryType::Panorama,
                                                  EntryType::GeoPanorama});
                if (!folder.empty())
                    conditions.add(descendantsPredicate(folder, "path"));
                const auto q = db->query("SELECT path FROM entries" + conditions.whereClause());
                conditions.bind(*q);
                while (q->fetch()) {
                    std::string path = q->getText(0);
                    if (isSogTextureName(io::Path(io::fromUtf8(path)).get()))
                        candidates.insert(std::move(path));
                }
                q->reset();
            }
            if (candidates.empty())
                return;

            const auto sogFolders = std::make_shared<SogFolderCache>();
            StoredMtimes storedMtime(db);
            struct Retyped {
                Entry old;
                Entry fresh;
                double mtime = 0;
            };
            std::vector<Retyped> retyped;
            for (const auto &path : candidates) {
                const fs::path absPath = directory / io::Path(io::fromUtf8(path)).get();
                if (!isUnbundledSogTexture(absPath, directory, *sogFolders))
                    continue;
                auto old = getEntry(db, path);
                if (!old || !isImageFamily(old->type))
                    continue;
                const auto mtime = storedMtime(path);
                if (!mtime)
                    continue;

                try {
                    Retyped r;
                    r.fresh.hash = old->hash; // content unchanged: skip re-hashing
                    FingerprintContext ctx;
                    ctx.sogFolders = sogFolders;
                    parseEntry(absPath, directory, r.fresh, true, ctx);
                    if (isImageFamily(r.fresh.type))
                        continue;
                    r.old = std::move(*old);
                    r.mtime = *mtime;
                    retyped.push_back(std::move(r));
                } catch (const AppException &ex) {
                    LOGW << "Cannot read " << path << " again as a texture of a SOG splat: " << ex.what();
                }
            }
            if (retyped.empty())
                return;

            {
                const auto updateQ = db->query(updateEntrySql());
                Transaction tx(db);
                for (const auto &r : retyped)
                    doUpdate(updateQ.get(), r.fresh, r.mtime);
                tx.commit();
            }

            const fs::path buildDirectory = db->buildDirectory();
            for (const auto &r : retyped) {
                LOGD << "Indexed " << r.old.path << " as a texture of an unbundled SOG splat, not an image";
                const auto &handler = entryHandler(r.old.type);
                const std::string key = handler.buildKey(r.old);
                std::error_code ec;
                fs::remove(pendingMarkerPath(buildDirectory, key, r.old.path), ec);
                if (ec) {
                    LOGW << "Cannot remove the pending marker of " << r.old.path << ": " << ec.message();
                }
                const fs::path out = buildDirectory / io::fromUtf8(key);
                // A file of the old artefacts kept open (raster cache) would block this on Windows
                releaseCachedFiles(out);
                for (const auto &folder : handler.artifactFolders(true))
                    io::assureIsRemoved(out / folder);

                for (size_t i = first; i < entries.size(); i++)
                    if (entries[i].first.path == r.old.path) {
                        const time_t mtime = entries[i].first.mtime;
                        entries[i].first = r.fresh;
                        entries[i].first.mtime = mtime;
                    }
            }
        } catch (const std::exception &ex) {
            // The add is already committed: never report it as failed
            LOGW << "Cannot index the textures of an unbundled SOG splat as files: " << ex.what();
        }
    }

    // What follows a committed add of entries (added or updated): the textures of an unbundled
    // SOG splat become files, the entries that take something from an added sidecar (the shapefile of a .dbf, .shx
    // or .prj, the drawing of a .prj, the models of a coords.txt) are refreshed, and the builds that
    // await one of the added files are released. Returns the entries refreshed besides those of the add.
    std::vector<Entry> afterEntriesIndexed(Database *db, const fs::path &directory,
                                           std::vector<std::pair<Entry, bool>> &entries, size_t first = 0) {
        retypeSogTextures(db, directory, entries, first);
        std::vector<std::string> sidecarPaths;
        std::vector<std::string> filePaths;
        for (size_t i = first; i < entries.size(); i++) {
            const Entry &e = entries[i].first;
            if (isFolderType(e.type))
                continue;
            if (givesOtherEntries(e.path)) sidecarPaths.push_back(e.path);
            filePaths.push_back(e.path);
        }
        // An entry of the add itself was parsed with the sidecar already there, and is reported with the add
        auto refreshed = refreshSidecarDependants(db, directory, sidecarPaths, false,
                                                  std::set<std::string>(filePaths.begin(), filePaths.end()));
        releasePendingBuildsAwaiting(db, filePaths);
        return refreshed;
    }

    // addToIndex() with optional trusted hashes (see computeAddEntries)
    void addPathsToIndex(Database *db, const std::vector<std::string> &paths, const KnownHashes *knownHashes,
                         AddCallback callback)
    {
        if (paths.empty())
            return; // Nothing to do
        const fs::path directory = db->rootDirectory();
        // Index exactly what was asked when the caller knows the hashes (applyDelta lists every
        // path it adds): walking a folder could pick up files it did not add.
        auto pathList = getIndexPathList(directory, paths, true, /*recursive=*/knownHashes == nullptr);

        // stopOnError: nothing lands in errors; unchanged and conflicting paths are not reported
        const auto planned = planAddCandidates(db, pathList, directory);
        const auto batch = computeAddEntries(planned, directory, /*stopOnError=*/true, knownHashes);
        auto committed = commitAddEntries(db, batch.computed, directory, callback);
        afterEntriesIndexed(db, directory, committed.accepted);
    }

    } // namespace

    void addToIndex(Database *db, const std::vector<std::string> &paths,
                    AddCallback callback)
    {
        addPathsToIndex(db, paths, nullptr, callback);
    }

    void addToIndexWithHashes(Database *db, const std::vector<KnownFile> &files, AddCallback callback)
    {
        const auto knownHashes = toKnownHashes(files, db->rootDirectory());
        addPathsToIndex(db, pathsOf(files), &knownHashes, callback);
    }

    // The listed paths that cannot be indexed (expandIndexPaths) are item errors "INDEX", so that
    // every listed path is in entries, unchanged or errors. With stopOnError the first one
    // aborts the call before anything is indexed, like any other item error.
    static void reportRejectedPaths(const std::vector<RejectedPath> &rejected, const fs::path &directory,
                                    bool stopOnError, AddResult &result)
    {
        for (const auto &r : rejected) {
            const std::string relPath = io::Path(r.path).relativeTo(directory).generic();
            if (stopOnError)
                throw IndexException(relPath + ": " + r.reason);
            result.errors.push_back({relPath, "INDEX", r.reason});
        }
    }

    // addToIndexEx() with optional known hashes (see computeAddEntries)
    static void addPathsToIndexEx(Database *db, const std::vector<std::string> &paths, const AddOptions &options,
                                  AddResult &result, AddCallback callback, const KnownHashes *knownHashes)
    {
        if (paths.empty())
            return; // Nothing to do
        const fs::path directory = db->rootDirectory();
        // Files with known hashes are indexed exactly as listed (see addPathsToIndex)
        const bool recursive = options.recursive && knownHashes == nullptr;
        auto expanded = expandIndexPaths(directory, paths, true, recursive);
        reportRejectedPaths(expanded.rejected, directory, options.stopOnError, result);
        auto pathList = std::move(expanded.paths);

        // Clamp negative retries: a negative value would skip the loop entirely
        // and report every item as a CONFLICT without attempting indexing.
        const int maxRetries = options.maxConflictRetries < 0 ? AddOptions{}.maxConflictRetries : options.maxConflictRetries;
        const size_t firstNewEntry = result.entries.size();

        for (int pass = 0; pass <= maxRetries && !pathList.empty(); ++pass) {
            const auto planned = planAddCandidates(db, pathList, directory);
            auto batch = computeAddEntries(planned, directory, options.stopOnError, knownHashes);
            // Reported even when the commit throws: they are final
            appendTo(result.errors, std::move(batch.errors));
            appendTo(result.unchanged, std::move(batch.unchanged));

            auto committed = commitAddEntries(db, batch.computed, directory, callback);
            appendTo(result.entries, std::move(committed.accepted));
            appendTo(result.unchanged, std::move(committed.unchanged));

            pathList = std::move(committed.conflicts); // bounded re-plan: only what actually changed under us
        }

        for (auto &p : pathList) {
            io::Path relPath = io::Path(p).relativeTo(directory);
            result.errors.push_back({relPath.generic(), "CONFLICT", "File kept changing during indexing"});
        }

        mergeRefreshed(result.changed, afterEntriesIndexed(db, directory, result.entries, firstNewEntry));
        // An entry of the add (a later pass of a conflict) is not reported twice
        result.changed.erase(std::remove_if(result.changed.begin(), result.changed.end(),
                                            [&](const Entry &r) {
                                                return std::any_of(result.entries.begin(), result.entries.end(),
                                                                   [&](const auto &e) { return e.first.path == r.path; });
                                            }),
                             result.changed.end());
    }

    void addToIndexEx(Database *db, const std::vector<std::string> &paths,
                      const AddOptions &options, AddResult &result, AddCallback callback)
    {
        addPathsToIndexEx(db, paths, options, result, callback, nullptr);
    }

    void addToIndexEx(Database *db, const std::vector<KnownFile> &files,
                      const AddOptions &options, AddResult &result, AddCallback callback)
    {
        const auto knownHashes = toKnownHashes(files, db->rootDirectory());
        addPathsToIndexEx(db, pathsOf(files), options, result, callback, &knownHashes);
    }

} // namespace ddb

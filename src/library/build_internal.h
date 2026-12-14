/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef BUILD_INTERNAL_H
#define BUILD_INTERNAL_H

// Private to the build implementation (build.cpp, build_dispatch.cpp,
// pending_markers.cpp, build_cleanup.cpp): not installed, not part of the API.

#include <chrono>
#include <ctime>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "build_manifest.h"
#include "dbops.h"
#include "entry_handler.h"
#include "fs.h"
#include "json_fwd.h"
#include "statement.h"

namespace ddb {

// Reads an indexed entry by path; nothing when there is none.
using EntryLookup = std::function<std::optional<Entry>(const std::string&)>;
// The indexed paths that start with a prefix (byte-wise), in any order.
using PrefixLookup = std::function<std::vector<std::string>(const std::string&)>;

// ---- Build rules (build.cpp) ----------------------------------------------

// What a build of an entry produces, and where.
struct BuildTarget {
    // The entry whose artifacts are built: the entry itself, or the main file a
    // sidecar belongs to (the .shp of a .dbf). Type dispatch, the input path and
    // the build key all come from it. Its properties hold at least the ones the build rules of its
    // type read (EntryHandler::buildPropertyKeys).
    Entry entry;
    // The build key of entry (handler->buildKey()): the name of its folder "<build root>/<key>/", and
    // the stem of its pending marker (build_layout.h)
    std::string key;
    // Output subfolder in "<build root>/<key>/" (handler->subfolder())
    std::string subfolder;
    // The registered handler of entry.type: builds it and checks its completeness
    const EntryHandler* handler = nullptr;
    // The requested entry is a sidecar of `entry` (its build is the one of entry, forced or not as asked)
    bool viaDependency = false;
};

// The indexed main files of the sidecar at path, in lookup order (see findSidecarMains
// in build.h); siblings lists the indexed paths with a prefix.
std::vector<std::string> findSidecarMains(const std::string& path, const PrefixLookup& siblings);

// The build target of an entry, or nothing when neither the entry nor a main
// file it is a sidecar of is buildable. siblings finds the main files, lookup
// reads them.
std::optional<BuildTarget> resolveBuildTarget(const Entry& e, const EntryLookup& lookup,
                                              const PrefixLookup& siblings);
// Same, reading the index of db.
std::optional<BuildTarget> resolveBuildTarget(Database* db, const Entry& e);

// The indexed paths of db that start with prefix (one range scan of the path index)
std::vector<std::string> indexedPathsWithPrefix(Database* db, const std::string& prefix);

// The columns of the entry properties the build rules of every type read
// (EntryHandler::buildPropertyKeys), for a query of the index that reads entries for their builds,
// and what an entry has of them in a row. The keys are those of the handlers registered when it is
// made: a query prepared with sql() is read with read() of the same object.
class BuildPropertyColumns {
  public:
    BuildPropertyColumns();
    // "properties -> '$.<key>', ...": the JSON text of each property (NULL when it is absent)
    const std::string& sql() const { return sql_; }
    // The number of columns of sql()
    int columnCount() const { return keys_.empty() ? 1 : static_cast<int>(keys_.size()); }
    // The properties of the entry of a row (an object, also when it has none) whose columns from
    // `first` are sql(): the ones the build rules of `type` read
    json read(const Statement& row, int first, EntryType type) const;

  private:
    std::vector<std::string> keys_;
    std::string sql_;
};

// The build key of an entry from the index columns `hash` and `type`, and its properties as
// BuildPropertyColumns::read gives them
std::string buildKeyOfRow(const std::string& hash, EntryType type, const json& properties);

// The entries whose build has a given key: files with the same content (and the same georeference, for
// the types whose build depends on it) share one build folder. The query is prepared once.
class EntriesOfBuildKey {
  public:
    explicit EntriesOfBuildKey(Database* db);
    // The types of the entries of db with this build key (one per entry, sorted); empty when no entry has it
    std::vector<EntryType> types(const std::string& key);

  private:
    BuildPropertyColumns properties_;
    std::unique_ptr<Statement> byHash_;
};

// Called with the path, the content hash and the build key of an indexed entry
using IndexedBuildVisitor =
    std::function<void(const std::string& path, const std::string& hash, const std::string& key)>;
// Calls visit for every entry of db that has a hash (the files): the build keys the index holds, so a
// cleanup keeps the folders and the markers they name and removes the others
void forEachIndexedBuild(Database* db, const IndexedBuildVisitor& visit);

// The build targets of many entries of one index, with two prepared statements reused for
// every lookup (getBuildStatus, the build manifest): only path, hash, type, the properties the
// build rules read and the footprint of the types whose rules read it are read.
class IndexBuildTargets {
  public:
    explicit IndexBuildTargets(Database* db);
    // Reads path, hash and type of the entry at path, and the properties (BuildPropertyColumns)
    // and the footprint (EntryHandler::buildReadsFootprint) its build rules read; nothing when
    // there is none
    std::optional<Entry> lookup(const std::string& path);
    // resolveBuildTarget() over this index
    std::optional<BuildTarget> resolve(const Entry& e);

  private:
    BuildPropertyColumns properties_;
    std::unique_ptr<Statement> byPath_;
    std::unique_ptr<Statement> byPrefix_;
};

// ---- Artifact manifest (build_manifest.cpp) ---------------------------------

// One name in a directory listing
struct DirectoryName {
    std::string name;  // UTF-8 (io::toUtf8)
    bool directory = false;
};

// The content of a pending marker "<key>.<pathId>.pending" (pending_markers.cpp)
struct PendingMarker {
    // Unix time of the last attempt; 0 when the first line is not a valid timestamp
    time_t lastAttempt = 0;
    // Dependency names still missing at that attempt (dataset-relative, see PendingBuildInfo)
    std::vector<std::string> missingDependencies;

    // A build that waits for files the dataset lacks: no timer retries it (buildPending()
    // without force skips it); adding one of those files releases it
    // (releasePendingBuildsAwaiting())
    bool awaitsFiles() const { return !missingDependencies.empty(); }
};

// The filesystem queries of a build state read, one virtual call each, so a test can count
// them (the probe budget of DDBGetBuildArtifacts) or fake them. Every query is side-effect
// free: nothing is created, written, locked or removed.
class BuildProbe {
  public:
    virtual ~BuildProbe() = default;
    // The names directly inside dir; nothing when dir does not exist or cannot be read
    virtual std::optional<std::vector<DirectoryName>> list(const fs::path& dir) const;
    // A regular file exists at path
    virtual bool isFile(const fs::path& path) const;
    // The pending marker at path; nothing when there is none
    virtual std::optional<PendingMarker> readPendingMarker(const fs::path& path) const;
    // BuildLock::isHeld(outputFolder): never reclaims a stale lock
    virtual bool isLockHeld(const fs::path& outputFolder) const;
    // handler.isComplete(e, root): the rule of isBuildComplete() and getBuildStatus()
    virtual bool isComplete(const EntryHandler& handler, const Entry& e, const fs::path& root) const;
    // buildFileVersion(file): the version of an artifact that exists
    virtual std::string version(const fs::path& file) const;
};

// The real filesystem
const BuildProbe& filesystemBuildProbe();

// Reads the build state of entries of one index (one connection for a whole batch).
// A non-buildable entry costs no filesystem query. A buildable one costs:
//   1 listing of its build root "<build root>/<key>" (which also tells whether a lock file
//     exists, and which artifact folders do);
//   1 read of the pending marker of the entry ("<key>.<pathId>.pending");
//   1 lock probe, only when "<subfolder>.building" exists;
//   1 query per artifact folder that exists (a listing for file artifacts, the index file of
//     a directory artifact), a legacy artifact only while the role it stands in for is missing;
//   1 stat per artifact that exists, for its version (BuildArtifact::version);
//   the completeness check of getBuildStatus(), only when the state is neither building nor
//     pending and the build root exists.
class BuildStateReader {
  public:
    explicit BuildStateReader(Database* db, const BuildProbe& probe = filesystemBuildProbe());

    // Reads path, hash and type of the entry at path; nothing when there is none
    std::optional<Entry> lookup(const std::string& path) { return targets_.lookup(path); }
    // The build state of an indexed entry (path, hash and type are read)
    EntryBuild read(const Entry& e);

  private:
    IndexBuildTargets targets_;
    fs::path buildDirectory_;
    const BuildProbe& probe_;
};

// The artifacts of handler that exist under root, in manifest order: a file artifact when
// its file exists, a directory artifact when its index file exists; a legacy artifact only
// while the role it stands in for (fallbackFor) is missing. Each has its version (probe.version of
// its openedPath()). rootNames is the listing of root (probe.list(root)).
std::vector<BuildArtifact> existingArtifacts(const EntryHandler& handler, const fs::path& root,
                                             const std::vector<DirectoryName>& rootNames,
                                             const BuildProbe& probe);

// Removes, under root, the folders of the legacy artifacts of handler whose role has an artifact
// now (a build has just published it): the old output is stale and served no more. A legacy
// artifact whose role is still missing stays, so a failed build leaves the entry as it was.
// Best effort: a folder that cannot be removed is logged as a warning and left for the next
// call; this never throws for it, so the build that called it keeps its result.
void removeSupersededArtifacts(const EntryHandler& handler,
                               const fs::path& root,
                               const BuildProbe& probe);

// ---- Build dispatch (build_dispatch.cpp) ----------------------------------

// One build attempt of an entry (or of the main file it is a sidecar of).
void buildInternal(Database* db, const Entry& e, const std::string& outputPath, bool force,
                   const BuildOptions& options = {});

// Test seam: when set, a build attempt whose builder found dependencies missing calls it before
// it writes the pending marker (the window in which a dependency may arrive unseen by both the
// builder and the release on add). Empty outside tests; set it only while no build runs.
void setMissingDependencyHookForTesting(std::function<void()> hook);

// Test seam: when set, a build of an entry calls it each time it checks, right before it publishes, that the
// files it read did not change (with the number of the build, from 1), before it compares them: a test changes
// them there, at the one moment that decides. Empty outside tests; set it only while no build runs.
void setBeforePublishHookForTesting(std::function<void(int build)> hook);

// How many times the build of an entry builds while the files it reads change under it (the first build and
// the ones again): past it the build fails (AppException) and publishes nothing
constexpr int MaxBuildsOnChangingInputs = 3;

// Throws RetryableBuildException(LowDiskSpace) when the filesystem of dir has less free space
// than the free-disk floor (ProcessConfig::minFreeDiskMb: DDBConfigure "minFreeDiskMb", else
// DDB_MIN_FREE_DISK_MB, else 512 MiB; 0 disables the check) plus bytesToWrite, the size of what
// the caller is about to write there when it knows it (an archive to extract), before a build or
// a copy of build artifacts writes to it.
void ensureSufficientDiskSpace(const fs::path& dir, std::uintmax_t bytesToWrite = 0);

// ---- Pending markers (pending_markers.cpp) --------------------------------

// Minimum delay between two attempts of the same pending build, in seconds since the
// timestamp on the first line of its ".pending" file (buildPending(); force bypasses it).
inline constexpr time_t PendingRetryBackoffSeconds = 60;

// The first Unix second at which buildPending() (without force) retries a pending build last
// attempted at lastAttempt: lastAttempt + PendingRetryBackoffSeconds, saturated at the largest
// time_t. The one retry rule: buildPending() skips a marker while now < pendingRetryAfter(), and
// the build manifest and getPendingBuildInfo() report it as "retryAfter".
constexpr time_t pendingRetryAfter(time_t lastAttempt) {
    return lastAttempt > std::numeric_limits<time_t>::max() - PendingRetryBackoffSeconds
               ? std::numeric_limits<time_t>::max()
               : lastAttempt + PendingRetryBackoffSeconds;
}

// Replaces the pending marker with a fresh timestamp and the given dependency
// lines, through an atomic rename of a sibling. A failed write or rename is
// logged and returns false; the previous marker is then kept.
bool replacePendingMarker(const fs::path& pendingPath, const std::string& dependencyLines);

// Rewrites the marker at pendingPath in its released form: timestamp 0 and no dependency, so the
// build is due at once and awaits no file. Atomic like replacePendingMarker(); a failed write is
// logged and returns false, the previous marker is then kept.
bool releasePendingMarker(const fs::path& pendingPath);

// Where the dependency names of a marker of a build are looked for on disk
struct PendingDependencyLookup {
    // The dataset root: a name resolved against it is the form markers hold
    fs::path datasetRoot;
    // Dataset-relative paths of the entries the build is of, for names of an older marker,
    // which may be relative to the folder of the source file: such a name is also resolved
    // against the folder of each. Empty for the names a builder has just reported.
    std::vector<std::string> sourcePaths;
    // Further absolute paths (UTF-8) a builder looked in (BuildDepMissingException::getLookupPaths)
    std::vector<std::string> extraPaths;
};

// True when a regular file exists at a path that may satisfy one of the dependency names (see
// PendingDependencyLookup). For the names a builder has just reported it must look exactly where
// the builder looked: a file it finds and the builder does not would release a build that the
// builder defers again, retried forever. Names of an older marker are looked for in both forms:
// a false positive there costs one retry, after which the builder reports exact names.
// Never throws (a name it cannot resolve does not exist).
bool pendingDependencyExists(const std::vector<std::string>& names, const PendingDependencyLookup& where);

// Writes the marker at pendingPath (replacePendingMarker()) with the dependency names and then,
// when one of them exists on disk already, its released form. The order is what keeps a build
// from waiting for a file that arrived while it was being written: an add writes the file to
// disk before it indexes it and releases the markers that wait for it, and this checks the disk
// only after its own write, so either the add sees the awaiting marker or this sees the file.
// Returns false when the first write fails (the previous marker is kept).
bool writePendingMarker(const fs::path& pendingPath, const std::vector<std::string>& dependencies,
                        const PendingDependencyLookup& where);

// Releases the marker at pendingPath when dependencies (the names it holds) is not empty and one
// of them exists on disk (pendingDependencyExists()): the check that follows every write of a
// marker that may await files.
void releasePendingMarkerIfSatisfied(const fs::path& pendingPath, const std::vector<std::string>& dependencies,
                                     const PendingDependencyLookup& where);

// Releases (releasePendingMarker()) every marker of db that awaits one of the files at filePaths
// (dataset-relative paths of files just indexed: added, updated or moved there). A marker of an entry
// is released by the file it awaits: its name is dataset-relative, or relative to the folder of the entry
// (markers of older versions), compared case-insensitively. The same file name in another folder does
// not release it: the entry would be retried and find the build of its twin (the same content in
// another folder, D-020) complete without its own file. A marker of the layout before the build key
// (the marker of every entry of the content) is released by file name, wherever its folder is: a false match only
// costs one retry. Lists the build directory
// once per call and does nothing more when it has no marker. Best effort: it runs after the
// index change is committed, so failures are logged and never thrown.
void releasePendingBuildsAwaiting(Database* db, const std::vector<std::string>& filePaths);

// Releases (releasePendingMarker()) the marker at pendingPath, a marker of db, when it awaits a
// file of the same name as a file db indexes already (the rule of releasePendingBuildsAwaiting():
// file name, any folder, ignoring case): for a marker that arrives after the add of its file, as
// one copied from another dataset does. Never throws: failures are logged.
void releasePendingMarkerIfIndexed(Database* db, const fs::path& pendingPath);

// Replaces the marker at to with a copy of the marker at from (its timestamp and dependency
// lines), through the same atomic rename as replacePendingMarker(). Throws FSException when
// from cannot be read or to cannot be written; the previous marker at to is then kept.
void copyPendingMarker(const fs::path& from, const fs::path& to);

// Moves the legacy marker "<build root>/<hash>.pending" (the layout before the build key, one marker for
// every entry of the content) to the pending marker of each buildable entry of that hash (pendingMarkerPath()),
// keeping the marker an entry has already, and removes it. Each new marker is in its released form (no
// dependency, due at once: its names were those of one entry of the content), so the next retry of each
// entry checks its own files on disk. A marker that cannot be moved is kept for the next call.
// Never throws: failures are logged. Nothing happens when there is no legacy marker of that hash.
void migrateLegacyPendingMarker(Database* db, const fs::path& buildRoot, const std::string& hash);
// migrateLegacyPendingMarker() of every legacy marker of the build root
void migrateLegacyPendingMarkers(Database* db, const fs::path& buildRoot);

// Reads the marker at pendingPath without consuming it; nothing when it cannot be opened (no
// marker). A malformed timestamp reads as 0 (the build is due), as buildPending() treats it.
std::optional<PendingMarker> readPendingMarker(const fs::path& pendingPath);

// The sibling written by replacePendingMarker() before the atomic rename is
// "<marker>.tmp-<rand16>" (pendingMarkerTempInfix()). A crash between write
// and rename leaves it behind; cleanupBuild removes such leftovers once they are old.
// True for "<name of a marker without its extension>.pending.tmp-<non-empty suffix>".
bool isPendingMarkerTempName(const std::string& name);

// A pending marker temp file younger than this may belong to a live
// replacePendingMarker() call (its rename follows the close within
// microseconds); only older leftovers are collected.
inline constexpr std::chrono::hours PendingMarkerTempMinAge{1};

}  // namespace ddb

#endif  // BUILD_INTERNAL_H

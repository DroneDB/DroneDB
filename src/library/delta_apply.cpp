/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "delta_apply.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "cancellation.h"
#include "delta.h"
#include "entry_path.h"
#include "exceptions.h"
#include "hash.h"
#include "index_internal.h"
#include "logger.h"
#include "mio.h"
#include "parallel.h"
#include "raster_cache.h"
#include "status.h"
#include "dbops.h"

namespace ddb {

void to_json(json& j, const Conflict& conflict) {
    j = conflict.path;
}

VerifiedHashes parseVerifiedHashes(const json& verifiedHashes) {
    if (!verifiedHashes.is_object())
        throw InvalidArgsException("verifiedHashes must be a JSON object (path: SHA-256)");
    VerifiedHashes hashes;
    for (const auto& [path, hash] : verifiedHashes.items()) {
        if (!hash.is_string())
            throw InvalidArgsException("The verified hash of " + path + " must be a string");
        hashes.emplace(path, hash.get<std::string>());
    }
    return hashes;
}

bool verifyPushHashesByDefault() {
    const char* env = std::getenv("DDB_VERIFY_PUSH_HASHES");
    return env == nullptr || (env[0] != '0' && env[0] != '\0');
}

namespace {

// The file adds of `d` whose hash applyDelta checks: all but those in `verified`. An
// entry of `verified` must name a file the delta adds and carry the delta's hash for it: the
// caller checked other bytes than the delta declares, or another file, and a hash it did not
// verify is never trusted. Both throw InvalidArgsException, before anything changes.
std::vector<const AddAction*> filesToVerify(const Delta& d, const VerifiedHashes& verified) {
    std::vector<const AddAction*> files;
    std::unordered_set<std::string_view> matched;
    for (const auto& add : d.adds) {
        if (add.isDirectory())
            continue;
        const auto it = verified.find(add.path);
        if (it == verified.end()) {
            files.push_back(&add);
            continue;
        }
        if (it->second != add.hash)
            throw InvalidArgsException("Verified hash mismatch for " + add.path + ": the delta has " + add.hash +
                                       ", the caller verified " + it->second);
        matched.insert(it->first);
    }
    if (matched.size() != verified.size())
        for (const auto& [path, hash] : verified)
            if (!matched.contains(path))
                throw InvalidArgsException("Verified hash for " + path + ", which the delta does not add as a file");
    return files;
}

// Checks that every file in `files` has, in `sourcePath`, the hash the delta declares. Runs
// before applyDelta changes anything, on the I/O threads (ioThreads: the reads dominate), with
// no transaction open.
void verifyDeltaHashes(const std::vector<const AddAction*>& files, const fs::path& sourcePath) {
    if (files.empty())
        return;

    parallel::forEachIndexIo(files.size(), [&](size_t i) {
        const auto& add = *files[i];
        const auto actual = Hash::fileSHA256(io::toUtf8(sourcePath / io::fromUtf8(add.path)));
        if (actual != add.hash)
            throw AppException("Hash mismatch for " + add.path + ": expected " + add.hash + ", got " + actual);
    });
}

// A path of a delta in its normalized spelling (entry_path.h), or an InvalidPathException when it
// names something outside the dataset or in its .ddb folder. "" stays: older versions listed the
// dataset root so, and applyDelta skips it.
std::string deltaPath(const std::string& path) {
    return optionalEntryPath(path, "path in delta");
}

// `d` with every path normalized: the delta comes from another host, and its paths are written
// under the dataset (and under the hard link folder of computeDeltaLocals)
Delta withNormalizedPaths(Delta d) {
    for (auto& add : d.adds)
        add.path = deltaPath(add.path);
    for (auto& rem : d.removes)
        rem.path = deltaPath(rem.path);
    return d;
}

// The verified hashes under the normalized spelling of their paths, as the delta has them
VerifiedHashes withNormalizedPaths(const VerifiedHashes& verified) {
    VerifiedHashes normalized;
    for (const auto& [path, hash] : verified) {
        const auto key = deltaPath(path);
        const auto [it, inserted] = normalized.emplace(key, hash);
        if (!inserted && it->second != hash)
            throw InvalidArgsException("Two verified hashes for " + key + ": paths that name the same file");
    }
    return normalized;
}

// The folder `path` is in, or "" (the root)
std::string parentOf(const std::string& path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

// What the destination has at a path: its index row and, when the files of its disk count
// (DeltaApplication::protectLocalFiles), the file
struct LocalVersion {
    bool indexed = false;
    std::string indexHash;  // of the index row ("" for a folder)
    // The content the destination has at the path: the file's when it was edited and not added, when
    // the index has no entry or when it has a folder; else the index's
    std::string hash;
    bool edited = false;  // an indexed file with other content than its row has
    // The file as it was hashed, with its size and time from before it was read: a file that is
    // edited, that is not in the index, or that is where the index has a folder
    std::optional<KnownFile> hashed;
};

// Decides whether delta entries can be applied over the destination's version of a path, by the
// merge strategy; the entries it refuses because both sides changed them are its conflicts.
// What the index and the disk have is asked each time, because the apply changes both: only the
// hash of a file is kept, with the size and time it is the hash of.
class ApplyPolicy {
  public:
    ApplyPolicy(Database* destination, const Delta& delta, const DeltaApplication& application,
                std::vector<Conflict>& conflicts)
        : destination_(destination),
          mergeStrategy_(application.mergeStrategy),
          protectLocalFiles_(application.protectLocalFiles),
          conflicts_(conflicts) {
        if (!protectLocalFiles_)
            return;
        for (const auto& add : delta.adds)
            (add.isDirectory() ? folderAdds_ : fileAdds_).insert(add.path);
    }

    bool protectsLocalFiles() const { return protectLocalFiles_; }

    // Reads the files the delta touches, so one that cannot be read throws before anything changes, and
    // notes the files that are there: the one that is different when its turn comes is not touched
    void inspect(const Delta& delta) {
        if (!protectLocalFiles_)
            return;
        for (const auto& add : delta.adds) {
            for (auto path = add.path; !path.empty() && !seen_.contains(path); path = parentOf(path))
                seen_.emplace(path, fileState(path));
            if (!add.isDirectory())
                localVersion(add.path);
            if (mergeStrategy_ == MergeStrategy::KeepOurs)  // the file that will be added to the index
                if (const auto blocker = blockerOf(add))
                    localVersion(*blocker);
        }
        for (const auto& rem : delta.removes) {
            if (rem.isDirectory())
                continue;
            seen_.emplace(rem.path, fileState(rem.path));
            localVersion(rem.path);
        }
    }

    struct RemoveVerdict {
        bool apply;    // the remove may be applied
        bool indexed;  // the destination has an entry at the path
    };

    RemoveVerdict check(const RemoveAction& rem) {
        const auto local = localVersion(rem.path);
        if (!local.indexed)
            return {true, false};
        const bool folderEntry = local.indexHash.empty();
        // A folder is removed as the index has it: a file in its place is not (keepsOnDisk)
        if (folderEntry && rem.isDirectory())
            return {true, true};
        // The index has the kind of entry the delta puts there, as if it were applied: the add decides
        if (protectLocalFiles_ && folderEntry != rem.isDirectory() &&
            (folderEntry ? folderAdds_ : fileAdds_).contains(rem.path))
            return {false, true};

        // rem.hash is the hash in the destination stamp
        return {decide(rem.path, rem.hash, rem.hash, local, ConflictType::RemoteDeleteLocalModified), true};
    }

    struct AddVerdict {
        bool apply;  // the add may be applied
        // What is in the way of the add and goes first: a file, where the delta makes a folder
        std::optional<std::string> replaces{};
    };

    AddVerdict check(const AddAction& add) {
        auto verdict = protectLocalFiles_ ? checkProtectedAdd(add) : checkAdd(add);
        if (!protectLocalFiles_)
            return verdict;

        if (verdict.apply && (verdict.replaces || !add.isDirectory()) &&
            changedWhileApplying(verdict.replaces.value_or(add.path)))
            verdict = {false};
        return verdict;
    }

    // A file is at `path` and is not the one that was read: it goes neither over nor away, for the user
    // to settle (a conflict). Asked right before the file would.
    bool changedWhileApplying(const std::string& path) {
        if (!protectLocalFiles_)
            return false;
        const auto now = fileState(path);
        if (!now)
            return false;
        const auto it = seen_.find(path);
        if (it != seen_.end() && it->second && it->second->size == now->size && it->second->mtime == now->mtime)
            return false;
        addConflict(path, ConflictType::ChangedWhileApplying);
        return true;
    }

    // What the destination has on the disk at the path of `rem` is not what the delta removes
    bool keepsOnDisk(const RemoveAction& rem, bool indexed) {
        if (!protectLocalFiles_)
            return false;

        const auto path = onDisk(rem.path);
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (rem.isDirectory())
            return !fs::is_directory(status) || hasFiles(path);
        if (fs::is_directory(status))
            return true;
        if (indexed)
            return false;
        const auto local = localVersion(rem.path);
        return local.hashed && local.hashed->hash != rem.hash;
    }

    // The modified time of the index row of `add`, when it has the content of `add` already
    std::optional<double> indexTimeOf(const AddAction& add) const {
        const auto row = rowOf(add.path);
        return row && row->hash == add.hash ? std::optional(row->mtime) : std::nullopt;
    }

    // The files to add to the index as they are: the ones that were kept (KeepOurs)
    const std::vector<KnownFile>& keptFiles() const { return keptFiles_; }

    // A kept file that could not be added to the index is a conflict, for the user to settle with the
    // file as it is now
    void keptFileNotIndexed(const std::string& path) { addConflict(path, ConflictType::ChangedWhileApplying); }

    // The metadata the delta adds at `path` ("" is the dataset itself) is restored: not where the index has
    // no entry (an add that was skipped, an entry removed here), as a push of it would send metadata of no entry
    bool restoresMetaOf(const std::string& path) const {
        return !protectLocalFiles_ || path.empty() || rowOf(path).has_value();
    }
    // The metadata at `path` stays: the destination keeps its version of it
    bool keepsMetaOf(const std::string& path) const { return kept_.contains(path); }

  private:
    fs::path onDisk(const std::string& path) const { return destination_->rootDirectory() / io::fromUtf8(path); }

    // The size and time of the regular file at `path`, if there is one
    std::optional<io::FileState> fileState(const std::string& path) const {
        const auto file = onDisk(path);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
            return std::nullopt;
        return io::Path(file).getState();
    }

    // The hash of the file at `path`, which is in `state`: read once, unless it changes
    const KnownFile& contentOf(const std::string& path, const io::FileState& state) {
        const auto size = static_cast<long long>(state.size);
        const auto it = hashes_.find(path);
        if (it != hashes_.end() && it->second.size == size && it->second.mtime == state.mtime)
            return it->second;
        const auto file = io::toUtf8(onDisk(path));
        return hashes_.insert_or_assign(path, KnownFile{file, Hash::fileSHA256(file), size, state.mtime}).first->second;
    }

    struct Row {
        std::string hash;  // "" for a folder
        double mtime;
    };

    std::optional<Row> rowOf(const std::string& path) const {
        const auto q = destination_->query("SELECT hash,mtime FROM entries WHERE path = ?");
        q->bind(1, path);
        if (!q->fetch())
            return std::nullopt;
        return Row{q->getText(0), q->getDouble(1)};
    }

    // The index row of `path`, and the file when it counts: one stat of it, and its hash only when its
    // modified time is not the row's, or when the index has no file there
    LocalVersion localVersion(const std::string& path) {
        LocalVersion version;
        const auto row = rowOf(path);
        if (row) {
            version.indexed = true;
            version.indexHash = version.hash = row->hash;
        }
        if (!protectLocalFiles_)
            return version;

        const auto state = fileState(path);
        const bool fileRow = row && !row->hash.empty();
        if (!state || (fileRow && io::sameModifiedTime(row->mtime, state->mtime)))
            return version;

        const auto& content = contentOf(path, *state);
        if (fileRow && content.hash == row->hash)
            return version;
        version.edited = fileRow;
        version.hash = content.hash;
        version.hashed = content;
        return version;
    }

    // With the index alone
    AddVerdict checkAdd(const AddAction& add) {
        if (!add.isDirectory() && isFolderOnDisk(add.path))
            return checkFileOverFolder(add);

        const auto local = localVersion(add.path);
        return {!local.indexed || decide(add.path, add.hash, add.baseHash, local, ConflictType::BothModified)};
    }

    AddVerdict checkProtectedAdd(const AddAction& add) {
        if (const auto blocker = blockerOf(add))
            return checkBlocked(*blocker);

        // Nothing is there, or a folder
        if (add.isDirectory())
            return {true};

        if (isFolderOnDisk(add.path) && hasFiles(onDisk(add.path)))
            return checkFileOverFolder(add);

        const auto local = localVersion(add.path);
        if (!local.indexed && !local.hashed)
            return {true};

        // The index has what the delta adds, from a pull that stopped on a conflict, and the file
        // was edited since: the edit is not the remote's, and not a conflict
        if (local.edited && local.indexHash == add.hash)
            return {false};

        // The folder that was there at the last sync is gone when nothing else is in it: what is there
        // now is not the base of a file
        const auto baseHash = add.baseHash && !add.baseHash->empty() ? add.baseHash : std::nullopt;
        return {decide(add.path, add.hash, baseHash, local,
                       local.hashed && !local.edited ? ConflictType::UnindexedLocal : ConflictType::BothModified)};
    }

    // What is in the way of the folder `add` makes, or of the folders its file goes in, and no folder:
    // a file on the disk the delta has no remove for or did not remove (edited, added here, not in the
    // index, or in the place of a folder the user replaced by it) or, where the disk has nothing, the
    // file the index has. The path of a file add is checked over what is there.
    std::optional<std::string> blockerOf(const AddAction& add) const {
        std::optional<std::string> blocker;
        for (auto path = add.isDirectory() ? add.path : parentOf(add.path); !path.empty(); path = parentOf(path)) {
            const auto file = onDisk(path);
            std::error_code ec;
            if (fs::is_directory(fs::status(file, ec)))
                break;
            if (fs::exists(fs::symlink_status(file, ec)))
                return path;
            if (const auto row = rowOf(path); row && !row->hash.empty())
                blocker = path;
        }
        return blocker;
    }

    // The delta makes a folder where `blocker`, a file, is: the merge strategy decides
    AddVerdict checkBlocked(const std::string& blocker) {
        switch (mergeStrategy_) {
            case MergeStrategy::DontMerge:
                addConflict(blocker, ConflictType::LocalFileRemoteFolder);
                return {false};
            case MergeStrategy::KeepOurs:
                keep(blocker);
                return {false};
            case MergeStrategy::KeepTheirs:
            default:
                return {true, blocker};
        }
    }

    // Whether `folder` has anything but folders, at any depth (yes, when it cannot be read)
    static bool hasFiles(const fs::path& folder) {
        std::error_code ec;
        fs::recursive_directory_iterator it(folder, ec);
        for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            if (!fs::is_directory(it->symlink_status(ec)) || ec)
                return true;
        return static_cast<bool>(ec);
    }

    bool isFolderOnDisk(const std::string& path) const {
        std::error_code ec;
        return fs::is_directory(fs::symlink_status(onDisk(path), ec));
    }

    // A folder that could not be removed, because of what is in it, where the delta adds a file
    AddVerdict checkFileOverFolder(const AddAction& add) {
        switch (mergeStrategy_) {
            case MergeStrategy::DontMerge:
                addConflict(add.path, rowOf(add.path) ? ConflictType::BothModified : ConflictType::UnindexedLocal);
                return {false};
            case MergeStrategy::KeepOurs:
                keepFolder(add.path);
                return {false};
            case MergeStrategy::KeepTheirs:
            default:
                throw FSException("Cannot replace the folder " + add.path +
                                  " with a file: it has files that are not on the remote. Move them first.");
        }
    }

    // A delta entry can be applied over the destination's version of `path` when that already
    // matches, or did not change since the stamp the delta was computed from (`baseHash`).
    // Otherwise both sides changed it: the merge strategy decides.
    bool decide(const std::string& path, const std::string& hash, const std::optional<std::string>& baseHash,
                const LocalVersion& local, ConflictType conflictType) {
        if (hash == local.hash || (baseHash && *baseHash == local.hash))
            return true;

        switch (mergeStrategy_) {
            case MergeStrategy::DontMerge:
                addConflict(path, local.edited ? editedConflictType(conflictType) : conflictType);
                return false;
            case MergeStrategy::KeepOurs:
                keep(path);
                return false;
            case MergeStrategy::KeepTheirs:
            default:
                return true;
        }
    }

    static ConflictType editedConflictType(ConflictType type) {
        switch (type) {
            case ConflictType::RemoteDeleteLocalModified:
                return ConflictType::EditedRemoteDeleted;
            case ConflictType::BothModified:
                return ConflictType::EditedRemoteChanged;
            default:
                return type;
        }
    }

    // With protectLocalFiles, one conflict for a path, whichever entries of the delta meet it
    void addConflict(const std::string& path, ConflictType type) {
        if (!protectLocalFiles_) {
            conflicts_.emplace_back(path, type);
            return;
        }
        if (!conflictedPaths_.insert(path).second)
            return;
        const bool folderAdd = type != ConflictType::ChangedWhileApplying && folderAdds_.contains(path);
        conflicts_.emplace_back(path, folderAdd ? ConflictType::LocalFileRemoteFolder : type);
    }

    // What is at `path` stays as it is, and the index takes it as it is: an edited file, or one
    // that the index does not have, would be replaced by the next push of the remote's version or
    // deleted by it
    void keep(const std::string& path) {
        if (!protectLocalFiles_)
            return;
        if (isFolderOnDisk(path)) {
            keepFolder(path);
            return;
        }
        const bool first = kept_.insert(path).second;
        if (const auto local = localVersion(path); first && local.hashed)
            keptFiles_.push_back(*local.hashed);
    }

    void keepFolder(const std::string& path) {
        if (kept_.insert(path).second)
            keptFiles_.push_back({io::toUtf8(onDisk(path)), ""});
    }

    Database* destination_;
    MergeStrategy mergeStrategy_;
    bool protectLocalFiles_;
    std::vector<Conflict>& conflicts_;

    std::unordered_set<std::string> folderAdds_;  // the folders the delta adds
    std::unordered_set<std::string> fileAdds_;    // the files the delta adds
    // The files where the delta goes, as they were before anything changed (nothing: no file)
    std::unordered_map<std::string, std::optional<io::FileState>> seen_;
    std::unordered_map<std::string, KnownFile> hashes_;  // the files that were read
    std::unordered_set<std::string> conflictedPaths_;
    std::unordered_set<std::string> kept_;  // the paths where the destination's version stays (KeepOurs)
    std::vector<KnownFile> keptFiles_;
};

struct Removal {
    const RemoveAction* action;
    bool indexed;  // the destination has an entry at the path
};

// By path, children before their folder
using Removals = std::map<std::string, Removal, std::greater<>>;

// Takes out of `removals` the folders with an entry that is not removed: removing a folder removes
// its content, from the index and from the disk
void keepFoldersInUse(Database* destination, Removals& removals) {
    const auto removedAbove = [&removals](const std::string& path) {
        for (auto parent = parentOf(path); !parent.empty(); parent = parentOf(parent))
            if (removals.contains(parent))
                return true;
        return false;
    };

    std::unordered_set<std::string> inUse;
    for (const auto& [folder, removal] : removals) {
        // The content of a folder inside another one is read with it
        if (!removal.action->isDirectory() || removedAbove(folder))
            continue;

        const auto predicate = descendantsPredicate(folder, "path");
        const auto q = destination->query("SELECT path FROM entries WHERE " + predicate.sql);
        bindPathPredicate(*q, predicate);
        while (q->fetch()) {
            const auto path = q->getText(0);
            if (removals.contains(path))
                continue;
            auto parent = parentOf(path);
            while (!parent.empty() && inUse.insert(parent).second)
                parent = parentOf(parent);
        }
    }

    for (const auto& folder : inUse)
        removals.erase(folder);
}

// The removes of the delta that apply: the files are removed from the index and the disk, children
// before their folder. Whether an indexed file was modified on the disk is for the policy.
void applyRemoves(const Delta& d, Database* destination, ApplyPolicy& policy, std::ostream& out) {
    const fs::path destPath = destination->rootDirectory();
    Removals removals;
    for (const auto& rem : d.removes) {
        // The dataset root (older versions indexed it as "") is never removed
        if (rem.path.empty())
            continue;

        if (const auto verdict = policy.check(rem); verdict.apply)
            removals.insert_or_assign(rem.path, Removal{&rem, verdict.indexed});
    }
    keepFoldersInUse(destination, removals);

    const auto removeEntries = [&] {
        std::vector<std::string> indexedRemovals;
        for (const auto& [path, removal] : removals)
            if (removal.indexed)
                indexedRemovals.push_back(io::toUtf8(destPath / io::fromUtf8(path)));
        removeFromIndex(destination, indexedRemovals);
    };
    // A file that turns out to have changed when it is about to go keeps its entry, so there the
    // index is last
    if (!policy.protectsLocalFiles())
        removeEntries();

    for (auto it = removals.begin(); it != removals.end();) {
        const auto& [path, removal] = *it;
        const auto dest = destPath / io::fromUtf8(path);
        if (!fs::exists(dest)) {
            ++it;
            continue;
        }
        if (policy.keepsOnDisk(*removal.action, removal.indexed)) {
            out << "D\t" << path << " (kept on the disk: not in the index)" << std::endl;
            ++it;
            continue;
        }
        if (removal.indexed && policy.changedWhileApplying(path)) {
            // With the folders it is in, which come after it
            for (auto parent = parentOf(path); !parent.empty(); parent = parentOf(parent))
                removals.erase(parent);
            it = removals.erase(it);
            continue;
        }
        // A raster kept open by recent tile requests would block this on Windows
        releaseCachedFiles(dest);
        io::assureIsRemoved(dest);
        out << "D\t" << path << std::endl;
        ++it;
    }

    if (policy.protectsLocalFiles())
        removeEntries();
}

// Takes out of the index what cannot stay when `files` are in it: an entry of the other kind at a path
// (a folder where a file is, with what is below it, or a file where a folder is), or a file where
// there is a folder one of them is in
void removeEntriesOfOtherKind(Database* destination, const std::vector<KnownFile>& files) {
    const auto root = destination->rootDirectory();
    const auto q = destination->query("SELECT hash FROM entries WHERE path = ?");
    std::vector<std::string> entries;
    const auto check = [&](const std::string& path, bool folder) {
        q->bind(1, path);
        if (q->fetch() && q->getText(0).empty() != folder)
            entries.push_back(io::toUtf8(root / io::fromUtf8(path)));
        q->reset();
    };

    std::unordered_set<std::string> folders;
    for (const auto& file : files) {
        const auto path = io::Path(io::fromUtf8(file.path)).relativeTo(root).generic();
        check(path, file.hash.empty());
        for (auto parent = parentOf(path); !parent.empty() && folders.insert(parent).second; parent = parentOf(parent))
            check(parent, true);
    }
    removeFromIndex(destination, entries);
}

// Adds `files` to the index with their hashes, and tells the policy which of the files it kept did not
// land in it: a file that changed under the index again is added as it is the next time
void indexKnownFiles(Database* destination, const std::vector<KnownFile>& files, ApplyPolicy& policy,
                     std::ostream& out) {
    const bool keptSome = !policy.keptFiles().empty();
    std::unordered_set<std::string> indexed;
    addToIndexWithHashes(destination, files, [&](const Entry& e, bool updated) {
        out << (updated ? "U" : "A") << "\t" << e.path << std::endl;
        if (keptSome)
            indexed.insert(e.path);
        return true;
    });

    for (const auto& file : policy.keptFiles()) {
        if (file.hash.empty())
            continue;
        const auto path = io::Path(io::fromUtf8(file.path)).relativeTo(destination->rootDirectory()).generic();
        if (indexed.contains(path))
            continue;
        // Not written: the row may already be what it would be (another writer)
        const auto entry = getEntry(destination, path);
        if (!entry || entry->hash != file.hash)
            policy.keptFileNotIndexed(path);
    }
}

// Moves the staged file of `add` to `dest`, for a dataset whose user may write to `dest` as soon as it is
// there. Where the index has the content already, the file gets the time of its row. That, and the state
// it is indexed by, are of the staged file, which nobody edits: an edit after the move shows in both.
KnownFile moveIntoPlace(const fs::path& staged, const fs::path& dest, const AddAction& add,
                        const std::optional<double>& indexTime) {
    io::Path source(staged);
    io::Path target(dest);
    // A file with other hard links is copied (moveOrCopy), and the time would be of all of them
    std::error_code ec;
    if (indexTime && fs::hard_link_count(staged, ec) == 1 && !ec)
        source.setModifiedTimePrecise(*indexTime);
    auto state = source.getState();
    if (!io::moveOrCopy(staged, dest)) {
        if (indexTime)
            target.setModifiedTimePrecise(*indexTime);
        state = target.getState();
    }
    return {io::toUtf8(dest), add.hash, static_cast<long long>(state.size), state.mtime};
}

// What is in the way of a folder the delta makes goes: a file, from the disk and the index. Where the
// index has a folder already, its entry stays, with the entries below it that the delta does not
// name: without them, the next push would delete them on the remote.
void removeBlocker(Database* destination, const std::string& path, std::ostream& out) {
    const auto file = destination->rootDirectory() / io::fromUtf8(path);
    if (const auto entry = getEntry(destination, path); entry && !entry->hash.empty())
        removeFromIndex(destination, {io::toUtf8(file)});
    releaseCachedFiles(file);
    io::assureIsRemoved(file);
    out << "D\t" << path << std::endl;
}

// The adds of the delta that apply (sorted by path: folders before their content). Files are moved,
// not copied: the source folder is a temporary folder on the same volume. Also adds to the index the
// files the policy kept as they are. Returns the paths whose files do not have the time of the index yet:
// none when files are protected (moveIntoPlace), because an edit made meanwhile would get that time too.
std::vector<std::string> applyAdds(const Delta& d, Database* destination, const fs::path& sourcePath,
                                   ApplyPolicy& policy, std::ostream& out) {
    const fs::path destPath = destination->rootDirectory();
    std::vector<KnownFile> addedFiles;
    std::vector<std::string> applied;

    const auto indexAll = [&] {
        addedFiles.insert(addedFiles.end(), policy.keptFiles().begin(), policy.keptFiles().end());
        if (policy.protectsLocalFiles())
            removeEntriesOfOtherKind(destination, addedFiles);
        indexKnownFiles(destination, addedFiles, policy, out);
    };

    try {
        for (const auto& add : d.adds) {
            if (add.path.empty())
                continue;

            const auto dest = destPath / io::fromUtf8(add.path);
            const auto verdict = policy.check(add);
            if (!verdict.apply)
                continue;

            if (verdict.replaces)
                removeBlocker(destination, *verdict.replaces, out);

            if (add.isDirectory()) {
                io::createDirectories(dest);
                addedFiles.push_back({io::toUtf8(dest), add.hash});
                continue;
            }

            const auto staged = sourcePath / io::fromUtf8(add.path);
            releaseCachedFiles(dest);
            if (!policy.protectsLocalFiles()) {
                io::moveOrCopy(staged, dest);
                addedFiles.push_back({io::toUtf8(dest), add.hash});
                applied.push_back(add.path);
                continue;
            }

            // The delta does not add the folders of the file when the remote had them already: here
            // they may be gone, or the place of what was in the way
            io::createDirectories(dest.parent_path());
            // A folder the policy lets go has no files
            if (std::error_code ec; fs::is_directory(fs::symlink_status(dest, ec)))
                io::assureIsRemoved(dest);
            addedFiles.push_back(moveIntoPlace(staged, dest, add, policy.indexTimeOf(add)));
        }
    } catch (const std::exception& e) {
        // The files already moved are gone from the source folder: index them, so the
        // index matches the dataset and a new delta does not ask for them again
        LOGW << "Delta apply failed after " << addedFiles.size() << " adds: " << e.what();
        try {
            indexAll();
        } catch (const std::exception& ie) {
            LOGW << "Cannot index the adds applied before the failure: " << ie.what();
        }
        throw;
    }

    indexAll();
    return applied;
}

// The metadata the delta adds is restored from the dump of the source; the metadata it removes is
// removed. The policy leaves out what is of a file the destination keeps, or of no entry.
void applyMeta(const Delta& d, Database* destination, const json& sourceMetaDump, const ApplyPolicy& policy) {
    const auto metaManager = destination->getMetaManager();
    // Where the destination has the metadata
    const auto pathQ = destination->query("SELECT path FROM entries_meta WHERE id = ?");
    const auto pathOf = [&pathQ](const std::string& id) {
        pathQ->bind(1, id);
        const auto path = pathQ->fetch() ? std::optional(pathQ->getText(0)) : std::nullopt;
        pathQ->reset();
        return path;
    };

    std::vector<std::string> removes;
    for (const auto& id : d.metaRemoves) {
        const auto here = policy.protectsLocalFiles() ? pathOf(id) : std::nullopt;
        if (!here || !policy.keepsMetaOf(*here))
            removes.push_back(id);
    }

    json restores = json::array();
    if (d.metaAdds.size() > 0) {
        std::unordered_map<std::string, bool> metaIds;
        for (auto& id : d.metaAdds)
            metaIds[id] = true;

        for (auto& meta : sourceMetaDump) {
            if (!meta.contains("id"))
                throw InvalidArgsException("Invalid meta element: " + meta.dump());
            if (metaIds.find(meta["id"]) == metaIds.end())
                continue;
            if (policy.protectsLocalFiles() && meta.contains("path") && meta["path"].is_string()) {
                const auto id = meta["id"].get<std::string>();
                const auto path = deltaPath(meta["path"].get<std::string>());
                const auto here = pathOf(id);
                // An id is of one content: it is here already when it is at the same path
                if (here == path || !policy.restoresMetaOf(path))
                    continue;
                if (here && (policy.keepsMetaOf(*here) || policy.keepsMetaOf(path)))
                    continue;
                if (here)
                    removes.push_back(id);
            }
            restores.push_back(meta);
        }
    }

    // Of two metadata of a path with the same (singular) key, the restore keeps the newer: what goes or
    // moves must not be one of them
    if (policy.protectsLocalFiles() && !removes.empty())
        metaManager->bulkRemove(removes);
    if (d.metaAdds.size() > 0)
        metaManager->restore(restores);
    if (!policy.protectsLocalFiles() && !removes.empty())
        metaManager->bulkRemove(removes);
}

}  // namespace

std::vector<Conflict> applyDelta(const Delta& rawDelta,
                                 Database* destination,
                                 const DeltaApplication& application,
                                 std::ostream& out) {
    cancel::throwIfCanceled();
    std::vector<Conflict> conflicts;
    // Before anything changes: a path outside the dataset refuses the whole delta
    const Delta d = withNormalizedPaths(rawDelta);
    const auto unverifiedFiles = filesToVerify(d, withNormalizedPaths(application.verifiedHashes));
    ApplyPolicy policy(destination, d, application, conflicts);

    // Reading and hashing the files is the long part and changes nothing: it stops when the call
    // is canceled. Then the delta is applied whole: the files are moved, the index and the
    // metadata change, and a cancel (or a shutdown) after this point is not seen until the
    // delta is applied, so a canceled DDBApplyDelta leaves the dataset as it was, never half done.
    if (application.verifyHashes)
        verifyDeltaHashes(unverifiedFiles, application.sourcePath);
    // The files of the dataset the delta touches are read here, once: one that cannot be read stops
    // the apply before anything changes
    policy.inspect(d);
    cancel::throwIfCanceled();
    const cancel::UninterruptibleScope applyWhole;
    LOGD << "Applying a delta: " << d.adds.size() << " adds, " << d.removes.size() << " removes, "
         << d.metaAdds.size() << " metadata adds, " << d.metaRemoves.size() << " metadata removes";

    // File operations
    if (d.adds.size() > 0 || d.removes.size() > 0) {
        applyRemoves(d, destination, policy, out);
        const auto applied = applyAdds(d, destination, application.sourcePath, policy, out);

        // Only what was applied gets the time of the index: a file that was kept must show as edited
        if (conflicts.empty() && !applied.empty())
            syncLocalMTimes(destination, applied);
    }

    // Early exit in case of conflicts
    if (conflicts.size() > 0)
        return conflicts;

    applyMeta(d, destination, application.sourceMetaDump, policy);
    return conflicts;
}

namespace {

// Where the metadata of an entry that moved with a delta is, at one side of it
class MovePlaces {
  public:
    MovePlaces(const Delta& d, DeltaSide side) {
        const bool before = side == DeltaSide::Before;
        std::unordered_set<std::string> lost, arrived;  // the contents that paths of each side have
        for (const auto& add : d.adds) {
            arrived.insert(add.hash);
            if (add.baseHash)
                lost.insert(*add.baseHash);
            if (add.baseHash || !before)
                touched_.insert(add.path);
            if (!add.baseHash && !before)
                onlyHere_.insert(add.path);
        }
        // The old content of a path that changed is at another one: two files swapped, or a new file where
        // the other one was. Else something that went may be what came, edited or not.
        possible_ = !d.removes.empty() && !d.adds.empty();
        for (const auto& hash : lost)
            possible_ = possible_ || arrived.contains(hash);

        for (const auto& rem : d.removes) {
            lost.insert(rem.hash);
            if (before)
                onlyHere_.insert(rem.path);
        }
        touched_.insert(onlyHere_.begin(), onlyHere_.end());
        for (const auto& path : touched_) {
            auto parent = parentOf(path);
            while (!parent.empty() && above_.insert(parent).second)
                parent = parentOf(parent);
        }
        if (!lost.empty())
            exchanged_ = before ? std::move(arrived) : std::move(lost);
    }

    bool none() const { return touched_.empty() && exchanged_.empty(); }
    // The entries of the delta can be of a move
    bool possible() const { return possible_; }
    // `path` is, or is below, one that only this side has
    bool isOnlyHere(const std::string& path) const { return isAtOrBelow(path, onlyHere_); }
    bool isTouched(const std::string& path) const { return above_.contains(path) || isAtOrBelow(path, touched_); }
    // An entry that both sides have with this content may have changed place with one of the delta that has
    // it too (a folder moved to the path of another one, equal files), which the paths do not show
    bool isExchanged(const std::string& hash) const { return exchanged_.contains(hash); }

  private:
    using Paths = std::unordered_set<std::string>;

    static bool isAtOrBelow(std::string path, const Paths& paths) {
        for (; !path.empty(); path = parentOf(path))
            if (paths.contains(path))
                return true;
        return false;
    }

    bool possible_ = false;
    Paths onlyHere_;
    Paths touched_;  // with the files whose content changes
    Paths above_;    // the folders those are in
    std::unordered_set<std::string> exchanged_;
};

}  // namespace

std::vector<MovableMeta> findMovableMeta(const Delta& d, DeltaSide side, Database* db, const json& otherStamp) {
    const MovePlaces places(d, side);
    if (places.none())
        return {};

    const auto otherIds = otherStamp["meta"].get<std::unordered_set<std::string>>();
    std::vector<MovableMeta> movable;
    std::vector<MovableMeta> movableIfAnyMoves;
    std::vector<std::pair<std::string, MovableMeta>> exchanged;  // by path
    bool anyMoves = places.possible();
    const auto q = db->query(
        "SELECT m.id, m.path, e.hash FROM entries_meta m JOIN entries e ON e.path = m.path "
        "WHERE m.path <> '' ORDER BY m.id ASC");
    while (q->fetch()) {
        MovableMeta meta{q->getText(0), false};
        const auto path = q->getText(1);
        meta.moved = otherIds.contains(meta.id) && places.isOnlyHere(path);
        anyMoves = anyMoves || meta.moved;
        if (meta.moved)
            movable.push_back(std::move(meta));
        else if (places.isTouched(path))
            movableIfAnyMoves.push_back(std::move(meta));
        else if (places.isExchanged(q->getText(2)))
            exchanged.emplace_back(path, std::move(meta));
    }
    if (!exchanged.empty()) {
        std::unordered_set<std::string> otherPaths;
        for (auto& entry : parseStampEntries(otherStamp))
            otherPaths.insert(std::move(entry.path));
        for (auto& [path, meta] : exchanged)
            if (otherPaths.contains(path))
                movable.push_back(std::move(meta));
    }
    if (anyMoves)
        movable.insert(movable.end(), movableIfAnyMoves.begin(), movableIfAnyMoves.end());
    return movable;
}

MetaRequest metaRequest(const Delta& rawDelta, Database* destination, const json& sourceStamp) {
    const Delta d = withNormalizedPaths(rawDelta);
    const auto ofSource = sourceStamp["meta"].get<std::unordered_set<std::string>>();

    MetaRequest request;
    std::unordered_set<std::string> asked;
    for (const auto& meta : findMovableMeta(d, DeltaSide::Before, destination, sourceStamp)) {
        if (!ofSource.contains(meta.id))
            continue;
        asked.insert(meta.id);
        request.adds.push_back(meta.id);
        if (meta.moved)
            request.goneWithRemoves.push_back(meta.id);
    }

    // What is here, at an entry (or of the dataset itself)
    std::unordered_set<std::string> here;
    const auto q = destination->query(
        "SELECT m.id FROM entries_meta m LEFT JOIN entries e ON e.path = m.path WHERE m.path = '' OR e.path IS NOT NULL");
    while (q->fetch())
        here.insert(q->getText(0));
    for (const auto& id : d.metaAdds)
        if (!here.contains(id) && !asked.contains(id))
            request.adds.push_back(id);
    return request;
}

std::unordered_map<std::string, bool> computeDeltaLocals(Delta d,
                                                         Database* db,
                                                         const std::string& hlDestFolder) {
    d = withNormalizedPaths(std::move(d));

    // Do we have files locally? If so we don't need to
    // download them, we just create hard links (or copies) to it after
    // validating that they are indeed the same
    // This function creates hard links only if hlDestFolder is set
    // Otherwise it just returns the map of valid local hashes
    const auto q = db->query("SELECT path,mtime FROM entries WHERE hash = ?");
    std::unordered_map<std::string, bool> localMap;

    std::unordered_map<std::string, bool> addsMap;
    for (auto& add : d.adds) {
        if (add.hash.empty())
            continue;
        addsMap[add.path] = true;
    }

    for (auto& add : d.adds) {
        if (add.hash.empty())
            continue;

        // Checking a local file hashes it when it changed: a checkpoint of the call
        cancel::throwIfCanceled();
        q->bind(1, add.hash);
        if (q->fetch()) {
            auto ePath = q->getText(0);
            // Check the filesystem to make sure this hasn't been modified
            io::Path p(db->rootDirectory() / io::fromUtf8(ePath));
            const double eMtime = q->getDouble(1);
            bool valid = false;
            std::error_code ec;
            if (!fs::is_regular_file(p.get(), ec)) {
                LOGD << ePath << " is in the index and not on the disk: its content is not here";
            } else if (io::sameModifiedTime(eMtime, p.getModifiedTimePrecise())) {
                valid = true;
            } else {
                // Actually compute hash
                valid = Hash::fileSHA256(io::toUtf8(p.get())) == add.hash;
            }

            if (valid) {
                if (!hlDestFolder.empty()) {
                    const auto destPath = io::fromUtf8(hlDestFolder) / io::fromUtf8(add.path);
                    io::createDirectories(destPath.parent_path());

                    // We can leverage hard links ONLY
                    // if the path we are linking is not itself
                    // part of an add operation (otherwise it could be
                    // overwritten)
                    if (addsMap.find(ePath) == addsMap.end())
                        io::hardlinkSafe(p.get(), destPath);
                    else
                        io::copy(p.get(), destPath);
                }
                localMap[add.hash] = true;
            }
        }
        q->reset();
    }

    return localMap;
}

}  // namespace ddb

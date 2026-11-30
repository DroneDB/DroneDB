/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "delta_apply.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string_view>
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

// Decides whether delta entries can be applied over the destination's version of a path, by the
// merge strategy; the entries it refuses because both sides changed them are its conflicts
class ApplyPolicy {
  public:
    ApplyPolicy(Database* destination, const DeltaApplication& application, std::vector<Conflict>& conflicts)
        : destination_(destination),
          mergeStrategy_(application.mergeStrategy),
          protectUnindexedFiles_(application.protectUnindexedFiles),
          conflicts_(conflicts) {}

    struct RemoveVerdict {
        bool apply;    // the remove may be applied
        bool indexed;  // the destination has an entry at the path
    };

    RemoveVerdict check(const RemoveAction& rem) {
        const auto existing = getEntry(destination_, rem.path);
        if (!existing)
            return {true, false};
        // rem.hash is the hash in the destination stamp
        return {decide(rem.path, rem.hash, rem.hash, existing->hash, ConflictType::RemoteDeleteLocalModified), true};
    }

    struct AddVerdict {
        bool apply;  // the add may be applied
        // Not applied, to keep what the destination has at the path and not in the index: its hash
        // ("" for a folder)
        std::optional<std::string> keptUnindexed{};
    };

    AddVerdict check(const AddAction& add) {
        if (!add.isDirectory() && isFolderOnDisk(add.path))
            return checkFileOverFolder(add);

        if (const auto existing = getEntry(destination_, add.path))
            return {decide(add.path, add.hash, add.baseHash, existing->hash, ConflictType::BothModified)};

        const auto unindexed = unindexedFileHash(add);
        if (!unindexed || decide(add.path, add.hash, add.baseHash, *unindexed, ConflictType::UnindexedLocal))
            return {true};
        if (mergeStrategy_ == MergeStrategy::KeepOurs)
            return {false, unindexed};
        return {false};
    }

    // What the destination has on the disk at the path of `rem` is not what the delta removes
    bool keepsOnDisk(const RemoveAction& rem, bool indexed) const {
        if (!protectUnindexedFiles_)
            return false;

        const auto path = destination_->rootDirectory() / io::fromUtf8(rem.path);
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (rem.isDirectory())
            return !fs::is_directory(status) || hasFiles(path);
        if (fs::is_directory(status))
            return true;
        return !indexed && fs::is_regular_file(path, ec) && Hash::fileSHA256(io::toUtf8(path)) != rem.hash;
    }

  private:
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
        return fs::is_directory(fs::symlink_status(destination_->rootDirectory() / io::fromUtf8(path), ec));
    }

    // A folder that could not be removed, because of what is in it, where the delta adds a file
    AddVerdict checkFileOverFolder(const AddAction& add) {
        const bool indexed = getEntry(destination_, add.path).has_value();
        switch (mergeStrategy_) {
            case MergeStrategy::DontMerge:
                conflicts_.push_back(
                    Conflict(add.path, indexed ? ConflictType::BothModified : ConflictType::UnindexedLocal));
                return {false};
            case MergeStrategy::KeepOurs:
                return indexed ? AddVerdict{false} : AddVerdict{false, std::string()};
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
                const std::string& ourHash, ConflictType conflictType) {
        if (hash == ourHash || (baseHash && *baseHash == ourHash))
            return true;

        switch (mergeStrategy_) {
            case MergeStrategy::DontMerge:
                conflicts_.push_back(Conflict(path, conflictType));
                return false;
            case MergeStrategy::KeepOurs:
                return false;
            case MergeStrategy::KeepTheirs:
            default:
                return true;
        }
    }

    // The hash of the file on the disk where `add`, which has no entry, puts a file
    std::optional<std::string> unindexedFileHash(const AddAction& add) const {
        if (!protectUnindexedFiles_ || add.isDirectory())
            return std::nullopt;
        const auto file = destination_->rootDirectory() / io::fromUtf8(add.path);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
            return std::nullopt;
        return Hash::fileSHA256(io::toUtf8(file));
    }

    Database* destination_;
    MergeStrategy mergeStrategy_;
    bool protectUnindexedFiles_;
    std::vector<Conflict>& conflicts_;
};

}  // namespace

namespace {

struct Removal {
    const RemoveAction* action;
    bool indexed;  // the destination has an entry at the path
};

// By path, children before their folder
using Removals = std::map<std::string, Removal, std::greater<>>;

// The folder `path` is in, or "" (the root)
std::string parentOf(const std::string& path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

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
// before their folder. Whether an indexed file was modified on the disk is not checked.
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

    std::vector<std::string> indexedRemovals;
    for (const auto& [path, removal] : removals)
        if (removal.indexed)
            indexedRemovals.push_back(io::toUtf8(destPath / io::fromUtf8(path)));
    removeFromIndex(destination, indexedRemovals);

    for (const auto& [path, removal] : removals) {
        const auto dest = destPath / io::fromUtf8(path);
        if (!fs::exists(dest))
            continue;
        if (policy.keepsOnDisk(*removal.action, removal.indexed)) {
            out << "D\t" << path << " (kept on the disk: not in the index)" << std::endl;
            continue;
        }
        // A raster kept open by recent tile requests would block this on Windows
        releaseCachedFiles(dest);
        io::assureIsRemoved(dest);
        out << "D\t" << path << std::endl;
    }
}

void indexAddedFiles(Database* destination, const std::vector<KnownFile>& files, std::ostream& out) {
    addToIndexWithHashes(destination, files, [&out](const Entry& e, bool updated) {
        out << (updated ? "U" : "A") << "\t" << e.path << std::endl;
        return true;
    });
}

// The adds of the delta that apply (sorted by path: folders before their content). Files are moved,
// not copied: the source folder is a temporary folder on the same volume.
void applyAdds(const Delta& d, Database* destination, const fs::path& sourcePath, ApplyPolicy& policy,
               std::ostream& out) {
    const fs::path destPath = destination->rootDirectory();
    std::vector<KnownFile> addedFiles;
    try {
        for (const auto& add : d.adds) {
            if (add.path.empty())
                continue;

            const auto dest = destPath / io::fromUtf8(add.path);
            const auto verdict = policy.check(add);
            if (!verdict.apply) {
                if (verdict.keptUnindexed)
                    addedFiles.push_back({io::toUtf8(dest), *verdict.keptUnindexed});
                continue;
            }

            if (add.isDirectory()) {
                io::createDirectories(dest);
            } else {
                releaseCachedFiles(dest);
                io::moveOrCopy(sourcePath / io::fromUtf8(add.path), dest);
            }

            addedFiles.push_back({io::toUtf8(dest), add.hash});
        }
    } catch (const std::exception& e) {
        // The files already moved are gone from the source folder: index them, so the
        // index matches the dataset and a new delta does not ask for them again
        LOGW << "Delta apply failed after " << addedFiles.size() << " adds: " << e.what();
        try {
            indexAddedFiles(destination, addedFiles, out);
        } catch (const std::exception& ie) {
            LOGW << "Cannot index the adds applied before the failure: " << ie.what();
        }
        throw;
    }

    indexAddedFiles(destination, addedFiles, out);
}

// The metadata the delta adds is restored from the dump of the source; the metadata it removes is removed
void applyMeta(const Delta& d, Database* destination, const json& sourceMetaDump) {
    if (d.metaAdds.size() > 0) {
        json metaRestore = json::array();

        std::unordered_map<std::string, bool> metaIds;
        for (auto& id : d.metaAdds)
            metaIds[id] = true;

        for (auto& meta : sourceMetaDump) {
            if (!meta.contains("id"))
                throw InvalidArgsException("Invalid meta element: " + meta.dump());
            if (metaIds.find(meta["id"]) != metaIds.end())
                metaRestore.push_back(meta);
        }

        destination->getMetaManager()->restore(metaRestore);
    }

    if (d.metaRemoves.size() > 0) {
        destination->getMetaManager()->bulkRemove(d.metaRemoves);
    }
}

}  // namespace

std::vector<Conflict> applyDelta(const Delta& rawDelta,
                                 Database* destination,
                                 const DeltaApplication& application,
                                 std::ostream& out) {
    cancel::throwIfCanceled();
    std::vector<Conflict> conflicts;
    ApplyPolicy policy(destination, application, conflicts);
    // Before anything changes: a path outside the dataset refuses the whole delta
    const Delta d = withNormalizedPaths(rawDelta);
    const auto unverifiedFiles = filesToVerify(d, withNormalizedPaths(application.verifiedHashes));

    // Reading and hashing the files is the long part and changes nothing: it stops when the call
    // is canceled. Then the delta is applied whole: the files are moved, the index and the
    // metadata change, and a cancel (or a shutdown) after this point is not seen until the
    // delta is applied, so a canceled DDBApplyDelta leaves the dataset as it was, never half done.
    if (application.verifyHashes)
        verifyDeltaHashes(unverifiedFiles, application.sourcePath);
    cancel::throwIfCanceled();
    const cancel::UninterruptibleScope applyWhole;
    LOGD << "Applying a delta: " << d.adds.size() << " adds, " << d.removes.size() << " removes, "
         << d.metaAdds.size() << " metadata adds, " << d.metaRemoves.size() << " metadata removes";

    // File operations
    if (d.adds.size() > 0 || d.removes.size() > 0) {
        applyRemoves(d, destination, policy, out);
        applyAdds(d, destination, application.sourcePath, policy, out);

        if (conflicts.size() == 0) {
            auto mPathList = d.modifiedPathList();
            if (mPathList.size() > 0)
                syncLocalMTimes(destination, mPathList);
        }
    }

    // Early exit in case of conflicts
    if (conflicts.size() > 0)
        return conflicts;

    applyMeta(d, destination, application.sourceMetaDump);
    return conflicts;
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

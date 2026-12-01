/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef DELTA_APPLY_H
#define DELTA_APPLY_H

// Applying a delta to a dataset. It touches no network: pull and DDBApplyDelta both use it.

#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "database.h"
#include "fs.h"
#include "json.h"

namespace ddb {

struct Delta;

enum MergeStrategy {
    DontMerge = 0,
    KeepTheirs = 1,
    KeepOurs = 2
};

enum ConflictType {
    RemoteDeleteLocalModified = 0,
    BothModified = 1,
    // The delta adds a file where the dataset has another file, or a folder, that is not in the index
    UnindexedLocal = 2,
    // The delta changes a file that was edited here and not added to the index
    EditedRemoteChanged = 3,
    // The delta removes a file that was edited here and not added to the index
    EditedRemoteDeleted = 4,
    // The delta makes a folder where the dataset has a file
    LocalFileRemoteFolder = 5,
    // The file changed after it was read: before it was replaced or removed, or while it was added
    // to the index to keep it
    ChangedWhileApplying = 6
};

struct Conflict {
    std::string path;
    ConflictType type;

    Conflict(const std::string &conflictPath, ConflictType conflictType) : path(conflictPath), type(conflictType) {}

    std::string description() const {
        switch (type) {
            case ConflictType::RemoteDeleteLocalModified:
                return "deleted on remote but modified locally";
            case ConflictType::BothModified:
                return "both modified";
            case ConflictType::UnindexedLocal:
                return "on the remote, and what is here is not in the index";
            case ConflictType::EditedRemoteChanged:
                return "changed on the remote, and edited here and not added";
            case ConflictType::EditedRemoteDeleted:
                return "deleted on the remote, and edited here and not added";
            case ConflictType::LocalFileRemoteFolder:
                return "a folder on the remote, and a file here";
            case ConflictType::ChangedWhileApplying:
                return "changed here while the remote's changes were being applied";
            default:
                return "should not have happend";
        }
    }
};

/// A conflict is its path in JSON: the output of DDBApplyDelta is the array of them
void to_json(json &j, const Conflict &conflict);

// The files of a delta whose content the caller already checked: delta path ->
// the SHA-256 the caller computed (e.g. while it received the file)
using VerifiedHashes = std::unordered_map<std::string, std::string>;

/// The verified hashes of a JSON object {"<delta path>": "<sha256>"}; throws InvalidArgsException
/// for anything else (not an object, a hash that is not a string)
VerifiedHashes parseVerifiedHashes(const json &verifiedHashes);

/// Whether applyDelta hashes every added file when the caller does not say which ones it
/// verified: yes, unless the environment variable DDB_VERIFY_PUSH_HASHES starts with '0'
bool verifyPushHashesByDefault();

/// How a delta is applied to a dataset
struct DeltaApplication {
    /// Where the added files are (a temporary folder on the volume of the dataset): they are
    /// moved, not copied
    fs::path sourcePath{};
    MergeStrategy mergeStrategy = DontMerge;
    /// What is on the disk of the dataset is its version of a path, not only what is in the index: the
    /// user works in the folder. A file edited and not added counts with the content it has, so a
    /// delta that changes or removes it, or makes a folder of its path, is a conflict; a file that is
    /// not in the index, or is where the index has a folder, counts the same, and is not removed with
    /// the folder it is in nor as itself when its content is not the one the delta removes. KeepOurs
    /// settles these by adding the file to the index with the content it has (without it the next push
    /// would delete the one of the remote or send the old one); KeepTheirs replaces it. A file edited
    /// after the delta put the content of the delta in the index stays as it is, with no conflict. A
    /// file that changes after it was read is not replaced or removed: it is a conflict (with KeepOurs,
    /// a file the delta adds over is kept instead).
    /// Off: the files are overwritten and removed, for a dataset whose folder only its index writes to.
    bool protectLocalFiles = false;
    /// The metadata of the source dataset, from which the metadata the delta adds is restored. With
    /// protectLocalFiles, not the metadata of a path that is not in the index, and metadata the
    /// destination has at another path moves, but not from or to what the destination keeps (KeepOurs).
    json sourceMetaDump = json::array();
    /// Every added file is checked against the hash in the delta before anything changes, and a
    /// mismatch throws; the index stores the delta's hashes
    bool verifyHashes = true;
    /// A file here is not read again: its entry must name a file the delta adds, with the delta's
    /// hash, or applyDelta throws InvalidArgsException before anything changes (also without
    /// verifyHashes)
    VerifiedHashes verifiedHashes{};
};

/**
 * Applies a delta to `destination`, as `application` says. What it does to the files is
 * written to `out` (one "A", "U" or "D" line per file). Returns the conflicts, one for each path.
 * Only the files it applied get the modified time of the index, so a file it kept still shows
 * as edited. With protectLocalFiles, the files the delta touches are read before anything changes:
 * one that cannot be read throws and leaves the dataset as it was.
 *
 * A folder the delta removes stays, in the index and on the disk, while the index has an entry in
 * it that is not removed: one that is a conflict or kept (KeepOurs), or one the delta does not name.
 */
std::vector<Conflict> applyDelta(const Delta &d, Database *destination,
                                 const DeltaApplication &application, std::ostream &out);

/// A stamp lists the metadata by its id alone, so a delta does not say which of it moved with its entry: it
/// is told by the paths and the contents of the entries.
struct MovableMeta {
    std::string id;
    bool moved;  // certainly: it is at, or below, a path that only its side of the delta has
};

/// The state a dataset is in: the one a delta starts from, or the one it leads to
enum class DeltaSide { Before, After };

/// The metadata of `db` that may have moved with the entries of `d`, by id; never the one of the dataset
/// itself. `otherStamp` is the other side of the delta.
std::vector<MovableMeta> findMovableMeta(const Delta &d, DeltaSide side, Database *db, const json &otherStamp);

/// The metadata a delta asks of its source, where the destination works in its folder
/// (DeltaApplication::protectLocalFiles)
struct MetaRequest {
    /// What the delta adds and what the source may have moved. Not what is here and did not move there: a
    /// baseline does not always list it, and the destination may have moved it.
    std::vector<std::string> adds;
    /// Of these, what the destination loses with the entries the delta removes
    std::vector<std::string> goneWithRemoves;
};

MetaRequest metaRequest(const Delta &d, Database *destination, const json &sourceStamp);

std::unordered_map<std::string, bool> computeDeltaLocals(Delta d, Database *destination,
                                                                const std::string &hlDestFolder);

} // namespace ddb

#endif // DELTA_APPLY_H

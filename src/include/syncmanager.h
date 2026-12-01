/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef SYNCMANAGER_H
#define SYNCMANAGER_H

#include <string>
#include <vector>

#include "dbops.h"
#include "json.h"
#include "registryutils.h"

namespace ddb
{

#define SYNCFILE "sync.json"

    // What a pull is based on (SyncManager::getPullBase)
    struct PullBase
    {
        // The entries and the metadata ids of the baseline (getDelta)
        json stamp;

        // An older version recorded a sync that may be one with another dataset: `stamp` is the
        // baseline of a first pull instead
        bool unprovenSyncIgnored = false;

        // The Registry has another dataset at this address than the one of the last sync (the
        // dataset was deleted and created again): `stamp` is the baseline of a first pull instead
        bool datasetChanged = false;
    };

    /// The id the Registry gave to the dataset a stamp was taken of (the member "datasetId"), or ""
    /// when the stamp has none: a Registry that sends no id, or a stamp of an older version.
    std::string datasetIdOf(const json &stamp);

    /// `stamp` with the id of the dataset it is of; with an empty `datasetId` it has none
    json withDatasetId(json stamp, const std::string &datasetId);

    /// `stamp` without the metadata `ids`. As the last sync it says nothing about them: a pull does
    /// not take them as deleted on the Registry, and asks for those the Registry has. The checksum
    /// is still the one of `stamp` (the dataset the Registry is at).
    json withoutMeta(json stamp, const std::vector<std::string> &ids);

    // The stamp of the last sync with each dataset of each Registry (the sync file, keyed by the
    // full tag). The baseline of a pull or of a push must be the one of the dataset it talks to: a
    // file that is in the baseline and not on the Registry is a file the Registry deleted, and the
    // pull deletes it from the disk.
    //
    // A stamp that a Registry gave carries the id of its dataset, which stays when the dataset is moved
    // or renamed and changes when it is deleted and created again. The files that were deleted from the
    // Registry between two syncs are those of the stamp the last sync recorded: if that stamp is of
    // another dataset, nothing was deleted there, and the pull starts from what both have.
    //
    // Older versions keyed the stamp by the URL of the Registry of the tag alone, also when the sync
    // was with another Registry (--remote), so a tag moved to another dataset of that Registry kept
    // the stamp of the first. Nothing in the file says which dataset such a stamp belongs to. It is
    // a valid baseline in one case only, when the Registry is still at its checksum: then the two
    // have the same content, whichever dataset it came from.
    //
    // `target` is the dataset a pull or a push talks to (syncTarget); `tag` is the tag of the local
    // dataset, whose Registry is the key of such a stamp.
    class SyncManager
    {
        Database *db;

    public:
        explicit SyncManager(Database *db) : db(db) {}

        /// The stamp of the last sync with `target`, or the empty dataset when there was none.
        /// Never creates the sync file. Throws InvalidArgsException for a target that is not a
        /// dataset of a Registry, as the other members do.
        json getLastStamp(const TagComponents &target) const;

        /// The baseline of a pull from `target`, which is at `remoteStamp` now. On a first pull it
        /// is what the index and the Registry have in common: the Registry has all of it, so
        /// nothing is taken as deleted there, and what both have is not pulled again (a file that
        /// was changed or deleted on the disk since it was indexed stays as it is). The same when
        /// the last sync and the Registry both have an id of their dataset and the ids differ. When
        /// one of them has no id, the last sync is the baseline.
        PullBase getPullBase(const TagComponents &target, const TagComponents &tag, const json &remoteStamp) const;

        /// The stamp a push tells `target` it was last at, by its checksum. The Registry refuses the push
        /// unless it is at that checksum, which is the proof a stamp of an older version needs.
        json getPushBase(const TagComponents &target, const TagComponents &tag) const;

        void setLastStamp(const TagComponents &target, const json &stamp);

        /// Whether a sync with `target` is recorded as its own: not by an older version, whose stamp may be of
        /// another dataset
        bool hasLastStamp(const TagComponents &target) const;

    private:
        json readSyncFile() const;
    };

} // namespace ddb

#endif // SYNCMANAGER_H

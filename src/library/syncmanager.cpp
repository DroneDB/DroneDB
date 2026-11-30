/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "syncmanager.h"
#include <fstream>
#include <optional>

#include "json.h"

#include "ddb.h"
#include "mio.h"

#include "dbops.h"
#include "exceptions.h"
#include "registryutils.h"

namespace ddb
{

    namespace
    {
        // The key of the stamp of `target` in the sync file
        std::string keyOf(const TagComponents &target)
        {
            if (target.registryUrl.empty())
                throw InvalidArgsException("Registry cannot be null");
            const auto key = target.fullTag();
            if (key.empty())
                throw InvalidArgsException("Dataset cannot be null");
            return key;
        }

        std::optional<json> stampAt(const json &syncFile, const std::string &key)
        {
            const auto it = syncFile.find(key);
            return it == syncFile.end() ? std::nullopt : std::optional<json>(*it);
        }

        // The stamp an older version recorded for the Registry, of one of its datasets
        std::optional<json> registryStamp(const json &syncFile, const TagComponents &target)
        {
            return stampAt(syncFile, target.registryUrl);
        }

        std::string checksumOf(const json &stamp)
        {
            return stamp.value("checksum", "");
        }
    } // namespace

    json SyncManager::readSyncFile() const
    {
        const auto path = this->db->ddbDirectory() / SYNCFILE;
        LOGD << "Path = " << path;

        // Reading leaves nothing behind: a dataset that was never synced has no file
        if (!exists(path))
            return json::object();

        std::ifstream i(path);
        json j;
        i >> j;
        return j;
    }

    json SyncManager::getLastStamp(const TagComponents &target) const
    {
        // Never synced with this dataset: nothing is known to be in common. The baseline of the
        // first pull must not be the local dataset (a file the Registry does not have would be
        // a file it deleted, and the pull would delete it here), nor the checksum of the first
        // push (the Registry would be told it has the dataset it is about to receive).
        return stampAt(readSyncFile(), keyOf(target)).value_or(Database::emptyStamp());
    }

    PullBase SyncManager::getPullBase(const TagComponents &target, const json &remoteStamp) const
    {
        const auto key = keyOf(target);
        const auto syncFile = readSyncFile();

        if (const auto own = stampAt(syncFile, key))
            return {*own};

        const auto older = registryStamp(syncFile, target);
        if (!older)
            return {Database::emptyStamp()};

        const auto checksum = checksumOf(*older);
        if (!checksum.empty() && checksum == checksumOf(remoteStamp))
            return {*older};

        return {Database::emptyStamp(), true};
    }

    std::string SyncManager::getPushBaseChecksum(const TagComponents &target) const
    {
        const auto key = keyOf(target);
        const auto syncFile = readSyncFile();

        auto base = stampAt(syncFile, key);
        if (!base)
            base = registryStamp(syncFile, target);
        return checksumOf(base.value_or(Database::emptyStamp()));
    }

    void SyncManager::setLastStamp(const TagComponents &target, const json &stamp)
    {
        const auto key = keyOf(target);
        LOGD << "Dataset = " << key;

        auto j = readSyncFile();
        j[key] = stamp;

        std::ofstream out(this->db->ddbDirectory() / SYNCFILE, std::ios_base::out | std::ios_base::trunc);
        out << j.dump(4);
    }

} // namespace ddb

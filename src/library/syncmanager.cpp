/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "syncmanager.h"
#include <fstream>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "json.h"

#include "ddb.h"
#include "mio.h"

#include "dbops.h"
#include "delta.h"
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

        // The stamps of an older version that may be of a sync with `target`: the one recorded for
        // the Registry of the tag, where it recorded every sync, then the one for the Registry of
        // `target`, which was the Registry of the tag when the tag was another
        std::vector<json> olderStamps(const json &syncFile, const TagComponents &target, const TagComponents &tag)
        {
            std::vector<json> stamps;
            if (const auto stamp = stampAt(syncFile, tag.registryUrl))
                stamps.push_back(*stamp);
            if (target.registryUrl != tag.registryUrl)
                if (const auto stamp = stampAt(syncFile, target.registryUrl))
                    stamps.push_back(*stamp);
            return stamps;
        }

        std::string checksumOf(const json &stamp)
        {
            return stamp.value("checksum", "");
        }
    } // namespace

    std::string datasetIdOf(const json &stamp)
    {
        const auto it = stamp.find("datasetId");
        return it != stamp.end() && it->is_string() ? it->get<std::string>() : std::string();
    }

    json withDatasetId(json stamp, const std::string &datasetId)
    {
        if (datasetId.empty())
            stamp.erase("datasetId");
        else
            stamp["datasetId"] = datasetId;
        return stamp;
    }

    json withoutMeta(json stamp, const std::vector<std::string> &ids)
    {
        const std::unordered_set<std::string> without(ids.begin(), ids.end());
        json meta = json::array();
        for (const auto &id : stamp["meta"])
            if (!without.contains(id.get<std::string>()))
                meta.push_back(id);
        stamp["meta"] = std::move(meta);
        return stamp;
    }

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
        // Never synced with this dataset: nothing is known to be in common. It must not be the
        // local dataset: a first push would tell the Registry it has the dataset it is about to
        // receive, and a pull would delete here the files the Registry does not have.
        return stampAt(readSyncFile(), keyOf(target)).value_or(Database::emptyStamp());
    }

    PullBase SyncManager::getPullBase(const TagComponents &target, const TagComponents &tag,
                                      const json &remoteStamp) const
    {
        const auto key = keyOf(target);
        const auto syncFile = readSyncFile();

        if (const auto own = stampAt(syncFile, key))
        {
            const auto recorded = datasetIdOf(*own);
            const auto current = datasetIdOf(remoteStamp);
            if (recorded.empty() || current.empty() || recorded == current)
                return {*own};
            return {commonStamp(db->getStamp(), remoteStamp), false, true};
        }

        const auto older = olderStamps(syncFile, target, tag);
        for (const auto &stamp : older)
        {
            const auto checksum = checksumOf(stamp);
            if (!checksum.empty() && checksum == checksumOf(remoteStamp))
                return {stamp};
        }

        return {commonStamp(db->getStamp(), remoteStamp), !older.empty()};
    }

    json SyncManager::getPushBase(const TagComponents &target, const TagComponents &tag) const
    {
        const auto key = keyOf(target);
        const auto syncFile = readSyncFile();

        if (const auto own = stampAt(syncFile, key))
            return *own;

        const auto older = olderStamps(syncFile, target, tag);
        return older.empty() ? Database::emptyStamp() : older.front();
    }

    bool SyncManager::hasLastStamp(const TagComponents &target) const
    {
        return stampAt(readSyncFile(), keyOf(target)).has_value();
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

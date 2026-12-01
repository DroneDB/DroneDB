/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include <string>
#include <utility>
#include <vector>

#include "dbops.h"
#include "delta.h"
#include "delta_apply.h"
#include "exceptions.h"
#include "mio.h"
#include "pushmanager.h"
#include "registry_ops.h"
#include "syncmanager.h"
#include "tagmanager.h"

namespace ddb {

namespace {

// A push to one dataset of a Registry, in rounds
class Push {
  public:
    Push(RegistryClient& client, const TagComponents& tagInfo, Database* db, std::ostream& out)
        : pushManager_(&client, tagInfo.organization, tagInfo.dataset),
          syncManager_(db),
          target_(syncTarget(client, tagInfo)),
          tag_(tagInfo),
          db_(db),
          out_(out) {}

    void run() {
        // The stamp of the dataset on the Registry as of the last sync: the empty dataset on a first
        // push, which a Registry that has no such dataset does not look at and one with content
        // answers with "pull first"
        const auto base = syncManager_.getPushBase(target_, tag_);
        // What is pushed and recorded: what changes in the dataset meanwhile is for the next push
        const auto stamp = db_->getStamp();

        const auto moved = movableMeta(base, stamp);
        if (moved.empty()) {
            round(base, stamp);
            return;
        }

        // The ids of the metadata of a moved entry stay, so the Registry would not ask for it: it would remove
        // it with the old path, or leave it there. Without them it removes it, and then it is new to it.
        auto withoutMoved = withoutMeta(stamp, moved);
        withoutMoved["checksum"] = Database::stampChecksum(withoutMoved);
        round(base, withoutMoved, moved);
        round(withoutMoved, stamp);
    }

  private:
    // The metadata that may have moved here since the last sync. All of it is of this dataset, also what
    // the last sync does not list: a push that was not completed may be why.
    std::vector<std::string> movableMeta(const json& base, const json& stamp) const {
        std::vector<std::string> ids;
        if (!base.contains("entries") || !base.contains("meta"))  // the checksum alone: nothing to compare with
            return ids;
        for (auto& meta : findMovableMeta(getDelta(stamp, base), DeltaSide::After, db_, base))
            ids.push_back(std::move(meta.id));
        return ids;
    }

    // Brings the dataset of the Registry from `base` to `stamp`, what the Registry does not have being sent,
    // and records `stamp`. It removes the metadata `removed`, which this dataset has: the last sync forgets
    // it before the commit, or a commit without an answer would let the next pull take it as deleted there.
    void round(const json& base, const json& stamp, const std::vector<std::string>& removed = {}) {
        const auto pir = pushManager_.init(base.value("checksum", ""), stamp);

        // Push meta
        if (pir.neededMeta.size() > 0) {
            out_ << "Transferring metadata (" << pir.neededMeta.size() << ")" << std::endl;
            pushManager_.meta(db_->getMetaManager()->dump(pir.neededMeta), pir.token);
        }

        const auto basePath = db_->rootDirectory();

        for (const auto& file : pir.neededFiles) {
            const auto fullPath = basePath / io::fromUtf8(file);

            out_ << "Transferring '" << file << "'" << std::endl;

            // Foreach of the needed files call POST endpoint
            pushManager_.upload(io::toGenericUtf8(fullPath), file, pir.token);
        }

        // A stamp of an older version may be of another dataset: it is the base of this push, which the Registry
        // proves, and never becomes the last sync with this one. Without a last sync a pull deletes nothing.
        if (!removed.empty() && syncManager_.hasLastStamp(target_))
            syncManager_.setLastStamp(target_, withoutMeta(base, removed));

        // When done call commit endpoint
        pushManager_.commit(pir.token);

        // Update stamp, with the id of the dataset the Registry pushed to (none if it gave none)
        syncManager_.setLastStamp(target_, withDatasetId(stamp, pir.datasetId));
    }

    PushManager pushManager_;
    SyncManager syncManager_;
    TagComponents target_;
    TagComponents tag_;
    Database* db_;
    std::ostream& out_;
};

}  // namespace

void pushDataset(RegistryClient& client, const std::string& path, std::ostream& out) {
    auto db = open(path, true);

    TagManager tagManager(db.get());

    // Get our tag using tagmanager
    const auto tag = tagManager.getTag();

    if (tag.empty())
        throw IndexException("Cannot push if no tag is specified");

    const auto tagInfo = RegistryUtils::parseTag(tag);

    try {
        // 3) Get dataset info
        const auto dsInfo = client.getDatasetInfo(tagInfo.organization, tagInfo.dataset);

        out << "Pushing to '" << tag << "'" << std::endl;
    } catch (RegistryNotFoundException& ex) {

        out << "Pushing to new '" << tag << "'" << std::endl;
    }

    Push(client, tagInfo, db.get(), out).run();

    out << "Push completed" << std::endl;
}

void push(const std::string& registry, bool sslVerify, CredentialProvider& credentials, std::ostream& out,
          const RegistryDeps& deps) {
    const auto currentPath = io::toUtf8(fs::current_path());

    const auto db = open(currentPath, true);
    const auto registryUrl = datasetRegistryUrl(db.get(), registry, "push");

    withAuthenticatedRegistry(registryUrl, sslVerify, credentials, [&](RegistryClient& client) {
        pushDataset(client, currentPath, out);
    }, {}, deps);
}

}  // namespace ddb

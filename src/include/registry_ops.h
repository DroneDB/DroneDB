/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef REGISTRY_OPS_H
#define REGISTRY_OPS_H

// What a dataset does with a Registry: pull, push and clone, one unit each. The *Dataset functions work over a RegistryClient that is logged in; push,
// pull and clone are what the CLI runs from the dataset folder: they find the Registry, log in
// through withAuthenticatedRegistry (registry_auth.h) and ask `credentials` when they must.

#include <ostream>
#include <string>

#include "database.h"
#include "delta_apply.h"
#include "registry_auth.h"
#include "registry_client.h"
#include "registryutils.h"

namespace ddb {

// Pulls the dataset at `path` from the Registry of its tag, applying the changes with
// `mergeStrategy`. A file the user edited and did not add counts with the content it has on the
// disk: the pull never replaces or deletes it unless the strategy is KeepTheirs, and KeepOurs adds
// it to the index as it is. Throws IndexException when the dataset has no tag, and ConflictException
// ("Pull stopped: ...") when conflicts remain with MergeStrategy::DontMerge: the conflicts are
// listed on `out`, the changes without conflicts are applied, and the pull is not recorded.
// Metadata of an entry that was moved on the Registry moves with it here.
// A pull that completes records the stamp of the Registry, with the id it gives the dataset: when
// that id is not the one of the last sync, the dataset at the address is another one and the pull
// starts from what both have, as a first pull does.
void pullDataset(RegistryClient &client, const std::string &path, MergeStrategy mergeStrategy,
                 std::ostream &out);

// Pushes the dataset at `path` to the Registry of its tag: init, the metadata, the files the
// server needs, commit; the id the Registry gives the dataset is recorded with the push. Throws
// IndexException when the dataset has no tag and PullRequiredException when the Registry has changes
// the dataset has not pulled. Nothing in the sequence is tried again; an error ends the push before
// the commit.
// Metadata of entries that were moved is at the new paths on the Registry too: when there may be some, a first
// round pushes the dataset without it and a second one sends it. An error between the two leaves the first
// one committed, and loses nothing: the next push, after a pull when one is required, sends that metadata.
void pushDataset(RegistryClient &client, const std::string &path, std::ostream &out);

// Clones the dataset into `folder` (empty or missing): indexes it, tags it and pulls it
void cloneDataset(RegistryClient &client, const std::string &organization, const std::string &dataset,
                  const std::string &folder, std::ostream &out);

// The Registry of the dataset at `db`: `registry` when given, else the one in its tag.
// `verb` ("push", "pull") names the operation in the error of a dataset without a tag.
std::string datasetRegistryUrl(Database *db, const std::string &registry, const std::string &verb);

// The dataset of `tag` on the Registry `client` talks to, which is what a sync is recorded for: that
// Registry is not the one of the tag when the user names another (--remote)
TagComponents syncTarget(const RegistryClient &client, const TagComponents &tag);

// The operations of the CLI, from the current folder. `registry` may be empty (the tag says).
// Their progress goes to `out`. `deps` are the client's collaborators (RegistryDeps): the defaults
// are the real ones.
void push(const std::string &registry, bool sslVerify, CredentialProvider &credentials, std::ostream &out,
          const RegistryDeps &deps = {});
void pull(const std::string &registry, MergeStrategy mergeStrategy, bool sslVerify,
          CredentialProvider &credentials, std::ostream &out, const RegistryDeps &deps = {});
void clone(const TagComponents &tag, const std::string &folder, bool sslVerify,
           CredentialProvider &credentials, std::ostream &out, const RegistryDeps &deps = {});

} // namespace ddb

#endif // REGISTRY_OPS_H

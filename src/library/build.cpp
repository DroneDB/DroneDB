/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Build rules: which entries are buildable (directly or as the sidecar of a main
// file), where their artifacts go, and the status queries that read them
// (complete, active). Builds run in build_dispatch.cpp, pending markers live in
// pending_markers.cpp and the clean-up in build_cleanup.cpp.

#include "build.h"
#include "stringutil.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <stdexcept>
#include <tuple>

#include "build_internal.h"
#include "build_layout.h"
#include "buildlock.h"
#include "dbops.h"
#include "entry_handler.h"
#include "exceptions.h"
#include "index_sql.h"
#include "json.h"
#include "mio.h"

namespace ddb {

std::vector<std::string> findSidecarMains(const std::string& path, const PrefixLookup& siblings) {
    const std::vector<std::string> mainExtensions = sidecarMainExtensions(path);
    if (mainExtensions.empty())
        return {};

    // Entry paths are dataset-relative and '/'-separated: the siblings of "dir/roads.dbf"
    // with another extension are the paths "dir/roads.<ext>". The path has an extension
    // (a SidecarRule matched it), so its last '.' is in the file name.
    const std::string prefix = path.substr(0, path.rfind('.') + 1);

    struct Ranked {
        size_t extension;  // index in mainExtensions
        int spelling;      // 0 lowercase, 1 uppercase, 2 mixed
        std::string path;
        bool operator<(const Ranked& o) const {
            return std::tie(extension, spelling, path) < std::tie(o.extension, o.spelling, o.path);
        }
    };
    std::vector<Ranked> mains;
    for (auto& candidate : siblings(prefix)) {
        if (candidate.size() <= prefix.size() || !candidate.starts_with(prefix))
            continue;
        const std::string ext = candidate.substr(prefix.size());
        if (ext.find_first_of("./") != std::string::npos)
            continue;
        std::string lower = ext;
        str::toLower(lower);
        const auto it = std::find(mainExtensions.begin(), mainExtensions.end(), lower);
        if (it == mainExtensions.end())
            continue;
        std::string upper = ext;
        str::toUpper(upper);
        const int spelling = ext == lower ? 0 : ext == upper ? 1 : 2;
        mains.push_back({static_cast<size_t>(it - mainExtensions.begin()), spelling, std::move(candidate)});
    }
    std::sort(mains.begin(), mains.end());

    std::vector<std::string> result;
    result.reserve(mains.size());
    for (auto& m : mains)
        result.push_back(std::move(m.path));
    return result;
}

// [prefix, prefix with its last byte + 1): a range of the BINARY path index
static constexpr const char* PathsWithPrefixQuery = "SELECT path FROM entries WHERE path >= ? AND path < ?";

static std::vector<std::string> fetchPathsWithPrefix(Statement& q, const std::string& prefix) {
    std::string upper = prefix;
    upper.back() = static_cast<char>(upper.back() + 1);
    q.bind(1, prefix);
    q.bind(2, upper);
    std::vector<std::string> paths;
    while (q.fetch())
        paths.push_back(q.getText(0));
    q.reset();
    return paths;
}

std::vector<std::string> indexedPathsWithPrefix(Database* db, const std::string& prefix) {
    const auto q = db->query(PathsWithPrefixQuery);
    return fetchPathsWithPrefix(*q, prefix);
}

std::vector<std::string> findSidecarMains(Database* db, const std::string& path) {
    return findSidecarMains(path, [db](const std::string& prefix) { return indexedPathsWithPrefix(db, prefix); });
}

// The handler that builds e, or nullptr when e is not built by itself
static const EntryHandler* buildingHandler(const Entry& e) {
    const EntryHandler& handler = entryHandler(e.type);
    return handler.isBuildable(e) ? &handler : nullptr;
}

BuildPropertyColumns::BuildPropertyColumns() {
    for (const EntryHandler* handler : entryHandlers())
        for (const std::string& key : handler->buildPropertyKeys()) {
            // A key is a name in the code, never data: it goes into the SQL as it is
            if (key.empty() || !std::all_of(key.begin(), key.end(), [](char c) {
                    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                }))
                throw std::logic_error("Invalid build property key '" + key + "' of " + handler->name());
            if (std::find(keys_.begin(), keys_.end(), key) == keys_.end())
                keys_.push_back(key);
        }
    for (const std::string& key : keys_)
        sql_ += (sql_.empty() ? "" : ", ") + std::string("properties -> '$.") + key + "'";
    // A query with no property column still has one column there
    if (sql_.empty())
        sql_ = "NULL";
}

json BuildPropertyColumns::read(const Statement& row, int first, EntryType type) const {
    json properties = json::object();
    for (const std::string& key : entryHandler(type).buildPropertyKeys()) {
        const auto column = std::find(keys_.begin(), keys_.end(), key);
        if (column == keys_.end())
            continue;
        const std::string text = row.getText(first + static_cast<int>(column - keys_.begin()));
        if (text.empty())
            continue;
        auto value = json::parse(text, nullptr, false);
        if (!value.is_discarded())
            properties[key] = std::move(value);
    }
    return properties;
}

std::string buildKeyOfRow(const std::string& hash, EntryType type, const json& properties) {
    Entry e;
    e.hash = hash;
    e.type = type;
    e.properties = properties;
    return entryHandler(type).buildKey(e);
}

// The target of a build of entry by handler. Its build rules read properties of the entry (and its
// footprint): an entry that does not carry them (a summary) gets them from the index.
static BuildTarget makeBuildTarget(Entry entry, const EntryHandler& handler, bool viaDependency,
                                   const EntryLookup& lookup) {
    if (handler.buildReadsIndex() && !entry.properties.is_object())
        if (const auto indexed = lookup(entry.path)) {
            entry.properties = indexed->properties;
            entry.polygon_geom = indexed->polygon_geom;
        }
    std::string key = handler.buildKey(entry);
    return BuildTarget{std::move(entry), std::move(key), handler.subfolder(), &handler, viaDependency};
}

// Special case: some files are not buildable by themselves but their build is the
// build of their main file, under its key, e.g. the .dbf of a shapefile or the .prj
// of a drawing (SidecarRule). A sidecar is buildable only while its main file is
// indexed: an orphan .prj next to a raster is not (otherwise it is never "complete"
// and is rebuilt forever by completeness sweeps).
static std::optional<BuildTarget> resolveDependencyTarget(const Entry& e, const EntryLookup& lookup,
                                                          const PrefixLookup& siblings) {
    if (e.type != EntryType::Generic)
        return std::nullopt;

    for (const auto& candidate : findSidecarMains(e.path, siblings)) {
        const auto mainEntry = lookup(candidate);
        if (!mainEntry)
            continue;
        if (const EntryHandler* handler = buildingHandler(*mainEntry))
            return makeBuildTarget(*mainEntry, *handler, true, lookup);
    }
    return std::nullopt;
}

std::optional<BuildTarget> resolveBuildTarget(const Entry& e, const EntryLookup& lookup,
                                              const PrefixLookup& siblings) {
    if (const EntryHandler* handler = buildingHandler(e))
        return makeBuildTarget(e, *handler, false, lookup);

    return resolveDependencyTarget(e, lookup, siblings);
}

std::optional<BuildTarget> resolveBuildTarget(Database* db, const Entry& e) {
    return resolveBuildTarget(
        e, [db](const std::string& p) { return getEntry(db, p); },
        [db](const std::string& prefix) { return indexedPathsWithPrefix(db, prefix); });
}

std::optional<std::string> buildSubfolder(Database* db, const std::string& path) {
    const auto e = getEntry(db, path);
    if (!e)
        throw InvalidArgsException(path + " is not a valid path in the database.");

    const auto target = resolveBuildTarget(db, *e);
    if (!target)
        return std::nullopt;

    return target->subfolder;
}

bool isBuildable(Database* db, const std::string& path) {
    return buildSubfolder(db, path).has_value();
}

// isBuildComplete() for a resolved target. For dependencies, completeness is
// defined by the main file's artifacts.
static bool isTargetBuildComplete(const fs::path& buildDirectory, const BuildTarget& target) {
    return target.handler->isComplete(target.entry, buildDirectory / io::fromUtf8(target.key));
}

bool isBuildComplete(Database* db, const std::string& path) {
    const auto e = getEntry(db, path);
    if (!e)
        return false;

    const auto target = resolveBuildTarget(db, *e);
    return target && isTargetBuildComplete(db->buildDirectory(), *target);
}

// The footprint of the entries whose build rules read it (EntryHandler::buildReadsFootprint), NULL
// for the others: a column of a query of the index that reads entries for their builds
static std::string footprintColumnSql() {
    std::string types;
    for (const EntryHandler* handler : entryHandlers())
        if (handler->buildReadsFootprint())
            types += (types.empty() ? "" : ", ") + std::to_string(static_cast<int>(handler->type()));
    if (types.empty())
        return "NULL";
    return "CASE WHEN type IN (" + types + ") THEN " + geometryCoordinatesSql("polygon_geom") + " END";
}

IndexBuildTargets::IndexBuildTargets(Database* db)
    // Only the columns the build rules read
    : byPath_(db->query("SELECT path, hash, type, " + properties_.sql() + ", " + footprintColumnSql() +
                        " FROM entries WHERE path = ?")),
      byPrefix_(db->query(PathsWithPrefixQuery)) {}

std::optional<Entry> IndexBuildTargets::lookup(const std::string& path) {
    byPath_->bind(1, path);
    std::optional<Entry> found;
    if (byPath_->fetch()) {
        found.emplace();
        found->path = byPath_->getText(0);
        found->hash = byPath_->getText(1);
        found->type = static_cast<EntryType>(byPath_->getInt(2));
        found->properties = properties_.read(*byPath_, 3, found->type);
        found->parsePolygonGeometry(byPath_->getText(3 + properties_.columnCount()));
    }
    byPath_->reset();
    return found;
}

std::optional<BuildTarget> IndexBuildTargets::resolve(const Entry& e) {
    return resolveBuildTarget(
        e, [this](const std::string& p) { return lookup(p); },
        [this](const std::string& prefix) { return fetchPathsWithPrefix(*byPrefix_, prefix); });
}

EntriesOfBuildKey::EntriesOfBuildKey(Database* db)
    : byHash_(db->query("SELECT type, " + properties_.sql() + " FROM entries WHERE hash = ? ORDER BY type")) {}

std::vector<EntryType> EntriesOfBuildKey::types(const std::string& key) {
    const std::string hash(buildKeyHash(key));
    byHash_->bind(1, hash);
    std::vector<EntryType> types;
    while (byHash_->fetch()) {
        const auto type = static_cast<EntryType>(byHash_->getInt(0));
        if (buildKeyOfRow(hash, type, properties_.read(*byHash_, 1, type)) == key)
            types.push_back(type);
    }
    byHash_->reset();
    return types;
}

void forEachIndexedBuild(Database* db, const IndexedBuildVisitor& visit) {
    const BuildPropertyColumns properties;
    const auto q = db->query("SELECT path, hash, type, " + properties.sql() +
                             " FROM entries WHERE hash IS NOT NULL AND hash <> ''");
    while (q->fetch()) {
        const std::string hash = q->getText(1);
        const auto type = static_cast<EntryType>(q->getInt(2));
        visit(q->getText(0), hash, buildKeyOfRow(hash, type, properties.read(*q, 3, type)));
    }
}

std::vector<BuildStatus> getBuildStatus(Database* db, const std::vector<std::string>& paths) {
    IndexBuildTargets targets(db);
    const fs::path buildDirectory = db->buildDirectory();
    std::vector<BuildStatus> result;
    result.reserve(paths.size());

    for (const auto& path : paths) {
        BuildStatus status;
        status.path = path;

        if (const auto e = targets.lookup(path)) {
            status.exists = true;

            const auto target = targets.resolve(*e);
            status.buildable = target.has_value();
            status.complete = target && isTargetBuildComplete(buildDirectory, *target);
        }

        result.push_back(std::move(status));
    }

    return result;
}

bool isBuildActive(Database* db, const std::string& path) {
    const auto e = getEntry(db, path);
    if (!e)
        return false;

    // For dependencies, the lock is the main file's
    const auto target = resolveBuildTarget(db, *e);
    if (!target)
        return false;

    // Construct the output folder path
    std::string outPath = io::toUtf8(db->buildDirectory());
    fs::path baseOutputPath = io::fromUtf8(outPath) / io::fromUtf8(target->key);
    std::string outputFolder = io::toUtf8(baseOutputPath / target->subfolder);
    std::string lockFile = buildLockPath(outputFolder);

    LOGD << "Checking for active build in: " << outputFolder;

    if (!fs::exists(io::fromUtf8(lockFile))) {
        return false;  // No lock file means no active build
    }

    if (BuildLock::isHeld(outputFolder)) {
        LOGD << "Active build detected (kernel lock held): " << lockFile;
        return true;
    }

    // No live holder: the file is the leftover of a crashed build. It is removed here, as it
    // always was; a pure probe is BuildLock::isHeld. A build that took the lock since the probe
    // keeps it (removeIfStale fails) and is reported active.
    return !BuildLock::removeIfStale(outputFolder);
}

}  // namespace ddb

/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The build manifest (build_manifest.h). The build state and the existing artifacts of
// entries come from the EntryHandler registry; reading them is side-effect free and costs a
// bounded number of filesystem queries (counted through the BuildProbe seam); build files are
// resolved inside an artifact only; a build copies with its pending marker.

#include <algorithm>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "build.h"
#include "build_internal.h"
#include "build_layout.h"
#include "build_manifest.h"
#include "buildlock.h"
#include "contract_fixtures.h"
#include "dbops.h"
#include "entry_handler.h"
#include "exceptions.h"
#include "gtest/gtest.h"
#include "mio.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace {

using namespace ddb;

const std::string H_COG(64, 'a');      // ortho.tif: complete COG
const std::string H_DSM(64, 'b');      // dsm.tif: never built
const std::string H_COPC(64, 'c');     // cloud.laz: COPC, and an EPT leftover
const std::string H_ROADS(64, 'd');    // roads.shp: GeoPackage + MVT
const std::string H_EPT(64, '3');      // old.laz: legacy EPT only
const std::string H_CAD(64, '4');      // plan.dxf: GeoPackage + local.json (no CRS)
const std::string H_PENDING(64, '5');  // pending.shp: deferred, a dependency missing
const std::string H_BUSY(64, '6');     // busy.tif: a live build holds the lock
const std::string H_STALE(64, '7');    // stale.tif: complete, a crashed build's lock file
const std::string H_SPLAT(64, '8');    // splat.spz: RAD + bounds
const std::string H_MODEL(64, '9');    // model.obj: legacy Nexus (nxs/) + 3D Tiles
const std::string H_TILES(64, 'f');    // city.3tz: 3D Tiles

const std::vector<std::string> kPaths = {"ortho.tif",  "dsm.tif",   "cloud.laz",  "old.laz",   "roads.shp",
                                         "roads.dbf",  "plan.dxf",  "pending.shp", "busy.tif", "stale.tif",
                                         "splat.spz",  "model.obj", "city.3tz",   "photo.jpg", "orphan.dbf",
                                         "dir",        "missing.tif"};

struct ManifestFixture : IndexFixture {
    fs::path build;

    explicit ManifestFixture(const std::string& name) : IndexFixture(name), build(fs::absolute(db->buildDirectory())) {
        insertEntry(db.get(), "ortho.tif", H_COG, EntryType::GeoRaster);
        insertEntry(db.get(), "dsm.tif", H_DSM, EntryType::GeoRaster);
        insertEntry(db.get(), "cloud.laz", H_COPC, EntryType::PointCloud);
        insertEntry(db.get(), "old.laz", H_EPT, EntryType::PointCloud);
        insertEntry(db.get(), "roads.shp", H_ROADS, EntryType::Vector);
        insertEntry(db.get(), "roads.dbf", std::string(64, 'e'), EntryType::Generic);
        insertEntry(db.get(), "plan.dxf", H_CAD, EntryType::Vector);
        insertEntry(db.get(), "pending.shp", H_PENDING, EntryType::Vector);
        insertEntry(db.get(), "busy.tif", H_BUSY, EntryType::GeoRaster);
        insertEntry(db.get(), "stale.tif", H_STALE, EntryType::GeoRaster);
        insertEntry(db.get(), "splat.spz", H_SPLAT, EntryType::GaussianSplat);
        insertEntry(db.get(), "model.obj", H_MODEL, EntryType::Model);
        insertEntry(db.get(), "city.3tz", H_TILES, EntryType::Tiles3D);
        insertEntry(db.get(), "photo.jpg", std::string(64, '1'), EntryType::GeoImage);
        insertEntry(db.get(), "orphan.dbf", std::string(64, '2'), EntryType::Generic);
        insertEntry(db.get(), "dir", "", EntryType::Directory);

        writeBuiltCog(build / H_COG);
        writeFile(build / H_COPC / "copc" / "cloud.copc.laz", "x");
        writeFile(build / H_COPC / "ept" / "ept.json", "{}");
        writeFile(build / H_EPT / "ept" / "ept.json", "{}");
        writeFile(build / H_ROADS / "vec" / "source.gpkg", "x");
        writeFile(build / H_ROADS / "mvt" / "metadata.json", "{}");
        writeFile(build / H_ROADS / "mvt" / "0" / "0" / "0.pbf", "x");
        writeFile(build / H_CAD / "vec" / "source.gpkg", "x");
        writeFile(build / H_CAD / "vec" / "local.json", "{}");
        writeFile(build / pendingMarkerName(H_PENDING, "pending.shp"), "1700000000\nsub/pending.shx\nsub/pending.dbf\n");
        fs::create_directories(build / H_BUSY);
        writeBuiltCog(build / H_STALE);
        writeFile(build / H_STALE / "cog.building", "12345");  // no live holder
        writeFile(build / H_SPLAT / "gsplat" / "model.rad", "x");
        writeFile(build / H_SPLAT / "gsplat" / "bounds.json", "{}");
        writeFile(build / H_MODEL / "nxs" / "model.nxz", "x");
        writeFile(build / H_MODEL / "3dtiles" / "tileset.json", "{}");
        writeFile(build / H_TILES / "3dtiles" / "tileset.json", "{}");
    }

    std::map<std::string, EntryBuild> readAll(const BuildProbe& probe = filesystemBuildProbe()) {
        BuildStateReader reader(db.get(), probe);
        std::map<std::string, EntryBuild> builds;
        for (const auto& path : kPaths) {
            if (const auto e = reader.lookup(path))
                builds[path] = reader.read(*e);
        }
        return builds;
    }
};

std::vector<std::string> roles(const EntryBuild& b) {
    std::vector<std::string> r;
    for (const auto& a : b.artifacts)
        r.push_back(a.role);
    return r;
}

// Counts every filesystem query of a build state read, by kind
class CountingProbe : public BuildProbe {
  public:
    mutable std::map<std::string, int> calls;

    int total() const {
        int n = 0;
        for (const auto& [kind, count] : calls)
            n += count;
        return n;
    }

    std::optional<std::vector<DirectoryName>> list(const fs::path& dir) const override {
        calls["list"]++;
        return BuildProbe::list(dir);
    }
    bool isFile(const fs::path& path) const override {
        calls["isFile"]++;
        return BuildProbe::isFile(path);
    }
    std::optional<PendingMarker> readPendingMarker(const fs::path& path) const override {
        calls["readPendingMarker"]++;
        return BuildProbe::readPendingMarker(path);
    }
    bool isLockHeld(const fs::path& outputFolder) const override {
        calls["isLockHeld"]++;
        return BuildProbe::isLockHeld(outputFolder);
    }
    bool isComplete(const EntryHandler& handler, const Entry& e, const fs::path& root) const override {
        calls["isComplete"]++;
        return BuildProbe::isComplete(handler, e, root);
    }
    std::string version(const fs::path& file) const override {
        calls["version"]++;
        return BuildProbe::version(file);
    }
};

TEST(BuildManifest, StatesAndExistingArtifacts) {
    ManifestFixture fx(TEST_NAME);
    BuildLock liveBuild((fx.build / H_BUSY / "cog").string());
    auto b = fx.readAll();

    EXPECT_EQ(b["ortho.tif"].state, BuildState::Complete);
    EXPECT_EQ(roles(b["ortho.tif"]), (std::vector<std::string>{"raster.cog"}));
    EXPECT_EQ(b["ortho.tif"].source, "ortho.tif");
    EXPECT_EQ(b["ortho.tif"].hash, H_COG);
    EXPECT_EQ(b["ortho.tif"].root, fx.build / H_COG);

    EXPECT_TRUE(b["dsm.tif"].buildable);
    EXPECT_EQ(b["dsm.tif"].state, BuildState::None);
    EXPECT_TRUE(b["dsm.tif"].artifacts.empty());
    EXPECT_FALSE(b["dsm.tif"].lastAttempt.has_value());
    EXPECT_FALSE(b["dsm.tif"].retryAfter.has_value()) << "no marker, no retry time";
    EXPECT_FALSE(b["dsm.tif"].awaitingFiles) << "no marker, no file awaited";
    EXPECT_FALSE(b["ortho.tif"].retryAfter.has_value());

    // The legacy EPT is served only while there is no COPC (Registry's fallback, now in libddb)
    EXPECT_EQ(roles(b["cloud.laz"]), (std::vector<std::string>{"pointcloud.copc"}));
    EXPECT_EQ(roles(b["old.laz"]), (std::vector<std::string>{"pointcloud.ept"}));
    EXPECT_TRUE(b["old.laz"].artifacts[0].legacy);
    EXPECT_EQ(b["old.laz"].artifacts[0].fallbackFor, "pointcloud.copc");
    EXPECT_EQ(b["old.laz"].state, BuildState::None) << "an EPT-only point cloud is rebuilt to COPC";

    EXPECT_EQ(b["roads.shp"].state, BuildState::Complete);
    EXPECT_EQ(roles(b["roads.shp"]), (std::vector<std::string>{"vector.gpkg", "vector.mvt"}));
    EXPECT_EQ(roles(b["plan.dxf"]), (std::vector<std::string>{"vector.gpkg", "vector.local"}));
    EXPECT_EQ(b["plan.dxf"].state, BuildState::Complete);

    // A sidecar reports its main file's build
    EXPECT_TRUE(b["roads.dbf"].buildable);
    EXPECT_EQ(b["roads.dbf"].source, "roads.shp");
    EXPECT_EQ(b["roads.dbf"].hash, H_ROADS);
    EXPECT_EQ(roles(b["roads.dbf"]), roles(b["roads.shp"]));

    EXPECT_EQ(b["pending.shp"].state, BuildState::Pending);
    EXPECT_EQ(b["pending.shp"].missingDependencies,
              (std::vector<std::string>{"sub/pending.shx", "sub/pending.dbf"}));
    EXPECT_EQ(b["pending.shp"].lastAttempt, std::optional<time_t>(1700000000));
    EXPECT_EQ(b["pending.shp"].retryAfter, std::optional<time_t>(1700000060)) << "lastAttempt + the 60 s backoff";
    EXPECT_TRUE(b["pending.shp"].awaitingFiles) << "a marker that lists missing files awaits them";

    EXPECT_EQ(b["busy.tif"].state, BuildState::Building);
    EXPECT_EQ(b["stale.tif"].state, BuildState::Complete) << "a lock file without a live holder is no build";

    EXPECT_EQ(roles(b["splat.spz"]), (std::vector<std::string>{"gsplat.lod", "gsplat.bounds"}));
    EXPECT_EQ(b["splat.spz"].state, BuildState::Complete);
    // A model built before bm3d: its Nexus file is served next to the 3D Tiles it also has
    EXPECT_EQ(roles(b["model.obj"]), (std::vector<std::string>{"model.nexus", "model.3dtiles"}));
    EXPECT_TRUE(b["model.obj"].artifacts[0].legacy);
    EXPECT_EQ(b["model.obj"].artifacts[0].fallbackFor, "model.bm3d");
    EXPECT_EQ(b["model.obj"].state, BuildState::None)
        << "a model with only the legacy build is rebuilt to bm3d";
    EXPECT_EQ(roles(b["city.3tz"]), (std::vector<std::string>{"model.3dtiles"}));

    for (const auto* path : {"photo.jpg", "orphan.dbf", "dir"}) {
        SCOPED_TRACE(path);
        EXPECT_FALSE(b[path].buildable);
        EXPECT_EQ(b[path].state, BuildState::None);
        EXPECT_TRUE(b[path].hash.empty());
        EXPECT_TRUE(b[path].root.empty());
        EXPECT_TRUE(b[path].artifacts.empty());
    }
}

// The DXF that the build of a DWG kept is listed while it exists. A build made before it was kept
// has none and is complete all the same: only a rescan or a rebuild adds it
TEST(BuildManifest, DwgDxfIsListedOnlyWhenKept) {
    ManifestFixture fx(TEST_NAME);
    const std::string hash(64, '0');
    insertEntry(fx.db.get(), "plan.dwg", hash, EntryType::Vector);
    writeFile(fx.build / hash / "vec" / "source.gpkg", "x");
    writeFile(fx.build / hash / "vec" / "local.json", "{}");
    BuildStateReader reader(fx.db.get(), filesystemBuildProbe());
    const auto entry = reader.lookup("plan.dwg");
    ASSERT_TRUE(entry);

    const auto before = reader.read(*entry);
    EXPECT_EQ(roles(before), (std::vector<std::string>{"vector.gpkg", "vector.local"}));
    EXPECT_EQ(before.state, BuildState::Complete);

    writeFile(fx.build / hash / "vec" / "drawing.dxf", "0\nEOF\n");
    const auto after = reader.read(*entry);
    EXPECT_EQ(roles(after), (std::vector<std::string>{"vector.gpkg", "vector.local", "vector.dxf"}));
    EXPECT_EQ(after.state, BuildState::Complete);
    const auto& dxf = after.artifacts.back();
    EXPECT_EQ(dxf.path, "vec/drawing.dxf");
    EXPECT_EQ(dxf.mediaType, "image/vnd.dxf");
    EXPECT_TRUE(dxf.downloadName.empty());
}

// "buildable" and "complete" agree with getBuildStatus(), the rules of DDBIsBuildable and
// DDBIsBuildComplete, for every entry that is neither building nor pending
TEST(BuildManifest, AgreesWithGetBuildStatus) {
    ManifestFixture fx(TEST_NAME);
    auto b = fx.readAll();
    const auto statuses = getBuildStatus(fx.db.get(), kPaths);
    for (const auto& s : statuses) {
        SCOPED_TRACE(s.path);
        if (!s.exists) {
            EXPECT_EQ(b.count(s.path), 0u);
            continue;
        }
        EXPECT_EQ(b[s.path].buildable, s.buildable);
        if (b[s.path].state != BuildState::Pending && b[s.path].state != BuildState::Building) {
            EXPECT_EQ(b[s.path].state == BuildState::Complete, s.complete);
        }
    }
}

// The probe budget: no filesystem query for an entry that is not buildable; for a
// buildable one, the build root listing and the pending marker read, a lock probe only when a
// lock file exists, one query per existing artifact folder, one version per existing artifact,
// and at most the completeness check getBuildStatus() makes (none for a building or pending
// entry, or a missing build root)
TEST(BuildManifest, ProbeBudget) {
    ManifestFixture fx(TEST_NAME);
    BuildLock liveBuild((fx.build / H_BUSY / "cog").string());
    BuildStateReader reader(fx.db.get(), filesystemBuildProbe());

    // The artifact folders of each entry's build that exist (file artifacts: their folder;
    // directory artifacts: their index)
    const std::map<std::string, int> existingFolders = {
        {"ortho.tif", 1}, {"cloud.laz", 1}, {"old.laz", 1}, {"roads.shp", 2}, {"roads.dbf", 2},
        {"plan.dxf", 1},  {"stale.tif", 1}, {"splat.spz", 1}, {"model.obj", 2}, {"city.3tz", 1}};
    const std::set<std::string> lockFiles = {"busy.tif", "stale.tif"};

    for (const auto& path : kPaths) {
        SCOPED_TRACE(path);
        const auto e = reader.lookup(path);
        if (!e)
            continue;
        CountingProbe probe;
        BuildStateReader counted(fx.db.get(), probe);
        const EntryBuild b = counted.read(*e);

        if (!b.buildable) {
            EXPECT_EQ(probe.total(), 0) << "a non-buildable entry costs no filesystem query";
            continue;
        }
        const auto folders = existingFolders.count(path) ? existingFolders.at(path) : 0;
        const int lock = lockFiles.count(path) ? 1 : 0;
        EXPECT_EQ(probe.calls["readPendingMarker"], 1);
        EXPECT_EQ(probe.calls["isLockHeld"], lock) << "the lock is probed only when its file exists";
        EXPECT_LE(probe.calls["isComplete"], 1) << "at most getBuildStatus()'s completeness check";
        if (b.state == BuildState::Building || b.state == BuildState::Pending) {
            EXPECT_EQ(probe.calls["isComplete"], 0);
        }
        const int versions = static_cast<int>(b.artifacts.size());
        EXPECT_EQ(probe.calls["version"], versions) << "one version per existing artifact";
        EXPECT_LE(probe.total() - probe.calls["isComplete"], 2 + folders + lock + versions);
    }

    // A never-built entry: its build root listing and its marker read, nothing else
    const auto dsm = reader.lookup("dsm.tif");
    ASSERT_TRUE(dsm);
    CountingProbe probe;
    BuildStateReader counted(fx.db.get(), probe);
    counted.read(*dsm);
    EXPECT_EQ(probe.total(), 2);
}

// Reading build states changes nothing on disk. DDBIsBuildActive removes a stale lock file
// (BuildLock::removeIfStale); the manifest only asks (BuildLock::isHeld).
TEST(BuildManifest, ReadingIsSideEffectFree) {
    ManifestFixture fx(TEST_NAME);
    const fs::path staleLock = fx.build / H_STALE / "cog.building";
    const auto before = getEntries(fx.build);

    const json listed = getBuildArtifactsJson(fx.db.get(), kPaths);
    EntryQuery everything;
    listEntriesJson(fx.db.get(), everything, true);

    EXPECT_TRUE(fs::exists(staleLock)) << "the manifest reclaimed a stale lock";
    EXPECT_EQ(getEntries(fx.build).size(), before.size());
    EXPECT_FALSE(fs::exists(fx.build / H_DSM)) << "a build root was created";
    EXPECT_EQ(listed.size(), kPaths.size());

    // The old probe, for contrast: it removes the leftover
    EXPECT_FALSE(isBuildActive(fx.db.get(), "stale.tif"));
    EXPECT_FALSE(fs::exists(staleLock));
}

TEST(BuildManifest, Json) {
    ManifestFixture fx(TEST_NAME);
    const json out = getBuildArtifactsJson(fx.db.get(), {"ortho.tif", "pending.shp", "dir", "missing.tif"});
    ASSERT_EQ(out.size(), 4u);

    EXPECT_EQ(out[0]["path"], "ortho.tif");
    EXPECT_EQ(out[0]["exists"], true);
    EXPECT_EQ(out[0]["hash"], H_COG);
    EXPECT_EQ(out[0]["type"], static_cast<int>(EntryType::GeoRaster));
    const json& cog = out[0]["build"];
    EXPECT_EQ(cog["state"], "complete");
    EXPECT_EQ(cog["root"], io::toUtf8(fx.build / H_COG));
    EXPECT_TRUE(cog["lastAttempt"].is_null());
    EXPECT_TRUE(cog["retryAfter"].is_null());
    json expectedCog = json::parse(R"([{"role": "raster.cog", "path": "cog/cog.tif", "kind": "file",
                  "mediaType": "image/tiff; application=geotiff; profile=cloud-optimized",
                  "downloadName": "cog.tif"}])");
    expectedCog[0]["version"] = buildFileVersion(fx.build / H_COG / "cog" / "cog.tif");
    // The stand-in COG has no statistics next to it, nor those of its source
    expectedCog[0]["statistics"] = false;
    expectedCog[0]["sourceStatistics"] = false;
    EXPECT_EQ(cog["artifacts"], expectedCog);

    // A legacy artifact names the role it stands in for; no other artifact has the member
    const json legacy = getBuildArtifactsJson(fx.db.get(), {"old.laz"});
    json expectedLegacy = json::parse(R"([{"role": "pointcloud.ept", "path": "ept", "kind": "dir",
                  "mediaType": "application/json", "index": "ept.json", "legacy": true,
                  "fallbackFor": "pointcloud.copc"}])");
    // The version of a directory is the one of its index
    expectedLegacy[0]["version"] = buildFileVersion(fx.build / H_EPT / "ept" / "ept.json");
    EXPECT_EQ(legacy[0]["build"]["artifacts"], expectedLegacy);

    EXPECT_EQ(out[1]["build"]["state"], "pending");
    EXPECT_EQ(out[1]["build"]["lastAttempt"], 1700000000);
    EXPECT_EQ(out[1]["build"]["retryAfter"], 1700000060);
    EXPECT_EQ(out[1]["build"]["awaitingFiles"], true);
    EXPECT_EQ(cog["awaitingFiles"], false);

    EXPECT_TRUE(out[2]["hash"].is_null());
    EXPECT_EQ(out[2]["build"], json::parse(R"({"buildable": false, "source": null, "hash": null, "key": null, "root": null,
        "state": "none", "missingDependencies": [], "awaitingFiles": false, "lastAttempt": null,
        "retryAfter": null, "artifacts": []})"));

    EXPECT_EQ(out[3], json::parse(R"({"path": "missing.tif", "exists": false})"));
}

// "awaitingFiles" is the rule of the pending marker, the one DDBGetPendingBuildInfo reports: a
// marker released by the add of a file it waited for keeps the build pending but awaits nothing
TEST(BuildManifest, AwaitingFilesFollowsThePendingMarker) {
    ManifestFixture fx(TEST_NAME);
    const auto awaiting = [&] {
        return getBuildArtifactsJson(fx.db.get(), {"pending.shp"})[0]["build"]["awaitingFiles"].get<bool>();
    };
    const auto infoAwaiting = [&] {
        const auto infos = getPendingBuildInfo(fx.db.get());
        const auto it = std::find_if(infos.begin(), infos.end(),
                                     [](const PendingBuildInfo& i) { return i.hash == H_PENDING; });
        EXPECT_NE(it, infos.end());
        return it != infos.end() && it->awaitingFiles;
    };

    EXPECT_TRUE(awaiting());
    EXPECT_EQ(awaiting(), infoAwaiting());

    ASSERT_TRUE(releasePendingMarker(fx.build / pendingMarkerName(H_PENDING, "pending.shp")));
    const json released = getBuildArtifactsJson(fx.db.get(), {"pending.shp"})[0]["build"];
    EXPECT_EQ(released["state"], "pending") << "a released build is still deferred, due at once";
    EXPECT_FALSE(awaiting());
    EXPECT_EQ(awaiting(), infoAwaiting());
}

// "retryAfter" is the retry rule of buildPending(): the backoff after the last attempt, never
// past the largest time_t
TEST(BuildManifest, RetryAfterIsLastAttemptPlusTheBackoff) {
    static_assert(PendingRetryBackoffSeconds == 60);
    static_assert(pendingRetryAfter(1700000000) == 1700000060);
    EXPECT_EQ(pendingRetryAfter(0), 60) << "a marker without a time (0) is long due";
    constexpr time_t latest = std::numeric_limits<time_t>::max();
    EXPECT_EQ(pendingRetryAfter(latest - 61), latest - 1);
    EXPECT_EQ(pendingRetryAfter(latest - 60), latest);
    EXPECT_EQ(pendingRetryAfter(latest), latest) << "saturated, not overflowed";
}

// DDBListEntriesEx without builds is DDBListEntries, byte for byte; with builds each entry gets
// the object DDBGetBuildArtifacts reports for it
TEST(BuildManifest, ListEntriesWithBuild) {
    ManifestFixture fx(TEST_NAME);
    EntryQuery query;
    query.withDetails = false;

    std::ostringstream plain;
    writeEntries(plain, listEntries(fx.db.get(), query), OutputFormat::Json);
    EXPECT_EQ(listEntriesJson(fx.db.get(), query, false), plain.str());

    const json listed = json::parse(listEntriesJson(fx.db.get(), query, true));
    const json direct = getBuildArtifactsJson(fx.db.get(), kPaths);
    ASSERT_EQ(listed.size(), kPaths.size() - 1);  // missing.tif
    for (const auto& item : listed) {
        SCOPED_TRACE(item["path"].get<std::string>());
        const auto it = std::find_if(direct.begin(), direct.end(),
                                     [&](const json& d) { return d["path"] == item["path"]; });
        ASSERT_NE(it, direct.end());
        EXPECT_EQ(item["build"], (*it)["build"]);
    }
}

// Real builds (GDAL, in process) produce what the handlers declare: every listed artifact
// resolves, a directory through its index
TEST(BuildManifest, RealBuildsMatchTheManifest) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    IndexFixture fx(TEST_NAME);
    for (const auto* name : {"ortho.tif", "layer.geojson"})
        contract::copyInputs(contract::inputsDir() / name, fx.root / name);
    addToIndex(fx.db.get(), {(fx.root / "ortho.tif").string(), (fx.root / "layer.geojson").string()});
    buildAll(fx.db.get(), "", false);

    const json out = getBuildArtifactsJson(fx.db.get(), {"ortho.tif", "layer.geojson"});
    const std::vector<std::vector<std::string>> expected = {{"raster.cog"}, {"vector.gpkg", "vector.mvt"}};
    for (size_t i = 0; i < out.size(); i++) {
        SCOPED_TRACE(out[i]["path"].get<std::string>());
        const json& build = out[i]["build"];
        EXPECT_EQ(build["state"], "complete");
        std::vector<std::string> found;
        for (const auto& a : build["artifacts"]) {
            found.push_back(a["role"].get<std::string>());
            const std::string file = a["kind"] == "dir" ? a["path"].get<std::string>() + "/" + a["index"].get<std::string>()
                                                        : a["path"].get<std::string>();
            const ResolvedBuildFile resolved = resolveBuildFile(fx.db.get(), build["hash"].get<std::string>(), file);
            EXPECT_TRUE(fileExistsAndNonEmpty(resolved.path)) << file;
            EXPECT_EQ(resolved.mediaType, a["mediaType"].get<std::string>()) << file;
            EXPECT_EQ(resolved.version, a["version"].get<std::string>()) << file;
        }
        EXPECT_EQ(found, expected[i]);
    }

    // A forced rebuild publishes new files under the same hash: every artifact gets a new version
    buildAll(fx.db.get(), "", true);
    const json rebuilt = getBuildArtifactsJson(fx.db.get(), {"ortho.tif", "layer.geojson"});
    for (size_t i = 0; i < out.size(); i++) {
        SCOPED_TRACE(out[i]["path"].get<std::string>());
        EXPECT_EQ(rebuilt[i]["build"]["hash"], out[i]["build"]["hash"]);
        ASSERT_EQ(rebuilt[i]["build"]["artifacts"].size(), out[i]["build"]["artifacts"].size());
        for (size_t j = 0; j < out[i]["build"]["artifacts"].size(); j++)
            EXPECT_NE(rebuilt[i]["build"]["artifacts"][j]["version"], out[i]["build"]["artifacts"][j]["version"])
                << out[i]["build"]["artifacts"][j]["role"];
    }
}

// ---- A new type reaches the manifest with no other change ---------------------------------

constexpr auto ManifestFakeType = static_cast<EntryType>(31);

class ManifestFakeHandler : public EntryHandler {
  public:
    ManifestFakeHandler() : EntryHandler(ManifestFakeType, "ManifestFake") {}
    std::vector<std::string> extensions() const override { return {"ddbmanifestfake"}; }
    std::string subfolder() const override { return "fake"; }
    std::vector<BuildArtifact> artifacts() const override {
        return {BuildArtifact::file("fake.out", "fake/out.txt", "text/plain", "out.txt")};
    }
};

TEST(BuildManifest, FakeTypeAppearsInTheManifest) {
    ManifestFixture fx(TEST_NAME);
    const std::string hash(64, '0');
    {
        ScopedEntryHandler registration(std::make_unique<ManifestFakeHandler>());
        insertEntry(fx.db.get(), "a.ddbmanifestfake", hash, ManifestFakeType);
        writeFile(fx.build / hash / "fake" / "out.txt", "x");

        const json types = entryTypesJson();
        const auto fake = std::find_if(types.begin(), types.end(),
                                       [](const json& t) { return t["name"] == "ManifestFake"; });
        ASSERT_NE(fake, types.end());
        EXPECT_EQ((*fake)["roles"], json::parse(R"(["fake.out"])"));
        EXPECT_EQ((*fake)["buildable"], true);

        const json out = getBuildArtifactsJson(fx.db.get(), {"a.ddbmanifestfake"});
        EXPECT_EQ(out[0]["build"]["state"], "complete");
        EXPECT_EQ(out[0]["build"]["artifacts"][0]["role"], "fake.out");
        EXPECT_EQ(resolveBuildFile(fx.db.get(), hash, "fake/out.txt").path, fx.build / hash / "fake" / "out.txt");
    }
    EXPECT_TRUE(getBuildArtifactsJson(fx.db.get(), {"a.ddbmanifestfake"})[0]["build"]["artifacts"].empty());
}

// ---- Build files ---------------------------------------------------------------------------------

TEST(BuildManifest, ResolveBuildFile) {
    ManifestFixture fx(TEST_NAME);
    const auto resolve = [&](const std::string& hash, const std::string& path) {
        return resolveBuildFile(fx.db.get(), hash, path);
    };
    EXPECT_EQ(resolve(H_COG, "cog/cog.tif").path, fx.build / H_COG / "cog" / "cog.tif");
    EXPECT_EQ(resolve(H_ROADS, "mvt/0/0/0.pbf").path, fx.build / H_ROADS / "mvt" / "0" / "0" / "0.pbf");
    EXPECT_EQ(resolve(H_ROADS, "mvt\\metadata.json").path, fx.build / H_ROADS / "mvt" / "metadata.json");
    EXPECT_EQ(resolve(H_COPC, "ept/ept.json").path, fx.build / H_COPC / "ept" / "ept.json")
        << "legacy artifacts are served";

    // The media type of the manifest when the file is a declared artifact: a file artifact, or
    // the index of a directory one; the other files of a directory (tiles) have none
    EXPECT_EQ(resolve(H_COG, "cog/cog.tif").mediaType, "image/tiff; application=geotiff; profile=cloud-optimized");
    EXPECT_EQ(resolve(H_ROADS, "mvt/metadata.json").mediaType, "application/json");
    EXPECT_EQ(resolve(H_ROADS, "mvt/0/0/0.pbf").mediaType, "");
    EXPECT_EQ(resolve(H_SPLAT, "gsplat/model.rad").mediaType, GsplatMediaType);
    EXPECT_EQ(resolve(H_SPLAT, "gsplat/bounds.json").mediaType, "application/json");
    writeFile(fx.build / H_SPLAT / "gsplat" / "export.spz", "x");
    EXPECT_EQ(resolve(H_SPLAT, "gsplat/export.spz").mediaType, GsplatMediaType)
        << "the .spz of an export is served like the other files of a build";

    // {"path", "mediaType", "version"}, the type left out when the file declares none; the version
    // is the artifact's, so a tile of a directory has the version of its index
    EXPECT_EQ(resolve(H_SPLAT, "gsplat/model.rad").toJson(),
              (json{{"path", io::toUtf8(fx.build / H_SPLAT / "gsplat" / "model.rad")},
                    {"mediaType", GsplatMediaType},
                    {"version", buildFileVersion(fx.build / H_SPLAT / "gsplat" / "model.rad")}}));
    EXPECT_EQ(resolve(H_ROADS, "mvt/0/0/0.pbf").toJson(),
              (json{{"path", io::toUtf8(fx.build / H_ROADS / "mvt" / "0" / "0" / "0.pbf")},
                    {"version", buildFileVersion(fx.build / H_ROADS / "mvt" / "metadata.json")}}));

    // Malformed: InvalidArgs (DDBERR_INVALIDARGS)
    for (const auto* path : {"../ortho.tif", "cog/../../x", "/etc/passwd", "C:\\x", "", "./", "cog/.ddb/x"})
        EXPECT_THROW(resolveBuildFile(fx.db.get(), H_COG, path), InvalidArgsException) << path;
    EXPECT_THROW(resolveBuildFile(fx.db.get(), "abc", "cog/cog.tif"), InvalidArgsException);

    // Not an artifact, or missing: NotFound (DDBERR_NOTFOUND)
    writeFile(fx.build / H_COG / "cog-temp-0123456789abcdef" / "cog.tif", "x");
    for (const auto* path : {"cog.building", "cog-temp-0123456789abcdef/cog.tif", "cog/other.tif", "cog", "mvt/x"})
        EXPECT_THROW(resolveBuildFile(fx.db.get(), H_COG, path), EntryNotFoundException) << path;
    EXPECT_THROW(resolveBuildFile(fx.db.get(), H_DSM, "cog/cog.tif"), EntryNotFoundException);
    EXPECT_THROW(resolveBuildFile(fx.db.get(), std::string(64, '0'), "cog/cog.tif"), EntryNotFoundException);
    EXPECT_THROW(resolveBuildFile(fx.db.get(), H_ROADS, "mvt"), EntryNotFoundException) << "a folder is no file";
}

// The version of an artifact identifies the bytes of the file a client opens: the build object
// and DDBResolveBuildFile give the same one, for every file of a directory too, and it changes
// when a build rewrites or replaces the file under the same hash
TEST(BuildManifest, ArtifactVersionsFollowTheOpenedFile) {
    ManifestFixture fx(TEST_NAME);
    const auto listed = [&](const std::string& path, size_t i) {
        return getBuildArtifactsJson(fx.db.get(), {path})[0]["build"]["artifacts"][i]["version"].get<std::string>();
    };
    const auto resolved = [&](const std::string& hash, const std::string& path) {
        return resolveBuildFile(fx.db.get(), hash, path).version;
    };

    const std::string rad = listed("splat.spz", 0);
    const std::string bounds = listed("splat.spz", 1);
    EXPECT_FALSE(rad.empty());
    EXPECT_EQ(rad.find_first_not_of("0123456789abcdef"), std::string::npos) << rad << ": lowercase hex";
    EXPECT_NE(rad, bounds) << "each artifact has its own version";
    EXPECT_EQ(resolved(H_SPLAT, "gsplat/model.rad"), rad);
    EXPECT_EQ(resolved(H_SPLAT, "gsplat/bounds.json"), bounds);

    const std::string mvt = listed("roads.shp", 1);
    EXPECT_EQ(resolved(H_ROADS, "mvt/metadata.json"), mvt);
    EXPECT_EQ(resolved(H_ROADS, "mvt/0/0/0.pbf"), mvt) << "a tile has the version of its directory";

    // A rebuild replaces the file (a new one renamed over the folder): same hash, new version
    const fs::path radFile = fx.build / H_SPLAT / "gsplat" / "model.rad";
    fs::remove(radFile);
    writeFile(radFile, "rebuilt");
    EXPECT_NE(listed("splat.spz", 0), rad);
    EXPECT_EQ(resolved(H_SPLAT, "gsplat/model.rad"), listed("splat.spz", 0));
    EXPECT_EQ(listed("splat.spz", 1), bounds) << "the other artifacts keep theirs";

    // A rewritten index gives the whole directory a new version
    writeFile(fx.build / H_ROADS / "mvt" / "metadata.json", R"({"rebuilt": true})");
    EXPECT_NE(listed("roads.shp", 1), mvt);
    EXPECT_EQ(resolved(H_ROADS, "mvt/0/0/0.pbf"), listed("roads.shp", 1));
}

#ifndef WIN32
// A link inside an artifact folder must not lead out of the build root
TEST(BuildManifest, ResolveBuildFileRejectsALinkOut) {
    ManifestFixture fx(TEST_NAME);
    const fs::path secret = writeFile(fx.root / "secret.txt", "secret");
    fs::create_symlink(secret, fx.build / H_ROADS / "mvt" / "leak.pbf");
    EXPECT_THROW(resolveBuildFile(fx.db.get(), H_ROADS, "mvt/leak.pbf"), EntryNotFoundException);
}
#endif

// ---- Copy ----------------------------------------------------------------------------------------

struct CopyFixture {
    ManifestFixture source;
    IndexFixture destination;
    fs::path destinationBuild;

    explicit CopyFixture(const std::string& name)
        : source(name), destination(name, "dst", false),
          destinationBuild(fs::absolute(destination.db->buildDirectory())) {}
};

TEST(BuildManifest, CopyBuildArtifacts) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    CopyFixture fx(TEST_NAME);

    // The destination's old copy of a folder is replaced, its other files are left alone
    writeFile(fx.destinationBuild / H_ROADS / "mvt" / "old.pbf", "old");
    writeFile(fx.destinationBuild / H_ROADS / "unrelated.txt", "keep");
    const json out = copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), H_ROADS);
    EXPECT_EQ(out["hash"], H_ROADS);
    EXPECT_EQ(out["pending"], false);
    ASSERT_EQ(out["artifacts"].size(), 2u);
    EXPECT_EQ(out["artifacts"][0]["role"], "vector.gpkg");
    EXPECT_EQ(out["artifacts"][1]["role"], "vector.mvt");
    EXPECT_TRUE(fs::exists(fx.destinationBuild / H_ROADS / "mvt" / "0" / "0" / "0.pbf"));
    EXPECT_FALSE(fs::exists(fx.destinationBuild / H_ROADS / "mvt" / "old.pbf"));
    EXPECT_TRUE(fs::exists(fx.destinationBuild / H_ROADS / "unrelated.txt"));
    for (const auto& e : fs::directory_iterator(fx.destinationBuild / H_ROADS)) {
        const auto name = e.path().filename().string();
        EXPECT_EQ(name.find(BuildLockSuffix), std::string::npos) << name << ": a lock was left";
        EXPECT_EQ(name.find(TempFolderInfix), std::string::npos) << name << ": a scratch folder was left";
    }

    // The pending marker travels with its timestamp and dependencies
    const json pending = copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), H_PENDING);
    EXPECT_EQ(pending["pending"], true);
    EXPECT_TRUE(pending["artifacts"].empty());
    const auto marker = readPendingMarker(fx.destinationBuild / pendingMarkerName(H_PENDING, "pending.shp"));
    ASSERT_TRUE(marker.has_value());
    EXPECT_EQ(marker->lastAttempt, 1700000000);
    EXPECT_EQ(marker->missingDependencies, (std::vector<std::string>{"sub/pending.shx", "sub/pending.dbf"}));

    // Legacy folders are copied too; nothing built copies nothing
    EXPECT_EQ(copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), H_EPT)["artifacts"][0]["role"],
              "pointcloud.ept");
    const json nothing = copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), H_DSM);
    EXPECT_TRUE(nothing["artifacts"].empty());
    EXPECT_EQ(nothing["pending"], false);
}

// A transfer indexes its files in the destination before it copies the builds: a copied marker
// that awaits a file the destination indexes already is released (by file name, in any folder,
// ignoring case, as the add releases), or it would wait for an add that came before it
TEST(BuildManifest, CopiedPendingMarkerIsReleasedWhenTheDestinationIndexesADependency) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    CopyFixture fx(TEST_NAME);
    insertEntry(fx.destination.db.get(), "moved/pending.shp", H_PENDING, EntryType::Vector);
    // Neither a missing name nor a file: a folder and another file name
    insertEntry(fx.destination.db.get(), "moved/pending.shx", "", EntryType::Directory);
    insertEntry(fx.destination.db.get(), "moved/other.dbf", std::string(64, 'c'), EntryType::Generic);

    // Nothing of that name: the copy keeps the marker as it is
    copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), H_PENDING);
    auto marker = readPendingMarker(fx.destinationBuild / pendingMarkerName(H_PENDING, "pending.shp"));
    ASSERT_TRUE(marker.has_value());
    EXPECT_TRUE(marker->awaitsFiles());
    EXPECT_EQ(marker->lastAttempt, 1700000000);

    // The transfer put the .dbf in another folder, under another case ("sub/pending.dbf" awaited)
    insertEntry(fx.destination.db.get(), "moved/Pending.DBF", std::string(64, 'b'), EntryType::Generic);
    copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), H_PENDING);
    marker = readPendingMarker(fx.destinationBuild / pendingMarkerName(H_PENDING, "pending.shp"));
    ASSERT_TRUE(marker.has_value());
    EXPECT_FALSE(marker->awaitsFiles());
    EXPECT_EQ(marker->lastAttempt, 0);
}

// A legacy artifact is served while the role it stands in for is missing, not while the type has
// no current artifact at all: a type with other current artifacts (an old model with its 3D
// Tiles) must still list its legacy output
constexpr auto LegacyFakeType = static_cast<EntryType>(28);

class LegacyFakeHandler : public EntryHandler {
  public:
    LegacyFakeHandler() : EntryHandler(LegacyFakeType, "LegacyFake") {}
    std::vector<std::string> extensions() const override { return {"ddblegacyfake"}; }
    std::string subfolder() const override { return "alpha"; }
    std::vector<BuildArtifact> artifacts() const override {
        return {BuildArtifact::file("fake.alpha", "alpha/a.txt", "text/plain"),
                BuildArtifact::file("fake.beta", "beta/b.txt", "text/plain"),
                BuildArtifact::file("fake.old", "old/o.txt", "text/plain").legacyFor("fake.alpha")};
    }
};

TEST(BuildManifest, LegacyArtifactIsServedWhileItsRoleIsMissing) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    CopyFixture fx(TEST_NAME);
    ScopedEntryHandler registration(std::make_unique<LegacyFakeHandler>());

    const auto listed = [&](const std::string& hash, std::initializer_list<const char*> files) {
        const fs::path root = fx.source.db->buildDirectory() / hash;
        fs::remove_all(root);
        for (const char* file : files)
            writeFile(root / file, "x");
        const auto names = filesystemBuildProbe().list(root);
        std::vector<std::string> found;
        if (names)
            for (const auto& a : existingArtifacts(*findEntryHandler(LegacyFakeType), root, *names, filesystemBuildProbe()))
                found.push_back(a.role);
        return found;
    };
    using Roles = std::vector<std::string>;
    const std::string hash(64, '0');

    // The role is missing and another current artifact exists: the legacy one is listed, in
    // manifest order (the old rule left it out)
    EXPECT_EQ(listed(hash, {"beta/b.txt", "old/o.txt"}), (Roles{"fake.beta", "fake.old"}));
    EXPECT_EQ(listed(hash, {"old/o.txt"}), (Roles{"fake.old"}));
    // The role exists: the legacy artifact is not listed, whatever else exists
    EXPECT_EQ(listed(hash, {"alpha/a.txt", "beta/b.txt", "old/o.txt"}), (Roles{"fake.alpha", "fake.beta"}));
    EXPECT_EQ(listed(hash, {"alpha/a.txt", "old/o.txt"}), (Roles{"fake.alpha"}));
    // Nothing to serve
    EXPECT_EQ(listed(hash, {"beta/b.txt"}), (Roles{"fake.beta"}));
    EXPECT_EQ(listed(hash, {"alpha/unrelated.txt"}), Roles{});

    // The legacy folder follows the entry in a copy
    insertEntry(fx.source.db.get(), "a.ddblegacyfake", hash, LegacyFakeType);
    listed(hash, {"beta/b.txt", "old/o.txt"});
    const json copied = copyBuildArtifacts(fx.source.db.get(), fx.destination.db.get(), hash);
    ASSERT_EQ(copied["artifacts"].size(), 2u);
    EXPECT_EQ(copied["artifacts"][1]["role"], "fake.old");
    EXPECT_EQ(copied["artifacts"][1]["fallbackFor"], "fake.alpha");
    EXPECT_TRUE(fs::exists(fx.destinationBuild / hash / "old" / "o.txt"));
}

// What a build leaves of the legacy output: it goes once the role it stood in for exists
TEST(BuildManifest, SupersededLegacyOutputIsRemovedOnceItsRoleExists) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    CopyFixture fx(TEST_NAME);
    ScopedEntryHandler registration(std::make_unique<LegacyFakeHandler>());
    const EntryHandler& handler = *findEntryHandler(LegacyFakeType);
    const fs::path root = fx.source.db->buildDirectory() / std::string(64, '0');
    fs::remove_all(root);

    // The role is still missing (a failed build): the legacy output stays, and is still served
    writeFile(root / "beta" / "b.txt", "x");
    writeFile(root / "old" / "o.txt", "x");
    removeSupersededArtifacts(handler, root, filesystemBuildProbe());
    EXPECT_TRUE(fs::exists(root / "old" / "o.txt"));

    // The role exists: the legacy folder goes, the current ones stay
    writeFile(root / "alpha" / "a.txt", "x");
    removeSupersededArtifacts(handler, root, filesystemBuildProbe());
    EXPECT_FALSE(fs::exists(root / "old"));
    EXPECT_TRUE(fs::exists(root / "alpha" / "a.txt"));
    EXPECT_TRUE(fs::exists(root / "beta" / "b.txt"));

    // Nothing to remove, and no build root, are not errors
    EXPECT_NO_THROW(removeSupersededArtifacts(handler, root, filesystemBuildProbe()));
    EXPECT_NO_THROW(removeSupersededArtifacts(handler, root / "missing", filesystemBuildProbe()));
}

// A legacy output that lives in the folder of a current one (a splat's model.spz beside its
// model.rad) goes alone: removing its folder would take the output that replaced it
constexpr auto SharedFolderFakeType = static_cast<EntryType>(32);

class SharedFolderFakeHandler : public EntryHandler {
  public:
    SharedFolderFakeHandler() : EntryHandler(SharedFolderFakeType, "SharedFolderFake") {}
    std::vector<std::string> extensions() const override { return {"ddbsharedfake"}; }
    std::string subfolder() const override { return "shared"; }
    std::vector<BuildArtifact> artifacts() const override {
        return {BuildArtifact::file("fake.new", "shared/new.txt", "text/plain"),
                BuildArtifact::file("fake.old", "shared/old.txt", "text/plain").legacyFor("fake.new"),
                BuildArtifact::directory("fake.olddir", "shared/olddir", "text/plain", "index.txt")
                    .legacyFor("fake.new")};
    }
};

TEST(BuildManifest, SupersededLegacyOutputInTheFolderOfACurrentOneLeavesTheCurrentOne) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    CopyFixture fx(TEST_NAME);
    ScopedEntryHandler registration(std::make_unique<SharedFolderFakeHandler>());
    const EntryHandler& handler = *findEntryHandler(SharedFolderFakeType);
    const fs::path root = fx.source.db->buildDirectory() / std::string(64, '0');
    fs::remove_all(root);

    writeFile(root / "shared" / "old.txt", "x");
    writeFile(root / "shared" / "olddir" / "index.txt", "x");
    writeFile(root / "shared" / "unrelated.txt", "x");

    // The role they stand in for is missing: both stay
    removeSupersededArtifacts(handler, root, filesystemBuildProbe());
    EXPECT_TRUE(fs::exists(root / "shared" / "old.txt"));
    EXPECT_TRUE(fs::exists(root / "shared" / "olddir" / "index.txt"));

    // It exists: the legacy file and the legacy directory go, what else is in the folder stays
    writeFile(root / "shared" / "new.txt", "x");
    removeSupersededArtifacts(handler, root, filesystemBuildProbe());
    EXPECT_FALSE(fs::exists(root / "shared" / "old.txt"));
    EXPECT_FALSE(fs::exists(root / "shared" / "olddir"));
    EXPECT_TRUE(fs::exists(root / "shared" / "new.txt"));
    EXPECT_TRUE(fs::exists(root / "shared" / "unrelated.txt"));

    // Again, with nothing left of them
    EXPECT_NO_THROW(removeSupersededArtifacts(handler, root, filesystemBuildProbe()));
    EXPECT_TRUE(fs::exists(root / "shared" / "new.txt"));
}

// A splat built before the RAD layout is listed with its model.spz, flagged legacy; once the
// model.rad is there, the model.spz is not listed any more
TEST(BuildManifest, AnOldSplatBuildIsListedAsLegacyUntilItsRadExists) {
    TestArea ta(TEST_NAME, true);
    const fs::path root = ta.getFolder("hash");
    const EntryHandler& handler = entryHandler(EntryType::GaussianSplat);
    const auto listed = [&] {
        const auto names = filesystemBuildProbe().list(root);
        return existingArtifacts(handler, root, *names, filesystemBuildProbe());
    };

    writeFile(root / "gsplat" / "model.spz", "x");
    auto found = listed();
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].role, "gsplat.spz");
    EXPECT_TRUE(found[0].legacy);
    EXPECT_EQ(found[0].fallbackFor, "gsplat.lod");

    writeFile(root / "gsplat" / "model.rad", "x");
    found = listed();
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].role, "gsplat.lod");
}

// The .spz of an export for other tools is listed while it exists, next to model.rad and model.spz of
// an old build, and the cleanup of superseded outputs removes the old model.spz but not the export
TEST(BuildManifest, AnExportedSplatIsListedWhileItExistsAndCleanupLeavesIt) {
    TestArea ta(TEST_NAME, true);
    const fs::path root = ta.getFolder("hash");
    const EntryHandler& handler = entryHandler(EntryType::GaussianSplat);
    const auto listed = [&] {
        std::vector<std::string> found;
        const auto names = filesystemBuildProbe().list(root);
        for (const auto& a : existingArtifacts(handler, root, *names, filesystemBuildProbe()))
            found.push_back(a.role);
        return found;
    };
    using Roles = std::vector<std::string>;

    writeFile(root / "gsplat" / "model.rad", "x");
    EXPECT_EQ(listed(), (Roles{"gsplat.lod"}));
    writeFile(root / "gsplat" / "export.spz", "x");
    EXPECT_EQ(listed(), (Roles{"gsplat.lod", "gsplat.export"}));

    // An old model.spz next to model.rad is removed alone: the export and the model stay
    writeFile(root / "gsplat" / "model.spz", "x");
    removeSupersededArtifacts(handler, root, filesystemBuildProbe());
    EXPECT_FALSE(fs::exists(root / "gsplat" / "model.spz"));
    EXPECT_TRUE(fs::exists(root / "gsplat" / "export.spz"));
    EXPECT_TRUE(fs::exists(root / "gsplat" / "model.rad"));
    EXPECT_EQ(listed(), (Roles{"gsplat.lod", "gsplat.export"}));

    // An export is no model: without model.rad the build is not complete, and the export does not
    // stand in for it
    fs::remove(root / "gsplat" / "model.rad");
    EXPECT_FALSE(handler.isComplete(Entry(), root));
    EXPECT_EQ(listed(), (Roles{"gsplat.export"}));
}

// The legacy Nexus file of a model is served while bm3d/ is missing, with the 3D Tiles it also
// has, and never next to model.bm3d
TEST(BuildManifest, LegacyNexusFileIsServedOnlyWhileBm3dIsMissing) {
    ManifestFixture fx(TEST_NAME);
    const auto modelRoles = [&] { return roles(fx.readAll()["model.obj"]); };
    using Roles = std::vector<std::string>;

    EXPECT_EQ(modelRoles(), (Roles{"model.nexus", "model.3dtiles"}));

    writeFile(fx.build / H_MODEL / "bm3d" / "model.bm3d", "x");
    EXPECT_EQ(modelRoles(), (Roles{"model.bm3d", "model.3dtiles"}));
    EXPECT_EQ(fx.readAll()["model.obj"].artifacts[0].mediaType, "application/vnd.dronedb.bm3d");
    EXPECT_EQ(fx.readAll()["model.obj"].state, BuildState::Complete);

    // The legacy folder is still on disk (a build removes it) but is not listed
    EXPECT_TRUE(fs::exists(fx.build / H_MODEL / "nxs" / "model.nxz"));

    fs::remove_all(fx.build / H_MODEL / "bm3d");
    EXPECT_EQ(modelRoles(), (Roles{"model.nexus", "model.3dtiles"}));
}

TEST(BuildManifest, CopyBuildArtifactsRefusals) {
    EnvVarGuard noDiskFloor("DDB_MIN_FREE_DISK_MB", "0");
    CopyFixture fx(TEST_NAME);
    Database* src = fx.source.db.get();
    Database* dst = fx.destination.db.get();

    EXPECT_THROW(copyBuildArtifacts(src, dst, "nothex"), InvalidArgsException);
    EXPECT_THROW(copyBuildArtifacts(src, src, H_COG), InvalidArgsException);
    EXPECT_THROW(copyBuildArtifacts(src, dst, std::string(64, '0')), EntryNotFoundException);
    EXPECT_THROW(copyBuildArtifacts(src, dst, std::string(64, '1')), EntryNotFoundException)
        << "photo.jpg is not buildable";

    {
        // A build of the hash runs in the source: its output may be half published
        BuildLock running((fx.source.build / H_COG / "cog").string());
        EXPECT_THROW(copyBuildArtifacts(src, dst, H_COG), BuildInProgressException);
    }
    {
        // A build runs in the destination: nothing is replaced under it
        fs::create_directories(fx.destinationBuild / H_COG);
        BuildLock running((fx.destinationBuild / H_COG / "cog").string());
        EXPECT_THROW(copyBuildArtifacts(src, dst, H_COG), BuildInProgressException);
        EXPECT_FALSE(fs::exists(fx.destinationBuild / H_COG / "cog"));
    }
    {
        // A full disk is retryable
        EnvVarGuard floor("DDB_MIN_FREE_DISK_MB", "999999999999");
        try {
            copyBuildArtifacts(src, dst, H_COG);
            FAIL() << "expected RetryableBuildException";
        } catch (const RetryableBuildException& e) {
            EXPECT_EQ(e.reason(), RetryableBuildReason::LowDiskSpace);
        }
    }
    EXPECT_NO_THROW(copyBuildArtifacts(src, dst, H_COG));
    EXPECT_TRUE(fs::exists(fx.destinationBuild / H_COG / "cog" / "cog.tif"));
}

}  // namespace

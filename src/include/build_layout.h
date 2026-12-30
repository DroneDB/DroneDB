/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef BUILD_LAYOUT_H
#define BUILD_LAYOUT_H

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include "fs.h"
#include "json_fwd.h"
#include "mio.h"

/**
 * On-disk layout of the build artifacts: every folder, file and marker
 * name of a build, defined once. Code that reads or writes a build uses these names and never
 * spells one out. Registry, the Hub and existing datasets depend on these exact bytes, so a
 * value here never changes without a migration (tests/unit/build_layout_test.cpp pins them).
 *
 * Layout under the build root (<dataset>/.ddb/DDB_BUILD_PATH, see database.h). <key> is the
 * build key of an entry (buildKey(), D-020): the content hash, followed by "-" and the digest of
 * the georeference for a type whose build depends on it (a model, a splat). <pathId> is the digest
 * of the entry's path (entryPathId()): the marker of a deferred build is the entry's, not the content's.
 *
 *     <key>.<pathId>.pending                deferred build marker (PendingMarkerExtension)
 *     <key>.<pathId>.pending.tmp-<rand16>   marker being replaced (PendingMarkerTempTag)
 *     <hash>.pending                        marker of a build deferred before the build key: read and
 *                                           moved to the markers above by the rescan (legacy)
 *     <key>/<subfolder>/...                 artifacts of one build (the *BuildSubfolder names)
 *     <key>/<subfolder>.building            build lock of that output folder (BuildLockSuffix)
 *     <key>/<subfolder>-temp-<rand>         scratch folder of a build (TempFolderInfix)
 *     <key>/3dtiles-old                     previous tileset during a swap (BackupFolderSuffix)
 *     <key>/3dtiles-temp-trash-<rand>       3D Tiles leftovers moved aside by a cleanup
 *
 * The role-tagged artifact manifest is composed from these names.
 */
namespace ddb {

// ---- Markers and scratch names -------------------------------------------------------------

// "<key>.<pathId>.pending": a build deferred until its missing dependencies are uploaded.
constexpr const char* PendingMarkerExtension = ".pending";
// "<marker>.tmp-<rand16>": the sibling written before the atomic replace of a marker.
constexpr const char* PendingMarkerTempTag = ".tmp-";
// "<output folder>.building": the BuildLock file of an output folder.
constexpr const char* BuildLockSuffix = ".building";
// "<output folder>-temp-<rand>": the scratch folder a build renames onto its output.
constexpr const char* TempFolderInfix = "-temp-";
// "<output folder>-old": the previous output kept during a two-step swap (3D Tiles).
constexpr const char* BackupFolderSuffix = "-old";
// "<hash>/3dtiles-temp-trash-<rand16>": 3D Tiles leftovers moved aside by a cleanup.
constexpr const char* TrashFolderTag = "trash-";
// "<hash>/.vec-stage-<rand>" and "<hash>/.vec-backup-<rand16>": vector publish scratch.
constexpr const char* VectorStagingPrefix = ".vec-stage-";
constexpr const char* VectorBackupPrefix = ".vec-backup-";

// The private folders that align, mask, merge, the COG and COPC builds, the clip of a point cloud, bm3d and the change of the
// coordinate system of a raster make beside their output (raster::makePrivateFolder, "<prefix><StagingSuffixLength random letters and
// digits>"): the output folder can be a dataset folder, and a crash leaves them there. The one
// list of those prefixes: the creators use these names and the walk of a dataset skips what
// they generate (isStagingFolderName).
constexpr const char* AlignStagingPrefix = ".align-stage-";
constexpr const char* MaskStagingPrefix = ".mask-stage-";
constexpr const char* MergeStagingPrefix = ".merge-stage-";
constexpr const char* Bm3dStagingPrefix = ".bm3d-stage-";
constexpr const char* CogStagingPrefix = ".cog-stage-";
constexpr const char* CopcStagingPrefix = ".copc-stage-";
constexpr const char* ClipStagingPrefix = ".clip-stage-";
// The change of the CRS of a raster file: one folder for each file, named by its name
// (raster::makeNamedPrivateFolder), so that a run that finds the one of a stopped run removes it
constexpr const char* CrsStagingPrefix = ".crs-stage-";
// Characters of the random suffix of a private folder (io::ScopedTempDir::create)
constexpr size_t StagingSuffixLength = 16;

// ---- Output subfolders (one per artifact family) -------------------------------------------

constexpr const char* CogBuildSubfolder = "cog";
constexpr const char* CopcBuildSubfolder = "copc";
// Primary output of a Model build. Its ".building" lock is held for the whole Model build.
constexpr const char* Bm3dBuildSubfolder = "bm3d";
constexpr const char* VectorBuildSubfolder = "vec";
constexpr const char* MvtBuildSubfolder = "mvt";
constexpr const char* GsplatBuildSubfolder = "gsplat";
// The flight track of a video with flight data.
constexpr const char* VideoBuildSubfolder = "video";
// OGC 3D Tiles: the output of a .3tz entry, and the additive output of a Model build.
constexpr const char* Tiles3DBuildSubfolder = "3dtiles";

// ---- Artifact files ------------------------------------------------------------------------

constexpr const char* CogFileName = "cog.tif";
constexpr const char* CopcFileName = "cloud.copc.laz";
// Beside an artifact: what its build did, so that a build of older rules is told apart
constexpr const char* BuildRecordFileName = "build.json";
// Beside the COPC: the coordinate systems of its build (CopcBuildRecord, pointcloud.h)
constexpr const char* CopcBuildRecordFileName = BuildRecordFileName;
// Beside the COG: the rules of its build (CogBuildRecord, cog_build_policy.h)
constexpr const char* CogBuildRecordFileName = BuildRecordFileName;
constexpr const char* Bm3dFileName = "model.bm3d";
// The flight track of a video (GeoJSON)
constexpr const char* VideoTrackFileName = "track.geojson";
// Vector: the GeoPackage copy, the MVT pyramid descriptor, and the drawing-coordinate
// metadata of a CAD vector without CRS (written instead of an MVT pyramid).
constexpr const char* VectorGpkgFileName = "source.gpkg";
constexpr const char* MvtMetadataFileName = "metadata.json";
constexpr const char* VectorLocalFileName = "local.json";
// The DXF that the build of a DWG converted it to (a DXF is its own drawing and has none)
constexpr const char* VectorDxfFileName = "drawing.dxf";
// Root descriptor of an OGC 3D Tiles tileset (also the root entry of a .3tz archive).
constexpr const char* TilesetFileName = "tileset.json";

// Gaussian Splat. Mirrors the COPC/COG/BM3D conventions.
// The .spz that builds before the RAD layout wrote: read when present (it is the legacy artifact
// of the entry), never written by a build any more.
constexpr const char* GsplatFileName = "model.spz";
// Level-of-detail delivery artifact (Spark "RAD" container). Produced by the vendored
// build-lod tool; streamed progressively by the viewer via HTTP range requests (paged: true).
// This is the sole delivery artifact of a build.
constexpr const char* GsplatRadFileName = "model.rad";
// The media type of the files of a Gaussian splat (.rad, .spz, .splat, .ksplat, .sog): none of
// the formats has a registered one. The build manifest and STAC both name it from here, so a client
// reads one type for the same file wherever it asks.
constexpr const char* GsplatMediaType = "application/octet-stream";
// Tiny sidecar with the splat's local-space axis-aligned bounding box, written at build
// time. The viewer uses it to frame the camera deterministically. This is essential for the
// paged .rad path: a streamed mesh has no resident splats (hence no computable bounds) when
// it first initializes, so client-side auto-framing cannot work without this hint.
constexpr const char* GsplatBoundsFileName = "bounds.json";
// The .spz that an export for other tools makes on demand (exportSplatSpz): not a build output, so
// no build writes it, no completeness check reads it, and the next build of the entry (which
// publishes gsplat/ whole) removes it.
constexpr const char* GsplatExportFileName = "export.spz";
// Its role in the build manifest
constexpr const char* GsplatExportRole = "gsplat.export";
// Thumbnails are generated on demand from the .rad (or a legacy .spz) at request time - no
// build-time thumbnail artifact is produced. The name is what tests check a build does not write.
constexpr const char* GsplatThumbFileName = "thumbnail.webp";

// Legacy Entwine Point Tiles (EPT), the point cloud output before COPC. Never written any
// more; builds remove leftovers, and a point cloud inside an "ept-data" folder is not built.
constexpr const char* LegacyEptBuildSubfolder = "ept";
constexpr const char* LegacyEptFileName = "ept.json";
constexpr const char* LegacyEptDataFolder = "ept-data";
constexpr const char* LegacyEptHierarchyFolder = "ept-hierarchy";

// Legacy Nexus, the 3D model output before bm3d (a program of the same family; the format
// and the viewer changed). Never written any more; a build that publishes bm3d/ removes it.
constexpr const char* LegacyNexusBuildSubfolder = "nxs";
constexpr const char* LegacyNexusFileName = "model.nxz";

// ---- Composed names ------------------------------------------------------------------------

// "<outputPath>.building"
inline std::string buildLockPath(const std::string& outputPath) {
    return outputPath + BuildLockSuffix;
}

// ".pending.tmp-": the infix of a marker being replaced, after the stem of the marker
inline std::string pendingMarkerTempInfix() {
    return std::string(PendingMarkerExtension) + PendingMarkerTempTag;
}

// "<dir>-old", next to <dir>
inline fs::path backupFolderPath(const fs::path& dir) {
    return dir.parent_path() / io::concat(dir.filename(), BackupFolderSuffix);
}

// "3dtiles-old"
inline std::string tiles3DBackupFolderName() {
    return std::string(Tiles3DBuildSubfolder) + BackupFolderSuffix;
}

// "3dtiles-temp-trash-": the prefix of the 3D Tiles leftovers moved aside by a cleanup
inline std::string tiles3DTrashPrefix() {
    return std::string(Tiles3DBuildSubfolder) + TempFolderInfix + TrashFolderTag;
}

// The prefixes of the staging folders that ddb makes in the folder of an output
inline std::array<const char*, 8> stagingPrefixes() {
    return {AlignStagingPrefix, MaskStagingPrefix, MergeStagingPrefix, Bm3dStagingPrefix,
            CogStagingPrefix,   CopcStagingPrefix, ClipStagingPrefix,  CrsStagingPrefix};
}

// True for the name of a staging folder ddb generated: one of stagingPrefixes() followed by
// exactly StagingSuffixLength letters and digits. A folder of the user that only starts with
// one of them (".merge-notes", ".merge-stage-old") is not one.
inline bool isStagingFolderName(std::string_view name) {
    for (const char* prefix : stagingPrefixes()) {
        const std::string_view p = prefix;
        if (name.size() != p.size() + StagingSuffixLength || name.substr(0, p.size()) != p)
            continue;
        const std::string_view suffix = name.substr(p.size());
        bool generated = true;
        for (const char c : suffix) {
            const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (!alnum) {
                generated = false;
                break;
            }
        }
        if (generated)
            return true;
    }
    return false;
}

// Build artifact names are content hashes (SHA-256 hex, 64 characters). Callers check a
// candidate name before acting on it, so unrelated files in a user-specified output path are
// never touched.
inline bool isHashLike(std::string_view s) {
    if (s.size() != 64)
        return false;
    for (const char c : s) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        const bool upper = c >= 'A' && c <= 'F';
        if (!digit && !lower && !upper)
            return false;
    }
    return true;
}


// ---- Build key (D-020) ---------------------------------------------------------------------

// Characters of the digest of a georeference in a build key
constexpr size_t GeorefDigestLength = 16;
// Characters of the digest of an entry path in the name of a pending marker
constexpr size_t PathIdLength = 16;
// Between the hash and the digest of the georeference in a build key
constexpr char BuildKeySeparator = '-';
// The length of a content hash
constexpr size_t HashLength = 64;

/**
 * The key of a build folder: the one function that names it (FR-XC-28, D-020). Builds, pending
 * markers, completeness, artifact URLs, cleanup, the manifest and the Registry readers all take the
 * key from it, so they agree on where an entry's build lives.
 *
 * The key is `<hash>` for a type whose build depends on nothing but the content of the file, and
 * `<hash>-<georef digest>` for a type whose build also depends on the georeference found next to the
 * file (EntryHandler::buildDependsOnGeoref: a model, a splat), when the entry has one: the same
 * file in two folders then builds once for each georeference. The digest is the first
 * GeorefDigestLength hex characters of the SHA-256 of the `georef` property of the entry, in its
 * canonical JSON text. An entry without a georeference (null, empty or not an object) has the
 * plain hash as its key, so the folders already on disk keep their names.
 */
std::string buildKey(const std::string& hash, const json* georef = nullptr);

// A build key: a content hash, alone or followed by BuildKeySeparator and a digest of GeorefDigestLength
// hexadecimal characters (the names a resolve or a copy of a build is asked for)
inline bool isBuildKey(std::string_view s) {
    if (s.size() == HashLength)
        return isHashLike(s);
    if (s.size() != HashLength + 1 + GeorefDigestLength || s[HashLength] != BuildKeySeparator)
        return false;
    if (!isHashLike(s.substr(0, HashLength)))
        return false;
    for (const char c : s.substr(HashLength + 1)) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex)
            return false;
    }
    return true;
}

// The content hash of a build key (its first HashLength characters)
inline std::string_view buildKeyHash(std::string_view key) {
    return key.substr(0, HashLength);
}

// The digest of an entry path (dataset-relative, '/'-separated, UTF-8) in the name of its pending marker
std::string entryPathId(const std::string& entryPath);

// "<key>.<pathId>.pending": the file name of the pending marker of the entry at entryPath whose build
// has this key. The markers of two entries with the same content are two files.
std::string pendingMarkerName(const std::string& key, const std::string& entryPath);

// "<build root>/<key>.<pathId>.pending"
inline fs::path pendingMarkerPath(const fs::path& buildRoot, const std::string& key, const std::string& entryPath) {
    return buildRoot / io::fromUtf8(pendingMarkerName(key, entryPath));
}

// "<build root>/<hash>.pending": the marker of a build deferred before the build key, which holds for
// every entry of that content
inline fs::path legacyPendingMarkerPath(const fs::path& buildRoot, const std::string& hash) {
    return buildRoot / io::fromUtf8(hash + PendingMarkerExtension);
}

// What the name of a pending marker file says
struct PendingMarkerName {
    // The build key ("<hash>" alone for a legacy marker, which names no entry)
    std::string key;
    // The digest of the entry path; empty for a legacy marker "<hash>.pending"
    std::string pathId;
    bool legacy() const { return pathId.empty(); }
};

// The parts of a marker file name ("<key>.<pathId>.pending" or the legacy "<hash>.pending"); nothing for
// any other name, so unrelated files of a user-specified output path are never touched
std::optional<PendingMarkerName> parsePendingMarkerName(std::string_view fileName);

}  // namespace ddb

#endif  // BUILD_LAYOUT_H

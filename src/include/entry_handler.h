/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef ENTRY_HANDLER_H
#define ENTRY_HANDLER_H

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "build_budget.h"
#include "entry_types.h"
#include "exceptions.h"
#include "fs.h"
#include "json_fwd.h"

/**
 * Entry-type handler registry: everything libddb knows about one entry
 * type lives in one EntryHandler (src/library/entry_handler_<type>.cpp), registered once by
 * its EntryType. Detection, metadata parsing, build dispatch, completeness, sidecars,
 * thumbnails, tiling and the artifact manifest all ask the registry, so a new type is one new
 * handler file plus one registration (registerBuiltinEntryHandlers, entry_handler_registry.cpp)
 * and no other code changes.
 *
 * The artifact list of a handler (artifacts()) is the role-tagged build manifest: the roles
 * are a stable vocabulary that says what an artifact is for, the paths are composed from the
 * names in build_layout.h.
 */
namespace ddb {

class Database;
class Tiler;
struct Entry;
struct BuildWarning;
struct FingerprintContext;

// ---- Artifact manifest -------------------------------------------------------------

enum class ArtifactKind { File, Directory };

// The coordinate system of an artifact a client places on the map itself (a COPC): its name, its
// EPSG code when it has one, and whether the build transformed the data of the entry to it
struct ArtifactCrs {
    std::string name;
    std::optional<int> epsg;
    bool transformed = false;
};

// The artifacts of a type are listed in the order of artifacts(), its primary output first:
// the file thumbnails and tiles are made from.
struct BuildArtifact {
    // What the artifact is for, never where it is: "raster.cog", "vector.mvt", ...
    std::string role;
    // Relative to the entry's build root "<build root>/<key>/", '/'-separated
    std::string path;
    ArtifactKind kind = ArtifactKind::File;
    // Of the file a client opens: the file itself, or the index of a Directory. Hosts send it
    // as the Content-Type of the artifact (tests/contract pins the values)
    std::string mediaType;
    // File name offered for a download of the artifact; empty when it is not downloadable. A
    // Directory is downloaded as a ZIP archive of what is in it, under this name
    std::string downloadName;
    // Directory artifacts: the descriptor file inside it ("metadata.json", "tileset.json")
    std::string index;
    // Leftover of an older layout: read when present, never written
    bool legacy = false;
    // Legacy artifacts only (required for them): the role this one stands in for. It is served
    // only while an artifact of that role does not exist, so an entry never lists both
    std::string fallbackFor;
    // Of an artifact that exists (existingArtifacts()): identifies the bytes of the file a client
    // opens (openedPath()) as they are now, so it changes whenever a build rewrites it, also under
    // the same entry hash. Opaque; empty in the manifest of a type
    std::string version;
    // Of an artifact that exists, when its handler describes it (EntryHandler::describeArtifacts):
    // the CRS of the file. Nothing in the manifest of a type.
    std::optional<ArtifactCrs> crs;
    // Of an artifact that exists, when its handler describes it (the COG of a GeoRaster): whether the exact
    // statistics of the raster are kept next to it (a sidecar of the build, or one DDBBuildRasterStatistics
    // wrote). Nothing in the manifest of a type.
    std::optional<bool> statistics;
    // The same, of the uploaded file the COG was built from (sourceStatsSidecarOf: written by the build, or
    // by DDBBuildRasterStatistics). Nothing in the manifest of a type.
    std::optional<bool> sourceStatistics;

    // Not an aggregate on purpose: an artifact is made by file(), directory() and legacyFor(), so a
    // member added later has its default in one place instead of in every list of artifacts, and a
    // legacy artifact cannot be made without the role it stands in for
    BuildArtifact() = default;

    static BuildArtifact file(std::string role, std::string path, std::string mediaType,
                              std::string downloadName = "") {
        BuildArtifact a;
        a.role = std::move(role);
        a.path = std::move(path);
        a.mediaType = std::move(mediaType);
        a.downloadName = std::move(downloadName);
        return a;
    }

    static BuildArtifact directory(std::string role, std::string path, std::string mediaType,
                                   std::string index, std::string downloadName = "") {
        BuildArtifact a = file(std::move(role), std::move(path), std::move(mediaType),
                               std::move(downloadName));
        a.kind = ArtifactKind::Directory;
        a.index = std::move(index);
        return a;
    }

    // The top-level folder of the artifact in the build root: the first component of path
    std::string folder() const { return path.substr(0, path.find('/')); }

    // The file a client opens, relative to the build root: the file, or the index of a directory
    std::string openedPath() const { return index.empty() ? path : path + "/" + index; }

    // This artifact as a leftover of an older layout that stands in for the role fallbackRole
    BuildArtifact legacyFor(std::string fallbackRole) const {
        BuildArtifact a = *this;
        a.legacy = true;
        a.fallbackFor = std::move(fallbackRole);
        return a;
    }
};

// "<folder>/<file>": the path of an artifact file, from the names in build_layout.h
inline std::string artifactPath(const std::string& folder, const std::string& file) {
    return folder + "/" + file;
}

// ---- Thumbnails and tiles ------------------------------------------------------------------

enum class ThumbnailSource {
    None,           // the type has no thumbnail
    File,           // rendered from the entry's own file (images, rasters)
    BuildArtifact   // rendered from one of its build artifacts by the handler's ThumbnailGenerator
};

// Renders the thumbnail of the files it accepts (e.g. the COPC artifact of a point cloud).
class ThumbnailGenerator {
  public:
    virtual ~ThumbnailGenerator() = default;
    virtual bool accepts(const fs::path& input) const = 0;
    // Writes a WEBP thumbnail to outImagePath, or into *outBuffer when outImagePath is empty
    virtual void generate(const fs::path& input, int thumbSize, const fs::path& outImagePath,
                          uint8_t** outBuffer, int* outBufferSize) const = 0;
};

// Creates the tiler of the files it accepts (e.g. the COPC artifact of a point cloud). Files no
// factory accepts are tiled by GDAL (TilerHelper).
class TilerFactory {
  public:
    virtual ~TilerFactory() = default;
    virtual bool accepts(const fs::path& tileablePath) const = 0;
    virtual std::unique_ptr<Tiler> create(const fs::path& input, const fs::path& outputFolder,
                                          int tileSize, bool tms) const = 0;
};

// ---- Sidecars and builds -------------------------------------------------------------------

// Files that belong to a main file of this type: same folder and stem, one of sidecarExtensions.
// Their build is the (forced) build of the main file; the main file's extension matches in any
// letter case (.shp, .SHP, .Shp). The one table of these files: the build finds the main file of a
// sidecar (findSidecarMains) and the sidecars a build cannot do without (requiredSidecarsOf) in it,
// and an add, a change or a removal of a sidecar parses its main files again (index_internal.h
// refreshSidecarDependants).
struct SidecarRule {
    std::vector<std::string> mainExtensions;      // lowercase, without the dot, in lookup order
    std::vector<std::string> sidecarExtensions;   // lowercase, without the dot
    std::vector<std::string> requiredExtensions{};  // those of sidecarExtensions a build needs: it waits for them
};

// One build attempt of an entry, prepared by the dispatcher (build_dispatch.cpp): the build
// lock of outputFolder is held, tempFolder exists and baseOutputPath exists.
struct BuildContext {
    Database* db = nullptr;
    // The entry whose artifacts are built (the main file when a sidecar triggered the build)
    const Entry& entry;
    // Absolute path of the entry's file
    fs::path inputPath;
    fs::path datasetRoot;
    // "<build root>/<key>" (EntryHandler::buildKey)
    fs::path baseOutputPath;
    // baseOutputPath / subfolder()
    fs::path outputFolder;
    // Scratch folder; renamed onto outputFolder after build() when usesTempFolder()
    fs::path tempFolder;
    bool force = false;
    // What the caller asked of this build (the thread cap): the handler passes it on to the
    // builders that use threads
    BuildOptions options{};
    // Where the build reports the warnings about the output it made (warn()); the entry records
    // them once the output is published. Null when nothing records them.
    std::vector<BuildWarning>* warnings = nullptr;

    // Reports a warning about the output (the one that matters most first)
    void warn(const std::string& code, const std::string& message) const;
};

// ---- Completeness helpers ------------------------------------------------------------------

// The file exists, is a regular file and is not empty.
bool fileExistsAndNonEmpty(const fs::path& p);
// The directory exists and holds at least one non-empty regular file (recursively): an empty
// folder left by an aborted build is not an output.
bool directoryHasNonEmptyContent(const fs::path& dir);

// ---- The handler ---------------------------------------------------------------------------

// Every capability defaults to "none": a type without a build, a parser or a thumbnail
// overrides nothing but its name.
class EntryHandler {
  public:
    EntryHandler(EntryType type, std::string name) : type_(type), name_(std::move(name)) {}
    virtual ~EntryHandler() = default;
    EntryHandler(const EntryHandler&) = delete;
    EntryHandler& operator=(const EntryHandler&) = delete;

    EntryType type() const { return type_; }
    // typeToHuman() name ("GeoRaster")
    const std::string& name() const { return name_; }

    // ---- Detection (fingerprint)

    // The file extensions (lowercase, without the dot) this handler classifies. Each extension
    // belongs to one handler; files whose extension no handler claims are Generic.
    virtual std::vector<std::string> extensions() const { return {}; }
    // The type of a file with one of extensions(). May read the file (and fill ctx) to refine
    // it; the default is type().
    virtual EntryType detect(const fs::path& /*path*/, FingerprintContext& /*ctx*/) const { return type_; }
    // Starts the reads of the file that detect() makes of every file with this extension, and
    // leaves them in ctx for detect() to take, so they run while the caller works on the file
    // (parseEntry hashes it meanwhile). Only reads detect() makes whatever the file holds: a
    // file is never read more often, nor read when it would not have been. The default starts
    // none.
    virtual void prefetch(const fs::path& /*path*/, FingerprintContext& /*ctx*/) const {}

    // ---- Metadata (parseEntry)

    // Fills properties and geometries of a file of this type (entry.type is set). ctx holds
    // what detect() already read.
    virtual void parseMetadata(const fs::path& /*path*/, Entry& /*entry*/, FingerprintContext& /*ctx*/) const {}

    // Whether the name of the file is part of what parseMetadata() makes of e, an entry of this type,
    // and says something else when the file is renamed to `newPath`: a move then parses it again. A
    // move that changes neither this nor the extension nor the sidecars of the file parses nothing.
    // The default: the name says nothing.
    virtual bool renameChangesMetadata(const Entry& /*e*/, const std::string& /*newPath*/) const { return false; }

    // ---- Build

    // Primary output subfolder in "<build root>/<key>/" (build_layout.h); empty when the type
    // is not built. Its ".building" lock guards the whole build.
    virtual std::string subfolder() const { return {}; }
    bool buildable() const { return !subfolder().empty(); }
    // An entry of this type is built (a handler may exclude some entries, e.g. by location). e holds
    // its properties of buildPropertyKeys().
    virtual bool isBuildable(const Entry& /*e*/) const { return buildable(); }
    // The build of this type depends on the georeference found next to the file (its `georef`
    // property), not only on the content: an entry with a georeference builds in the folder
    // "<hash>-<georef digest>", so the same file in two places builds once for each (buildKey()).
    // The default: it does not.
    virtual bool buildDependsOnGeoref() const { return false; }
    // The keys of the entry properties the build rules of this type read (buildKey(),
    // isComplete(), describeArtifacts()). Where libddb reads the entries of many builds from the
    // index (the build manifest, the build status, the build keys of a cleanup), it reads these
    // properties of each entry and no other, so a rule that reads another one does not see it.
    // The default: the georeference when buildDependsOnGeoref().
    virtual std::vector<std::string> buildPropertyKeys() const {
        return buildDependsOnGeoref() ? std::vector<std::string>{"georef"} : std::vector<std::string>{};
    }
    // The build rules of this type read the footprint of the entry (polygon_geom) too; where
    // libddb reads entries from the index for their builds, it reads the footprint of these types
    // only. The default: they do not.
    virtual bool buildReadsFootprint() const { return false; }
    // The rules read something of the index beyond path, hash and type
    bool buildReadsIndex() const { return !buildPropertyKeys().empty() || buildReadsFootprint(); }
    // What the build of e depends on besides the content of its file, as the JSON object the build
    // key takes a digest of; anything else (null) when it depends on nothing else. It reads the
    // properties of buildPropertyKeys() only. The default: the georeference of e when
    // buildDependsOnGeoref().
    virtual json buildKeySource(const Entry& e) const;
    // The key of the build folder of e, an entry of this type: its hash, with the digest of
    // buildKeySource() (build_layout.h buildKey()). e holds its properties.
    std::string buildKey(const Entry& e) const;
    // Every artifact a build of this type can produce (the build manifest)
    virtual std::vector<BuildArtifact> artifacts() const { return {}; }
    // The top-level folders of artifacts() in "<build root>/<key>/", in order, without
    // duplicates. The folders a build writes; includeLegacy adds the ones it only reads, which
    // are the data that follows the entry (copy) or goes stale with it (cleanup)
    std::vector<std::string> artifactFolders(bool includeLegacy = false) const {
        std::vector<std::string> folders;
        for (const auto& a : artifacts()) {
            if (a.legacy && !includeLegacy)
                continue;
            const std::string folder = a.folder();
            bool seen = false;
            for (const auto& f : folders)
                seen = seen || f == folder;
            if (!seen)
                folders.push_back(folder);
        }
        return folders;
    }
    // build() writes into BuildContext::tempFolder, which is then renamed onto the output
    // folder; false when build() publishes its outputs itself
    virtual bool usesTempFolder() const { return true; }
    // Repairs an interrupted publish under the build lock, before completeness is checked
    virtual void recoverOutput(const fs::path& /*baseOutputPath*/) const {}
    // The artifacts of e (an entry of this type, with its properties) in baseOutputPath
    // ("<build root>/<key>") exist, are not empty and are of the current layout: a handler may
    // consider an older build of some entries incomplete, so that they are built again.
    // reportRecoverable: an output recoverOutput() would repair counts as incomplete.
    // The default: the output subfolder holds a non-empty file (the file names may vary by input).
    virtual bool isComplete(const Entry& /*e*/, const fs::path& baseOutputPath, bool /*reportRecoverable*/ = true) const {
        return buildable() && directoryHasNonEmptyContent(baseOutputPath / subfolder());
    }
    // What the manifest says of the artifacts of e that exist in baseOutputPath, besides where they
    // are (the CRS of a COPC): `artifacts` are the ones existingArtifacts() found. The default adds
    // nothing.
    virtual void describeArtifacts(const Entry& /*e*/, const fs::path& /*baseOutputPath*/,
                                   std::vector<BuildArtifact>& /*artifacts*/) const {}
    virtual void build(const BuildContext& /*ctx*/) const {
        throw AppException(name_ + " entries are not built");
    }

    // ---- Sidecars

    // Whether the entries of this type take their georeference from the sidecars of
    // detectLocalFrameGeoref (local_frame_georef.h): an add, a change or a removal of one parses
    // them again (localFrameGeorefDependants)
    virtual bool readsLocalFrameGeoref() const { return false; }

    virtual std::vector<SidecarRule> sidecarRules() const { return {}; }
    // Every sidecar extension of sidecarRules(), in order, without duplicates
    std::vector<std::string> sidecarExtensions() const {
        std::vector<std::string> exts;
        for (const auto& rule : sidecarRules())
            for (const auto& ext : rule.sidecarExtensions) {
                bool seen = false;
                for (const auto& e : exts)
                    seen = seen || e == ext;
                if (!seen)
                    exts.push_back(ext);
            }
        return exts;
    }

    // ---- Thumbnails and tiles

    virtual ThumbnailSource thumbnailSource() const { return ThumbnailSource::None; }
    // Whether an entry of this type with these properties has a thumbnail. The default: the type
    // has them.
    virtual bool hasThumbnail(const json& properties) const;
    // The same for a file that detect() has just read (ctx), before it has properties
    virtual bool hasThumbnail(const FingerprintContext& /*ctx*/) const {
        return thumbnailSource() != ThumbnailSource::None;
    }
    // The generator of ThumbnailSource::BuildArtifact thumbnails
    virtual const ThumbnailGenerator* thumbnailGenerator() const { return nullptr; }
    virtual const TilerFactory* tilerFactory() const { return nullptr; }
    // GDAL tiles files of this type as they are (georeferenced rasters); other files handled
    // by GDAL are geoprojected first
    virtual bool tilesWithoutReprojection() const { return false; }

  private:
    EntryType type_;
    std::string name_;
};

// ---- The registry --------------------------------------------------------------------------
//
// The built-in handlers are registered on first use. Lookups are thread-safe; register and
// unregister only while no other thread uses the handler being replaced (process start, tests):
// lookups return references that stay valid until their handler is replaced.

// The handler of a type. A value without a handler gets a handler without capabilities, named "?".
const EntryHandler& entryHandler(EntryType type);
// The handler of a type, or nullptr
const EntryHandler* findEntryHandler(EntryType type);
// Every registered handler, by type value
std::vector<const EntryHandler*> entryHandlers();
// The handler that claims the extension of path (case-insensitive), or nullptr
const EntryHandler* findEntryHandlerByExtension(const fs::path& path);
// The types whose handler builds them, by type value
std::vector<EntryType> buildableEntryTypes();
// The first ThumbnailGenerator (by type value) that accepts input, or nullptr
const ThumbnailGenerator* findThumbnailGenerator(const fs::path& input);
// The first TilerFactory (by type value) that accepts tileablePath, or nullptr
const TilerFactory* findTilerFactory(const fs::path& tileablePath);
// The main-file extensions (lowercase, without the dot, in lookup order) a file at path is a
// sidecar of; empty when no SidecarRule lists its extension
std::vector<std::string> sidecarMainExtensions(const std::string& path);
// The file names of the sidecars the main file at path cannot be built without (SidecarRule::
// requiredExtensions): its stem with each extension, lowercase ("roads.shp" -> "roads.shx")
std::vector<std::string> requiredSidecarsOf(const fs::path& path);
// The files beside the main file at path that its build reads by the SidecarRules (its stem with each
// sidecar extension, in lowercase, uppercase and capitalized, as GDAL and findPrjSidecar look for them),
// whether they exist or not: a build compares them before it publishes (build_dispatch.cpp)
std::vector<fs::path> sidecarFilesOf(const fs::path& path);

// Registers handler for handler->type() and returns the handler it replaces (nullptr if none).
// Tests register fake handlers with it to check that the registry alone drives detection and the
// build manifest of a type.
// Throws InvalidArgsException when one of its extensions belongs to another type.
std::unique_ptr<EntryHandler> registerEntryHandler(std::unique_ptr<EntryHandler> handler);
// Removes the handler of type and returns it (nullptr if none)
std::unique_ptr<EntryHandler> unregisterEntryHandler(EntryType type);

// Registers a handler for its lifetime and then puts back the one it replaced: the way tests
// register a fake handler without leaking it into the next test.
class ScopedEntryHandler {
  public:
    explicit ScopedEntryHandler(std::unique_ptr<EntryHandler> handler) : type_(handler->type()) {
        previous_ = registerEntryHandler(std::move(handler));
    }
    ~ScopedEntryHandler() {
        if (previous_)
            registerEntryHandler(std::move(previous_));
        else
            unregisterEntryHandler(type_);
    }
    ScopedEntryHandler(const ScopedEntryHandler&) = delete;
    ScopedEntryHandler& operator=(const ScopedEntryHandler&) = delete;

  private:
    EntryType type_;
    std::unique_ptr<EntryHandler> previous_;
};

}  // namespace ddb

#endif  // ENTRY_HANDLER_H

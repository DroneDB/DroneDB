/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef INDEX_INTERNAL_H
#define INDEX_INTERNAL_H

// What the index_*.cpp files of libddb (and delta_apply.cpp) share and dbops.h does not export: the SQL of the
// entry writes and the path-predicate helpers.

#include <map>
#include <set>
#include <string>
#include <vector>

#include "dbops.h"

namespace ddb
{

    // Rewrites every column of the entry stored at the path (the last parameter). The parameters
    // follow doUpdate(). The warning a build recorded (warning_code::buildCodes()) stays when the
    // content of the file is the same (its hash) and the new properties have no warning: it
    // describes the build output of that content, which stays (a file uploaded again, a rescan).
    const std::string &updateEntrySql();

    // Whether the file at `absPath` changed (or is gone) since it was seen with this modification time and
    // size, with one stat: an entry parsed outside the writer lock is written only when it did not.
    // Directories use logical size (0, or aggregate for nested DroneDBs), so only the size of regular
    // files is compared.
    bool fileChangedSince(const fs::path &absPath, double observedMtime, long long observedSize);

    // The entries below `folder` (an index range: '0' is the character after '/', so sibling
    // folders such as "folder2" are excluded)
    PathPredicate descendantsPredicate(const std::string &folder, const std::string &column);

    // The entry at `folder` and the entries below it, as one condition (in parentheses)
    PathPredicate selfAndDescendantsPredicate(const std::string &folder, const std::string &column);

    // Binds predicate.bindings to the parameters of the statement from firstParam on
    void bindPathPredicate(Statement &statement, const PathPredicate &predicate, int firstParam = 1);

    // What a move changes: the entry moved, and the entry at the destination (nothing when it is free)
    struct MovePlan
    {
        Entry source;
        std::optional<Entry> dest;
    };

    // The checks a move of the entry `source` to `dest` (normalized entry paths) must pass before
    // anything is changed, in the index or on the disk: the source is indexed, the destination is
    // not inside it nor below a file, and a file does not replace a folder (nor a folder anything).
    // Throws InvalidArgsException; an existing destination file is returned in the plan (moveEntry replaces it).
    MovePlan requireMovable(Database *db, const std::string &source, const std::string &dest);

    // Whether the file at `path` gives other entries something they are parsed or built with: a sidecar of
    // the entry handlers' SidecarRules (the .shx, .dbf, .prj or .cpg of a shapefile, the .prj of a CAD
    // drawing, the .xsd or .gfs of a GML), a georeference sidecar of models and splats (local_frame_georef.h
    // localFrameGeorefDependants: an ODM coords.txt, a reference_lla.json...)
    bool givesOtherEntries(const std::string &path);

    // After the sidecars at `paths` (givesOtherEntries) were added, changed or removed, re-parses the
    // entries that take something from them, and only those: the main files of a SidecarRule sidecar,
    // always written and their stale artifacts dropped; the models and splats a georeference sidecar may
    // georeference, written when their entry changes. Best effort per file, runs after the add/remove/move
    // transaction. The entries at `parsedWithThem` were just parsed with the sidecars there (those of the
    // same add) and are not parsed again; the build of such a main file is dropped all the same, since the build
    // under the key of its content may be one made with other sidecars (a .shp put back as it was). Returns the
    // entries written, each once; `keysBefore`, when given, gets for each of them the build key it had before.
    // The add, the rescan (of a sidecar whose content changed), the removal and the move run it.
    std::vector<Entry> refreshSidecarDependants(Database *db, const fs::path &directory,
                                                const std::vector<std::string> &paths, bool removed,
                                                const std::set<std::string> &parsedWithThem = {},
                                                std::map<std::string, std::string> *keysBefore = nullptr);

    // Parses again the file moved or renamed to `dest` when it is, or was, the main file of a
    // SidecarRule and what its parse reads changed: it takes its sidecars (the .srt of a video, the
    // .dbf of a shapefile) from where it is now, a new extension names another reader, and the name of
    // some files says something of them (EntryHandler::renameChangesMetadata). Any other move leaves
    // the entry as it is: a parse would only make the move wait, and one that fails now (no DWG
    // converter, a time limit) would replace what an earlier one found. `source` is the entry as it was
    // before the move. The build is dropped when there is a sidecar at either place, since it was made
    // with the ones of the old place; else the entry is written when it changes. Best effort, runs
    // after the move.
    void refreshMovedMain(Database *db, const fs::path &directory, const Entry &source, const std::string &dest);

    // Re-parses the entries at `paths` that take their georeference from a sidecar (readsLocalFrameGeoref),
    // after a change to `cause` (a sidecar, or the place of the entry), and writes those whose entry changes
    // (properties, geometries). Their build is named by their georeference (buildDependsOnGeoref): a new one is
    // built under a new name, the old one stays as it is. Best effort per entry. Returns the entries written.
    std::vector<Entry> refreshLocalFrameGeoref(Database *db, const fs::path &directory,
                                               const std::vector<std::string> &paths, const std::string &cause);

} // namespace ddb

#endif // INDEX_INTERNAL_H

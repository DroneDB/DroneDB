/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef DATASET_MOVE_H
#define DATASET_MOVE_H

// Moving a file or a folder of a dataset: on the disk and in the index, as one change.

#include <string>
#include <system_error>
#include <vector>

#include "database.h"
#include "fs.h"

namespace ddb
{

    // An entry that a move changed: its entry path before and after
    struct MovedEntry
    {
        std::string from;
        std::string to;
    };

    /**
     * Moves the file or folder `source` to `dest` on the disk and in the index (moveEntry: the metadata,
     * the pending markers and the build keys follow the entries), and returns the entries moved, by
     * path. The paths are file system paths, UTF-8, absolute or relative to the working directory, and
     * inside the dataset.
     *
     * - A `dest` that is an existing folder, or a symbolic link to one, takes the source into it
     *   (`dest/<name of the source>`).
     * - Anything else that exists at the destination, on the disk or in the index, is an error and
     *   nothing changes (moveEntry itself replaces an existing destination file: a host decides).
     * - The folders of the destination that do not exist are made. They are removed again when the
     *   move fails, and so is the move on the disk when the index cannot be updated.
     * - A source with no index entry, a destination outside the dataset or in `.ddb`, a destination in
     *   the source or below a file are refused (the rules of entry_path.h and requireMovable).
     * - Files of a moved folder that are not indexed move with it, and a nested dataset moves with its
     *   own index. The move is a rename: both paths must be on one file system.
     *
     * Throws InvalidArgsException (InvalidPathException for a path the entry path rules refuse), or
     * FSException when the disk cannot be changed.
     */
    std::vector<MovedEntry> moveIndexedPath(Database *db, const std::string &source, const std::string &dest);

    /**
     * Renames a file or a folder, and fails (file_exists) when something is at `to`: also when it appeared
     * there after a check. Where the platform or the file system has no such rename it is a check and a
     * rename. Both paths must be on one file system.
     */
    std::error_code renameNoReplace(const fs::path &from, const fs::path &to);

} // namespace ddb

#endif // DATASET_MOVE_H

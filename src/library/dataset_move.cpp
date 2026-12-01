/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
// Moving a file or a folder of a dataset: on the disk and in the index.
#include "dataset_move.h"

#include "databasepool.h"
#include "dbops.h"
#include "entry_path.h"
#include "exceptions.h"
#include "index_internal.h"
#include "logger.h"
#include "mio.h"
#include "raster_cache.h"
#include "utf8.h"

#include <cerrno>
#include <cstdio> // renameat2, where the C library has it

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#endif

namespace ddb
{

    namespace
    {
        bool existsOnDisk(const fs::path &path)
        {
            std::error_code ec;
            const auto status = fs::symlink_status(path, ec);
            return !ec && status.type() != fs::file_type::not_found;
        }

        // The path with its folder resolved (symbolic links, "..", and the letters of the folder as the disk
        // has them where the case is ignored) and its name kept: a symbolic link is moved itself, not what
        // it points to.
        fs::path withFolderResolved(const fs::path &path)
        {
            fs::path absolute = fs::absolute(path).lexically_normal();
            if (!absolute.has_filename())
                absolute = absolute.parent_path();
            if (absolute == absolute.root_path())
                return absolute;
            std::error_code ec;
            const fs::path folder = fs::weakly_canonical(absolute.parent_path(), ec);
            if (ec)
                throw FSException("Cannot resolve the folder of " + io::toUtf8(path) + ": " + ec.message(), ec);
            return folder / absolute.filename();
        }

        fs::path pathArgument(const std::string &path, const char *what)
        {
            if (path.empty())
                throw InvalidArgsException(std::string("The ") + what + " cannot be empty");
            return withFolderResolved(io::fromUtf8(path));
        }

        // The entry path of a resolved path inside the dataset ("" for the dataset root)
        std::string entryPathInside(const fs::path &root, const fs::path &resolved, const char *what)
        {
            const fs::path relative = resolved.lexically_relative(fs::weakly_canonical(root));
            if (relative.empty() || *relative.begin() == "..")
                throw InvalidPathException(std::string("The ") + what + " is outside the dataset: " + io::toUtf8(resolved));

            const std::string generic = io::toGenericUtf8(relative);
            return generic == "." ? std::string() : requireEntryPath(generic, what);
        }

        bool sameNameIgnoringCase(const fs::path &a, const fs::path &b)
        {
            std::u32string foldedA, foldedB;
            return utf8::foldedCodePoints(io::toUtf8(a), foldedA) && utf8::foldedCodePoints(io::toUtf8(b), foldedB) &&
                   foldedA == foldedB;
        }

        // Whether `other` is `path` written with other letters, on a file system that ignores the case: a
        // rename to it has nothing in its way. A hard link and a symbolic link to `path` are the same file
        // too, but files of their own: the folder lists their name, and not that of a spelling.
        bool isOtherSpelling(const fs::path &path, const fs::path &other)
        {
            if (path.parent_path() != other.parent_path() || path.filename() == other.filename() ||
                !sameNameIgnoringCase(path.filename(), other.filename()) || !io::isSamePath(path, other))
                return false;

            std::error_code ec;
            for (fs::directory_iterator it(path.parent_path(), ec), end; !ec && it != end; it.increment(ec))
                if (it->path().filename() == other.filename())
                    return false;
            return !ec;
        }

        // The paths of the entry at `path` and of the entries below it, sorted
        std::vector<std::string> pathsAtAndBelow(Database *db, const std::string &path)
        {
            const auto predicate = selfAndDescendantsPredicate(path, "path");
            const auto q = db->query("SELECT path FROM entries WHERE " + predicate.sql + " ORDER BY path");
            bindPathPredicate(*q, predicate);
            std::vector<std::string> paths;
            while (q->fetch())
                paths.push_back(q->getText(0));
            return paths;
        }

        // Makes the folders of `parent` that do not exist, and removes them again (the empty ones, the
        // innermost first) unless keep() was called: the folders a move that did not happen left would
        // be the only trace of it
        class CreatedFolders
        {
            std::vector<fs::path> created_;

        public:
            explicit CreatedFolders(const fs::path &parent)
            {
                std::vector<fs::path> missing;
                for (fs::path folder = parent; !existsOnDisk(folder); folder = folder.parent_path())
                    missing.push_back(folder);

                for (auto it = missing.rbegin(); it != missing.rend(); ++it)
                {
                    std::error_code ec;
                    fs::create_directory(*it, ec);
                    if (ec)
                    {
                        removeAll();
                        throw FSException("Cannot create the folder " + io::toUtf8(*it) + ": " + ec.message(), ec);
                    }
                    created_.push_back(*it);
                }
            }

            ~CreatedFolders() { removeAll(); }

            CreatedFolders(const CreatedFolders &) = delete;
            CreatedFolders &operator=(const CreatedFolders &) = delete;

            void keep() { created_.clear(); }

        private:
            void removeAll() noexcept
            {
                for (auto it = created_.rbegin(); it != created_.rend(); ++it)
                {
                    std::error_code ec;
                    fs::remove(*it, ec);
                    if (ec)
                    {
                        LOGW << "Cannot remove the folder " << io::toUtf8(*it) << ": " << ec.message();
                    }
                }
                created_.clear();
            }
        };

        // An existing folder of the destination path that is not a folder (a file in the way)
        void requireFoldersAbove(const fs::path &root, const fs::path &destination)
        {
            for (fs::path folder = destination.parent_path(); folder != root && folder.has_parent_path(); folder = folder.parent_path())
            {
                std::error_code ec;
                if (existsOnDisk(folder) && !fs::is_directory(folder, ec))
                    throw InvalidArgsException("Cannot move below a file: " + io::toUtf8(folder));
            }
        }
        // The rename of a file to its name in other letters, which replaces nothing
        std::error_code renameSpelling(const fs::path &from, const fs::path &to)
        {
#ifdef _WIN32
            // The target is the source itself for MoveFileEx
            return renameNoReplace(from, to);
#else
            std::error_code ec;
            fs::rename(from, to, ec);
            return ec;
#endif
        }
    } // namespace

    std::error_code renameNoReplace(const fs::path &from, const fs::path &to)
    {
#ifdef _WIN32
        if (MoveFileExW(from.c_str(), to.c_str(), 0))
            return {};
        return std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
#ifdef RENAME_NOREPLACE
        if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
            return {};
        // Anything but a kernel or a file system that has no such rename
        if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP)
            return std::error_code(errno, std::generic_category());
#endif
        if (existsOnDisk(to))
            return std::make_error_code(std::errc::file_exists);
        std::error_code ec;
        fs::rename(from, to, ec);
        return ec;
#endif
    }

    std::vector<MovedEntry> moveIndexedPath(Database *db, const std::string &sourcePath, const std::string &destPath)
    {
        const fs::path root = db->rootDirectory();

        const fs::path sourceResolved = pathArgument(sourcePath, "source path");
        const std::string source = entryPathInside(root, sourceResolved, "source path");
        if (source.empty())
            throw InvalidArgsException("Cannot move the dataset itself");

        // An existing folder takes the source into it, unless it is the source itself written with other
        // letters (a rename). A symbolic link to a folder is that folder: the path in it is resolved and
        // checked again, so the link leads neither out of the dataset nor into .ddb.
        fs::path destResolved = pathArgument(destPath, "destination path");
        bool intoFolder = false;
        const auto moveIntoDest = [&]
        {
            destResolved = withFolderResolved(destResolved / sourceResolved.filename());
            intoFolder = true;
        };
        const bool otherSpelling = isOtherSpelling(sourceResolved, destResolved);
        std::error_code ec;
        if (destResolved != sourceResolved && !otherSpelling && fs::is_directory(destResolved, ec))
            moveIntoDest();
        std::string dest = entryPathInside(root, destResolved, "destination path");
        // A folder that the index has and the disk has not
        if (const auto entry = getEntry(db, dest); entry && isFolderType(entry->type) && !existsOnDisk(destResolved))
        {
            moveIntoDest();
            dest = entryPathInside(root, destResolved, "destination path");
        }

        if (dest == source)
            throw InvalidArgsException("The source and the destination are the same: " + source);

        const fs::path sourceAbsolute = root / io::fromUtf8(source);
        const fs::path destination = root / io::fromUtf8(dest);

        if (!existsOnDisk(sourceAbsolute))
            throw InvalidArgsException("The source does not exist: " + source);

        // "photos/" is a folder, not the new name of a file
        if (!intoFolder && !fs::is_directory(sourceAbsolute, ec) && !io::fromUtf8(destPath).has_filename())
            throw InvalidArgsException("The destination folder does not exist: " + destPath);

        // Nothing at the destination, in the index or on the disk
        if (!pathsAtAndBelow(db, dest).empty() || (existsOnDisk(destination) && !otherSpelling))
            throw InvalidArgsException("The destination already exists: " + dest);

        requireFoldersAbove(root, destination);
        // The index rules of a move (indexed source, not into itself, not below a file); the files are
        // moved only when the index accepts them
        requireMovable(db, source, dest);

        std::vector<MovedEntry> moved;
        for (const auto &path : pathsAtAndBelow(db, source))
            moved.push_back({path, dest + path.substr(source.size())});

        CreatedFolders folders(destination.parent_path());

        // The cached rasters of the files, and the idle index connections of a nested dataset, hold files
        // open: a rename fails on Windows
        releaseCachedFiles(sourceAbsolute);
        DatabasePool::instance().releaseConnections(sourceAbsolute);

        const auto renameOnDisk = [&](const fs::path &from, const fs::path &to)
        { return otherSpelling ? renameSpelling(from, to) : renameNoReplace(from, to); };

        if (const auto error = renameOnDisk(sourceAbsolute, destination))
            throw FSException("Cannot move " + source + " to " + dest + ": " + error.message(), error);

        try
        {
            moveEntry(db, source, dest);
        }
        catch (...)
        {
            // The index is as it was (moveEntry commits at its end): the files go back
            if (const auto back = renameOnDisk(destination, sourceAbsolute))
            {
                folders.keep();
                throw FSException("Cannot update the index, and cannot move " + dest + " back to " + source + ": " +
                                      back.message() + ". The files are at " + dest + ", the index has " + source,
                                  back);
            }
            throw;
        }

        folders.keep();
        return moved;
    }

} // namespace ddb

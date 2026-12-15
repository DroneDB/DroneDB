/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef MIO_H
#define MIO_H

// "My" I/O library
// io.h was taken :/

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "fs.h"

namespace ddb
{
    namespace io
    {

        // The type, size and modification time of a path (Path::getState)
        struct FileState
        {
            bool directory = false;
            std::uintmax_t size = 0; // 0 for a directory
            double mtime = 0; // seconds, with the sub-second part the file system keeps
        };

        // The extension of p as the handlers declare it: UTF-8, lowercase (ASCII), without the
        // leading dot ("" when there is none). The one extension rule of libddb (Path::checkExtension
        // is a comparison with it): "a/B.TIF" gives "tif", "x.copc.laz" gives "laz".
        std::string lowerExtension(const fs::path &p);

        class Path
        {
            fs::path p;

        public:
            Path() {}
            Path(const fs::path &p) : p(p) {}

            // Compares an extension with a list of extension strings
            // @return true if the extension matches one of those in the list
            bool checkExtension(const std::initializer_list<std::string> &matches) const;

            time_t getModifiedTime();

            // Type, size and modification time; throws FSException when the path cannot be read
            FileState getState();
            // Modification time in seconds, with the sub-second part the file system keeps
            double getModifiedTimePrecise();
            // Sets the modification time unless sameModifiedTime() already holds; returns true if set
            bool setModifiedTimePrecise(double mtime);
            std::uintmax_t getSize();
            bool hasChildren(const std::vector<std::string> &childPaths);
            bool isParentOf(const fs::path &childPath);
            bool isAbsolute() const;
            bool isRelative() const;
            int depth();

            // Computes a relative path to parent
            // Taking care of edge cases between platforms
            // and canonicalizing the path
            Path relativeTo(const fs::path &parent);

            // Remove the root path to make this
            // path relative to its root
            // (path must be absolute)
            Path withoutRoot();

            // The path in UTF-8 with '/' separators (toGenericUtf8)
            std::string generic() const;

            fs::path get() const { return p; }
        };

        // Holds an exclusive lock on the file p + ".lock" (created when missing, and left in place)
        // until it is destroyed: it excludes other processes and the other threads of this one
        class FileLock
        {
            int fd = -1;
            std::string lockFile;

            void lock(const fs::path &p);
            void unlock();

        public:
            explicit FileLock(const fs::path &p);
            ~FileLock();
        };

        // Owns a temporary path (a directory tree, or a single file) and removes it when the
        // scope exits, on success and on a throw alike, unless release()d (the path was moved
        // into place or handed to another owner). The destructor never throws: a removal
        // failure is logged. Movable, not copyable.
        class ScopedTempDir
        {
            fs::path path_;

        public:
            ScopedTempDir() = default;
            // Takes ownership of p (it need not exist yet)
            explicit ScopedTempDir(fs::path p) noexcept : path_(std::move(p)) {}
            ~ScopedTempDir();

            ScopedTempDir(const ScopedTempDir &) = delete;
            ScopedTempDir &operator=(const ScopedTempDir &) = delete;
            ScopedTempDir(ScopedTempDir &&other) noexcept;
            ScopedTempDir &operator=(ScopedTempDir &&other) noexcept;

            // Creates the folder <parent>/<prefix><16 random characters> and owns it
            static ScopedTempDir create(const fs::path &parent, const std::string &prefix);
            // Creates the folder "<folder>-<tag><16 random characters>" beside `folder` (in its
            // parent) and owns it: scratch that must not end up in `folder` when `folder` is
            // published as it is, even when its removal fails. Beside a build's scratch folder
            // "<subfolder>-temp-<rand>" the name keeps "-temp-", so the cleanup of orphan build
            // folders removes what a crash leaves. Throws FSException for a root folder.
            static ScopedTempDir createBeside(const fs::path &folder, const std::string &tag);

            // Removes the owned path (if any; never throws), then owns p
            void reset(fs::path p = fs::path()) noexcept;
            // Gives up ownership: the path is kept and returned
            fs::path release() noexcept;

            const fs::path &path() const noexcept { return path_; }
            bool empty() const noexcept { return path_.empty(); }
        };

        // Whether a modification time stored in an index matches the file's (getModifiedTimePrecise).
        // A whole number is compared to the second (rows written before sub-second times were
        // stored, and file systems that keep seconds only); otherwise to the microsecond.
        bool sameModifiedTime(double stored, double file);

        // Whether path is an http:// or https:// URL, not a file
        bool isNetworkPath(const std::string &path);

        fs::path getExeFolderPath();

        // Folder of the file that holds the DroneDB code: libddb's folder when a host loads it
        // as a shared library (the Registry, the .NET and Python bindings), the executable's
        // folder when DroneDB is linked statically. Symlinks are resolved. Empty when the
        // platform cannot tell.
        fs::path getLibraryFolderPath();

        fs::path getDataPath(const fs::path &p);
        fs::path getCwd();
        fs::path assureFolderExists(const fs::path &d);
        void createDirectories(const fs::path &d);
        void assureIsRemoved(const fs::path p);
        void copy(const fs::path &from, const fs::path &to);
        void hardlink(const fs::path &target, const fs::path &linkName);
        void hardlinkSafe(const fs::path &target, const fs::path &linkName);
        void rename(const fs::path &from, const fs::path &to);

        // Writes content to target so that a reader sees the previous file or the new one, never a
        // part: into a sibling "<target><tempTag><rand16>", renamed onto target (replacing it, also
        // on Windows). The sibling is removed and the previous file kept on any failure (a full
        // disk included). `what` names the file in the FSException messages ("Cannot open <what>
        // <path>"). The content is bytes, text or binary, written as is. ownerOnly: the file is
        // readable and writable by its owner only (0600), also when target already existed with
        // wider permissions; the sibling has that mode before any content is written to it. POSIX only: a Windows file keeps the access rights of its
        // folder (the user profile folders of the registry credentials are the owner's).
        void writeFileAtomic(const fs::path &target, std::string_view content, const std::string &what,
                             bool ownerOnly = false, const std::string &tempTag = ".tmp-");

        // Moves the file `from` to `to`, replacing `to`. Renames it when it is the only link to
        // its data; copies it and removes `from` when it has other hard links (so `to` never
        // shares its data with another path) or when the rename fails (another volume).
        // Returns true when the file was renamed.
        bool moveOrCopy(const fs::path &from, const fs::path &to);
        void remove(const fs::path p);

        // Whether a and b name the same file: fs::equivalent when both exist (symlinks, hard
        // links, case-insensitive names), otherwise their weakly canonical absolute forms
        // (relative paths, "." and ".." segments, symlinked parent folders).
        bool isSamePath(const fs::path &a, const fs::path &b);

        // Throws InvalidArgsException when output names the same file as input. A writer that
        // replaces an existing output would otherwise delete or truncate its input before
        // reading it.
        void assureDistinctOutput(const fs::path &input, const fs::path &output);

        // ─── Output safety ──────────────────────────────────────────────────────────

        /**
         * @brief Refuses an output that a writer may not replace, before it writes anything.
         *
         * First an output that names one of the inputs (assureDistinctOutput), with or without
         * overwrite: replacing it would destroy what is read. Then an output that exists (a
         * file, a folder or a link) unless overwrite. The public function of every command
         * that writes a file calls it (D-028); internal callers that replace on purpose (the
         * build handlers, the thumbnail and tile caches) pass overwrite.
         * @throws InvalidArgsException when output is one of inputs
         * @throws OutputExistsException when output exists and overwrite is false
         */
        void assureReplaceable(const fs::path &output, bool overwrite, const std::vector<fs::path> &inputs = {});

        /**
         * @brief The absolute path of the file `output` (UTF-8) names, for a writer of `what` ("a COG").
         *
         * Called before assureReplaceable: a path that names no file is refused with or without
         * overwrite, since the file written could never take its place: a path that ends with a
         * separator, or a folder that exists (a link is a file: replacing it replaces the link).
         * @throws InvalidArgsException "Not the path of a file for <what>: <output>"
         */
        fs::path fileOutputPath(const std::string &output, std::string_view what);

        /**
         * @brief The same rule for a run that writes several outputs, each from one input
         * (`{input, output}` pairs): every output is checked before any is written.
         *
         * An output that names any of the inputs is refused, and so are two pairs with the same
         * output (a/IMG.JPG and b/IMG.JPG both written to out/IMG.tif), with or without
         * overwrite. Then the first output that exists, unless overwrite. Paths are compared by
         * their weakly canonical absolute forms, without regard to case on Windows and macOS,
         * and by fs::equivalent for an existing output with several hard links.
         * @throws InvalidArgsException when an output is an input or two outputs are the same
         * @throws OutputExistsException when an output exists and overwrite is false
         */
        void assureReplaceable(const std::vector<std::pair<fs::path, fs::path>> &targets, bool overwrite);

        /**
         * @brief The rule for an output folder that a writer replaces whole (3D Tiles).
         *
         * An input that is the folder or lies in it is refused, with or without overwrite: the
         * replaced folder goes with what is in it. Then a folder that exists and is not empty
         * (or a file at its path) unless overwrite; an empty folder is replaced.
         * @throws InvalidArgsException when an input is at or inside folder
         * @throws OutputExistsException (isFolder()) when folder is not empty and overwrite is false
         */
        void assureReplaceableFolder(const fs::path &folder, bool overwrite, const std::vector<fs::path> &inputs = {});

        /** Whether p is folder or lies inside it, links resolved */
        bool isAtOrInside(const fs::path &p, const fs::path &folder);

        // The whole content of a file; throws FSException when it cannot be read
        std::vector<uint8_t> readAllBytes(const fs::path &p);

        // Prints to the provided buffer a nice number of bytes (KB, MB, GB, etc)
        std::string bytesToHuman(std::uintmax_t bytes);

        // Computes the common directory path (if any) among the given paths
        fs::path commonDirPath(const std::vector<fs::path> &paths);
        size_t componentsCount(const fs::path &p);

        // ---------------------------------------------------------------- Path encoding
        //
        // Inside libddb a path held in a std::string (or a const char *) is UTF-8, on every
        // platform: the C API receives UTF-8, the index stores UTF-8, GDAL, PROJ,
        // SQLite, ddb-tilers, libzip, Assimp and KTX take UTF-8 file names, and logs and JSON are
        // UTF-8. A string becomes an fs::path only through fromUtf8, and an fs::path becomes a
        // string only through toUtf8 / toGenericUtf8: never fs::path(std::string), an implicit
        // std::string -> fs::path conversion (fs::exists(str), dir / str, std::ifstream(str)),
        // path.string() or path.generic_string(). On Windows (MSVC) those convert with the
        // ANSI code page or the CRT locale, so "C:\data\città" would be mangled, or throw.
        // String literals and ASCII constants ("cog", ".ddb", hashes) are safe either way.
        //
        // Win32 calls use the W variants with the wide form of a path: path.c_str(), or
        // toWide for a string that is not a path. On POSIX a path is bytes: every helper
        // copies them unchanged, without any validation, so Linux and macOS behave exactly
        // as path(std::string) / path.string(). On Windows an invalid UTF-8 sequence (or an
        // unpaired surrogate in a wide string) throws std::system_error.
        //
        // scripts/check-narrow-paths.py keeps the raw conversions from coming back (CI).

        // The path of UTF-8 bytes
        fs::path fromUtf8(std::string_view utf8);
        // The paths of UTF-8 strings
        std::vector<fs::path> fromUtf8(const std::vector<std::string> &utf8);
        // The UTF-8 bytes of a path (native separators)
        std::string toUtf8(const fs::path &p);
        // The UTF-8 bytes of a path with '/' separators (path.generic_string())
        std::string toGenericUtf8(const fs::path &p);

        // p with UTF-8 text appended to its last component ("a/b.tif" + ".stats.json"):
        // path.concat / += of a UTF-8 string
        fs::path concat(const fs::path &p, std::string_view utf8);

        // The value of the environment variable `name` in UTF-8, or std::nullopt when it is
        // not set. On Windows getenv returns it in the ANSI code page: this reads the wide
        // environment instead. For values that are paths (or lists of paths, like PATH).
        std::optional<std::string> getEnvUtf8(const char *name);

#ifdef _WIN32
        // UTF-8 <-> UTF-16, for the Win32 W functions and wide CRT calls
        std::wstring toWide(std::string_view utf8);
        std::string fromWide(std::wstring_view wide);
#endif

    }
}
#endif // MIO_H

/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "mio.h"

#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>

#include "exceptions.h"
#include "logger.h"
#include "randomutil.h"
#include "stringutil.h"

#ifdef _WIN32
#include <io.h>  // _wopen, _close, _wunlink, _get_osfhandle
#include <windows.h>
#else
#include <dlfcn.h>     // dladdr
#include <sys/file.h>  // flock
#include <unistd.h>    // close, unlink, readlink
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

namespace ddb
{
    namespace io
    {

        bool isNetworkPath(const std::string &path)
        {
            return path.starts_with("http://") || path.starts_with("https://");
        }

        std::string lowerExtension(const fs::path &p)
        {
            std::string ext = io::toUtf8(p.extension());
            if (ext.empty())
                return ext;
            ext.erase(0, 1);
            str::toLower(ext);
            return ext;
        }

        bool Path::checkExtension(const std::initializer_list<std::string> &matches) const
        {
            const std::string ext = lowerExtension(p);
            if (ext.empty())
                return false;

            for (const auto &m : matches)
                if (str::iequals(m, ext))
                    return true;
            return false;
        }

        namespace
        {
            // A file time as the whole seconds since the Unix epoch (rounded down, also before
            // 1970) and the sub-second part the file system keeps. std::chrono::clock_cast is
            // the portable C++20 spelling of the conversion: MSVC has no file_clock::to_sys.
            struct UnixTime
            {
                std::chrono::seconds seconds;
                double fraction; // [0, 1)
            };

            UnixTime toUnixTime(fs::file_time_type t)
            {
                const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
                const auto whole = std::chrono::floor<std::chrono::seconds>(sys);
                return {whole.time_since_epoch(),
                        std::chrono::duration<double>(sys - whole).count()};
            }

            fs::file_time_type fromUnixTime(std::chrono::seconds seconds, std::chrono::nanoseconds nanoseconds)
            {
                const std::chrono::sys_time<std::chrono::nanoseconds> sys(seconds + nanoseconds);
                // Round down to the file clock's own tick (100 ns on Windows) BEFORE the clock
                // conversion: clock_cast keeps the finer duration, and the 1601 -> 1970 offset
                // (1.16e19 ns) overflows a 64-bit nanosecond count, so the time stored would be
                // garbage and last_write_time would fail with ERROR_INVALID_PARAMETER.
                return std::chrono::clock_cast<fs::file_time_type::clock>(
                    std::chrono::floor<fs::file_time_type::duration>(sys));
            }

            // What a failed file system call says: "<what> <path> (<reason>)"
            [[noreturn]] void throwFsError(const char *what, const fs::path &p, const std::error_code &ec)
            {
                throw FSException(std::string(what) + " " + io::toUtf8(p) + " (" + ec.message() + ")");
            }
        }

        time_t Path::getModifiedTime()
        {
            std::error_code ec;
            const auto mtime = fs::last_write_time(p, ec);
            if (ec)
                throwFsError("Cannot stat mtime", p, ec);
            return static_cast<time_t>(toUnixTime(mtime).seconds.count());
        }

        FileState Path::getState()
        {
            std::error_code ec;
            const fs::file_status status = fs::status(p, ec);
            if (ec)
                throwFsError("Cannot stat", p, ec);

            FileState state;
            state.directory = status.type() == fs::file_type::directory;
            if (!state.directory)
            {
                state.size = fs::file_size(p, ec);
                if (ec)
                    throwFsError("Cannot stat size", p, ec);
            }

            const auto mtime = fs::last_write_time(p, ec);
            if (ec)
                throwFsError("Cannot stat mtime", p, ec);
            const UnixTime t = toUnixTime(mtime);
            state.mtime = static_cast<double>(t.seconds.count()) + t.fraction;
            return state;
        }

        double Path::getModifiedTimePrecise()
        {
            std::error_code ec;
            const auto mtime = fs::last_write_time(p, ec);
            if (ec)
                throwFsError("Cannot stat mtime", p, ec);
            const UnixTime t = toUnixTime(mtime);
            return static_cast<double>(t.seconds.count()) + t.fraction;
        }

        bool Path::setModifiedTimePrecise(double mtime)
        {
            if (sameModifiedTime(mtime, getModifiedTimePrecise()))
                return false;

            const double seconds = std::floor(mtime);
            const auto nanoseconds = std::min<long long>(std::llround((mtime - seconds) * 1e9), 999999999);

            std::error_code ec;
            fs::last_write_time(p,
                                fromUnixTime(std::chrono::seconds(static_cast<long long>(seconds)),
                                             std::chrono::nanoseconds(nanoseconds)),
                                ec);
            if (ec)
                throwFsError("Cannot set mtime", p, ec);
            return true;
        }

        bool sameModifiedTime(double stored, double file)
        {
            if (stored == std::floor(stored))
                return std::floor(file) == stored;
            return std::abs(stored - file) < 1e-6;
        }

        std::uintmax_t Path::getSize()
        {
            std::error_code ec;
            const auto size = fs::file_size(p, ec);
            if (ec)
                throwFsError("Cannot stat size", p, ec);
            return size;
        }

        namespace
        {
            // Absolute, normalized, without a trailing separator
            std::string normalizedAbsolute(const fs::path &path)
            {
                std::string s = io::toUtf8(fs::weakly_canonical(fs::absolute(path)));
                if (s.length() > 1 && s.back() == fs::path::preferred_separator)
                    s.pop_back();
                return s;
            }

            // Whether normalized `child` is below normalized `parent` (prefixed by it AND followed
            // by a separator: /foo is not a parent of /foobar)
            bool isBelow(const std::string &parent, const std::string &child)
            {
                return child.size() > parent.size() && child.starts_with(parent) &&
                       (parent.back() == fs::path::preferred_separator ||
                        child[parent.size()] == fs::path::preferred_separator);
            }
        }

        bool Path::hasChildren(const std::vector<std::string> &childPaths)
        {
            try
            {
                const std::string absP = normalizedAbsolute(p);

                for (auto &cp : childPaths)
                {
                    const std::string absC = normalizedAbsolute(io::fromUtf8(cp));

                    // A path is contained within itself (e.g. `ddb add .` from project root).
                    if (absC != absP && !isBelow(absP, absC))
                        return false;
                }

                return true;
            }
            catch (const fs::filesystem_error &e)
            {
                LOGD << e.what();
                throw FSException(e.what(), e.code());
            }
        }

        bool Path::isParentOf(const fs::path &childPath)
        {
            try
            {
                return isBelow(normalizedAbsolute(p), normalizedAbsolute(childPath));
            }
            catch (const fs::filesystem_error &e)
            {
                LOGD << e.what();
                throw FSException(e.what(), e.code());
            }
        }

        bool Path::isAbsolute() const
        {
            return p.is_absolute();
        }

        bool Path::isRelative() const
        {
            return p.is_relative();
        }

        // Counts the number of path components
        // it does NOT normalize the path to account for ".." and "." folders
        int Path::depth()
        {
            int count = 0;
            for (auto const &it : p)
            {
                if (it.c_str()[0] != fs::path::preferred_separator &&
                    it != fs::current_path().root_name())
                    count++;
            }
            return std::max(count - 1, 0);
        }

        Path Path::relativeTo(const fs::path &parent)
        {
            try
            {
                const fs::path absPath = weakly_canonical(absolute(p));
                const fs::path absParent = weakly_canonical(absolute(parent));

                // Special case where parent == path
                if (absPath == absParent)
                {
                    return fs::path("");
                }

                // Handle special cases where root is "/"
                // in this case we return the relative canonical absolute path
                if (parent == parent.root_path() || parent == "/")
                {
                    return absPath.relative_path();
                }

                // What fs::relative() returns, without canonicalizing both paths again
                fs::path relPath = absPath.lexically_relative(absParent);
                if (io::toGenericUtf8(relPath) == ".")
                {
                    return absParent;
                }

                return relPath;
            }
            catch (const fs::filesystem_error &e)
            {
                LOGD << e.what();
                throw FSException(e.what(), e.code());
            }
        }

        Path Path::withoutRoot()
        {
            if (!isAbsolute())
                return Path(p);
            return Path(p.relative_path());
        }

        std::string Path::generic() const
        {
            std::string res = io::toGenericUtf8(p);

            // Remove trailing slash from directory (unless "/")
            if (res.length() > 1 && res[res.length() - 1] == '/')
                res.pop_back();

            return res;
        }

#ifdef _WIN32
        namespace
        {
            // The file name of a module (nullptr: the executable) of any length: GetModuleFileNameW
            // cuts the name to the buffer and returns its size, so the buffer grows until the name
            // fits. Empty when the call fails.
            fs::path moduleFilePath(HMODULE module)
            {
                constexpr DWORD kMaxWideChars = 32768; // the longest path of Windows
                std::wstring name(MAX_PATH, L'\0');
                while (true)
                {
                    const DWORD length = GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size()));
                    if (length == 0)
                        return {};
                    if (length < name.size())
                    {
                        name.resize(length);
                        return fs::path(name);
                    }
                    if (name.size() >= kMaxWideChars)
                        return {};
                    name.resize(name.size() * 2);
                }
            }
        }
#endif

        fs::path getExeFolderPath()
        {
#ifdef WIN32
            return moduleFilePath(nullptr).parent_path();
#elif __APPLE__
            char result[PATH_MAX];
            uint32_t size = sizeof(result);
            if (_NSGetExecutablePath(result, &size) == 0)
            {
                return fromUtf8(result).parent_path();
            }
            return fs::path("");
#else
            char result[PATH_MAX];
            ssize_t count = readlink("/proc/self/exe", result, PATH_MAX);
            return fromUtf8(std::string_view(result, static_cast<size_t>((count > 0) ? count : 0))).parent_path();
#endif
        }

        namespace
        {
            // Any object of this module: its address tells which file the module was loaded from
            const char kModuleAnchor = 0;
        }

        fs::path getLibraryFolderPath()
        {
#ifdef _WIN32
            HMODULE module = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(&kModuleAnchor), &module) == 0)
            {
                LOGD << "GetModuleHandleExW failed, error = " << GetLastError();
                return {};
            }

            const fs::path file = moduleFilePath(module);
            if (file.empty())
            {
                LOGD << "GetModuleFileNameW failed, error = " << GetLastError();
                return {};
            }
            return file.parent_path();
#else
            Dl_info info{};
            if (dladdr(&kModuleAnchor, &info) == 0 || info.dli_fname == nullptr || *info.dli_fname == '\0')
                return {};

            // The loader reports the name it was given, which can be relative or a symlink
            // (a libddb.so linked into /usr/local/lib from a build folder): the tools are
            // next to the file itself
            const fs::path loaded = fromUtf8(info.dli_fname);
            std::error_code ec;
            const fs::path resolved = fs::canonical(loaded, ec);
            return (ec ? fs::absolute(loaded, ec) : resolved).parent_path();
#endif
        }

        fs::path getDataPath(const fs::path &p)
        {
            // Attempt to find a path within the places we would
            // usually look for DATA files.
            if (const auto ddbDataPath = getEnvUtf8("DDB_DATA"))
            {
                const fs::path candidate = fromUtf8(*ddbDataPath) / p;
                if (fs::exists(candidate))
                    return candidate;
            }

            fs::path exePath = getExeFolderPath();
            if (fs::exists(exePath / p))
            {
                return exePath / p;
            }

            fs::path cwd = getCwd();
            if (fs::exists(cwd / "ddb_data" / p))
            {
                return cwd / "ddb_data" / p;
            }

            if (fs::exists(cwd / p))
            {
                return cwd / p;
            }

            if (const fs::path libDir = getLibraryFolderPath(); !libDir.empty() && fs::exists(libDir / p))
            {
                return libDir / p;
            }

#ifndef _WIN32
            // On *nix, check /usr/share /usr/local/share folders
            fs::path usrLocalShare = fs::path("/usr/local/share/ddb");
            if (fs::exists(usrLocalShare / p))
            {
                return usrLocalShare / p;
            }

            fs::path usrShare = fs::path("/usr/share/ddb");
            if (fs::exists(usrShare / p))
            {
                return usrShare / p;
            }

#if __APPLE__
            fs::path hbShare = fs::path("/opt/homebrew/share/ddb");
            if (fs::exists(hbShare / p))
            {
                return hbShare / p;
            }
#endif

#endif

            return "";
        }

        fs::path getCwd()
        {
            // Not _getcwd: it returns the folder in the ANSI code page on Windows
            std::error_code ec;
            fs::path cwd = fs::current_path(ec);
            if (ec)
                throw FSException("Cannot get cwd");
            return cwd;
        }

        std::string bytesToHuman(std::uintmax_t bytes)
        {
            std::ostringstream os;

            const char *suffixes[7];
            suffixes[0] = "B";
            suffixes[1] = "KB";
            suffixes[2] = "MB";
            suffixes[3] = "GB";
            suffixes[4] = "TB";
            suffixes[5] = "PB";
            suffixes[6] = "EB";
            std::uintmax_t s = 0;

            double count = static_cast<double>(bytes);

            while (count >= 1024 && s < 7)
            {
                s++;
                count /= 1024;
            }
            if (count - floor(count) == 0.0)
            {
                os << int(count) << " " << suffixes[s];
            }
            else
            {
                os << std::fixed << std::setprecision(2) << count << " " << suffixes[s];
            }

            return os.str();
        }

        fs::path commonDirPath(const std::vector<fs::path> &paths)
        {
            if (paths.size() == 0)
                return fs::path("");

            // Find smallest path (by number of components)
            fs::path smallest;
            size_t maxComponents = INT_MAX;

            for (auto &p : paths)
            {
                size_t count = componentsCount(p);
                if (count < maxComponents)
                {
                    smallest = p;
                    maxComponents = count;
                }
            }
            size_t matchingComponents = 0;

            while (maxComponents > 0)
            {
                for (size_t i = matchingComponents; i < maxComponents; i++)
                {
                    for (auto it = paths.begin() + 1; it != paths.end(); it++)
                    {
                        if (*std::next(it->begin(), i) != *std::next(smallest.begin(), i))
                        {
                            smallest = smallest.parent_path();
                            maxComponents--;
                            goto breakout; // Break out of two loops. https://xkcd.com/292/
                        }
                    }
                    matchingComponents = i;
                }

                // We're done
                break;

            breakout:;
            }

            fs::path result;
            for (size_t i = 0; i < maxComponents; i++)
            {
                result = result / *std::next(smallest.begin(), i);
            }

            return result;
        }

        size_t componentsCount(const fs::path &p)
        {
            size_t result = 0;
            for (auto it = p.begin(); it != p.end(); it++)
                result++;
            return result;
        }

        fs::path assureFolderExists(const fs::path &d)
        {
            if (!fs::exists(d))
            {
                // Try to create
                createDirectories(d);
                return d;
            }
            else if (fs::is_directory(d))
            {
                return d;
            }
            else
            {
                throw FSException(io::toUtf8(d) + " is not a valid directory (there might be a file with the same name).");
            }
        }

        void createDirectories(const fs::path &d)
        {
            std::error_code e;
            if (!fs::create_directories(d, e))
            {
                // For some reason sometimes this is zero (success)?
                if (e.value() != 0)
                {
                    throw FSException(io::toUtf8(d) + " is not a valid directory (error: " + e.message() + ").", e);
                }
            }
        }

        const int RETRIES = 3;
        const int RETRY_DELAY = 100;

        void assureIsRemoved(const fs::path p)
        {
            if (!fs::exists(p))
                return;

            std::error_code e;
            fs::remove_all(p, e);

            int retries = RETRIES;

            while (e.value() && retries > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(RETRY_DELAY));
                fs::remove_all(p, e);

                if (!e.value())
                    break;
                retries--;
            }

            if (e.value())
            {
                throw FSException(io::toUtf8(p) + " cannot be removed, error: " + e.message());
            }

            if (fs::exists(p))
            {
                throw FSException(io::toUtf8(p) + " cannot be removed after multiple attempts");
            }
        }

        ScopedTempDir::~ScopedTempDir()
        {
            reset();
        }

        ScopedTempDir::ScopedTempDir(ScopedTempDir &&other) noexcept : path_(other.release())
        {
        }

        ScopedTempDir &ScopedTempDir::operator=(ScopedTempDir &&other) noexcept
        {
            if (this != &other)
                reset(other.release());
            return *this;
        }

        ScopedTempDir ScopedTempDir::create(const fs::path &parent, const std::string &prefix)
        {
            ScopedTempDir dir(parent / (prefix + randomString(16)));
            createDirectories(dir.path());
            return dir;
        }

        ScopedTempDir ScopedTempDir::createBeside(const fs::path &folder, const std::string &tag)
        {
            fs::path absolute = fs::absolute(folder.empty() ? fs::path(".") : folder).lexically_normal();
            if (absolute.filename().empty())
                absolute = absolute.parent_path(); // "a/b/" names b
            if (absolute.filename().empty() || absolute == absolute.root_path())
                throw FSException("Cannot create a folder beside " + toUtf8(folder) + ": it has no parent folder");
            return create(absolute.parent_path(), toUtf8(absolute.filename()) + "-" + tag);
        }

        void ScopedTempDir::reset(fs::path p) noexcept
        {
            const fs::path old = std::exchange(path_, std::move(p));
            if (old.empty())
                return;
            // Runs during stack unwinding too: never throw
            try
            {
                std::error_code ec;
                if (fs::exists(old, ec))
                {
                    LOGD << "Removing temporary " << io::toUtf8(old);
                    assureIsRemoved(old);
                }
            }
            catch (const std::exception &e)
            {
                LOGW << "Cannot remove temporary " << io::toUtf8(old) << ": " << e.what();
            }
        }

        fs::path ScopedTempDir::release() noexcept
        {
            return std::exchange(path_, fs::path());
        }

        void copy(const fs::path &from, const fs::path &to)
        {
            std::error_code e;

            fs::copy(from, to, fs::copy_options::overwrite_existing, e);
            if (e.value() != 0)
            {
                throw FSException("Cannot copy " + io::toUtf8(from) + " --> " + io::toUtf8(to) +
                                  " (" + e.message() + ")", e);
            }
        }

        void hardlink(const fs::path &target, const fs::path &linkName)
        {
            std::error_code e;
            fs::create_hard_link(target, linkName, e);
            if (e.value() != 0)
            {
                throw FSException("Cannot create hard link " + io::toUtf8(target) + " --> " + io::toUtf8(linkName) +
                                  " (" + e.message() + ")");
            }
        }

        void hardlinkSafe(const fs::path &target, const fs::path &linkName)
        {
            if (fs::exists(linkName))
                io::remove(linkName);

            try
            {
                io::hardlink(target, linkName);
            }
            catch (const FSException &)
            {
                LOGD << "Falling back hard link to copy for " + io::toUtf8(target) + " --> " + io::toUtf8(linkName);
                io::copy(target, linkName);
            }
        }

        void remove(const fs::path p)
        {
            std::error_code e;
            fs::remove(p, e);
            if (e.value() != 0)
            {
                throw FSException("Cannot remove " + io::toUtf8(p) + " (" + e.message() + ")");
            }
        }

        bool isSamePath(const fs::path &a, const fs::path &b)
        {
            if (a.empty() || b.empty())
                return false;
            std::error_code e;
            if (fs::exists(a, e) && !e && fs::exists(b, e) && !e)
            {
                const bool same = fs::equivalent(a, b, e);
                return same && !e;
            }

            // Lexical form when the file system cannot resolve the path
            const auto canonical = [](const fs::path &p)
            {
                std::error_code e;
                fs::path abs = fs::absolute(p, e);
                if (e)
                    abs = p;
                const fs::path c = fs::weakly_canonical(abs, e);
                return e ? abs.lexically_normal() : c;
            };
            return canonical(a) == canonical(b);
        }

        std::vector<uint8_t> readAllBytes(const fs::path &p)
        {
            std::ifstream in(p, std::ios::binary | std::ios::ate);
            if (!in)
                throw FSException("Cannot open " + io::toUtf8(p));
            const std::streamoff size = in.tellg();
            if (size < 0)
                throw FSException("Cannot read " + io::toUtf8(p));
            std::vector<uint8_t> data(static_cast<size_t>(size));
            in.seekg(0, std::ios::beg);
            if (!in.read(reinterpret_cast<char *>(data.data()), size))
                throw FSException("Cannot read " + io::toUtf8(p));
            return data;
        }

        namespace
        {
            [[noreturn]] void refuseOutputThatIsTheInput(const fs::path &input, const fs::path &output)
            {
                throw InvalidArgsException("The output path " + io::toUtf8(output) +
                                           " is the input file " + io::toUtf8(input) +
                                           ": choose a different output path");
            }

            // Whether something (a file, a folder, a link, also a dangling one) is at p
            bool somethingIsAt(const fs::path &p)
            {
                std::error_code e;
                return fs::exists(fs::symlink_status(p, e)) && !e;
            }

            // The form two paths of the same file share, as isSamePath compares paths that do
            // not exist: absolute, links and "." / ".." resolved; without regard to case where
            // the file systems ignore it by default
            std::string samePathKey(const fs::path &p)
            {
                std::error_code e;
                fs::path abs = fs::absolute(p, e);
                if (e)
                    abs = p;
                const fs::path canonical = fs::weakly_canonical(abs, e);
                std::string key = toGenericUtf8(e ? abs.lexically_normal() : canonical);
#if defined(_WIN32) || defined(__APPLE__)
                key = str::toLowerCopy(key);
#endif
                return key;
            }
        } // namespace

        void assureDistinctOutput(const fs::path &input, const fs::path &output)
        {
            if (isSamePath(input, output))
                refuseOutputThatIsTheInput(input, output);
        }

        void assureReplaceable(const fs::path &output, bool overwrite, const std::vector<fs::path> &inputs)
        {
            // The input first: replacing it is refused even when replacing is asked for
            for (const fs::path &input : inputs)
                assureDistinctOutput(input, output);
            if (!overwrite && somethingIsAt(output))
                throw OutputExistsException(toUtf8(output));
        }

        fs::path fileOutputPath(const std::string &output, std::string_view what)
        {
            const fs::path target = fs::absolute(fromUtf8(output));
            std::error_code e;
            if (!target.has_filename() || fs::is_directory(fs::symlink_status(target, e)))
                throw InvalidArgsException("Not the path of a file for " + std::string(what) + ": " + output);
            return target;
        }

        void assureReplaceable(const std::vector<std::pair<fs::path, fs::path>> &targets, bool overwrite)
        {
            // Keys, not isSamePath on every pair: a folder of thousands of images is checked
            // in one pass. An input is keyed once, however many outputs it has (the tiles of a
            // raster are all paired with it).
            std::unordered_map<std::string, size_t> inputKeys;
            std::unordered_set<fs::path::string_type> keyedInputs;
            std::vector<fs::path> distinctInputs;
            for (size_t i = 0; i < targets.size(); i++)
                if (keyedInputs.insert(targets[i].first.native()).second)
                {
                    distinctInputs.push_back(targets[i].first);
                    inputKeys.emplace(samePathKey(targets[i].first), i);
                }

            std::unordered_map<std::string, size_t> outputKeys;
            for (size_t i = 0; i < targets.size(); i++)
            {
                const auto &[input, output] = targets[i];
                const std::string key = samePathKey(output);
                if (const auto same = inputKeys.find(key); same != inputKeys.end())
                    refuseOutputThatIsTheInput(targets[same->second].first, output);

                // A hard link to an input has a path of its own
                std::error_code e;
                if (somethingIsAt(output) && fs::hard_link_count(output, e) > 1 && !e)
                    for (const fs::path &other : distinctInputs)
                        assureDistinctOutput(other, output);

                const auto [first, added] = outputKeys.emplace(key, i);
                if (!added)
                    throw InvalidArgsException(toUtf8(targets[first->second].first) + " and " + toUtf8(input) +
                                               " would both be written to " + toUtf8(output) +
                                               ": give them different names or write them in separate runs");
            }

            if (overwrite)
                return;
            for (const auto &target : targets)
                if (somethingIsAt(target.second))
                    throw OutputExistsException(toUtf8(target.second));
        }

        bool isAtOrInside(const fs::path &p, const fs::path &folder)
        {
            return isSamePath(p, folder) || Path(folder).isParentOf(p);
        }

        void assureReplaceableFolder(const fs::path &folder, bool overwrite, const std::vector<fs::path> &inputs)
        {
            for (const fs::path &input : inputs)
                if (isAtOrInside(input, folder))
                    throw InvalidArgsException("The output folder " + toUtf8(folder) + " holds the input " +
                                               toUtf8(input) +
                                               ", which replacing the folder would delete: choose another output folder");

            if (overwrite || !somethingIsAt(folder))
                return;
            std::error_code e;
            if (fs::is_directory(folder, e) && fs::is_empty(folder, e) && !e)
                return;
            throw OutputExistsException(toUtf8(folder), true);
        }

        void rename(const fs::path &from, const fs::path &to)
        {
            std::error_code e;
            fs::rename(from, to, e);
            if (e.value() != 0)
            {
                throw FSException("Cannot move " + io::toUtf8(from) + " --> " + io::toUtf8(to) +
                                  " (" + e.message() + ")", e);
            }
        }

        void writeFileAtomic(const fs::path &target, std::string_view content, const std::string &what,
                             bool ownerOnly, const std::string &tempTag)
        {
            const fs::path temporary = concat(target, tempTag + randomString(16));
            try
            {
                std::ofstream out;
                errno = 0;
                out.open(temporary, std::ios::binary | std::ios::trunc);
                const int openError = errno;
                if (!out.is_open())
                    throw FSException("Cannot open " + what + " " + toUtf8(temporary),
                                      std::error_code(openError, std::generic_category()));
#ifndef WIN32
                if (ownerOnly)
                {
                    // Still empty: nothing readable by others exists at any time
                    std::error_code permError;
                    fs::permissions(temporary, fs::perms::owner_read | fs::perms::owner_write,
                                    fs::perm_options::replace, permError);
                    if (permError)
                        throw FSException("Cannot restrict " + what + " " + toUtf8(temporary) + " to its owner (" +
                                              permError.message() + ")",
                                          permError);
                }
#else
                (void)ownerOnly;
#endif
                errno = 0;
                out.write(content.data(), static_cast<std::streamsize>(content.size()));
                out.flush();
                const int writeError = errno;
                if (!out)
                    throw FSException("Cannot write " + what + " " + toUtf8(temporary),
                                      std::error_code(writeError, std::generic_category()));
                errno = 0;
                out.close();
                const int closeError = errno;
                if (out.fail())
                    throw FSException("Cannot close " + what + " " + toUtf8(temporary),
                                      std::error_code(closeError, std::generic_category()));
#ifdef WIN32
                // std::filesystem::rename does not replace an existing file on Windows.
                if (!MoveFileExW(temporary.c_str(), target.c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                {
                    const std::error_code ec(GetLastError(), std::system_category());
                    throw FSException("Cannot replace " + what + ": " + ec.message(), ec);
                }
#else
                io::rename(temporary, target);
#endif
            }
            catch (...)
            {
                std::error_code ignored;
                fs::remove(temporary, ignored);
                throw;
            }
        }

        bool moveOrCopy(const fs::path &from, const fs::path &to)
        {
            std::error_code e;
            const auto links = fs::hard_link_count(from, e);
            if (!e && links == 1)
            {
                fs::rename(from, to, e);
                if (!e)
                    return true;
                LOGD << "Cannot rename " << io::toUtf8(from) << " --> " << io::toUtf8(to) << " (" << e.message()
                     << "), copying it";
            }

            io::copy(from, to);
            io::remove(from);
            return false;
        }

        FileLock::FileLock(const fs::path &p)
        {
            lock(p);
        }

        FileLock::~FileLock()
        {
            unlock();
        }

        namespace
        {
#ifdef _WIN32
            // Blocks until this handle holds an exclusive lock on the file (flock(LOCK_EX)); true
            // when it does
            bool lockExclusive(int fd)
            {
                HANDLE h = (HANDLE)_get_osfhandle(fd);
                if (h == INVALID_HANDLE_VALUE)
                    return false;

                // The whole range from the start: the lock file is empty, and a lock of its size
                // (zero bytes) excludes no one
                OVERLAPPED ol;
                memset(&ol, 0, sizeof ol);
                return LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ol) != 0;
            }

            int openLockFile(const std::string &utf8Path)
            {
                return _wopen(toWide(utf8Path).c_str(), O_CREAT | O_RDWR, 0644);
            }

            int closeLockFile(int fd) { return _close(fd); }
#else
            bool lockExclusive(int fd)
            {
                int r;
                do
                    r = ::flock(fd, LOCK_EX);
                while (r == -1 && errno == EINTR);
                return r == 0;
            }

            int openLockFile(const std::string &utf8Path)
            {
                return ::open(utf8Path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
            }

            int closeLockFile(int fd) { return ::close(fd); }
#endif
        }

        void FileLock::lock(const fs::path &p)
        {
            if (!lockFile.empty())
                throw ddb::AppException("lock() already called");
            lockFile = io::toUtf8(p.parent_path() / p.filename()) + ".lock"; // UTF-8

            fd = openLockFile(lockFile);
            if (fd == -1)
            {
                throw ddb::AppException("Cannot acquire lock " + lockFile);
            }

            // Block
            LOGD << "Acquiring lock " << lockFile;
            if (!lockExclusive(fd))
            {
                closeLockFile(fd);
                fd = -1;
                throw ddb::AppException("Cannot acquire lock " + lockFile);
            }
        }

        void FileLock::unlock()
        {
            if (fd != -1)
            {
                LOGD << "Freeing lock " + lockFile;

                // The file stays: a process that opened it before a removal would lock the old
                // file while the next one creates and locks a new one, and on Windows a file being
                // removed cannot be opened at all
                if (closeLockFile(fd) != 0)
                {
                    LOGD << "Cannot close lock " << lockFile;
                }

                fd = -1;
            }
        }

    }
}

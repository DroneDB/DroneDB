/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef EXCEPTIONS_H
#define EXCEPTIONS_H

#include <stdexcept>
#include <vector>
#include <string>
#include <system_error>

namespace ddb
{

    class AppException : public std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };
    class DBException : public AppException
    {
        using AppException::AppException;
    };
    class SQLException : public DBException
    {
        using DBException::DBException;
    };
    // SQLITE_BUSY / SQLITE_LOCKED: transient contention, safe to retry (see RetryPolicy).
    class DBBusyException : public DBException
    {
        using DBException::DBException;
    };
    class FSException : public AppException
    {
    public:
        using AppException::AppException;
        FSException(const std::string &message, const std::error_code &code) :
            AppException(message), code_(code) {}
        const std::error_code &code() const noexcept { return code_; }
    private:
        std::error_code code_;
    };

    // Only these classified failures can preserve an existing pending build. The C API reports
    // the reason (DDBGetLastErrorReason, c_api_util.h): with DDBERR_EXCEPTION from the 1.x
    // exports (DDBBuild), with DDBERR_RETRYABLE from the ones new in 2.0.
    enum class RetryableBuildReason { LowDiskSpace, NoSpaceOnDevice, IdleTimeout };
    class RetryableBuildException : public AppException
    {
    public:
        RetryableBuildException(const std::string &message, RetryableBuildReason reason) :
            AppException(message), reason_(reason) {}
        RetryableBuildReason reason() const noexcept { return reason_; }
    private:
        RetryableBuildReason reason_;
    };
    class ZipException : public AppException
    {
        using AppException::AppException;
    };
    class TimezoneException : public AppException
    {
        using AppException::AppException;
    };
    class IndexException : public AppException
    {
        using AppException::AppException;
    };
    class InvalidArgsException : public AppException
    {
        using AppException::AppException;
    };
    // A result that would take more bytes than the limit the caller gave (the clip of a point cloud,
    // maxBytes): the same call never succeeds, a call with a larger limit may. Returned as
    // DDBERR_INVALIDARGS with the reason kOutputTooLargeReason (c_api_util.h), so that a host can tell
    // it from the other refusals without reading the message.
    class OutputTooLargeException : public InvalidArgsException
    {
        using InvalidArgsException::InvalidArgsException;
    };
    /**
     * @brief An output that exists, and that the caller did not ask to replace
     * (io::assureReplaceable).
     *
     * The message names the path and the `overwrite` setting of the library. path() and
     * isFolder() let a caller word the refusal its own way (the CLI names --overwrite).
     */
    class OutputExistsException : public AppException
    {
    public:
        explicit OutputExistsException(const std::string &path, bool folder = false) :
            AppException(describe(path, folder) + ": set overwrite to replace it"), path_(path), folder_(folder) {}

        /** The output as the caller named it (UTF-8) */
        const std::string &path() const noexcept { return path_; }
        /** Whether the output is a folder that is replaced whole, and not empty */
        bool isFolder() const noexcept { return folder_; }

        /** "The output <path> already exists", or "The output folder <path> is not empty" */
        static std::string describe(const std::string &path, bool folder)
        {
            return folder ? "The output folder " + path + " is not empty" : "The output " + path + " already exists";
        }

    private:
        std::string path_;
        bool folder_;
    };
    // An invalid argument that every C export returns as DDBERR_INVALIDARGS, also the exports
    // of 1.x (whose other invalid arguments stay DDBERR_EXCEPTION): the caller asked for
    // something that cannot exist, and the same call can never succeed
    class RefusedArgumentException : public InvalidArgsException
    {
        using InvalidArgsException::InvalidArgsException;
    };
    // A dataset path the rules of entry_path.h refuse (outside the dataset, the reserved .ddb
    // folder, ...)
    class InvalidPathException : public RefusedArgumentException
    {
        using RefusedArgumentException::RefusedArgumentException;
    };
    // A raster query asked for a place that has no value: a pixel or an area outside the
    // raster, an area whose pixels are all no data
    class NoRasterDataException : public RefusedArgumentException
    {
        using RefusedArgumentException::RefusedArgumentException;
    };
    // The detection of a stockpile found none where the caller asked for one
    class NoStockpileException : public RefusedArgumentException
    {
        using RefusedArgumentException::RefusedArgumentException;
    };
    // The requested entry is not in the index. The exports added in 2.0 return it as
    // DDBERR_NOTFOUND; the older ones keep returning DDBERR_EXCEPTION.
    class EntryNotFoundException : public AppException {
        using AppException::AppException;
    };
    class GDALException : public AppException
    {
        using AppException::AppException;
    };
    class PDALException : public AppException
    {
        using AppException::AppException;
    };
    class Obj2TilesException : public AppException
    {
    public:
        using AppException::AppException;
        // `reason`: why, in words for the people who use the dataset (no path of the server)
        Obj2TilesException(const std::string &message, std::string reason) :
            AppException(message), reason_(std::move(reason)) {}
        // Why the 3D Tiles were not made, for users; "" when not given
        const std::string &reason() const noexcept { return reason_; }
    private:
        std::string reason_;
    };
    // A helper program (a process libddb talks to over a pipe: metadata-util, the raster helper)
    // cannot be used: it is missing, does not start or speaks another protocol version. Not a
    // problem of the file being indexed, so it is not an item error of ddb add (addErrorCode):
    // the batch stops. Each helper has its own subclass.
    class HelperUnavailableException : public AppException
    {
        using AppException::AppException;
    };
    // The program that reads image metadata (metadata-util) cannot be used
    class MetadataHelperException : public HelperUnavailableException
    {
        using HelperUnavailableException::HelperUnavailableException;
    };
    class NetException : public AppException
    {
        using AppException::AppException;
    };
    class AuthException : public AppException
    {
        using AppException::AppException;
    };
    class JSONException : public AppException
    {
        using AppException::AppException;
    };
    class RegistryException : public AppException
    {
        using AppException::AppException;
    };
    class RegistryNotFoundException : public RegistryException
    {
        using RegistryException::RegistryException;
    };
    class PullRequiredException : public RegistryException
    {
        using RegistryException::RegistryException;
    };
    /**
     * @brief A pull that stopped on conflicts: files changed both in the dataset and in the
     * Registry since the last sync.
     *
     * The pull is not recorded; it ends with --keep-theirs or --keep-ours. Like every other
     * error, it is an exit code of 1 for the CLI.
     */
    class ConflictException : public AppException
    {
        using AppException::AppException;
    };
    class BuildDepMissingException : public AppException
    {
    public:
        explicit BuildDepMissingException(const std::string &message) :
            AppException(message) {}

        BuildDepMissingException(const std::string &message, const std::string &missingDep) :
            AppException(message) {
            missingDependencies.push_back(missingDep);
        }

        BuildDepMissingException(const std::string &message, const std::vector<std::string> &missingDeps) :
            AppException(message), missingDependencies(missingDeps) {}

        // otherPaths: further absolute paths (UTF-8) the builder looked in, any of which would
        // satisfy one of the missing dependencies (an OBJ texture is also looked for in the OBJ's
        // folder)
        BuildDepMissingException(const std::string &message, const std::vector<std::string> &missingDeps,
                                 const std::vector<std::string> &otherPaths) :
            AppException(message), missingDependencies(missingDeps), lookupPaths(otherPaths) {}

        // Names relative to the folder of the source file
        const std::vector<std::string>& getMissingDependencies() const {
            return missingDependencies;
        }

        // Where else the builder looked, besides each name resolved against the folder of the
        // source file; usually empty
        const std::vector<std::string>& getLookupPaths() const {
            return lookupPaths;
        }

    private:
        std::vector<std::string> missingDependencies;
        std::vector<std::string> lookupPaths;
    };
    // The files a build read (its input and the sidecars it reads with it) changed while it ran: the
    // build publishes nothing and the build of the entry (build_dispatch.cpp) starts again from the
    // files as they are. Never leaves the build of an entry.
    class BuildInputsChangedException : public AppException
    {
        using AppException::AppException;
    };
    // A progress callback asked to stop: the C API returns DDBERR_CANCELED from the exports
    // listed as cancellable in DDBGetCapabilities()
    class CanceledException : public AppException
    {
        using AppException::AppException;
    };
    // The work stopped because the library is shutting down (DDBShutdown): DDBERR_SHUTDOWN
    class ShutdownException : public CanceledException
    {
        using CanceledException::CanceledException;
    };

    // Build lock specific exceptions
    class BuildLockException : public AppException
    {
        using AppException::AppException;
    };
    class BuildInProgressException : public BuildLockException
    {
        using BuildLockException::BuildLockException;
    };
    class BuildLockPermissionException : public BuildLockException
    {
        using BuildLockException::BuildLockException;
    };
    class BuildLockDiskFullException : public BuildLockException
    {
        using BuildLockException::BuildLockException;
    };
    class BuildLockDirectoryException : public BuildLockException
    {
        using BuildLockException::BuildLockException;
    };

}
#endif // EXCEPTIONS_H

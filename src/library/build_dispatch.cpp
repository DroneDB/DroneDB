/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Build dispatch: one build attempt of an entry (lock, scratch folder, the
// build of its EntryHandler, publish) and the buildAll/build entry points.

#include "build.h"
#include "randomutil.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "build_internal.h"
#include "build_layout.h"
#include "buildlock.h"
#include "cancellation.h"
#include "dbops.h"
#include "deppath.h"
#include "entry_handler.h"
#include "exceptions.h"
#include "index_sql.h"
#include "mio.h"
#include "process_config.h"
#include "stringutil.h"
#include "raster_cache.h"

namespace ddb {

// Free disk space required on the build scratch filesystem before a build is started: the
// free-disk floor of the process configuration (DDBConfigure "minFreeDiskMb", else
// DDB_MIN_FREE_DISK_MB, else 512 MiB) plus the bytes the caller is about to write there
// (bytesToWrite, 0 when it does not know them); a floor of 0 turns the check off.
void ensureSufficientDiskSpace(const fs::path& dir, std::uintmax_t bytesToWrite) {
    const uint64_t minMb = ProcessConfig::get().minFreeDiskMb();
    if (minMb == 0)
        return;  // explicitly disabled

    std::error_code ec;
    const fs::space_info si = fs::space(dir, ec);
    if (ec)
        return;  // cannot determine free space; do not block the build

    const std::uintmax_t floorBytes =
        static_cast<std::uintmax_t>(minMb) * 1024ULL * 1024ULL;
    // Saturating: the bytes to write come from the header of an archive
    const std::uintmax_t minBytes = bytesToWrite > UINTMAX_MAX - floorBytes
                                        ? UINTMAX_MAX
                                        : floorBytes + bytesToWrite;
    if (si.available < minBytes) {
        constexpr std::uintmax_t MiB = 1024ULL * 1024ULL;
        const std::string detail =
            bytesToWrite == 0 ? std::string()
                              : " (" + std::to_string(bytesToWrite / MiB) + " MB to write plus " +
                                    std::to_string(minMb) + " MB of floor)";
        throw RetryableBuildException(
            "Insufficient free disk space to build: " + std::to_string(si.available / MiB) +
            " MB available, " + std::to_string(minBytes / MiB) + " MB required" + detail +
            " on " + io::toUtf8(dir) +
            ". Free up space or lower minFreeDiskMb (DDBConfigure, DDB_MIN_FREE_DISK_MB).",
            RetryableBuildReason::LowDiskSpace);
    }
}

namespace {

std::function<void()>& missingDependencyHook() {
    static std::function<void()> hook;
    return hook;
}

}  // namespace

void setMissingDependencyHookForTesting(std::function<void()> hook) {
    missingDependencyHook() = std::move(hook);
}

namespace {

// One build attempt of an entry under the lock of its output: the pending marker as the attempt
// found it, the scratch folder, and what to do with both when the attempt ends. run() is the
// attempt; fail() is called from a catch block with whatever it threw.
class BuildAttempt {
  public:
    BuildAttempt(Database* db, const Entry& target, const EntryHandler& handler, const fs::path& baseOutputPath,
                 const fs::path& pendingMarker, const std::string& outputFolder, bool force,
                 const BuildOptions& options)
        : db_(db), target_(target), handler_(handler), baseOutputPath_(baseOutputPath),
          outputFolder_(outputFolder), force_(force), options_(options),
          // Marker snapshot is read after exclusive primary ownership. Mutation waits
          // until serialized Model recovery has finished, so a busy tiles holder leaves
          // the original attempt timestamp untouched.
          pendFile_(pendingMarker),
          tempFolder_(outputFolder + TempFolderInfix + randomString(16)) {}

    void run() {
        try {
            wasPending_ = fs::is_regular_file(pendFile_);
            if (wasPending_) {
                const auto pending = readPendingMarker(pendFile_);
                if (!pending)
                    throw FSException("Cannot read pending marker " + io::toUtf8(pendFile_));
                pendingDependencies_ = pending->missingDependencies;
            }

            // An interrupted publish (Model: 3D Tiles swap) is repaired under the
            // primary lock, before the completeness check.
            handler_.recoverOutput(baseOutputPath_);

            // Recheck primary artifacts after serialized recovery. Success consumes
            // pending work even when the output was already complete before this attempt.
            if (handler_.isComplete(target_, baseOutputPath_, false) && !force_) {
                LOGD << "Build output already exists after acquiring lock, skipping: " << outputFolder_;
                // A process that died after the publish, or a removal that failed then, left
                // the superseded output behind: it is removed here, under the same lock
                removeSupersededOutput();
                io::assureIsRemoved(pendFile_);
                return;
            }

            if (wasPending_)
                restorePending();
            // Both preflight and scratch creation are inside the classified attempt.
            ensureSufficientDiskSpace(baseOutputPath_);
            io::assureFolderExists(io::fromUtf8(tempFolder_));

            // What the handler reports goes through here: the last fraction is kept for "publishing",
            // a build that is not published yet is never at 1 (the 1 of a COG that GDAL finished
            // writing is not the end: the output is made after it), and the fraction the caller gets
            // never goes down: a handler that reports a lower one (a tool that tries again, a part of
            // the work that starts at 0, or the unknown -1 after a known one) gets the last one repeated
            BuildOptions handlerOptions = options_;
            if (options_.progress) {
                handlerOptions.progress = [this](double fraction, std::string_view phase) {
                    double last = lastFraction_.load();
                    if (fraction >= 0.0) {
                        fraction = std::min(fraction, BeforePublishFraction);
                        while (fraction > last && !lastFraction_.compare_exchange_weak(last, fraction)) {
                        }
                    }
                    options_.progress(std::max(fraction, last), phase);
                };
            }

            const BuildContext context{db_,
                                       target_,
                                       db_->rootDirectory() / io::fromUtf8(target_.path),
                                       db_->rootDirectory(),
                                       baseOutputPath_,
                                       io::fromUtf8(outputFolder_),
                                       io::fromUtf8(tempFolder_),
                                       force_,
                                       handlerOptions,
                                       &warnings_};
            // A COG build reports its phases (cog.cpp); the other kinds are done when they are: -1 until then
            options_.reportProgress(-1.0, str::toLowerCopy(handler_.name()));
            handler_.build(context);

            // The output is made at the fraction the build reached, not at 1: a caller that cancels
            // at this report (the C callback does, through the cancel token of the call) stops the
            // build before anything is published, and the 1 comes from the caller, after the publish
            options_.reportProgress(lastFraction_.load(), "publishing");
            cancel::throwIfCanceled();

            publish();
            // Only now, with the new output in place: a failed build keeps the old one
            removeSupersededOutput();
            recordWarnings();

            io::assureIsRemoved(io::fromUtf8(tempFolder_));
            io::assureIsRemoved(pendFile_);
        } catch (const CanceledException&) {
            throw;
        } catch (...) {
            // A step that failed because the build was canceled (GDAL's "User terminated", a
            // killed tool) is the cancellation, never a permanent failure of the input
            cancel::throwIfCanceled();
            throw;
        }
    }

    // Decides what a failed attempt leaves behind and rethrows it (or its classified form): a
    // transient failure keeps the pending marker, a permanent one removes it. Only from a catch.
    [[noreturn]] void fail() {
        try {
            throw;
        } catch (const CanceledException&) {
            // Like a transient failure: a pending build stays pending
            retainPending();
            throw;
        } catch (const BuildDepMissingException& ex) {
            // Deferred success refreshes dependencies relative to the dataset root.
            // Atomic replacement also protects an existing marker if the disk is full.
            // A dependency may land on disk after the builder checked it and before the marker
            // below exists: the add of that file then finds no marker to release.
            // writePendingMarker() checks the disk again after its write (exactly where the
            // builder looked), and the add writes the file before it indexes it and releases, so
            // every interleaving ends with the marker released.
            std::vector<std::string> dependencies;
            for (const auto& dep : ex.getMissingDependencies())
                dependencies.push_back(deppath::toDatasetRelative(target_.path, dep));
            if (const auto& hook = missingDependencyHook())
                hook();
            writePendingMarker(pendFile_, dependencies, {db_->rootDirectory(), {}, ex.getLookupPaths()});
            cleanupTemporary();
            throw;
        } catch (const BuildInProgressException&) {
            // Contention with the tiles holder is not an owned build attempt.
            cleanupTemporary();
            throw;
        } catch (const RetryableBuildException&) {
            retainPending();
            throw;
        } catch (const FSException& ex) {
            if (ex.code() == std::errc::no_space_on_device) {
                retainPending();
                throw RetryableBuildException(ex.what(), RetryableBuildReason::NoSpaceOnDevice);
            }
            discardPending();
            throw;
        } catch (const fs::filesystem_error& ex) {
            if (ex.code() == std::errc::no_space_on_device) {
                retainPending();
                throw RetryableBuildException(ex.what(), RetryableBuildReason::NoSpaceOnDevice);
            }
            discardPending();
            throw AppException(ex.what());
        } catch (const AppException&) {
            discardPending();
            throw;
        } catch (...) {
            // Unknown third-party failures are permanent, never inferred from text.
            discardPending();
            throw AppException("Unknown build error failure for " + target_.path + " (" +
                               io::toUtf8(baseOutputPath_) + ")");
        }
    }

  private:
    // A handler that publishes its own outputs (Vector) skips the standard rename
    void publish() {
        if (!handler_.usesTempFolder())
            return;

        LOGD << "Build complete, moving temp folder to " << outputFolder_;
        if (fs::exists(io::fromUtf8(outputFolder_))) {
            // Rasters of the previous output kept open would block this on Windows
            releaseCachedFiles(io::fromUtf8(outputFolder_));
            io::assureIsRemoved(io::fromUtf8(outputFolder_));
        }

        io::assureFolderExists(io::fromUtf8(outputFolder_).parent_path());
        io::rename(io::fromUtf8(tempFolder_), io::fromUtf8(outputFolder_));
    }

    // The warnings of the output now published replace the ones of the previous build on the
    // entry; best effort, it never fails the build (the output is in place)
    void recordWarnings() const {
        try {
            recordBuildWarnings(db_, target_, warnings_);
        } catch (const std::exception& e) {
            LOGW << "Cannot record the warnings of the build of " << target_.path << ": " << e.what();
        }
    }

    // The legacy output the published one replaces; best effort, it never fails the build
    void removeSupersededOutput() const {
        removeSupersededArtifacts(handler_, baseOutputPath_, filesystemBuildProbe());
    }

    void cleanupTemporary() {
        try {
            io::assureIsRemoved(io::fromUtf8(tempFolder_));
        } catch (const std::exception& cleanupError) {
            LOGW << "Cannot remove build scratch '" << tempFolder_ << "': " << cleanupError.what();
        }
    }

    // Writes back the marker as the attempt found it (with a fresh time). It may await files
    // that arrived since: released then, as in the BuildDepMissingException branch of fail()
    void restorePending() {
        writePendingMarker(pendFile_, pendingDependencies_, {db_->rootDirectory(), {target_.path}, {}});
    }

    void retainPending() {
        if (wasPending_)
            restorePending();
        cleanupTemporary();
    }

    // The failure is permanent: the pending marker goes, with the scratch folder
    void discardPending() {
        io::assureIsRemoved(pendFile_);
        cleanupTemporary();
    }

    Database* db_;
    const Entry& target_;
    const EntryHandler& handler_;
    const fs::path baseOutputPath_;
    const std::string outputFolder_;
    const bool force_;
    const BuildOptions options_;
    const fs::path pendFile_;
    const std::string tempFolder_;
    bool wasPending_ = false;
    std::vector<std::string> pendingDependencies_;
    // What the handler reported about its output
    std::vector<BuildWarning> warnings_;
    // The largest known fraction the handler reported (-1: none), from any thread
    std::atomic<double> lastFraction_{-1.0};
    // What a build reports at most until its output is published
    static constexpr double BeforePublishFraction = 0.999;
};

}  // namespace

void buildInternal(Database* db, const Entry& e, const std::string& outputPath, bool force,
                   const BuildOptions& options) {
    std::string outPath = outputPath;
    if (outPath.empty())
        outPath = io::toUtf8(db->buildDirectory());

    LOGD << "Building entry " << e.path << " type " << entryTypeValue(e.type);
    cancel::throwIfCanceled();

    // The entry whose artifacts are built. Differs from e when e is a sidecar
    // (e.g. a .dbf) that triggers the build of its main file (the .shp): type
    // dispatch, the input path and the output hash must all come from the main file.
    const auto resolved = resolveBuildTarget(db, e);
    if (!resolved) {
        LOGD << "No build needed";
        return;
    }
    const Entry& target = resolved->entry;
    const std::string& subfolder = resolved->subfolder;
    const EntryHandler& handler = *resolved->handler;

    if (resolved->viaDependency) {
        // We need to force the build because this dependency file could add new data
        force = true;

        LOGD << "Triggering build of " << target.path << " because of " << e.path;
    }

    // The build of an entry lives in the folder of its key, and its pending marker is its own
    // (build_layout.h): an entry with the same content, or the same content and another place,
    // neither shares the marker nor, for a georeference-dependent type, the build
    const fs::path baseOutputPath = io::fromUtf8(outPath) / io::fromUtf8(resolved->key);
    const fs::path pendingMarker = pendingMarkerPath(io::fromUtf8(outPath), resolved->key, target.path);
    const std::string outputFolder = io::toUtf8(baseOutputPath / subfolder);

    // A marker of the layout before the build key held for every entry of this content: it is the
    // entry's now, and its twins'
    migrateLegacyPendingMarker(db, io::fromUtf8(outPath), target.hash);

    // Ensure the output directory structure exists before attempting to acquire the lock
    // This prevents BuildLockDirectoryException when multiple processes race to build
    io::assureFolderExists(baseOutputPath);

    // BuildLock excludes other threads of this process as well as other processes
    LOGD << "Acquiring build lock for: " << outputFolder;

    // BuildLock uses kernel-managed advisory locks (Windows: CreateFile no-share +
    // DELETE_ON_CLOSE; Linux: F_OFD_SETLK; macOS/BSD: flock). The kernel releases
    // the lock automatically when the holding process terminates, so orphan lock
    // files left by crashed processes are reclaimed transparently. A
    // BuildInProgressException therefore signals a *legitimately* active build by
    // another process - force=true must not override it, because doing so would
    // corrupt the in-progress output of the other process.
    BuildLock processLock(outputFolder);

    BuildAttempt attempt(db, target, handler, baseOutputPath, pendingMarker, outputFolder, force, options);
    try {
        attempt.run();
    } catch (...) {
        attempt.fail();
    }
}

void buildAll(Database* db, const std::string& outputPath, bool force, const BuildOptions& options) {
    std::string outPath = outputPath;
    if (outPath.empty())
        outPath = io::toUtf8(db->buildDirectory());

    LOGD << "In buildAll('" << outputPath << "')";

    // List all entries of the buildable types in DB
    const std::vector<EntryType> types = buildableEntryTypes();
    if (types.empty()) {
        options.reportProgress(1.0);
        return;
    }
    // The progress of the call is the fraction of the entries done plus the fraction of the one in the build
    size_t total = 0;
    if (options.progress) {
        auto countQ = db->query("SELECT COUNT(*) FROM entries e WHERE e.type IN " + inListSql(types.size()));
        bindEntryTypes(*countQ, 1, types);
        if (countQ->fetch())
            total = static_cast<size_t>(countQ->getInt64(0));
    }

    // The entries as a build of one reads them (getEntry): with their footprints, which the build of
    // a point cloud reads
    auto q = db->query(selectEntries(EntryColumns::Geometries) + " WHERE e.type IN " + inListSql(types.size()));
    bindEntryTypes(*q, 1, types);

    size_t done = 0;
    while (q->fetch()) {
        Entry e;
        readEntry(*q, EntryColumns::Geometries, e);

        // Call build on each of them; a canceled call stops before the next one
        cancel::throwIfCanceled();
        const double begin = total > 0 ? static_cast<double>(done) / static_cast<double>(total) : 0.0;
        const double end = total > 0 ? static_cast<double>(done + 1) / static_cast<double>(total) : 1.0;
        try {
            buildInternal(db, e, outPath, force, options.forSlice(begin, end));
        } catch (const CanceledException&) {
            throw;
        } catch (const AppException& err) {
            LOGD << "Cannot build " << e.path << ": " << err.what();
        }
        done++;
        options.reportProgress(end);
    }
    options.reportProgress(1.0);
}

void build(Database* db, const std::string& path, const std::string& outputPath, bool force,
           const BuildOptions& options) {
    LOGD << "In build('" << path << "','" << outputPath << "')";

    const auto e = getEntry(db, path);
    if (!e)
        throw InvalidArgsException(path + " is not a valid path in the database.");

    buildInternal(db, *e, outputPath, force, options);
    options.reportProgress(1.0);
}

}  // namespace ddb

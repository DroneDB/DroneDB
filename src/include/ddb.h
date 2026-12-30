/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef DDB_H
#define DDB_H

#include "ddb_export.h"
#include "ddb_version.h"
#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

/* ddb.h is valid C11 as well as C++: tests/unit/c11_header.c includes it with -std=c11
 * -pedantic -Werror (MSVC: /std:c11 /W4 /WX). No default arguments, (void) for an empty
 * parameter list, bool from <stdbool.h> (1 byte: marshal it as U1), typedef'd types. */

#ifdef __cplusplus
#define DDB_STATIC_ASSERT(condition, message) static_assert(condition, message)
extern "C"
{
#else
#define DDB_STATIC_ASSERT(condition, message) _Static_assert(condition, message)
#endif

#define DDB_LOG_ENV "DDB_LOG"
#define DDB_DEBUG_ENV "DDB_DEBUG"

#define DDB_FOLDER ".ddb"

/* Version. The library, its C ABI and the release have ONE version, the "version" of
 * package.json (semver): ddb_version.h, generated from it, defines DDB_VERSION_MAJOR/MINOR/PATCH
 * and DDB_VERSION_STRING, and DDB_ABI_MAJOR/DDB_ABI_MINOR, which are the MAJOR and the MINOR of
 * that version (the PATCH never changes the ABI). ddb_version.h is installed and published next
 * to this header.
 *
 * The MINOR grows with every additive change (a new export, a new error code, a new field in a
 * JSON output); the MAJOR grows when an export is removed or changes its signature or meaning.
 * The exported DDB* symbols are listed in ddb.symbols, next to this header. scripts/check-abi.py
 * (CI) fails when the library exports a different list, a removed export without a MAJOR bump
 * since the previous release, or a new one without a MINOR (or MAJOR) bump. The list cannot see
 * a changed signature or meaning: that MAJOR bump is up to the author and the review.
 * A caller checks DDBGetAbiVersion() against the version it was built for: the same MAJOR and a
 * MINOR at least as large. (ddb_version.h is included above.) */

    /* Error codes. A new code is also listed in DDBGetCapabilities() (kErrorCodes, ddb.cpp).
     * Every code but DDBERR_NONE comes with a message (DDBGetLastError). An export returns the
     * codes its documentation names, DDBERR_NONE and DDBERR_EXCEPTION. In 2.0 the exports
     * that existed in 1.x keep the codes they always returned: an invalid argument and a
     * retryable failure are DDBERR_EXCEPTION there; DDBERR_INVALIDARGS and DDBERR_RETRYABLE are
     * returned by the exports added in 2.0 only, with two exceptions: an entry path that the
     * path rules refuse is DDBERR_INVALIDARGS in every export (see "Entry paths"), and so is a
     * formula that does not exist or that the raster cannot compute ("Unknown formula: X",
     * "Requires bands: RN": DDBGetRasterMetadata, DDBMemoryTileEx, DDBExportRaster,
     * DDBExportRaster2; not yet the thumbnails). Every export but the exempt ones (see
     * DDBShutdown) returns DDBERR_SHUTDOWN once DDBShutdown started, and DDBERR_CANCELED when
     * the caller set a cancel token on the thread (DDBSetThreadCancelToken) and canceled it. */
    typedef enum DDBErr
    {
        DDBERR_NONE = 0,            // No error
        DDBERR_EXCEPTION = 1,       // Generic app exception
        DDBERR_BUILDDEPMISSING = 2, // Build skipped: dependency missing
        DDBERR_BUILDINPROGRESS = 3, // Build skipped: another process holds the lock
        DDBERR_CANCELED = 4,        // Canceled by the progress callback, or by a cancel token (new in 2.0)
        DDBERR_BUSY = 5,            // Transient DB contention (SQLITE_BUSY/LOCKED); safe to retry
        DDBERR_NOTFOUND = 6,        // The requested entry does not exist
        DDBERR_INVALIDARGS = 7,     // An argument is invalid: fix the call, do not retry (new in 2.0)
        DDBERR_RETRYABLE = 8,       // A transient failure (DDBGetLastErrorReason): retry later (new in 2.0)
        DDBERR_SHUTDOWN = 9         // The library is shut down (DDBShutdown): no call is accepted (new in 2.0)
    } DDBErr;

    DDB_STATIC_ASSERT(sizeof(bool) == 1, "bool is 1 byte (marshal it as U1)");
    DDB_STATIC_ASSERT(sizeof(DDBErr) == 4, "DDBErr is 4 bytes");

    /** Progress callback for long-running operations.
     * @param fraction progress in [0,1], or -1 for indeterminate
     * @param phase short label of the current phase (may be NULL)
     * @param userData opaque pointer passed through from the caller
     * @return 0 to continue, non-zero to request cancellation */
    typedef int (*DDBProgressCallback)(double fraction, const char *phase, void *userData);

    /* The last error belongs to the calling thread. Every call clears it on entry and
     * sets it when it returns a code other than DDBERR_NONE, except the accessors that never
     * touch it: DDBGetLastError, DDBGetLastErrorReason, DDBGetVersion, DDBGetAbiVersion,
     * DDBGetCapabilities, DDBFree, DDBVSIFree and DDBFreeCancelToken. Read it on the thread that made the failing
     * call, before any other libddb call on that thread (no await or thread hop in between).
     * Outputs are written only on DDBERR_NONE: on another code an output pointer is left
     * untouched (or set to NULL). */

    /** The message of the last failed call on this thread, whole (UTF-8): never NULL, "" when
     * the last call succeeded. The string is owned by the library and stays valid until the
     * next libddb call on the same thread. */
    DDB_DLL const char *DDBGetLastError(void);

    /** The machine-readable reason of the last failed call on this thread, next to its message
     * (new in 2.0): never NULL, "" when the failure has no reason or the last call succeeded.
     * Valid like DDBGetLastError(). A reason is a stable camelCase name; names are only ever
     * added (DDBGetCapabilities() lists them as "errorReasons"), so treat an unknown one like "".
     * Defined today, for a transient failure (the disk or a tool, not the input) after which the
     * same call can succeed later:
     *   "lowDiskSpace"     free disk space fell below the build budget
     *   "noSpaceOnDevice"  a write failed because the disk is full
     *   "idleTimeout"      an external tool stopped producing output and was stopped
     * An export added in 2.0 returns DDBERR_RETRYABLE for them; an older export (DDBBuild)
     * returns DDBERR_EXCEPTION with the same reason.
     * For a file that is there and readable but whose content its readers cannot decode as its
     * type (a text file named x.jpg, an empty .png), with DDBERR_EXCEPTION (new in 2.16.2): the
     * same call fails the same way until the file changes, and the message names the file by its
     * name, not by a path of the server:
     *   "invalidContent"   the file's content is not what its name says (the thumbnails and the
     *                      raster info and metadata report it; a file that cannot be read at all,
     *                      missing or without permission, keeps its error and has no reason) */
    DDB_DLL const char *DDBGetLastErrorReason(void);

    /** @deprecated since 2.0: libddb sets and clears the last error itself. Replaces the last
     * error message of this thread with err (NULL clears it) and clears the reason. */
    DDB_DLL void DDBSetLastError(const char *err);

    /** This must be called as the very first function of every DDB process/program, before any
     * other call but the exempt accessors. A failed initialization is final: this and every
     * later call return DDBERR_EXCEPTION with its message (new in 2.0; returned void before).
     * @param verbose whether the program should output its debug and trace log messages to
     *                stderr (the console of the log; stdout is for the output of the commands)
     * @return DDBERR_NONE on success, DDBERR_EXCEPTION when the initialization failed */
    DDB_DLL DDBErr DDBRegisterProcess(bool verbose);

    /** Get library version */
    DDB_DLL const char *DDBGetVersion(void);

    /** ABI version of the loaded library: (DDB_ABI_MAJOR << 16) | DDB_ABI_MINOR.
     * Callable at any time, before DDBRegisterProcess too; it never changes DDBGetLastError().
     * ABI 2.4 (libddb 2.4.0) is the ABI after 2.0: every export, field and JSON member documented as new in 2.4
     * is missing from a 2.0 library, so a host checks DDBGetAbiVersion() for 2.4 (0x00020004) before it calls
     * them or sets them, and the DDBGetCapabilities() "symbols" tell which exports the library has. ABI 2.5
     * (libddb 2.5.0) adds DDBMemoryTileEx3, DDBRenderRasterRegionEx2 and DDBRenderRasterIndexEx (0x00020005).
     * ABI 2.6 (libddb 2.6.0, 0x00020006) adds no export: the DDBConfigure setting "artefactCacheMb".
     * ABI 2.7 (libddb 2.7.0, 0x00020007) adds no export: the renders, reads and operations of rasters through
     * ddb-tilers and the raster helper (protocol 1.3).
     * ABI 2.8 (libddb 2.8.0, 0x00020008) adds no export: point clouds in any CRS (the raster helper of
     * protocol 1.4, the "crsStatus" property of a point cloud entry, the "crs" of the pointcloud.copc
     * artifact).
     * ABI 2.9 (libddb 2.9.0, 0x00020009) adds DDBRescanEx2: the rescan of the entries a list of paths names.
     * ABI 2.10 (libddb 2.10.0, 0x0002000A) adds DDBFindCoverage: the images whose footprint covers a geometry.
     * ABI 2.11 (libddb 2.11.0, 0x0002000B) adds DDBBuildRasterStatistics: the statistics of the COG of a built
     * GeoRaster written next to it, the "statistics" member of the raster.cog artifact, and the formulas, colormaps
     * and bands of a raster in DDBGetRasterInfo.
     * ABI 2.12 (libddb 2.12.0, 0x0002000C) adds DDBGetRasterValueInfoEx2: the value info of the file of an entry,
     * with the statistics its COG build counted in the uploaded file (the "sourceStatistics" member of the
     * raster.cog artifact, which DDBBuildRasterStatistics also writes).
     * ABI 2.13 (libddb 2.13.0, 0x0002000D) adds DDBCleanupCache: the removal of what the cache and the temporary
     * folder kept past an age. libddb keeps no artefact cache any more (the setting "artefactCacheMb" is
     * retired), and the raster helper it needs speaks protocol 1.6.
     * ABI 2.14 (libddb 2.14.0, 0x0002000E) adds no export: the properties "cameraRollAxis", "bandName" and
     * "centralWavelength" of a photo, whose footprint is what the corners of the image see on flat ground.
     * ABI 2.15 (libddb 2.15.0, 0x0002000F) adds no export: DDBBuildEx2 reports the phase "model" of a model build
     * with a fraction that never goes down.
     * ABI 2.16 (libddb 2.16.0, 0x00020010) adds no export: the rescans are cancellable, and the statistics count only
     * the pixels a raster shows fully opaque.
     * ABI 2.17 (libddb 2.17.0, 0x00020011) adds DDBClipPointCloud: the points of a built point cloud inside or
     * outside oriented boxes, written as a LAZ file, and the reason "outputTooLarge".
     * ABI 2.18 (libddb 2.18.0, 0x00020012) adds no export: the artifact role "vector.dxf", the properties "is3d" and
     * "crs.metresPerUnit" of a CAD drawing, the text column and tile attribute "OGR_STYLE" of its builds, and the rule
     * that a DXF without a CRS is read as lon/lat only when it is an ASCII DXF without a unit of its own.
     * ABI 2.19 (libddb 2.19.0, 0x00020013) adds no export: the "warningCode" values "xmp-damaged" (the XMP packet of
     * a photo cannot be parsed as it is: the fields that could be read from it are used where they are numbers, and a
     * GeoImage without them gets no footprint) and "metadata-unreadable" (the metadata of a JPEG, DNG, PNG, GIF or WebP
     * file could not be read), and metadata-util protocol 1.1, which libddb requires.
     * ABI 2.20 (libddb 2.20.0, 0x00020014) adds no export: the triangles and bounds of a model are read without
     * loading it, a glTF is converted to OBJ by the gdal-util operation "convertModel" (protocol 1.7) in a process of
     * its own, and the 3D Tiles of a model are built by Obj2Tiles 1.13.0 with levels of detail of one size (an octree
     * of one division, --lod-ratio 0.25).
     * ABI 2.21 (libddb 2.21.0, 0x00020015) adds DDBPreviewRasterCrs, DDBSuggestRasterCrs and DDBSetRasterCrs: where
     * rasters would be on the earth under a coordinate system a user asks for, the coordinate systems a raster
     * without one may have, and the change of the coordinate system of a GeoTIFF, by the raster helper operations
     * "crsProbe" and "setCrs" (protocol 1.8).
     * ABI 2.22 (libddb 2.22.0, 0x00020016) adds no export: a video with flight data is a GeoVideo, whose build makes
     * the artifact "video.track", the "warningCode" values "video-not-read" and "video-telemetry-unreadable", and the
     * gdal-util operation "track" (protocol 1.10), which libddb requires. */
    DDB_DLL uint32_t DDBGetAbiVersion(void);

    /** What the loaded library supports, as a JSON object:
     *   "abi"          {"major": DDB_ABI_MAJOR, "minor": DDB_ABI_MINOR}
     *   "version"      DDBGetVersion()
     *   "errorCodes"   every DDBErr code by name without the prefix: {"NONE": 0, "EXCEPTION": 1, ...}
     *   "errorReasons" every reason DDBGetLastErrorReason() returns, sorted
     *   "cancellable"  the exports whose work checks a cancel token (DDBSetThreadCancelToken)
     *                  while it runs, and stops with DDBERR_CANCELED when it is canceled;
     *                  DDBExportRaster2, DDBExportSplatTrainingData, DDBBuildEx2 (new in 2.4) and
     *                  DDBClipPointCloud (new in 2.17) also stop when their DDBProgressCallback asks to
     *   "symbols"      every exported DDB* function, sorted (ddb.symbols)
     * Fields are only ever added. The string is built once and owned by the library: it stays
     * valid for the life of the process and is the same pointer on every call and every thread;
     * do not free it. Callable at any time, before DDBRegisterProcess too; it never changes
     * DDBGetLastError().
     * @return the JSON, or NULL only if the process ran out of memory while building it */
    DDB_DLL const char *DDBGetCapabilities(void);

    /* Process configuration (new in 2.0). One set of settings for the whole process,
     * which a host sets with DDBConfigure and reads back with DDBGetEffectiveConfig. Each setting
     * takes, by precedence: the DDBConfigure value, else its environment variable, else the
     * built-in default. An environment variable that is not a valid value is ignored.
     *
     *   "cpuPoolSize"    integer 0..4096, env DDB_CPU_POOL_SIZE, default cores - 1.
     *                    The process-wide CPU token pool: the worker threads libddb may run at
     *                    once beside the calling threads, across every call (parallel indexing,
     *                    GDAL NUM_THREADS, the threads of ddb-tilers, of a COPC build, the cores
     *                    given to Obj2Tiles). A calling thread always works and never needs a
     *                    token; a section gets the tokens that are free and never waits for one,
     *                    so 0 runs every call on its calling thread only. The calls a host runs
     *                    at once plus cpuPoolSize bound libddb's busy CPU threads.
     *   "ioThreads"      integer 1..256, env DDB_IO_THREADS, default 4.
     *                    The threads of one disk-bound section (hashing the files of a delta,
     *                    deleting build folders); they take no CPU token.
     *   "minFreeDiskMb"  integer 0..10^13, env DDB_MIN_FREE_DISK_MB, default 512.
     *                    The free space in MiB a build or a copy of build artifacts needs on the
     *                    volume it writes to; below it the call fails with the reason
     *                    "lowDiskSpace". 0 turns the check off.
     *   "gdalCacheMb"    integer 16..1048576, env DDB_GDAL_CACHE_MB, default 1024.
     *                    The size in MiB of GDAL's block cache, which the whole process shares
     *                    (tiles, renders, thumbnails, statistics, builds). Set with DDBConfigure
     *                    it is the size of the cache, at once, raising or lowering GDAL's own
     *                    default (5% of the RAM; a GDAL_CACHEMAX set explicitly does not matter).
     *                    From the environment variable or the default it is an upper
     *                    bound only: DDBRegisterProcess lowers GDAL's cache to it, never raises
     *                    it, and leaves a GDAL_CACHEMAX set explicitly alone. Put back to null,
     *                    the cache GDAL had before DDBConfigure is restored and bounded again.
     *   "artefactCacheMb" integer 0..10^13, env DDB_ARTEFACT_CACHE_MB, default 0. Retired in 2.13:
     *                    accepted, checked and reported, and does nothing. libddb keeps no artefact
     *                    cache: it reads in place the GeoTIFFs of users that ddb-tilers reads whole,
     *                    and any other raster through a copy that lives as long as its reader.
     *   "cacheDir"       absolute folder path (UTF-8), default the profile folder: DDB_HOME/.ddb
     *                    when DDB_HOME is set (source "environment"), else the home folder's .ddb.
     *                    Where libddb caches thumbnails, tiles, index templates and DSM tiles
     *                    (created when first needed). The registry credentials of the ddb command
     *                    line stay in the profile folder.
     *
     * The per-section thread counts DDB_INDEX_THREADS, DDB_BUILD_THREADS and DDB_OBJ2TILES_MAX_CORES
     * (environment or GDAL config options) stay what a section asks for; the CPU pool decides how many
     * of them run. The renders of a region run on the pool of ddb-tilers, before its bulk work. */

    /** Changes settings of the process configuration (see above). Callable at any time, from any
     * thread, before DDBRegisterProcess too and concurrently with any other call (until
     * DDBShutdown); a host
     * normally calls it once, before DDBRegisterProcess. A change applies to the work that reads
     * the setting after this call returned: a parallel section that is running keeps the tokens
     * it holds (after the pool shrank, given-back tokens are handed out again only below the new
     * size), a call that is running keeps the cache folder it opened, and files in a previous
     * cache folder are neither moved nor deleted.
     * @param configJson a JSON object with the settings to change, by name: a value sets the
     *                   setting, null puts it back to its environment variable or default;
     *                   settings not named keep their value. "{}" changes nothing.
     * @return DDBERR_NONE; DDBERR_INVALIDARGS when configJson is NULL, not a JSON object, names an
     *         unknown setting or has an invalid value (see DDBGetLastError). An invalid call
     *         changes nothing: every member is checked before any is applied. An unknown name
     *         is an error, not ignored, so a misspelled budget never goes unnoticed; a host
     *         finds the names a library knows in DDBGetEffectiveConfig's "settings". */
    DDB_DLL DDBErr DDBConfigure(const char *configJson);

    /** The process configuration in effect (see above), as a JSON object:
     *   "settings"         every setting by name, with its value (an object DDBConfigure accepts)
     *   "sources"          every setting by name: "configure", "environment" or "default"
     *   "hardwareThreads"  the cores libddb sees (at least 1)
     * Fields and settings are only ever added. Callable at any time, like DDBConfigure.
     * @param output pointer to C-string where to store the JSON (free with DDBFree)
     * @return DDBERR_NONE; DDBERR_INVALIDARGS when output is NULL; DDBERR_EXCEPTION when the
     *         default cache folder cannot be found (no DDB_HOME, HOME or USERPROFILE) */
    DDB_DLL DDBErr DDBGetEffectiveConfig(char **output);

    /** Removes what libddb's cache (the "cacheDir" setting) and the temporary folder of the system kept past
     * an age, by the last change of each entry (new in 2.13). A host runs it now and then (the Registry, once a
     * day); a tile request also runs it with the default ages, one in a thousand.
     *   "tiles"     the folders of rendered tiles, level by level (default 5 days)
     *   "downloads" the copies of remote rasters a tile request downloaded (default 7 days)
     *   "dsm"       the elevation tiles of the DSM service (default 30 days)
     *   "requests"  the folders of requests to the raster helper that no request of this process holds, and
     *   "temp"      libddb's folders in the temporary folder: what a crash left (default 2 days)
     *   "artefacts" the artefact cache of an earlier version, whatever its age
     * Entries that vanish meanwhile are skipped; one that cannot be removed (a reader holds it on Windows)
     * stays for the next time. Cancellable between entries.
     * @param optionsJson NULL or "" for the defaults, or a JSON object of "tileDays", "downloadDays",
     *        "dsmDays", "tempDays" (whole numbers from 0 to 36500) and "dryRun" (true: count, remove nothing)
     * @param output pointer to C-string where to store the JSON (free with DDBFree):
     *        {"dryRun": bool, "kinds": {kind: {"entries": n, "bytes": n}}}, every kind above
     * @return DDBERR_NONE; DDBERR_INVALIDARGS for bad options or a NULL output; DDBERR_CANCELED
     * Changed in 2.13.1: "temp" also counts the temporary files the GDAL COG driver of earlier versions left
     * in the temporary folder when a COG build was stopped (cog.tif_<pid>_<counter>, about the size of the COG). */
    DDB_DLL DDBErr DDBCleanupCache(const char *optionsJson, char **output);

    /* Shutdown (new in 2.0). A host calls DDBShutdown once, when it stops (after it
     * stopped sending work), so that the index files are left whole and the log is written out
     * before the process exits. The library has three states:
     *   running        every call works;
     *   shutting down  DDBShutdown started: every call but the exempt ones returns
     *                  DDBERR_SHUTDOWN without running (DDBRegisterProcess and DDBConfigure
     *                  too), and the calls in flight are asked to stop: they return
     *                  DDBERR_SHUTDOWN, or finish;
     *   shut down      no call is in flight any more and the teardown ran.
     * The exempt calls work in every state: DDBGetLastError, DDBGetLastErrorReason,
     * DDBGetVersion, DDBGetAbiVersion, DDBGetCapabilities, DDBFree, DDBVSIFree and
     * DDBFreeCancelToken; DDBCancel works too (it is not counted in flight). There is no
     * way back to running: the process exits after it. Without DDBShutdown, the exit-time
     * checkpoint of the idle index connections stays the fallback. */

    /** Shuts the library down: refuses new calls (DDBERR_SHUTDOWN), waits up to timeoutMs for
     * the calls in flight on other threads to return, then runs a TRUNCATE checkpoint on every
     * pooled index connection and closes them, closes the cached rasters, unregisters the log
     * callback (DDBSetLogCallback) and flushes the log.
     * Idempotent: once shut down it returns DDBERR_NONE at once; concurrent calls wait for each
     * other within their timeouts. Never counted in flight itself; callable from any thread,
     * but not from inside a libddb call or callback.
     * @param timeoutMs how long to wait for the calls in flight, in milliseconds; < 0 waits
     *                  without a limit, 0 does not wait
     * @return DDBERR_NONE when the library is shut down;
     *         DDBERR_BUSY when calls were still running after timeoutMs: the library is shutting
     *         down (new calls are refused, the log callback is unregistered, so what those calls
     *         still log goes to stderr, and the log is flushed) but the connections and rasters
     *         are left open for the calls still running; a later DDBShutdown finishes the
     *         shutdown, and at exit the exit-time checkpoint covers the idle connections;
     *         DDBERR_INVALIDARGS when called from inside a libddb call (a progress callback) or
     *         from the log callback;
     *         DDBERR_EXCEPTION when a teardown step failed (see DDBGetLastError): the library is
     *         shut down all the same */
    DDB_DLL DDBErr DDBShutdown(int timeoutMs);

    /* Cancellation (new in 2.0). A cancel token stops the work of the calls made for
     * it, without a new variant of every export:
     *   1. DDBCreateCancelToken creates a token (one per request or job);
     *   2. DDBSetThreadCancelToken(token) on the thread that makes the call, right before it: the
     *      next call on that thread works for the token, and when that call returns the thread
     *      has no token again (set it before every call that should be cancellable);
     *   3. DDBCancel(token), from any thread at any time: the call stops at its next
     *      checkpoint and returns DDBERR_CANCELED, with a message; or it completes;
     *   4. DDBFreeCancelToken(token) when the host no longer needs it, even while a call that
     *      uses it is still running (the library keeps its own references).
     * A token is canceled for good. The checkpoints: every item of a parallel section, the GDAL
     * progress of warps, translations, statistics and raster reads, SQLite statements, and
     * external tools (killed). DDBGetCapabilities() lists as "cancellable" the exports whose
     * work checks a token while it runs; any export may return DDBERR_CANCELED when a token is
     * set and canceled, and no export returns it without one (but DDBExportRaster2,
     * DDBExportSplatTrainingData, DDBBuildEx2 and DDBClipPointCloud, through their progress callback). DDBShutdown stops the work of every thread the same way, with
     * DDBERR_SHUTDOWN.
     * The cancellable exports are the render, tile and thumbnail paths, the exports of rasters
     * (export, mask, statistics and metadata, point and area values, profile, volume, stockpiles,
     * contours), the training data of a splat (DDBExportSplatTrainingData) and its .spz
     * export (DDBExportSplatSpz), the clip of a point cloud (DDBClipPointCloud), DDBBuild, DDBBuildEx, DDBBuildEx2 (new in 2.4),
     * DDBComputeDeltaLocals, DDBApplyDelta(Ex) and the rescans (DDBRescan, DDBRescanEx, DDBRescanEx2).
     * A canceled call leaves no half result: a raster output file is deleted, DDBApplyDelta changes
     * the dataset whole or not at all (see there), and a rescan writes no entry after the cancel
     * (see DDBRescanEx2). */

    /** An opaque cancel token */
    typedef struct DDBCancelToken DDBCancelToken;

    /** Creates a cancel token, not canceled.
     * @param token where to store the token (free it with DDBFreeCancelToken)
     * @return DDBERR_NONE; DDBERR_INVALIDARGS when token is NULL */
    DDB_DLL DDBErr DDBCreateCancelToken(DDBCancelToken **token);

    /** Cancels a token: the calls working for it stop at their next checkpoint. Callable from
     * any thread, also from a callback and in every state of the library (while it shuts down
     * too); canceling a canceled token does nothing.
     * @return DDBERR_NONE; DDBERR_INVALIDARGS when token is NULL */
    DDB_DLL DDBErr DDBCancel(DDBCancelToken *token);

    /** Frees the caller's token (NULL does nothing). Calls that use it keep working with it
     * until they return. Like DDBFree it works in every state and never changes
     * DDBGetLastError(). Always DDBERR_NONE. */
    DDB_DLL DDBErr DDBFreeCancelToken(DDBCancelToken *token);

    /** Sets the token the next call on this thread works for (NULL: none), until that call
     * returns. The thread keeps a reference while it is set.
     * @return DDBERR_NONE */
    DDB_DLL DDBErr DDBSetThreadCancelToken(DDBCancelToken *token);

    /* Logging (new in 2.0). A host receives libddb's log records and GDAL's messages
     * in one callback, each with the operation id it set on the thread that made the call, and
     * maps them to its own logger. Without a callback the records go to stderr, like GDAL's
     * messages; stdout carries only the output of the CLI commands. While a callback is
     * registered the records no longer go to stderr; the DDB_LOG file keeps them too.
     *
     * Threading: the callback is called on the thread that logs: the thread of the call, a
     * worker of the call's parallel sections (with the call's operation id), or a thread of
     * GDAL's own (operation id 0). It may run on several threads at once: make it thread-safe,
     * quick, and never let an exception or a longjmp leave it. It must not call libddb (but the
     * exempt accessors): libddb may hold a lock while it logs. What libddb logs on a thread
     * while that thread runs the callback is dropped. DDBSetLogCallback and DDBShutdown called
     * from the callback return DDBERR_INVALIDARGS.
     *
     * Levels: a record below the process log level is not produced at all. That level is set by
     * DDBRegisterProcess: INFO, TRACE when verbose (or DDB_DEBUG/DDB_LOG is set), and the
     * minLevel of a callback registered before DDBRegisterProcess; register the callback first
     * to receive DEBUG and TRACE records without a verbose stderr. */

    /** Log levels, in increasing severity (the order of .NET's LogLevel and Serilog's) */
    typedef enum DDBLogLevel
    {
        DDB_LOG_TRACE = 0,
        DDB_LOG_DEBUG = 1,
        DDB_LOG_INFO = 2,
        DDB_LOG_WARNING = 3,
        DDB_LOG_ERROR = 4,
        DDB_LOG_FATAL = 5
    } DDBLogLevel;

    /** The log callback (the platform's default C calling convention, like DDBProgressCallback).
     * @param level a DDBLogLevel
     * @param message the text, UTF-8, never NULL; valid during the call only
     * @param source "ddb" for libddb's records, "gdal" for GDAL's messages (more may be added)
     * @param opId the operation id of the thread (DDBSetThreadOperation), 0 for none
     * @param userData the pointer given to DDBSetLogCallback */
    typedef void (*DDBLogCallback)(int level, const char *message, const char *source, uint64_t opId,
                                   void *userData);

    /** Registers the log callback for the records of minLevel and above, replacing the previous
     * one; NULL unregisters it (the records go to stderr again). Callable before
     * DDBRegisterProcess (see the levels above). When it returns, the previous callback is not
     * called any more: it waits for the threads still inside it. DDBShutdown unregisters it;
     * at process exit libddb disables it before its exit-time handlers run.
     * @param callback the callback, or NULL
     * @param minLevel a DDBLogLevel (ignored when callback is NULL)
     * @param userData passed to every call of callback
     * @return DDBERR_NONE; DDBERR_INVALIDARGS when minLevel is not a DDBLogLevel or when called
     *         from inside the callback */
    DDB_DLL DDBErr DDBSetLogCallback(DDBLogCallback callback, int minLevel, void *userData);

    /** Sets the operation id the next call on this thread logs with (0: none), until that call
     * returns, like DDBSetThreadCancelToken: the host maps it to its request or job.
     * @return DDBERR_NONE */
    DDB_DLL DDBErr DDBSetThreadOperation(uint64_t opId);

    /** Normalize a dataset-relative entry path, or reject it, with libddb's path rules
     * (entry_path.h; golden vectors in tests/contract/vectors/entry-paths.json):
     * '/' and '\' both separate segments; empty and "." segments are dropped; the result uses '/'
     * with no leading or trailing separator. Names are compared byte for byte, without Unicode
     * normalization. ".ddb" is reserved as a segment at any depth, as is its NTFS short name
     * ("ddb~" and digits, e.g. "DDB~1").
     * The rejection codes, checked in this order: "empty" (""), "nul" (unreachable through this
     * NUL-terminated API), "encoding" (not valid UTF-8), "absolute" (leading '/' or '\', a UNC
     * path, a drive "X:"), "traversal" (a ".." segment), "empty" (nothing left, e.g. "./"),
     * "reserved". New codes may be added; treat an unknown code as a rejection.
     * Every export that takes an entry path applies these rules (see "Entry paths").
     * @param path the path (UTF-8)
     * @param reservedJson NULL, "" or a JSON array of extra names reserved as the FIRST segment
     *                     only, e.g. [".uploads"]; each name is one segment (no separator, not
     *                     "", "." or "..")
     * @param output pointer to C-string where to store the JSON (free with DDBFree):
     *               {"path": "a/b"} when accepted, {"rejected": "<code>"} when rejected
     * @return DDBERR_NONE for an accepted and for a rejected path; DDBERR_INVALIDARGS when path
     *         or output is NULL or reservedJson is invalid (see DDBGetLastError) */
    DDB_DLL DDBErr DDBNormalizePath(const char* path, const char* reservedJson, char** output);

    /* Entry paths (new in 2.0). An entry path is a path inside the dataset, relative
     * to its root ("photos/a.jpg"), as the index stores it. Every export that takes one applies
     * the rules of DDBNormalizePath to it: '\' and '/' separate segments, "." segments and
     * repeated or trailing separators are dropped, and the call works on the normalized path
     * (so "a\b", "./a//b/" and "a/b" are one entry). A path that is absolute, has a ".." segment,
     * names the reserved ".ddb" folder (at any depth) or is not valid UTF-8 is refused: the call
     * returns DDBERR_INVALIDARGS (also the exports of 1.x, whose other invalid arguments stay
     * DDBERR_EXCEPTION, but a refused formula: see "Error codes"), changes nothing, and DDBGetLastError() reads
     * "Invalid <argument> '<path>': <rejection code>" (DDBGetLastErrorReason() is ""). Only the
     * paths of these exports are entry paths:
     *   DDBGet (path), DDBListEntries and DDBListEntriesEx (folder: "" and "." are the root),
     *   DDBSearch (query: a pattern over entry paths, "" for all), DDBMoveEntry (source, dest),
     *   DDBBuild (source: "" for all), DDBIsBuildable, DDBIsBuildActive, DDBIsBuildComplete (path),
     *   DDBGetBuildStatus and DDBGetBuildArtifacts (paths), DDBRescanEx2, DDBPreviewRasterCrs and DDBSuggestRasterCrs (paths), DDBMetaAdd, DDBMetaSet, DDBMetaGet,
     *   DDBMetaUnset and DDBMetaList (path: "" is the dataset itself), DDBMetaRestore (the "path"
     *   of each row of the dump), DDBStac and DDBStacData (entry: "" is the collection),
     *   DDBResolveBuildFile (path, relative to the build folder: it applied the rules since 2.0),
     *   and the paths inside a delta (DDBApplyDelta, DDBApplyDeltaEx, DDBComputeDeltaLocals: the
     *   adds, the removes and the keys of verifiedHashes; "" stays the dataset root of delta
     *   files written by older versions).
     * The paths of the filesystem are not entry paths and keep their meaning (an absolute path, or
     * a path relative to the working directory, in the platform's separators): the files
     * DDBAdd, DDBAddWithOptions and DDBAddWithHints add, the paths of DDBRemove, DDBList and
     * DDBInfo (DDBRemove and DDBList resolve them against the dataset root), dataset folders
     * (ddbPath), output files and DDBBuild's dest. */

    /** Initialize a DroneDB database
     * @param directory Path to directory where to initialize the database
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBInit(const char *directory, char **outPath);

    /** Add one or more files to a DroneDB database
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths array of paths to add to index
     * @param numPaths number of paths
     * @param output pointer to C-string where to store output
     * @param recursive whether to recursively add folders. Legacy: the index step walks every
     *                  listed folder in both cases (false does not keep a folder from being
     *                  walked; DDBAddWithOptions does).
     *                  A path that cannot be indexed (a segment that is the reserved ".ddb", see
     *                  DDBAddWithOptions, or a file name with a backslash) is skipped silently,
     *                  not reported; a path that does not exist fails the call.
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBAdd(const char *ddbPath, const char **paths, int numPaths, char **output, bool recursive);

    /** Options for DDBAddWithOptions. Caller must
     * initialize every field explicitly; these are semantic defaults, not enforced ones. */
    typedef struct {
        bool recursive;
        bool stopOnError;        // default true == DDBAdd's semantics
        int maxConflictRetries;  // default 2
    } DDBAddOptions;

    DDB_STATIC_ASSERT(sizeof(DDBAddOptions) == 8, "DDBAddOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBAddOptions, recursive) == 0, "DDBAddOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBAddOptions, stopOnError) == 1, "DDBAddOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBAddOptions, maxConflictRetries) == 4, "DDBAddOptions layout");

    /** Add one or more files to a DroneDB database with per-item error isolation.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths array of paths to add to index
     * @param numPaths number of paths
     * @param options add behaviour; when options->stopOnError is false, a corrupt/unreadable
     *                file fails only itself instead of aborting the whole batch.
     *                options->recursive false: a listed folder is indexed as a folder entry only,
     *                its content is not walked; true: the folder is walked (a walk never enters
     *                the ".ddb" folder, nor hidden and system files on Windows).
     * @param output pointer to C-string where to store output JSON:
     *               { "entries": [...], "unchanged": [...], "errors": [...] } — every input
     *               path appears in exactly one of the three arrays
     *               An input path that cannot be indexed is an error with code "INDEX":
     *               a name that contains a backslash or another path separator (the file must
     *               be renamed), or a reserved name. A name is reserved when a segment of the
     *               path equals ".ddb", or "ddb~" followed by one or more digits (the NTFS short
     *               name of ".ddb", e.g. "DDB~1"), ignoring ASCII case, after dropping trailing
     *               dots and spaces from it and anything from a ':' on (so ".DDB", ".ddb.",
     *               ".ddb::$INDEX_ALLOCATION" and "DDB~1" are the ".ddb" folder, which the file
     *               systems of Windows and macOS open under those spellings); a path inside it
     *               is reserved too. With stopOnError the first such path fails the call instead.
     *               Files found by walking a folder input are not reported when their name
     *               cannot be indexed: they are skipped silently.
     *               New in 2.16.2, a fourth array "changed": the entries the add parsed again
     *               besides its own (not input paths: the completeness rule above is about the
     *               three others), each once, as an entry of "entries" with "status": "changed".
     *               A file of the add that other entries take something from changes them: a
     *               sidecar of a vector file (the .shx, .dbf, .prj or .cpg of a shapefile, the .prj
     *               of a CAD drawing, the .xsd or .gfs of a GML, as DDBGetEntryTypes lists them in
     *               "sidecarExtensions") its main file, whose built vector artifacts are dropped,
     *               and which the build of the sidecar builds; a georeference sidecar (an ODM
     *               coords.txt, a reference_lla.json, a georef.json, a <stem>.geo.json) the models
     *               and splats near it that were indexed before it, which then have a build key of
     *               their georeference and no build under it yet. Empty when nothing changed; a
     *               library before 2.16.2 does not write it.
     * @return DDBERR_NONE on success (even if options->stopOnError is false and some items
     *         failed — check the "errors" array), an error otherwise */
    DDB_DLL DDBErr DDBAddWithOptions(const char *ddbPath, const char **paths, int numPaths,
                                     const DDBAddOptions *options, char **output);

    /** A file with the SHA-256 its writer computed while writing it (see DDBAddWithHints) */
    typedef struct {
        const char *path;   // file to add
        const char *sha256; // lowercase hex digest; NULL or "" = no hint, the file is hashed
        long long size;     // bytes written; < 0 = not checked
        double mtime;       // modification time after the write (seconds since the epoch); <= 0 = not checked
    } DDBAddHint;

    /* 64-bit layout (the one Registry marshals) */
    DDB_STATIC_ASSERT(sizeof(void *) != 8 || sizeof(DDBAddHint) == 32, "DDBAddHint layout");
    DDB_STATIC_ASSERT(sizeof(void *) != 8 || offsetof(DDBAddHint, sha256) == 8, "DDBAddHint layout");
    DDB_STATIC_ASSERT(sizeof(void *) != 8 || offsetof(DDBAddHint, size) == 16, "DDBAddHint layout");
    DDB_STATIC_ASSERT(sizeof(void *) != 8 || offsetof(DDBAddHint, mtime) == 24, "DDBAddHint layout");

    /** DDBAddWithOptions for files whose SHA-256 the caller computed while writing them.
     * A hint is used only when the file still has its size and mtime; otherwise the file is
     * hashed as usual, so a wrong hint can never index a wrong hash for a changed file.
     * Folders are not expanded (options->recursive is ignored).
     * @param files array of files with their hints
     * @param numFiles number of files
     * @param options, output as DDBAddWithOptions
     * @return as DDBAddWithOptions */
    DDB_DLL DDBErr DDBAddWithHints(const char *ddbPath, const DDBAddHint *files, int numFiles,
                                   const DDBAddOptions *options, char **output);

    /** Remove one or more files to a DroneDB database. A folder, and a nested dataset (a folder with a .ddb of
     * its own, of which the index holds the files), is removed with the entries below it and their metadata
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths array of filesystem paths of files in the dataset (absolute, or relative
     *        to the working directory): not entry paths (see "Entry paths")
     * @param numPaths number of paths
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBRemove(const char *ddbPath, const char **paths, int numPaths);

    /** Retrieve information about files
     * @param paths array of paths to parse
     * @param numPaths number of paths
     * @param output pointer to C-string where to store result
     * @param format output format. One of: ["text", "json", "geojson"]
     * @param recursive whether to recursively scan folders
     * @param maxRecursionDepth limit the depth of recursion
     * @param geometry type of geometry to return when format is "geojson". One of: ["auto", "point" or "polygon"]
     * @param withHash whether to compute SHA256 hashes
     * @param stopOnError whether to stop on failure
     * The properties of a point cloud entry: "pointCount", "projection" (the CRS the file states,
     * WKT; "" without one), "dimensions" and (new in 2.8) "crsStatus": "projected", "geographic",
     * "geocentric", "local" (an engineering CRS), "none" or "implausible". A CRS is implausible when the
     * coordinates do not fit it (a geographic CRS with x outside [-180, 360] (-180 to 180 or 0 to 360)
     * or y outside [-90, 90], a geocentric one whose corners are not 6,300 to 6,420 km from the centre
     * of the earth, a projected one whose corners PROJ cannot take to WGS 84 or that land 30 degrees or
     * more outside its area of use): the entry is handled as having no CRS (no
     * footprint, and its COPC states no CRS, its points as they are) and "warning" is "coordinate system ignored: the
     * coordinates do not fit <name of the CRS>". The footprint of a geocentric cloud is transformed
     * in 3-D. The polygon of a cloud across the antimeridian has its east past 180 (179.9 to 180.1),
     * never a ring around the globe, and its centroid a longitude in [-180, 180). A footprint that is not a longitude/latitude envelope is left out, with "warning"
     * "footprint unavailable: <why>". A cloud in a local CRS ("local") has no footprint, and <why> is
     * "the file's coordinate system ("<name>") is a local one, with no position on the earth"
     * (without the parentheses for a CRS without a name).
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBInfo(const char **paths, int numPaths, char **output, const char *format, bool recursive, int maxRecursionDepth,
                           const char *geometry, bool withHash, bool stopOnError);

    /** Close the idle pooled index connections and the idle cached rasters (tilers and
     *  datasets kept open between tile/render calls) of the files under a folder.
     *  Call it before deleting, moving or replacing a dataset folder (or its .ddb/dbase.sqlite)
     *  from this process: idle connections and rasters keep their files open.
     * @param path dataset folder (parent of ".ddb"), or a folder that contains datasets
     * @param closed out (optional): number of connections and rasters closed
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBReleaseConnections(const char *path, int *closed);

    /** Move the committed changes of an index from its WAL into the database file and empty
     *  the WAL. Index writes leave their changes in .ddb/dbase.sqlite-wal (no checkpoint per
     *  call): call this before copying dbase.sqlite without its WAL.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param complete out (optional): 1 when the WAL was emptied, 0 when another connection
     *        (a reader of an older snapshot, a writer) kept the checkpoint from completing
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBCheckpoint(const char *ddbPath, int *complete);

    /** Retrieve a single entry from the index, including its metadata
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param path dataset-relative path of the entry (exact match, no wildcards; an entry path,
     *        see "Entry paths")
     * @param output pointer to C-string where to store result (JSON)
     * @return DDBERR_NONE on success, DDBERR_NOTFOUND if no entry has this path,
     *         DDBERR_INVALIDARGS if the path is refused, an error otherwise */
    DDB_DLL DDBErr DDBGet(const char *ddbPath, const char *path, char **output);

    /** List files inside index. A folder, and a nested dataset (a folder with a .ddb of its own, of which the
     * index holds the files), is expanded to the entries below it
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths array of filesystem paths (absolute, or relative to the working directory;
     *        none: the working directory) resolved against the dataset root: not entry paths
     * @param numPaths number of paths
     * @param output pointer to C-string where to store result
     * @param format output format. One of: ["text", "json"]
     * @param recursive whether to recursively scan folders
     * @param maxRecursionDepth limit the depth of recursion
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBList(const char *ddbPath, const char **paths, int numPaths, char **output, const char *format, bool recursive, int maxRecursionDepth);

    /** List the entries below a folder that match a file name pattern and entry types. The
     * filters run in the index query, so non-matching entries are never read or serialized.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param folder dataset-relative folder ("" and "." for the dataset root; an entry path, see
     *        "Entry paths"; a nested dataset is a folder); a file selects itself
     * @param recursive the whole subtree of the folder (true) or its children only (false)
     * @param namePattern file name pattern ('*' any characters, '?' one character, letters in any
     *                    case: Unicode simple case folding since 2.0, ASCII only before; a
     *                    name or pattern that is not valid UTF-8 folds ASCII only), or "" for
     *                    every name
     * @param types comma-separated entry types (see DDBRescan, "directory" allowed), or "" for all
     * @param withDetails true: full entries as DDBList's "json" format; false: path, hash, type,
     *                    mtime, size and depth only
     * @param output pointer to C-string where to store the JSON array, sorted by path
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBListEntries(const char *ddbPath, const char *folder, bool recursive, const char *namePattern,
                                  const char *types, bool withDetails, char **output);

    /** Search files inside index
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param query search string: a pattern over entry paths ('*' any characters; see "Entry
     *        paths"), "" for every entry
     * @param output pointer to C-string where to store result
     * @param format output format. One of: ["text", "json"]
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBSearch(const char *ddbPath, const char *query, char **output, const char *format);

    /** Find the images that see a place (new in 2.10): the images of the index whose footprint intersects
     * a geometry, best view first. The footprint of a geotagged image is the polygon "ddb info" shows for it
     * (the ground that the corners of the image see, over flat ground; an image has none when its camera is not
     * above the ground or looks less than 10 degrees below the horizon at a corner); only entries of type
     * "geoimage" are searched.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param geometryJson a GeoJSON geometry object in EPSG:4326: Point, LineString or Polygon (the outer ring
     *        and the holes; a height in a position is ignored). Another type, a position out of the range of
     *        longitude and latitude, or a geometry that is not valid (a polygon that crosses itself) is
     *        DDBERR_INVALIDARGS. The distances are measured in the UTM zone of the middle of the box of the
     *        geometry, so a geometry whose longitudes span more than 180 degrees (one that crosses the
     *        antimeridian: split it there) or that is too large to be projected in that zone is
     *        DDBERR_INVALIDARGS too
     * @param optionsJson NULL or "" for the defaults, or a JSON object with the members "limit", a whole number
     *        from 1 to 100 (default 20): the most images returned. Any other member is DDBERR_INVALIDARGS
     * @param output pointer to C-string where to store the JSON array, empty when no image intersects
     *        the geometry, of at most "limit" elements in ascending order of "score" and then of "path":
     *          "path"    the entry path of the image
     *          "score"   the distance, in metres, from the centroid of the geometry to the centroid of the
     *                    footprint, over the diagonal of the footprint: 0 is an image whose middle is the geometry
     *          "overlap" the area of the intersection over the area of the geometry for a polygon (0 to 1);
     *                    1 for a point or a line, which intersect
     *          "pixel"   [x, y], the pixel of the centroid of the geometry in the image, estimated with the camera
     *                    model the footprint is made with (sensor, focal length, orientation, height above the
     *                    ground); null when a parameter is missing (an image whose camera orientation is
     *                    not in its tags) or the centroid is not in the image
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS for an argument, an error otherwise */
    DDB_DLL DDBErr DDBFindCoverage(const char *ddbPath, const char *geometryJson, const char *optionsJson,
                                   char **output);

    /** Preview of a change of the coordinate system of rasters (new in 2.21): where each raster of the index
     * would be on the earth under a coordinate system (CRS) a user asks for, or only the CRS each has now. It
     * writes nothing, not to the dataset and not to a file, and reads no pixel: the rasters are opened by one run
     * of the raster helper (gdal-util) whatever their number, and the index is read once.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths entry paths of rasters of the index (a GeoRaster, an Image or a Panorama), normalized as for the
     *        other exports; each one is a file of the dataset that exists. A path that is not one is
     *        DDBERR_NOTFOUND. 1 to 100 paths; NULL with numPaths 0 or no paths at all is the same: no raster is read
     * @param numPaths the number of paths: 0 with a crs checks the CRS text alone, 0 without a crs, or more than
     *        100, is DDBERR_INVALIDARGS
     * @param crs NULL for only the CRS each raster has now, else the CRS to place them in: an EPSG code
     *        ("EPSG:2193"), WKT, a PROJ string or any other text GDAL reads as a coordinate system, and nothing else
     *        (a file name or a URL is not read). It is checked before anything else is read or started. Its horizontal
     *        part must be projected or geographic (a compound CRS is the horizontal part with a vertical one): a local,
     *        a geocentric or a vertical CRS alone, and a text that is no CRS, are DDBERR_INVALIDARGS
     * @param output pointer to C-string where to store the JSON
     *          {"requested": {"kind", "name", "epsg"} (null without a crs),
     *           "files": [{"path", "current": {"kind", "name", "epsg"}, "placeable", "reason", "footprint",
     *                      "center", "warnings": [{"code", "message"}]}]}
     *        "kind" is "none", "local", "projected", "geographic" or "geocentric" (a compound CRS has the kind of
     *        its horizontal part), "name" the name of the CRS and "epsg" its EPSG code, each null when there is none;
     *        "files" has one object for each path, in the same order, "current" is the CRS the file states (of its
     *        ground control points for a raster georeferenced only by them), "footprint" the closed ring of the
     *        corners and "center" the center, as [longitude, latitude] in WGS 84, the same ones the index gives the
     *        raster once the CRS is set. "placeable" is true when the corners and the center transform to finite
     *        positions with a latitude from -90 to 90; else it is false, "reason" is a sentence for the user (no
     *        server path) and "footprint" and "center" are null. A raster without a georeference (no geotransform,
     *        ground control points or world file), or that cannot be read, is not placeable: that is no error.
     *        Without a crs "placeable" is true for a raster with a georeference, and "footprint" and "center" are
     *        null. "warnings" has "outside-area-of-use" (the center is outside the area of use the CRS states; none
     *        for a CRS without an area), "vertical-dropped" (the file's CRS has a vertical part and the new one has
     *        not) and "cog-layout-lost" (GDAL reports the layout of the file as the one of a Cloud Optimized GeoTIFF, which it
     *        updates only when that layout is lost, and the CRS would change)
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS for an argument or a CRS that is refused, DDBERR_NOTFOUND
     *         for a path that is not in the index, DDBERR_CANCELED when it is canceled, an error otherwise */
    DDB_DLL DDBErr DDBPreviewRasterCrs(const char *ddbPath, const char **paths, int numPaths, const char *crs,
                                       char **output);

    /** Suggests the coordinate system (CRS) of rasters of the index that have none that puts them on the earth (new
     * in 2.21), with the evidence for each. A raster whose CRS is projected or geographic (the horizontal part of a
     * compound one) has no suggestion. The sources are the names of projected CRS that stay in the bytes of the
     * file (the keys of a GeoTIFF hold the name of its CRS as text, and a program that writes new keys leaves the
     * old bytes: the name of exactly one non-deprecated projected CRS of the PROJ database, at the end of a part of
     * the text that may start with other bytes), the CRS that files next to the raster state (<name>.prj, and the
     * SRS of <name>.aux.xml), and the other rasters of the same dataset that have a CRS and are within 10 km of the
     * center of the file once it is read in that CRS. A CRS that does not put the raster on the earth, or whose area
     * of use does not hold its center, is left out; a compound CRS gives its horizontal part; the same horizontal
     * CRS from several sources is one suggestion. The index is read by one query (the rasters of the paths and the
     * other georeferenced ones of this dataset, and no other dataset) and the raster helper (gdal-util) runs once,
     * for the files of the paths: no other raster is opened.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths the entry paths of the rasters (a raster without a CRS is indexed as an image)
     * @param numPaths the number of paths: from 1 to 100, else DDBERR_INVALIDARGS
     * @param output pointer to C-string where to store the JSON
     *          {"files": [{"path", "suggestions": [{"crs", "name", "epsg", "evidence": [...]}]}]}
     *        "files" has one object for each path, in the same order. "crs" is a text DDBPreviewRasterCrs and
     *        DDBSetRasterCrs read: "EPSG:<epsg>" when the CRS has an EPSG code, else its WKT; "name" and "epsg" are
     *        null when there is none. An "evidence" item has "source" and: for "file-trace" "text", the name in the
     *        bytes of the file; for "companion" "path", the entry path of the file next to the raster (not a server
     *        path); for "dataset" "files", the number of other rasters of the dataset in that CRS, "nearestKm", the
     *        distance in kilometers of the center of the file to the nearest of them, and "nearestPath", its entry
     *        path. The suggestions with evidence from the most sources come first; for as many, the ones with
     *        evidence from "companion", then "file-trace", then "dataset", then the nearer. A raster that has no
     *        evidence, or that cannot be read, has an empty list: that is no error
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS for an argument that is refused, DDBERR_NOTFOUND for a path
     *         that is not in the index, DDBERR_CANCELED when it is canceled, an error otherwise */
    DDB_DLL DDBErr DDBSuggestRasterCrs(const char *ddbPath, const char **paths, int numPaths, char **output);

    /** Sets the coordinate system (CRS) of a GeoTIFF file (new in 2.21): the CRS of the file, with its vertical
     * part, is replaced by `crs`; the pixels, the compression, the NoData values, the masks, the overviews, the
     * geotransform, the ground control points and the other files next to it do not change. A raster that is
     * georeferenced by ground control points alone gets the CRS of the points; one whose geotransform is in a world
     * file (.tfw) next to it gets the geotransform in its own tags, and the world file stays. A Cloud Optimized
     * GeoTIFF (and any file GDAL would not update in place) is changed too, and has no more the layout of one.
     * The raster helper (gdal-util) copies the file once, in a private folder next to it (".crs-stage-" and 16
     * letters and digits made from the name of the file, the same for every call: a call removes the folder a stopped
     * call left), writes the CRS into the copy without reading or writing a pixel, and the copy replaces the file
     * with one rename, so the file always has its old or its new content. A file that already has the CRS (the same
     * CRS, the vertical part included) is not written. The dataset is not touched: the entry of the file is the
     * caller's to index again.
     * @param path the GeoTIFF (.tif, .tiff or .cog), an existing file: an absolute path, or one relative to the
     *        working directory
     * @param crs an EPSG code ("EPSG:2193"), WKT, a PROJ string or any other text GDAL reads as a coordinate system,
     *        and nothing else (a file name or a URL is not read). It is checked before anything else is read or
     *        started; its horizontal part must be projected or geographic, as for DDBPreviewRasterCrs
     * @param output pointer to C-string where to store the JSON
     *          {"changed", "previous": {"kind", "name", "epsg", "wkt"}, "current": {"kind", "name", "epsg", "wkt"}}
     *        "previous" is the CRS the file stated before (of its ground control points when it is georeferenced by
     *        them alone) and "current" the one read back from the file after the change (the same one when "changed"
     *        is false); "wkt" is the WKT the file states, null for no CRS, and "kind", "name" and "epsg" describe it
     *        as in DDBPreviewRasterCrs
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for a text that is refused, a path that is no file or no
     *         GeoTIFF, a raster without a georeference (no geotransform, ground control points or world file) and a
     *         raster whose corners do not reach the earth under the CRS (nothing is changed); DDBERR_CANCELED when
     *         it is canceled (the file is as it was and no folder stays); an error otherwise, with the file as it
     *         was and no folder left: a full disk, a failure of the raster helper, and a file that was replaced or
     *         changed while the copy was made (the new file is kept: its size and modification time are compared
     *         with the ones at the start just before the rename) */
    DDB_DLL DDBErr DDBSetRasterCrs(const char *path, const char *crs, char **output);

    /** Append password to database
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param password password to append
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBAppendPassword(const char *ddbPath, const char *password);

    /** Verify database password
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param password password to verify
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBVerifyPassword(const char *ddbPath, const char *password, bool *verified);

    /** Clear all database passwords
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBClearPasswords(const char *ddbPath);

    /** Show differences between index and filesystem
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param output pointer to C-string where to store result
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBStatus(const char *ddbPath, char **output);

    /** @deprecated: Changes database attributes
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param attrsJson array of object attributes as a JSON string
     * @param output pointer to C-string where to store output (JSON). Output contains the new DDB properties.
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBChattr(const char *ddbPath, const char *attrsJson, char **output);

    /** Generate thumbnail
     * The thumbnail of a video (MP4, M4V, MOV; new in 2.22) is made of the picture the video keeps
     * of itself: its entry has the property "hasCover" true. A video that keeps none fails with
     * the reason "invalidContent".
     * @param filePath path of the input file
     * @param size size constraint of the thumbnail (width or height)
     * @param destPath path of the destination file *
     * @return DDBERR_NONE on success; DDBERR_EXCEPTION with the reason "invalidContent" (new in 2.16.2,
     *         see DDBGetLastErrorReason) for a file whose content is not what its name says; an error otherwise */
    DDB_DLL DDBErr DDBGenerateThumbnail(const char *filePath, int size, const char *destPath);

    /** Generate memory thumbnail.
     * @param filePath path of the input file
     * @param size size constraint of the thumbnail (width or height)
     * @param outBuffer pointer to output buffer. The caller is responsible for destroying the buffer with DDBVSIFree.
     * @param outBufferSize output buffer size.
     * @return DDBERR_NONE on success; DDBERR_EXCEPTION with the reason "invalidContent" (new in 2.16.2,
     *         see DDBGetLastErrorReason) for a file whose content is not what its name says; an error otherwise */
    DDB_DLL DDBErr DDBGenerateMemoryThumbnail(const char *filePath, int size, uint8_t **outBuffer, int *outBufferSize);

    /** Free a buffer allocated by DDB
     * @param buffer pointer to buffer to be freed
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBVSIFree(uint8_t *buffer);

    /** Free a string buffer allocated by a DDB function (via copyToPtr / calloc).
     * @param ptr pointer to string to be freed. If NULL, this is a no-op.
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBFree(char *ptr);

    /** Generate image/orthophoto/EPT tiles
     * @param inputPath path to the input geoTIFF/EPT
     * @param tz zoom level
     * @param tx X coordinates
     * @param ty Y coordinates
     * @param outputTilePath output pointer to C-String where to store output tile path.
     * @param tileSize tile size in pixels
     * @param tms Generate TMS-style tiles instead of XYZ
     * @param forceRecreate ignore cache and always recreate the tile
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBTile(const char *inputPath, int tz, int tx, int ty, char **outputTilePath, int tileSize, bool tms, bool forceRecreate);

    /** Generate image/orthophoto/EPT tiles in memory
     * @param inputPath path to the input geoTIFF/EPT
     * @param tz zoom level
     * @param tx X coordinates
     * @param ty Y coordinates
     * @param outBuffer pointer to output buffer. The caller is responsible for destroying the buffer with DDBVSIFree.
     * @param outBufferSize output buffer size.
     * @param tileSize tile size in pixels
     * @param tms Generate TMS-style tiles instead of XYZ
     * @param forceRecreate ignore cache and always recreate the tile
     * @param inputPathHash Optional hash of the resource to tile (if available), allowing smarter decisions about file downloads for certain resource types.
     * @return DDBERR_NONE on success, an error otherwise
     * Changed in 2.8.1: a point-cloud tile zoomed in past the density of the cloud draws a surface, not separate
     * dots: the disc of each point grows with the distance to its 4th nearest point (at most 32 px), and the points
     * up to 72 px around the tile are read so that adjacent tiles agree at their edges. Tiles where the points are
     * at most 2 sqrt(2) px apart are as before. This applies to every tile export (DDBTile, DDBMemoryTileFmt,
     * DDBMemoryTileEx to DDBMemoryTileEx3); thumbnails are unchanged. */
    DDB_DLL DDBErr DDBMemoryTile(const char *inputPath, int tz, int tx, int ty, uint8_t **outBuffer, int *outBufferSize, int tileSize, bool tms, bool forceRecreate, const char *inputPathHash);

    /** Generate a tile in memory with explicit output format: "png", "jpeg" or "webp"
     *  (or their MIME types). PNG tiles are written at zlib level 1, WebP tiles lossy at
     *  quality 80; tiles without transparent pixels have no alpha band. */
    DDB_DLL DDBErr DDBMemoryTileFmt(const char *inputPath, int tz, int tx, int ty, uint8_t **outBuffer, int *outBufferSize, int tileSize, bool tms, bool forceRecreate, const char *inputPathHash, const char *outputFormat);

    /** Generate delta between two ddbs
     * @param ddbSourceStamp JSON stamp of the source DroneDB database
     * @param ddbTargetStamp JSON stamp of the target DroneDB database
     * @param output pointer to C-string where to store result
     * @param format output format. One of: ["text", "json"]
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBDelta(const char *ddbSourceStamp, const char *ddbTargetStamp, char **output, const char *format);

    /** Apply a delta on a database. The added files are moved out of sourcePath, and each
     * must match the hash in the delta (checked before any change; set the environment
     * variable DDB_VERIFY_PUSH_HASHES=0 to skip the check; DDBApplyDeltaEx skips it per file).
     * Cancellable (DDBSetThreadCancelToken), until it starts to change the dataset: reading and
     * hashing the added files is the long part, and stops at once with DDBERR_CANCELED, the
     * dataset, the index and the source files untouched. From the first removal or move on the
     * delta is applied whole, whatever happens to the token or to DDBShutdown meanwhile (which
     * waits for it): the call returns DDBERR_NONE (or its conflicts), never half done, and a
     * cancel that came too late is not an error.
     * Changed in 2.13.3: a folder the delta removes stays, in the index and on the disk, while the index
     * has an entry in it that is not removed (a conflict, an entry kept by the merge strategy, or one the
     * delta does not name); an entry the delta removes leaves the index also when the disk does not have
     * it; and a file the delta adds where a folder is on the disk is a conflict, or an error when the
     * strategy is to keep theirs (the file was copied into the folder).
     * Changed in 2.13.4: only the files the delta added get the modified time of the index (the files the
     * strategy kept do not), and an entry whose file the disk does not have does not fail the call.
     * @param delta JSON delta between databases; its paths are entry paths (see "Entry paths":
     *        one refused path refuses the call before anything changes)
     * @param sourcePath path to source database (or path to partial files to be added)
     * @param ddbPath path to DroneDB database to which the delta should be applied
     * @param mergeStrategy merge strategy to use
     * @param sourceMetaDump meta dump (JSON) of source database (extracted with DDBMetaDump)
     * @param conflicts pointer to C-string where to store list of conflicts (if any) in JSON
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBApplyDelta(const char *delta, const char *sourcePath, const char *ddbPath, int mergeStrategy, const char *sourceMetaDump, char **conflicts);

    /** DDBApplyDelta for a host that checked the hashes of the added files itself, e.g. while
     * it received them (new in 2.0): libddb does not read those files again.
     * verifiedHashesJson NULL: as DDBApplyDelta (every added file is hashed, unless
     * DDB_VERIFY_PUSH_HASHES=0). Otherwise a JSON object {"<delta path>": "<sha256>"} of the
     * files the caller verified, and DDB_VERIFY_PUSH_HASHES is ignored: a listed file is
     * trusted, every other added file is hashed ({} hashes them all). Each entry must name a
     * file the delta adds, with exactly the delta's hash (lowercase hex), or the call fails with
     * DDBERR_INVALIDARGS before anything changes: a hash the caller did not verify for this
     * delta is never trusted, and a different hash means the received bytes are not the delta's.
     * @param delta, sourcePath, ddbPath, mergeStrategy, sourceMetaDump as DDBApplyDelta
     * @param verifiedHashesJson the files the caller verified (JSON object), or NULL
     * @param conflicts as DDBApplyDelta: the conflicting paths (JSON array), freed with DDBFree
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for a missing argument, malformed JSON,
     *         a delta path outside the dataset or a bad verifiedHashesJson (not a JSON object of
     *         strings, an entry that is not a file add of the delta or has another hash);
     *         DDBERR_BUSY when the database is locked; DDBERR_EXCEPTION when an added file that
     *         was hashed does not have its delta hash, or the apply fails */
    DDB_DLL DDBErr DDBApplyDeltaEx(const char *delta, const char *sourcePath, const char *ddbPath, int mergeStrategy, const char *sourceMetaDump, const char *verifiedHashesJson, char **conflicts);

    /** Compute map of local files that are available for delta adds operations
     * (changed in 2.13.3: a file that is in the index and not on the disk is not available; it was an error)
     * @param delta JSON delta between databases
     * @param ddbPath path to DroneDB database to which the delta should be applied
     * @param hlDestFolder path to folder where to create hard links for available files (or "" to not create hard links); the delta's paths (entry paths, see "Entry paths") are created under it
     * @param output pointer to C-string where to store map of hashes (JSON)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBComputeDeltaLocals(const char *delta, const char *ddbPath, const char *hlDestFolder, char **output);

    /** Sets dataset tag
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param newTag the dataset tag to set: [registry/]organization/dataset, or (changed in 2.13.2) the address of a
     *        dataset page or of one of its folders in the Hub (https://hub.dronedb.app/r/odm/ds/files/images): the
     *        organization and the dataset are the two segments after the first /r/, the folder part, the query and the
     *        hash are ignored, and the registry is the part before /r/. The tag is stored as [registry/]organization/dataset
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBSetTag(const char *ddbPath, const char *newTag);

    /** Gets dataset tag
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param outTag output pointer to C-String where to store dataset tag
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetTag(const char *ddbPath, char **outTag);

    /** Get the current database's stamp
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  *  @param output pointer to C-string where to store result (JSON)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetStamp(const char *ddbPath, char **output);

    /** Get the checksum of the current database's stamp (the "checksum" field of
     * DDBGetStamp) without building the stamp
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param output pointer to C-string where to store the checksum (hex SHA-256)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetStampChecksum(const char *ddbPath, char **output);

    /** Rescan all files in the index to update metadata
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param output pointer to C-string where to store output (JSON array of results)
     * @param types comma-separated list of entry types to rescan (e.g., "image,geoimage,pointcloud"), or empty for all.
     *              Valid types: generic, geoimage, georaster, pointcloud, image, dronedb, markdown, video, geovideo, model, panorama, geopanorama, vector, gaussiansplat
     * @param stopOnError whether to stop processing on first error (default true)
     * @return DDBERR_NONE on success, an error otherwise. Each element of the output of an entry that was
     *         re-read also has (new in 2.4) "buildKey", the key of its build folder now ("<hash>", or
     *         "<hash>-<georef digest>" for a model or a splat that has a georeference, see "Build
     *         manifest"), and "buildKeyChanged", true when that is not the key of the build the entry
     *         had: its build must be made again (a changed file, a changed georeference, and the first
     *         rescan after the upgrade for a model or a splat with a georeference); the rest of the
     *         entries keep their builds. The rescan also moves the pending markers of the layout
     *         before the build key to the markers of their entries.
     *         Since 2.16.2 a re-read sidecar whose content changed updates the entries that take something
     *         from it, as an add of it does (see "changed" in DDBAddWithOptions): a .shx, .dbf, .prj or .cpg its
     *         shapefile, the .prj of a CAD drawing or the .xsd or .gfs of a GML its main file, which is parsed
     *         again and whose built vector artifacts are dropped (it keeps its build key; the build of the
     *         sidecar, whose "buildKeyChanged" is true, or of the main file builds it again); a georeference
     *         sidecar (an ODM coords.txt, a reference_lla.json, a georef.json, a <stem>.geo.json) the models and
     *         splats near it, whose entries take the new georeference and the build key of it. Those entries
     *         are in the output as elements of their own, after the re-read entries, each once (an entry the
     *         rescan re-read itself is there once, as a re-read entry). Rescanning the file that changed is
     *         enough; before, its main file or its model had to be rescanned too. A rescan in which no sidecar
     *         changed reads and drops nothing more. */
    DDB_DLL DDBErr DDBRescan(const char *ddbPath, char **output, const char *types, bool stopOnError);

    /** Rescan the files in the index that match both a type and an extension filter
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param output pointer to C-string where to store output (JSON array of results, same format as DDBRescan)
     * @param types comma-separated list of entry types to rescan (see DDBRescan), or empty for all
     * @param extensions comma-separated list of file extensions to rescan (e.g., "dwg,.dxf,copc.laz"; case and
     *                   leading dot are ignored), or empty for all
     * @param stopOnError whether to stop processing on first error (default true)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBRescanEx(const char *ddbPath, char **output, const char *types,
                               const char *extensions, bool stopOnError);

    /** Rescan the entries a list of entry paths names (new in 2.9), or the whole index, that match both a type
     * and an extension filter
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param output pointer to C-string where to store output (JSON array of results, same format as DDBRescan)
     * @param paths entry paths (see "Entry paths"): a file is that entry, a folder the entries below it; a
     *        nested dataset (a folder with a .ddb of its own) is that entry and the entries below it
     * @param numPaths number of paths; 0 (paths may then be NULL) rescans the whole index, as DDBRescanEx
     * @param types comma-separated list of entry types to rescan (see DDBRescan), or empty for all
     * @param extensions comma-separated list of file extensions to rescan (see DDBRescanEx), or empty for all
     * @param stopOnError whether to stop processing on first error
     * @return DDBERR_NONE on success, an error otherwise: DDBERR_INVALIDARGS for a refused path, an unknown type
     *         or an invalid extension, DDBERR_NOTFOUND with stopOnError for a path that is not in the index.
     *         With paths the dataset stays usable during the call: each entry is parsed outside the
     *         writer lock of the index and written on its own, so the entries re-read before a stop stay
     *         written. A path that is not in the index is an element {"path", "error": "Not in index: <path>",
     *         "success": false}, reported before any entry is re-read; an entry whose file changed, or that was
     *         removed, while it was re-read is an element of error and is not written. Without paths the call is
     *         DDBRescanEx: the whole rescan is written at once or not at all.
     *         The three rescans are cancellable (DDBSetThreadCancelToken): a cancel stops the call before the
     *         next entry, or after the parse of the entry it came in, with DDBERR_CANCELED (DDBERR_SHUTDOWN for
     *         DDBShutdown) whatever stopOnError says, and no entry is written after it. Without paths nothing is
     *         written (the transaction of the whole rescan rolls back); with paths the entries written before
     *         the cancel stay written, each of them whole */
    DDB_DLL DDBErr DDBRescanEx2(const char *ddbPath, char **output, const char **paths, int numPaths,
                                const char *types, const char *extensions, bool stopOnError);

    /** Move entry: in the index only, the files are the caller's. A folder moves with the entries below it, and
     * so does a nested dataset (a folder with a .ddb of its own, of which the index holds the files); the
     * metadata of each moved entry goes with it. The folders above the destination get their entries. A
     * destination file that is an entry is replaced. A moved .prj refreshes the shapefile or CAD drawing it was
     * next to and the one it is next to, and drops their stale vector layers.
     * Changed in 2.13.4: a nested dataset moves with its entries, a moved file gets the entries of its folders, and a
     * destination that is empty, inside the source or below a file is refused.
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param source source entry path (see "Entry paths")
     * @param dest dest entry path
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS if a path is refused or the destination is inside the
     *         source or below a file, an error otherwise (a source that is not in the index, a folder moved on
     *         an entry or a file on a folder); the index is not changed then */
    DDB_DLL DDBErr DDBMoveEntry(const char *ddbPath, const char *source, const char *dest);

    /** Build
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param source source entry path (see "Entry paths"; optional, if not specified: build all)
     * @param dest dest filesystem path (optional, if not specified: default path)
     * @param force rebuild if already existing (default false)
     * @param pendingOnly retry only pending (deferred) builds (default false). Each due
     *        entry (last attempt at least 60 s ago, or force) gets a full build attempt;
     *        per-entry failures are logged, not returned. A build that awaits missing files
     *        is not due (unless force): adding one of those files (DDBAdd, DDBMoveEntry,
     *        DDBApplyDelta) releases it, and the next call retries it.
     * @return DDBERR_NONE on success, DDBERR_BUILDDEPMISSING when a single-entry build is
     *         deferred because a companion file is missing (a ".pending" marker is
     *         written), an error otherwise. Missing external tools and dependency
     *         references that can never be satisfied (absolute, or outside the dataset)
     *         are errors, not deferrals.
     * Since 2.16.2 a build publishes only an output made from the files that are there when it publishes: the
     * file and the sidecars it reads with it (DDBGetEntryTypes "sidecarExtensions": the .shx, .dbf, .prj and
     * .cpg of a shapefile...). When one of them arrives, changes or goes while it builds, the build publishes
     * nothing and builds again from the files as they are, under the same build lock, so the build of that
     * sidecar, which finds the lock held (DDBERR_BUILDINPROGRESS), loses nothing. After 3 builds whose files
     * changed each time, and when the file itself changes (its content is a new entry, with a build of its
     * own), it returns DDBERR_EXCEPTION and keeps nothing of the build.
     * The build of a sidecar is the build of its main file, under the build key of the main file and by the
     * same rule: without force it does nothing when the main file is built, as a build of the main file does.
     * An add, a change or a removal of a sidecar drops the build of its main file (DDBAddWithOptions
     * "changed"), so the next build of either makes it again with the sidecars as they are. Since 2.16.2;
     * before, the build of a sidecar was always forced and published the same output again, with a new
     * version of each artifact. */
    DDB_DLL DDBErr DDBBuild(const char *ddbPath, const char *source, const char *dest, bool force, bool pendingOnly);

    /** Build with options (new in 2.0): DDBBuild, and the threads one build may use.
     * @param optionsJson NULL, "" or "{}" for no cap (each tool keeps the threads it has without
     *        one, below), else a JSON object whose only member is
     *          "threads"  integer from 1 to 4096 (not 2.0, true or "2"): the most threads each
     *                     build of this call may use. It only lowers; what it bounds, per tool:
     *                       raster (GDAL warp and compression): NUM_THREADS, the lower of the
     *                         cap and the DDB_BUILD_THREADS budget (see DDBConfigure);
     *                       3D model, bm3d file (bm3d): --threads, the lower of the cap
     *                         and the DDB_BUILD_THREADS budget;
     *                       3D model, 3D Tiles (Obj2Tiles): the cores it runs on
     *                         (DOTNET_PROCESSOR_COUNT), the lowest of the cap,
     *                         DDB_OBJ2TILES_MAX_CORES (else an inherited DOTNET_PROCESSOR_COUNT)
     *                         and the host cores; DDB_BUILD_THREADS does not apply. A cap below
     *                         that count drops the texture encoder threads as that variable
     *                         does; a cap at or above it limits nothing and the run is that of
     *                         no cap (the encoder keeps its threads);
     *                       point cloud (COPC): the threads of the builder, the lower of the
     *                         cap and the DDB_BUILD_THREADS budget;
     *                       Gaussian splat (build-lod): not bounded, it has no thread option.
     *        The threads a build gets still come from the CPU pool (cpuPoolSize), which may give
     *        fewer. A cap does not change what is built.
     * @return as DDBBuild; a malformed text, a value that is not a JSON object, a member other
     *         than "threads" and a "threads" outside the rule above are refused with
     *         DDBERR_EXCEPTION and a message that names the problem, before anything is built
     *         (see DDBGetLastError). The build is canceled like DDBBuild. */
    DDB_DLL DDBErr DDBBuildEx(const char *ddbPath, const char *source, const char *dest, bool force,
                              bool pendingOnly, const char *optionsJson);

    /** Build with options and progress (new in 2.4): DDBBuildEx, and the progress of the build is reported to
     * a callback, which can cancel it.
     * @param ddbPath, source, dest, force, pendingOnly, optionsJson as for DDBBuildEx
     * @param progress optional progress callback (may be NULL: then this is DDBBuildEx): the fraction of the work
     *        done and the phase it is in; a non-zero return cancels the build (DDBERR_CANCELED, as DDBCancel does:
     *        the work stops at its next checkpoint, a raster build kills its helper). Calls are one at a time, on
     *        the calling thread or one of its workers.
     *          fraction  from 0 to 1, or -1 while the build has done nothing it can measure: the values never
     *                    go down, and once one is known a later report repeats the last one instead of -1.
     *                    A build of one entry reports that entry; a build of several (source NULL or "", all
     *                    the entries, or the pending ones) reports the fraction of the entries done plus the
     *                    fraction of the one it builds. The last call of a build that ends without an error is
     *                    1.
     *          phase     what the build is doing, NULL when it has no name for it. Every build of an entry
     *                    reports, in this order:
     *                      1. the type of the entry in lower case ("georaster", "pointcloud", "model",
     *                         "vector", "gaussiansplat" or "tiles3d") with fraction -1 (nothing measured
     *                         yet), when the build starts;
     *                      2. for a raster (COG) build, "warping" (the raster is reprojected to the tile
     *                         grid), "overviews" (the pyramid), "compressing" (the tiles are encoded and
     *                         written) and "statistics" (the exact statistics of every band), in that
     *                         order. The builder does all four in one pass over the rows of the raster, so
     *                         each phase is a span of the fraction of that pass: "warping" below 0.1875,
     *                         "overviews" below 0.25, "compressing" below 0.5 and "statistics" from 0.5. A
     *                         raster that is on the tile grid already has no warp and never reports
     *                         "warping" (its "overviews" end at 0.1). For a point cloud (COPC) build,
     *                         "planning" (the inputs are opened and the octree is planned) from 0,
     *                         "reading" (the points are read and sorted) from 0.05, "building" (the nodes
     *                         are thinned, encoded and written) from 0.4, rising as the parts of the cloud
     *                         are done, and "writing" (the end of the file) when the builder is done. For a
     *                         model build, the phase "model" with the fraction of the work: from 0 to 0.3
     *                         bm3d writes the bm3d file, from 0.3 to 1 the 3D Tiles are made (Obj2Tiles),
     *                         and the fraction stays at the last one when the 3D Tiles are not made. The
     *                         other kinds report no phase of their own and keep fraction -1 until they are
     *                         done;
     *                      3. "publishing" with the last fraction reported (never 1) when the output is
     *                         made and moves into place: a cancel at this report stops the build before
     *                         anything is published;
     *                      4. when the output is in place, the fraction 1 with phase NULL. This is the
     *                         last call of a build that ends without an error, and no report before it
     *                         is 1.
     *                    A build of several entries repeats this for each entry, with the fractions mapped
     *                    to its share of the whole, and ends with one report of 1. A raster build reports at
     *                    most once per percent.
     * The callback must not throw: it is called from a C++ frame that cannot propagate it, so an exception
     * would terminate the process. It may be called from a thread other than the caller's (a worker of the
     * build), never at the same time as itself, and only while DDBBuildEx2 has not returned.
     * @param progressUserData opaque pointer forwarded to the progress callback
     * @return as DDBBuildEx, with the codes of the exports added in 2.0 (DDBERR_INVALIDARGS for a refused
     *         option, DDBERR_RETRYABLE, DDBERR_NOTFOUND), and DDBERR_CANCELED when the callback cancels or
     *         the cancel token is canceled (DDBBuildEx2 is in "cancellable" of DDBGetCapabilities). A build
     *         that is canceled keeps the pending state it had: a pending build stays pending.
     * Changed in 2.7.2: the COG of a palette raster beside an alpha band, or with an internal mask (which the warp
     * turns into an alpha band), keeps its colour table, as gdalwarp and GTiff kept it (2.6.0 to 2.7.1 dropped it). */
    DDB_DLL DDBErr DDBBuildEx2(const char *ddbPath, const char *source, const char *dest, bool force,
                               bool pendingOnly, const char *optionsJson, DDBProgressCallback progress,
                               void *progressUserData);

    /** Cleanup a dataset:
     *   1. Remove from the database all (non-directory) entries whose underlying
     *      file no longer exists on the filesystem (a nested dataset with the entries below it).
     *   2. Remove orphaned build artifacts whose hash no longer corresponds to
     *      any entry. Subdirectories with an active (live-PID) build lock are
     *      skipped.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param output pointer to C-string with a JSON object of the form
     *               { "entries": [...], "builds": [...] } listing what was
     *               removed (caller must free with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBCleanup(const char *ddbPath, char **output);

    /** IsBuildable
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param path Entry path (see "Entry paths")
     * @param isBuildable if the entry is buildable
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBIsBuildable(const char *ddbPath, const char *path, bool *isBuildable);

    /** IsBuildPending: whether DDBBuild with pendingOnly has work a retry can progress
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param isBuildPending set to true when at least one deferred build awaits no file (a
     *        transient failure, or a build released by the add of a file it waited for);
     *        false when there is none or every one only awaits missing files (those are
     *        released when one of their files is added; DDBGetPendingBuildInfo lists them
     *        with "awaitingFiles": true)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBIsBuildPending(const char *ddbPath, bool *isBuildPending);

    /** Get information about pending (deferred) builds, i.e. builds skipped
     *  because one or more companion files were missing at the time of the
     *  attempt (names are dataset-root-relative paths). This is a read-only view: it
     *  does not consume ".pending" marker files or trigger any build.
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param output pointer to C-string where to store result (JSON array).
     *               Each element: { "hash": "...", "key": "...", "path": "...",
     *               "missingDependencies": ["..."], "lastAttempt": 1721612345,
     *               "retryAfter": 1721612405, "awaitingFiles": true }
     *               (caller must free with DDBFree). lastAttempt and retryAfter are Unix
     *               seconds: retryAfter is when DDBBuild with pendingOnly (and no force)
     *               retries the build, as in the build object of DDBGetBuildArtifacts (see
     *               "Build manifest"). awaitingFiles is true when missingDependencies is not
     *               empty: no timer retries such a build (retryAfter does not apply), adding
     *               the file of one of those names (its path, or relative to the folder of the entry, any case; the same
     *               file name in another folder does not release it)
     *               releases it, after which it is due at once and awaitingFiles is false
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetPendingBuildInfo(const char *ddbPath, char **output);

    /** IsBuildActive
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param path Entry path (see "Entry paths") to check if build is active for this entry
     * @param isBuildActive if a build is currently active for this entry
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBIsBuildActive(const char *ddbPath, const char *path, bool *isBuildActive);

    /** IsBuildComplete
     *  Reports whether the build artifacts for the given entry exist and have
     *  non-zero content. Returns false for non-buildable entries, missing
     *  outputs, or empty stub folders left by interrupted builds.
     *  Changed in 2.8: the COPC of a point cloud whose CRS is geographic or geocentric (its
     *  "crsStatus" property, or for an entry indexed before 2.8 the kind of its "projection"), or
     *  implausible, is complete only when it was built in a projected CRS, or without the CRS (the
     *  record "copc/build.json" beside it says so): a COPC built before 2.8 is incomplete, and the next DDBBuild without force builds it
     *  again; the old COPC is served until the new one replaces it. Other point clouds are not
     *  affected.
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param path Entry path (see "Entry paths") to check
     * @param isBuildComplete out: true if build output is complete and valid
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBIsBuildComplete(const char *ddbPath, const char *path, bool *isBuildComplete);

    /** GetBuildStatus
     *  DDBIsBuildable and DDBIsBuildComplete for several entries with one index open.
     * @param ddbPath path to the source DroneDB database (parent of ".ddb")
     * @param paths array of dataset-relative entry paths (exact match; see "Entry paths": one
     *        refused path refuses the call), "path" below is the normalized spelling
     * @param numPaths number of paths
     * @param output pointer to C-string where to store result (JSON array, one element per
     *               input path, in input order). Each element:
     *               { "path": "...", "exists": true, "buildable": true, "complete": false }
     *               (caller must free with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetBuildStatus(const char *ddbPath, const char **paths, int numPaths, char **output);

    /* ---- Build manifest (new in 2.0) -------------------------------------------------------
     * libddb owns the build layout, the build state and the entry type rules: a host serves the
     * roles, paths and states these exports return, and never composes a build path, names an
     * artifact file or keeps its own list of buildable types.
     *
     * Artifact roles say what an artifact is for, never where it is. They are only ever added:
     * pass an unknown role through, and ignore it where it has no use.
     *   raster.cog       Cloud Optimized GeoTIFF of a GeoRaster (downloadable)
     *   vector.gpkg      GeoPackage of a Vector (downloadable)
     *   vector.mvt       Mapbox Vector Tiles of a Vector: a directory, its index the TileJSON
     *   vector.local     drawing-coordinate metadata of a CAD drawing without a CRS (it has no MVT)
     *   vector.dxf       the DXF that the build of a DWG converted it to (new in 2.18; image/vnd.dxf, not
     *                    downloadable): a DXF has none, the file itself is the drawing. A build of a DWG made
     *                    before 2.18 has none until it is built again
     *   pointcloud.copc  Cloud Optimized Point Cloud (downloadable)
     *   pointcloud.ept   Entwine Point Tiles of datasets built before COPC: a directory, legacy
     *   model.bm3d       bm3d multiresolution mesh of a Model (application/vnd.dronedb.bm3d)
     *   model.nexus      Nexus multiresolution mesh of models built before bm3d: legacy, listed
     *                    only while model.bm3d is missing
     *   model.3dtiles    OGC 3D Tiles of a Model or a .3tz: a directory, its index tileset.json
     *                    (downloadable as a ZIP for a Model; a .3tz is that archive already)
     *   gsplat.lod       level-of-detail Gaussian Splat (Spark RAD, streamed with range requests;
     *                    downloadable)
     *   gsplat.spz       Gaussian Splat in SPZ: legacy, written by builds before gsplat.lod, listed
     *                    only while gsplat.lod is missing (downloadable)
     *   gsplat.bounds    local bounding box of a splat (JSON)
     *   gsplat.export    the splat as one .spz file for other tools, made on demand and never by a
     *                    build: listed only while it exists, not part of the completeness of a
     *                    build, not legacy and not something to render; a build of the entry
     *                    removes it (downloadable)
     *   video.track      the flight track of a GeoVideo (new in 2.22): a GeoJSON Feature, a
     *                    LineString with the time and the values of each position, or a Point when
     *                    there is one position only (application/geo+json, downloadable). The build
     *                    reads the source that the "telemetry" property of the entry names; a
     *                    GeoVideo whose telemetry is "srt" has a build key of its own,
     *                    "<hash>-<digest>", so it never shares a build with a copy of the same
     *                    video that has no subtitle file
     *
     * An artifact: {"role", "path", "kind", "mediaType", "downloadName"?, "index"?, "legacy"?, "fallbackFor"?,
     *              "version", "crs"?}
     *   path          relative to the build root ("root" below), '/'-separated; URLs append it
     *                 to ".../build/{hash}/" and DDBResolveBuildFile takes it
     *   kind          "file", or "dir" for a directory (index names its descriptor file; its
     *                 other files, e.g. tiles, are "<path>/<file>")
     *   mediaType     of the file a client opens: the file, or the index of a directory
     *   downloadName  the file name to offer for a download; absent when the artifact is not one.
     *                 A directory is offered as a ZIP archive of what is in it (tileset.json at
     *                 its root), under this name
     *   index         the descriptor file of a directory, relative to path
     *   legacy        true for an output of an older layout: read when present, never written;
     *                 listed only while the role named by fallbackFor is not listed
     *   fallbackFor   legacy artifacts only: the role this one stands in for ("pointcloud.copc"
     *                 for pointcloud.ept); the entry lists the legacy artifact or that role,
     *                 never both
     *   version       identifies the bytes of the file a client opens (the file, or the index of
     *                 a directory) as they are now: a short lowercase hex string that changes
     *                 whenever a build rewrites or replaces that file, also under the same hash
     *                 (a forced rebuild, a rebuild to a newer layout, a copy from another
     *                 dataset). Opaque: compare it, never parse it. A host can put it in the URLs
     *                 of the artifact and let clients keep what such a URL returns while it is
     *                 the version DDBResolveBuildFile gives. Empty only when the file went away
     *                 while it was read
     *   crs           (new in 2.8) pointcloud.copc only, when the COPC has a CRS (the COPC of a point
     *                 cloud whose CRS is implausible has none): {"name": "WGS 84 /
     *                 UTM zone 33N", "epsg": 32633 or null, "transformed": bool}, the CRS of the
     *                 COPC file (as its header states it). transformed is true when the build
     *                 transformed the points of the source to it: the COPC of a geographic or
     *                 geocentric cloud is built in a metric projected CRS (UTM of its centre, on the
     *                 datum of the cloud when EPSG has one; UPS near the poles; a transverse Mercator
     *                 centred on a cloud that reaches more than 4.5 degrees from the central
     *                 meridian of that zone; a compound source keeps its vertical
     *                 CRS, a geocentric or 3-D geographic one gets the ellipsoidal height). epsg is
     *                 null for a CRS without a code (a compound CRS, a centred transverse Mercator, a
     *                 3-D UTM). The source file and the properties of its entry are not changed
     *
     * The build object of an entry (DDBGetBuildArtifacts, DDBListEntriesEx):
     *   {"buildable": bool, "source": string|null, "hash": string|null, "key": string|null, "root": string|null,
     *    "state": "none"|"pending"|"building"|"complete", "missingDependencies": [string],
     *    "awaitingFiles": bool, "lastAttempt": integer|null, "retryAfter": integer|null,
     *    "artifacts": [artifact]}
     *   buildable  the entry is built, by itself or as a sidecar of its main file (a .dbf of a .shp)
     *   source     dataset-relative path of the entry the artifacts belong to: the entry itself,
     *              or the main file of a sidecar
     *   hash       the content hash of source
     *   key        (new in 2.4) the build key of source, which names its build (URLs: ".../build/{key}/{path}"):
     *              the hash for a type whose build depends on the content only, and "<hash>-<digest>"
     *              (16 hexadecimal characters of the SHA-256 of the entry's "georef" property) for a
     *              model or a splat that has a georeference, so the same file in two places has a
     *              build for each. The pending marker is the entry's, not the content's
     *   root       the absolute build root of source (UTF-8, named by the key); it may not exist yet
     *   state      in this order: "building" a live build holds the build lock of the entry;
     *              "pending" a build waits for missing dependencies; "complete" the artifacts
     *              are complete (as DDBIsBuildComplete); "none" not built, failed or incomplete
     *   missingDependencies, lastAttempt
     *              from the pending marker when there is one (a pending or a building entry),
     *              [] and null otherwise: dataset-relative names, and the time of the last
     *              attempt in Unix seconds (0 when the marker's time is unreadable)
     *   awaitingFiles
     *              the build waits for files the dataset lacks (missingDependencies is not
     *              empty): no timer retries it, adding one of them releases it; the same value
     *              as awaitingFiles of DDBGetPendingBuildInfo, false without a pending marker
     *   retryAfter the Unix second from which DDBBuild with pendingOnly (and no force) retries it:
     *              lastAttempt + the retry backoff (60 s, libddb's rule; a host must not keep a
     *              copy of it). The retry is due when the current time is at or past it, so an
     *              unreadable marker time (lastAttempt 0) is due at once. Null exactly when
     *              lastAttempt is; a value, not a "due now" flag, so a listing stays the same
     *              until the marker changes. It applies only while missingDependencies is
     *              empty: a build that awaits missing files is not retried by a timer, adding
     *              one of them releases it (see DDBGetPendingBuildInfo, awaitingFiles)
     *   artifacts  the artifacts that exist (a directory when its index exists), in the order
     *              of the entry type, its primary output first: the file thumbnails and tiles
     *              are made from (raster.cog, pointcloud.copc or pointcloud.ept, vector.gpkg,
     *              model.bm3d or model.nexus, gsplat.lod, model.3dtiles of a .3tz)
     *   source, hash and root are null, state "none", the arrays empty for an entry that is not
     *   buildable.
     * Reading build objects changes nothing on disk: a stale lock left by a crashed build is not
     * a build and stays in place (DDBIsBuildActive removes it). A call opens the index once; an
     * entry that is not buildable costs no filesystem access. */

    /** The entry types of libddb and what it does with them (new in 2.0).
     * @param output pointer to C-string where to store the JSON array, by id (free with DDBFree).
     *               Each element: {"id": int, "name": string, "buildable": bool,
     *               "thumbnail": "none"|"file"|"build", "sidecarExtensions": [string],
     *               "roles": [string]}
     *                 id                 the entry type value (entries' "type")
     *                 name               its name, as DDBRescan takes it (case-insensitive)
     *                 thumbnail          "file": rendered from the entry's file; "build": from
     *                                    one of its artifacts, once built; "none": no thumbnail
     *                 sidecarExtensions  lowercase extensions, without the dot, of the files that
     *                                    belong to a main file of this type (same folder and
     *                                    stem; the main file's extension in any letter case): a
     *                                    sidecar's build is the main file's
     *                 roles              every artifact role a build of this type can produce,
     *                                    legacy ones included
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS when output is NULL */
    DDB_DLL DDBErr DDBGetEntryTypes(char **output);

    /** The build state and the existing artifacts of several entries, with one index open
     * (new in 2.0). For a host it replaces DDBIsBuildable, DDBIsBuildActive,
     * DDBIsBuildComplete, DDBIsBuildPending, DDBGetPendingBuildInfo and DDBGetBuildStatus.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param paths array of dataset-relative entry paths (exact match; see "Entry paths")
     * @param numPaths number of paths (0 is allowed)
     * @param output pointer to C-string where to store the JSON array, one element per input
     *               path, in input order (free with DDBFree):
     *               {"path", "exists": false} for a path that is not indexed, otherwise
     *               {"path", "exists": true, "hash": string|null (null for a folder),
     *                "type": int, "build": <the build object above>}
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when ddbPath is empty, paths is NULL
     *         or holds a NULL, numPaths is negative or output is NULL; DDBERR_BUSY on database
     *         contention; DDBERR_EXCEPTION otherwise (no database at ddbPath, ...) */
    DDB_DLL DDBErr DDBGetBuildArtifacts(const char *ddbPath, const char **paths, int numPaths, char **output);

    /** A file of a build, checked (new in 2.0): it serves the ".../build/{hash}/{path}" URLs,
     * tiles included. The output is a JSON object,
     * {"path": "<absolute path>", "mediaType": "<type>", "version": "<version>"}:
     * "mediaType" is the media type of the artifact (see DDBGetBuildArtifacts) when the file is
     * the one a client opens (a file artifact, or the index of a directory artifact), and is
     * absent for any other file (the tiles of a directory artifact); "version" is the version
     * of the artifact the file belongs to, as DDBGetBuildArtifacts lists it now (the same for
     * the index and the tiles of a directory artifact), absent only when it cannot be read.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param hash the key of the build ("key" of a build object, new in 2.4): 64 hexadecimal characters, then for a
     *             model or a splat with a georeference '-' and 16 more
     * @param path the file, relative to the build root: an artifact's path, or a file below a
     *             directory artifact ("mvt/3/4/2.pbf"). The dataset path rules apply
     *             (DDBNormalizePath: '/' or '\' separators, no "..", not absolute).
     * @param outPath pointer to C-string where to store the JSON object (UTF-8, free with
     *                DDBFree)
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, the
     *         hash is malformed or the path breaks the path rules (traversal, absolute, ...);
     *         DDBERR_NOTFOUND when no entry has this hash, the path is not inside one of its
     *         artifacts (lock files and scratch folders are not served), the file does not
     *         exist, or a link leads it out of the build root; DDBERR_BUSY on database
     *         contention */
    DDB_DLL DDBErr DDBResolveBuildFile(const char *ddbPath, const char *hash, const char *path, char **outPath);

    /** Copy the build of an entry to another dataset, with its pending marker (new in 2.0):
     * after copying or moving a file between datasets, its artifacts need no rebuild and a
     * deferred build stays deferred. Copies the artifact folders of the types of the source
     * entries with this hash (legacy ones included), each through a scratch folder renamed onto
     * the destination's, which it replaces; the destination's other files are left alone. Holds
     * the destination's build locks while it copies. The destination needs no entry with this
     * hash yet. A copied marker that awaits a file the destination indexes already (same file
     * name, any folder, ignoring case: the rule of the release on add, see
     * DDBGetPendingBuildInfo) is released, as the add of that file came before the copy.
     * @param sourceDdbPath path to the DroneDB database the build is copied from
     * @param destinationDdbPath path to the DroneDB database it is copied to (another dataset)
     * @param hash the key of the build ("key" of a build object)
     * @param output pointer to C-string where to store the JSON (free with DDBFree):
     *               {"hash": string, "key": string, "artifacts": [artifact], "pending": bool}: the
     *               content hash and the key (new in 2.4), the artifacts of the destination after the copy (as in
     *               a build object) and whether it has a pending marker
     * @return DDBERR_NONE on success, also when the source has nothing built (nothing copied);
     *         DDBERR_INVALIDARGS when an argument is NULL or empty, the hash is malformed or
     *         both paths are the same dataset; DDBERR_NOTFOUND when no buildable entry of the
     *         source has this hash; DDBERR_BUILDINPROGRESS when a build of it runs in either
     *         dataset (nothing copied: the destination can build it itself);
     *         DDBERR_RETRYABLE when the destination's disk is (nearly) full
     *         (DDBGetLastErrorReason); DDBERR_BUSY on database contention */
    DDB_DLL DDBErr DDBCopyBuildArtifacts(const char *sourceDdbPath, const char *destinationDdbPath, const char *hash,
                                         char **output);

    /** Training data of a Gaussian splat from an ODM project (new in 2.0): the project's outputs
     * uploaded to the dataset (cameras.json, odm_report/shots.geojson, images/,
     * odm_georeferencing/coords.txt and its point cloud, odm_georeferenced_model.laz or
     * odm_filterpoints/point_cloud.ply) become, in outFolder, a COLMAP sparse model
     * (sparse/0/cameras.bin, images.bin, points3D.bin: binary, little-endian, in the project's
     * projected CRS minus the offset of coords.txt, so in meters with the axes East, North and
     * Up), the images (images/, linked or resized) and georef.json ({"crs": ..., "offset": [e, n, 0]}),
     * which makes a splat trained from the model and uploaded next to that file georeferenced.
     * Brown cameras are exported as OPENCV (its missing third radial term is folded into k1 and
     * k2), perspective ones as RADIAL, fisheye_opencv ones as OPENCV_FISHEYE; an image of any other
     * model, or whose file is missing, is left out with a warning. It only reads the dataset;
     * outFolder is a new or empty folder of the filesystem outside of the dataset, so that no file
     * the export did not make is ever replaced (a second export needs a new or emptied folder). A
     * failed or canceled call may leave a partial outFolder. The call is cancellable
     * (DDBSetThreadCancelToken).
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param folder dataset-relative folder of the ODM project (an entry path, see "Entry paths";
     *        "", NULL and "." for the dataset root)
     * @param outFolder filesystem folder to write (UTF-8), created if missing; it must be missing
     *        or empty and outside of the dataset (links resolved)
     * @param optionsJson NULL, "" or "{}" for the defaults, else a JSON object with the members
     *          "maxImageSize"  whole number from 0, the longest side in pixels of the exported
     *                          images (a smaller image keeps its size); 0 (default) exports the
     *                          originals, linked or copied,
     *          "maxPoints"     whole number from 0 to 10000000, the most points of points3D.bin,
     *                          thinned on a 3D grid (default 100000); 0 writes none. The grid
     *                          holds the points it keeps, so the cap bounds its memory.
     *        A member that is not known, or not a whole number in range, is refused.
     * @param progress optional progress callback (may be NULL): the fraction done and the phase
     *        ("cameras", "points", "images", "model"); a non-zero return cancels the call
     *        (DDBERR_CANCELED). Calls are one at a time, on the calling thread or one of its workers.
     * @param progressUserData opaque pointer forwarded to the progress callback
     * @param output pointer to C-string where to store the JSON object (free with DDBFree):
     *               {"warnings": [string], "images": number, "points": number}: what the user
     *               should know before training (images left out, an approximated lens, no point
     *               cloud, most images looking straight down), the images of the model and its points
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, an
     *         option is refused or outFolder is in the dataset, is a file or is not empty;
     *         DDBERR_NOTFOUND when folder is not in the dataset; DDBERR_EXCEPTION
     *         when a file of the project is missing or unusable (the message names it, coords.txt
     *         included) or no image can be exported (the message gives the reasons);
     *         DDBERR_CANCELED when canceled; DDBERR_BUSY on database contention */
    DDB_DLL DDBErr DDBExportSplatTrainingData(const char *ddbPath, const char *folder, const char *outFolder,
                                              const char *optionsJson, DDBProgressCallback progress,
                                              void *progressUserData, char **output);

    /** A Gaussian splat as one .spz file for other tools (new in 2.0): the dataset file of the entry
     * (PLY, SPLAT or SPZ; KSPLAT, SOG and RAD are not converted) converted to SPZ and kept in the build
     * folder of the entry as the artifact of the role "gsplat.export" (gsplat/export.spz, downloadName
     * "export.spz"). The file is returned as it is while it exists, is not empty and is not older than
     * the dataset file ("cached": true), and made again otherwise. It is made on demand and never by
     * a build: the entry must have been built (its model.rad exists), the artifact is listed
     * only while it exists, and a build of the entry removes it with the rest of gsplat/ (the host
     * calls this again when it needs it).
     * The call holds the build lock of the entry while it looks for and writes the file: it fails
     * with DDBERR_BUILDINPROGRESS while a build of the entry runs (or another export of it), and
     * a build started meanwhile finds the entry locked.
     * The conversion reads the whole dataset file and decodes all its splats in memory (SPZ has
     * no streaming writer): count a few times the size of the file for the peak and run the call
     * as a heavy task. No size is refused. The call is cancellable (DDBSetThreadCancelToken): a
     * canceled call writes nothing, and a conversion that has decoded its splats stops before it
     * encodes them.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param entryPath dataset-relative path of the entry (see "Entry paths")
     * @param output pointer to C-string where to store the JSON object (free with DDBFree):
     *               {"path": string, "role": "gsplat.export", "cached": bool}: the absolute path
     *               of the .spz file (UTF-8), its role, and whether it was already there
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, the entry is
     *         not a Gaussian splat or its format is not converted; DDBERR_NOTFOUND when the entry is not in the
     *         dataset or has no completed build (the message says it is not built); DDBERR_BUILDINPROGRESS
     *         as above; DDBERR_EXCEPTION when the dataset file is missing or cannot be decoded;
     *         DDBERR_RETRYABLE when the disk is (nearly) full (DDBGetLastErrorReason);
     *         DDBERR_CANCELED when canceled; DDBERR_BUSY on database contention */
    DDB_DLL DDBErr DDBExportSplatSpz(const char *ddbPath, const char *entryPath, char **output);

    /** The points of a built point cloud that are inside (or outside) oriented boxes, written as a LAZ file
     * (new in 2.17): at full resolution (every level of detail of the COPC), in the coordinates of the COPC,
     * with the point format, scale, offset, CRS records and extra bytes of the COPC and every field of every
     * point as it is. The file is a plain LAZ 1.4 file (no COPC records), whose header holds the count,
     * the returns and the bounds of the points written. The source is the artifact of the role
     * "pointcloud.copc" of the entry (never the legacy "pointcloud.ept"): the boxes are in the coordinates
     * the viewer shows. The call reads it and does not hold the build lock of the entry (a build replaces the
     * COPC in one step): it works while a build of the entry runs. It is CPU and disk heavy: run it as a heavy
     * task. The output is the same bytes whatever the number of threads, which come from the CPU pool
     * (DDBConfigure "cpuPoolSize"). The file is written in a private folder next to outputPath (".clip-stage-"
     * and 16 characters) and moved to outputPath once whole: a failed or canceled call leaves no file and no
     * folder, and a file it was to replace is unchanged.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param entryPath dataset-relative path of the entry (see "Entry paths")
     * @param outputPath absolute path of the LAZ file to write; its folder must exist, and the file must not
     *                   (unless "overwrite" is true). It may be in the dataset: the call indexes nothing
     * @param optionsJson a JSON object, the members are normative:
     *        "keep"      "inside" | "outside" (required): the points of the volume, or the points that are
     *                    not in it
     *        "match"     "any" (inside at least one box) | "all" (inside every box); default "any"
     *        "boxes"     (required) 1 to 64 objects {"center": [x, y, z], "axes": [[x, y, z], [x, y, z],
     *                    [x, y, z]]}: the centre of the box and its three edges as vectors with their full
     *                    length, at right angles, in the coordinates of the COPC (for a Potree box with
     *                    e = matrixWorld.elements: axes [[e0, e1, e2], [e4, e5, e6], [e8, e9, e10]], center
     *                    [e12, e13, e14]); a point is inside a box when |(p - c) . a| <= |a|^2 / 2 for each
     *                    edge, in double precision
     *        "overwrite" true to replace an output that exists (default false)
     *        "maxBytes"  the most bytes the file may take, a whole number (default: no limit)
     *        Any other member is refused.
     * @param progress NULL for none; else called with the fraction of the points of the COPC read (0 to 1) and
     *                 the phase "clipping"; a non-zero return stops the call (DDBERR_CANCELED, no file)
     * @param progressUserData opaque pointer forwarded to the progress callback
     * @param output pointer to C-string where to store the JSON object (free with DDBFree):
     *               {"points": number, "sourcePoints": number, "bytes": number}: the points written, the
     *               points of the COPC and the size of the file
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, an option is
     *         refused (also a box that is degenerate, not at right angles or not finite), the entry is not a
     *         point cloud, the output names no file (it ends with a separator or is a folder), exists and
     *         "overwrite" is not true, is the COPC itself or has no folder,
     *         or no point is written ("No point of the cloud matches the clip volumes.", or, for the points
     *         outside, "Every point of the cloud matches the clip volumes: nothing is left to export."), all
     *         without a reason; or the file would take more than "maxBytes", with the reason "outputTooLarge"
     *         (DDBGetLastErrorReason): the same call never succeeds with that limit;
     *         DDBERR_NOTFOUND when the entry is not in the dataset or its point cloud is not built (the message
     *         says it is not built); DDBERR_RETRYABLE when the disk is full (the reason "noSpaceOnDevice");
     *         DDBERR_EXCEPTION when the COPC cannot be read; DDBERR_CANCELED when canceled;
     *         DDBERR_BUSY on database contention */
    DDB_DLL DDBErr DDBClipPointCloud(const char *ddbPath, const char *entryPath, const char *outputPath,
                                     const char *optionsJson, DDBProgressCallback progress, void *progressUserData,
                                     char **output);

    /** The exact statistics of the COG of a built GeoRaster, kept next to it (new in 2.11): a COG built before
     * libddb 2.4 has none, and the first call that needs them (DDBGetRasterMetadata, DDBGetRasterValueInfo, the
     * stretch of a non-Byte tile, contours) reads every pixel of the raster. This call makes them before a user
     * asks: one pass over every pixel of the full resolution, every band in one decode, the blocks decoded and
     * summed on several threads (with the arithmetic of the build: the same values a build of the entry would
     * write, for integer samples), written in the sidecar of the COG. The statistics count only the pixels the
     * raster shows fully opaque: an alpha band of any type hides from every band but itself the pixels whose alpha
     * is not its opaque value (255 for an alpha of 0 .. 255 in any sample type), else a dataset mask those where it
     * is not 255. Statistics files counted with the rules before (an alpha band hid pixels only under GDAL's mask
     * rule, and only where it was 0: the files of "version" 2) are not used: such a COG has none, and the call
     * counts them again without building the COG. A COG that has them already is not read
     * ("status": "present"); an entry without a complete build is left alone ("status": "notBuilt": its build
     * will write them). The "statistics" member of the raster.cog artifact (DDBGetBuildArtifacts) says whether
     * the COG has them. The call holds the build lock of the entry meanwhile: it fails with DDBERR_BUILDINPROGRESS
     * while a build of the entry runs. It is cancellable (DDBSetThreadCancelToken, or the progress callback
     * returning non-zero): a canceled call writes nothing.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param entryPath dataset-relative path of the entry (see "Entry paths")
     * @param optionsJson NULL, "" or a JSON object: {"threads": n} the most threads of the pass (a whole number from
     *                    0; 0 or absent: DDB_STATS_THREADS, by default 8), taken from the CPU pool (DDBConfigure
     *                    "cpuPoolSize"), the calling thread one of them
     * @param progress NULL for none; else called with the fraction done (0 to 1) and the phase "statistics"
     * @param progressUserData opaque pointer forwarded to the progress callback
     * @param output pointer to C-string where to store the JSON object (free with DDBFree):
     *               {"status": "computed" | "present" | "notBuilt"}
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, an option is
     *         refused or the entry is not a GeoRaster; DDBERR_NOTFOUND when the entry is not in the dataset;
     *         DDBERR_BUILDINPROGRESS as above; DDBERR_EXCEPTION when the COG cannot be read;
     *         DDBERR_CANCELED when canceled; DDBERR_BUSY on database contention */
    DDB_DLL DDBErr DDBBuildRasterStatistics(const char *ddbPath, const char *entryPath, const char *optionsJson,
                                            DDBProgressCallback progress, void *progressUserData, char **output);

    /** Options for DDBListEntriesEx (new in 2.0). Set structSize to sizeof(DDBListEntriesOptions)
     * and every other field explicitly. A later version may append fields: a library that does not
     * know them rejects a struct whose unknown bytes are not zero (DDBERR_INVALIDARGS). */
    typedef struct {
        uint32_t structSize; // sizeof(DDBListEntriesOptions)
        bool recursive;      // the whole subtree of the folder (true) or its children only (false)
        bool withDetails;    // full entries (true) or path, hash, type, mtime, size, depth (false)
        bool withBuild;      // each entry gets its "build" object (see the build manifest above)
        uint8_t reserved;    // must be 0: a later version may give it a meaning (DDBERR_INVALIDARGS otherwise)
    } DDBListEntriesOptions;

    DDB_STATIC_ASSERT(sizeof(DDBListEntriesOptions) == 8, "DDBListEntriesOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBListEntriesOptions, structSize) == 0, "DDBListEntriesOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBListEntriesOptions, recursive) == 4, "DDBListEntriesOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBListEntriesOptions, withDetails) == 5, "DDBListEntriesOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBListEntriesOptions, withBuild) == 6, "DDBListEntriesOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBListEntriesOptions, reserved) == 7, "DDBListEntriesOptions layout");

    /** DDBListEntries with options (new in 2.0): with withBuild false the output is DDBListEntries',
     * byte for byte; with withBuild true every entry also has "build", its build object (see
     * the build manifest above), read with the same index connection, so a listing with build
     * states is one call.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param folder dataset-relative folder ("", NULL and "." for the dataset root; an entry path, see
     *        "Entry paths"); a file selects itself
     * @param namePattern file name pattern as DDBListEntries takes it, "" or NULL for every name
     * @param types comma-separated entry types as DDBListEntries takes them, "" or NULL for all
     * @param options see DDBListEntriesOptions
     * @param output pointer to C-string where to store the JSON array, sorted by path (free
     *               with DDBFree)
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when ddbPath is empty, options is NULL
     *         or has a structSize below 8, a non-zero reserved byte or unknown non-zero fields,
     *         types holds an unknown type
     *         or output is NULL; DDBERR_BUSY on database contention */
    DDB_DLL DDBErr DDBListEntriesEx(const char *ddbPath, const char *folder, const char *namePattern,
                                    const char *types, const DDBListEntriesOptions *options, char **output);

    /** Add metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param path Entry path (see "Entry paths") to associate metadata with (or "" to add metadata to the DroneDB database itself)
     *  @param key Metadata key
     *  @param data Metadata data (JSON)
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaAdd(const char *ddbPath, const char *path, const char *key, const char *data, char **output);

    /** Set metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param path Entry path (see "Entry paths") to associate metadata with (or "" to add metadata to the DroneDB database itself)
     *  @param key Metadata key
     *  @param data Metadata data (JSON)
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaSet(const char *ddbPath, const char *path, const char *key, const char *data, char **output);

    /** Remove metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param id UUID of the metadata item to remove
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaRemove(const char *ddbPath, const char *id, char **output);

    /** Get metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param path Entry path (see "Entry paths") to retrieve metadata from (or "" to get metadata from the DroneDB database itself)
     *  @param key Metadata key
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaGet(const char *ddbPath, const char *path, const char *key, char **output);

    /** Unset metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param path Entry path (see "Entry paths") to unset metadata for (or "" to unset metadata for the DroneDB database itself)
     *  @param key Metadata key
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaUnset(const char *ddbPath, const char *path, const char *key, char **output);

    /** List metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param path Entry path (see "Entry paths") to list metadata for (or "" to list metadata for the DroneDB database itself)
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaList(const char *ddbPath, const char *path, char **output);

    /** Dump metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param ids List of IDs to include in the dump (JSON array of strings) or "[]" to dump all
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaDump(const char *ddbPath, const char *ids, char **output);

    /** Restore metadata
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param dump JSON dump generated with DDBMetaDump; the "path" of each row is an entry path
     *         (see "Entry paths") or "" for the dataset itself
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBMetaRestore(const char *ddbPath, const char *dump, char **output);

    /** Generate STAC
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param entry path of entry in DroneDB database to generate a STAC item for (an entry path, see "Entry paths"; can be empty)
     *  @param stacCollectionRoot Absolute URL of the STAC collection
     *  @param id STAC asset ID to use instead of folder name (must be unique for entire catalog)
     *  @param stacCatalogRoot Absolute URL of the STAC catalog
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBStac(const char *ddbPath, const char *entry, const char *stacCollectionRoot, const char *id, const char *stacCatalogRoot, char **output);

    /** Generate a STAC API ItemCollection (GeoJSON FeatureCollection of STAC Items)
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param stacCollectionRoot Absolute URL of the STAC collection
     *  @param id STAC collection ID to use instead of folder name (must be unique for entire catalog)
     *  @param stacCatalogRoot Absolute URL of the STAC catalog
     *  @param bbox optional bounding box filter "minX,minY,maxX,maxY" (EPSG:4326), can be empty
     *  @param datetime optional RFC 3339 datetime or interval "start/end" (".." for open ends), can be empty
     *  @param limit maximum number of items to return (<= 0 defaults to 10)
     *  @param offset number of items to skip (paging)
     *  @param output pointer to C-string where to store result (JSON) */
    DDB_DLL DDBErr DDBStacItemCollection(const char *ddbPath, const char *stacCollectionRoot, const char *id, const char *stacCatalogRoot, const char *bbox, const char *datetime, int limit, int offset, char **output);

    /** Data-only STAC (new in 2.0): the document of DDBStac with id NULL, without any member
     *  built from a URL or an ID, which the caller (Registry) owns: no "id", "collection" or
     *  "links", and no asset "href". Everything else is the same: an Item keeps its entry path
     *  as properties.title and as the key of its data asset, a Collection takes its title from
     *  the dataset name or else the dataset folder name.
     *  @param ddbPath path to the source DroneDB database (parent of ".ddb")
     *  @param entry path of the entry to generate a STAC Item for (an entry path, see "Entry paths"); NULL or "" for the Collection
     *  @param output pointer to C-string where to store result (JSON, free with DDBFree)
     *  @return DDBERR_NONE on success, DDBERR_NOTFOUND if no entry has this path,
     *          DDBERR_INVALIDARGS when ddbPath or output is NULL, an error otherwise */
    DDB_DLL DDBErr DDBStacData(const char* ddbPath, const char* entry, char** output);

    /** Data-only STAC ItemCollection (new in 2.0): the document of DDBStacItemCollection
     *  without "links", and with data-only features (DDBStacData). numberMatched and
     *  numberReturned are kept. bbox, datetime, limit and offset are those of
     *  DDBStacItemCollection.
     *  @param output pointer to C-string where to store result (JSON, free with DDBFree)
     *  @return DDBERR_NONE on success, DDBERR_INVALIDARGS when ddbPath or output is NULL or bbox
     *          is not 4 numbers, an error otherwise */
    DDB_DLL DDBErr DDBStacItemCollectionData(const char* ddbPath,
                                             const char* bbox,
                                             const char* datetime,
                                             int limit,
                                             int offset,
                                             char** output);
    /** Get raster info including bands, detected sensor, presets, and "indexLayer": the spectral
     *  indices the WMS vegetation-index layer (DDBRenderRasterIndex) can render from the raster,
     *  as an array of names in the layer's order, a subset of ["NDVI", "NDRE", "NDWI", "SAVI",
     *  "EVI"], [] when the raster has none. A raster has an index when its bands are named by its
     *  sensor profile (or it has five or more unnamed data bands, read as R, G, B, Red edge, NIR)
     *  and, for SAVI and EVI, which need reflectance, when its data is floating point:
     *  DDBRenderRasterIndex refuses the others. "detectedSensor" is the id of the sensor profile
     *  and "detectedSensorName" (new in 2.4) its name, absent when no profile matched.
     *  "algorithms", "colormaps" and "autoBands" (new in 2.11) are those of DDBGetRasterMetadata without a band
     *  filter: the formulas (those the raster cannot compute disabled with their reason), the colormaps and the
     *  bands found for the formulas. They come from the metadata of the raster alone, so a host can list them at
     *  once, without waiting for the statistics DDBGetRasterMetadata computes from the pixels.
     * @param path Path to raster file
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success; DDBERR_EXCEPTION with the reason "invalidContent" (new in 2.16.2, see
     *         DDBGetLastErrorReason) for a file whose content is not a raster it reads; an error otherwise */
    DDB_DLL DDBErr DDBGetRasterInfo(const char *path, char **output);

    /** Get raster statistics and histogram for a band or formula, and the list of formulas ("algorithms"):
     * each item has "requiredBands" (new in 2.4: the names of the bands the formula reads, ["Red", "NIR"])
     * and "category" (new in 2.4: "rgb", "multispectral" or "thermal"), next to "disabled" and "disabledReason"
     * @param path Path to raster file
     * @param formula Optional formula (e.g., "NDVI"), NULL for raw bands
     * @param bandFilter Band order (e.g., "RGB", "RGBNRe"), NULL for auto-detect
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for a formula that does not exist or that
     *         the raster cannot compute (DDBGetLastError: "Unknown formula: X", "Requires bands: RN");
     *         DDBERR_EXCEPTION with the reason "invalidContent" (new in 2.16.2) for a file whose content is not a
     *         raster it reads; an error otherwise */
    DDB_DLL DDBErr DDBGetRasterMetadata(const char *path, const char *formula, const char *bandFilter, char **output);

    /** Generate memory thumbnail with band mapping, formula, and stretch
     * @param filePath Path to raster file
     * @param size Thumbnail size in pixels
     * @param preset Preset ID (e.g., "true-color"), or NULL
     * @param bands Comma-separated band indices (e.g., "4,3,2"), or NULL
     * @param formula Formula ID (e.g., "NDVI"), or NULL
     * @param bandFilter Band order (e.g., "RGB"), or NULL for auto-detect
     * @param colormap Colormap ID (e.g., "rdylgn"), or NULL for default
     * @param rescale Rescale range "min,max" (e.g., "-1,1"), or NULL for auto
     * @param outBuffer Pointer to output buffer (caller frees with DDBVSIFree)
     * @param outBufferSize Pointer to receive buffer size
     * @return DDBERR_NONE on success, an error otherwise
     *
     * An R-JPEG (FLIR or DJI) with a colormap and a thermal formula (CELSIUS, KELVIN, FAHRENHEIT) or none is drawn from
     * the temperatures of its raw thermal data (changed in 2.4), in the unit of the formula, over the rescale or else the
     * minimum to the maximum of the image: the hottest pixel has the last colour of the colormap. Its size is that of
     * the raw thermal image. The raw counts of a DJI R-JPEG are not temperatures (they need DJI's own conversion, which
     * libddb does not have): they are coloured from their minimum to their maximum, the formula gives them no unit and
     * the rescale applies only without a formula.
     *
     * Another raster with a colormap and no formula (changed in 2.4, with no new export): when it
     * shows exactly one band (a raster of one data band, or bands or a preset that name one band, the same one three
     * times included), the RGBA picture of that band with the colormap, as DDBMemoryTileEx and DDBExportRaster3 draw
     * it: over the rescale, else over the minimum to the maximum of the band, in its physical values (raw * scale +
     * offset), a pixel with no data transparent, and an error for a colormap that does not exist. The minimum and the
     * maximum are those of the default stretch of a thumbnail: exact when they are known or the band has at most
     * 2048 x 2048 pixels, else those of a sample of at most that many pixels, so the thumbnail of a large raster can
     * differ slightly from its tiles until its statistics are known. With several bands the colormap is ignored. A
     * library older than 2.4 draws the band grey and ignores the colormap. */
    DDB_DLL DDBErr DDBGenerateMemoryThumbnailEx(const char *filePath, int size,
                                                 const char *preset, const char *bands,
                                                 const char *formula, const char *bandFilter,
                                                 const char *colormap, const char *rescale,
                                                 uint8_t **outBuffer, int *outBufferSize);

    /** Generate memory tile with band mapping, formula, and stretch
     * @param inputPath Path to raster file
     * @param tz Zoom level
     * @param tx X coordinate
     * @param ty Y coordinate
     * @param tileSize Tile size in pixels
     * @param tms TMS numbering
     * @param forceRecreate Force regeneration
     * @param inputPathHash Hash for caching
     * @param preset Preset ID, or NULL
     * @param bands Comma-separated band indices, or NULL
     * @param formula Formula ID, or NULL
     * @param bandFilter Band order, or NULL
     * @param colormap Colormap ID, or NULL
     * @param rescale Rescale range, or NULL
     * @param outBuffer Pointer to output buffer (caller frees with DDBVSIFree)
     * @param outBufferSize Pointer to receive buffer size
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for a formula that does not exist or that
     *         the raster cannot compute (DDBGetLastError: "Unknown formula: X", "Requires bands: RN"); an error otherwise
     *
     * A colormap without a formula (changed in 2.4, with no new export): when the tile shows exactly
     * one band (a raster of one data band, a DEM, or bands or a preset that name one band, the same one three times
     * included), the tile is the RGBA picture of that band with the colormap, the picture DDBExportRaster3 writes:
     * over the rescale, else over the default stretch of the band (its minimum to its maximum over the whole raster,
     * with the NoData of the options), in its physical values (raw * scale + offset), a pixel with no data
     * transparent; a colormap that does not exist is an error (DDBERR_INVALIDARGS from DDBMemoryTileEx2). An 8-bit
     * band is stretched as any other. With several bands the colormap is ignored. A library older than 2.4 draws
     * the band grey and ignores the colormap and the rescale of a tile without a formula. */
    DDB_DLL DDBErr DDBMemoryTileEx(const char *inputPath,
                                    int tz, int tx, int ty,
                                    int tileSize, bool tms,
                                    bool forceRecreate, const char *inputPathHash,
                                    const char *preset, const char *bands,
                                    const char *formula, const char *bandFilter,
                                    const char *colormap, const char *rescale,
                                    uint8_t **outBuffer, int *outBufferSize);

    /** Validate merge-multispectral inputs
     * @param paths Array of input file paths
     * @param numPaths Number of input file paths
     * @param output Pointer to receive JSON validation result (caller frees with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBValidateMergeMultispectral(const char **paths, int numPaths, char **output);

    /** Preview merge-multispectral result
     * @param paths Array of input file paths
     * @param numPaths Number of input file paths
     * @param previewBands Comma-separated band indices for RGB preview (e.g., "3,2,1")
     * @param thumbSize Preview size in pixels
     * @param outBuffer Pointer to output buffer (caller frees with DDBVSIFree)
     * @param outBufferSize Pointer to receive buffer size
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBPreviewMergeMultispectral(const char **paths, int numPaths,
                                                 const char *previewBands, int thumbSize,
                                                 uint8_t **outBuffer, int *outBufferSize);

    /** Merge single-band rasters into multi-band GeoTIFF
     * @param paths Array of input file paths
     * @param numPaths Number of input file paths
     * @param outputPath Output GeoTIFF file path. An output that exists is refused (new in 2.4;
     *        DDBMergeMultispectralEx replaces it when asked), and so is one that is an input.
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBMergeMultispectral(const char **paths, int numPaths, const char *outputPath);

    /** Options for DDBMergeMultispectralEx (new in 2.4). Set structSize to sizeof(DDBMergeMultispectralOptions) and every
     * other field explicitly. A later version may append fields: a library that does not know them
     * rejects a struct whose unknown bytes are not zero (DDBERR_INVALIDARGS). */
    typedef struct {
        uint32_t structSize; // sizeof(DDBMergeMultispectralOptions)
        bool overwrite;      // replace an output that exists (true) or refuse it (false)
        uint8_t reserved[3]; // must be 0: a later version may give them a meaning (DDBERR_INVALIDARGS otherwise)
    } DDBMergeMultispectralOptions;

    DDB_STATIC_ASSERT(sizeof(DDBMergeMultispectralOptions) == 8, "DDBMergeMultispectralOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBMergeMultispectralOptions, structSize) == 0, "DDBMergeMultispectralOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBMergeMultispectralOptions, overwrite) == 4, "DDBMergeMultispectralOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBMergeMultispectralOptions, reserved) == 5, "DDBMergeMultispectralOptions layout");

    /** DDBMergeMultispectral with options (new in 2.4): an output that exists is replaced when
     * options->overwrite is true. The merge is written beside outputPath in a private folder and
     * replaces the existing output in one rename once it is complete: a failed call leaves it as
     * it was.
     * @param paths, numPaths, outputPath as DDBMergeMultispectral
     * @param options see DDBMergeMultispectralOptions
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, fewer
     *         than 2 paths are given, options is NULL or has a structSize below 8, a non-zero
     *         reserved byte or unknown non-zero fields, or outputPath is one of the inputs (with or
     *         without overwrite); DDBERR_EXCEPTION when outputPath exists and overwrite is false,
     *         and on any other failure */
    DDB_DLL DDBErr DDBMergeMultispectralEx(const char **paths, int numPaths, const char *outputPath,
                                           const DDBMergeMultispectralOptions *options);

    /** Validate that source and reference rasters are compatible for alignment.
     * @param sourcePath Absolute path to source GeoTIFF
     * @param referencePath Absolute path to reference GeoTIFF
     * @param output Pointer to C-string to receive JSON (caller frees with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBValidateAlignRaster(const char *sourcePath,
                                          const char *referencePath,
                                          char **output);

    /** Align source GeoTIFF to reference GeoTIFF and write the aligned output.
     * @param sourcePath Absolute path to source GeoTIFF
     * @param referencePath Absolute path to reference GeoTIFF
     * @param outputPath Absolute path for the aligned output: a GeoTIFF in the CRS and with the
     *   pixel size and the bands (alpha included) of the source, compressed without loss; only
     *   its georeference changes (in 2.0 it was a COG in EPSG:3857, JPEG compressed).
     *   An output that exists is refused (new in 2.4; DDBAlignRasterEx replaces it when asked),
     *   and so is one that is the source or the reference.
     * @param mode "similarity" (default) or "translation"
     * @param output Pointer to C-string to receive JSON AlignResult (caller frees with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBAlignRaster(const char *sourcePath,
                                  const char *referencePath,
                                  const char *outputPath,
                                  const char *mode,
                                  char **output);

    /** Options for DDBAlignRasterEx (new in 2.4). Set structSize to sizeof(DDBAlignRasterOptions) and every
     * other field explicitly. A later version may append fields: a library that does not know them
     * rejects a struct whose unknown bytes are not zero (DDBERR_INVALIDARGS). */
    typedef struct {
        uint32_t structSize; // sizeof(DDBAlignRasterOptions)
        bool overwrite;      // replace an output that exists (true) or refuse it (false)
        uint8_t reserved[3]; // must be 0: a later version may give them a meaning (DDBERR_INVALIDARGS otherwise)
    } DDBAlignRasterOptions;

    DDB_STATIC_ASSERT(sizeof(DDBAlignRasterOptions) == 8, "DDBAlignRasterOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBAlignRasterOptions, structSize) == 0, "DDBAlignRasterOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBAlignRasterOptions, overwrite) == 4, "DDBAlignRasterOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBAlignRasterOptions, reserved) == 5, "DDBAlignRasterOptions layout");

    /** DDBAlignRaster with options (new in 2.4): an output that exists is replaced when
     * options->overwrite is true, in one rename once the new GeoTIFF is complete (a failed call leaves
     * it as it was).
     * @param sourcePath, referencePath, outputPath, mode, output as DDBAlignRaster
     * @param options see DDBAlignRasterOptions
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, mode is
     *         unknown, options is NULL or has a structSize below 8, a non-zero reserved byte or
     *         unknown non-zero fields, or outputPath is the source or the reference (with or
     *         without overwrite), and (new in 2.16.2) when the rasters cannot be aligned: they do not
     *         share enough of the same area, one has nothing to match, or the transform found is not
     *         a georeferencing error ("Alignment failed: ..."; DDBERR_EXCEPTION before, as a fault);
     *         DDBERR_EXCEPTION when outputPath exists and overwrite is false, and on any other failure */
    DDB_DLL DDBErr DDBAlignRasterEx(const char *sourcePath,
                                    const char *referencePath,
                                    const char *outputPath,
                                    const char *mode,
                                    const DDBAlignRasterOptions *options,
                                    char **output);

    /** Export raster with visualization params applied as GeoTIFF
     * @param inputPath Path to source raster file
     * @param outputPath Path for the output GeoTIFF file
     * @param preset Preset ID, or NULL
     * @param bands Comma-separated band indices, or NULL
     * @param formula Formula ID (e.g., "NDVI"), or NULL
     * @param bandFilter Band order (e.g., "RGB"), or NULL
     * @param colormap Colormap ID (e.g., "rdylgn"), or NULL
     * @param rescale Rescale range "min,max", or NULL
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for a formula that does not exist or that
     *         the raster cannot compute (DDBGetLastError: "Unknown formula: X", "Requires bands: RN"); an error otherwise */
    DDB_DLL DDBErr DDBExportRaster(const char *inputPath, const char *outputPath,
                                    const char *preset, const char *bands,
                                    const char *formula, const char *bandFilter,
                                    const char *colormap, const char *rescale);

    /** Export raster with visualization params applied as GeoTIFF, block-windowed.
     * Unlike DDBExportRaster, the formula branch processes the raster in tiles so
     * peak memory is bounded by O(tileSize^2 * bandCount) instead of O(width*height).
     * Supports incremental progress reporting and cooperative cancellation.
     * @param inputPath Path to source raster file
     * @param outputPath Path for the output GeoTIFF file
     * @param preset Preset ID, or NULL
     * @param bands Comma-separated band indices, or NULL
     * @param formula Formula ID (e.g., "NDVI"), or NULL
     * @param bandFilter Band order (e.g., "RGB"), or NULL
     * @param colormap Colormap ID (e.g., "rdylgn"), or NULL
     * @param rescale Rescale range "min,max", or NULL
     * @param tileSize Tile size in pixels for windowed processing; 0 = auto
     * @param progress Optional progress callback (may be NULL)
     * @param progressUserData Opaque pointer forwarded to the progress callback
     * @return DDBERR_NONE on success, DDBERR_CANCELED if canceled; DDBERR_INVALIDARGS for a formula that does not exist or that
     *         the raster cannot compute (DDBGetLastError: "Unknown formula: X", "Requires bands: RN"); an error otherwise */
    DDB_DLL DDBErr DDBExportRaster2(const char *inputPath, const char *outputPath,
                                    const char *preset, const char *bands,
                                    const char *formula, const char *bandFilter,
                                    const char *colormap, const char *rescale,
                                    int tileSize,
                                    DDBProgressCallback progress, void *progressUserData);

    /** Options of the raster value exports (new in 2.4): the NoData value that replaces the one of the band
     * (FR-RAS-31), the formula of the values and a WGS84 window. One type for every endpoint, not a
     * parameter per endpoint. A NULL options pointer is every option unset. Set structSize to
     * sizeof(DDBRasterOptions) and every other field explicitly. A later version may append fields: a
     * library that does not know them rejects a struct whose unknown bytes are not zero
     * (DDBERR_INVALIDARGS). */
    typedef struct {
        uint32_t structSize;   /* sizeof(DDBRasterOptions) */
        uint32_t flags;        /* DDB_RASTER_OPT_* bits: which of the fields below are set */
        double nodata;         /* with DDB_RASTER_OPT_NODATA: a finite NoData value that replaces the NoData value of every band */
        double bbox[4];        /* with DDB_RASTER_OPT_BBOX: minLon, minLat, maxLon, maxLat (WGS84). The window of the value
                                  info (its estimate of the export) and, new in 2.4, the part of the raster that
                                  DDBExportRaster3 exports; the other calls ignore it */
        const char *formula;   /* the formula of the values (an index for the default stretch of value info; a thermal
                                  formula, CELSIUS, KELVIN or FAHRENHEIT (new in 2.4), for the unit of the values of
                                  value info, a point, an area, a profile and contours (all in the unit of the
                                  formula, converted from the unit of the band, D-022) and of a tile, a thumbnail
                                  and an export), or NULL */
        const char *rescaleUnit; /* new in 2.4: with a thermal formula, the unit of the rescale string of a tile,
                                  thumbnail or export ("K", "C", "F", "degC", "Kelvin"...): ddb converts the
                                  rescale to the unit of the formula. NULL (or no thermal formula): the rescale is
                                  in the unit of the formula. A structSize that stops before this field (a caller
                                  built before 2.4) leaves it NULL. */
    } DDBRasterOptions;

    /** DDBRasterOptions::flags */
    #define DDB_RASTER_OPT_NODATA 0x1u
    #define DDB_RASTER_OPT_BBOX   0x2u

    /** DDBGetRasterValueInfo with options (new in 2.4). The info also has the exact range of the pixels that
     * have a value (not NoData, shown fully opaque by the raster: see DDBBuildRasterStatistics) in the units of the band (valueMin, valueMax: raw * scale + offset), "nodata" (the value
     * that applies), "nodataInvalid" (the NoData value of the band cannot be held by its type),
     * "pixelCount" and "validPixelCount", "windowPixelCount" (with the bbox option: the source pixels in
     * it) and "stretch": the default stretch (one {min, max} per band, one for an index, none for a Byte
     * raster of several bands). Changed in 2.4.1: for a thermal raster that the GDAL statistics cannot serve, the
     * values are read a window at a time (a 5.38 GB peak became 142 MB), with the same output.
     * @param filePath Path to the raster (the source file: its values and statistics are those of the file)
     * @param options see DDBRasterOptions, or NULL
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for a formula that does not exist or that the raster
     *         cannot compute, or invalid options; an error otherwise */
    DDB_DLL DDBErr DDBGetRasterValueInfoEx(const char *filePath, const DDBRasterOptions *options, char **output);

    /** DDBGetRasterValueInfoEx of the file of an entry of a dataset (new in 2.12), with the same output. The exact
     * statistics of a GeoRaster are those its COG build counted in the uploaded file (the "sourceStatistics" member of
     * the raster.cog artifact, DDBGetBuildArtifacts) when the build has them and the file is still the one the entry
     * was indexed from (same size and modification time): no pixel is read for them. Otherwise, and with a NoData
     * override, the call reads them as DDBGetRasterValueInfoEx does.
     * @param ddbPath path to a DroneDB database (parent of ".ddb")
     * @param entryPath dataset-relative path of the entry (see "Entry paths")
     * @param options see DDBRasterOptions, or NULL
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS as DDBGetRasterValueInfoEx, or when an argument is NULL or
     *         empty; DDBERR_NOTFOUND when the entry is not in the dataset; DDBERR_BUSY on database contention; an
     *         error otherwise */
    DDB_DLL DDBErr DDBGetRasterValueInfoEx2(const char *ddbPath, const char *entryPath, const DDBRasterOptions *options,
                                            char **output);

    /** The value of the raster at a map coordinate (new in 2.4): the pixel of the file under the WGS84 point,
     * found with the one geo-to-pixel conversion of libddb (the point is moved to the CRS of the file and
     * converted with the inverse geotransform of the file), in the units of the band.
     * @param filePath Path to the raster
     * @param lon Longitude (WGS84)
     * @param lat Latitude (WGS84)
     * @param options see DDBRasterOptions (nodata), or NULL
     * @param output Pointer to receive JSON string (caller must free with DDBFree): the schema of
     *        DDBGetRasterPointValue plus "lon" and "lat"
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS when the point is outside the raster or its pixel has
     *         no value, an error otherwise */
    DDB_DLL DDBErr DDBGetRasterPointValueEx(const char *filePath, double lon, double lat,
                                            const DDBRasterOptions *options, char **output);

    /** Value statistics for a WGS84 rectangle (new in 2.4): the pixels of the file whose centre is inside it
     * ("bounds" are those pixels), in the units of the band. Changed in 2.4.1: the rectangle is read in windows
     * (at most about 40 MB of pixel buffers, whatever its size); up to 2^23 values the output is identical to
     * 2.4.0, above that count, min, max and median are exact and mean and std within a relative 2e-6.
     * @param filePath Path to the raster
     * @param minLon, minLat, maxLon, maxLat The rectangle (WGS84)
     * @param options see DDBRasterOptions (nodata), or NULL
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS when no pixel of the rectangle has a value, an error
     *         otherwise */
    DDB_DLL DDBErr DDBGetRasterAreaStatsEx(const char *filePath, double minLon, double minLat,
                                           double maxLon, double maxLat,
                                           const DDBRasterOptions *options, char **output);

    /** DDBGetRasterPointValue with options (new in 2.4): the value at a PIXEL of the raster, for a raster that
     * has no map (an R-JPEG: a pixel of its raw thermal grid). The NoData value of the options replaces the one
     * of the band (a pixel whose raw sample equals it has no value); a thermal formula (CELSIUS, KELVIN, FAHRENHEIT) gives
     * the value in its unit, converted from the unit of the band (D-022), and the result says it in "unit".
     * NULL options are DDBGetRasterPointValue (plus "unit"). The bbox of the options is not used.
     * The value of a pixel of an R-JPEG (FLIR or DJI) is the temperature of its raw thermal data with the calibration,
     * never the byte of the colour preview. An R-JPEG whose raw counts have no conversion (a DJI R-JPEG: its raw counts
     * need DJI's own conversion, which libddb does not have; a FLIR R-JPEG without the Planck constants in its file)
     * gives its raw count with no unit ("unit": ""), and one without raw data its colour byte with no unit; a thermal
     * formula is then DDBERR_INVALIDARGS (no thermal calibration). Changed in 2.4: they were labelled in degrees
     * Celsius (the raw counts of a DJI R-JPEG through FLIR's default Planck constants).
     * @param filePath Path to the raster
     * @param x, y The pixel
     * @param options see DDBRasterOptions (nodata, formula), or NULL
     * @param output Pointer to receive JSON string (caller must free with DDBFree): the schema of
     *        DDBGetRasterPointValue plus "unit"
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when the pixel is outside the raster or has no value,
     *         for a formula that does not exist or is not a thermal one, or invalid options; an error otherwise */
    DDB_DLL DDBErr DDBGetRasterPointValuePixelEx(const char *filePath, int x, int y,
                                                 const DDBRasterOptions *options, char **output);

    /** DDBGetRasterAreaStats with options (new in 2.4): the statistics of a rectangle of PIXELS, for a raster
     * that has no map (an R-JPEG). The options as for DDBGetRasterPointValuePixelEx: the NoData value leaves its
     * pixels out, a thermal formula gives the statistics in its unit ("unit"). NULL options are
     * DDBGetRasterAreaStats. Changed in 2.4.1: read in windows, as DDBGetRasterAreaStatsEx.
     * @param filePath Path to the raster
     * @param x0, y0, x1, y1 The rectangle (inclusive pixels)
     * @param options see DDBRasterOptions (nodata, formula), or NULL
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when no pixel of the rectangle has a value, for a
     *         formula that does not exist or is not a thermal one, or invalid options; an error otherwise */
    DDB_DLL DDBErr DDBGetRasterAreaStatsPixelEx(const char *filePath, int x0, int y0, int x1, int y1,
                                                const DDBRasterOptions *options, char **output);

    /** DDBGetRasterProfile with options (new in 2.4): the NoData value of the options replaces the one of the band.
     * A thermal formula (CELSIUS, KELVIN, FAHRENHEIT) gives the samples, their statistics and "unit" in its unit,
     * converted from the unit of the band (D-022; new in 2.4). */
    DDB_DLL DDBErr DDBGetRasterProfileEx(const char *filePath, const char *geoJsonLineString, int samples,
                                         const DDBRasterOptions *options, char **output);

    /** DDBGenerateContours with options (new in 2.4): the NoData value of the options replaces the one of the
     * band; the levels, the statistics and the elevations of the output are in the units of the band
     * (raw * scale + offset), or in the unit of a thermal formula of the options (CELSIUS, KELVIN, FAHRENHEIT,
     * converted from the unit of the band: interval, minElev, maxElev and baseOffset are in it too; D-022, new in 2.4).
     * Any other formula of the options (an index) is ignored: the contours are those of the band; a
     * formula that does not exist is DDBERR_INVALIDARGS. */
    DDB_DLL DDBErr DDBGenerateContoursEx(const char *rasterPath, double interval, int count, double baseOffset,
                                         double minElev, double maxElev, double simplifyTolerance, int bandIndex,
                                         const DDBRasterOptions *options, char **output);

    /** DDBGenerateContoursEx with progress (new in 2.4): the output says when the lines were cut at the most a
     * result holds ("truncated": true, "featureCap": the number of lines; both new in 2.4, and also in the output of
     * DDBGenerateContours and DDBGenerateContoursEx).
     * @param progress Called with the fraction done in [0,1] and the phase ("statistics", "levels", "lines"); a
     *                 non-zero return cancels the call (DDBERR_CANCELED). NULL: no progress.
     * @param progressUserData Passed to progress */
    DDB_DLL DDBErr DDBGenerateContoursEx2(const char *rasterPath, double interval, int count, double baseOffset,
                                          double minElev, double maxElev, double simplifyTolerance, int bandIndex,
                                          const DDBRasterOptions *options, DDBProgressCallback progress,
                                          void *progressUserData, char **output);

    /** DDBGenerateMemoryThumbnailEx with options (new in 2.4): the NoData value of the options replaces the one
     * of the bands (a pixel equal to it is transparent and out of the stretch). */
    DDB_DLL DDBErr DDBGenerateMemoryThumbnailEx2(const char *filePath, int size,
                                                  const char *preset, const char *bands,
                                                  const char *formula, const char *bandFilter,
                                                  const char *colormap, const char *rescale,
                                                  const DDBRasterOptions *options,
                                                  uint8_t **outBuffer, int *outBufferSize);

    /** DDBMemoryTileEx with options (new in 2.4): the NoData value of the options replaces the one of the bands
     * (a pixel equal to it is transparent and out of the stretch). The tile is a PNG: DDBMemoryTileEx3 takes the
     * format. */
    DDB_DLL DDBErr DDBMemoryTileEx2(const char *inputPath,
                                     int tz, int tx, int ty,
                                     int tileSize, bool tms,
                                     bool forceRecreate, const char *inputPathHash,
                                     const char *preset, const char *bands,
                                     const char *formula, const char *bandFilter,
                                     const char *colormap, const char *rescale,
                                     const DDBRasterOptions *options,
                                     uint8_t **outBuffer, int *outBufferSize);

    /** DDBMemoryTileEx2 in a chosen format (new in 2.5): the visualization tile encoded once, as DDBMemoryTileFmt
     * encodes a plain tile, so a host that serves WebP or JPEG does not decode a PNG to encode it again. Point
     * clouds (which render as usual) take the format too.
     * @param outputFormat "png", "jpeg"/"jpg" or "webp" (or their MIME types), NULL or "" for PNG (the bytes of
     *                     DDBMemoryTileEx2); any other value is DDBERR_INVALIDARGS. WebP and JPEG are encoded as
     *                     the plain tiles of DDBMemoryTileFmt are (quality 80 and 75). */
    DDB_DLL DDBErr DDBMemoryTileEx3(const char *inputPath,
                                     int tz, int tx, int ty,
                                     int tileSize, bool tms,
                                     bool forceRecreate, const char *inputPathHash,
                                     const char *preset, const char *bands,
                                     const char *formula, const char *bandFilter,
                                     const char *colormap, const char *rescale,
                                     const DDBRasterOptions *options,
                                     const char *outputFormat,
                                     uint8_t **outBuffer, int *outBufferSize);

    /** DDBExportRaster2 with options (new in 2.4): the NoData value of the options replaces the one of the
     * bands (a pixel equal to it is not exported).
     * New in 2.4: with DDB_RASTER_OPT_BBOX the export is the window of the raster under the WGS84 box of the
     * options (minLon, minLat, maxLon, maxLat; FR-RAS-16): the pixels whose centre is inside the box, cut at the
     * edges of the raster, at the resolution of the input, in its CRS (libddb moves the box to it) and with the
     * geotransform of the window. A formula export without a rescale takes its auto range from the window.
     * DDBERR_INVALIDARGS for a box without a pixel of the raster, a box across the antimeridian that the raster
     * does not cross, or a raster without a geotransform. A library older than 2.4 exports the whole raster and
     * ignores the box: check the ABI minor of DDBGetCapabilities before sending it.
     *
     * The output (new in 2.4 for a band with a colormap, with no new export): with a formula, the RGBA picture of
     * the formula painted with the colormap (rdylgn when NULL) over the rescale, else the range of the formula,
     * else the 2nd to the 98th percentile of its values (of the window with the bbox). Changed in 2.5: those
     * percentiles are those of a bounded sample of the exported part, as for the range of a formula thumbnail:
     * every pixel of a part of at most 4194304 (2048 x 2048) pixels (the output of 2.4), else its pixels in the
     * largest overview in which it has no more than that, else the part read at the largest size of its proportions
     * within that budget (an even grid of its pixels, nearest), and a sample in which no pixel has a value is read
     * once more with 16 times the budget; so the colours of a larger export may differ slightly from those of 2.4,
     * which computed the formula over every pixel for the range and again for the picture. Without a formula and
     * with a colormap, when the export is exactly one band (a raster of one data band, or bands or a preset that
     * name one band, the same one three times included), the RGBA picture of that band with the colormap, drawn as
     * the formula picture is: over the rescale, else over the default stretch of the map tiles (the minimum to the
     * maximum of the band), the values being the physical ones (raw * scale + offset), a pixel with no data
     * transparent; DDBERR_INVALIDARGS for a colormap that does not exist. Without a formula and without a colormap,
     * or with a colormap and several bands, 8-bit GeoTIFF of the bands (the first three, or those chosen) scaled to
     * the rescale, else to their minimum and maximum, and the colormap is ignored. A library older than 2.4 ignores
     * the colormap of a band without a formula and writes the 8-bit grey band.
     * Changed in 2.7.1: the GeoTIFF of the bands has what gdal_translate copies from the raster, which 2.7.0 lost:
     * the metadata items and the XMP of the raster, the items, scale, offset and unit of each band (its statistics
     * and unit only when the values and the extent are those of the raster) and the colour table of a palette band
     * (its overviews averaged in the colours of the table, as GDAL does; a palette raster with a mask is written
     * without its table). Every export of a raster whose pixels are points (AREA_OR_POINT=Point) is again where the
     * raster is: 2.7.0 wrote it half a pixel away.
     * Changed in 2.7.2: the GeoTIFF of the bands has the mask and the colour table gdal_translate keeps, with the
     * overviews GDALBuildOverviews AVERAGE gives them, as 2.6.0 wrote them: a palette band beside an internal mask or
     * an alpha band keeps its table (its overviews computed from the full resolution), an internal mask beside an
     * alpha band is kept, and the overviews of a mask are GDAL's on a raster wider than 10240 pixels too.
     * Changed in 2.16.2: the GeoTIFF of the bands keeps the pixels the raster hides hidden, as the formula
     * export does, when no chosen band is an alpha band: those the alpha band of the raster hides (an RGBA
     * orthophoto exported with its default bands R, G, B lost its alpha band and was opaque black outside its
     * footprint), and those where a band that is not 8-bit has its NoData value (written as the NoData value
     * of the Byte bands before, which Byte cannot hold when it is -9999 or NaN, and which hid the pixels scaled
     * to it when it is 0). An export of 1 or 3 bands has an alpha band after them (partly transparent pixels
     * kept); an export of 2 or more than 3 bands, and one that keeps the internal mask of the raster, has them
     * in its internal mask. Such an export has no NoData value. An 8-bit raster keeps its NoData value. */
    DDB_DLL DDBErr DDBExportRaster3(const char *inputPath, const char *outputPath,
                                    const char *preset, const char *bands,
                                    const char *formula, const char *bandFilter,
                                    const char *colormap, const char *rescale,
                                    int tileSize,
                                    DDBProgressCallback progress, void *progressUserData,
                                    const DDBRasterOptions *options);

    /** Get info about a single-band raster used for analysis (thermal image, DEM,
     * or generic value raster), including min/max, unit, dimensions and
     * optional thermal calibration.
     * @param filePath Path to raster (R-JPEG thermal or GeoTIFF)
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetRasterValueInfo(const char *filePath, char **output);

    /** Get raster value at a specific pixel (temperature for thermal, elevation for DEM, etc.).
     * @param filePath Path to raster
     * @param x Pixel X coordinate
     * @param y Pixel Y coordinate
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS when the pixel is outside the raster,
     *         an error otherwise */
    DDB_DLL DDBErr DDBGetRasterPointValue(const char *filePath, int x, int y, char **output);

    /** Get value statistics (min/max/mean/stddev/median) for a rectangular area: the part of
     * the rectangle inside the raster ("bounds"), its pixels with a value. Changed in 2.4.1: the rectangle is read
     * in windows (at most about 40 MB of pixel buffers, whatever its size); up to 2^23 values the output is
     * identical to 2.4.0, above that count, min, max and median are exact and mean and std within a relative 2e-6.
     * @param filePath Path to raster
     * @param x0 Left X coordinate
     * @param y0 Top Y coordinate
     * @param x1 Right X coordinate
     * @param y1 Bottom Y coordinate
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS when no pixel of the rectangle has a
     *         value (the rectangle is outside the raster, or its pixels are all no data), an
     *         error otherwise */
    DDB_DLL DDBErr DDBGetRasterAreaStats(const char *filePath,
                                         int x0, int y0, int x1, int y1,
                                         char **output);

    /** Sample a single-band raster along a GeoJSON LineString (WGS84) and
     * return a JSON profile with equispaced samples (distance in meters,
     * value, lon, lat). Supports DEM/DSM/DTM, thermal rasters and any single
     * band raster with geotransform. The values (and min/max/mean) are in the
     * unit of the band as reported by "unit" (a DEM in feet gives feet, a
     * thermal raster degrees Celsius); distances are ground meters.
     * @param filePath Path to the raster
     * @param geoJsonLineString GeoJSON geometry (type LineString) in WGS84
     * @param samples Requested number of samples (clamped to [2, 4096];
     *                values <2 fall back to a sensible default)
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGetRasterProfile(const char *filePath,
                                       const char *geoJsonLineString,
                                       int samples,
                                       char **output);

    /** Calculate stockpile volume from a DEM/DSM/DTM raster over a polygon.
     * @param rasterPath Path to single-band elevation raster
     * @param polygonGeoJSON GeoJSON Polygon or MultiPolygon in WGS84
     * @param baseMethod One of: "lowest_perimeter" (default), "average_perimeter",
     *                  "best_fit", "flat"
     * @param flatElevation Elevation used when baseMethod == "flat", in meters
     *                      above the vertical datum of the DEM (the elevations of
     *                      a band in feet are converted to meters before the
     *                      comparison). The result is in meters too: volumes m^3,
     *                      areas m^2, baseElevation m
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBCalculateVolume(const char *rasterPath,
                                      const char *polygonGeoJSON,
                                      const char *baseMethod,
                                      double flatElevation,
                                      char **output);

    /** Auto-detect a stockpile footprint from a click on the raster.
     * The pile is what rises above a plane fitted to the ground around it, so a
     * pile on a slope is measured above the slope (estimatedVolume uses that base).
     * A click on the top of a pile finds its foot, when the radius holds it; an
     * outline whose ground falls away around it (the top of a pile wider than
     * the radius) has a confidence below 0.5. A pile on a raised pad no taller
     * than the pad is raised is found with the pad, as one pile.
     * Elevations (baseElevation) are meters above the vertical datum of the
     * DEM, volumes m^3 and areas m^2, whatever the units of the raster.
     * @param rasterPath Path to single-band elevation raster
     * @param lat Click latitude (WGS84)
     * @param lon Click longitude (WGS84)
     * @param radius Search radius in meters (>0): the pile and a ring of ground
     *               around it must fit in it
     * @param sensitivity Detail level in [0, 1]
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success, DDBERR_INVALIDARGS when there is nothing to detect (the
     *         click is outside the raster, the search region has no data or no pile, the
     *         window is too small), an error otherwise */
    DDB_DLL DDBErr DDBDetectStockpile(const char *rasterPath,
                                      double lat, double lon,
                                      double radius,
                                      float sensitivity,
                                      char **output);

    /** Auto-detect ALL stockpile footprints by full-DEM scan.
     * Elevations (baseElevation) are meters above the vertical datum of the
     * DEM, volumes m^3 and areas m^2, whatever the units of the raster.
     * @param rasterPath Path to single-band elevation raster
     * @param sensitivity Detail level in [0, 1]
     * @param minAreaM2 Minimum component area in square meters (>=0)
     * @param maxResults Maximum number of stockpiles returned (>0, capped to 500)
     * @param output Pointer to receive JSON string (caller must free with DDBFree)
     * @return DDBERR_NONE on success (no pile found is an empty list), DDBERR_INVALIDARGS when
     *         the raster has no valid elevation, an error otherwise */
    DDB_DLL DDBErr DDBDetectAllStockpiles(const char *rasterPath,
                                          float sensitivity,
                                          double minAreaM2,
                                          int maxResults,
                                          char **output);

    /** Generate contour lines from a single-band raster (DEM/DSM/DTM).
     *
     * Either `interval` or `count` must be provided. When `interval > 0`
     * the contour spacing is fixed. When `interval <= 0` and `count > 0`
     * the spacing is derived from band statistics: (max - min) / count.
     *
     * NaN sentinel values disable optional clipping bounds.
     *
     * @param rasterPath Path to single-band elevation raster
     * @param interval Vertical spacing between contour levels (<= 0 to use count)
     * @param count Target number of contour levels (<= 0 when interval is used)
     * @param baseOffset Reference base elevation for level alignment
     * @param minElev Drop contours below this elevation (NaN to disable)
     * @param maxElev Drop contours above this elevation (NaN to disable)
     * @param simplifyTolerance Geometry simplification in raster CRS units (0 = none)
     * @param bandIndex 1-based raster band index (1 if unsure)
     * @param output Pointer to receive GeoJSON FeatureCollection (caller frees with DDBFree)
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBGenerateContours(const char *rasterPath,
                                       double interval,
                                       int count,
                                       double baseOffset,
                                       double minElev,
                                       double maxElev,
                                       double simplifyTolerance,
                                       int bandIndex,
                                       char **output);

    /** Mask orthophoto borders making them transparent.
     * Supports 1-band rasters (greyscale ortho, thermal, DEM), 3-band 8-bit RGB and
     * 4-band 8-bit RGBA orthophotos. Transparency is written as an internal GeoTIFF
     * dataset mask (any pre-existing alpha band in RGBA inputs is overwritten).
     * @param input Path to input GeoTIFF
     * @param output Path to output GeoTIFF (with internal dataset mask). An output that exists is
     *        refused (new in 2.4; DDBMaskBordersEx replaces it when asked), and so is one that is
     *        the input.
     * @param near Tolerance in grey levels (default 15)
     * @param white If true, search for white borders instead of black
     * @return DDBERR_NONE on success, an error otherwise */
    DDB_DLL DDBErr DDBMaskBorders(const char *input,
                                   const char *output,
                                   int nearDist,
                                   bool white);

    /** Options for DDBMaskBordersEx (new in 2.4). Set structSize to sizeof(DDBMaskBordersOptions) and every
     * other field explicitly. A later version may append fields: a library that does not know them
     * rejects a struct whose unknown bytes are not zero (DDBERR_INVALIDARGS). */
    typedef struct {
        uint32_t structSize; // sizeof(DDBMaskBordersOptions)
        bool overwrite;      // replace an output that exists (true) or refuse it (false)
        uint8_t reserved[3]; // must be 0: a later version may give them a meaning (DDBERR_INVALIDARGS otherwise)
    } DDBMaskBordersOptions;

    DDB_STATIC_ASSERT(sizeof(DDBMaskBordersOptions) == 8, "DDBMaskBordersOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBMaskBordersOptions, structSize) == 0, "DDBMaskBordersOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBMaskBordersOptions, overwrite) == 4, "DDBMaskBordersOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBMaskBordersOptions, reserved) == 5, "DDBMaskBordersOptions layout");

    /** DDBMaskBorders with options (new in 2.4): an output that exists is replaced when
     * options->overwrite is true. The mask is written beside output in a private folder and
     * replaces the existing output (a stale `<output>.msk` goes with it) in one rename once it is
     * complete: a failed or canceled call leaves it as it was.
     * @param input, output, nearDist, white as DDBMaskBorders
     * @param options see DDBMaskBordersOptions
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS when an argument is NULL or empty, options
     *         is NULL or has a structSize below 8, a non-zero reserved byte or unknown non-zero
     *         fields, or output is the input (with or without overwrite); DDBERR_CANCELED when
     *         canceled; DDBERR_EXCEPTION when output exists and overwrite is false, and on any
     *         other failure */
    DDB_DLL DDBErr DDBMaskBordersEx(const char *input,
                                     const char *output,
                                     int nearDist,
                                     bool white,
                                     const DDBMaskBordersOptions *options);

    /** Render a region of a georeferenced raster to a compressed image buffer.
     * Output is produced by GDALWarp with optional resampling and reprojection.
     * Useful for OGC WMS GetMap and OGC API Coverages.
     *
     * @param inputPath Path to source raster (preferably a COG for fast warp).
     * @param bbox Pointer to 4 doubles [minX, minY, maxX, maxY] in @p bboxSrs.
     * @param bboxSrs CRS authority code, e.g. "EPSG:3857" or "EPSG:4326".
     *                If NULL, defaults to "EPSG:4326".
     * @param width Output width in pixels (1..32768; 1..4096 before 2.16.2; a WebP at most 16383).
     * @param height Output height in pixels (1..32768; 1..4096 before 2.16.2; a WebP at most 16383).
     *               New in 2.16.2: the raster data the render warps into memory, width x height x its bands x
     *               the bytes of their samples, is at most 2 GiB: the bands asked for (all: every data band
     *               of a GeoTIFF), and the alpha band it writes, in the raster's type. A larger request fails
     *               with DDBERR_INVALIDARGS and a message with the size it asked and the limit (at 8192 x 8192:
     *               8 bands of Float32, the alpha band among them; a strip 32768 wide and 2048 high the
     *               same); so does an output above 2 GiB.
     * @param format MIME type: "image/png" | "image/jpeg" | "image/webp" |
     *               "image/tiff" | "image/geotiff", or "rgba" (new in 2.5: the pixels, see
     *               DDBRenderRasterRegionEx2). If NULL, defaults to "image/png". Changed in 2.5: a WebP of a
     *               grey render has its grey in red, green and blue (the WebP encoder refused it), and the JPEG
     *               of a raster with an alpha band is RGB over white (the alpha band of the warp made it a
     *               four-band JPEG, which readers take for CMYK).
     * @param outBuffer Receives a newly allocated buffer (free with DDBVSIFree).
     * @param outBufferSize Receives the buffer size in bytes.
     * @return DDBERR_NONE on success, an error otherwise. */
    DDB_DLL DDBErr DDBRenderRasterRegion(const char *inputPath,
                                         const double *bbox,
                                         const char *bboxSrs,
                                         int width, int height,
                                         const char *format,
                                         uint8_t **outBuffer,
                                         int *outBufferSize);

    /** Extended variant of @ref DDBRenderRasterRegion adding optional output CRS
     * and 1-based band selection. Used by OGC WCS GetCoverage with
     * RangeSubset / OutputCRS, and by any client that needs to preserve
     * scientific multi-band data without forced reprojection.
     *
     * @param outputCrs Optional target CRS authority code (e.g. "EPSG:32634").
     *                  NULL or empty = use @p bboxSrs (legacy behaviour).
     * @param bands     Optional pointer to @p bandCount 1-based band indices.
     *                  NULL or @p bandCount = 0 means "all bands".
     * @param bandCount Number of entries in @p bands.
     * Changed in 2.7.1: the GeoTIFF has what gdalwarp copies from the raster, which 2.7.0 lost: its metadata items,
     * the scale and offset of each band, and when the render has as many bands as the raster the items,
     * description and unit of each band; AREA_OR_POINT=Point for a raster whose pixels are points.
     * Changed in 2.7.2: a palette band beside an alpha band shows the colours of its table, as a palette band alone
     * does (2.7.0 and 2.7.1 showed its indices as grey), in every render and thumbnail of it. */
    DDB_DLL DDBErr DDBRenderRasterRegionEx(const char *inputPath,
                                           const double *bbox,
                                           const char *bboxSrs,
                                           const char *outputCrs,
                                           const int *bands,
                                           int bandCount,
                                           int width, int height,
                                           const char *format,
                                           uint8_t **outBuffer,
                                           int *outBufferSize);

    /** Render a spectral index over a raster region (WMS GetMap STYLES support).
     *
     * Computes NDVI / NDRE / NDWI / SAVI / EVI and applies a red-yellow-green color ramp. The
     * bands are those the tiles use (the raster's sensor profile: band names, descriptions,
     * colour interpretation); a raster that names none of them and has five data bands or more is
     * read as R=1, G=2, B=3, RedEdge=4, NIR=5. SAVI and EVI add constants to the band values, so
     * they need a floating-point (reflectance) raster. An index the raster cannot render is
     * refused with the reason: DDBGetRasterInfo lists the renderable ones ("indexLayer"). Along
     * the edge of the raster's alpha band the output alpha is partial (anti-aliased).
     *
     * @param inputPath Source raster path.
     * @param indexName One of: "NDVI", "NDRE", "NDWI", "SAVI", "EVI" (case-insensitive).
     * @param bbox 4 doubles [minX,minY,maxX,maxY] in @p bboxSrs.
     * @param bboxSrs CRS authority code; NULL = "EPSG:4326".
     * @param width Output width in pixels (1..32768; 1..4096 before 2.16.2; a WebP at most 16383).
     * @param height Output height in pixels (1..32768; 1..4096 before 2.16.2; a WebP at most 16383).
     *               New in 2.16.2: the bands the index reads and the alpha band, as Float32, are at most
     *               2 GiB (width x height x bands x 4 bytes), as for DDBRenderRasterRegion.
     * @param format MIME: "image/png" | "image/jpeg" | "image/webp" | "image/tiff" | "image/geotiff", or
     *               "rgba" (new in 2.5, see DDBRenderRasterRegionEx2). Changed in 2.5: a JPEG composites the
     *               partial alpha of an edge over white with the rounding of DDBRenderOptions::background.
     *               "image/tiff" and "image/geotiff" are an uncompressed TIFF of the RGBA pixels, without
     *               georeferencing, as before 2.7.0 (2.7.0 gave a PNG).
     * @param outBuffer Allocated buffer (free with DDBVSIFree).
     * @param outBufferSize Buffer size in bytes.
     * @return DDBERR_NONE on success, an error otherwise. */
    DDB_DLL DDBErr DDBRenderRasterIndex(const char *inputPath,
                                        const char *indexName,
                                        const double *bbox,
                                        const char *bboxSrs,
                                        int width, int height,
                                        const char *format,
                                        uint8_t **outBuffer,
                                        int *outBufferSize);

    /** Options of the region and index renders (new in 2.5). A NULL options pointer is every option
     * unset. Set structSize to sizeof(DDBRenderOptions) and every other field explicitly. A later
     * version may append fields: a library that does not know them rejects a struct whose unknown
     * bytes are not zero (DDBERR_INVALIDARGS). */
    typedef struct {
        uint32_t structSize; /* sizeof(DDBRenderOptions) */
        uint32_t flags;      /* DDB_RENDER_OPT_* bits: which of the fields below are set */
        uint32_t background; /* with DDB_RENDER_OPT_BACKGROUND: 0xRRGGBB, the opaque colour under the image.
                                The image is composited over it, so it has no transparent pixel: PNG and
                                WebP are written without alpha, "rgba" has alpha 255, and JPEG shows the
                                colour instead of white where the raster has no data. A pixel of colour c
                                and alpha a becomes round(c * a / 255) + ((background * (255 - a) + 255) >> 8)
                                per channel, the rounding of the 8-bit compositing of Skia: the image is
                                pixel for pixel the one a host composites over that colour with Skia. Not
                                for GeoTIFF (DDBERR_INVALIDARGS). */
        uint32_t reserved;   /* must be 0 */
    } DDBRenderOptions;

    DDB_STATIC_ASSERT(sizeof(DDBRenderOptions) == 16, "DDBRenderOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBRenderOptions, flags) == 4, "DDBRenderOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBRenderOptions, background) == 8, "DDBRenderOptions layout");
    DDB_STATIC_ASSERT(offsetof(DDBRenderOptions, reserved) == 12, "DDBRenderOptions layout");

    /** DDBRenderOptions::flags */
    #define DDB_RENDER_OPT_BACKGROUND 0x1u

    /** DDBRenderRasterRegionEx with options (new in 2.5), see DDBRenderOptions. With NULL options the
     * output is the one of DDBRenderRasterRegionEx, byte for byte. The format may also be "rgba": the
     * pixels themselves instead of an encoded image, RGBA with 8 bits a channel, width * height * 4
     * bytes, rows top to bottom, straight (not premultiplied) alpha, grey in red, green and blue and
     * alpha 255 for an image without alpha: what the PNG of the same render decodes to. A host that
     * composites several renders reads them as they are, with no encode and decode. The pixels of a
     * render are 8 bits: "rgba" with a band selection of other data or of 2 or more than 3 bands is
     * refused (DDBERR_INVALIDARGS).
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for invalid arguments or options (a NULL
     *         argument, a structSize below 16, an unknown flag, a background above 0xFFFFFF, a
     *         non-zero reserved field, a background for a GeoTIFF, an unknown format); DDBERR_CANCELED
     *         when canceled; an error otherwise */
    DDB_DLL DDBErr DDBRenderRasterRegionEx2(const char *inputPath,
                                            const double *bbox,
                                            const char *bboxSrs,
                                            const char *outputCrs,
                                            const int *bands,
                                            int bandCount,
                                            int width, int height,
                                            const char *format,
                                            const DDBRenderOptions *options,
                                            uint8_t **outBuffer,
                                            int *outBufferSize);

    /** DDBRenderRasterIndex with options (new in 2.5), see DDBRenderOptions. With NULL options the output
     * is the one of DDBRenderRasterIndex. The format may also be "rgba", as for DDBRenderRasterRegionEx2.
     * @return DDBERR_NONE on success; DDBERR_INVALIDARGS for invalid arguments or options (as
     *         DDBRenderRasterRegionEx2) and for an index the raster cannot render, with the reason;
     *         DDBERR_CANCELED when canceled; an error otherwise */
    DDB_DLL DDBErr DDBRenderRasterIndexEx(const char *inputPath,
                                          const char *indexName,
                                          const double *bbox,
                                          const char *bboxSrs,
                                          int width, int height,
                                          const char *format,
                                          const DDBRenderOptions *options,
                                          uint8_t **outBuffer,
                                          int *outBufferSize);

    /** Query a raster at a geographic point (WMS GetFeatureInfo).
     * Translates (x, y) in @p srs to pixel coords and samples every band.
     *
     * @param inputPath Path to source raster.
     * @param x X coordinate in @p srs.
     * @param y Y coordinate in @p srs.
     * @param srs CRS authority code (e.g. "EPSG:4326"); NULL defaults to EPSG:4326.
     * @param output JSON `{ "bands": [...], "lon": ..., "lat": ..., "pixel": [px,py] }`
     *               (caller frees with DDBFree).
     * @return DDBERR_NONE on success, an error otherwise. */
    DDB_DLL DDBErr DDBQueryRasterPoint(const char *inputPath,
                                       double x, double y,
                                       const char *srs,
                                       char **output);

    /** Query features from a vector dataset (WFS GetFeature / OGC API Items).
     *
     * @param vectorPath Path to the vector source (typically build/{hash}/vec/source.gpkg).
     * @param layerName Layer to query, or NULL to use the first layer.
     * @param bbox Pointer to 4 doubles [minX,minY,maxX,maxY] in @p bboxSrs, or NULL. It selects the
     *             features whose geometry intersects the box (reprojected to the layer's SRS as the
     *             envelope of its corners); a feature whose envelope meets the box but whose geometry
     *             does not is not selected.
     * @param bboxSrs CRS of @p bbox (e.g. "EPSG:4326"); NULL when bbox is NULL.
     * @param maxFeatures Max features to return (clamped to [1, 10000]).
     * @param startIndex 0-based feature offset for pagination. The features of a query come in the
     *                   order of their feature id (the FID of the layer), with or without a bbox or
     *                   an attribute filter, and the offset and the page length count the features
     *                   the query selects, after the geometry test of the bbox: every page but the
     *                   last holds maxFeatures features, the pages of one query are disjoint and
     *                   together hold each feature it selects once, as many as DDBCountVector counts.
     *                   With a bbox, a page at offset N reads the geometry of the candidates before
     *                   it, so its time grows with N. Since 2.16.2; before, the first page of a bbox
     *                   query came in the order of the spatial index of the GeoPackage, and a page
     *                   was cut from the features whose envelope meets the bbox before the geometry
     *                   test, so pages came short and the last matches were never read.
     * @param outputFormat "application/json" (RFC7946 GeoJSON) or "application/gml+xml".
     *                    NULL defaults to "application/json".
     * @param output Receives the encoded features (caller frees with DDBFree).
     * @return DDBERR_NONE on success, an error otherwise. */
    DDB_DLL DDBErr DDBQueryVector(const char *vectorPath,
                                  const char *layerName,
                                  const double *bbox,
                                  const char *bboxSrs,
                                  int maxFeatures,
                                  int startIndex,
                                  const char *outputFormat,
                                  char **output);

    /** DDBQueryVector restricted to the features with the given ids (WFS RESOURCEID,
     * GetFeatureById, OGC API /items/{id}). Feature ids are the source FIDs: GML ids are
     * "<layer>.<fid>" and GeoJSON features carry "id": fid, the same in every page.
     *
     * @param fids Feature ids to return, or NULL for every feature; a GeoPackage reads
     *             them by primary key.
     * @param numFids Number of ids in @p fids.
     * @param where Attribute filter, or NULL: an SQL expression over the layer's fields
     *              (SQLite syntax for a GeoPackage, e.g. "\"name\" = 'A' AND \"pop\" > '10'").
     *              It is applied as given: build it from quoted identifiers and literals only,
     *              and check the field names first (SQLite reads an unknown double-quoted
     *              identifier as a string literal).
     * Other parameters and the result: see DDBQueryVector. */
    DDB_DLL DDBErr DDBQueryVectorEx(const char *vectorPath,
                                    const char *layerName,
                                    const double *bbox,
                                    const char *bboxSrs,
                                    const long long *fids,
                                    int numFids,
                                    const char *where,
                                    int maxFeatures,
                                    int startIndex,
                                    const char *outputFormat,
                                    char **output);

    /** Count the features of a vector layer that match a bbox, feature ids and an attribute
     * filter (WFS numberMatched, OGC API numberMatched): the features DDBQueryVectorEx selects with
     * the same arguments, by the same rule (the geometry intersects the bbox). With a bbox it reads
     * the geometry of each feature whose envelope meets it (a GeoPackage finds them with its spatial
     * index); without one, SQL counts the rows of the attribute filter, and a layer without any
     * filter gives the feature count of the layer. Since 2.16.2; before, a bbox with an attribute filter
     * counted the features whose envelope meets the bbox.
     *
     * @param vectorPath, layerName, bbox, bboxSrs, fids, numFids, where See DDBQueryVectorEx.
     * @param count Receives the number of matching features.
     * @return DDBERR_NONE on success, an error otherwise. */
    DDB_DLL DDBErr DDBCountVector(const char *vectorPath,
                                  const char *layerName,
                                  const double *bbox,
                                  const char *bboxSrs,
                                  const long long *fids,
                                  int numFids,
                                  const char *where,
                                  long long *count);

    /** Describe a vector dataset (WFS DescribeFeatureType / OGC API collection).
     *
     * @param vectorPath Path to vector source.
     * @param layerName Layer to describe; NULL = all layers.
     * @param output JSON describing driver, layers, fields, geometryType, srs,
     *               extent and feature count (caller frees with DDBFree).
     * @return DDBERR_NONE on success, an error otherwise. */
    DDB_DLL DDBErr DDBDescribeVector(const char *vectorPath,
                                     const char *layerName,
                                     char **output);

    /** Content of a .prj that gives a CAD drawing the coordinate system @p crs.
     *
     * @param crs An authority code ("EPSG:32632"), WKT or PROJ string, written as ESRI WKT;
     *            or "local" for LOCAL_CS["Drawing"] (the drawing stays in its own coordinates).
     * @param output Receives the .prj content (caller frees with DDBFree).
     * @return DDBERR_NONE on success, DDBERR_EXCEPTION when @p crs is not a coordinate system. */
    DDB_DLL DDBErr DDBMakeCadPrj(const char *crs, char **output);

#ifdef __cplusplus
}
#endif

#endif // DDB_H

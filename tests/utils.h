/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef TEST_UTILS_H
#define TEST_UTILS_H

// Shared test helpers: the only home of the file, index and environment helpers the test
// files use, so a test never carries its own copy.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "coordstransformer.h"
#include "database.h"
#include "entry.h"
#include "delta.h"
#include "entry_types.h"
#include "testarea.h"
#include "vegetation.h"

// A CoordsTransformer between two EPSG codes (the library builds its transformers from a WKT or from
// spatial reference objects)
class EpsgTransformer : public ddb::CoordsTransformer
{
public:
    EpsgTransformer(int epsgFrom, int epsgTo);
};

// The formulas of the vegetation engine that a raster with the bands of `filter` and values of
// kind `data` can compute (the availability rule of VegetationEngine::unavailableReason)
std::vector<ddb::VegetationFormula> availableFormulas(const ddb::BandFilter &filter, const ddb::RasterDataKind &data);

// ------------------------------------------------------------------------------- files

// Writes `content` to `path` as is (binary), replacing what the file held and creating the
// parent folders. Returns `path`.
std::filesystem::path writeFile(const std::filesystem::path &path, const std::string &content);
std::filesystem::path writeFile(const std::filesystem::path &path, const std::vector<uint8_t> &content);

// An STL of an n x n grid of vertices (2 (n-1)^2 triangles, z = ((i + j) % 3) * 0.25), ASCII or
// binary (80-byte header, the little-endian count, 50-byte records). The header of a binary STL
// starts with "solid" when `solidHeader` is set, as the exports of several CAD programs do.
std::string gridStl(int n, bool binary, bool solidHeader = false);

// Deletes `path` first, then writes it: a file with other hard links is not written through.
void fileWriteAllText(const std::filesystem::path &path, const std::string &content);

std::filesystem::path makeTree(const std::vector<ddb::SimpleEntry> &entries);
bool compareTree(std::filesystem::path &sourceFolder,
                 std::filesystem::path &destFolder);
void printTree(std::filesystem::path &folder);
std::vector<ddb::SimpleEntry> getEntries(const std::filesystem::path &path);
std::string calculateHash(const std::filesystem::path &file);

// Zips `folder` (UTF-8 path) into the new archive `zipFile` (UTF-8 path), with the entries named
// relative to it. Throws std::runtime_error when the archive cannot be written.
void zipFolder(const std::string &folder, const std::string &zipFile);

// Writes the archive `path` of zero-length STORE entries named exactly `entryNames`, written by
// hand: names libzip's own writer would refuse or normalize ("../x", "/etc/x", ".ddb/build/x") are
// what the extraction guards are tested with.
void writeZipOfEmptyEntries(const std::filesystem::path &path, const std::vector<std::string> &entryNames);

void createFile(const std::filesystem::path &filePath);
bool createTestTree(const std::filesystem::path &root);
std::string toHumanReadableTime(long long timeMs);

// ------------------------------------------------------------------------------- index

// A fresh, open index: folder `folder` of the test area `testArea` (the whole area when
// empty), initialized. The test area is emptied first unless `recreateArea` is false (a
// second index in the same area).
struct IndexFixture
{
    TestArea ta;
    std::filesystem::path root;
    std::unique_ptr<ddb::Database> db;

    explicit IndexFixture(const std::string &testArea, const std::filesystem::path &folder = "ds",
                          bool recreateArea = true);
};

// An index like IndexFixture's with "a.txt" ("alpha") added, closed. Returns its root.
std::filesystem::path makeIndex(const std::string &testArea, const std::filesystem::path &folder = "ds",
                                bool recreateArea = true);

// Writes the COG output of a GeoRaster build in the build folder `buildRoot` ("<build root>/<key>") as this
// release builds it: a stand-in cog/cog.tif ("x") and the record of the COG build rules beside it, so that
// it is complete for any entry, whatever the index holds of its raster (CogBuildPolicy)
void writeBuiltCog(const std::filesystem::path &buildRoot);

// Inserts an index row directly (no file needed): `path` with `hash` and `type`, properties
// "{}", mtime 0, size 1 and the depth of the path. For tests of the build rules, which read
// path, hash and type only.
void insertEntry(ddb::Database *db, const std::string &path, const std::string &hash, ddb::EntryType type);

// Reads the entry `path` (relative to the dataset root) into `out`: false, with `out` untouched,
// when it is not indexed. The optional of ddb::getEntry / getEntryWithMeta for the tests that
// fill an Entry they declared.
bool loadEntry(ddb::Database *db, const std::string &path, ddb::Entry &out);
bool loadEntryWithMeta(ddb::Database *db, const std::string &path, ddb::Entry &out);

// The output of DDBRescanEx2 (with stopOnError) of the entry paths `paths` of the dataset at `root`, the
// whole index when empty: the JSON array a host reads. A failed call fails the test and gives "[]".
std::string rescanOutput(const std::filesystem::path &root, const std::vector<std::string> &paths);

// Hash of the entry `path` (relative to the dataset root), "<missing>" when it is not indexed
std::string hashOf(ddb::Database *db, const std::string &path);

// Hash of the entry `path`, which the test expects to be indexed: a failure (EXPECT) and an
// empty string when it is not
std::string indexedHash(ddb::Database *db, const std::string &path);

// -------------------------------------------------------------------------------- GDAL

// Number of GDAL datasets open in the process (all threads): a resource leak test compares it
// before and after the call under test.
int openDatasetCount();

// ------------------------------------------------------------------------- environment

// setenv/unsetenv on every platform. On Windows an empty value removes the variable
// (_putenv_s), as unsetEnv does.
void setEnv(const std::string &name, const std::string &value);
void unsetEnv(const std::string &name);

// Saves an environment variable and puts it back (or unsets it, if it was not set) on scope
// exit, even when the test fails or throws. The second constructor also sets it.
class EnvVarGuard
{
    std::string name_;
    std::optional<std::string> saved_;
    bool restored_ = false;

public:
    explicit EnvVarGuard(std::string name);
    EnvVarGuard(std::string name, const std::string &value);
    ~EnvVarGuard();

    EnvVarGuard(const EnvVarGuard &) = delete;
    EnvVarGuard &operator=(const EnvVarGuard &) = delete;

    // Restores the variable now; the destructor then does nothing
    void restore();
};

// ----------------------------------------------------------------------------- long paths

// Windows: true when the system lets a process that is long path aware use a path of 260
// characters or more (LongPathsEnabled=1 in HKLM\SYSTEM\CurrentControlSet\Control\FileSystem).
// The test binaries are long path aware (cmake/LongPathAware.cmake), so for them this tells
// whether such a path works. False on other systems, where the question does not arise.
bool windowsLongPathsEnabled();

// ------------------------------------------------------------------- process configuration

// Applies a DDBConfigure JSON object (failing the test when DDBConfigure fails) and, on scope
// exit, puts every setting it named back to its environment variable or default (null), so a
// test never leaves its configuration to the next one.
class ScopedProcessConfig
{
    std::vector<std::string> names_;

public:
    explicit ScopedProcessConfig(const std::string &configJson);
    ~ScopedProcessConfig();

    ScopedProcessConfig(const ScopedProcessConfig &) = delete;
    ScopedProcessConfig &operator=(const ScopedProcessConfig &) = delete;
};

// ------------------------------------------------------------------------------ point cloud

// A fresh index (folder `folder` of the test area `testArea`, as IndexFixture) with one point
// cloud added, cloud.xyz (a few points over a 10 x 10 square). The build writes its COPC in a
// private folder (.copc-stage-<rand>) of the temporary folder of the build, under <root>/.ddb/build.
struct PointCloudDataset
{
    IndexFixture index;

    explicit PointCloudDataset(const std::string &testArea, const std::filesystem::path &folder = "");

    std::string root() const { return index.root.string(); }
};

#endif // TEST_UTILS_H

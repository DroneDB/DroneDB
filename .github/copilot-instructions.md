# DroneDB Development Instructions for AI Agents

> **Doc rule**: Do not hardcode release/version numbers in this file — they change every release.
> Read the current version from `package.json` and dependency pins from `vcpkg.json` / `scripts/obj2tiles-version`.

## Project Overview
DroneDB is a free, open-source aerial data management platform built in C++. Its public API surface is a flat C ABI (`src/include/ddb.h`); language bindings (e.g. for .NET or Node.js) live in separate consumer repositories, not in this repo. It provides efficient storage, processing, and sharing of geospatial data including images, orthophotos, digital elevation models, point clouds, vectors, 3D models, and Gaussian splats.

## Architecture Overview

### Core Components

#### 1. **Core Library (`src/library/`)**
- **Database Layer**: SQLite with SpatiaLite extensions for spatial data
  - Main class: `Database` (inherits from `SqliteDatabase`)
  - Handles file indexing, metadata storage, and spatial queries
  - Schema includes `entries`, `entries_meta`, `passwords` tables

- **Entry Management**: File parsing and metadata extraction
  - `Entry` class represents indexed files with properties, geometry, and type
  - Supports images (EXIF), raster data (GDAL), point clouds (ddb-tilers), vectors
  - Automatic type detection and metadata extraction

- **Geospatial Processing**:
  - Geographic coordinate transformations (UTM, WGS84)
  - Spatial geometry handling (points, polygons)
  - Integration with GDAL/OGR for raster/vector operations
  - PROJ for coordinate system transformations

- **Metadata Management**:
  - `MetaManager` for key-value metadata storage
  - JSON-based properties system
  - Support for custom metadata and tags

#### 2. **Command Line Interface (`apps/` and `cmd/`)**
- Main executable: `ddbcmd`
- Commands: init, add, remove, list, search, build, info, etc.
- Follows Unix philosophy with composable operations

#### 3. **Build System**
- Uses vcpkg for dependency management
- Cross-platform CMake configuration
- Shipped/tested platforms: Windows and Linux (some APPLE code paths exist in CMake, but no macOS release)
- Automatic dependency resolution for GDAL, PROJ, etc.
- Derived-product generation depends on **external out-of-process binaries** discovered at runtime (override with `DDB_OBJ2TILES_PATH`, `DDB_BUILDLOD_PATH`, `DDB_METADATA_UTIL_PATH`, `DDB_BM3D_PATH`): Obj2Tiles (downloaded by `scripts/download-obj2tiles.{sh,ps1}`, version pinned in `scripts/obj2tiles-version`), build-lod (Rust, from `vendor/spark`). Missing tools degrade gracefully with `DDBERR_BUILDDEPMISSING`
- `data/sensor_data.sqlite` (camera sensor widths) is checked in and only copied by the build; the `update_sensor_data` target regenerates it by hand before each release (`CONTRIBUTING.md`, "Updating the sensor database")
- To build on Windows use `full-build-win.ps1` script and to build on Linux use `full-build-linux.sh` script (skip the cmake part if the build directory already exists)

#### 4. **3D Mesh Streaming (`vendor/bm3d/`)**
- Writer for the multiresolution `.bm3d` 3D-model format in the separate **`bm3d`** executable (GPL-3.0; derived from Nexus, with vcglib and corto; own repository DroneDB/bm3d, submodule pinned to a release tag whose version is `vendor/bm3d/VERSION`). It is a static helper program run as a separate process, so libddb never links it and no GPL code is linked into `libddb` or `ddbcmd` (`scripts/check-gpl-linkage.py` fails CI if it is, and if its symbol pattern stops matching the `bm3d` binary)
- `ddb bm3d` produces `.bm3d` files for streamed mesh viewing, by running `bm3d`; models built before the switch keep their `.nxz` file (served as the legacy `model.nexus` role) until they are rebuilt

#### 5. **Image Metadata (`vendor/metadata-util/`)**
- EXIF/XMP are read and written by the separate **`metadata-util`** executable (Exiv2, GPL-2.0-or-later; own repository, submodule), which `libddb` runs as a long-lived child process speaking the JSON-lines protocol in `vendor/metadata-util/PROTOCOL.md`. `libddb` and `ddbcmd` do not link Exiv2 (`scripts/check-gpl-linkage.py` fails CI if they do)
- A missing `metadata-util` stops the operation with an error naming `DDB_METADATA_UTIL_PATH`

### Key Dependencies
- **GDAL**: Raster and vector data I/O
- **ddb-tilers** (`vendor/ddb-tilers`): COG and COPC builds and tiles, run for builds in the `gdal-util` helper
- **PROJ**: Coordinate system transformations
- **SpatiaLite**: Spatial database operations
- **Exiv2**: Image metadata extraction, only inside the `metadata-util` helper executable
- **nlohmann/json**: JSON processing
- **cpr**: HTTP client for registry operations

### Data Flow
1. **Indexing**: Files are parsed, metadata extracted, and stored in database
2. **Querying**: Spatial and attribute queries on indexed data
3. **Processing**: Build operations for derived products (tiles, previews)
4. **Sharing**: Registry operations for remote collaboration

## Development Guidelines

### Code Quality Standards
- **Language**: Modern C++17 with clear, descriptive naming
- **Memory Management**: RAII, smart pointers, avoid manual memory management
- **Error Handling**: Use the exception hierarchy from `src/include/exceptions.h`. All exception types inherit from `AppException : std::runtime_error` (enumerate them in that header — do not assume a fixed count). Key categories: `DBException`/`SQLException`, `GDALException`, `PDALException`, `NetException`, `FSException`, `ZipException`, `JSONException`, `RegistryException` (with `RegistryNotFoundException`, `NoStampException`, `PullRequiredException`), `BuildLockException` (with 4 subclasses), `BuildDepMissingException` (has `getMissingDependencies()` returning vector of missing dep names). Use the most specific type.
- **Logging**: Use plog library macros `LOGD` (debug) and `LOGV` (verbose) with stream syntax (`LOGD << "msg" << var`). Initialize with `init_logger(true)` for console + file output (`ddb-log.csv`, CSV format, ~32 KB rolling file, 5 backups). Base severity is `info`; call `set_logger_verbose()` to enable LOGD/LOGV on console.
- **Testing**: Tests use Google Test (gtest) in `tests/` folder. Always use `TestArea` for isolated temp filesystem (under `fs::temp_directory_path()/ddb_test_areas/<name>`). For zip-based tests, use `TestFS` (supports remote URLs with auto-download + cache). Utility functions in `tests/utils.h` (`fileWriteAllText`, `makeTree`, `compareTree`, `calculateHash`). Include `tests/test.h` for `TEST_NAME` macro and `MANUAL_TEST` macro (for disabled tests). Run tests with `./ddbtest --gtest_shuffle` (shuffle is critical to catch inter-test dependencies).
- **When to write a test** (full rule in `CONTRIBUTING.md`): search for a test that covers the behaviour and extend it first. Test a behaviour once, at the lowest layer that shows it; a caller (C API, CLI, helper client) gets one success and one failure case. Another input is a row in a table test (`SCOPED_TRACE`), not a new test. A bug fix gets one test that fails without the fix. No tests of constants, defaults, message wording, getters, third-party libraries or source text; comparison tests of a refactor go away with the old code.

### API Design Principles
- **Consistency**: Follow existing patterns in codebase
- **Safety**: Validate inputs, handle edge cases gracefully
- **Performance**: Minimize memory allocation, use spatial indexing
- **Extensibility**: Design for plugin architecture and future features

### Specific Patterns
- **Database Operations**: Always use `db->query()` which returns `std::unique_ptr<Statement>` (RAII). Pattern SELECT: `auto q = db->query("SELECT ... WHERE col = ?"); q->bind(1, val); if(q->fetch()) { auto v = q->getInt64(0); }`. Pattern DML: `q->execute()` (no fetch for INSERT/UPDATE/DELETE). Parameters 1-indexed, columns 0-indexed. Call `q->reset()` before reusing in a loop. Bind types: string, int, long long only (NO double/blob overloads). Transactions are manual: `db->exec("BEGIN EXCLUSIVE TRANSACTION")` ... `db->exec("COMMIT")`. No RAII transaction wrapper exists.
- **File Operations**: Use `fs::path` for cross-platform compatibility
- **Spatial Operations**: Leverage SpatiaLite for complex spatial queries
- **JSON Handling**: Use nlohmann::json for structured data
- **Progress Reporting**: Implement progress callbacks for long operations
- **C API**: Functions use `DDB_C_BEGIN` / `DDB_C_END` macros wrapping try-catch. Return `DDBErr` enum (`DDBERR_NONE=0`, `DDBERR_EXCEPTION=1`, `DDBERR_BUILDDEPMISSING=2`, `DDBERR_BUILDINPROGRESS=3`, `DDBERR_CANCELED=4`, `DDBERR_BUSY=5`; see `ddb.h` for the authoritative list). Error output via `char **output` (freed with `DDBFree()`) or `uint8_t **outBuffer` for binary data (freed with `DDBVSIFree()`). Last error stored in a `thread_local` 255-byte buffer via `DDBSetLastError()`/`DDBGetLastError()`. Must call `DDBRegisterProcess(verbose)` before any other DDB function. Long operations support cancellation through `DDBProgressCallback`.

### Architecture Considerations
- **Modularity**: Keep geospatial logic separate from database logic
- **Thread Safety**: Database operations should be thread-safe
- **Resource Management**: Clean up GDAL/PROJ resources properly
- **Platform Compatibility**: Ship and test on Windows and Linux (APPLE paths exist but are not released)

## Development Workflow

### Adding New Features
1. **Analysis**: Understand requirements and identify affected components
2. **Design**: Plan database schema changes, API modifications
3. **Implementation**: Write core logic with proper error handling
4. **Testing**: Add unit tests and integration tests (use TestFS and TestArea for file-based tests)
5. **Documentation**: Update API docs and user documentation

### Common Operations
- **Adding File Types**: Extend `parseEntry()` in `entry.cpp`
- **Database Schema**: Update DDL in `database.cpp`, add migration logic
- **Spatial Operations**: Use existing geo functions in `geo.cpp`
- **API Extensions**: Add to the C API in `ddb.h` (implementations in `src/library/ddb.cpp`). Language bindings are not in this repo — consumers bind the C ABI themselves

### Performance Guidelines
- **Database**: Use spatial indexes, batch operations, prepared statements
- **Memory**: Stream large files, limit memory usage for big datasets
- **I/O**: Minimize file system operations, cache metadata
- **Concurrency**: Use thread pools for parallel processing where appropriate

## AI Agent Guidelines

### Code Analysis
- **Read existing code patterns** before implementing new features
- **Understand the complete data flow** from input files to database storage
- **Check for existing utilities** before writing new helper functions
- **Respect the layered architecture** - don't bypass abstraction layers

### Making Changes
- **Always ask for confirmation** before modifying code
- **Provide detailed explanations** of changes and their impact
- **Consider backwards compatibility** for API changes
- **Test changes thoroughly** including edge cases

### Problem Solving
- **Break down complex tasks** into smaller, manageable components
- **Leverage existing infrastructure** rather than reinventing solutions
- **Consider performance implications** of proposed changes
- **Think about error scenarios** and how to handle them gracefully

### Documentation
- **Comment complex algorithms** and spatial operations
- **Document API changes** with clear examples
- **Explain architectural decisions** for future maintainers
- **Keep README and docs updated** with significant changes
- **Do not** create new documentation files or guides without explicit instructions to do so

## Quality Assurance
- **Run full test suite** before proposing changes
- **Verify cross-platform compatibility**
- **Check memory leaks** with tools like Valgrind
- **Validate spatial operations** with known test datasets
- **Performance regression testing** for core operations

Remember: DroneDB handles valuable geospatial data - prioritize correctness, reliability, and data integrity in all implementations.

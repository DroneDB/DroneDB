# Contributing

:tada: First off, thanks for considering being a contributor! :tada:

## Comment Style Conventions

DroneDB uses a consistent commenting style across the C++ codebase. Please follow these conventions:

### License Header

Every file in `src/`, `apps/`, `cmd/`, and `tests/` must start with the MPL 2.0 license header:

```cpp
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
```

Files in `vendor/` are excluded (they retain their own licenses).

### API Documentation (Headers)

Use **Doxygen `/** ... */`** (Javadoc-style) blocks for public API functions, classes, structs, and enums in header files:

```cpp
/**
 * @brief Short one-line description
 *
 * Longer description if needed.
 *
 * @param name Description of the parameter
 * @return Description of the return value
 * @throws ExceptionType When and why it throws
 */
```

For single-line descriptions, a compact form is acceptable:

```cpp
/** Get library version */
```

### Inline Comments (Source Files)

Use `//` single-line comments for inline explanations within `.cpp` files:

```cpp
// Forward declaration for stale lock detection helper
// Returns true if the given file exists and has non-zero size.
```

Short end-of-line notes may use C-style `/* ... */`:

```cpp
y = fabs(y); /* The result doesn't depend on the sign of y */
```

### Section Dividers

Use `// ───` for section separators in headers and source files:

```cpp
// ─── Internal types ─────────────────────────────────────────────────────────
// ─── Public API ─────────────────────────────────────────────────────────────
```

Avoid decorative characters like `═══` or `§` in section dividers.

### What NOT to Use

- **`///`** (triple-slash): Do not use. Convert to `/** ... */` instead.
- **`//!`** (exclamation): Do not use.
- **MSDN XML style** (`<summary>`, `<param name="">`): Not recognized by Doxygen. Use `@brief`, `@param` instead.
- **Multi-line `/* ... */`** for API docs: Use `/** ... */` with Doxygen tags instead.

## How can I contribute?

DDB contributors are expected to follow the [Collective Code of Construction Contract (C4)](https://rfc.zeromq.org/spec:42/C4/). You should read the document before making a pull request.

Take a look at the list of [open issues](https://github.com/uav4geo/ddb/issues) to find out how you can help.

## Code of Conduct

This project adheres to the [Contributor Covenant](CONDUCT.md). By participating, you are expected to uphold this code. Please report unacceptable behavior to the project maintainers.

## Compiler warnings

The Linux CI job fails when a change adds a compiler warning to `src/`, `apps/` or `tests/`
(`scripts/check-warnings.py` against `cmake/warnings-baseline.txt`). CI builds with GCC 13
(ubuntu-24.04), and a newer GCC does not report the same warnings: GCC 15 misses some
`-Wmaybe-uninitialized` warnings that GCC 13 gives at `-O3`. Before you push, check with the CI
compiler (install `gcc-13` and `g++-13`; on Ubuntu: `apt install g++-13`):

```bash
python3 scripts/check-warnings.py --compile build
```

This compiles every translation unit of `build/compile_commands.json` with `gcc-13` and
`g++-13`, with the flags of the build, and discards the objects. The build directory and its
vcpkg packages do not change, whatever compiler they use. Build the project once before, so that
the generated sources exist, and reconfigure after you add or remove a source file. The output
is in `build/warnings-g++-13.log`.

## When to write a test

Tests protect behaviour; each one is also code that every later change has to carry. Before you
add a test, search for one that already covers the behaviour, and extend it.

- Test a behaviour once, at the lowest layer that shows it. A caller of that code (the C API, the
  CLI, the client of a helper) gets one case that succeeds and one that fails through it, not the
  whole list again.
- One more input is one more row in a table, not one more test: loop over the rows with a
  `SCOPED_TRACE` that names each one, and use `EXPECT_*` so that a bad row does not hide the next.
- A bug fix comes with one test that fails without the fix. Its comment says what went wrong.
- Corner cases that can really break are worth a row each: limits, empty and invalid input,
  concurrency, cancellation, a full disk.
- Do not test constants, default values, the wording of a message, getters, other libraries (GDAL,
  PDAL, GEOS) or the text of source files.
- A test that compares new code with the code it replaces goes away with the old code.

Put a test in `tests/unit/` when it needs no download, network or external tool, and in
`tests/integration/` otherwise (`tests/CMakeLists.txt` has the exact rule). ctest runs every unit
test as a process of its own, so a table is also faster than many tests; keep a separate test when
it changes the state of the process (environment, GDAL configuration, signal handlers).

## Overlay ports (vcpkg-overlays)

`vcpkg-overlays/` holds vcpkg ports that replace the ones of the vcpkg submodule
(`vcpkg-configuration.json` lists the folder in `overlay-ports`). An overlay is a copy of the
port with the patches DroneDB needs; every patch carries a comment in its `portfile.cmake` that
says why it exists and when it can go. When the vcpkg submodule is bumped, compare each overlay
with the new upstream port and carry the changes over.

## Helper programs

libddb starts a few programs as child processes: `metadata-util` (EXIF and XMP, Exiv2), `bm3d`
(multiresolution models) and `gdal-util` (reads the files of users with GDAL, behind the
confinement of `vendor/sandbox`). Each lives in its own repository and is a git submodule in
`vendor/` (`metadata-util`, `bm3d`) or `apps/` (`gdal-util`); the submodule is built inside this
tree and nowhere else (`gdal-util` embeds libddb with `ddb_embed_library`). A program found by
`DDB_METADATA_UTIL_PATH`, `DDB_BM3D_PATH` or `DDB_GDAL_UTIL_PATH`, next to the executable or on
`PATH` is accepted when its protocol major version matches.

To add a helper:

1. Put its sources in `vendor/<name>` or `apps/<name>` with a `CMakeLists.txt` whose target is
   named `<name>`, and add the subdirectory to `vendor/CMakeLists.txt` or `apps/CMakeLists.txt`.
2. List it in `scripts/helper-tools.txt` as `<name> | <version source>`: `package` when it must
   report the version of the package (`<name> --version` prints `<name> <version> ...`), or the
   path of a file whose first line is its version. The CMake build (a name that is no target stops
   the configure), the Debian and Windows packaging scripts, the package check
   (`scripts/check-helper-tools.py`), the long path check and the clean-container smoke test of CI
   all read that list, so nothing else names the program.
3. List its licence text, and those of the code built into it, in `scripts/helper-licences.txt`
   under a name that contains `.LICENSE`. A GPL helper must keep its code out of libddb and
   `ddbcmd`: `scripts/check-gpl-linkage.py` (and the `.ps1` of it for Windows) fails on a helper
   of the list that none of its rules covers, so say there which rule holds it.
4. If it speaks a protocol, put `PROTOCOL.md` in its repository and a schema of the response in
   `tests/contract/schemas`.

## Bumping a helper submodule

Move the submodule to the new commit (`git -C <path> checkout <tag>`, then commit the pointer in
this repository), and in the same change:

- **Every helper submodule** (vendor/metadata-util, vendor/bm3d, apps/gdal-util): point it at a
  release tag of its repository. `scripts/check-helper-pins.py` checks that the submodule commit is
  the commit of the tag `v<version>`, the version being that of the program's source in
  `scripts/helper-tools.txt` (the DroneDB version for metadata-util and gdal-util, so a DroneDB
  release tags both at the pinned commit; `vendor/bm3d/VERSION` for bm3d). The source offers of
  `THIRD_PARTY_LICENSES.md` name those tags.
- **apps/gdal-util**: its `PROTOCOL.md` and `src/include/raster_protocol.h` describe the same
  protocol and change together. A change of the protocol that older hosts or helpers cannot read
  raises the major version in both, and `tests/contract/schemas/gdal-util-probe.schema.json` and
  its fixture follow. The operations it runs are in libddb (`src/library/raster_ops.cpp`), so
  a bump of the helper that changes what an operation reads or writes is a libddb change as well.
- Run the unit tests and `scripts/check-helper-tools.py` against the new build.

A release is not done before this is checked on the image that runs in production, because the
confinement of `gdal-util` depends on the kernel and on the container settings of the host (Landlock,
seccomp), and a layer that the host lacks is skipped in the default `best-effort` mode and
reported only in the log:

```
docker exec <container> gdal-util --sandbox-report
```

Every layer the report lists must be active. `DDB_GDAL_SANDBOX=strict` makes `gdal-util` refuse to
start when a layer is missing (use it where the host is known to support all of them);
`best-effort` is the default; `off` applies nothing and is for tests and debugging only.

## Updating the sensor database

`data/sensor_data.sqlite` maps a camera (`make model`, lower case) to the width of its sensor in
millimetres (column `focal`); libddb reads it to compute the focal length of images. The build
does not generate it: it copies the checked-in file next to the binaries, and the packages ship
that copy. Update it **before each release**, in its own commit, so the release has the cameras
added upstream since the last one:

1. Run the target that regenerates it from the OpenSfM and AliceVision camera lists (downloaded
   from GitHub, see `SENSOR_DATA_OSFM` and `SENSOR_DATA_AV` in `data/create_sensor_data.py`) and
   from `data/ddb_sensor_data.json`, which holds the cameras that neither list has:

   ```bash
   cmake --build build --target update_sensor_data
   ```

   It needs Python 3 at configure time (the target exists only when CMake finds it) and network
   access. It writes the new database to a temporary file and replaces `data/sensor_data.sqlite`
   only when all of it is written, so a failed download leaves the old file as it is. Then it
   copies the new file to `build/`, where the binaries and the tests read it.
2. Compare it with the database of the last commit. A removed sensor, or one whose width changed,
   changes the focal length of images that are already indexed, so look at those before you
   commit:

   ```bash
   git show HEAD:data/sensor_data.sqlite > /tmp/sensor_data.old.sqlite
   sqlite3 data/sensor_data.sqlite "ATTACH '/tmp/sensor_data.old.sqlite' AS o;
     SELECT (SELECT count(*) FROM sensors) AS now,
            (SELECT count(*) FROM o.sensors) AS before,
            (SELECT count(*) FROM sensors n WHERE n.id NOT IN (SELECT id FROM o.sensors)) AS added,
            (SELECT count(*) FROM o.sensors x WHERE x.id NOT IN (SELECT id FROM sensors)) AS removed,
            (SELECT count(*) FROM sensors n JOIN o.sensors x USING (id) WHERE n.focal <> x.focal) AS changed;"
   ```

3. Run the sensor tests (`ctest --test-dir build -R "[Ss]ensor|[Ff]ocal"`), and commit
   `data/sensor_data.sqlite` with the counts of step 2 in the message. Nothing to commit when the
   file did not change.

When a download fails with HTTP 404, the list moved upstream: find its new raw URL in that
project, change the constant in `data/create_sensor_data.py`, and check that the file still has
the format the script parses (OpenSfM: a JSON object of `"make model": width`; AliceVision: lines
of `make;model;width;source`).

## Opening files with GDAL

The host (the Registry, `ddbcmd`, the tests) never opens a file of a user with GDAL: it asks
`gdal-util` (`src/include/raster_helper.h`) and reads only what libddb wrote, through
`openArtefactRaster`, `openArtefactVector` or `reopenWrittenRaster` (`src/include/raster_artefacts.h`).
The operations of the helper open user files with `openUserRaster` and `openUserVector`
(`src/include/gdal_open_policy.h`), which throw in any process that did not call
`enableUserFileOpens()`. `scripts/check-gdal-opens.py` (run by CI before the build; `--self-test`
checks the check) enforces both rules on the sources:

- Every call of GDAL or OGR that opens a file by its name (`GDALOpen`, `GDALOpenEx`,
  `GDALOpenShared`, `GDALDataset::Open`, `GDALOpenInfo`, `GDALIdentifyDriver`, `GDALIdentifyDriverEx`,
  `OGROpen`, `OGROpenShared`, `OGR_Dr_Open`, `OGRSFDriverRegistrar::Open` and `GDALBuildVRT`, which
  opens the files it is given by name) and every string literal that names a network or archive
  file system of GDAL (`/vsicurl`, `/vsis3`, `/vsigs`, `/vsiaz`, `/vsiadls`, `/vsioss`, `/vsiswift`,
  `/vsihdfs`, `/vsiwebhdfs`, `/vsizip`, `/vsitar`, `/vsi7z`, `/vsirar` and their `_streaming` forms;
  `/vsimem` and `/vsigzip` are not among them) may appear in `src/` and `apps/` (`apps/gdal-util`
  aside) only in the files of `ALLOWED_FILES`. Comments are ignored. Use the functions above; a
  file that really needs a raw open is added to `ALLOWED_FILES` with a one-line reason that says
  why none of them fits, and the review reads it. An entry that no longer matches anything fails
  the check, so remove it with the open.
- `enableUserFileOpens()` is called only by `gdal-util` at its start and by the test support that
  runs a test body in a child process (`tests/user_open_child.cpp`, the `USER_OPEN_TEST` macros and
  `testutils::runWithUserFileOpens`). The child is a new process of the test binary, started again
  with a filter that runs only that test, never a fork of the test process. A test that needs to
  open a user file uses those macros or the real `gdal-util`; nothing else calls it. Code of the
  host (parsing an entry, reading tags) stays outside the body: in the child, reading tags throws.

## Bumping vendor/spz and vendor/spark

- **vendor/spz** (nianticlabs): bump by checking out a tagged commit, or a reviewed commit of
  upstream `main` when the fixes it needs are not in a tag yet. CI runs the gsplat tests
  (including the SPZ v2/v3/v4 fixture tests). The `.spz` export stays gzip-based SPZ v3,
  which every SPZ reader reads (`kDeliverySpzVersion` in `splat_convert.cpp`). After the
  bump, check the CI gsplat test count shows **0 skipped**.
- **vendor/spark** (build-lod producer): policy is to pin to a release tag matching Hub's
  `@sparkjsdev/spark` npm version, bumping both in the same release cycle. CI warns on
  non-tag pins. build-lod reads every SPZ version (gzip v1-3 and NGSP/ZSTD v4) since
  v2.4.0, so a v4 upload is built as it is: a spark pin older than v2.4.0 fails
  `gsplat.buildAcceptsAV4Spz`.
- If the **"Verify Spark RAD format pin"** CI step fails: the spark RAD writer
  (`rust/spark-lib/src/rad.rs`) changed since the last review. Review encoding handling in
  `src/library/rad.cpp` before merging, then refresh the pin file with the command printed
  by the failing step.
- Local verification: run `scripts/build-buildlod.*`, then
  `build/ddbtest --gtest_filter=gsplat.*` with `DDB_REQUIRE_BUILDLOD=1` and confirm
  0 skipped; spot-check a gsplat dataset in Hub.


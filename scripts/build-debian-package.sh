#!/bin/bash
set -e

# This script builds a Debian package for DroneDB
# It's designed to run as part of the CI pipeline
# Assumes the application is already built in the build folder

# Function to run commands with or without sudo based on current user privileges
run_with_privilege() {
    if [ "$EUID" -eq 0 ] || ! command -v sudo >/dev/null 2>&1; then
        # Already root or sudo not available, run directly
        "$@"
    else
        # Not root and sudo is available, use sudo
        sudo "$@"
    fi
}

# Set necessary environment variables
echo "Setting up environment variables..."
if [ -z "$DDB_VERSION" ]; then
  # Not a release tag: package.json (the version source, as for libddb itself) plus the commit,
  # as a Debian pre-release ("2.0.0~git19ab8e1" sorts before "2.0.0"). The last tag would name
  # the package after the previous release.
  DDB_VERSION="$(grep -o '"version": "[^"]*' package.json | cut -d'"' -f4)~git$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
fi

# Set VCPKG triplet (can be overridden by environment variable)
if [ -z "$VCPKG_HOST_TRIPLET" ]; then
  VCPKG_HOST_TRIPLET="x64-linux-release"
fi

echo "Building DroneDB Debian package version: $DDB_VERSION"
echo "Using VCPKG host triplet: $VCPKG_HOST_TRIPLET"
export DDB_VERSION
export VCPKG_HOST_TRIPLET
export DEBIAN_FRONTEND=noninteractive

# Install Debian packaging tools
echo "Installing Debian packaging tools..."
run_with_privilege apt-get update
run_with_privilege apt-get install -y debhelper devscripts fakeroot lintian

# Create debian packaging structure
echo "Creating debian packaging structure..."
mkdir -p debian/source

# Create control file with dependencies based on the project requirements
echo "Creating control file..."
cat > debian/control << EOF
Source: ddb
Section: science
Priority: optional
Maintainer: DroneDB Team <support@dronedb.app>
Build-Depends: debhelper-compat (= 13)
Standards-Version: 4.5.0
Homepage: https://github.com/DroneDB/DroneDB

Package: ddb
Architecture: any
Depends: \${shlibs:Depends}, \${misc:Depends}
Description: Effortless aerial data management and sharing
 DroneDB is a toolset for effortlessly managing and sharing aerial datasets.
 It can extract metadata from aerial images such as GPS location, altitude,
 gimbal orientation parameters and more. It can also efficiently share data
 over the network.
EOF

# Create copyright file
echo "Creating copyright file..."
cat > debian/copyright << EOF
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: ddb
Upstream-Contact: DroneDB Team <support@dronedb.app>
Source: https://github.com/DroneDB/DroneDB

Files: *
Copyright: 2019-$(date +%Y) Digipa S.R.L. and the DroneDB contributors
License: MPL-2.0
 The full text of the Mozilla Public License 2.0 is in /usr/share/doc/ddb/copyright.md.
 The bundled programs and libraries keep their own licences: see the other
 files in /usr/share/doc/ddb.
EOF

# Create postinst script for environment setup
echo "Creating postinst script..."
cat > debian/postinst << EOF
#!/bin/sh
set -e

# Create symbolic links if needed
ldconfig

# Set environment variables by creating a config file
cat > /etc/profile.d/ddb.sh << EOS
export PROJ_LIB=/usr/share/ddb
export PROJ_DATA=/usr/share/ddb
EOS

chmod 644 /etc/profile.d/ddb.sh

#DEBHELPER#
exit 0
EOF

# Make postinst executable
chmod +x debian/postinst

# Create prerm script for cleanup
echo "Creating prerm script..."
cat > debian/prerm << EOF
#!/bin/sh
set -e

if [ -f /etc/profile.d/ddb.sh ]; then
    rm -f /etc/profile.d/ddb.sh
fi

#DEBHELPER#
exit 0
EOF

# Make prerm executable
chmod +x debian/prerm

# Create changelog
echo "Creating changelog file..."
cat > debian/changelog << EOF
ddb (${DDB_VERSION}) unstable; urgency=medium

  * New release version ${DDB_VERSION}

 -- DroneDB Team <support@dronedb.app>  $(date -R)
EOF

# The helper tools libddb starts as child processes: scripts/helper-tools.txt is the one list of them
# (the CMake build, the Windows package and the package checks read it too). The rules file below
# installs each of them.
HELPER_TOOLS="$(python3 scripts/check-helper-tools.py --names | tr '\n' ' ')"
if [ -z "${HELPER_TOOLS// /}" ]; then
  echo "ERROR: scripts/helper-tools.txt lists no helper tool"
  exit 1
fi

# The data files libddb looks up at run time: scripts/runtime-data-files.txt is the one list of
# them (the Windows package, the package check and the CI workflow read it too). The rules file
# below installs each of them in /usr/share/ddb.
DATA_FILES="$(grep -v '^#' scripts/runtime-data-files.txt | tr '\n' ' ')"
if [ -z "${DATA_FILES// /}" ]; then
  echo "ERROR: scripts/runtime-data-files.txt lists no data file"
  exit 1
fi

# Licence texts of the helper tools, collected in debian/helper-licences for
# the rules file; scripts/helper-licences.txt lists them, the Windows package reads the same list
echo "Collecting the helper licence texts..."
rm -rf debian/helper-licences
mkdir -p debian/helper-licences
while read -r licence_name _ licence_source; do
  case "$licence_name" in ''|'#'*) continue ;; esac
  # The source path may hold a '*' for the vcpkg triplet folder: expand it unquoted
  # shellcheck disable=SC2086
  set -- $licence_source
  if [ ! -f "$1" ]; then
    echo "ERROR: licence text $licence_source for $licence_name not found (submodules checked out? build finished?)"
    exit 1
  fi
  cp "$1" "debian/helper-licences/$licence_name"
done < scripts/helper-licences.txt

# Licence notices of the vcpkg libraries linked into the binaries (GDAL, PROJ, GEOS, Exiv2, the image
# codecs, zlib ...), for /usr/share/doc/ddb/third-party; the Windows package runs the same collector
echo "Collecting the vcpkg licence notices..."
rm -rf debian/third-party
python3 scripts/collect-vcpkg-notices.py --installed build/vcpkg_installed --triplet "$VCPKG_HOST_TRIPLET" \
  --output debian/third-party

# Create rules file that skips the build step
echo "Creating rules file..."
cat > debian/rules << EOF
#!/usr/bin/make -f

%:
	dh \$@

# Skip the configure step since we're using pre-built binaries
override_dh_auto_configure:
	# Do nothing, skip configure

# Skip the build step since we're using pre-built binaries
override_dh_auto_build:
	# Do nothing, skip build

# Skip the test step
override_dh_auto_test:
	# Do nothing, skip tests

override_dh_shlibdeps:
	dh_shlibdeps --dpkg-shlibdeps-params=--ignore-missing-info

# Obj2Tiles is a .NET single-file app: its bundle payload is appended AFTER the ELF
# sections, so dh_strip discards it and the binary dies at startup with "Failure
# processing application bundle". libktx survives stripping, but is excluded too so
# both stay byte-identical to the upstream release we claim to redistribute unmodified.
override_dh_strip:
	dh_strip -XObj2Tiles -Xlibktx.so

override_dh_dwz:
	dh_dwz -XObj2Tiles -Xlibktx.so

# The license texts of the bundled tools and the notices in third-party/ ship as they are:
# dh_compress would gzip those over 4 KB (dwg2dxf's GPL text, the index of third-party/),
# and the package checks (and readers) look for them by name.
override_dh_compress:
	dh_compress -X.LICENSE -Xthird-party/

override_dh_auto_install:
	# Create directory structure for installed files
	mkdir -p debian/ddb/usr/bin
	mkdir -p debian/ddb/usr/lib
	mkdir -p debian/ddb/usr/share/ddb
	mkdir -p debian/ddb/usr/share/doc/ddb

	# Copy binary and libs from build directory directly
	cp \$(CURDIR)/build/ddbcmd debian/ddb/usr/bin/ddb
	cp \$(CURDIR)/build/libddb.so debian/ddb/usr/lib/

	# Required: the helper tools libddb starts as child processes (scripts/helper-tools.txt: image
	# metadata with Exiv2, bm3d multiresolution models). They are GPL, which is why they are
	# separate executables and not part of libddb. Installed in /usr/bin so the runtime discovery
	# (exe folder, then PATH, which is how Registry finds them) needs no configuration. The package
	# is broken without them: image indexing and bm3d builds stop.
	for tool in $HELPER_TOOLS; do \\
		test -f \$(CURDIR)/build/\$\$tool || { echo "ERROR: build/\$\$tool not found (built by the \$\$tool target)"; exit 1; }; \\
		cp \$(CURDIR)/build/\$\$tool debian/ddb/usr/bin/\$\$tool; \\
		chmod +x debian/ddb/usr/bin/\$\$tool; \\
	done

	# Their licence texts and those of the code inside them, next to the other notices
	cp \$(CURDIR)/debian/helper-licences/* debian/ddb/usr/share/doc/ddb/

	# The notices of every vcpkg library in the binaries (scripts/collect-vcpkg-notices.py)
	@test -f \$(CURDIR)/debian/third-party/index.txt || { echo "ERROR: debian/third-party (vcpkg licence notices) is missing"; exit 1; }
	cp -r \$(CURDIR)/debian/third-party debian/ddb/usr/share/doc/ddb/third-party

	# Optional: copy build-lod Gaussian Splat LOD producer if it was built (vendor/spark).
	# Installed alongside ddb so that runtime discovery
	# (buildlod_runner.cpp::findBuildLodBinary -> getExeFolder()) finds it
	# without any extra configuration. Gaussian Splat builds are deferred
	# (BuildDepMissingException) when the binary is missing.
	if [ -f \$(CURDIR)/build/build-lod ]; then \\
		cp \$(CURDIR)/build/build-lod debian/ddb/usr/bin/build-lod; \\
		chmod +x debian/ddb/usr/bin/build-lod; \\
	fi

	# Optional: copy Obj2Tiles OGC 3D Tiles generator if it was downloaded
	# (scripts/download-obj2tiles.sh). Installed alongside ddb so that runtime
	# discovery (obj2tiles_runner.cpp::findObj2TilesBinary -> getExeFolder())
	# finds it without any extra configuration. OGC 3D Tiles generation for
	# MODEL entries is skipped (bm3d still produced) when the binary is missing.
	if [ -f \$(CURDIR)/build/Obj2Tiles ]; then \\
		cp \$(CURDIR)/build/Obj2Tiles debian/ddb/usr/bin/Obj2Tiles; \\
		chmod +x debian/ddb/usr/bin/Obj2Tiles; \\
		for doc in LICENSE THIRD_PARTY_NOTICES; do \\
			if [ -f \$(CURDIR)/build/Obj2Tiles.\$\$doc.md ]; then \\
				cp \$(CURDIR)/build/Obj2Tiles.\$\$doc.md debian/ddb/usr/share/doc/ddb/Obj2Tiles.\$\$doc.md; \\
			fi; \\
		done \\
	fi

	# Optional: copy the bundled libktx native library (Apache-2.0) used by
	# Obj2Tiles for KTX2 texture compression (--texture-format Ktx2). Installed in
	# the folder obj2tiles-ktx next to Obj2Tiles (obj2tiles::kKtxFolderName), which
	# obj2tiles_runner.cpp hands to Obj2Tiles with --ktx-path. Without it, Obj2Tiles
	# still runs but --texture-format Ktx2 requests fail (3D Tiles generation
	# then falls back to best-effort failure, same as a missing Obj2Tiles binary).
	if [ -f \$(CURDIR)/build/obj2tiles-ktx/libktx.so ]; then \\
		mkdir -p debian/ddb/usr/bin/obj2tiles-ktx; \\
		cp \$(CURDIR)/build/obj2tiles-ktx/libktx.so debian/ddb/usr/bin/obj2tiles-ktx/libktx.so; \\
	fi

	# Optional: copy the LibreDWG dwg2dxf converter if it was built
	# (scripts/build-libredwg.sh). Installed alongside ddb so that runtime
	# discovery (cad.cpp::findDwg2DxfBinary -> exe folder, then PATH, which is how
	# Registry finds it) needs no configuration. GPL-3.0-or-later, invoked only as
	# a subprocess; its license text ships next to the other notices. Without it,
	# DWG builds fail with an actionable message; every other format is unaffected.
	if [ -f \$(CURDIR)/build/dwg2dxf ]; then \\
		cp \$(CURDIR)/build/dwg2dxf debian/ddb/usr/bin/dwg2dxf; \\
		chmod +x debian/ddb/usr/bin/dwg2dxf; \\
		if [ -f \$(CURDIR)/build/dwg2dxf.LICENSE.txt ]; then \\
			cp \$(CURDIR)/build/dwg2dxf.LICENSE.txt debian/ddb/usr/share/doc/ddb/dwg2dxf.LICENSE.txt; \\
		fi \\
	fi

	# The data files libddb looks up at run time (scripts/runtime-data-files.txt), from the build
	# directory where the build staged them
	for file in $DATA_FILES; do \\
		test -f \$(CURDIR)/build/\$\$file || { echo "ERROR: build/\$\$file not found (staged by the build)"; exit 1; }; \\
		cp \$(CURDIR)/build/\$\$file debian/ddb/usr/share/ddb/; \\
	done

	# GDAL's data files (tile matrix sets, CSV tables): libddb sets GDAL_DATA to this folder at
	# start-up (process_init.cpp setupGdalData, through getDataPath), so hosts that never source
	# /etc/profile.d/ddb.sh (Registry under dotnet, services) find them as well. The build step
	# stages them without the CMake files of vcpkg's share/gdal (cmake/StageGdalData.cmake).
	@test -f \$(CURDIR)/build/gdal/gdalvrt.xsd || { echo "ERROR: build/gdal (GDAL data) is missing"; exit 1; }
	cp -r \$(CURDIR)/build/gdal debian/ddb/usr/share/ddb/gdal

	# Copy license / attribution files (redistribution compliance)
	mkdir -p debian/ddb/usr/share/doc/ddb
	if [ -f \$(CURDIR)/LICENSE.md ]; then \\
		cp \$(CURDIR)/LICENSE.md debian/ddb/usr/share/doc/ddb/copyright.md; \\
	fi
	if [ -f \$(CURDIR)/THIRD_PARTY_LICENSES.md ]; then \\
		cp \$(CURDIR)/THIRD_PARTY_LICENSES.md debian/ddb/usr/share/doc/ddb/THIRD_PARTY_LICENSES.md; \\
	fi

	# Set permissions
	chmod +x debian/ddb/usr/bin/ddb
EOF

# Make rules executable
chmod +x debian/rules

# Create source/format
echo "3.0 (quilt)" > debian/source/format

# Build the Debian package
echo "Building Debian package..."
debuild -us -uc -b

# Move the package to a predictable location
echo "Moving package to build directory..."
mkdir -p build/package
mv ../ddb_*.deb build/package/

# Regression guard: dh_strip/dh_dwz truncate .NET single-file bundles silently,
# and the damage only surfaces at runtime. Compare against the downloaded binaries.
if [ -f build/Obj2Tiles ]; then
  echo "Verifying packaged Obj2Tiles integrity..."
  VERIFY_DIR=$(mktemp -d)
  dpkg-deb -x build/package/ddb_*.deb "$VERIFY_DIR"
  for f in Obj2Tiles obj2tiles-ktx/libktx.so; do
    [ -f "build/$f" ] || continue
    if [ ! -f "$VERIFY_DIR/usr/bin/$f" ]; then
      echo "ERROR: $f is missing from the package"
      rm -rf "$VERIFY_DIR"
      exit 1
    fi
    if ! cmp -s "build/$f" "$VERIFY_DIR/usr/bin/$f"; then
      echo "ERROR: packaged $f differs from build/$f (stripped?)"
      rm -rf "$VERIFY_DIR"
      exit 1
    fi
    echo "  $f is byte-identical to the upstream binary."
  done
  rm -rf "$VERIFY_DIR"
fi

# dwg2dxf (DWG support): when it was built, the package must carry it, its
# license, and the pinned version (it is our own build, so dh_strip may touch it).
if [ -f build/dwg2dxf ]; then
  echo "Verifying packaged dwg2dxf..."
  DWG_CHECK_DIR=$(mktemp -d)
  dpkg-deb -x build/package/ddb_*.deb "$DWG_CHECK_DIR"
  for f in usr/bin/dwg2dxf usr/share/doc/ddb/dwg2dxf.LICENSE.txt; do
    if [ ! -f "$DWG_CHECK_DIR/$f" ]; then
      echo "ERROR: /$f is missing from the package"
      rm -rf "$DWG_CHECK_DIR"
      exit 1
    fi
  done
  EXPECTED_LIBREDWG="$(tr -d '[:space:]' < scripts/libredwg-version)"
  if ! "$DWG_CHECK_DIR/usr/bin/dwg2dxf" --version 2>&1 | grep -q "dwg2dxf ${EXPECTED_LIBREDWG}"; then
    echo "ERROR: packaged dwg2dxf does not report version ${EXPECTED_LIBREDWG}"
    rm -rf "$DWG_CHECK_DIR"
    exit 1
  fi
  rm -rf "$DWG_CHECK_DIR"
  echo "  dwg2dxf ${EXPECTED_LIBREDWG} packaged with its license."
fi

# Test the package
echo "Testing the Debian package..."
chmod +x scripts/test-debian-package.sh
./scripts/test-debian-package.sh build/package/ddb_*.deb

echo "Debian package build complete!"
ls -la build/package/

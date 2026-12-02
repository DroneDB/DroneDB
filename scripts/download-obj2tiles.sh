#!/usr/bin/env bash
# Downloads the precompiled OpenDroneMap Obj2Tiles binary and places it next to
# the DroneDB executable so runtime discovery
# (obj2tiles_runner.cpp::findObj2TilesBinary -> getExeFolder()) finds it without
# any extra configuration.
#
# Obj2Tiles generates OGC 3D Tiles (tileset.json + b3dm) from OBJ models. It is
# AGPL-3.0 and invoked ONLY as a separate subprocess (mere aggregation), so it
# does not affect DroneDB's MPL-2.0 license. See THIRD_PARTY_LICENSES.md.
#
# Usage:
#   scripts/download-obj2tiles.sh [TARGET_DIR] [VERSION]
#     TARGET_DIR  destination folder for the binary (default: build)
#     VERSION     Obj2Tiles release tag (default: $OBJ2TILES_VERSION or value in scripts/obj2tiles-version)
#
# Exit codes:
#   0  success, OR the binary is already present (idempotent), OR the platform is
#      unsupported (soft skip - caller treats 3D Tiles as optional)
#   non-zero on download/extract failure (caller decides whether it is fatal)
set -euo pipefail

TARGET_DIR="${1:-build}"

# Resolve default version: env var > scripts/obj2tiles-version > fallback
_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
_DEFAULT_VERSION="$(cat "${_SCRIPT_DIR}/obj2tiles-version" 2>/dev/null | tr -d '[:space:]' || echo 'v1.12.0')"
VERSION="${2:-${OBJ2TILES_VERSION:-${_DEFAULT_VERSION}}}"

BIN="Obj2Tiles"
DEST="${TARGET_DIR}/${BIN}"

echo "========================================"
echo "Obj2Tiles (optional OGC 3D Tiles generator)"
echo "========================================"
echo "  Target : ${DEST}"
echo "  Version: ${VERSION}"

mkdir -p "${TARGET_DIR}"

# Strip leading 'v' from version tag for comparison with binary output.
REQUESTED_VERSION="${VERSION#v}"

# Resolve platform -> OpenDroneMap release asset suffix.
OS="$(uname -s)"
ARCH="$(uname -m)"
case "${OS}" in
    Linux)
        case "${ARCH}" in
            x86_64|amd64)   ASSET="Linux64" ;;
            aarch64|arm64)  ASSET="LinuxArm64" ;;
            *) echo "  Unsupported Linux architecture '${ARCH}', skipping (soft)."; exit 0 ;;
        esac ;;
    Darwin)
        # Native Apple Silicon builds are published since v1.9.0.
        case "${ARCH}" in
            arm64|aarch64)  ASSET="OsxArm64" ;;
            *)              ASSET="Osx64" ;;
        esac ;;
    *) echo "  Unsupported OS '${OS}', skipping (soft)."; exit 0 ;;
esac

# The libktx of the archive: it goes to a folder of its own next to the binary
# (obj2tiles::kKtxFolderName in src/include/obj2tiles_runner.h, which passes it to Obj2Tiles with
# --ktx-path), the same layout as on Windows, where ddb.dll links another ktx.dll (that of vcpkg)
# and next to the binary the two would replace each other.
case "${ASSET}" in
    Linux64|LinuxArm64) KTX_LIB="libktx.so" ;;
    Osx64|OsxArm64)     KTX_LIB="libktx.dylib" ;;
esac
KTX_DIR="${TARGET_DIR}/obj2tiles-ktx"

# Query installed version from the binary itself using --version.
NEEDS_UPDATE=false
if [ -x "${DEST}" ]; then
    # POSIX BRE sed instead of `grep -oP`: PCRE (-P) and \K are GNU extensions that
    # BSD grep on macOS rejects, which would make every Darwin build re-download.
    # (Obj2Tiles prints its version on stderr.)
    VERSION_OUTPUT="$("${DEST}" --version 2>&1 || true)"
    INSTALLED_VERSION="$(printf '%s\n' "${VERSION_OUTPUT}" \
        | sed -n 's/.*Obj2Tiles[[:space:]]\{1,\}\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p' \
        | head -n 1 || true)"
    if [ -n "${INSTALLED_VERSION}" ] && [ "${INSTALLED_VERSION}" = "${REQUESTED_VERSION}" ]; then
        if [ -f "${KTX_DIR}/${KTX_LIB}" ]; then
            echo "  Obj2Tiles ${VERSION} already present, skipping download."
            exit 0
        fi
        # Installed by an earlier layout (its libktx next to the binary) or without the library:
        # download again to put it in its folder
        echo "  Obj2Tiles ${VERSION} present without ${KTX_DIR}/${KTX_LIB}. Downloading it again..."
    elif [ -n "${INSTALLED_VERSION}" ]; then
        echo "  Obj2Tiles present but version mismatch (installed: ${INSTALLED_VERSION}, requested: ${VERSION}). Upgrading..."
    else
        echo "  Obj2Tiles present but version unreadable. Replacing..."
    fi
    NEEDS_UPDATE=true
fi

URL="https://github.com/OpenDroneMap/Obj2Tiles/releases/download/${VERSION}/Obj2Tiles-${ASSET}.zip"

TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT

echo "  Downloading ${URL} ..."
curl -fL --retry 3 --retry-delay 5 -o "${TMP}/obj2tiles.zip" "${URL}"

# Extract with unzip when available, otherwise fall back to python3 (present on
# the CI runners and the Docker builder image).
if command -v unzip >/dev/null 2>&1; then
    unzip -o -q "${TMP}/obj2tiles.zip" -d "${TMP}"
elif command -v python3 >/dev/null 2>&1; then
    python3 -c "import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" \
        "${TMP}/obj2tiles.zip" "${TMP}"
else
    echo "  ERROR: neither 'unzip' nor 'python3' is available to extract the archive."
    exit 1
fi

if [ ! -f "${TMP}/${BIN}" ]; then
    echo "  ERROR: ${BIN} not found in the downloaded archive."
    exit 1
fi

cp "${TMP}/${BIN}" "${DEST}"
chmod +x "${DEST}"
echo "  Obj2Tiles ${VERSION} installed to ${DEST}"

# KTX2 texture compression (--texture-format Ktx2, Obj2Tiles >= v1.6.0) needs the
# bundled libktx native library (Apache-2.0), shipped alongside the binary in the
# same release archive. It goes to its own folder (KTX_DIR), which obj2tiles_runner.cpp
# hands to Obj2Tiles with --ktx-path.
if [ -f "${TMP}/${KTX_LIB}" ]; then
    mkdir -p "${KTX_DIR}"
    cp "${TMP}/${KTX_LIB}" "${KTX_DIR}/${KTX_LIB}"
    echo "  ${KTX_LIB} (libktx, bundled) installed to ${KTX_DIR}/${KTX_LIB}"
else
    echo "  WARNING: ${KTX_LIB} not found in the downloaded archive; --texture-format Ktx2 will be unavailable." >&2
fi

# AGPL-3.0 compliance: fetch the upstream LICENSE.md and place it next to the binary, with the
# notices of the libraries the binary bundles (THIRD_PARTY_NOTICES.md: LibTiff.Net since v1.8.1; libktx and the
# code it is built from since v1.10.2).
for DOC in LICENSE THIRD_PARTY_NOTICES; do
    DOC_URL="https://raw.githubusercontent.com/OpenDroneMap/Obj2Tiles/${VERSION}/${DOC}.md"
    if curl -fL --retry 3 --retry-delay 5 -o "${TARGET_DIR}/Obj2Tiles.${DOC}.md" "${DOC_URL}"; then
        echo "  Obj2Tiles.${DOC}.md staged to ${TARGET_DIR}/Obj2Tiles.${DOC}.md"
    else
        rm -f "${TARGET_DIR}/Obj2Tiles.${DOC}.md"
        echo "  WARNING: could not fetch Obj2Tiles ${DOC}.md" >&2
    fi
done

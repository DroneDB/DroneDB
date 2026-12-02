<#
.SYNOPSIS
    Downloads the precompiled OpenDroneMap Obj2Tiles binary for Windows and places
    it next to the DroneDB executable.

.DESCRIPTION
    Obj2Tiles generates OGC 3D Tiles (tileset.json + b3dm) from OBJ models. DroneDB
    discovers it at runtime via obj2tiles_runner.cpp::findObj2TilesBinary ->
    getExeFolder(), so copying Obj2Tiles.exe next to ddbcmd.exe is all that is
    needed. The libktx of the Obj2Tiles archive goes to the folder obj2tiles-ktx next
    to Obj2Tiles.exe, never next to it (ddb.dll links another ktx.dll, that of vcpkg).
    Obj2Tiles is AGPL-3.0 and invoked ONLY as a separate subprocess (mere
    aggregation); it does not affect DroneDB's MPL-2.0 license. See
    THIRD_PARTY_LICENSES.md.

.PARAMETER TargetDir
    Destination folder for Obj2Tiles.exe. Default: build

.PARAMETER Version
    Obj2Tiles release tag. Default: $env:OBJ2TILES_VERSION or value in scripts/obj2tiles-version

.NOTES
    Exit code 0 on success or when the binary and its libktx are already present (idempotent).
    Non-zero on download/extract failure (caller decides whether it is fatal).
#>
param(
    [string]$TargetDir = "build",
    [string]$Version = $(
        if ($env:OBJ2TILES_VERSION) {
            $env:OBJ2TILES_VERSION
        } else {
            $versionFile = Join-Path $PSScriptRoot "obj2tiles-version"
            if (Test-Path $versionFile) {
                (Get-Content $versionFile -ErrorAction SilentlyContinue).Trim()
            } else {
                "v1.12.0"
            }
        }
    )
)

$ErrorActionPreference = 'Stop'

$bin = "Obj2Tiles.exe"
$dest = Join-Path $TargetDir $bin

# The libktx of Obj2Tiles has a folder of its own (obj2tiles::kKtxFolderName in
# src/include/obj2tiles_runner.h, which passes it to Obj2Tiles with --ktx-path): ddb.dll links the
# ktx.dll of vcpkg, a different build with the same file name, and next to Obj2Tiles.exe, in the
# folder of ddb.dll, whichever of the two was copied last would replace the other.
$ktxFolder = Join-Path $TargetDir "obj2tiles-ktx"
$ktxDest = Join-Path $ktxFolder "ktx.dll"

Write-Host "========================================"
Write-Host "Obj2Tiles (optional OGC 3D Tiles generator)"
Write-Host "========================================"
Write-Host "  Target : $dest"
Write-Host "  Version: $Version"

New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null

# Strip leading 'v' from version tag for comparison with binary output.
$requestedVersion = $Version -replace '^v', ''

# Query installed version from the binary itself using --version.
$needsUpdate = $false
if (Test-Path $dest) {
    $versionOutput = & $dest --version 2>&1 | Out-String
    if ($versionOutput -match 'Obj2Tiles\s+(\d+\.\d+\.\d+)') {
        $installedVersion = $Matches[1]
        if ($installedVersion -eq $requestedVersion) {
            if (Test-Path $ktxDest) {
                Write-Host "  Obj2Tiles $Version already present, skipping download."
                exit 0
            }
            # Installed by an earlier layout (its ktx.dll next to Obj2Tiles.exe, where the ktx.dll of vcpkg
            # may have replaced it) or without the library: download again to put it in its folder
            Write-Host "  Obj2Tiles $Version present without $ktxDest. Downloading it again..."
        } else {
            Write-Host "  Obj2Tiles present but version mismatch (installed: $installedVersion, requested: $Version). Upgrading..."
        }
    } else {
        Write-Host "  Obj2Tiles present but version unreadable. Replacing..."
    }
    $needsUpdate = $true
}

$url = "https://github.com/OpenDroneMap/Obj2Tiles/releases/download/$Version/Obj2Tiles-Win64.zip"
$tmp = Join-Path $env:TEMP ("obj2tiles-" + [Guid]::NewGuid().ToString())
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

try {
    $zip = Join-Path $tmp "obj2tiles.zip"
    Write-Host "  Downloading $url ..."

    $attempt = 0
    while ($true) {
        try {
            Invoke-WebRequest -Uri $url -OutFile $zip -UseBasicParsing
            break
        } catch {
            $attempt++
            if ($attempt -ge 3) { throw }
            Write-Host "  Download failed (attempt $attempt), retrying in 5s..."
            Start-Sleep -Seconds 5
        }
    }

    Expand-Archive -Path $zip -DestinationPath $tmp -Force

    $src = Join-Path $tmp $bin
    if (!(Test-Path $src)) {
        throw "$bin not found in the downloaded archive."
    }

    Copy-Item $src $dest -Force
    Write-Host "  Obj2Tiles $Version installed to $dest"

    # KTX2 texture compression (--texture-format Ktx2, Obj2Tiles >= v1.6.0) needs the
    # bundled libktx native library (Apache-2.0), shipped alongside Obj2Tiles.exe in
    # the same release archive. It goes to its own folder, which obj2tiles_runner.cpp
    # hands to Obj2Tiles with --ktx-path. A ktx.dll next to Obj2Tiles.exe is left alone:
    # it may be the one ddb.dll was linked against.
    $ktxSrc = Join-Path $tmp "ktx.dll"
    if (Test-Path $ktxSrc) {
        New-Item -ItemType Directory -Force -Path $ktxFolder | Out-Null
        Copy-Item $ktxSrc $ktxDest -Force
        Write-Host "  ktx.dll (libktx, bundled) installed to $ktxFolder"
    } else {
        Write-Host "  WARNING: ktx.dll not found in the downloaded archive; --texture-format Ktx2 will be unavailable." -ForegroundColor Yellow
    }

    # AGPL-3.0 compliance: fetch the upstream LICENSE.md and place it next to the binary, with the
    # notices of the libraries the binary bundles (THIRD_PARTY_NOTICES.md: LibTiff.Net since v1.8.1; libktx and the
    # code it is built from since v1.10.2).
    foreach ($doc in @("LICENSE", "THIRD_PARTY_NOTICES")) {
        $docDest = Join-Path $TargetDir "Obj2Tiles.$doc.md"
        $docUrl = "https://raw.githubusercontent.com/OpenDroneMap/Obj2Tiles/$Version/$doc.md"
        try {
            Invoke-WebRequest -Uri $docUrl -OutFile $docDest -UseBasicParsing
            Write-Host "  Obj2Tiles.$doc.md staged to $docDest"
        } catch {
            Remove-Item $docDest -Force -ErrorAction SilentlyContinue
            Write-Host "  WARNING: could not fetch Obj2Tiles $doc.md from $docUrl" -ForegroundColor Yellow
        }
    }
} finally {
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}

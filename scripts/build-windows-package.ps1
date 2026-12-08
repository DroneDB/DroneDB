#!/usr/bin/env pwsh
<#
.SYNOPSIS
    Creates a Windows distribution package for DroneDB

.DESCRIPTION
    This script packages DroneDB binaries and dependencies into a distributable ZIP file.
    It assumes the project has already been built in the build directory.

    This script is designed to be run as part of the CI pipeline, but can also be
    executed manually for local package creation.

.PARAMETER BuildDir
    Path to the build directory containing compiled binaries (default: "build")

.PARAMETER Version
    Version string for the package. If not specified, reads from package.json

.PARAMETER OutputDir
    Directory where the ZIP file will be created. If not specified, uses build/dist

.EXAMPLE
    .\scripts\build-windows-package.ps1

.EXAMPLE
    .\scripts\build-windows-package.ps1 -BuildDir "build" -Version "1.2.4"

.NOTES
    Author: DroneDB Team
    This script follows the same pattern as build-debian-package.sh for consistency
#>

param(
    [Parameter(HelpMessage = "Path to the build directory")]
    [string]$BuildDir = "build",

    [Parameter(HelpMessage = "Version string for the package")]
    [string]$Version = "",

    [Parameter(HelpMessage = "Output directory for the ZIP file")]
    [string]$OutputDir = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

# Banner
Write-Host ""
Write-Host "========================================" -ForegroundColor Cyan
Write-Host "  DroneDB Windows Package Builder" -ForegroundColor Cyan
Write-Host "========================================" -ForegroundColor Cyan
Write-Host ""

# Determine version from package.json if not specified
if ([string]::IsNullOrEmpty($Version)) {
    Write-Host "Reading version from package.json..." -ForegroundColor Yellow
    try {
        $packageJson = Get-Content "package.json" -Raw | ConvertFrom-Json
        $Version = $packageJson.version
        Write-Host "  Version: $Version" -ForegroundColor Green
    }
    catch {
        Write-Error "Failed to read version from package.json: $_"
        exit 1
    }
}
else {
    Write-Host "Using specified version: $Version" -ForegroundColor Yellow
}

# Validate build directory exists
if (-not (Test-Path $BuildDir)) {
    Write-Error "Build directory not found: $BuildDir"
    Write-Host "Please build the project first using:" -ForegroundColor Yellow
    Write-Host "  cmake --build $BuildDir --config Release" -ForegroundColor Yellow
    exit 1
}

Write-Host "Build directory: $BuildDir" -ForegroundColor Yellow

# Determine output directory
if ([string]::IsNullOrEmpty($OutputDir)) {
    $OutputDir = Join-Path $BuildDir "dist"
}

# Create directories
Write-Host ""
Write-Host "Preparing directories..." -ForegroundColor Cyan
$stagingDir = Join-Path $BuildDir "package_staging"
if (Test-Path $stagingDir) {
    Write-Host "  Cleaning existing staging directory..." -ForegroundColor Yellow
    Remove-Item -Recurse -Force $stagingDir
}
New-Item -ItemType Directory -Path $stagingDir -Force | Out-Null
New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
Write-Host "  ✓ Staging directory: $stagingDir" -ForegroundColor Green
Write-Host "  ✓ Output directory: $OutputDir" -ForegroundColor Green

# Python reads the helper tool list and collects the vcpkg licence notices
$python = Get-Command python, python3 -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $python) {
    Write-Error "Python is needed to read scripts/helper-tools.txt and to collect the vcpkg licence notices (scripts/collect-vcpkg-notices.py)"
    exit 1
}

# The helper executables libddb starts as child processes (scripts/helper-tools.txt: image metadata
# with Exiv2, bm3d builds), as file names
$helperTools = @(& $python.Source (Join-Path $PSScriptRoot "check-helper-tools.py") --names)
if ($LASTEXITCODE -ne 0 -or $helperTools.Count -eq 0) {
    Write-Error "Reading scripts/helper-tools.txt failed ($LASTEXITCODE)"
    exit 1
}
$helperExecutables = @($helperTools | ForEach-Object { "$_.exe" })

# The data files libddb looks up at run time, next to ddb.dll: scripts/runtime-data-files.txt is the
# one list of them, shared with the Debian package and its check
$dataFiles = @(Get-Content (Join-Path $PSScriptRoot "runtime-data-files.txt") |
    Where-Object { -not [string]::IsNullOrWhiteSpace($_) -and -not $_.TrimStart().StartsWith("#") } |
    ForEach-Object { $_.Trim() })
if ($dataFiles.Count -eq 0) {
    Write-Error "scripts/runtime-data-files.txt lists no data file"
    exit 1
}

# Define required files for verification
# The DLLs the helpers load are not listed: the zip check that runs the helpers proves they are there
$requiredFiles = @(
    "ddbcmd.exe",
    "ddb.dll"
) + $helperExecutables + $dataFiles

# Verify required files exist
Write-Host ""
Write-Host "Verifying required files..." -ForegroundColor Cyan
$missingFiles = @()
foreach ($file in $requiredFiles) {
    $path = Join-Path $BuildDir $file
    if (Test-Path $path) {
        Write-Host "  ✓ $file" -ForegroundColor Green
    }
    else {
        Write-Host "  ✗ $file (MISSING)" -ForegroundColor Red
        $missingFiles += $file
    }
}

if ($missingFiles.Count -gt 0) {
    Write-Error "Required files are missing. Please ensure the build completed successfully."
    exit 1
}

# Copy executable
Write-Host ""
Write-Host "Copying executable..." -ForegroundColor Cyan
$exePath = Join-Path $BuildDir "ddbcmd.exe"
Copy-Item $exePath $stagingDir -Force
Write-Host "  ✓ ddbcmd.exe" -ForegroundColor Green

# The helper executables sit next to ddbcmd.exe, where libddb looks for them first; Registry puts
# this folder on PATH. Their DLLs (exiv2.dll and the libraries it loads) are copied with
# all the others below.
foreach ($helper in $helperExecutables) {
    Copy-Item (Join-Path $BuildDir $helper) $stagingDir -Force
    Write-Host "  ✓ $helper" -ForegroundColor Green
}

# Copy all DLL files
Write-Host ""
Write-Host "Copying DLL files..." -ForegroundColor Cyan
$dllFiles = Get-ChildItem -Path $BuildDir -Filter "*.dll" -File
$dllCount = 0
foreach ($dll in $dllFiles) {
    Copy-Item $dll.FullName $stagingDir -Force
    $dllCount++
}
Write-Host "  ✓ Copied $dllCount DLL files" -ForegroundColor Green

# Copy support files
Write-Host ""
Write-Host "Copying support files..." -ForegroundColor Cyan
$supportFiles = @($dataFiles)

# Include ddb.bat if it exists (Windows helper script)
if (Test-Path (Join-Path $BuildDir "ddb.bat")) {
    $supportFiles += "ddb.bat"
}

$copiedSupport = 0
foreach ($file in $supportFiles) {
    $sourcePath = Join-Path $BuildDir $file
    if (Test-Path $sourcePath) {
        Copy-Item $sourcePath $stagingDir -Force
        Write-Host "  ✓ $file" -ForegroundColor Green
        $copiedSupport++
    }
    else {
        Write-Host "  - $file (not found, skipping)" -ForegroundColor Yellow
    }
}

# Copy build-lod.exe (mandatory for Gaussian Splat builds, vendor/spark; the workflow fails a
# release build whose zip does not have it)
Write-Host ""
Write-Host "Copying build-lod..." -ForegroundColor Cyan
$buildLodPath = Join-Path $BuildDir "build-lod.exe"
if (Test-Path $buildLodPath) {
    Copy-Item $buildLodPath $stagingDir -Force
    Write-Host "  ✓ build-lod.exe (Gaussian Splat LOD producer)" -ForegroundColor Green
} else {
    Write-Host "  - build-lod.exe (not found, skipping - Gaussian Splat builds fail without it)" -ForegroundColor Yellow
}

# Copy Obj2Tiles.exe if present (optional - enables OGC 3D Tiles generation from OBJ models)
$obj2tilesPath = Join-Path $BuildDir "Obj2Tiles.exe"
if (Test-Path $obj2tilesPath) {
    Copy-Item $obj2tilesPath $stagingDir -Force
    Write-Host "  ✓ Obj2Tiles.exe (OGC 3D Tiles generator)" -ForegroundColor Green
    $obj2tilesLicense = Join-Path $BuildDir "Obj2Tiles.LICENSE.md"
    if (Test-Path $obj2tilesLicense) {
        Copy-Item $obj2tilesLicense $stagingDir -Force
        Write-Host "  ✓ Obj2Tiles.LICENSE.md (AGPL-3.0 license)" -ForegroundColor Green
    }
    $obj2tilesNotices = Join-Path $BuildDir "Obj2Tiles.THIRD_PARTY_NOTICES.md"
    if (Test-Path $obj2tilesNotices) {
        Copy-Item $obj2tilesNotices $stagingDir -Force
        Write-Host "  ✓ Obj2Tiles.THIRD_PARTY_NOTICES.md (licences of the libraries it bundles)" -ForegroundColor Green
    }
    # Bundled libktx native library (Apache-2.0), used by Obj2Tiles for KTX2 texture
    # compression (--texture-format Ktx2). Without it, --texture-format Ktx2 requests fail.
    # It stays in the folder obj2tiles-ktx (obj2tiles::kKtxFolderName), which libddb hands to
    # Obj2Tiles with --ktx-path: the ktx.dll next to ddb.dll is the one of vcpkg that ddb.dll is
    # linked against (copied with the other DLLs above), a different build with the same name.
    $ktxPath = Join-Path $BuildDir "obj2tiles-ktx\ktx.dll"
    if (Test-Path $ktxPath) {
        $ktxStaging = Join-Path $stagingDir "obj2tiles-ktx"
        New-Item -ItemType Directory -Force -Path $ktxStaging | Out-Null
        Copy-Item $ktxPath $ktxStaging -Force
        Write-Host "  ✓ obj2tiles-ktx\ktx.dll (libktx of Obj2Tiles, KTX2 texture compression)" -ForegroundColor Green
    }
} else {
    Write-Host "  - Obj2Tiles.exe (not found, skipping - 3D Tiles generation disabled, bm3d still produced)" -ForegroundColor Yellow
}

# Copy dwg2dxf.exe if present (optional - enables DWG drawings; LibreDWG, GPL-3.0,
# invoked only as a subprocess). Built by scripts/build-libredwg.sh (CI cross-compiles
# it) or scripts/build-libredwg.ps1; found next to ddbcmd.exe, or on PATH in Registry.
$dwg2dxfPath = Join-Path $BuildDir "dwg2dxf.exe"
if (Test-Path $dwg2dxfPath) {
    Copy-Item $dwg2dxfPath $stagingDir -Force
    Write-Host "  ✓ dwg2dxf.exe (LibreDWG DWG converter)" -ForegroundColor Green
    $dwg2dxfLicense = Join-Path $BuildDir "dwg2dxf.LICENSE.txt"
    if (Test-Path $dwg2dxfLicense) {
        Copy-Item $dwg2dxfLicense $stagingDir -Force
        Write-Host "  ✓ dwg2dxf.LICENSE.txt (GPL-3.0 license)" -ForegroundColor Green
    }
} else {
    Write-Host "  - dwg2dxf.exe (not found, skipping - DWG builds fail with an actionable message)" -ForegroundColor Yellow
}

# Copy license files (always included for redistribution compliance)
$licenseFiles = @("LICENSE.md", "THIRD_PARTY_LICENSES.md")
foreach ($lic in $licenseFiles) {
    if (Test-Path $lic) {
        Copy-Item $lic $stagingDir -Force
        Write-Host "  ✓ $lic" -ForegroundColor Green
    }
}

# Licence texts of the helper executables and of the code inside them: the list is shared with the
# Debian package. "<name> | <path>" per line; a '*' in the path matches the vcpkg triplet folder.
Write-Host ""
Write-Host "Copying helper licence texts..." -ForegroundColor Cyan
$repoRoot = Split-Path $PSScriptRoot -Parent
foreach ($line in Get-Content (Join-Path $PSScriptRoot "helper-licences.txt")) {
    if ([string]::IsNullOrWhiteSpace($line) -or $line.TrimStart().StartsWith("#")) { continue }
    $name, $source = $line -split '\s*\|\s*', 2
    $match = Get-Item -Path (Join-Path $repoRoot $source.Trim()) -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $match) {
        Write-Error "Licence text '$source' for $name not found (submodules checked out? build finished?)"
        exit 1
    }
    Copy-Item $match.FullName (Join-Path $stagingDir $name) -Force
    Write-Host "  ✓ $name" -ForegroundColor Green
}

# Licence notices of the vcpkg libraries in the binaries and DLLs (GDAL, PROJ, GEOS, Exiv2, the image
# codecs, zlib ...), in third-party/; the Debian package runs the same collector
Write-Host ""
Write-Host "Collecting the vcpkg licence notices..." -ForegroundColor Cyan
& $python.Source (Join-Path $PSScriptRoot "collect-vcpkg-notices.py") --installed (Join-Path $BuildDir "vcpkg_installed") --output (Join-Path $stagingDir "third-party")
if ($LASTEXITCODE -ne 0) {
    Write-Error "Collecting the vcpkg licence notices failed ($LASTEXITCODE)"
    exit 1
}

# Copy directories (zoneinfo, gdal)
Write-Host ""
Write-Host "Copying directories..." -ForegroundColor Cyan
# gdal: GDAL's data files, found next to the library (process_init.cpp setupGdalData); the build
# stages them (cmake/StageGdalData.cmake)
$directories = @("zoneinfo", "gdal")
$copiedDirs = 0
foreach ($dir in $directories) {
    $sourcePath = Join-Path $BuildDir $dir
    if (Test-Path $sourcePath -PathType Container) {
        Copy-Item -Recurse $sourcePath $stagingDir -Force
        $fileCount = (Get-ChildItem -Recurse $sourcePath -File).Count
        Write-Host "  ✓ $dir/ ($fileCount files)" -ForegroundColor Green
        $copiedDirs++
    }
    else {
        Write-Host "  - $dir/ (not found, skipping)" -ForegroundColor Yellow
    }
}

if (-not (Test-Path (Join-Path $stagingDir "gdal\gdalvrt.xsd"))) {
    Write-Error "The GDAL data folder (gdal) is missing from the build: rasters would warn about missing GDAL data files."
    exit 1
}

# Count total files staged
$totalFiles = (Get-ChildItem -Recurse $stagingDir -File).Count
Write-Host ""
Write-Host "Staging complete:" -ForegroundColor Yellow
Write-Host "  Total files: $totalFiles" -ForegroundColor Yellow

# Create ZIP package
$zipName = "ddb-$Version-Windows.zip"
$zipPath = Join-Path $OutputDir $zipName

Write-Host ""
Write-Host "Creating ZIP package..." -ForegroundColor Cyan
if (Test-Path $zipPath) {
    Write-Host "  Removing existing package..." -ForegroundColor Yellow
    Remove-Item $zipPath -Force
}

try {
    # Use Compress-Archive with optimal compression
    Compress-Archive -Path "$stagingDir\*" -DestinationPath $zipPath -CompressionLevel Optimal -Force
    Write-Host "  ✓ Package created successfully" -ForegroundColor Green
}
catch {
    Write-Error "Failed to create ZIP package: $_"
    exit 1
}

# Display final information
$zipSize = (Get-Item $zipPath).Length / 1MB
Write-Host ""
Write-Host "========================================" -ForegroundColor Green
Write-Host "  Package Creation Complete!" -ForegroundColor Green
Write-Host "========================================" -ForegroundColor Green
Write-Host ""
Write-Host "Package details:" -ForegroundColor Yellow
Write-Host "  File: $zipPath" -ForegroundColor White
Write-Host "  Size: $([Math]::Round($zipSize, 2)) MB" -ForegroundColor White
Write-Host "  Files: $totalFiles" -ForegroundColor White
Write-Host "  Version: $Version" -ForegroundColor White
Write-Host ""

# Optional: List contents for verification (commented out by default)
# Write-Host "Package contents:" -ForegroundColor Yellow
# Get-ChildItem -Recurse $stagingDir -File | Select-Object -ExpandProperty Name | ForEach-Object { Write-Host "  - $_" }

Write-Host "Package is ready for distribution!" -ForegroundColor Green
Write-Host ""

# Note: We intentionally keep the staging directory for inspection
# To clean it up, uncomment the following line:
# Remove-Item -Recurse -Force $stagingDir

exit 0

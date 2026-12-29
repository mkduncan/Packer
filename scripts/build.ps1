<#
.SYNOPSIS
  Single-command configure, build, test, verify, and package workflow.

.DESCRIPTION
  Wraps the CMake presets so local runs and CI execute identical steps.
  Steps: configure, build, test (fast|full|extended|none; win-asan also has
  roundtrip|without-roundtrip, the two halves of full), verify (static-link
  allowlist), sign (disabled unless -Sign and operator credentials are given;
  scripts/sign.ps1), package (portable zip under dist/). Runs inside an MSVC
  developer environment automatically on Windows.

.EXAMPLE
  pwsh scripts/build.ps1 -Preset win-release -Tier full -Verify -Package
#>
param(
    [string]$Preset = "win-release",
    [ValidateSet("none", "fast", "full", "extended", "roundtrip", "without-roundtrip")][string]$Tier = "fast",
    [switch]$Verify,
    [switch]$Sign,
    [switch]$Package,
    [switch]$Clean,
    [string]$DepsCache = "",
    [string]$PrebuiltDepsDir = "",
    [string]$CompilerLauncher = "",
    [string]$LtoCacheDir = "",
    [string]$BuildTarget = ""
)
$ErrorActionPreference = "Stop"
$root = Resolve-Path (Join-Path $PSScriptRoot "..")
Set-Location $root

function Invoke-Step([string]$name, [string]$cmd) {
    Write-Host "==> $name"
    if ($IsWindows -or $env:OS -eq "Windows_NT") {
        & cmd.exe /c "scripts\msvc-env.cmd $cmd"
    } else {
        & bash -c $cmd
    }
    if ($LASTEXITCODE -ne 0) { throw "$name failed with exit code $LASTEXITCODE" }
}

if ($Clean -and (Test-Path "build/$Preset")) { Remove-Item -Recurse -Force "build/$Preset" }
$extraParts = @()
if ($DepsCache) { $extraParts += "-DPACKER_DEPS_DOWNLOAD_DIR=`"$DepsCache`"" }
if ($PrebuiltDepsDir) { $extraParts += "-DPACKER_PREBUILT_DEPS_DIR=`"$PrebuiltDepsDir`"" }
if ($CompilerLauncher) {
    $extraParts += "-DCMAKE_C_COMPILER_LAUNCHER=`"$CompilerLauncher`""
    $extraParts += "-DCMAKE_CXX_COMPILER_LAUNCHER=`"$CompilerLauncher`""
}
if ($LtoCacheDir) { $extraParts += "-DPACKER_LTO_CACHE_DIR=`"$LtoCacheDir`"" }
$extra = $extraParts -join " "
$targetArg = if ($BuildTarget) { "--target $BuildTarget" } else { "" }
Invoke-Step "configure ($Preset)" "cmake --preset $Preset $extra"
Invoke-Step "build ($Preset)" "cmake --build --preset $Preset $targetArg"
if ($Tier -ne "none") {
    Invoke-Step "test ($Tier)" "ctest --preset $Preset-$Tier"
}
if ($Verify) {
    Invoke-Step "static-link verification" "pwsh -NoProfile -File scripts/verify-static.ps1 -BuildDir build/$Preset"
}
if ($Sign) {
    Invoke-Step "sign" "pwsh -NoProfile -File scripts/sign.ps1 -BuildDir build/$Preset -Enable"
}
if ($Package) {
    Invoke-Step "package" "cmake -DBUILD_DIR=build/$Preset -DSOURCE_DIR=. -P scripts/package.cmake"
}
Write-Host "==> done"

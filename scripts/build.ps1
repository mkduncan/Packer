<#
.SYNOPSIS
  Single-command configure, build, test, verify, and package workflow.

.DESCRIPTION
  Wraps the CMake presets so local runs and CI execute identical steps.
  Steps: configure, build, test (fast|full|extended|none), verify (static-link
  allowlist), sign (disabled unless -Sign and operator credentials are given;
  scripts/sign.ps1), package (portable zip under dist/). Runs inside an MSVC
  developer environment automatically on Windows.

.EXAMPLE
  pwsh scripts/build.ps1 -Preset win-release -Tier full -Verify -Package
#>
param(
    [string]$Preset = "win-release",
    [ValidateSet("none", "fast", "full", "extended")][string]$Tier = "fast",
    [switch]$Verify,
    [switch]$Sign,
    [switch]$Package,
    [switch]$Clean,
    [string]$DepsCache = ""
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
$extra = if ($DepsCache) { "-DPACKER_DEPS_DOWNLOAD_DIR=`"$DepsCache`"" } else { "" }
Invoke-Step "configure ($Preset)" "cmake --preset $Preset $extra"
Invoke-Step "build ($Preset)" "cmake --build --preset $Preset"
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

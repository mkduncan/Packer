<#
.SYNOPSIS
  Phase-completion check: clone HEAD into a fresh directory and run the full
  workflow there (configure, build, full tests, static-link verification).
.EXAMPLE
  pwsh scripts/clean-checkout-verify.ps1 -Preset win-release -WorkDir $env:TEMP\packer-clean
#>
param(
    [string]$Preset = "win-release",
    [string]$WorkDir = (Join-Path ([System.IO.Path]::GetTempPath()) "packer-clean-checkout"),
    [ValidateSet("fast", "full", "extended")][string]$Tier = "full"
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (Test-Path $WorkDir) { Remove-Item -Recurse -Force $WorkDir }
git clone --quiet --no-hardlinks "$root" "$WorkDir"
if ($LASTEXITCODE -ne 0) { throw "git clone failed" }
$head = git -C "$WorkDir" rev-parse HEAD
Write-Host "clean checkout of $head in $WorkDir"
& pwsh -NoProfile -File (Join-Path $WorkDir "scripts/build.ps1") -Preset $Preset -Tier $Tier -Verify `
    -DepsCache (Join-Path $root ".deps/dl")
if ($LASTEXITCODE -ne 0) { throw "clean-checkout workflow failed ($LASTEXITCODE)" }
Write-Host "clean-checkout verification PASSED for $head ($Preset, tier $Tier)"

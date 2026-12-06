<#
.SYNOPSIS
  Checks (or with -Fix, applies) clang-format across all first-party C/C++
  sources under src/, tests/, and fuzz/ using the repository's .clang-format.
#>
param(
    [switch]$Fix
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $cf = (Get-Command clang-format -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source)
    if (-not $cf) {
        $resolved = & cmd /c "`"$root\scripts\msvc-env.cmd`" where clang-format" 2>$null
        $cf = ($resolved | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -First 1)
    }
    if (-not $cf) { throw "clang-format not found on PATH or via scripts/msvc-env.cmd" }
    Write-Host "Using: $cf"
    & $cf --version

    $files = @(Get-ChildItem -Path src, tests, fuzz -Recurse -File -Include *.cpp, *.hpp, *.c, *.h |
               Sort-Object FullName |
               ForEach-Object { $_.FullName.Substring($root.Length + 1).Replace('\', '/') })
    Write-Host "Files: $($files.Count)"

    $batchSize = 50
    $failed = $false
    for ($i = 0; $i -lt $files.Count; $i += $batchSize) {
        $end = [Math]::Min($i + $batchSize - 1, $files.Count - 1)
        $batch = $files[$i..$end]
        if ($Fix) {
            & $cf -i --style=file @batch
        } else {
            & $cf --style=file --dry-run --Werror @batch
        }
        if ($LASTEXITCODE -ne 0) { $failed = $true }
    }
    if ($failed) {
        throw "clang-format check failed; run: pwsh -NoProfile -File scripts/check-format.ps1 -Fix"
    }
    if ($Fix) {
        Write-Host "Formatted $($files.Count) files."
    } else {
        Write-Host "clang-format check passed ($($files.Count) files)."
    }
} finally {
    Pop-Location
}

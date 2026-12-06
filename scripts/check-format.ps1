<#
.SYNOPSIS
  Checks (or with -Fix, applies) clang-format across all first-party C/C++
  sources under src/, tests/, and fuzz/ using the repository's .clang-format.
  Enforces the pinned clang-format version (default 22.1.3) so formatting
  never drifts across toolchains or CI runner updates.
#>
param(
    [switch]$Fix,
    [string]$ExpectedVersion = "22.1.3"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $candidates = [System.Collections.Generic.List[string]]::new()
    if ($env:PACKER_CLANG_FORMAT -and (Test-Path -LiteralPath $env:PACKER_CLANG_FORMAT)) {
        $candidates.Add($env:PACKER_CLANG_FORMAT)
    }
    $msvcWhere = & cmd /c "`"$root\scripts\msvc-env.cmd`" where clang-format" 2>$null
    foreach ($p in $msvcWhere) {
        if ($p -and (Test-Path -LiteralPath $p) -and -not $candidates.Contains($p)) {
            $candidates.Add($p)
        }
    }
    foreach ($cmd in (Get-Command clang-format -All -ErrorAction SilentlyContinue)) {
        if ($cmd.Source -and (Test-Path -LiteralPath $cmd.Source) -and -not $candidates.Contains($cmd.Source)) {
            $candidates.Add($cmd.Source)
        }
    }
    if ($candidates.Count -eq 0) {
        throw "clang-format $ExpectedVersion not found on PATH or via scripts/msvc-env.cmd"
    }

    $cf = $null
    $cfVerText = $null
    $foundVersions = @()
    foreach ($cand in $candidates) {
        $verOut = (& $cand --version 2>$null) -join " "
        $verNum = if ($verOut -match 'clang-format version ([0-9]+\.[0-9]+\.[0-9]+)') { $Matches[1] } else { "unknown" }
        $foundVersions += "$verNum ($cand)"
        if (-not $ExpectedVersion -or $verNum -eq $ExpectedVersion) {
            $cf = $cand
            $cfVerText = $verOut
            break
        }
    }
    if (-not $cf) {
        throw ("clang-format $ExpectedVersion is required to match CI, but found: " +
               ($foundVersions -join "; ") +
               ". Install Visual Studio LLVM $ExpectedVersion or run: python -m pip install clang-format==$ExpectedVersion")
    }

    Write-Host "Using: $cf"
    Write-Host $cfVerText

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

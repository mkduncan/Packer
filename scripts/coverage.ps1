<#
.SYNOPSIS
  Code-coverage measurement for first-party code (Section 31.7, D-0052):
  runs the fast and full test tiers of the win-coverage build (clang-cl
  source-based coverage) and reports line, function, region, and branch
  coverage of src/ only. Run inside scripts/msvc-env.cmd after
  `cmake --preset win-coverage` and `cmake --build --preset win-coverage`.
.EXAMPLE
  scripts\msvc-env.cmd pwsh -NoProfile -File scripts/coverage.ps1 -Report build/coverage.txt
#>
param(
    [string]$BuildDir = "build/win-coverage",
    [string]$Report = "",
    [int]$Jobs = 6
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$build = (Resolve-Path $BuildDir).Path
$raw = Join-Path $build "coverage-raw"
if (Test-Path -LiteralPath $raw) { Remove-Item -LiteralPath $raw -Recurse -Force }
New-Item -ItemType Directory -Path $raw | Out-Null

# One raw profile per process and instrumented module.
$env:LLVM_PROFILE_FILE = Join-Path $raw "%p-%m.profraw"
Push-Location $root
try {
    & ctest --preset win-coverage-full -j $Jobs
    $testExit = $LASTEXITCODE
} finally {
    Pop-Location
    Remove-Item Env:LLVM_PROFILE_FILE
}
"ctest exit code: $testExit"

$profiles = @(Get-ChildItem -LiteralPath $raw -Filter *.profraw)
"raw profiles: $($profiles.Count)"
$merged = Join-Path $build "coverage.profdata"
$list = Join-Path $build "coverage-profiles.txt"
$profiles.FullName | Set-Content -LiteralPath $list -Encoding ascii
& llvm-profdata merge -sparse "-input-files=$list" -o $merged
if ($LASTEXITCODE -ne 0) { throw "llvm-profdata merge failed" }

# Every executable built from first-party code; the report covers src/ only.
$objects = @(Get-ChildItem -LiteralPath $build -Recurse -Filter *.exe |
    Where-Object { $_.FullName -notmatch '[\\/](_deps|CMakeFiles)[\\/]' } | ForEach-Object FullName)
$covArgs = @("report", $objects[0])
foreach ($o in $objects | Select-Object -Skip 1) { $covArgs += @("-object", $o) }
$covArgs += @("-instr-profile=$merged", "-path-equivalence=/packer-src,$root",
    "-ignore-filename-regex=([\\/]_deps[\\/]|[\\/]tests[\\/]|[\\/]fuzz[\\/]|[\\/]build[\\/])")
$out = & llvm-cov @covArgs
if ($LASTEXITCODE -ne 0) { throw "llvm-cov report failed" }
$out
if ($Report) { $out | Set-Content -LiteralPath $Report -Encoding utf8 }
exit $testExit

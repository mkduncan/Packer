<#
.SYNOPSIS
  Verifies that Windows release artifacts import only allowlisted OS DLLs.

.DESCRIPTION
  Runs `dumpbin /dependents` on every executable given (or every .exe in the
  build directory's src folder), compares each import with
  packaging/windows-dll-allowlist.txt, and writes a report. Exits 1 when any
  import is not allowlisted, 2 on usage or tool errors. Must run inside an MSVC
  developer environment (scripts/msvc-env.cmd).

.EXAMPLE
  scripts\msvc-env.cmd pwsh -NoProfile -File scripts/verify-static.ps1 -BuildDir build/win-release
#>
param(
    [string]$BuildDir = "build/win-release",
    [string[]]$Artifacts = @(),
    [string]$Allowlist = (Join-Path $PSScriptRoot "../packaging/windows-dll-allowlist.txt"),
    [string]$Report = "",
    # Sanitizer builds only: the sanitizer runtime, which MSVC ships as a DLL
    # alone. Release artifacts are verified without it.
    [string[]]$SanitizerRuntime = @()
)
$ErrorActionPreference = "Stop"

if (-not (Get-Command dumpbin.exe -ErrorAction SilentlyContinue)) {
    Write-Error "dumpbin.exe not found; run inside scripts\msvc-env.cmd"
    exit 2
}
$Artifacts = @($Artifacts | ForEach-Object { "$_".Split(";") } | Where-Object { $_ })
if ($Artifacts.Count -eq 0) {
    $Artifacts = @(Get-ChildItem -Path (Join-Path $BuildDir "src") -Recurse -Filter *.exe | ForEach-Object FullName)
}
if ($Artifacts.Count -eq 0) {
    Write-Error "no artifacts found under $BuildDir/src"
    exit 2
}
$allowed = @{}
foreach ($line in Get-Content $Allowlist) {
    $t = $line.Trim()
    if ($t -and -not $t.StartsWith("#")) { $allowed[$t.ToLowerInvariant()] = $true }
}
if (-not $Report) { $Report = Join-Path $BuildDir "static-link-report.txt" }

$lines = [System.Collections.Generic.List[string]]::new()
$lines.Add("Static-link verification report (Windows PE import allowlist)")
$lines.Add("Allowlist: $((Resolve-Path $Allowlist).Path)")
$runtime = @{}
foreach ($r in @($SanitizerRuntime | ForEach-Object { "$_".Split(";") } | Where-Object { $_ })) {
    $runtime[$r.ToLowerInvariant()] = $true
    $lines.Add("Sanitizer build: $r allowed as the sanitizer runtime")
}
$failed = $false
foreach ($a in $Artifacts) {
    $out = & dumpbin.exe /nologo /dependents $a 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Error "dumpbin failed on $a"; exit 2 }
    $deps = @()
    $inSection = $false
    foreach ($l in $out) {
        if ($l -match "Image has the following (delay load )?dependencies") { $inSection = $true; continue }
        if ($inSection) {
            $t = "$l".Trim()
            if ($t -eq "Summary") { break }
            if ($t -match "^[A-Za-z0-9_.\-]+\.(dll|DLL)$") { $deps += $t }
        }
    }
    $lines.Add("")
    $lines.Add("Artifact: $([System.IO.Path]::GetFileName($a))  ($((Get-Item $a).Length) bytes)")
    foreach ($d in $deps) {
        $key = $d.ToLowerInvariant()
        $status = if ($allowed.ContainsKey($key)) { "allowed (OS)" }
                  elseif ($runtime.ContainsKey($key)) { "allowed (sanitizer runtime)" }
                  else { $failed = $true; "NOT ALLOWED" }
        $lines.Add(("  {0,-28} {1}" -f $d, $status))
    }
}
$lines.Add("")
$lines.Add($(if ($failed) { "RESULT: FAIL" } else { "RESULT: PASS" }))
$lines | Set-Content -Encoding utf8 $Report
$lines | ForEach-Object { Write-Output $_ }
if ($failed) { exit 1 } else { exit 0 }

<#
.SYNOPSIS
  Cross-configuration test (D-0052): two builds of Packer (for
  example MSVC and clang-cl) create deterministic archives of the same input
  with every built-in profile on 1 and 8 threads. All four archives of a
  profile must be identical byte for byte, and each build must verify and
  extract the other build's archive bit-exactly.
.EXAMPLE
  scripts/cross-config.ps1 -BuildA build/win-release -BuildB build/win-msvc-release -Inputs tests/data,docs,src
#>
param(
    [Parameter(Mandatory)][string]$BuildA,
    [Parameter(Mandatory)][string]$BuildB,
    [Parameter(Mandatory)][string[]]$Inputs,
    [string[]]$Profiles = @("Quick", "Balanced", "Maximum", "Extreme", "Archive Preservation", "Fast Extraction", "Custom"),
    [string]$Work = (Join-Path ([IO.Path]::GetTempPath()) "packer-cross-config")
)
$ErrorActionPreference = "Stop"
# `pwsh -File` passes "a,b,c" as one string.
$Inputs = @($Inputs | ForEach-Object { $_ -split "," } | Where-Object { $_ })
$builds = [ordered]@{
    A = (Resolve-Path (Join-Path $BuildA "src/packer.exe")).Path
    B = (Resolve-Path (Join-Path $BuildB "src/packer.exe")).Path
}

function Invoke-Checked([string]$exe, [string[]]$arguments, [switch]$AllowWarnings) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0 -and (-not $AllowWarnings -or $LASTEXITCODE -ne 1)) {
        throw "$exe $($arguments -join ' ') exited $LASTEXITCODE"
    }
}

# Relative path -> SHA-256 of every file under $root.
function Get-Tree([string]$root) {
    $root = (Resolve-Path -LiteralPath $root).Path
    $tree = @{}
    Get-ChildItem -LiteralPath $root -Recurse -File -Force | ForEach-Object {
        $tree[$_.FullName.Substring($root.Length).TrimStart('\', '/')] = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash
    }
    $tree
}

function Compare-Tree([hashtable]$want, [string]$root) {
    $got = Get-Tree $root
    if ($got.Count -ne $want.Count) { return "$($got.Count) files restored, $($want.Count) expected" }
    foreach ($k in $want.Keys) {
        if ($got[$k] -ne $want[$k]) { return "'$k' differs or is missing" }
    }
    return $null
}

if (Test-Path -LiteralPath $Work) { Remove-Item -LiteralPath $Work -Recurse -Force }
$in = Join-Path $Work "in"
New-Item -ItemType Directory -Path $in | Out-Null
foreach ($i in $Inputs) { Copy-Item -LiteralPath $i -Destination $in -Recurse }
$source = Get-Tree $in
"inputs: $($source.Count) files, $(((Get-ChildItem -LiteralPath $in -Recurse -File | Measure-Object Length -Sum).Sum)) bytes"
"A: $($builds.A)"
"B: $($builds.B)"

$failures = 0
foreach ($p in $Profiles) {
    $tag = $p.ToLowerInvariant().Replace(" ", "-")
    $digests = [ordered]@{}
    foreach ($b in $builds.Keys) {
        foreach ($t in 1, 8) {
            $archive = Join-Path $Work "$tag-$b-$t.pkra"
            Invoke-Checked $builds[$b] @("create", $archive, $in, "--profile", $p, "--threads", "$t", "--deterministic", "--no-security", "--quiet") -AllowWarnings:($p -eq "Extreme")
            $digests["$b$t"] = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash
        }
    }
    $same = @($digests.Values | Select-Object -Unique).Count -eq 1
    $problems = @()
    if (-not $same) { $problems += "archives differ: " + (($digests.GetEnumerator() | ForEach-Object { "$($_.Key)=$($_.Value.Substring(0, 12))" }) -join " ") }
    # Each build verifies and extracts the archive the other one created.
    foreach ($pair in @(@("A", "B"), @("B", "A"))) {
        $maker, $reader = $pair
        $archive = Join-Path $Work "$tag-$maker-8.pkra"
        Invoke-Checked $builds[$reader] @("verify", $archive, "--quiet")
        $out = Join-Path $Work "$tag-$maker-by-$reader"
        Invoke-Checked $builds[$reader] @("extract", $archive, "--output", $out, "--quiet")
        $diff = Compare-Tree $source (Join-Path $out "in")
        if ($diff) { $problems += "$reader extracting $maker's archive: $diff" }
    }
    $size = (Get-Item -LiteralPath (Join-Path $Work "$tag-A-8.pkra")).Length
    if ($problems.Count -eq 0) {
        "{0,-22} {1,10} bytes  {2}  identical on A/B x 1/8 threads; cross-verified and cross-extracted bit-exactly" -f $p, $size, $digests["A8"].Substring(0, 16)
    } else {
        $failures++
        "{0,-22} FAILED: {1}" -f $p, ($problems -join "; ")
    }
}
# Capped-memory determinism (Item 6, D-0092): Maximum with resources.max_memory_mib=200.
if ($Profiles -contains "Maximum") {
    $capDigests = [ordered]@{}
    foreach ($b in $builds.Keys) {
        foreach ($t in 1, 8) {
            $archive = Join-Path $Work "maximum-cap200-$b-$t.pkra"
            Invoke-Checked $builds[$b] @("create", $archive, $in, "--profile", "Maximum", "--set", "resources.max_memory_mib=200", "--threads", "$t", "--deterministic", "--no-security", "--quiet")
            $capDigests["$b$t"] = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash
        }
    }
    $capProblems = @()
    if (@($capDigests.Values | Select-Object -Unique).Count -ne 1) {
        $capProblems += "archives differ: " + (($capDigests.GetEnumerator() | ForEach-Object { "$($_.Key)=$($_.Value.Substring(0, 12))" }) -join " ")
    }
    foreach ($pair in @(@("A", "B"), @("B", "A"))) {
        $maker, $reader = $pair
        $archive = Join-Path $Work "maximum-cap200-$maker-8.pkra"
        Invoke-Checked $builds[$reader] @("verify", $archive, "--quiet")
        $out = Join-Path $Work "maximum-cap200-$maker-by-$reader"
        Invoke-Checked $builds[$reader] @("extract", $archive, "--output", $out, "--quiet")
        $diff = Compare-Tree $source (Join-Path $out "in")
        if ($diff) { $capProblems += "$reader extracting $maker's capped archive: $diff" }
    }
    $capSize = (Get-Item -LiteralPath (Join-Path $Work "maximum-cap200-A-8.pkra")).Length
    if ($capProblems.Count -eq 0) {
        "{0,-22} {1,10} bytes  {2}  identical on A/B x 1/8 threads; cross-verified and cross-extracted bit-exactly" -f "Maximum (200 MiB cap)", $capSize, $capDigests["A8"].Substring(0, 16)
    } else {
        $failures++
        "{0,-22} FAILED: {1}" -f "Maximum (200 MiB cap)", ($capProblems -join "; ")
    }
}
if ($failures -gt 0) { "$failures of $($Profiles.Count) profiles failed"; exit 1 }
"all $($Profiles.Count) profiles passed"

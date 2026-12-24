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
$Profiles = @($Profiles | ForEach-Object { $_ -split "," } | Where-Object { $_ })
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

function Start-CreateJob([string]$exe, [string]$archive, [string]$inputDir, [string]$profile, [int]$threads, [string[]]$extraArgs = @(), [bool]$allowWarn = $false) {
    $cmdArgs = @("create", $archive, $inputDir, "--profile", $profile, "--threads", "$threads", "--deterministic", "--no-security", "--quiet") + $extraArgs
    return Start-Job -ScriptBlock {
        param($e, $a, $aw)
        $out = & $e @a 2>&1
        $rc = $LASTEXITCODE
        if ($rc -ne 0 -and (-not $aw -or $rc -ne 1)) {
            throw "$e $($a -join ' ') exited $rc`n$($out -join "`n")"
        }
    } -ArgumentList $exe, $cmdArgs, $allowWarn
}

function Wait-AllJobs([object[]]$jobs) {
    if ($jobs.Count -eq 0) { return }
    Wait-Job -Job $jobs | Out-Null
    $errors = @()
    foreach ($j in $jobs) {
        try {
            Receive-Job -Job $j -ErrorAction Stop | Out-Null
        } catch {
            $errors += $_.ToString()
        } finally {
            Remove-Job -Job $j -Force
        }
    }
    if ($errors.Count -gt 0) {
        throw ($errors -join "`n")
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

# Build all requested archives, running Extreme 1-thread alongside the lighter
# profiles on separate cores, then Extreme 8-thread sequentially.
$createCases = [System.Collections.Generic.List[hashtable]]::new()
foreach ($p in $Profiles) {
    $createCases.Add(@{
        Label = $p
        Tag = $p.ToLowerInvariant().Replace(" ", "-")
        Profile = $p
        Extra = @()
        AllowWarn = ($p -eq "Extreme")
    })
}
if ($Profiles -contains "Maximum") {
    $createCases.Add(@{
        Label = "Maximum (200 MiB cap)"
        Tag = "maximum-cap200"
        Profile = "Maximum"
        Extra = @("--set", "resources.max_memory_mib=200")
        AllowWarn = $false
    })
}

$hasExtreme = $Profiles -contains "Extreme"
$wave1Jobs = @()
if ($hasExtreme) {
    # Extreme 1-thread on A and B concurrently (2 cores total).
    $wave1Jobs += Start-CreateJob $builds.A (Join-Path $Work "extreme-A-1.pkra") $in "Extreme" 1 @() $true
    $wave1Jobs += Start-CreateJob $builds.B (Join-Path $Work "extreme-B-1.pkra") $in "Extreme" 1 @() $true
}
# Run all non-Extreme profiles (and then Extreme 8-thread sequentially) in a third
# job on the remaining cores while Extreme 1-thread (A, B) runs concurrently.
$nonExtreme = @($createCases | Where-Object { $_.Label -ne "Extreme" })
if ($nonExtreme.Count -gt 0 -or $hasExtreme) {
    $wave1Jobs += Start-Job -ScriptBlock {
        param($bA, $bB, $workDir, $inputDir, $cases, $runExtreme8)
        foreach ($c in $cases) {
            foreach ($pair in @(@("A", $bA), @("B", $bB))) {
                $bk = $pair[0]; $exe = $pair[1]
                foreach ($t in 1, 8) {
                    $arc = Join-Path $workDir "$($c.Tag)-$bk-$t.pkra"
                    $cmdArgs = @("create", $arc, $inputDir, "--profile", $c.Profile, "--threads", "$t", "--deterministic", "--no-security", "--quiet")
                    if ($c.Extra) { $cmdArgs += $c.Extra }
                    $out = & $exe @cmdArgs 2>&1
                    $rc = $LASTEXITCODE
                    if ($rc -ne 0 -and (-not $c.AllowWarn -or $rc -ne 1)) {
                        throw "$exe $($cmdArgs -join ' ') exited $rc`n$($out -join "`n")"
                    }
                }
            }
        }
        if ($runExtreme8) {
            foreach ($pair in @(@("A", $bA), @("B", $bB))) {
                $bk = $pair[0]; $exe = $pair[1]
                $arc = Join-Path $workDir "extreme-$bk-8.pkra"
                $cmdArgs = @("create", $arc, $inputDir, "--profile", "Extreme", "--threads", "8", "--deterministic", "--no-security", "--quiet")
                $out = & $exe @cmdArgs 2>&1
                $rc = $LASTEXITCODE
                if ($rc -ne 0 -and $rc -ne 1) {
                    throw "$exe $($cmdArgs -join ' ') exited $rc`n$($out -join "`n")"
                }
            }
        }
    } -ArgumentList $builds.A, $builds.B, $Work, $in, $nonExtreme, $hasExtreme
}
Wait-AllJobs $wave1Jobs

$failures = 0
foreach ($c in $createCases) {
    $tag = $c.Tag
    $digests = [ordered]@{}
    foreach ($b in $builds.Keys) {
        foreach ($t in 1, 8) {
            $archive = Join-Path $Work "$tag-$b-$t.pkra"
            $digests["$b$t"] = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash
        }
    }
    $same = @($digests.Values | Select-Object -Unique).Count -eq 1
    $problems = @()
    if (-not $same) { $problems += "archives differ: " + (($digests.GetEnumerator() | ForEach-Object { "$($_.Key)=$($_.Value.Substring(0, 12))" }) -join " ") }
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
        "{0,-22} {1,10} bytes  {2}  identical on A/B x 1/8 threads; cross-verified and cross-extracted bit-exactly" -f $c.Label, $size, $digests["A8"].Substring(0, 16)
    } else {
        $failures++
        "{0,-22} FAILED: {1}" -f $c.Label, ($problems -join "; ")
    }
}
if ($failures -gt 0) { "$failures of $($Profiles.Count) profiles failed"; exit 1 }
"all $($Profiles.Count) profiles passed"

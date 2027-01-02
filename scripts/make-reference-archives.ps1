<#
.SYNOPSIS
  Writes a new set of reference archives (docs/format/compatibility.md) and its manifest.

.DESCRIPTION
  For a release whose archives have no reference set yet. Writes every seed
  archive of packer_fuzz_seedgen (one per codec, filter, stream transform,
  dictionary codec, delta coding, and structure variant) and one
  deterministic archive per built-in profile of a small generated tree into
  tests/reference-archives/<Name>, extracts each with the same build, and
  records each archive's SHA-256 and every restored file's size and SHA-256
  in MANIFEST.txt. A committed set is never regenerated or changed: every
  later build must restore it bit-exactly
  (fast.Compat.ReferenceArchivesRestoreBitExactly). Security descriptors and
  owners are not captured, so the archives hold no account identifiers.
  -Recovery writes archives with a recovery record instead (format 1.2); the
  test also damages and repairs those. -Seeds writes only the seed archives of
  this name, such as derived-wav-takx.pkra or codec-kanzi-content-*.pkra, for a
  release that adds them and changes nothing else.

.EXAMPLE
  scripts\msvc-env.cmd pwsh -NoProfile -File scripts/make-reference-archives.ps1 -BuildDir build/win-release -Name format-1.0
#>
param(
    [string]$BuildDir = "build/win-release",
    [Parameter(Mandatory = $true)][string]$Name,
    [switch]$Recovery,
    [string]$Seeds
)
$ErrorActionPreference = "Stop"

$root = Resolve-Path (Join-Path $PSScriptRoot "..")
$out = Join-Path $root "tests/reference-archives/$Name"
if (Test-Path $out) { Write-Error "$out exists; a reference set is never regenerated"; exit 2 }
$exe = $IsWindows ? ".exe" : ""
$packer = (Resolve-Path (Join-Path $BuildDir "src/packer$exe")).Path
$seedgen = (Resolve-Path (Join-Path $BuildDir "fuzz/packer_fuzz_seedgen$exe")).Path
$tmp = Join-Path ([System.IO.Path]::GetTempPath()) ("packer-reference-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force $out, $tmp | Out-Null

function Invoke-Checked([string]$exe, [string[]]$arguments, [string]$stdinText = $null, [switch]$AllowWarnings) {
    if ($null -ne $stdinText) {
        $psi = [System.Diagnostics.ProcessStartInfo]::new($exe)
        foreach ($arg in $arguments) { [void]$psi.ArgumentList.Add($arg) }
        $psi.UseShellExecute = $false
        $psi.RedirectStandardInput = $true
        $proc = [System.Diagnostics.Process]::Start($psi)
        $proc.StandardInput.Write($stdinText)
        $proc.StandardInput.Close()
        $proc.WaitForExit()
        if ($proc.ExitCode -ne 0 -and (-not $AllowWarnings -or $proc.ExitCode -ne 1)) {
            throw "$exe $($arguments -join ' ') exited $($proc.ExitCode)"
        }
        return
    }
    & $exe @arguments
    if ($LASTEXITCODE -ne 0 -and (-not $AllowWarnings -or $LASTEXITCODE -ne 1)) {
        throw "$exe $($arguments -join ' ') exited $LASTEXITCODE"
    }
}

# Seed archives: one per method and structure variant.
if (-not $Recovery) {
    Invoke-Checked $seedgen @("$tmp/seeds")
    $wanted = if ($Seeds) { $Seeds } else { "*.pkra" }
    Get-ChildItem "$tmp/seeds/archive" -Filter $wanted | ForEach-Object { Copy-Item $_.FullName $out }
}

# A small tree with text, a table, numeric samples, duplicates, JPEGs, an
# empty file, a deep path, and a non-ASCII name; every byte is generated.
$tree = Join-Path $tmp "tree"
$utf8 = [System.Text.UTF8Encoding]::new($false)
function Write-Text([string]$rel, [string]$text) {
    $p = Join-Path $tree $rel
    New-Item -ItemType Directory -Force (Split-Path $p) | Out-Null
    [System.IO.File]::WriteAllText($p, $text, $utf8)
}
$sb = [System.Text.StringBuilder]::new()
for ($i = 0; $i -lt 600; $i++) {
    [void]$sb.Append("Line $i of the reference text: archives written by this release must restore bit-exactly in every later build.`n")
}
Write-Text "docs/readme.txt" $sb.ToString()
Write-Text "docs/copy-of-readme.txt" $sb.ToString()
$sb.Clear() | Out-Null
[void]$sb.Append("id,square,cube,label`n")
for ($i = 0; $i -lt 1500; $i++) { [void]$sb.Append("$i,$($i * $i),$([long]$i * $i * $i),item-$($i % 37)`n") }
Write-Text "data/table.csv" $sb.ToString()
$samples = [byte[]]::new(32768)
for ($i = 0; $i -lt 16384; $i++) {
    $v = ($i * 7 + ($i -shr 4)) -band 0xFFFF
    $samples[2 * $i] = $v -band 0xFF
    $samples[2 * $i + 1] = $v -shr 8
}
New-Item -ItemType Directory -Force (Join-Path $tree "data") | Out-Null
[System.IO.File]::WriteAllBytes((Join-Path $tree "data/samples.bin"), $samples)
New-Item -ItemType Directory -Force (Join-Path $tree "photos") | Out-Null
Get-ChildItem (Join-Path $root "tests/data/jpeg") -Filter *.jpg | ForEach-Object { Copy-Item $_.FullName (Join-Path $tree "photos") }
Write-Text "empty.txt" ""
Write-Text "deep/a/b/c/d/leaf.txt" "leaf`n"
Write-Text "names/$([char]0x00FC)n$([char]0x00EF)c$([char]0x00F6)d$([char]0x00E9) $([char]0x2713).txt" "non-ASCII name`n"

$profiles = @("Quick", "Balanced", "Maximum", "Extreme", "Archive Preservation", "Fast Extraction", "Custom")
if ($Seeds) { $profiles = @() }
if ($Recovery) {
    $profiles = @()
    # The smallest record, the largest share, a usual one, and one in an encrypted archive.
    $common = @("--no-security", "--quiet", "--recovery")
    $sealed = @("--encrypt", "--password-stdin")
    Invoke-Checked $packer (@("create", (Join-Path $out "recovery-1-percent.pkra"), (Join-Path $tree "deep"), "--deterministic") + $common + "1%")
    Invoke-Checked $packer (@("create", (Join-Path $out "recovery-10-percent.pkra"), $tree, "--deterministic") + $common + "10%")
    Invoke-Checked $packer (@("create", (Join-Path $out "recovery-50-percent.pkra"), $tree, "--deterministic") + $common + "50%")
    Invoke-Checked $packer (@("create", (Join-Path $out "encrypted-recovery.pkra"), $tree) + $sealed + $common + "10%") "fuzz`n"
}
foreach ($p in $profiles) {
    $file = "profile-" + $p.ToLowerInvariant().Replace(" ", "-") + ".pkra"
    Invoke-Checked $packer @("create", (Join-Path $out $file), $tree, "--profile", $p, "--deterministic", "--no-security", "--quiet") -AllowWarnings:($p -eq "Extreme")
}

# Multi-segment encrypted archive (> 1 MiB stored payload -> 2 XChaCha20-Poly1305 AEAD segments).
if (-not $Recovery -and -not $Seeds) {
    $multi = Join-Path $tmp "multi.bin"
    $multiBytes = [byte[]]::new(1048576 + 4096)
    [System.Random]::new(24681357).NextBytes($multiBytes)
    [System.IO.File]::WriteAllBytes($multi, $multiBytes)
    Invoke-Checked $packer @("create", (Join-Path $out "encrypted-multisegment.pkra"), $multi, "--profile", "Quick", "--codec", "store", "--encrypt", "--password-stdin", "--no-security", "--quiet") "fuzz`n"
}

# Manifest: each archive's digest and file count, then every restored file.
$lines = [System.Collections.Generic.List[string]]::new()
$lines.Add("# Packer reference archives, set $Name; written by $(& $packer --version)")
$lines.Add("# archive<TAB>name<TAB>sha256<TAB>files and links; file<TAB>archive<TAB>path<TAB>size<TAB>sha256;")
$lines.Add("# link<TAB>archive<TAB>path<TAB>target")
foreach ($a in Get-ChildItem $out -Filter *.pkra | Sort-Object Name) {
    $x = Join-Path $tmp ("x/" + $a.BaseName)
    if ($a.Name.StartsWith("encrypted-")) {
        Invoke-Checked $packer @("verify", $a.FullName, "--password-stdin", "--quiet") "fuzz`n"
        Invoke-Checked $packer @("extract", $a.FullName, "--output", $x, "--links", "restore", "--password-stdin", "--quiet") "fuzz`n"
    } else {
        Invoke-Checked $packer @("verify", $a.FullName, "--quiet")
        Invoke-Checked $packer @("extract", $a.FullName, "--output", $x, "--links", "restore", "--quiet")
    }
    $isLink = { param($i) $i.LinkType -eq "SymbolicLink" -or $i.LinkType -eq "Junction" }
    $items = @(Get-ChildItem $x -Recurse -Force | Where-Object {
        (& $isLink $_) -or -not $_.PSIsContainer
    } | ForEach-Object {
        [pscustomobject]@{ Rel = $_.FullName.Substring($x.Length + 1).Replace("\", "/"); Item = $_ }
    } | Sort-Object { $_.Rel } -Culture "")
    $lines.Add("archive`t$($a.Name)`t$((Get-FileHash $a.FullName -Algorithm SHA256).Hash.ToLowerInvariant())`t$($items.Count)")
    foreach ($f in $items) {
        if (& $isLink $f.Item) {
            $lines.Add("link`t$($a.Name)`t$($f.Rel)`t$($f.Item.Target)")
        } else {
            $h = (Get-FileHash -LiteralPath $f.Item.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
            $lines.Add("file`t$($a.Name)`t$($f.Rel)`t$($f.Item.Length)`t$h")
        }
    }
}
[System.IO.File]::WriteAllText((Join-Path $out "MANIFEST.txt"), ($lines -join "`n") + "`n", $utf8)
Remove-Item -Recurse -Force $tmp
Write-Output "wrote $((Get-ChildItem $out -Filter *.pkra).Count) archives and MANIFEST.txt to $out"

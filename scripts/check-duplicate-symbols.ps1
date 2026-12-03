<#
.SYNOPSIS
  Fails when two static libraries in the link define the same external symbol.

.DESCRIPTION
  Static linking puts every dependency in one symbol namespace (Section 4.9).
  MSVC's linker silently takes the first definition it finds in a library, so
  this check lists the defined external symbols of every given .lib with
  llvm-nm and reports any symbol defined by more than one library.
  llvm-nm does not mark COFF COMDAT (select-any) definitions, so symbols that
  are COMDAT by construction are excluded by name: C++ mangled names (inline
  functions, templates, RTTI), compiler-generated constants and exception
  descriptors, and UCRT header inline functions (printf/scanf family
  including the _s_l variants, fabsf, fabsl, frexpl, gmtime_s and
  localtime_s, emitted by unoptimized clang-cl builds and by C++ sources), and
  the STL's extern "C" inline _Check_memory_order (<atomic>, emitted by
  unoptimized builds).
  Real collisions between libraries -- C-linkage functions or data such as
  crc32, deflate, XXH64, or divsufsort -- are still reported.
  Exit codes: 0 no duplicates, 1 duplicates found, 2 tool or usage error.
#>
param(
    [Parameter(Mandatory = $true)][string]$Libraries,
    [string]$Nm = "llvm-nm"
)
$ErrorActionPreference = "Stop"
$libs = @($Libraries.Split(";") | Where-Object { $_ })
if (-not (Get-Command $Nm -ErrorAction SilentlyContinue)) {
    $vsLlvm = Join-Path $env:VCINSTALLDIR "Tools\Llvm\x64\bin\llvm-nm.exe"
    if ($env:VCINSTALLDIR -and (Test-Path $vsLlvm)) { $Nm = $vsLlvm } else { Write-Error "llvm-nm not found"; exit 2 }
}
$comdatByConstruction = '^(\?|_CT|_TI\d|_CTA\d|__ymm@|__xmm@|__real@|__isa_available_default$|__local_stdio_(printf|scanf)_options$|_Avx2WmemEnabledWeakValue$|_*v?[fs]?n?w?(printf|scanf)(_s)?(_l)?$|fabs[fl]$|frexpl$|(gmtime|localtime)(32|64)?_s$|_Check_memory_order$)'
$owners = @{}
foreach ($lib in $libs) {
    if (-not (Test-Path $lib)) { Write-Error "missing library $lib"; exit 2 }
    $name = [System.IO.Path]::GetFileName($lib)
    # --defined-only --extern-only; lines look like "<addr> <type> <symbol>".
    $out = & $Nm --defined-only --extern-only --no-sort --format=posix $lib 2>$null
    if ($LASTEXITCODE -ne 0) { Write-Error "llvm-nm failed on $lib"; exit 2 }
    $seen = @{}
    foreach ($line in $out) {
        # posix format: "<symbol> <type> <value> <size>"; archive member headers end with ':'
        $parts = "$line".Split(" ")
        if ($parts.Count -lt 2 -or "$line".EndsWith(":")) { continue }
        $sym = $parts[0]; $type = $parts[1]
        if ($type -notmatch "^[TDBR]$") { continue }   # code/data/bss/rodata strong definitions only
        if ($sym -match $comdatByConstruction) { continue }
        if ($seen.ContainsKey($sym)) { continue }
        $seen[$sym] = $true
        if (-not $owners.ContainsKey($sym)) { $owners[$sym] = [System.Collections.Generic.List[string]]::new() }
        $owners[$sym].Add($name)
    }
}
$dups = @($owners.GetEnumerator() | Where-Object { $_.Value.Count -gt 1 } | Sort-Object Name)
Write-Output "Checked $($libs.Count) libraries, $($owners.Count) distinct external definitions."
if ($dups.Count -gt 0) {
    foreach ($d in $dups) { Write-Output ("DUPLICATE {0}: {1}" -f $d.Name, ($d.Value -join ", ")) }
    Write-Output "RESULT: FAIL ($($dups.Count) duplicate symbols)"
    exit 1
}
Write-Output "RESULT: PASS (no duplicate external definitions)"
exit 0

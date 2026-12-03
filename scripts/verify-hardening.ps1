<#
.SYNOPSIS
  Verifies the exploit mitigations and the absence of networking imports in
  Windows executables (Section 24.1, 24.2).

.DESCRIPTION
  For every executable given, `dumpbin /headers` must report the
  mitigations the build enables (address-space layout randomization with
  high-entropy addresses, data-execution prevention, Control Flow Guard, CET
  shadow-stack compatibility) and a stack commit equal to the stack reserve,
  and `dumpbin /dependents` must list no
  networking library. Writes a report; exits 1 when a check fails, 2 on usage
  or tool errors. Must run inside an MSVC developer environment
  (scripts/msvc-env.cmd).

.EXAMPLE
  scripts\msvc-env.cmd pwsh -NoProfile -File scripts/verify-hardening.ps1 -Artifacts build/win-release/src/packer.exe
#>
param(
    [Parameter(Mandatory)][string[]]$Artifacts,
    [string]$Report = ""
)
$ErrorActionPreference = "Stop"

if (-not (Get-Command dumpbin.exe -ErrorAction SilentlyContinue)) {
    Write-Error "dumpbin.exe not found; run inside scripts\msvc-env.cmd"
    exit 2
}
$Artifacts = @($Artifacts | ForEach-Object { "$_".Split(";") } | Where-Object { $_ })
$mitigations = [ordered]@{
    "High Entropy Virtual Addresses" = "64-bit address-space layout randomization"
    "Dynamic base"                   = "address-space layout randomization"
    "NX compatible"                  = "data-execution prevention"
    "Control Flow Guard"             = "Control Flow Guard"
    "CET compatible"                 = "CET shadow stack"
}
# Libraries that open network connections or resolve names.
$network = @("ws2_32.dll", "wsock32.dll", "mswsock.dll", "winhttp.dll", "wininet.dll", "urlmon.dll", "dnsapi.dll",
    "iphlpapi.dll", "netapi32.dll", "httpapi.dll", "websocket.dll", "winhttpcom.dll", "fwpuclnt.dll")

$lines = [System.Collections.Generic.List[string]]::new()
$lines.Add("Hardening verification report (exploit mitigations, no networking imports)")
$failed = $false
foreach ($a in $Artifacts) {
    $headers = & dumpbin.exe /nologo /headers $a 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Error "dumpbin /headers failed on $a"; exit 2 }
    $deps = & dumpbin.exe /nologo /dependents $a 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Error "dumpbin /dependents failed on $a"; exit 2 }
    $lines.Add("")
    $lines.Add("Artifact: $([System.IO.Path]::GetFileName($a))")
    foreach ($m in $mitigations.Keys) {
        $present = [bool]($headers | Where-Object { "$_".Trim() -eq $m })
        $lines.Add(("  {0,-42} {1}" -f $mitigations[$m], $(if ($present) { "present" } else { "MISSING" })))
        if (-not $present) { $failed = $true }
    }
    # Stacks committed when a thread starts, so running out of memory is an
    # error and not a stack overflow (Section 24, D-0065).
    $reserve = $headers | ForEach-Object { if ("$_" -match '^\s*([0-9A-F]+) size of stack reserve') { $Matches[1] } } |
        Select-Object -First 1
    $commit = $headers | ForEach-Object { if ("$_" -match '^\s*([0-9A-F]+) size of stack commit') { $Matches[1] } } |
        Select-Object -First 1
    $whole = $reserve -and $reserve -eq $commit
    $lines.Add(("  {0,-42} {1}" -f "stack committed when a thread starts",
            $(if ($whole) { "present" } else { "MISSING (0x$commit of 0x$reserve)" })))
    if (-not $whole) { $failed = $true }
    $found =@($deps | ForEach-Object { "$_".Trim().ToLowerInvariant() } | Where-Object { $network -contains $_ })
    if ($found.Count -eq 0) {
        $lines.Add(("  {0,-42} none" -f "networking imports"))
    } else {
        $lines.Add(("  {0,-42} {1}" -f "networking imports", ($found -join ", ")))
        $failed = $true
    }
}
$lines.Add("")
$lines.Add($(if ($failed) { "RESULT: FAIL" } else { "RESULT: PASS" }))
$lines | ForEach-Object { Write-Output $_ }
if ($Report) { $lines | Set-Content -Path $Report -Encoding utf8 }
exit $(if ($failed) { 1 } else { 0 })

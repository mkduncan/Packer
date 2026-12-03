<#
.SYNOPSIS
  Authenticode signing of the release executables (Section 27; docs/release.md).
  Prepared and disabled: it signs only with -Enable and operator-supplied
  credentials, which are never stored in the repository.
.DESCRIPTION
  Credentials come from the environment:
    PACKER_SIGN_CERT_SHA1      thumbprint of a code-signing certificate in the
                               current user's or machine's store (for example
                               on a hardware token), or
    PACKER_SIGN_PFX            path to a PFX file, with
    PACKER_SIGN_PFX_PASSWORD   its password;
    PACKER_SIGN_TIMESTAMP_URL  the RFC 3161 time-stamping service to use.
  Without -Enable the script reports that signing is disabled and exits 0, so
  unsigned builds and packages are unaffected. With -Enable and incomplete
  credentials it exits 1. -DryRun prints the signtool commands (password
  hidden) without running them. Signing runs before scripts/package.cmake,
  on the executables in the build directory, so the package holds the signed
  files. Signatures carry a time stamp: compare unsigned builds when checking
  reproducibility (docs/release.md).
.EXAMPLE
  pwsh scripts/sign.ps1 -BuildDir build/win-release -Enable
#>
param(
    [string]$BuildDir = "build/win-release",
    [switch]$Enable,
    [switch]$DryRun
)
$ErrorActionPreference = "Stop"
$files = @("packer.exe", "packer-gui.exe") | ForEach-Object { Join-Path $BuildDir "src/$_" } | Where-Object { Test-Path -LiteralPath $_ }
if (-not $Enable) {
    "signing disabled (pass -Enable with operator-supplied credentials; docs/release.md); $($files.Count) executables left unsigned"
    exit 0
}

$credential = @()
$shown = @()
if ($env:PACKER_SIGN_CERT_SHA1) {
    $credential = @("/sha1", $env:PACKER_SIGN_CERT_SHA1)
    $shown = $credential
} elseif ($env:PACKER_SIGN_PFX -and $env:PACKER_SIGN_PFX_PASSWORD) {
    $credential = @("/f", $env:PACKER_SIGN_PFX, "/p", $env:PACKER_SIGN_PFX_PASSWORD)
    $shown = @("/f", $env:PACKER_SIGN_PFX, "/p", "********")
}
$problems = @()
if ($credential.Count -eq 0) { $problems += "no certificate: set PACKER_SIGN_CERT_SHA1, or PACKER_SIGN_PFX and PACKER_SIGN_PFX_PASSWORD" }
if (-not $env:PACKER_SIGN_TIMESTAMP_URL) { $problems += "no time-stamping service: set PACKER_SIGN_TIMESTAMP_URL" }
if ($files.Count -eq 0) { $problems += "no executables under $BuildDir/src" }
if ($problems.Count -gt 0) {
    $problems | ForEach-Object { "sign.ps1: $_" }
    exit 1
}

$common = @("sign", "/fd", "sha256", "/tr", $env:PACKER_SIGN_TIMESTAMP_URL, "/td", "sha256", "/d", "Packer")
foreach ($f in $files) {
    if ($DryRun) {
        "signtool $(($common + $shown + @($f)) -join ' ')"
        "signtool verify /pa /v $f"
        continue
    }
    & signtool @common @credential $f
    if ($LASTEXITCODE -ne 0) { throw "signtool sign failed for $f ($LASTEXITCODE)" }
    & signtool verify /pa /v $f
    if ($LASTEXITCODE -ne 0) { throw "signtool verify failed for $f ($LASTEXITCODE)" }
}
if (-not $DryRun) { "signed and verified: $($files -join ', ')" }

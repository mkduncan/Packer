<#
.SYNOPSIS
  Install pinned sccache v0.23.0 for Windows CI builds (SHA-256 verified).
#>
param(
    [string]$InstallDir = ".deps/tools/sccache",
    [string]$Version = "v0.23.0",
    [string]$Url = "https://github.com/mozilla/sccache/releases/download/v0.23.0/sccache-v0.23.0-x86_64-pc-windows-msvc.zip",
    [string]$ExpectedSha256 = "7c206a459043cedd80071427ab405001db4dc839fef9eb39989f24246d3d201e"
)
$ErrorActionPreference = "Stop"
$dir = [System.IO.Path]::GetFullPath($InstallDir)
$exe = Join-Path $dir "sccache.exe"

if (-not (Test-Path -LiteralPath $exe)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $zip = Join-Path $dir "sccache.zip"
    $tmp = Join-Path $dir "unpack"
    $ok = $false
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            Write-Host "Downloading sccache $Version (attempt $attempt/3)..."
            Invoke-WebRequest -Uri $Url -OutFile $zip -TimeoutSec 60 -UseBasicParsing
            $actual = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
            if ($actual -ne $ExpectedSha256.ToLowerInvariant()) {
                throw "SHA-256 mismatch: expected $ExpectedSha256, got $actual"
            }
            if (Test-Path -LiteralPath $tmp) { Remove-Item -Recurse -Force -LiteralPath $tmp }
            Expand-Archive -LiteralPath $zip -DestinationPath $tmp -Force
            $found = Get-ChildItem -LiteralPath $tmp -Recurse -Filter "sccache.exe" | Select-Object -First 1
            if (-not $found) { throw "sccache.exe not found inside archive" }
            Copy-Item -LiteralPath $found.FullName -Destination $exe -Force
            Remove-Item -Recurse -Force -LiteralPath $tmp
            Remove-Item -Force -LiteralPath $zip
            $ok = $true
            break
        } catch {
            Write-Warning "Attempt $attempt failed: $_"
            if ($attempt -lt 3) { Start-Sleep -Seconds (2 * $attempt) }
        }
    }
    if (-not $ok) { throw "Failed to install sccache $Version after 3 attempts" }
}

if ($env:GITHUB_PATH) {
    $dir | Out-File -FilePath $env:GITHUB_PATH -Encoding utf8 -Append
}
& $exe --version

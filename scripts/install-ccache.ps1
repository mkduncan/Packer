<#
.SYNOPSIS
  Install pinned ccache v4.14.4 for Windows MSVC (cl.exe) CI builds (SHA-256 verified).
#>
param(
    [string]$InstallDir = ".deps/tools/ccache",
    [string]$Version = "v4.14.4",
    [string]$Url = "https://github.com/ccache/ccache/releases/download/v4.14.4/ccache-4.14.4-windows-x86_64.zip",
    [string]$ExpectedSha256 = "e3084bd3660319dd27d561edb95e33a926b11ca1617985ea50ed8a2ec24fe80e"
)
$ErrorActionPreference = "Stop"
$dir = [System.IO.Path]::GetFullPath($InstallDir)
$exe = Join-Path $dir "ccache.exe"

if (-not (Test-Path -LiteralPath $exe)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $zip = Join-Path $dir "ccache.zip"
    $tmp = Join-Path $dir "unpack"
    $ok = $false
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            Write-Host "Downloading ccache $Version (attempt $attempt/3)..."
            Invoke-WebRequest -Uri $Url -OutFile $zip -TimeoutSec 60 -UseBasicParsing
            $actual = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
            if ($actual -ne $ExpectedSha256.ToLowerInvariant()) {
                throw "SHA-256 mismatch: expected $ExpectedSha256, got $actual"
            }
            if (Test-Path -LiteralPath $tmp) { Remove-Item -Recurse -Force -LiteralPath $tmp }
            Expand-Archive -LiteralPath $zip -DestinationPath $tmp -Force
            $found = Get-ChildItem -LiteralPath $tmp -Recurse -Filter "ccache.exe" | Select-Object -First 1
            if (-not $found) { throw "ccache.exe not found inside archive" }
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
    if (-not $ok) { throw "Failed to install ccache $Version after 3 attempts" }
}

if ($env:GITHUB_PATH) {
    $dir | Out-File -FilePath $env:GITHUB_PATH -Encoding utf8 -Append
}
& $exe --version | Select-Object -First 1

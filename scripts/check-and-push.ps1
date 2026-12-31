<#
.SYNOPSIS
  Runs cheap local checks (formatting, docs/counts, CI Python self-tests, and
  syntax-only compile + clang-tidy on changed C++ files one at a time), then
  pushes the current branch to origin. Builds nothing.

.EXAMPLE
  pwsh -NoProfile -NonInteractive -File scripts/check-and-push.ps1
#>
param(
    [switch]$NoPush,
    [string]$BaseRef = "origin/main"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $busy = @(Get-Process cl, clang-cl, dotnet, testhost, ninja, clang-tidy -ErrorAction SilentlyContinue)
    if ($busy.Count -gt 0) {
        $names = ($busy | Select-Object -ExpandProperty ProcessName -Unique) -join ", "
        throw "Another compiler/test process is running ($names); wait before running check-and-push."
    }

    Write-Host "==> scripts/check-format.ps1"
    & pwsh -NoProfile -NonInteractive -File (Join-Path $root "scripts/check-format.ps1")
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $pyChecks = @(
        @("scripts/check-docs-counts.py", "--source", ".", "--check"),
        @("scripts/check-docs-counts.py", "--self-test"),
        @("scripts/check-release-gate.py", "--self-test", "--check-readme", "README.md"),
        @("scripts/check-ci-jobs.py", "--self-test"),
        @("scripts/check-ci-tree-reuse.py", "--self-test"),
        @("scripts/thirdparty-cache.py", "--self-test"),
        @("scripts/run-clang-tidy.py", "--self-test"),
        @("scripts/check-thread-starts.py", "--self-test", "src"),
        @("scripts/count-nolint.py", "--self-test", "--max-file", "scripts/nolint-budget.txt", "src"),
        @("scripts/bench-corpus.py", "--self-test", "--external-manifest", "scripts/bench-corpora.json"),
        @("scripts/bench-baselines.py", "--self-test", "--emit-readme", "docs/reports/bench-ci.json", "--check-readme", "README.md"),
        @("scripts/smoke-package.py", "--self-test"),
        @("scripts/run-tsan-shard.py", "--self-test"),
        @("scripts/check-container-memcap.py", "--self-test"),
        @("scripts/check-prev-release-compat.py", "--self-test"),
        @("scripts/check-recovery.py", "--self-test"),
        @("scripts/trim-caches.py", "--self-test")
    )
    if (Test-Path (Join-Path $root "scripts/check-update.py")) {
        $pyChecks += ,@("scripts/check-update.py", "--self-test")
        $pyChecks += ,@("scripts/check-progress.py", "--self-test")
    }
    foreach ($c in $pyChecks) {
        Write-Host "==> python $($c -join ' ')"
        & python @c
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    # Collect changed first-party C/C++ translation units relative to BaseRef (plus working tree).
    $changed = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $diffLists = @(
        @(git diff --name-only "$BaseRef...HEAD" 2>$null),
        @(git diff --name-only 2>$null),
        @(git diff --cached --name-only 2>$null),
        @(git ls-files --others --exclude-standard 2>$null)
    )
    foreach ($list in $diffLists) {
        foreach ($f in $list) {
            if ($f -and ($f -match '^(src|tests|fuzz)/.*\.(cpp|c)$') -and (Test-Path -LiteralPath $f)) {
                [void]$changed.Add($f.Replace('\', '/'))
            }
        }
    }

    if ($changed.Count -gt 0) {
        # Import MSVC + LLVM 22.1.3 environment once into this process.
        $envDump = & cmd /c "`"$root\scripts\msvc-env.cmd`" set"
        if ($LASTEXITCODE -ne 0) { throw "scripts/msvc-env.cmd failed" }
        foreach ($line in $envDump) {
            $eq = $line.IndexOf('=')
            if ($eq -gt 0) {
                $k = $line.Substring(0, $eq)
                $v = $line.Substring($eq + 1)
                [System.Environment]::SetEnvironmentVariable($k, $v, "Process")
            }
        }

        $sorted = @($changed | Sort-Object)
        $dbPath = Join-Path $root "build/win-release/compile_commands.json"
        $needConfigure = -not (Test-Path -LiteralPath $dbPath)
        if (-not $needConfigure) {
            $missing = & python -c "import json, pathlib, sys; db={pathlib.Path(e['file']).resolve().as_posix().lower() for e in json.loads(pathlib.Path(sys.argv[1]).read_text(encoding='utf-8'))}; miss=[f for f in sys.argv[2:] if pathlib.Path(f).resolve().as_posix().lower() not in db]; print('\n'.join(miss))" $dbPath @sorted
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
            if ($missing) { $needConfigure = $true }
        }
        if ($needConfigure) {
            Write-Host "==> Configuring build/win-release (no build) for compile_commands.json"
            & cmake --preset win-release -DPACKER_LTO=OFF
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }

        $tidyCmd = Get-Command clang-tidy -ErrorAction SilentlyContinue
        if (-not $tidyCmd) { throw "clang-tidy not found after scripts/msvc-env.cmd" }

        $syntaxPy = @'
import ctypes, json, pathlib, subprocess, sys
from ctypes import wintypes

def split_cmd(cmd: str) -> list[str]:
    argc = ctypes.c_int()
    fn = ctypes.windll.shell32.CommandLineToArgvW
    fn.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
    fn.restype = ctypes.POINTER(wintypes.LPWSTR)
    ptr = fn(cmd, ctypes.byref(argc))
    if not ptr:
        return []
    try:
        return [ptr[i] for i in range(argc.value)]
    finally:
        ctypes.windll.kernel32.LocalFree(ptr)

db_path = pathlib.Path(sys.argv[1])
src_rel = sys.argv[2]
src_abs = pathlib.Path(src_rel).resolve()
entries = json.loads(db_path.read_text(encoding="utf-8"))
entry = next((e for e in entries if pathlib.Path(e["file"]).resolve().as_posix().lower() == src_abs.as_posix().lower()), None)
if entry is None:
    print(f"ERROR: {src_rel} not found in {db_path}", file=sys.stderr)
    sys.exit(2)

argv = list(entry["arguments"]) if "arguments" in entry else split_cmd(entry["command"])
out = [argv[0]]
skip = False
for tok in argv[1:]:
    if skip:
        skip = False
        continue
    if tok in ("-o", "-MF", "-MT", "-MQ", "/Fo", "/Fd"):
        skip = True
        continue
    if tok in ("-c", "/c", "-flto", "-flto=thin", "/FS") or tok.startswith(("/Fo", "/Fd", "-o", "-flto")):
        continue
    out.append(tok)
is_clang_cl = pathlib.Path(argv[0]).name.lower().startswith("clang-cl")
if is_clang_cl:
    # -Wshadow and -Wconversion (without -Wsign-conversion) match Linux/macOS GCC/Clang -Werror.
    out[1:1] = ["/Zs", "/clang:-Wshadow", "/clang:-Werror=shadow", "/clang:-Wconversion", "/clang:-Werror=conversion", "/clang:-Wno-sign-conversion"]
else:
    out[1:1] = ["-fsyntax-only", "-Wshadow", "-Werror=shadow", "-Wconversion", "-Werror=conversion", "-Wno-sign-conversion"]
r = subprocess.run(out, cwd=entry["directory"], text=True, encoding="utf-8", errors="replace")
sys.exit(r.returncode)
'@
        $tuFailures = [System.Collections.Generic.List[string]]::new()
        foreach ($f in $sorted) {
            Write-Host "==> syntax-only (-Wshadow): $f"
            $syntaxPy | & python - $dbPath $f
            if ($LASTEXITCODE -ne 0) {
                $tuFailures.Add("syntax-only: $f")
                continue
            }
            if ($f -like "src/*") {
                Write-Host "==> clang-tidy: $f"
                & $tidyCmd.Source -p (Join-Path $root "build/win-release") --quiet (Join-Path $root $f)
                if ($LASTEXITCODE -ne 0) { $tuFailures.Add("clang-tidy: $f") }
            }
        }
        if ($tuFailures.Count -gt 0) {
            Write-Error ("Check failed in: " + ($tuFailures -join ", "))
            exit 1
        }
    } else {
        Write-Host "==> No changed C/C++ translation units relative to $BaseRef"
    }

    if ($NoPush) {
        Write-Host "All checks passed (-NoPush set)."
        exit 0
    }

    $dirty = @(git status --porcelain)
    if ($dirty.Count -gt 0) {
        throw "Working tree has uncommitted changes; commit them before pushing."
    }
    $branch = (git rev-parse --abbrev-ref HEAD).Trim()
    if ($branch -eq "main") {
        throw "Refusing to push directly to main from check-and-push.ps1."
    }
    $hasUpstream = $true
    git rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>$null | Out-Null
    if ($LASTEXITCODE -ne 0) { $hasUpstream = $false }
    Write-Host "==> git push ($branch)"
    if ($hasUpstream) {
        & git push
    } else {
        & git push -u origin $branch
    }
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally {
    Pop-Location
}

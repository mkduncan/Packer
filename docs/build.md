# Building, testing, and packaging

## Toolchains (minimum versions)

| Platform | Compiler | Minimum | Status |
|---|---|---|---|
| Windows x64 (Tier 1) | clang-cl, lld-link, llvm-lib (shipped executables, `win-release`) | 18 (first with `-fcomplex-arithmetic`); verified with 22.1.3 (VS-bundled) | verified; ThinLTO (D-0070); also UBSan (`win-clangcl-ubsan`) and coverage |
| Windows x64 (Tier 1) | MSVC cl.exe and link.exe (`win-msvc-release`; AddressSanitizer, fuzzing, `/analyze`) | 19.40 (VS 2022 17.10); verified with 19.51 (VS 2026 18.11) | verified |
| Linux x86-64 (Tier 2) | GCC / Clang / musl-gcc | GCC 13 / Clang 19; Ubuntu 24.04 (GCC 14, Clang 19) & Alpine 3.21 (musl GCC 14.2.0) | verified in CI across `linux-static-core`, `linux-gui`, `linux-clang`, `linux-musl-static` (`verify-static.sh` + `verify-hardening.sh`), `linux-asan-ubsan`, `linux-tsan`, and `clang-tidy` ([VERIFICATION.md](VERIFICATION.md)); interactive Wayland/X11 desktop sessions remain manual (L-001) |
| macOS (Tier 3) | Apple Clang | Xcode 15, deployment target 14.0 | CLI/engine (`macos-release`, `-DPACKER_BUILD_GUI=OFF`) verified in gating `macos-15` ARM64 CI with `scripts/verify-static.sh`; desktop GUI out of scope (L-002) |

Required tools: CMake 3.28+, Ninja, Git. No preinstalled compression program
is needed to build. Python is used only by optional development scripts.

## One-command workflow (Windows)

```powershell
pwsh scripts/build.ps1 -Preset win-release -Tier full -Verify -Package
```

`scripts/build.ps1` enters the MSVC developer environment through
`scripts/msvc-env.cmd`, then runs configure, build, the selected test tier,
static-link verification, and packaging.

## Manual steps

```powershell
scripts\msvc-env.cmd cmake --preset win-release
scripts\msvc-env.cmd cmake --build --preset win-release
scripts\msvc-env.cmd ctest --preset win-release-fast
scripts\msvc-env.cmd ctest --preset win-release-full
scripts\msvc-env.cmd pwsh -NoProfile -File scripts/verify-static.ps1 -BuildDir build/win-release
```

## Presets

| Configure preset | Purpose |
|---|---|
| `win-release` | Static Release, C++23, permissive distribution (production): clang-cl, lld-link, llvm-lib, ThinLTO |
| `win-msvc-release` | The same configuration built by MSVC, tested alongside |
| `win-debug` | Static Debug (`/MTd`, MSVC) |
| `win-release-cxx26` | C++26 experimental language mode (MSVC) |
| `win-release-extended`, `win-release-experimental` | Extended and experimental distributions |
| `win-core` | CLI and engine only |
| `win-asan` | AddressSanitizer |
| `win-clangcl-ubsan` | UndefinedBehaviorSanitizer (clang-cl) |
| `win-fuzz` | libFuzzer targets with ASan |
| `win-coverage` | clang-cl source-based coverage (Debug, GUI included) |
| `win-analyze` | MSVC code analysis (`/analyze`) of first-party code |
| `linux-static-core`, `linux-gui` | Tier 2: static CLI/engine and desktop GUI (CI-verified on Ubuntu 24.04 GCC 14; L-001) |
| `linux-musl-static` | Tier 2: zero-glibc `-static-pie` CLI/engine preset for musl (CI-verified on Alpine 3.21 GCC 14.2.0 with `scripts/verify-static.sh` and `scripts/verify-hardening.sh`) |
| `linux-asan-ubsan` | Tier 2: Linux Clang 19 AddressSanitizer + LeakSanitizer + UndefinedBehaviorSanitizer (CI-verified) |
| `linux-tsan` | Tier 2: Linux Clang 19 ThreadSanitizer (CI-verified across engine, CLI, and GUI model) |
| `linux-fuzz` | Tier 2: Linux Clang 19 libFuzzer + AddressSanitizer (`.github/workflows/fuzz.yml`) |
| `linux-clang` | Tier 2: Linux Clang 19 full build + `verify-hardening.sh` (CI-verified) |
| `macos-release` | Tier 3: macOS ARM64 CLI/engine build (`-DPACKER_BUILD_GUI=OFF`, CI-verified on `macos-15` with `verify-static.sh`; L-002) |

Test tiers are CTest labels: `fast` (every change), `full` (before a phase is
declared complete), `extended` (fuzzing, stress, large corpora).

## Running the GUI

`build/win-release/src/packer-gui.exe [archive.pkra | paths...]` opens an
archive or adds the given files and folders to a new archive. Options:
`--software-renderer` (skip GPU renderers), `--config-dir <dir>` (settings,
profiles, and window layout; default per-user or portable, see
docs/cli.md), `--smoke-test <dir>` (headless end-to-end run used by
`fast.Gui.OffscreenSmoke`; writes `smoke-frame.bmp` there).

## Fuzzing

```powershell
pwsh -NoProfile -File scripts/fuzz.ps1 -SecondsPerTarget 300
pwsh -NoProfile -File scripts/fuzz.ps1 -DeterministicReplay
```

builds the `win-fuzz` preset (libFuzzer + AddressSanitizer), generates seed
corpora with the ordinary build's `packer_fuzz_seedgen`, runs every target for
the given time (or with `-DeterministicReplay`, replays the generated seeds and
committed regressions with `-runs=0` and zero random mutations, as used in
gating CI `.github/workflows/ci.yml`), and writes `fuzz-artifacts/report.txt`.
Open-ended randomized campaigns run weekly and on manual dispatch in
`.github/workflows/fuzz.yml` and always upload `fuzz-artifacts/` (`D-0089`). Crash inputs land in
`fuzz-artifacts/<target>/`; minimized reproducers are committed to
`fuzz/regressions/<target>/`, where the `full.Fuzz.<target>.Replay` tests
replay them on every build (D-0016). MSVC AddressSanitizer loads
`clang_rt.asan_dynamic-x86_64.dll` from the Visual Studio installation; the
script puts it on `PATH`. It is a test-time dependency only.

## Other verification builds

Each command runs inside `scripts\msvc-env.cmd` after configuring and
building the named preset.

| What | Command | Notes |
|---|---|---|
| AddressSanitizer | `ctest --preset win-asan-full` | MSVC ASan; `full.Cli.MemoryCapEndsWithADocumentedExitCode` is disabled there (ASan reserves shadow memory beyond the cap). CI runs it as two jobs, `win-asan-roundtrip` and `win-asan-without-roundtrip` |
| UndefinedBehaviorSanitizer | `ctest --preset win-clangcl-ubsan-full` | clang-cl, every check fatal (`-fno-sanitize-recover=all`) |
| Memory leaks | `ctest --preset win-debug-full` | debug CRT heap: `full.Leaks.RepeatedJobsLeaveNoAllocationBehind` |
| Code analysis | `cmake --build --preset win-analyze` | `/analyze` warnings of first-party code are listed in the build log |
| Coverage | `pwsh -NoProfile -File scripts/coverage.ps1 -Report build/coverage.txt` | runs the fast and full tiers of `win-coverage` and reports `src/` only; latest result in docs/reports/coverage.md |
| Cross-configuration | `pwsh -NoProfile -File scripts/cross-config.ps1 -BuildA build/win-release -BuildB build/win-msvc-release -Inputs tests/data,docs,src` | two builds' deterministic archives must be identical and extract each other's bit-exactly; processor paths: `full.SimdPaths.EveryProcessorPathGivesTheSameResults` |

## Packaging

```powershell
cmake -DBUILD_DIR=build/win-release -DSOURCE_DIR=. -P scripts/package.cmake
```

writes `dist/packer-<version>-windows-x64.zip` and its `.sha256` file
(`-DDIST_DIR=<dir>` chooses another folder; on Linux it defaults to
deterministic UTC `.tar.gz` as `dist/packer-<version>-linux-x64[<suffix>].tar.gz`,
and on macOS to `dist/packer-<version>-macos-arm64.tar.gz`, with optional
`-DPKG_SUFFIX=<str>` and `-DPKG_FORMAT=zip|tar.gz`, as used by
`.github/workflows/release.yml`; the name follows the processor the build is for). Each package holds the
built executables (`packer` and, when built, `packer-gui`), `LICENSE`,
`THIRD_PARTY_NOTICES.txt`, the SPDX 2.3 SBOM `sbom.spdx.json`,
`USER-MANUAL.md`, `README.md`, `CHANGELOG.md`, and `portable.txt`. Packaging the
same build twice gives the same bytes (D-0053), which
`full.Package.PortablePackageIsCompleteAndReproducible` checks.

## Offline builds

Dependencies are cached in `.deps/dl/`. Copy that directory to a machine
without network access; configure verifies each archive's SHA-256 and builds
without downloading.

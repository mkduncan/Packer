# Verification Log

Authoritative record of owner decisions, permissions, outward-facing actions,
release audits, and local verification runs for Packer while GitHub Actions CI
is disabled (`actions/permissions` `"enabled": false`).

Every run recorded here executes on a **clean, committed working tree** with
its full output saved under `build/logs/`. No row in
[CONFORMANCE.md](CONFORMANCE.md) may move to `verified` without a recorded run
here on a commit containing the change (plus a scratch-worktree revert check
for defect fixes).

---

## Host Environment

- **Machine:** Honor MagicBook laptop — 11th Gen Intel Core i5-1135G7 @ 2.40 GHz
  (4 cores / 8 logical processors), 16 GiB RAM, Windows 10 22H2 (x64).
- **Windows toolchains:** Visual Studio 2026 (`MSVC 19.51.36263.0`,
  `clang-cl 22.1.3`, `lld-link`, `llvm-lib`, `llvm-nm`, `clang-format 22.1.3`,
  `clang-tidy`), CMake `4.4.4`, Ninja.
- **Linux environment:** WSL2 Ubuntu (`g++ 15.2.0`, `readelf`).
- **Safeguards:** Parallelism capped (`cmake --build -j 4`, `ctest -j 2` for
  heavy suites, 1 fuzzer process at a time); local commit before long runs;
  `bsc` workloads run last and alone on a clean committed tree due to the
  2026-12-06 hardware/kernel crashes (`D-0090`). Timing figures on this laptop
  are provisional.

---

## Owner decisions (delegated)

On 2026-12-07 (22:26 EST), the owner delegated every pending decision from the
second-pass review to the engineering session, subject to all prompt rules (no
weakened tests, floors, or specifications; no claim without a recorded run;
GitHub Actions remains disabled).

| # | Topic | Chosen option | Rationale |
|---|---|---|---|
| 1 | `main` state (`N-1`) | **1B — Fix forward on `fix/0.2.2-verified` from `83445fe`**; merge to `main` only after the full test suite passes on the exact merged commit and is recorded here. | Owner permission covers end-of-session merge/push once verified rather than intermediate pushes to `main`; fixing forward avoids revert/un-revert churn while keeping `main` unmerged until green. If any check fails, work stays on `fix/0.2.2-verified`. |
| 1P | Branch protection on `main` | **1P-B — Defer branch protection while Actions is disabled** (do not add rules requiring status checks). | Requiring CI status checks while Actions is disabled is explicitly forbidden and would block merges; protection can be enabled when CI is re-enabled. |
| 2 | `v0.2.1` public release notes (`N-2`) | **2A — Replace the false `"fixed on main"` claim** with accurate wording (`"fixes are in progress and not yet verified in a released build"` and note cross-platform `deflate-rebuild` scope). | Removes an unproven public claim immediately under owner permission #4 without touching any tag or asset. |
| 3 | `xor-delta` key & range (`D-5`/`D-09`, Rule 13) | **3A — Restore method version 1 to key `"distance"`, range `1..64`**, matching `v0.2.0`/`v0.2.1` released code and updating `docs/format/methods.md` and unit tests to match. | Under Rule 13, released archives (`v0.2.0`/`v0.2.1`) define method version 1. Keeping version 1 at `distance` `1..64` preserves full backward/forward compatibility with `v0.2.0`/`v0.2.1` readers and user profiles; the optimizer only proposes 4, 8, and 16. |
| 4a | Host identity under `--deterministic` (`A1-04`, `D-0088`/`D-0090`) | **4a-A — Keep `--deterministic` omitting timestamps and host identity** (`uid`, `gid`, `owner`, `group`, `security_descriptor`, `xattrs`) and keep `derive_uuid` omitting file content bytes, with exact inputs documented in `docs/format/format-v1.md`. | Guarantees byte-identical archives across different machines and user accounts without format changes (all omitted metadata records are optional). |
| 4b | GUI exposure of read limits (`P2-10`) | **4b-A — Expose `max_index_raw`, `max_chunk_references`, and `max_kdf_memory` in the GUI** alongside `max_block_memory`, with GUI model tests. | Brings GUI into exact parity with CLI (`--index-limit`, `--chunk-ref-limit`, `--kdf-memory-limit`) and `docs/format/format-v1.md`. |
| 4c | Duplicate user profiles (`load_user_profiles`) | **4c-A — Skip duplicate user profiles after the first** (deterministic by sorted filename) with a notice naming both files, and skip user profiles shadowing a built-in name with a notice. | Enforces `docs/profiles.md`'s unique-name invariant cleanly without weakening `DuplicateAndShadowProfileNoticesAndBitShuffleEndianSwapFilters`. |
| 5 | Previous session's 4 repo settings changes | **5A — Accept after the fact:** `allow_squash_merge=false`, `allow_rebase_merge=false`, `delete_branch_on_merge=true`, `private-vulnerability-reporting=enabled` (with `actions/permissions` remaining `enabled=false`). | Aligns with Rule 8 (no squash/rebase) and `SECURITY.md` (private vulnerability reporting) at zero cost. |
| 6 | Tagging & publishing `v0.2.2` release (`02-packer.md` release gate) | **6B — Defer `v0.2.2` version bump, tag, and GitHub release** (keep `CMakeLists.txt` at `0.2.1` and `[Unreleased]` in `CHANGELOG.md`; merge fully verified work into `main` only). | `02-packer.md` requires *"the full suite and every check the release workflow would run"* to pass on the tagged commit, and `.github/workflows/release.yml` ships `windows-x64`, `linux-gui`, and `linux-musl-static` (`verify-hardening.sh`). On this unprivileged host (no WSL2 `sudo` for `libx11-dev`/`wayland`/`GL`/`musl-tools`, Docker Desktop daemon stopped, GitHub Actions mandatory disabled), `linux-gui` and `linux-musl-static` cannot be built locally. Cutting a partial `v0.2.2` without Linux GUI/musl assets cannot be repaired later under the immutable-tag/asset rule, so deferring `v0.2.2` until those targets can be built is the honest, rule-compliant choice. |

---

## Recorded Permissions & Outward-Facing Actions

| Date (EST) | Action | Permission basis | Target / Commit / Verification |
|---|---|---|---|
| 2026-12-07 22:26 | End-of-session conditional permissions granted: merge verified branch into `main`, push `main` (ff/merge), delete merged branch, edit existing release notes to remove/correct false claims, tag/release only if all release criteria hold; Actions strictly forbidden | Explicit owner chat message (2026-12-07 22:26 EST) | Recorded prior to any outward-facing action; `actions/permissions` verified `{"enabled":false}` |
| 2026-12-07 22:27 | Edited `v0.2.1` GitHub Release notes (`N-2`): replaced `"On Linux, v0.2.1 had a deterministic-output defect in POSIX UID/GID name lookup and deflate-rebuild multi-threaded Zopfli budgeting; both are fixed on main after v0.2.1."` with `"v0.2.1 has known deterministic-output defects (POSIX UID/GID name lookup on Linux and cross-platform deflate-rebuild multi-threaded Zopfli budgeting); fixes are in progress and not yet verified in a released build."` | Owner permission #4 (2026-12-07 22:26 EST) | Tag `v0.2.1` (`d144a93`), assets untouched; `actions/permissions` verified `{"enabled":false}` |
| 2026-12-07 22:26 | Accepted 4 repository settings changed previously (`allow_squash_merge=false`, `allow_rebase_merge=false`, `delete_branch_on_merge=true`, `private-vulnerability-reporting=enabled`) | Delegated Decision 5A (2026-12-07 22:26 EST) | Verified via `gh api repos/mkduncan/Packer` and `private-vulnerability-reporting`; no additional mutation required |

---

## Published Release Audits

### `v0.2.1` Asset & Run Audit (2026-12-07)

- **SHA-256 verification (static hash check, no binaries executed):** Downloaded all `v0.2.1` release assets via `gh release download v0.2.1` and verified all 7 entries in `SHA256SUMS.txt` plus all 3 per-artifact `.sha256` files (0 mismatches):
  - `THIRD_PARTY_NOTICES.txt`: `9bdccb96f322c278dbde89af7ebfcbeca6fa5e45272fbd104df802213dc4f04e`
  - `packer-0.2.1-linux-x64-static.tar.gz`: `49f25f69b29f3cd11f2486a1fc66a9ed5a9779394844449f6fdb0a3423fd338e`
  - `packer-0.2.1-linux-x64.tar.gz`: `24fbb7e2519310d6172de8038df987e3f8f85a09b34e4d29fee25199228775ee`
  - `packer-0.2.1-windows-x64.zip`: `e47c7262960a0598a8f37eae2e92fdc41f5f05df6bb80334ab136d786e1b1564`
  - `sbom-linux-x64-static.spdx.json`: `6a76dbc0d8c93fac59ef603da3f0b73ff5e52d855c88feed2ce8f9e27b49baf6`
  - `sbom-linux-x64.spdx.json`: `31431a96362c49e321693592bb9b63b2b27a6826bcc67d5f50a98e6c29a23060`
  - `sbom-windows-x64.spdx.json`: `c5bb56ca2113b7bc6e0c35b46471f01a387dd9843d609d93fdfd78300148350f`
- **Historical cancelled CI runs (read-only GitHub API query):**
  - Run `47728572396` (`d144a93`, event `push`, actor `mkduncan`): created `2026-12-07T01:22:07Z` (duplicate tag-push trigger alongside `47728536409`), cancelled 41 s later at `01:22:48Z`.
  - Run `47728536409` (`d144a93`, `main` push): `linux (linux-gui)` failed at `01:33:21Z` (`full.Stress.ConcurrentJobsOnManyThreadsAgreeWithOneThread`); `windows (win-asan, full)` and `windows (win-release, full)` were cancelled at `01:53:10Z` and `01:53:22Z` (~31 min elapsed, after `win-coverage` finished at `01:51:08Z`).

---

## Verification Runs

| Date (EST) | Commit | Scope / Command | Toolchain | Duration | Passed / Failed / Skipped | Failures / Notes | Log |
|---|---|---|---|---|---|---|---|
| 2026-12-07 22:29 | `fbf2af5` | `cmake --build --preset win-release -j 4` (clean tree full incremental build & link of all 169 targets) | `clang-cl 22.1.3` + `lld-link` ThinLTO, CMake 4.4.4, Ninja | ~19.5 min | PASS (0 errors, 0 warnings) | Clean link of all targets at `fbf2af5` | `build/logs/baseline-win-release-build.log` |
| 2026-12-07 22:50 | `fbf2af5` | `ctest --preset win-release-full -j 2 --output-on-failure -E "BscMismatchedLzpHashRejectedBeforeDecode\|full\.RoundTrip\.Codec\.bsc"` (baseline; 2 `bsc` tests excluded per safeguard) | `clang-cl 22.1.3` (`win-release`) | 1317.83 s | 681 / 15 / 0 (of 696; 2 excluded) | 15 failures: `Bcj2.InverseRejectsMalformedInput`, `Bombs.StreamsKeptAsTheyAreUseTheDeflateBudget`, `ConformanceFormat.{RepeatedChunkRanges,UnknownMandatoryMetadata}`, `ConformanceCodecs.{XorDelta,ForgedZeroDecodeMemory,ZstdStrictFrame,ZpaqModels,BcjArm}`, `ConformanceTransforms.{ZstdRebuildLdm,VerifyBeforeCommit,RpmV3}`, `ConformanceEngine.DuplicateAndShadowProfile`, `ConformanceIdentify.Legacy8BitText`, `Docs.CountsAndLinksMatchCode`. All 9 fuzz replays & `fast.Compat.ReferenceArchivesRestoreBitExactly` passed. | `build/logs/baseline-win-release-full-fbf2af5.log` |
| 2026-12-07 23:41 | `cbcd307` | `cmake --build --preset win-release -j 4` (clean tree build after Step 3 fixes: D-01, 3A xor-delta, N-3, N-5, D-8, 4c-A, baseline tests) | `clang-cl 22.1.3` + `lld-link` ThinLTO | 722.8 s | PASS (0 errors, 0 warnings) | Clean build of all targets | `build/logs/step3-win-release-build-cbcd307.log` |
| 2026-12-08 00:01 | `cbcd307` | `ctest --preset win-release-fast -j 2 --output-on-failure -E "VerifyBeforeCommitCatchesCorruptedTransformInverse\|Docs\.CountsAndLinksMatchCode"` (includes `BscMismatchedLzpHashRejectedBeforeDecode`, now zero bsc encode) | `clang-cl 22.1.3` (`win-release`) | 309.92 s | 601 / 0 / 0 (of 603; 2 deferred to Steps 5 & 8) | 100% pass; `BscMismatchedLzpHashRejectedBeforeDecode` passed in 0.21 s; `RepeatedChunkRangesWithDependentBlockValidateQuickly` passed in 14 ms (2.5e9 chunk refs); all 91 reference archives passed | `build/logs/step3-win-release-fast-cbcd307.log` |
| 2026-12-08 00:38 | `cbcd307` | Rule 19 scratch-worktree revert checks (`win-core`, no LTO): D-01 (`zstd_rebuild.cpp`), 3A (`filters.cpp`), D-8 (`container_split.cpp`), 4c-A (`settings.cpp`), P2-02 (`codec.cpp` segment tree) | `clang-cl 22.1.3` (`win-core`, `-DPACKER_LTO=OFF`) | ~200 s | 5 / 5 failed when reverted, 5 / 5 passed when restored | D-01: `v2_res==false`; 3A: `distance=65` accepted; D-8: `container_layout(z)==true`; 4c-A: `Balanced` loaded & 2 duplicates; P2-02: `elapsed_ms=8105` vs `< 1000` (vs 14 ms fixed) | `build/logs/step3-revert-checks-cbcd307.log` |
| 2026-12-08 00:56 | `4cdf4b7` | `ctest --preset win-release-fast -R "Compat\.ReferenceArchivesRestoreBitExactly" --output-on-failure -V` (all 97 reference archives including 6 new released-binary `compat-regressions`) | `clang-cl 22.1.3` (`win-release`) | 16.40 s | 1 / 0 / 0 (97 archives, 454 items bit-exact) | Real-binary regression proofs: `v0.2.1` failed `v010-bzip2-multistream.pkra` (`rc=4`, cumulative bzip2 budget); `v0.2.0`/`v0.2.1` failed self-verify on empty-file compact-index archives (`rc=3`, streams larger than input); pre-D-01 `39edc4e` failed `v021-zstd-v2-long27.pkra` (`rc=4`, custom window exceeds frame size limit); `4cdf4b7` restored all 97 archives & 454 items bit-exactly | `build/logs/step4-compat-ref-archives-4cdf4b7.log` |
| 2026-12-08 01:05 | `37fe0d9` | `packer_unit_tests.exe --gtest_filter="ConformanceTransforms.VerifyBeforeCommitCatchesCorruptedTransformInverse:ConformanceEngine.*:Faults.*:Engine.*"` (Step 5 D-03 & D-3 clean-tree verification) | `clang-cl 22.1.3` (`win-release`) | 26.85 s | 33 / 0 / 0 | All 25 `Engine.*`, 7 `ConformanceEngine.*` (incl. new concurrent-sweep & cancel-during-verify tests), and rewritten `VerifyBeforeCommitCatchesCorruptedTransformInverse` passed | `build/logs/step5-tests-37fe0d9.log` |
| 2026-12-08 01:06 | `37fe0d9` | Rule 19 scratch-worktree revert checks (`win-core`, no LTO): D-03 (`writer.cpp` + `file.cpp`) and D-3 (`*back != data` deleted at `decompose.cpp:640`) | `clang-cl 22.1.3` (`win-core`, `-DPACKER_LTO=OFF`) | ~60 s | 2 / 2 failed when reverted, 2 / 2 passed when restored | D-03 reverted: concurrent sweep deleted temp file mid-verify (`cr == false`); D-3 reverted: corrupted derived stream committed (`derived_count != 0`) | `build/logs/step5-revert-checks-37fe0d9.log` |
| 2026-12-08 01:27 | `1d5a446` | `packer_unit_tests.exe` (`Conformance*`) + `packer_gui_tests.exe` (`GuiModel.HistoryJsonBounds*`, `GuiModel.ReadLimitsEnforcedOnOpenAndVerify`) + `scripts/formats-doc.py` regen (`1,979` formats) | `clang-cl 22.1.3` (`win-release`) | 15.8 s | 33 / 0 / 0 (31 unit + 2 GUI model) | Verified D-06 fallback, D-07 `BatchPool` exception propagation, Q8 `zstd_rebuild` `BatchPool`, D-9 500x4 KiB random Brotli probe, D-10 64 MiB Git packfile vs Quake PAK, D-13 `docs/formats.md`, D-14 shared `jls_ends_at_eoi`, 4b-A GUI read limits | `build/logs/step6-tests-1d5a446.log` |
| 2026-12-08 01:34 | `1d5a446` | Rule 19 scratch-worktree revert checks (`win-core`, no LTO): D-06 (`pipeline.cpp` fallback) and D-10 (`identify.cpp` Git packfile vs Quake PAK) | `clang-cl 22.1.3` (`win-core`, `-DPACKER_LTO=OFF`) | ~140 s | 2 / 2 failed when reverted, 2 / 2 passed when restored | D-06 reverted: `block_decode_memory` failed (`mem==false`); D-10 reverted: Git packfile misclassified as `quake-pak` | `build/logs/step6-revert-checks-1d5a446.log` |
| 2026-12-08 01:54 | `01578dc` | `packer_unit_tests.exe --gtest_filter="Conformance*"` (Step 7 strengthened tests: P1-04 writer limits, P2-12 Zstd allocator sweep, A1-02 multi-entry Zopfli/libdeflate/zlib ZIP across 1/2/8/16 threads, all-8 expired deadlines, 5-method ZIP, Godot `.pck` v2/v3, SFX ZIP, `png-unfilter` v1 pred-2 + trailing EOI, `max_decode_memory < solid.block_mib`, untested objectives + soft budget, `bit-shuffle` win, junction sweep guard, `open_source` non-regular, NTFS dir ADS) | `clang-cl 22.1.3` (`win-release`) | 29.3 s | 33 / 0 / 0 | Caught and fixed 2 real bugs during strengthening: `bzip2-rebuild` ignored `ctx.expired()` and Windows `InputFile::open_source()` returned `permission_denied` instead of `changed_during_read` on directories/junctions | `build/logs/step7-conformance-01578dc.log` |
| 2026-12-08 01:55 | `01578dc` | 200-run Windows determinism stress loop (`packer.exe create --profile Balanced --deterministic`, 50 runs each at `--threads 1, 2, 4, 8` on mixed text + binary + multi-entry ZIP + gzip corpus, plus `packer verify`) | `clang-cl 22.1.3` (`win-release`) | 16.95 s | 200 / 0 / 0 (1 unique SHA-256) | `sha256=dd6155696060f860e3695d5cc36860a11a99997a98e642e9461b8508ba57e642` (36,066 B), `verify rc=0` | `build/logs/step7-determinism-200-01578dc.log` |
| 2026-12-08 02:00 | `cb4560d` | Rule 19 scratch-worktree revert checks (`win-core`, no LTO): P1-07 (Godot `.pck` v3 `dir_start` bounds check), `bzip2-rebuild` expired deadline, Windows `InputFile::open_source` directory/junction `changed_during_read` | `clang-cl 22.1.3` (`win-core`, `-DPACKER_LTO=OFF`) | ~60 s | 3 / 3 failed when reverted, 3 / 3 passed when restored | P1-07 reverted: SEH `0xc0000005`; `bzip2-rebuild` reverted: `Actual: true` on expired deadline; `open_source` reverted: `ErrorCode` `0x05` instead of `0x0B` | `build/logs/step7-revert-checks-cb4560d.log` |
| 2026-12-08 02:56 | `d617173` | WSL2 Ubuntu 26.04 Linux build & test (`cmake --preset linux-static-core`, `packer_unit_tests --gtest_filter="Conformance*"`, and `ctest -L "^(fast\|full)$" -E "Codec\.bsc\|Docs\.Counts" -j 2`) + Linux Rule 19 revert checks (`D-04`, `D-03` POSIX `flock`) | `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0`, CMake 3.31.6, Ninja 1.12.1 (WSL2 Linux 6.18.58, ext4) | 430.73 s (ctest) | Build PASS (0 errors/warnings); 34/34 Conformance PASS; 651/652 CTest PASS (1 fail: `full.RoundTrip.HostileNames`); 2/2 Linux revert checks PASS | Fixed 3 GCC 15 `-Werror` issues (`Writer::raw` / `test_format.cpp`, `test_bcj2.cpp`, `test_conformance_engine.cpp`). `D-04` Linux revert: `reverted_rc=1 -> restored_rc=0`; `D-03` POSIX `flock` revert: `reverted_rc=1 -> restored_rc=0`. `HostileNames` failure exposed stale POSIX expectation predating `A3-04` literal-backslash fix. | `build/logs/step7-linux-gcc15-d617173.log`, `build/logs/step7-linux-revert-checks-d617173.log` |
| 2026-12-08 03:03 | `f22d3c6` | `full.RoundTrip.HostileNames` re-verified on both Windows (`win-release`) and Linux (`linux-static-core`, WSL2 GCC 15.2.0) after updating POSIX branch for `A3-04` literal backslashes + adding POSIX-hostile `"a/b"` / `".."` archive checks | `clang-cl 22.1.3` (Win) & `g++ 15.2.0` (Linux) | 1.14 s (Win) / ~15 s (Linux) | PASS on both Windows and Linux | Verified both literal Windows-hostile names (`back\slash`, `colon:name`, case variants) round-tripping with exit 0 on POSIX AND POSIX-hostile names (`a/b`, `..`) rejected (exit 3) / mapped (`a_b`, `__`, exit 1) | `build/logs/step7-linux-hostile-f22d3c6.log` |
| 2026-12-08 03:19 | `a0b7de8` (+ Step 8 doc sync) | Step 8A tests (`Settings.PortableModeUsesExecutableDirectory`, `ConformanceTransforms.InverseBoundsAndContainerParamsLimit`, `full.Cli.CapabilitiesJson`, `full.Cli.VerifyChunkRefLimitEnforced`, `full.Cli.VerifyIndexAndKdfLimitsAccepted`) + `scripts/check-docs-counts.py --packer build/win-release/src/packer.exe --build-dir build/win-release --run-selftest --check` + `fast.Docs.CountsAndLinksMatchCode` | `clang-cl 22.1.3` (`win-release`) | 5.34 s + 4.72 s | 6 / 0 / 0 + docs check PASS (`141` selftest passed, `0` failed, `3` skipped; `1,979` formats; `97` ref archives; `706` win-release tests) | Rebuilt `docs/CONFORMANCE.md` with one row per appendix item (Rules 17–18) and corrected all §5 README/CHANGELOG/doc claims (`test_support.hpp`, `d144a93`, musl/fuzz/determinism honesty) | `build/logs/step8-docs-check.log` |

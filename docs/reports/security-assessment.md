# Security assessment

This assessment summarizes how Packer's handling
of untrusted input was examined and what was found. The threat model,
controls, and residual risks are in [docs/threat-model.md](../threat-model.md); this report gives
the evidence. Results reflect the `0.2.3` release (commit `090c3f1`, release run `48620130144` — `macos` passed on re-run after one test failure — and push CI run `48596280694`) CI
verification runs on GitHub Actions `windows-2025` (`MSVC 19.51` and `clang-cl 22.1.3`),
Ubuntu 24.04 (`GCC 14` and `Clang 19` + `clang-tidy-19`), Alpine 3.21 (`musl GCC 14.2.0`),
and `macos-15` ARM64 (Apple Clang) — including 300 s/target libFuzzer + ASan campaigns
across all nine targets on both Windows and Linux, full Windows & Linux ASan/UBSan/TSan,
Debug leak detection, coverage, static-link, and hardening checks — alongside the earlier
`0.1.0` (pre-public, 2026-12-03) MSVC `/analyze` review and `0.2.0` (2026-12-05) dependency
advisory audit.

## Attack surface

An archive from someone else is the main untrusted input: its header, index,
block descriptors, codec and transform parameters, compressed payloads, and
entry names and metadata are all attacker-controlled. Secondary inputs are
profile and settings files (JSON), saved GUI layouts, and the files being
archived (which may change while they are read). Packer opens no network
connections (verified for both executables below).

## Methods and results

| Method | What it covered | Result |
|---|---|---|
| Fuzzing (libFuzzer + AddressSanitizer, `scripts/fuzz.ps1` & `.github/workflows/fuzz.yml`) | fourteen targets: index, archive reader and extraction (including encrypted and format 1.1 compact-index archives), profile/settings/layout parser, every codec decoder with the block filters, format identification (including signature database), stream transforms (all 21 transforms including WebP/JXL rebuilders, JPEG Brunsli & `jpeg-jxl`, PNG unfiltering/re-encoding, WAV/AIFF FLAC and TAK-X, BCJ2, bounded `lz4-rebuild`, container splitting, and all 8 content-fidelity re-encoders), extraction path/policy logic (`extract`), damaged-archive recovery (`salvage`), recovery records and repair (`recovery`, `repair`), incremental archive updates (`update`), packing with the methods that an archive names (`repack`), CLI argument/option parser (`cli`), and GUI config/history/language parsers (`gui_files`); seeds from `packer_fuzz_seedgen` + dictionaries + regressions | The campaign on `v0.9.0` (`648faa7`, 2026-12-31, run `53003825917`, all 13 targets for 300 s each on both platforms, **24,887,269 total executions**, 3,061,384 on Windows and 21,825,885 on Linux): no crash, hang, timeout or new artifact. Figures per target from an earlier campaign: 300 s per target on both Windows and Linux (`e3e048f` on `main`, `0.2.3` code, 2026-12-11, GitHub Actions `fuzz.yml` run `48729704572`, **23,320,465 total executions**, exit 0, 0 crashes/hangs/timeouts/new artifacts across all 9/9 targets on both platforms; alongside `48216439132` on `3c099d8` with 26,983,774 executions and `48486425265` on `v0.2.2` `d7af329`): **Windows (`windows-2025`, `2,772,690` executions in `48729704572`):** `index` 1,820,463 / 352 MB, `archive` 337,147 / 419 MB, `profile` 119,902 / 507 MB, `codec` 11,028 / 632 MB, `identify` 199,066 / 388 MB, `transform` 2,372 / 562 MB, `extract` 93,585 / 202 MB, `cli` 21,289 / 502 MB, `gui_files` 167,838 / 499 MB; **Linux (`ubuntu-24.04` Clang 19, `20,547,775` executions in `48729704572`):** `index` 12,801,896 / 350 MB, `archive` 1,358,278 / 388 MB, `profile` 2,337,621 / 530 MB, `codec` 32,290 / 542 MB, `identify` 1,189,861 / 346 MB, `transform` 13,252 / 465 MB, `extract` 793,537 / 247 MB, `cli` 337,200 / 521 MB, `gui_files` 1,683,840 / 461 MB. Deterministic corpus replay (`-runs=0`) runs in gating CI (`.github/workflows/ci.yml`), weekly 300 s/target randomized campaigns run in `.github/workflows/fuzz.yml` (the first `schedule`-event campaign, run `49162293149` on `main` `3e4edb8`, 2026-12-13, passed 9/9 on both Windows [`3,276,503` execs] and Linux [`37,662,729` execs] = `40,939,232` total executions with `0` findings; Linux and Windows summary logs are archived at [fuzz-linux-48729704572.log](fuzz-linux-48729704572.log), [fuzz-windows-48729704572.log](fuzz-windows-48729704572.log), [fuzz-linux-49162293149.log](fuzz-linux-49162293149.log), and [fuzz-windows-49162293149.log](fuzz-windows-49162293149.log)), and findings are committed in `fuzz/regressions/` and replayed by `full.Fuzz.*` in every full run |
| AddressSanitizer (`win-asan`) | fast and full tiers under MSVC ASan | 684/684 tests passed (`090c3f1`, 2026-12-10, release run `48620130144`), 0 reports, plus 200/200 consecutive `full.Cli.BenchAblationJson` runs; `full.Cli.MemoryCapEndsWithADocumentedExitCode` and `full.Cli.MemoryCapNestedTasksDoNotHang` disabled under ASan shadow memory with their reason |
| UndefinedBehaviorSanitizer (`win-clangcl-ubsan`) | fast and full tiers, every check fatal | 685/685 passed (`090c3f1`, 2026-12-10, release run `48620130144`), 0 runtime errors, plus 200/200 consecutive `full.Cli.BenchAblationJson` runs; by-design patterns in third-party code excluded per file and check (L-030) |
| Linux ASan + LSan + UBSan (`linux-asan-ubsan`) | fast and full tiers (incl. offscreen GUI) under Clang 19 ASan + LSan + fatal UBSan | 722/722 passed (`090c3f1`, 2026-12-10, release run `48620130144`), 0 ASan/LSan/UBSan reports; first-party code has zero exclusions (L-030) |
| Linux ThreadSanitizer (`linux-tsan`) | fast and full tiers (incl. engine concurrency stress + offscreen GUI) under Clang 19 TSan (`halt_on_error=1`) | 722/722 passed (`090c3f1`, 2026-12-10, release run `48620130144`), 0 data races or deadlocks across engine and GUI |
| Leak detection (debug CRT heap) | repeated create/verify/extract/inspect/analyze jobs (`win-debug` & `win-coverage`, 731/731 passed at `090c3f1`, release run `48620130144`) | 0 blocks, 0 bytes left (a planted leak is detected) |
| Corruption sweep | every byte of a 2,113-byte archive damaged in turn (2,276 copies) | every damaged copy detected by `verify`; the sweep found that a damaged index copy went unreported (577 copies), fixed in Phase 11 |
| Fault injection | full volume, read errors, denied permissions during creation, extraction, verification; allocation failure under a memory cap | no partial output under a final name, every failure reported with the documented exit code |
| Interruption | Ctrl+C, Ctrl+Break, console close, SIGINT, SIGTERM, killed processes | jobs cancel cleanly (exit 5); leftover temporary files of killed runs are removed or reported by the next run |
| Extraction safety tests | path traversal, absolute and device names, case collisions, links and junctions in the destination, existing files, decompression/archive bombs (D-0062) | `fast.Engine.UnsafeNamesAreRejectedOrMappedNeverEscape`, `fast.Engine.NeverWritesThroughAnExistingJunction`, `fast.Bombs.*`, and the extraction policy tests (docs/threat-model.md) |
| Static analysis (`clang-tidy`, `clang-tidy-windows` & `win-analyze`) | Gating Clang-Tidy 19 (Linux) and Clang-Tidy 22.1.3 (Windows) over all 100 `.cpp` files under `src/` including `src/gui` (`WarningsAsErrors: '*'`, zero CLI overrides, three pre-existing documented disables in `.clang-tidy`); MSVC `/analyze` (`0.1.0` pre-public) | **Gating on Linux and Windows** (0 warnings/errors across 86/86 files under `src/` incl. `src/gui`, `45` `NOLINT` directives / `46` suppressed diagnostics with one-line reasons counted incl. bare `NOLINT` and gated at ceiling `44` by `scripts/count-nolint.py`, `0` silencing statements, zero CLI overrides; both temporary exemptions — `bad_array_new_length` and Windows `EnumCastOutOfRange` — were removed, while `.clang-tidy` retains its three pre-existing documented disables: `-bugprone-easily-swappable-parameters`, `-bugprone-narrowing-conversions`, and `-performance-enum-size`; proven by planted `std::strtok()` inside `#ifdef _WIN32` failing `clang-tidy-windows` `83/84` in PR #16 proof run `50385710180` [cancelled after proof; after earlier PR #12 run `50290965365`, cancelled after proof], then reverted, by planted bare `// NOLINT` raising the count from `46` to `47` in PR #20 proof run `50470254373` [cancelled after proof], and by uncancelled expected-FAIL PR #31 proof run `50649708081` for the `46` ceiling gate; see [CHANGELOG.md](../../CHANGELOG.md) and [VERIFICATION.md](../VERIFICATION.md) for CI-derived counts). At `v0.2.3` `090c3f1`, `clang-tidy-19` was non-gating over `src/` excluding `src/gui` (148 unique diagnostics; 143 on `main` `3e4edb8` run `48950187690`, of which 135 were fixed and 8 originally suppressed before 1 dead block in `src/cli/cli.cpp` was deleted). Earlier MSVC `/analyze`: 25 warnings (23 `C6262` fixed streaming buffers within 1 MiB pre-committed thread stacks and 2 `C28020` SAL range false positives), none a defect (D-0052, D-0065) |
| Coverage of the test suite (clang source-based) | `src/` (964/964 tests on `648faa7`, the release commit of `0.9.0`, 2026-12-31, `win-coverage`, CI run `53003816825`) | 88.3% of lines, 94.8% of functions, 86.7% of regions, 75.8% of branches across 57,242 lines (exact `88.29%` / `94.81%` / `86.72%` / `75.83%`; docs/reports/coverage.md) |
| Build hardening (`scripts/verify-hardening.ps1` & `scripts/verify-hardening.sh`) | Windows release executables (`090c3f1`, release run `48620130144`), Linux GUI (`linux-gui`, `linux-clang`), and Linux musl `-static-pie` (`linux-musl-static`) | Windows: ASLR with high-entropy addresses, DEP, Control Flow Guard, CET shadow stacks, and pre-committed thread stacks present; no networking imports (docs/reports/static-link.md). Linux (`linux-gui`, `linux-clang`, `linux-musl-static`): PIE (`ET_DYN`), non-executable stack (`NX`), and Full RELRO + `BIND_NOW` verified in CI |
| Dependency review | published advisories for all 29 shipped libraries (26 engine + 3 GUI; GoogleTest is a 30th test-only dependency) against the functions Packer calls | Brotli CVE-2026-111497 and decoder fixes in Zstandard, Snappy, and libbsc updated in D-0055; Kanzi updated from 2.5.3 to 2.6.0 after fuzzing found a decoder heap bug (D-0059); XZ Utils updated to 5.8.4 (D-0078); libsodium 1.0.22 minisign-verified (D-0067); libwebp 1.6.0, Highway 1.4.0, skcms, and libjxl 0.13.0 reviewed on 2026-12-05 (D-0087); no relevant advisory open (docs/dependency-vulnerabilities.md) |

## Defects found and fixed during the assessment

- `verify` did not report a damaged secondary index (corruption sweep).
- An empty Snappy block followed by stray bytes made Snappy compute offsets
  from a null pointer (UBSan, from a fuzz seed); refused in the adapter.
- libbsc's misaligned accesses (UBSan); built in libbsc's portable mode.
- The CLI ended without cleanup on Ctrl+C.
- Earlier phases: a crafted ZPAQ program could loop forever (D-0021),
  decoders that trusted declared sizes (D-0014), and fuzz-found defects
  replayed from fuzz/regressions/.

## Open findings

| Finding | Severity | Status |
|---|---|---|
| Third-party decoders run in-process | design limitation | evaluated and accepted with compensating controls (L-029) |
| Time-of-check/time-of-use between the destination probe and a write when another user can modify the destination folder | low | documented: extract into a folder other users cannot write to |

## Conclusion

Within the scope above, no defect remains open in Packer's own code, and the
controls in the threat model are each backed by tests. The serious
dependency finding (Brotli CVE-2026-111497) and the decoder fixes in
Zstandard, Snappy, and libbsc were applied by updating the libraries
(D-0055), followed by the full, sanitizer, and fuzz runs.

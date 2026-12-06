# Security assessment

This assessment summarizes how Packer's handling
of untrusted input was examined and what was found. The threat model,
controls, and residual risks are in [docs/threat-model.md](../threat-model.md); this report gives
the evidence. Results reflect the `0.2.1` (2026-12-06, commits `3f05eee` / `5f6448a`) CI
verification runs on GitHub Actions `windows-2025` (MSVC and `clang-cl 22.1.3`)
and Ubuntu 24.04 (`GCC 14`) — including 300 s/target libFuzzer + ASan campaigns
across all six targets, full ASan, UBSan, Debug leak detection, coverage,
static-link, and hardening checks — alongside the earlier `0.1.0` (pre-public,
2026-12-03) MSVC `/analyze` review and `0.2.0` (2026-12-05) dependency advisory
audit.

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
| Fuzzing (libFuzzer + AddressSanitizer, `scripts/fuzz.ps1`) | six targets: index, archive reader and extraction (including encrypted and format 1.1 compact-index archives), profile/settings/layout parser, every codec decoder with the block filters, format identification (including signature database), stream transforms (all 17 transforms including WebP/JXL rebuilders, JPEG Brunsli & `jpeg-jxl`, PNG unfiltering/re-encoding, WAV/AIFF FLAC, BCJ2, bounded `lz4-rebuild`, container splitting, and all 8 content-fidelity re-encoders); seeds from `packer_fuzz_seedgen` | 300 s per target at `0.2.1` (`3f05eee`, 2026-12-06, GitHub Actions `windows-2025` run `47702114426`): exit 0, no crash, hang, or limit violation across all six targets (`index` 3,371,046 executions / 238 MB, `archive` 422,291 / 362 MB, `profile` 155,015 / 505 MB, `codec` 18,425 / 401 MB, `identify` 494,893 / 546 MB, `transform` 18,496 / 373 MB); deterministic corpus replay (`-runs=0`) runs in gating CI (`.github/workflows/ci.yml`), weekly 300 s/target randomized campaigns run in `.github/workflows/fuzz.yml`, and earlier findings are minimized in `fuzz/regressions/` and replayed by `full.Fuzz.*` in every full run |
| AddressSanitizer (`win-asan`) | fast and full tiers under MSVC ASan | 619/619 tests passed (`0.2.1`, `5f6448a`, 2026-12-06, CI run `47713757076`), 0 reports, plus 200/200 consecutive `full.Cli.BenchAblationJson` runs (121.2 s); one test (`full.Cli.MemoryCapEndsWithADocumentedExitCode`) disabled there with its reason |
| UndefinedBehaviorSanitizer (`win-clangcl-ubsan`) | fast and full tiers, every check fatal | 620/620 passed (`0.2.1`, `5f6448a`, 2026-12-06, CI run `47713757076`), 0 runtime errors, plus 200/200 consecutive `full.Cli.BenchAblationJson` runs (28.1 s); by-design patterns in third-party code excluded per file and check (L-030) |
| Leak detection (debug CRT heap) | repeated create/verify/extract/inspect/analyze jobs (`win-debug` & `win-coverage`, 656/656 passed at `0.2.1`, `5f6448a`, CI run `47713757076`) | 0 blocks, 0 bytes left (a planted leak is detected) |
| Corruption sweep | every byte of a 2,113-byte archive damaged in turn (2,276 copies) | every damaged copy detected by `verify`; the sweep found that a damaged index copy went unreported (577 copies), fixed in Phase 11 |
| Fault injection | full volume, read errors, denied permissions during creation, extraction, verification; allocation failure under a memory cap | no partial output under a final name, every failure reported with the documented exit code |
| Interruption | Ctrl+C, Ctrl+Break, console close, SIGINT, SIGTERM, killed processes | jobs cancel cleanly (exit 5); leftover temporary files of killed runs are removed or reported by the next run |
| Extraction safety tests | path traversal, absolute and device names, case collisions, links and junctions in the destination, existing files, decompression/archive bombs (D-0062) | `fast.Engine.UnsafeNamesAreRejectedOrMappedNeverEscape`, `fast.Engine.NeverWritesThroughAnExistingJunction`, `fast.Bombs.*`, and the extraction policy tests (docs/threat-model.md) |
| Static analysis (`win-analyze`, MSVC `/analyze`, `0.1.0` pre-public) | first-party code | 25 warnings (23 `C6262` fixed streaming buffers within 1 MiB pre-committed thread stacks and 2 `C28020` SAL range false positives), none a defect (D-0052, D-0065) |
| Coverage of the test suite (clang source-based) | `src/` (656/656 tests on `0.2.1` / `5f6448a`, 2026-12-06, `win-coverage` CI run `47713757076`) | 87.13% of lines, 94.17% of functions, 85.70% of regions, 73.77% of branches across 38,022 lines (docs/reports/coverage.md) |
| Build hardening (`scripts/verify-hardening.ps1`, 2026-12-06) | both release executables (`0.2.1`, `5f6448a`) | ASLR with high-entropy addresses, DEP, Control Flow Guard, CET shadow stacks, and pre-committed thread stacks present; no networking imports (docs/reports/static-link.md) |
| Dependency review | published advisories for all 28 shipped libraries (25 engine + 3 GUI; GoogleTest is a 29th test-only dependency) against the functions Packer calls | Brotli CVE-2026-111497 and decoder fixes in Zstandard, Snappy, and libbsc updated in D-0055; Kanzi updated from 2.5.3 to 2.6.0 after fuzzing found a decoder heap bug (D-0059); XZ Utils updated to 5.8.4 (D-0078); libsodium 1.0.22 minisign-verified (D-0067); libwebp 1.6.0, Highway 1.4.0, skcms, and libjxl 0.13.0 reviewed on 2026-12-05 (D-0087); no relevant advisory open (docs/dependency-vulnerabilities.md) |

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

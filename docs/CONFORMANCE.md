# Conformance Ledger

Tracks every finding and work item from the 2026-12-07 conformance audit
(`02-packer.md` Part A §§1–10 and Appendices 1–7, baseline `3181f16`) toward
Packer `0.2.2`.

**Statuses (Rule 18):**
- `open`: not yet implemented
- `implemented`: code/doc/test change landed on the working branch, not yet verified by a recorded runtime test run
- `verified`: a run recorded in [VERIFICATION.md](VERIFICATION.md) on a commit containing the change passed a guarding test proven to fail when the fix is reverted
- `closed-doc`: format specification/documentation corrected under Rule 13, backed by released archives proving the code's behaviour
- `owner-decision`: waiting on explicit owner decision/action

---

## Part B Phase 1 — Compatibility and Data Safety

| ID | Area | Summary | Status | Commit | Guard / Verification |
|---|---|---|---|---|---|
| P1-01 | App 3 B1 (`bzip2-rebuild`) | Restore 0.1.0 archive decoding (removed v1 cumulative block budget in `bzip2_rebuild.cpp`) | implemented | `14fec0c` | Unit test (40 × 2 KiB level-9 streams) + 0.1.0 reference archive |
| P1-02 | App 3 B2–B5, App 4 B10 (Rebuilders) | Aligned forward & inverse budgets across `deflate`, `zstd`, `xz`, `lz4` (removed v1 cap), `brotli`, `lzma`; `limit_exceeded` on resource caps | implemented | `14fec0c` | Multi-stream round-trip regression tests per rebuilder |
| P1-03 | App 1 B1 (`codec.cpp:635`) | Fixed `read_count` streams minimum (`compact ? 2 : 3`) and audited all `read_count` minimums | implemented | `14fec0c` | Empty-file & 20-empty-file archive tests across all profiles |
| P1-04 | App 1 B10 (`codec.cpp`, `format.hpp`, `crypto.cpp`) | Enforced all reader limits on writer side before commit (`validate_index`, `ArchiveKeys::create`); named `max_sparse_ranges = 2^24` and `max_writer_name = 256` | implemented | `14fec0c` | Writer over-limit `limit_exceeded` tests + finish->open invariant |
| P1-05 | App 6 B1 (`file.cpp`, `writer.cpp`, `create.cpp`) | Added `OutputFile::sync_and_close()`; verified synced temp archive in `before_commit` before final rename | implemented | `14fec0c` | Fault-injected verify failure + cancel-during-verify tests |
| P1-06 | App 6 B5 (`extract.cpp`) | Added `ancestors_exist_and_safe()` probing every ancestor directory before leftover sweep and `resume`/`skip` probes | implemented | `14fec0c` | Junction (Windows) & symlink (POSIX) leftover-survival test |
| P1-07 | App 4 B3–B4 (`container_split.cpp`) | Fixed Godot `.pck` integer-wrap OOB read (`pos > in.size() - 4`), v1/v2/v3 header & flag bit 1 semantics, simplified overlap check, TAR PAX size guard, regression seeds | implemented | `14fec0c` | Malformed `GDPC` unit test + `fuzz/regressions/transform/pck_*_oob.bin` |

---

## Part A §§1–3 — Determinism, macOS, and Linux/POSIX Correctness

| ID | Area | Summary | Status | Commit | Guard / Verification |
|---|---|---|---|---|---|
| A1-01 | Part A §1a (`scan.cpp`, `CHANGELOG.md`) | Deduplicated POSIX `getpwuid_r`/`getgrgid_r` retry template `lookup_posix_id_name`; documented per-scan cache semantics; changelog update in Step 6 | implemented | `b5fe3c1` | 200-run stress loop + Linux TSan (pending CI authorization) |
| A1-02 | Part A §1b, App 3 B6, App 5 B1 (`deflate_rebuild.cpp`) | Made `first_match` Zopfli evaluation strictly sequential in index order on coordinating thread; replaced per-batch `std::async` with persistent `BatchPool` | implemented | `b5fe3c1` | Multi-entry Zopfli/libdeflate ZIP test across 1/2/8/16 threads × 50 |
| A1-03 | Part A §1c (Deterministic deadlines) | Audited all wall-clock checks in transforms & optimizer (all gated on `!deterministic`); cleared `item_deadline_seconds` in `derive_uuid` | implemented | `b5fe3c1` | Deterministic deadline audit + D-0090 |
| A1-04 | Part A §1d (Host identity & UUID) | Omitted host identity (`uid`/`gid`/`owner`/`group`/xattrs/SD) alongside timestamps in `--deterministic` (`create.cpp`); documented note | implemented | `b5fe3c1` | Deterministic metadata-omission unit test + `format-v1.md` §3 |
| A1-05 | Part A §1e (Sanitizers & cross-config CI) | Added `linux-asan-ubsan`, `linux-tsan`, `linux-fuzz` presets, `PackerToolchain.cmake` sanitizer modes, `ci.yml` sanitizer/TSan/cross-config/clang-tidy jobs, and extended `test_stress.cpp` container corpus | implemented | `39f0fb2` | `ci.yml` + extended `test_stress.cpp` (runs pending CI) |
| A2-01 | Part A §2 (`os.cpp:84-91`) | Replaced non-template `if constexpr` in `errno_text` with overloaded `format_strerror` helpers (POSIX/macOS/musl clean) | implemented | `b5fe3c1` | Overloaded `format_strerror` helpers |
| A2-02 | Part A §2 (macOS L-002 gaps) | Implemented `_NSGetExecutablePath` (`testtool.cpp`), `mach_task_basic_info` (`system_info.cpp`), `synthetic_x86_pe` (`test_support.hpp` + BCJ/BCJ2/optimizer tests), APFS/PATH_MAX tests | implemented | `b5fe3c1` | `testtool.cpp`, `system_info.cpp`, `test_bcj2.cpp`, `test_filters.cpp`, `test_optimizer.cpp`, `test_stress.cpp`, `test_analyze.cpp`, `test_engine.cpp` |
| A3-01 | Part A §3, App 6 A2–A3 (`scan.cpp`, `metadata.cpp`, `cli.cpp`) | Restored Linux xattrs via `lsetxattr` (`security.`/`trusted.` gated on `--restore-security`), wired `--no-security` to `capture_xattrs`, dynamic `ERANGE` buffers + reported errors/discrepancies | implemented | `b5fe3c1` | Linux xattr round-trip & `--no-security` tests |
| A3-02 | Part A §3 (Static Linux CLI) | Added `linux-musl-static` (`-static-pie`, Full RELRO, NX) preset, `scripts/verify-hardening.sh`, and Alpine musl CI/release jobs + docs | implemented | `39f0fb2` | `CMakePresets.json`, `scripts/verify-hardening.sh`, `ci.yml`, `release.yml` |
| A3-03 | Part A §3, App 6 B6, App 1 B9 (`metadata.cpp`, `file.cpp`) | Fixed POSIX negative fractional timestamps (`ns_to_timespec`), umask-respecting mode (`current_umask`), parent dir `fsync` + `link()` fallback (`renameat2`/lstat+rename), POSIX backslash allowance | implemented | `b5fe3c1` | POSIX unit tests for negative `mtime_ns`, umask, `a\b` name |
| A3-04 | Part A §3, App 6 E1 (`test_conformance_engine.cpp`) | Added POSIX pre-existing symlink extraction guard, negative `mtime_ns`, literal `a\b` name, and Linux `user.*` xattr round-trip tests | implemented | `f737e66` | `fast.ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` |
| A3-05 | Part A §3 (`password.cpp`) | Added async-signal-safe `sigaction` (`SIGINT`/`SIGTERM`/`SIGHUP`, no `SA_RESTART`) restoring POSIX `termios` echo state | implemented | `b5fe3c1` | Signal-safe termios restoration in `password.cpp` |

---

## Part B Phase 2 — Strict & Bounded Reader (Appendices 1 & 2)

| ID | Area | Summary | Status | Commit | Guard / Verification |
|---|---|---|---|---|---|
| P2-01 | App 1 A1 (`reader.cpp:650-671`) | Verified `ChunkDesc::digest` in `ArchiveReader::read_stream` (`verification_failed` on mismatch) | implemented | `fd5a88a` | Bad chunk digest on dictionary stream test |
| P2-02 | App 1 B2 (`codec.cpp`) | Replaced per-chunk dependency-depth loop with O((B+C+R) log C) segment-tree check | implemented | `fd5a88a` | `Format.RepeatedChunkRangesValidateInTimeOfTheirCount` extended |
| P2-03 | App 1 B3 (`codec.cpp`) | Returned `ErrorCode::unsupported` for unknown mandatory metadata record (does not retry secondary index) | implemented | `fd5a88a` | `test_format.cpp` + secondary-index non-retry test |
| P2-04 | App 1 B4, App 2 A1 (`pipeline.cpp`) | Enforced `filters* + 1 codec` pipeline shape on decode and `block_decode_memory` | implemented | `fd5a88a` | `[zstd, zstd]`, `[delta]`, `[store, delta]` rejected as `corrupt` |
| P2-05 | App 1 B5 (`codec.cpp`) | Rejected non-zero header/index-header `reserved` (`corrupt`) and invalid `format_major` (`0` corrupt, `>1` unsupported) | implemented | `fd5a88a` | Recomputed-checksum negative header tests |
| P2-06 | App 1 B6 (`codec.cpp`) | Rejected trailing bytes / extra frames after first Zstd index frame (`ZSTD_findFrameCompressedSize`) | implemented | `fd5a88a` | Appended skippable-frame index test |
| P2-07 | App 1 B7 (`codec.cpp`) | Replaced upfront `.resize(n)` with bounded-reserve (`<= 4096`) incremental parsing + immediate empty-name rejection | implemented | `fd5a88a` | 16 MiB zero-entry claim test |
| P2-08 | App 1 B8 (`codec.cpp`) | Validated `utf8` (`is_valid_utf8`) and `wtf8` (`is_valid_wtf8`) entry names in `validate_index` | implemented | `fd5a88a` | Malformed `utf8` `FF FE` name test |
| P2-09 | App 1 B11 (`writer.cpp`) | Generated random archive UUID with libsodium `randombytes_buf` | implemented | `fd5a88a` | Code inspection + archive tests |
| P2-10 | App 1 B12 (`cli.cpp`) | Exposed `--index-limit`, `--chunk-ref-limit`, `--kdf-memory-limit` on `extract`, `verify`, `list`, `inspect` | implemented | `fd5a88a` | CLI limit option tests |
| P2-11 | App 2 A2 (`pipeline.cpp`, `inspect.cpp`) | Recomputed `max(desc.decode_memory, computed_stage_mem)` in `block_decode_memory` on read (preserves 0.1.0 Brotli compat while defeating forged `decode_memory = 0`) | implemented | `fd5a88a` | Forged `decode_memory = 0` Brotli `lgwin=30` test |
| P2-12 | App 2 A3 (`zstd.cpp`) | Rejected `ZSTD_CONTENTSIZE_UNKNOWN`, skippable frames, checksum/dictID flags, window > stored `window_log`; checked `ZSTD_DCtx_setParameter`; enabled `ZSTD_d_stableOutBuffer` + `CappedAllocator` | implemented | `fd5a88a` | Hand-crafted frame rejection + allocation-cap tests |
| P2-13 | App 2 A4 (`bsc.cpp`) | Validated libbsc header LZP hash size/min_len against stored `lzp_hash` before decompressing | implemented | `fd5a88a` | Mismatched `lzp_hash=28` vs stored `0` rejection test |
| P2-14 | App 2 A5, B2–B3 (`zpaq.cpp`) | Compiled reference COMP/HCOMP/PCOMP via `libzpaq::makeConfig` + `Compiler` (~140 KiB, zero encoder allocation); exact pre-postprocessing bound; strict level (2 for L1–2, 1 for L3–5)/type 1/empty name/decimal-size comment/no-SHA1 checks | implemented | `fd5a88a` | ZPAQ strictness & allocation-bounded tests |
| P2-15 | App 2 A6 (`brotli.cpp`) | Refused Brotli dependencies ≥ `2^30` bytes on encode (`invalid_argument`) and decode (`corrupt`) | implemented | `fd5a88a` | `2^30` span refusal test |
| P2-16 | App 2 A7, B4–B6 (`pipeline.cpp`, `filters.cpp`, `kanzi.cpp`, `extract.cpp`) | Ran `check_params` in `resolve()` (mapped to `corrupt`); hex unknown-method ID; `xor-delta` key `stride` `1..256`; Kanzi 15 zero padding bits check | implemented | `fd5a88a` | Negative param, hex message, `xor-delta` stride 65..256, Kanzi bit-flip tests |
| P2-17 | App 3 B7–B9 (`xz_rebuild.cpp`, `zstd_rebuild.cpp`, `jpeg_brunsli.cpp`, `bcj2.cpp`, `deflate_rebuild.cpp`) | Resource refusals return `limit_exceeded`; capped zstd inverse custom window against frame size; fixed deflate-rebuild applied note text | implemented | `14fec0c` | Error-code & window-cap unit tests |

---

## Appendices 4–7 & Part A §§4–8 — Transforms, Optimizer, CLI, Identification, GUI, Quality & CI Hygiene

| ID | Area | Summary | Status | Commit | Guard / Verification |
|---|---|---|---|---|---|
| T4-01 | App 4 A1–A2, B5–B9, D11–D12 (`container_split.cpp`, `decompose.cpp`, `png_unfilter.cpp`, `image_filter.cpp`, `pixel_codecs.cpp`, `jpeg_jxl.cpp`, `identify.cpp`) | Added RPM v3/v4 parser; multi-rebuilder ZIP skeleton routing; ZIP64 SFX prefix & local-vs-CD check; rejected trailing JPEG-LS/WebP bytes; `png-unfilter` v1 rejects pred 2; aligned `jpeg-jxl` bounds; TGA v2 >64 KiB + Quake PAK >=16 MiB + Brotli decode probe | implemented | `7e5a519` | Per-transform unit tests |
| O5-01 | App 5 B2–B11, D1 (`optimizer.cpp`, `profile.cpp`, `create.cpp`, `cli.cpp`, `settings.cpp`) | Enforced `max_decode_memory_mib` on store fallback & profile validation; resemblance ties to most recent; stage-2 `>` 1% boundary; single-copy `block_overhead` when `!redundant_index`; CLI dictionary/delta notes & `"required"` target & `"re-encoded"` text; duplicate/shadow profile notices; wired `bit-shuffle` & `endian-swap` in `pick_filters` | implemented | `7e5a519` | Optimizer & profile unit/CLI tests |
| C6-01 | App 6 A1, A4, B2–B4, B7–B13, C1 (`extract.cpp`, `report_json.cpp`, `settings.cpp`, `cli.cpp`, `file.cpp`, `metadata.cpp`, `scan.cpp`, `os.cpp`, `create.cpp`, `bench.cpp`, `selftest.cpp`, `testtool.cpp`) | Directory ADS restore; `blocks_decoded` in extract JSON; portable mode (`portable.txt` + CLI `executable_dir()`); uniform Ctrl+C cancellation (`selftest` exit 5); source `O_NOFOLLOW`/`FILE_FLAG_OPEN_REPARSE_POINT` + identity check; `check_output` hard-link & same-size counts; profile-warning exit 1; `formats` basis text; atomic ADS-on-temp & read-only overwrite/ADS support; `0700` private temp dirs; per-command CLI option scoping; dynamic `capabilities` version; `testtool` dir ADS/POSIX sparse/Win SD compare | implemented | `7849f7a` | Engine & CLI contract tests |
| G7-01 | App 7 A1–A6, B2–B15, D1–D3 (`identify.cpp`, `signatures.cpp`, `signature_table.inc`, `create.cpp`, `policy.cpp`, `optimizer.cpp`, `registry.cpp`, `i18n.cpp`, `views.cpp`, `main.cpp`, `model.cpp`, `platform.cpp`, `settings.hpp`) | Legacy 8-bit text detection; `base_format` for OOXML/ODF content-fidelity & `type:zip` rules; `arrow`/`parquet` category fix; per-key extension hints; catalog completeness (`brotli`/hints/`unknown`); refinement confidence cap; narrow `mpeg-ts`/`compress`/binary `cpio`/printable magics/JSON `[word]\n`; deleted 5 dead signature rows; unified `codec_preference`; removed internal planning labels; `i18n` owning keys + printf format validation; cross-platform `sample_process_usage`; Linux/macOS system fonts + logging; explorer keyboard nav; display-scale events; destructive confirmations (`Extract selected`, `Clear history`, busy-quit); WCAG >= 4.5:1 themed status colours; bounded `history.json`; wired extraction settings & Settings UI controls; released encrypted create secret on finish + password-prompt retry; accepted drops while busy; removed `last_error_popup` | implemented | `54930c3` | Analysis & GUI model/ASAN tests |
| Q8-01 | Part A §§6, 8 (`test_leaks.cpp`, `testtool.cpp`, `tests/CMakeLists.txt`, `tests/unit/`, `create.cpp`, `error.hpp`, `serialize.hpp`) | Exact leak assertion after 2 warm-ups; direct handle waits in `testtool.cpp`; `RUN_SERIAL` on kill/interrupt CLI tests; consolidated `TempDir` into `tests/unit/test_support.hpp`; removed dead helpers (`ok_status`, `patch_u64`, `store_le64`); split `create_archive` by phase | implemented | `54930c3` | Unit/CLI/fuzz build & checks |
| CI-01 | Part A §§4, 7 (`.github/workflows/ci.yml`, `release.yml`, `fuzz.yml`, `dependabot.yml`) | `release.yml` calls `ci.yml` via `workflow_call`, builds `linux-musl-static` + `linux-gui` + `win-release`, emits build-provenance attestations, creates draft release & promotes after asset check (no `--clobber`); `ci.yml` concurrency, dedup tag/PR triggers, per-job timeouts, `win-cross-config`, `linux-musl-static`, `linux-asan-ubsan`, `linux-tsan`, `clang-tidy`, non-blocking `macos`, metrics JSON artifacts; `fuzz.yml` persistent minimized corpus + Linux fuzz; `.github/dependabot.yml` (remote execution disabled) | implemented | `39f0fb2` | Workflow YAML parse & `check-docs-counts.py` |

---

## Part B Phases 3–4 — Specifications, Documentation, and Test Coverage

| ID | Area | Summary | Status | Commit | Guard / Verification |
|---|---|---|---|---|---|
| D3-01 | App 1–4 Group F (`docs/format/format-v1.md`, `methods.md`, `compatibility.md`, `tests/reference-archives/README.md`) | Brought all format specs into exact agreement with released code (`int-delta`, `xor-delta`, `lzma`, `lzma-rebuild`, `wav-flac` v2, `deflate-rebuild` v2, `zstd-rebuild` v2, `lz4-rebuild`, `xz-rebuild` v2, 7 expanded transform specs, `container-split` RPM & multi-rebuilder ZIP, header/index/writer/verify-before-rename rules) | implemented | `39f0fb2` | Manual KAT hand-verification + `check-docs-counts.py` |
| D3-02 | App 5–7 Group F, Part A §5 (`docs/optimizer.md`, `profiles.md`, `cli.md`, `user-manual.md`, `integration-guide.md`, `threat-model.md`, `known-limitations.md`, `decision-log.md`, `feature-coverage-matrix.md`, `README.md`, `SECURITY.md`, `CHANGELOG.md`, `manifest.cmake`, `formats.md`) | Synced all docs, honest 1,979 format breakdown & 5 lanes, restored L-tombstones & fixed L-034->L-036, removed internal planning vocabulary (`the operator`, `progress ledger`, ~245 `Section N` refs across code & docs), recorded D-0090 (`--deterministic` host identity + `bsc` investigation), expanded `check-docs-counts.py` | implemented | `39f0fb2` | `scripts/check-docs-counts.py --check` |
| T4-E | App 1–7 Group E, Part B Phase 4 (`test_conformance_format.cpp`, `test_conformance_transforms.cpp`, `test_conformance_engine.cpp`, `test_gui_model.cpp`, `test_stress.cpp`, `reference_archives.cmake`, `tests/CMakeLists.txt`, `fuzz/fuzz_{extract,cli,gui_files}.cpp`, `fuzz/seedgen.cpp`, `fuzz/dictionaries/`, `fuzz/regressions/`) | Closed Group E test gaps across all 7 appendices (including verify-before-commit inverse failure test, strict format/codec/transform negative tests, untested optimizer objectives/budgets, verify-before-rename fault test, POSIX symlink/xattr tests, GUI i18n/WCAG/history tests, hardened reference-archive checks, CLI scoping/limit tests); added 3 new libFuzzer targets (`extract`, `cli`, `gui_files`), removed artificial 1 s `fuzz_transform` deadline, expanded container & multi-stream seeds, added 9 `.dict` dictionaries and crafted regressions | implemented | `f737e66`, `d01b814` | Built & linked cleanly across 6 Windows presets + Linux `g++ 15.2.0` compile-check; runtime test/fuzz execution awaits off-laptop / CI run |
| R10-01 | Part A §§4, 9, 10 (Owner actions & 0.2.2 release) | Applied free repo settings (`allow_squash_merge=false`, `allow_rebase_merge=false`, `delete_branch_on_merge=true`, private vulnerability reporting enabled), verified `v0.2.1` assets (`7/7` SHA-256 match), documented cancelled CI runs (`47728572396`/`47728536409`), updated `v0.2.1` notes, and merged to `main` with no remaining branches/PRs; GitHub Actions CI/CD, branch protection requiring CI checks, reference-archive generation, and `v0.2.2` tag/release remain deferred while CI/CD is disabled | owner-decision | — | Free repo settings & `v0.2.1` audit complete; CI/release awaits owner |

---

## Verification Record

Authoritative owner decisions, permissions, and clean-tree local build/test/revert-check runs are recorded in [VERIFICATION.md](VERIFICATION.md). Heavy local runs are authorized under the safeguards in `docs/VERIFICATION.md` (capped parallelism, logs preserved under `build/logs/`, `bsc` workloads run last and alone); GitHub Actions CI remains disabled.

The earlier unrecorded static/compile-only summary from commits `42828ec`/`83445fe` (which cited the replaced machine-safety ban and had timestamps predating the final `aba2249` edits) has been superseded by [VERIFICATION.md](VERIFICATION.md) and is not relied on as verification evidence.

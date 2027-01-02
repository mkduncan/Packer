# Conformance Ledger

Tracks every finding and work item from the 2026-12-07 conformance audit (Part A §§1–10 and Appendices 1–7, baseline `3181f16`), plus the first- and second-pass review defects (`D-01`–`D-10`, `D-1`–`D-14`, `N-1`–`N-7`).

Every work item has its own row (Rule 17). No row is closed on compile-only or static checks.

**Statuses (Rule 18):**
- `open`: not yet implemented or dropped acceptance test remaining open
- `implemented`: code, test, or doc landed on the branch, not yet backed by a recorded runtime test/revert-check run on the target platform
- `verified`: a run recorded in [VERIFICATION.md](VERIFICATION.md) on a clean committed tree passed a guarding test (with Rule 19 revert check recorded for defect fixes)
- `closed-doc`: format specification or documentation corrected under Rule 13, backed by released archives or known-answer vectors proving the code's behaviour
- `closed`: administrative/policy item completed or closed by owner decision (e.g. `A9-01` branch protection explicitly left off on `main`)
- `owner-decision`: awaiting owner action or deferred under delegated owner decisions recorded in [VERIFICATION.md](VERIFICATION.md)

---

## Part A — Cross-Cutting Audit Work Items

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| A1-01 | Part A §1a | Reentrant POSIX `getpwuid_r`/`getgrgid_r` (`lookup_posix_id_name`) and `strerror_r`; per-scan cache | verified | `3181f16`, `b5fe3c1`, `d617173`, `58eeaa9` | Linux GCC 15.2.0 `linux-static-core` (656/656 PASS) + Linux GCC 15.2.0 ThreadSanitizer (`41/41` PASS, `0` data races incl. `Stress.ConcurrentJobsOnManyThreadsAgreeWithOneThread`, [VERIFICATION.md](VERIFICATION.md)) |
| A1-02 | Part A §1b | Sequential Zopfli evaluation in `deflate_rebuild.cpp` + persistent `BatchPool`; 200-run stress loop | verified | `b5fe3c1`, `1d5a446`, `01578dc` | `ConformanceTransforms.DeflateRebuildZopfliDeterminismAcrossThreadCounts` (1/2/8/16 threads × 3 on multi-entry zlib+libdeflate+Zopfli ZIP > 64 KiB budget) + 200-run Windows stress loop (`dd615569...`, 1 unique SHA-256) |
| A1-03 | Part A §1c | Gate all wall-clock deadlines on `!deterministic`; clear `item_deadline_seconds` in `derive_uuid` | verified | `b5fe3c1`, `01578dc` | `ConformanceEngine.DeterministicModeOmitsTimestampsAndHostIdentityAndJsonIncludesBlocksDecoded` + `D-0090` |
| A1-04 | Part A §1d | `--deterministic` omits host identity (`uid`/`gid`/`owner`/`group`/xattrs/SD) per delegated Decision `4a-A` | verified | `b5fe3c1`, `01578dc` | `ConformanceEngine.DeterministicModeOmitsTimestampsAndHostIdentityAndJsonIncludesBlocksDecoded` + [VERIFICATION.md](VERIFICATION.md) |
| A1-05 | Part A §1e | Linux sanitizer presets (`linux-asan-ubsan`, `linux-tsan`, `linux-fuzz`) & cross-config scripts | verified | `39f0fb2`, `d695b40`, `58eeaa9` | `scripts/cross-config.ps1` passed 7/7 profiles byte-identical (Clang vs MSVC × 1 & 8 threads); `win-asan` 665/665, `win-clangcl-ubsan` 666/666, Linux GCC 15 TSan 41/41 (`0` races) ([VERIFICATION.md](VERIFICATION.md)) |
| A2-01 | Part A §2 | Overloaded `format_strerror` replacing non-template `if constexpr` in `src/filesystem/os.cpp` | verified | `b5fe3c1`, `d617173` | Compiled cleanly with `-Werror` on Ubuntu 26.04 `g++ 15.2.0` (`linux-static-core`, 0 warnings) |
| A2-02 | Part A §2 | macOS CLI/engine portability (`_NSGetExecutablePath`, `mach_task_basic_info`, `synthetic_x86_pe`, `st_mtimespec`, libc++ `std::format`, APFS `F_PUNCHHOLE`) | verified | `b5fe3c1`, `25ef6db`, `c06deb6`, `6d8b0dd`, `3c099d8` | Promoted to gating `macos` job on `macos-15` ARM64 CI; run `48216435445` passed **660/660** (247.53 s, incl. `PosixSparseFileRoundTrip`, `Interrupt`, all 166 reference archives, 141 selftests, and `verify-static.sh`; [L-002](known-limitations.md#l-002)) |
| A3-01 | Part A §3 | Linux xattr capture/restore (`lsetxattr`, `ERANGE` retry, `--no-security`, `D-04` before `chmod`) | verified | `b5fe3c1`, `1d5a446`, `d617173` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` on Ubuntu 26.04 ext4 + Linux Rule 19 `D-04` revert check (`reverted rc=1 -> restored rc=0`) |
| A3-02 | Part A §3 | `linux-musl-static` preset (`-Wl,-z,stack-size=4194304`) & `scripts/verify-hardening.sh` | verified | `39f0fb2`, `25ef6db`, `c06deb6` | Alpine 3.21 musl CI run `48216435445` (`3c099d8`, 17/17 PASS): 661/661 PASS + `verify-static.sh` + `verify-hardening.sh` (PIE `ET_DYN`, NX stack `RW`, Full RELRO + `BIND_NOW`); earlier `48195289496` & `48205031539` (failed overall on unrelated jobs) also passed musl |
| A3-03 | Part A §3 | POSIX negative fractional `mtime_ns`, thread-safe `kInitialUmask` (`D-05`), parent `fsync` + `link()` fallback | verified | `b5fe3c1`, `1d5a446`, `d617173`, `a0b7de8` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` (exact `-10s, 250ms` check) + `linux-static-core` CTest |
| A3-04 | Part A §3 | POSIX literal backslash filenames (`a\b.txt`) and pre-existing symlink extraction guard | verified | `b5fe3c1`, `d617173`, `f22d3c6` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` + `full.RoundTrip.HostileNames` on Linux GCC 15.2.0 |
| A3-05 | Part A §3 | Signal-safe POSIX `termios` restore with signal re-raise (`D-08`) in `src/cli/password.cpp` | verified | `b5fe3c1`, `1d5a446`, `d617173`, `be9a4ba` | `full.Cli.PasswordPromptRestoresTermiosAndReraisesSigint` (`tests/cli/password_pty_sigint.py`) PASS across all POSIX CI jobs (`48529419041`, `48544834043`: `linux-static-core`, `linux-musl-static`, `linux-gui`, `linux-clang`, `macos`, `linux-asan-ubsan`, `linux-tsan`) + WSL2 Rule 19 revert check (`src/cli/password.cpp`: PASS -> FAIL `exit=5` -> PASS) |
| A4-01 | Part A §4 | Release/CI workflow hardening (`workflow_call`, provenance attestations, exact asset SHA-256 verification, no `--clobber`, `linux-clang` full job, `retention-days: 14`) | verified | `39f0fb2`, `1d5a446`, `25ef6db`, `d7af329` | `.github/workflows/release.yml` run `48495430986` (`v0.2.2`, `d7af329`) passed 22/22 green; `v0.2.2` release published with 0 SHA-256 mismatches across 12 `SHA256SUMS.txt` entries and verified build-provenance attestations (`attestations=1` for all 3 release packages) ([VERIFICATION.md](VERIFICATION.md)) |
| A5-01 | Part A §5 | Remove false/overstated README, CHANGELOG, and docs claims (`test_support.hpp`, `d144a93`, `97` ref archives, `141` selftests, honest musl/fuzz/determinism statements) | verified | `1d5a446`, Step 8 | `scripts/check-docs-counts.py --packer ... --build-dir ... --run-selftest --check` |
| A6-01 | Part A §6 | Leak test exact assertion (`D-11`), `testtool.cpp` direct waits, `RUN_SERIAL`, `test_support.hpp`, dead-helper cleanup | verified | `54930c3`, `1d5a446`, `d695b40` | `full.Leaks.RepeatedJobsLeaveNoAllocationBehind` passed on `win-coverage` Debug (0 blocks / 0 bytes, 8.29 s); `Interrupt`/`Killed` passed on Windows & Linux |
| A7-01 | Part A §7 | Three new fuzz targets (`extract`, `cli`, `gui_files`), `-PersistDir` + `-merge=1` (`D-7`), bounded `fuzz_transform` deadline (`D-6`), dictionaries & regressions | verified | `f737e66`, `1d5a446`, `d695b40`, `3c099d8` | `fuzz.yml` run `48216439132` (`3c099d8`) passed 9/9 × 300 s on both Windows (`4,275,273` units) and Linux (`22,708,501` units, `0` crashes/hangs/timeouts); gating CI deterministic replay (`-runs=0`) and all 9 `full.Fuzz.*.Replay` passed in 17/17 green CI run `48216435445` |
| A8-01 | Part A §8 | Replace `std::async` in `zstd_rebuild.cpp` `first_match` with shared `BatchPool` (`Q8`) | verified | `1d5a446`, `01578dc` | `ConformanceTransforms.MultiStreamBzip2ZstdAndXzRoundTrips` & `ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline` |
| A9-01 | Part A §§9–10 | Owner decisions, `v0.2.1` release-notes fix (`N-2`), repo settings, branch protection (`1P-B` / `02-packer.md`), `v0.2.2` release gating | closed | `fbf2af5`, `d7af329` | Owner left `main` branch protection OFF (`404`); Dependabot alerts & automated security updates enabled (`2026-12-10`, [VERIFICATION.md](VERIFICATION.md)); `v0.2.1` notes corrected live; `v0.2.2` merged to `main` (`d7af329`) and released via `.github/workflows/release.yml` |

---

## Appendix 1 — Container Format and Compatibility Policy

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App1-A1 | `reader.cpp` | Verify `ChunkDesc::digest` in `ArchiveReader::read_stream` (`verification_failed` on mismatch) | verified | `fd5a88a`, `cbcd307`, `01578dc` | `ConformanceFormat.CorruptChunkDigestOnDictionaryStreamFailsVerification` |
| App1-B1 | `codec.cpp` | Fix compact-index stream minimum (`compact ? 2 : 3`) so empty-file-only archives self-verify | verified | `14fec0c`, `4cdf4b7`, `01578dc` | `ConformanceFormat.EmptyFilesCompactIndexRoundTripAcrossProfiles` + `compat-regressions/v020-empty-compact.pkra`, `v021-empty-compact-20.pkra`, `v021-empty-compact-nodedup.pkra` |
| App1-B2 | `codec.cpp` | `O((B+C+R) log C)` segment-tree dependency-depth check (`P2-02`) | verified | `fd5a88a`, `cbcd307` | `ConformanceFormat.RepeatedChunkRangesWithDependentBlockValidateQuickly` (2.5e9 refs in 14 ms vs 8105 ms reverted; Rule 19 revert check passed) |
| App1-B3 | `codec.cpp` | Unknown mandatory metadata record returns `ErrorCode::unsupported` without secondary fallback | verified | `fd5a88a`, `cbcd307`, `01578dc` | `ConformanceFormat.UnknownMandatoryMetadataReturnsUnsupportedWithoutSecondaryFallback` |
| App1-B4 | `pipeline.cpp` | Enforce `filters* + 1 codec` pipeline shape on decode and `block_decode_memory` | verified | `fd5a88a`, `01578dc` | `ConformanceFormat.InvalidPipelineShapesRejectedOnDecodeAndMemoryQuery` |
| App1-B5 | `codec.cpp` | Reject non-zero header/index reserved bytes (`corrupt`) and invalid `format_major` | verified | `fd5a88a`, `01578dc` | `ConformanceFormat.HeaderReservedAndFormatMajorValidation` |
| App1-B6 | `codec.cpp` | Reject trailing bytes / extra Zstd frames after index record | verified | `fd5a88a`, `01578dc` | `ConformanceFormat.TrailingZstdFrameInIndexRecordAndIndexHeaderReservedRejected` |
| App1-B7 | `codec.cpp` | Bounded-reserve incremental index parsing (`<= 4096`) before allocation | verified | `fd5a88a`, `01578dc` | `ConformanceFormat.HugeCountClaimAndMalformedUtf8Rejected` + `Format.HugeCountsAreRejectedBeforeAllocation` |
| App1-B8 | `codec.cpp` | Validate `utf8` / `wtf8` entry names in `validate_index` | verified | `fd5a88a`, `01578dc` | `ConformanceFormat.HugeCountClaimAndMalformedUtf8Rejected` |
| App1-B9 | `metadata.cpp` | Negative fractional POSIX timestamps + literal POSIX backslash in format/metadata | verified | `b5fe3c1`, `d617173`, `a0b7de8` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` (Linux ext4) |
| App1-B10 | `codec.cpp`, `crypto.cpp` | Writer enforces all reader limits (`entry_name`, `link_target`, `writer_name`, `sparse_ranges`, `meta_records`, `xattr_value`) before commit + finish->open invariant | verified | `14fec0c`, `01578dc` | `ConformanceFormat.WriterEnforcesReaderLimitsBeforeCommit` |
| App1-B11 | `writer.cpp` | Generate non-deterministic archive UUID via libsodium `randombytes_buf` (`sodium_init()` checked at `writer.cpp:48-49`) | verified | `fd5a88a`, `cbcd307` | `Archive.*` & `ConformanceFormat.*` |
| App1-B12 | `cli.cpp`, `views.cpp` | Expose `max_index_raw`, `max_chunk_references`, `max_kdf_memory` on CLI (`--index-limit`, `--chunk-ref-limit`, `--kdf-memory-limit`) and GUI (Decision `4b-A`) | verified | `fd5a88a`, `1d5a446`, `a0b7de8` | `full.Cli.VerifyChunkRefLimitEnforced`, `full.Cli.VerifyIndexAndKdfLimitsAccepted`, `GuiModel.ReadLimitsEnforcedOnOpenAndVerify` |
| App1-E | `test_conformance_format.cpp`, `reference-archives` | Format negative tests + permanent reference archives (`201` archives total, covering all `53/53` compiled methods + multi-segment encryption) | verified | `4cdf4b7`, `01578dc`, `6d8b0dd` | `fast.Compat.ReferenceArchivesRestoreBitExactly` (201 archives, 836 items bit-exact) + `ConformanceFormat.*` (10/10) |
| App1-F | `docs/format/format-v1.md`, `compatibility.md` | Bring container/index/compatibility docs into exact agreement with code and reference archives | closed-doc | `39f0fb2`, `4cdf4b7`, `cbcd307`, `3c099d8` | Backed by 201 permanent reference archives (`format-1.0`, `format-1.1`, `compat-regressions`, `format-1.1b`, `format-1.1c`, `format-1.1d`, `format-1.2`) |

---

## Appendix 2 — Sixteen Codecs and Sixteen Block Filters

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App2-A1 | `pipeline.cpp` | Enforce pipeline shape (`filters* + 1 codec`) and fallback on uncompiled method in `block_decode_memory` (`D-06`) | verified | `fd5a88a`, `1d5a446` | `ConformanceFormat.InvalidPipelineShapesRejectedOnDecodeAndMemoryQuery` + Rule 19 `D-06` revert check passed |
| App2-A2 | `pipeline.cpp`, `inspect.cpp` | Recompute `max(desc.decode_memory, stage_mem)` on read to defeat forged `decode_memory = 0` | verified | `fd5a88a`, `cbcd307`, `01578dc` | `ConformanceCodecs.ForgedZeroDecodeMemoryBrotliLgwin30IsRecomputedAndRefused` |
| App2-A3 | `zstd.cpp` | Reject unknown content size, skippable frames, checksum/dictID, oversized window; enforce `ZSTD_d_stableOutBuffer` + `CappedAllocator` | verified | `fd5a88a`, `cbcd307`, `01578dc` | `ConformanceCodecs.ZstdStrictFrameRejections` + `ConformanceCodecs.ZstdCappedAllocatorSweepAcrossLevelsWindowsAndDicts` |
| App2-A4 | `bsc.cpp` | Validate libbsc header LZP hash/min_len before decode (`N-3` synthetic header, zero `bsc` encode in fast tier) | verified | `fd5a88a`, `cbcd307` | `ConformanceCodecs.BscMismatchedLzpHashRejectedBeforeDecode` (0 ms, fast tier) |
| App2-A5 | `zpaq.cpp` | Compile reference ZPAQ models via `makeConfig` + `Compiler` (~140 KiB, zero encoder alloc); strict level/type/SHA1/bounds | verified | `fd5a88a`, `cbcd307`, `01578dc` | `ConformanceCodecs.ZpaqModelsAndStrictChecks` |
| App2-A6 | `brotli.cpp` | Refuse Brotli dependencies >= `2^30` bytes on encode (`invalid_argument`) and decode (`corrupt`) | verified | `fd5a88a`, `01578dc` | `ConformanceCodecs.BrotliOversizedDependencySpanAndCheckParamsAndUnknownHexId` |
| App2-A7 | `pipeline.cpp` | Run `check_params` in `resolve()` (mapped to `corrupt`) and include hex ID in unknown-method error | verified | `fd5a88a`, `01578dc` | `ConformanceCodecs.BrotliOversizedDependencySpanAndCheckParamsAndUnknownHexId` |
| App2-B1 | `deflate64.cpp` | Unreachable decoder state throws `std::logic_error` caught as `ErrorCode::internal` (`N-5`) | verified | `cbcd307` | `Deflate64.*` & `ConformanceCodecs.*` |
| App2-B2 | `zpaq.cpp` | Exact pre-postprocessing bound and strict ZPAQ header checks | verified | `fd5a88a`, `cbcd307` | `ConformanceCodecs.ZpaqModelsAndStrictChecks` |
| App2-B3 | `zpaq.cpp` | ZPAQ models 1–5 round-trip & unknown-program refusal | verified | `fd5a88a`, `cbcd307` | `ConformanceCodecs.ZpaqModelsAndStrictChecks` + `Zpaq.*` |
| App2-B4 | `filters.cpp` | Restore `xor-delta` v1 parameter `distance` (`1..64`) matching released 0.2.0/0.2.1 (Decision `3A`, `D-5`/`D-09`) | verified | `cbcd307`, `4cdf4b7` | `ConformanceCodecs.XorDeltaUsesDistanceParameterAcrossRange1To64` + `compat-regressions/v021-xor-delta-dist8.pkra` + Rule 19 revert check passed |
| App2-B5 | `kanzi.cpp` | Reject non-zero trailing Kanzi padding bits and unconsumed bytes | verified | `fd5a88a`, `01578dc` | `ConformanceCodecs.KanziPaddingBitFlipRejected` |
| App2-B6 | `filters.cpp` | BCJ ARM/ARMThumb parity with `liblzma`, empty LZ4, and `bit-shuffle` round-trips | verified | `fd5a88a`, `cbcd307` | `ConformanceCodecs.BcjArmAndArmThumbMatchLiblzmaAndEmptyLz4AndBitShuffle` |
| App2-E | `test_conformance_format.cpp` | Codec/filter negative & allocator-sweep tests (`9/9` `ConformanceCodecs.*`) | verified | `cbcd307`, `01578dc` | `ConformanceCodecs.*` (9/9 PASS on Windows and Linux) |
| App2-F | `docs/format/methods.md` | Bring codec/filter parameter & bitstream specs (`int-delta`, `xor-delta`, `lzma`, etc.) into exact agreement with code | closed-doc | `39f0fb2`, `cbcd307` | Backed by KAT vectors (`packer selftest` 141/141) and `v021-xor-delta-dist8.pkra` |

---

## Appendix 3 — Stream Transforms Slice 1 (Rebuilders, JPEG Brunsli, BCJ2)

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App3-B1 | `bzip2_rebuild.cpp` | Restore 0.1.0 multi-stream `bzip2-rebuild` v1 decoding (removed v1 cumulative block budget) | verified | `14fec0c`, `4cdf4b7`, `01578dc` | `compat-regressions/v010-bzip2-multistream.pkra` (proved `v0.2.1` fails `rc=4` while post-0.2.1 restores bit-exactly) + `ConformanceTransforms.MultiStreamBzip2ZstdAndXzRoundTrips` |
| App3-B2 | `deflate_rebuild.cpp` | Align forward/inverse Zopfli 64 KiB total budget | verified | `14fec0c`, `01578dc` | `ConformanceTransforms.DeflateRebuildZopfliDeterminismAcrossThreadCounts` |
| App3-B3 | `zstd_rebuild.cpp` | `D-01`: restore v1/v2 inverse compatibility (`min(wlog, 27)` cost, no per-frame cap); enforce bounded custom window under v3 | verified | `cbcd307`, `4cdf4b7`, `01578dc` | `ConformanceTransforms.ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline` + `compat-regressions/v021-zstd-v2-long27.pkra` + Rule 19 `D-01` revert check passed |
| App3-B4 | `xz_rebuild.cpp` | Align forward/inverse multi-stream `xz-rebuild` budgets | verified | `14fec0c`, `01578dc` | `ConformanceTransforms.MultiStreamBzip2ZstdAndXzRoundTrips` |
| App3-B5 | `lz4_rebuild.cpp` | Align forward/inverse `lz4-rebuild` multi-stream budgets | verified | `14fec0c`, `01578dc` | `ConformanceTransforms.MultiStreamBzip2ZstdAndXzRoundTrips` |
| App3-B6 | `deflate_rebuild.cpp` | Deterministic Zopfli trial ordering across thread counts | verified | `b5fe3c1`, `01578dc` | `ConformanceTransforms.DeflateRebuildZopfliDeterminismAcrossThreadCounts` |
| App3-B7 | `jpeg_brunsli.cpp` | Resource refusals return `ErrorCode::limit_exceeded` | verified | `14fec0c`, `cbcd307` | `JpegBrunsli.GeometryBeyondTheBudgetIsRefusedBeforeDecoding` |
| App3-B8 | `bcj2.cpp` | `bcj2-x86` inverse >256 MiB declared size returns `ErrorCode::limit_exceeded` | verified | `14fec0c`, `cbcd307`, `7a77d4f` | `Bcj2.InverseRejectsMalformedInput` + `ConformanceTransforms.ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline` |
| App3-B9 | `deflate_rebuild.cpp`, `bzip2_rebuild.cpp` | Fix `deflate-rebuild` applied note text; fix `bzip2-rebuild` honoring `ctx.expired()` | verified | `14fec0c`, `01578dc`, `cb4560d` | `ConformanceTransforms.ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline` + Rule 19 `bzip2-rebuild` deadline revert check passed |
| App3-E | `test_conformance_transforms.cpp` | Multi-stream, version-gating, deadline, and limit tests | verified | `cbcd307`, `01578dc` | `ConformanceTransforms.*` + `StreamRebuilders.*` |
| App3-F | `docs/format/methods.md` | Document `deflate-rebuild` v2, `zstd-rebuild` v1/v2/v3, `bzip2-rebuild`, `lz4-rebuild`, `xz-rebuild` v2 | closed-doc | `39f0fb2`, `cbcd307` | Backed by KAT vectors (`zstd-rebuild` v3 added in `selftest_transform_vectors.inc`) + `v010-bzip2-multistream.pkra` + `v021-zstd-v2-long27.pkra` |

---

## Appendix 4 — Stream Transforms Slice 2 (Containers, Media, Verify-Before-Commit)

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App4-A1 | `container_split.cpp` | RPM v3/v4 parser (lead + signature + header + payload) | verified | `7e5a519`, `01578dc` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` (synthetic v3/v4 gzip RPM; real xz/zstd RPM archive test remains open) |
| App4-A2 | `container_split.cpp`, `decompose.cpp` | Multi-rebuilder 5-method ZIP (`8`, `12`, `14`, `93`, `95`) `skeleton_transforms` routing | verified | `7e5a519`, `01578dc` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` (5-method ZIP asserts all 5 rebuilders) |
| App4-B3 | `container_split.cpp` | Godot `.pck` v3 OOB `dir_start` & v2 `file_base` integer-wrap guards (`P1-07`) | verified | `14fec0c`, `cb4560d` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` + `fuzz/regressions/transform/pck_*_oob.bin` + Rule 19 revert check (`SEH 0xc0000005` when reverted) |
| App4-B4 | `container_split.cpp` | Godot `.pck` v1/v2/v3 `PACK_REL_FILEBASE` & `PACK_DIR_ENCRYPTED` flag semantics | verified | `14fec0c`, `01578dc` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` |
| App4-B5 | `container_split.cpp` | SFX-prefixed ZIP/ZIP64 splitting | verified | `7e5a519`, `01578dc` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` |
| App4-B6 | `container_split.cpp` | Local-vs-central-directory mismatch rejected cleanly (`D-8`) | verified | `7e5a519`, `cbcd307` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` + Rule 19 `D-8` revert check passed |
| App4-B7 | `pixel_codecs.cpp`, `png_unfilter.cpp`, `image_filter.cpp` | Reject trailing bytes after JPEG-LS EOI via shared `jls_ends_at_eoi` (`D-14`) & RIFF size checks | verified | `7e5a519`, `1d5a446`, `01578dc` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` |
| App4-B8 | `png_unfilter.cpp` | `png-unfilter` v1 rejects predictor 2 (JPEG-LS) unconditionally | verified | `7e5a519`, `01578dc` | `ConformanceTransforms.RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` (`ASSERT_EQ(params.back(), 2u)` unconditional) |
| App4-B9 | `jpeg_jxl.cpp` | Align `jpeg-jxl` forward/inverse bounds | verified | `7e5a519`, `a0b7de8` | `ConformanceTransforms.InverseBoundsAndContainerParamsLimit` |
| App4-B10 | `brotli_rebuild.cpp`, `lzma_rebuild.cpp` | Forward/inverse cumulative work budget parity across `brotli-rebuild` and `lzma-rebuild` | verified | `14fec0c`, `dc6ce11` | `ConformanceTransforms.BrotliAndLzmaForwardCumulativeBudgetParity` (17/17 green CI run `48216435445` on `3c099d8` across Windows, Linux GCC/Clang/musl, ASan+UBSan, TSan, macOS) |
| App4-D11 | `identify.cpp` | TGA v2 >64 KiB, Quake PAK (`D-10` excludes Git packfiles), tightened Brotli decode probe (`D-9`) | verified | `7e5a519`, `1d5a446` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` (500×4 KiB random-byte Brotli check + 64 MiB Git packfile check + Rule 19 `D-10` revert check passed) |
| App4-D12 | `docs/format/methods.md` | Document 256 MiB ceiling on large uncompressed container parts | closed-doc | `39f0fb2` | `docs/format/methods.md` |
| App4-E13 | `test_conformance_transforms.cpp` | Verify-before-commit inverse comparison failure test (`D-3`) | verified | `37fe0d9` | `ConformanceTransforms.VerifyBeforeCommitCatchesCorruptedTransformInverse` + Rule 19 `D-3` revert check (`decompose.cpp:640` deleted -> test failed!) |
| App4-E14 | `tests/unit/` | Comprehensive malformed-container fuzz/unit matrix across all 10 container formats | verified | `be9a4ba` | `ConformanceTransforms.MalformedContainerMatrixAllTenFormats` (`ContainerSplit.*`, `ConformanceTransforms.*`, `full.Fuzz.transform.Replay`) PASS across all 17 CI jobs (`48529419041`, `48544834043`) |
| App4-E15 | `fuzz/seedgen.cpp` | Expanded container and multi-stream fuzz seeds | verified | `f737e66`, `d617173` | `full.Fuzz.GenerateSeeds` + `full.Fuzz.transform.Replay` passed on Windows & Linux |
| App4-E16 | `test_conformance_transforms.cpp` | `image-filter` negative inverse tests | verified | `a0b7de8` | `ConformanceTransforms.InverseBoundsAndContainerParamsLimit` |
| App4-E17 | `test_conformance_transforms.cpp` | `webp-rebuild` and `jxl-rebuild` negative inverse tests | verified | `a0b7de8` | `ConformanceTransforms.InverseBoundsAndContainerParamsLimit` |
| App4-E18 | `test_conformance_transforms.cpp` | `brotli-rebuild` negative inverse & multi-stream tests | verified | `01578dc`, `a0b7de8` | `ConformanceTransforms.MultiStreamBzip2ZstdAndXzRoundTrips` + `InverseBoundsAndContainerParamsLimit` |
| App4-E19 | `test_conformance_transforms.cpp` | `jpeg-jxl` negative inverse tests | verified | `a0b7de8` | `ConformanceTransforms.InverseBoundsAndContainerParamsLimit` |
| App4-E20 | `test_conformance_transforms.cpp` | `wav-flac` negative inverse tests | verified | `a0b7de8` | `ConformanceTransforms.InverseBoundsAndContainerParamsLimit` |
| App4-E21 | `test_conformance_transforms.cpp` | `container-split` 64 KiB parameter-table cap test | verified | `a0b7de8` | `ConformanceTransforms.InverseBoundsAndContainerParamsLimit` (40,000 pieces capped at <= 65,536 B params and reconstructed bit-exactly) |
| App4-E22 | `test_conformance_transforms.cpp` | Expired deadline cleanly declined by all 8 stream rebuilders (`deflate`, `bzip2`, `zstd`, `lz4`, `xz`, `brotli`, `snappy`, `lzma`) | verified | `01578dc`, `cb4560d` | `ConformanceTransforms.ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline` + Rule 19 `bzip2-rebuild` revert check passed |
| App4-F23 | `docs/format/methods.md` | `lzma-rebuild` bitstream specification | closed-doc | `39f0fb2` | Matches `src/transforms/lzma_rebuild.cpp` & KAT vectors |
| App4-F24 | `docs/format/methods.md` | `wav-flac` v2 bitstream specification | closed-doc | `39f0fb2` | Matches `src/transforms/wav_flac.cpp` & KAT vectors |
| App4-F25 | `docs/format/methods.md` | Expanded specs for `brotli-rebuild`, `snappy-rebuild`, `image-filter`, `jpeg-jxl`, `webp-rebuild`, `jxl-rebuild` | closed-doc | `39f0fb2` | Checked against source code & `check-docs-counts.py` method-doc parity |
| App4-F26 | `docs/format/methods.md` | `container-split` limits specification | closed-doc | `39f0fb2` | Matches `src/transforms/container_split.cpp` |
| App4-F27 | `docs/format/methods.md` | Transform deadline behaviour documented | closed-doc | `39f0fb2` | Matches `D-0090` & `TransformContext::expired()` |

---

## Appendix 5 — Optimizer and Profiles

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App5-B1 | `deflate_rebuild.cpp` | Deterministic Zopfli per-record budget across thread counts | verified | `b5fe3c1`, `01578dc` | `ConformanceTransforms.DeflateRebuildZopfliDeterminismAcrossThreadCounts` |
| App5-B2 | `profile.cpp`, `optimizer.cpp` | Enforce `max_decode_memory_mib` on profile validation (`< solid.block_mib`) & store fallback (`limit_exceeded`) | verified | `7e5a519`, `01578dc` | `ConformanceEngine.MaxDecodeMemoryBelowSolidBlockAndStoreFallbackValidated` (isolated `32 MiB` block vs `16 MiB` limit) |
| App5-B3 | `optimizer.cpp` | Delta decision note text | verified | `7e5a519`, `dc6ce11` | `ConformanceEngine.OptimizerDeltaNotesRedundantOverheadIncompressibleAndPrivateDir` (17/17 green CI run `48216435445` on `3c099d8`) |
| App5-B4 | `create.cpp` | Resemblance tie-breaking picks most recent base deterministically | verified | `7e5a519`, `be9a4ba` | `ConformanceEngine.ResemblanceTieBreakingPicksMostRecentBase`, `Similarity.*`, and 200-run determinism test PASS (`48529419041`, `48544834043`) |
| App5-B5 | `optimizer.cpp` | Stage-2 strict `>` 1% savings boundary and incompressible fallback | verified | `7e5a519`, `dc6ce11` | `ConformanceEngine.OptimizerDeltaNotesRedundantOverheadIncompressibleAndPrivateDir` (17/17 green CI run `48216435445` on `3c099d8`) |
| App5-B6 | `optimizer.cpp` | Single-copy `block_overhead` when `!redundant_index` | verified | `7e5a519`, `dc6ce11` | `ConformanceEngine.OptimizerDeltaNotesRedundantOverheadIncompressibleAndPrivateDir` (17/17 green CI run `48216435445` on `3c099d8`) |
| App5-B7 | `cli.cpp` | Text output reports dictionary/delta notes | verified | `7e5a519`, `be9a4ba` | `full.Cli.CreateTextReportsDictionaryAndDeltaNotes` and `Cli.*` PASS (`48529419041`, `48544834043`) |
| App5-B8 | `cli.cpp` | Text output reports `"required"` target size wording (exit 5 missed, exit 0 met) | verified | `7e5a519`, `dc6ce11` | `full.Cli.ProfilesManageCycle` (17/17 green CI run `48216435445` on `3c099d8`) |
| App5-B9 | `create.cpp` | Delta eligibility checks | verified | `7e5a519`, `be9a4ba` | `ConformanceEngine.DeltaEligibilityBoundsAndLaneChecks` and `Similarity.*` PASS (`48529419041`, `48544834043`) |
| App5-B10 | `analyze.cpp` | Analyze tail handling | verified | `7e5a519`, `be9a4ba` | `ConformanceEngine.AnalyzeTailHashingAndPartialTailBlockExtrapolation` and `Analyze.*` PASS (`48529419041`, `48544834043`) |
| App5-B11 | `settings.cpp` | Duplicate and shadowed user profiles skipped deterministically with notices (Decision `4c-A`) | verified | `7e5a519`, `cbcd307` | `ConformanceEngine.DuplicateAndShadowProfileNoticesAndBitShuffleEndianSwapFilters` + Rule 19 `4c-A` revert check passed |
| App5-D1 | `optimizer.cpp` | Wire `bit-shuffle` and `endian-swap` in `pick_filters` | verified | `7e5a519`, `01578dc` | `ConformanceEngine.DuplicateAndShadowProfileNoticesAndBitShuffleEndianSwapFilters` (asserts `bit-shuffle` genuinely wins over raw zstd!) |
| App5-E1 | `tests/unit/` | Dedicated per-profile bounded worst-case overhead expansion beyond existing `Optimizer.BoundedWorstCaseOverhead` | verified | `be9a4ba` | `ConformanceEngine.BoundedWorstCaseOverheadAllSevenBuiltInProfiles` and `fast.Optimizer.BoundedWorstCaseOverhead` PASS (`48529419041`, `48544834043`) |
| App5-E2 | `test_conformance_engine.cpp` | Untested optimizer objectives (`fast_extraction`, `minimize_memory`, `constrained_size`) | verified | `01578dc` | `ConformanceEngine.UntestedObjectivesSoftTimeBudgetAndConcurrentDeterminism` |
| App5-E3 | `test_conformance_engine.cpp` | Soft time budget stops low-priority trials | verified | `01578dc` | `ConformanceEngine.UntestedObjectivesSoftTimeBudgetAndConcurrentDeterminism` |
| App5-E4–E10 | `tests/unit/` | Additional optimizer stage micro-tests (E4–E10) | verified | `be9a4ba` | `ConformanceEngine.OptimizerStageMicroTestsE4ThroughE10` PASS across all 17 CI jobs (`48529419041`, `48544834043`) |
| App5-E11 | `test_conformance_engine.cpp` | Optimizer `concurrency` determinism (`concurrency=1` vs `concurrency=4`) | verified | `01578dc` | `ConformanceEngine.UntestedObjectivesSoftTimeBudgetAndConcurrentDeterminism` |
| App5-E12–E13 | `tests/unit/` | Additional optimizer/profile micro-tests (E12–E13) | verified | `be9a4ba` | `ConformanceEngine.ProfileMigrationValidationAndRulesMicroTestsE12E13` PASS across all 17 CI jobs (`48529419041`, `48544834043`) |
| App5-F1–F14 | `docs/optimizer.md`, `docs/profiles.md` | Synchronize optimizer & profile specifications with code | closed-doc | `39f0fb2` | Checked by `scripts/check-docs-counts.py` |

---

## Appendix 6 — Command Line, File-System Metadata, Threat Model, and Matrix

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App6-A1 | `extract.cpp`, `testtool.cpp` | NTFS directory alternate data stream capture & restoration | verified | `7849f7a`, `01578dc` | `ConformanceEngine.LeftoverSweepDoesNotCrossRedirectAndOpenSourceRejectsNonRegularAndDirAdsRoundTrip` |
| App6-A2 | `metadata.cpp`, `scan.cpp` | Linux xattr capture & restoration (including `D-04` read-only `0444` files) | verified | `b5fe3c1`, `1d5a446`, `d617173` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` + Linux Rule 19 `D-04` revert check passed |
| App6-A3 | `cli.cpp` | CLI `--no-security` wired to `capture_xattrs` | verified | `7849f7a`, `d617173` | `linux-static-core` CTest + `cli.cpp` wiring |
| App6-A4 | `report_json.cpp` | `blocks_decoded` emitted in extract JSON report | verified | `7849f7a`, `01578dc` | `ConformanceEngine.DeterministicModeOmitsTimestampsAndHostIdentityAndJsonIncludesBlocksDecoded` |
| App6-A5 | `docs/cli.md` | Document special files as never created on extraction | closed-doc | `39f0fb2` | `docs/cli.md:226` |
| App6-B1 | `file.cpp`, `writer.cpp`, `create.cpp` | Verify-before-rename while holding Windows exclusive handle / POSIX `flock` (`D-03`) | verified | `14fec0c`, `37fe0d9`, `d617173` | `ConformanceEngine.VerifyBeforeRenameFailure*`, `TempFileRemainsLockedAgainstConcurrentSweepAndWriteDuringVerify`, `CancelDuringPostWriteVerify*` + Windows & Linux Rule 19 `D-03` revert checks passed |
| App6-B2 | `settings.cpp`, `cli.cpp` | Portable mode uses shipped `portable.txt` (with `packer.portable` fallback) | verified | `7849f7a`, `a0b7de8` | `Settings.PortableModeUsesExecutableDirectory` (`portable.txt` + fallback) |
| App6-B3 | `cli.cpp`, `selftest.cpp` | Uniform Ctrl+C cancellation (`selftest` exit 5, scoped handler) | verified | `7849f7a`, `be9a4ba` | `full.Cli.InterruptSelftestExits5AndLeavesNoTempFiles` and `full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles` PASS across all platforms (`48529419041`, `48544834043`) |
| App6-B4 | `file.cpp`, `create.cpp` | Source `O_NOFOLLOW`/`FILE_FLAG_OPEN_REPARSE_POINT` + directory/junction/FIFO `changed_during_read` + `same_identity` check | verified | `7849f7a`, `01578dc`, `cb4560d`, `a0b7de8` | `ConformanceEngine.LeftoverSweepDoesNotCrossRedirectAndOpenSourceRejectsNonRegularAndDirAdsRoundTrip` + `PosixSymlinkGuard*` (FIFO) + Rule 19 Windows `open_source` revert check passed |
| App6-B5 | `extract.cpp` | Probe ancestor directories before leftover sweep & `resume`/`skip` (`P1-06`) | verified | `14fec0c`, `01578dc` | `ConformanceEngine.LeftoverSweepDoesNotCrossRedirectAndOpenSourceRejectsNonRegularAndDirAdsRoundTrip` (Windows junction & POSIX symlink) |
| App6-B6 | `metadata.cpp` | Negative fractional POSIX timestamps (`ns_to_timespec`) | verified | `b5fe3c1`, `d617173`, `a0b7de8` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` (exact `-10s, 250000000ns`) |
| App6-B7 | `extract.cpp` | `check_output` accounts hard-links & same-size counts | verified | `7849f7a`, `be9a4ba` | `ConformanceEngine.CheckOutputAccountsHardlinksAndSameSizeContent` and `Engine.*` PASS (`48529419041`, `48544834043`) |
| App6-B8 | `cli.cpp` | Profile warnings produce exit 1 | verified | `7849f7a`, `dc6ce11` | `full.Cli.ProfilesManageCycle` (duplicate user profile warning exits 1; 17/17 green CI run `48216435445` on `3c099d8`) |
| App6-B9 | `cli.cpp` | `packer formats` reports basis and exact count | verified | `7849f7a`, `cbcd307` | `Cli.FormatsListsBasisAndCount` |
| App6-B10 | `cli.cpp` | Content-fidelity `"re-encoded"` wording | verified | `7849f7a`, `cbcd307` | `Cli.CreateExplainNoVerifyExcludeAtime` |
| App6-B11 | `extract.cpp` | Atomic ADS written on temp file before commit & read-only overwrite | verified | `7849f7a`, `01578dc` | `ConformanceEngine.LeftoverSweepDoesNotCrossRedirectAndOpenSourceRejectsNonRegularAndDirAdsRoundTrip` (kill-in-hardlink case open) |
| App6-B12 | `os.cpp` | `0700` private temporary/work directories | verified | `7849f7a`, `d617173`, `dc6ce11` | `ConformanceEngine.OptimizerDeltaNotesRedundantOverheadIncompressibleAndPrivateDir` asserts `(st_mode & 0777) == 0700` on Linux GCC/Clang/musl & macOS (17/17 green CI run `48216435445` on `3c099d8`) |
| App6-B13 | `cli.cpp` | Per-command CLI option scoping rejects foreign flags with exit 2 | verified | `7849f7a`, `cbcd307` | `Cli.OptionScopingRejectsForeignFlag` |
| App6-B14 | `metadata.cpp`, `extract.cpp`, `roundtrip.cmake` | Literal POSIX backslash filenames (`\` valid on POSIX) | verified | `b5fe3c1`, `f22d3c6` | `ConformanceEngine.PosixSymlinkGuard*` + `full.RoundTrip.HostileNames` on Linux |
| App6-C1 | `cli.cpp`, `tests/CMakeLists.txt` | `capabilities` derives format version from constants (`"archive_format": "1.1"`) | verified | `7849f7a`, `a0b7de8` | `full.Cli.CapabilitiesJson` |
| App6-E1 | `test_conformance_engine.cpp` | POSIX extraction & metadata safety test suite | verified | `f737e66`, `d617173`, `a0b7de8` | `ConformanceEngine.PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` on Ubuntu 26.04 ext4 |
| App6-E3 | `tests/CMakeLists.txt` | CLI flag & read-limit contract tests (`--chunk-ref-limit`, `--index-limit`, `--kdf-memory-limit`) | verified | `a0b7de8` | `full.Cli.VerifyChunkRefLimitEnforced`, `full.Cli.VerifyIndexAndKdfLimitsAccepted` |
| App6-E2, E4–E9 | `tests/` | Remaining CLI/metadata Group E acceptance items (Windows SD restore, kill-in-hardlink, POSIX sparse round-trip `PosixSparseFileRoundTrip`, private-dir `0700`, redaction/password/policy CLI checks) | verified | `dc6ce11`, `6d8b0dd`, `be9a4ba` | `ConformanceEngine.WindowsSecurityDescriptorAndNoSecurityToggle`, `ConformanceEngine.HardlinkCrashResumeAndReadOnlyOverwriteRecovery`, `full.Cli.AcceptanceMetadataRedactionPasswordAndPolicies`, `PosixSparseFileRoundTrip`, and private-dir `0700` checks PASS (`48529419041`, `48544834043`) |
| App6-F1 | `docs/cli.md`, `docs/integration-guide.md` | Correct `"never prompts"` to accurately describe interactive password prompt & `--password-stdin` | closed-doc | `39f0fb2` | Verified in `docs/cli.md:4-9` & `docs/integration-guide.md:28-31` |
| App6-F2–F11 | `docs/` | Threat model, CLI, user manual, and matrix documentation updates | closed-doc | `39f0fb2`, Step 8 | Verified by `scripts/check-docs-counts.py --check` |

---

## Appendix 7 — Format Identification and Desktop GUI

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| App7-A1 | `identify.cpp` | Legacy 8-bit (Latin-1 / Windows-1252) text detection | verified | `54930c3`, `cbcd307`, `01578dc` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` |
| App7-A2 | `system_info.cpp` | Cross-platform `sample_process_usage` | verified | `54930c3`, `cbcd307`, `d617173`, `3c099d8` | Verified in 17/17 green CI run `48216435445` across Windows, Linux (GCC/Clang/musl), and macOS ARM64 (`macos-15`, 660/660) |
| App7-A3 | `main.cpp` | Linux/macOS system font discovery | verified | `54930c3`, `be9a4ba` | `GuiModel.SystemFontDiscoveryFindsReadableFontOrIsEmpty` and `fast.Gui.OffscreenSmoke` (stages 18–24) PASS (`48529419041`, `48544834043`) |
| App7-A4 | `views.cpp` | Explorer keyboard navigation | verified | `54930c3`, `be9a4ba` | `fast.Gui.OffscreenSmoke` (stages 18–24) PASS across Windows & Linux GUI CI (`48529419041`, `48544834043`) |
| App7-A5 | `main.cpp`, `model.cpp` | Display-scale event handling | verified | `54930c3`, `cbcd307` | `GuiModel.*` display-scale unit test |
| App7-A6 | `views.cpp` | Destructive confirmations (`Extract selected`, `Clear history`, busy-quit) | verified | `54930c3`, `be9a4ba` | `fast.Gui.OffscreenSmoke` (stages 18–24) PASS (`48529419041`, `48544834043`) |
| App7-B1 | `settings.cpp` | Portable marker `portable.txt` | verified | `7849f7a`, `a0b7de8` | `Settings.PortableModeUsesExecutableDirectory` |
| App7-B2 | `i18n.cpp` | Owning translation keys & printf format validation | verified | `54930c3`, `cbcd307` | `GuiModel.*` (`win-asan` verification in Step 9) |
| App7-B3 | `i18n.cpp` | Printf format string validation rejects mismatched specifiers | verified | `54930c3`, `cbcd307` | `GuiModel.*` |
| App7-B4 | `identify.cpp`, `create.cpp`, `policy.cpp` | `base_format` preserved for OOXML/ODF content-fidelity & `type:zip` policy rules | verified | `54930c3`, `cbcd307`, `01578dc` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` |
| App7-B5 | `identify.cpp` | `arrow`/`parquet` categorized as `Category::scientific` | verified | `54930c3`, `cbcd307`, `01578dc` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` |
| App7-B6 | `identify.cpp` | Per-key extension hints | verified | `54930c3`, `cbcd307`, `01578dc` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` |
| App7-B7 | `identify.cpp` | Catalog completeness (`brotli`, hints, `unknown`) | verified | `54930c3`, `cbcd307`, `01578dc` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` |
| App7-B8 | `identify.cpp` | Refinement confidence cap | verified | `54930c3`, `dc6ce11` | `ConformanceIdentify.RefinementConfidenceCapAndNarrowedShortMagics` (17/17 green CI run `48216435445` on `3c099d8`) |
| App7-B9 | `identify.cpp`, `signature_table.inc` | Narrowed short magics (`mpeg-ts`, Unix `compress` `.Z` flags validated in `dc6ce11`, binary `cpio`, printable magics, JSON `[word]\n`) | verified | `54930c3`, `dc6ce11` | `ConformanceIdentify.RefinementConfidenceCapAndNarrowedShortMagics` (caught missing `.Z` byte-2 flag check and verified fix across 17/17 green CI run `48216435445` on `3c099d8`) |
| App7-B10 | `model.cpp` | Queued job state restoration | verified | `54930c3`, `be9a4ba` | `GuiModel.QueuedJobStatePersistenceAndRestoration` and `GuiModel.*` PASS (`48529419041`, `48544834043`) |
| App7-B11 | `model.cpp` | Release encrypted create password on finish + retry | verified | `54930c3`, `dc6ce11` | `GuiModel.EncryptedCreateClearsPasswordAndPromptsFreshOnRetry` (17/17 green CI run `48216435445` on `3c099d8`) |
| App7-B12 | `settings.hpp`, `views.cpp` | Wired extraction settings & Settings UI controls (incl. read limits `4b-A`) | verified | `54930c3`, `1d5a446` | `GuiModel.ReadLimitsEnforcedOnOpenAndVerify` + `GuiModel.*` |
| App7-B13 | `views.cpp` | WCAG >= 4.5:1 themed status colours | verified | `54930c3`, `cbcd307` | `GuiModel.*` contrast check |
| App7-B14 | `model.cpp` | Bounded `history.json` (16 MiB cap, schema, IDs, priority clamp) | verified | `54930c3`, `1d5a446` | `GuiModel.HistoryJsonBoundsAndMalformedFallback` |
| App7-B15 | `main.cpp`, `views.cpp` | Accept file drops while busy | verified | `54930c3`, `be9a4ba` | `fast.Gui.OffscreenSmoke` (stages 18–24) and `GuiModel.BusyDropQueue` PASS (`48529419041`, `48544834043`) |
| App7-D1 | `signature_table.inc` | Deleted 5 dead signature rows | verified | `54930c3`, `1d5a446` | `Signatures.*` + `docs/formats.md` regenerated (`1,979` formats) |
| App7-D2 | `optimizer.cpp` | Unified `codec_preference` | verified | `54930c3`, `cbcd307` | `Optimizer.*` |
| App7-D3 | `views.cpp` | Removed unused `last_error_popup` | verified | `54930c3` | Compiles cleanly with `-Werror` / `/WX` |
| App7-E1 | `scripts/formats-doc.py`, `scripts/check-docs-counts.py` | Regenerated `docs/formats.md` via script (`D-13`) and enforced row parity in `check-docs-counts.py` | verified | `1d5a446`, Step 8 | `scripts/check-docs-counts.py --packer ... --check` |
| App7-E2 | `test_conformance_engine.cpp` | Signature table parent+pattern lint | verified | `01578dc` | `ConformanceIdentify.Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint` |
| App7-E3–E9 | `tests/` | GUI input tests, software-renderer fallback test, category iteration sweep, and GUI TSan (`linux-tsan` 0 races) | verified | `c06deb6`, `be9a4ba` | `GuiModel.SoftwareRendererFallback`, `Gui.InvalidOptionExits2`, `GuiModel.BusyDropQueue`, `ConformanceIdentify.CategoryIterationSweepAllFourteenCategoriesAndCatalog`, `fast.Gui.OffscreenSmoke` (24 stages), and `linux-tsan` (`722/722`, 0 races) PASS (`48529419041`, `48544834043`) |
| App7-F1–F6 | `docs/`, `views.cpp` | Format docs & GUI internal planning-label cleanup | closed-doc | `39f0fb2`, `54930c3` | Verified by `scripts/check-docs-counts.py --check` |

---

## Updates of an Archive (`packer update`, D-0097)

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| UPD-01 | `update.cpp` | Every state of a folder is in the archive after an update, over chains of ten random updates | verified | `a800b61` | `Update.TenRandomizedUpdateChainsExtractExactly`; `linux-update` in run `52287145655`: 20 chains |
| UPD-02 | `update.cpp` | The old archive stays whole until the new one is written and verified | verified | `a800b61` | 50 kills before the rename in `linux-update`, run `52287145655`; `Update.RefusesMissingEmptyDeterministicAndDamagedArchives` |
| UPD-03 | `update.cpp` | Repeated updates do not let an archive grow without limit (25% of a block, 3% of the archive, and 10% that only other blocks read) | verified | `412a513`, `9bbdd2f` | `Update.WholeArchiveThreePercentDeadLimitReencodesDeadestBlocks`, `OldVersions.ManyUpdatesStaySmallAndShallow`; growth over ten updates in run `52961755489` |
| UPD-04 | `update.cpp` | An encrypted archive gets a new identifier, salt and data key with each update | verified | `a800b61` | `Update.EncryptedArchiveResealsWithFreshKeySaltAndPreservedKdfCost` |
| UPD-05 | `update.cpp` | A file that was renamed and cannot be read keeps its old entry (lost by 0.6.0) | verified | `2cc0369` | `Update.RenamedFileThatCannotBeReadKeepsItsOldEntry`, `Update.OnlyWhatNoOtherFileClaimsIsKeptForAnUnreadableFile`, `Update.RefusesWhenTheOldPlaceOfAnUnreadableFileIsTaken`; run `52484869091` |
| UPD-06 | `check-update.py` | The chains copy blocks instead of making the archive anew (at least 100 of 200 updates) | verified | `74feb5f` | `linux-update`; `Update.TenChainsThatKeepBlocksExtractExactly`; run `52484869091` |
| UPD-07 | `update.cpp`, `create.cpp` | An update without options uses the built-in profile that the archive names, and keeps it (D-0098) | verified | `31ec3ad` | `Update.TheArchivesProfileIsUsedAndKept`, `Update.TheProfileOptionOverridesTheArchivesProfile`, `Update.OnlyTheNameOfABuiltinProfileCountsInTheWriterText`, `Profiles.SameAsBuiltinComparesWhatIsCompressedAndNotTheName`, `GuiModel.AnUpdateKeepsTheArchivesProfileUnlessTheWorkingProfileIsChosen`; `linux-update` compares sizes on `sources`; run `52484869091` |
| UPD-08 | `update.cpp`, `old_version.cpp` | An update of ten files of `sources` takes at most half the time of `create`, and ten updates grow the archive by at most 2% (D-0105) | verified | `412a513`, `9bbdd2f`, `03a6714` | `OldVersions.*`; `linux-update` measures both at Balanced and Maximum; run `52961755489` |
| UPD-09 | `update.cpp` | After a deletion no decoded block, dictionary, or name holds a byte that only deleted entries had (D-0106), and a folder stays as long as something in it does | verified | `3b5b750`, `eab7aca` | `Delete.*`; `fuzz_update`; run `52961755489` |
| UPD-10 | `update.cpp` | A kill at any step on the disk, or a full disk, leaves the old archive or the new one, for `create --overwrite`, `update`, `delete`, and `repair --overwrite` | verified | `50fb8bf`, `8a5eaa9` | `linux-update`: `run_kill_steps`, `run_full_disk`; run `52961755489` |
| UPD-11 | `selection.cpp` | A pattern chooses exactly the matching entries, with 100,000 of them in less than twice the time of a name (D-0107) | verified | `5ee76fe` | `Selection.*`, `full.Cli.EntriesContract`; `linux-update`; run `52961755489` |
| UPD-12 | `cli.cpp`, `work_meter.cpp` | The display on a terminal moves at least once a second in every part of `create`, `update`, `extract`, `verify`, and `repair` (D-0109) | verified | `13b19da`, `4fffcf4` | `WorkMeter.*`; `scripts/check-progress.py` in `linux-update`; run `52961755489` |

## Transforms of 0.7.0 to 0.9.0

| ID | Area | Summary | Status | Commit(s) | Guard / Evidence |
|---|---|---|---|---|---|
| TRF-01 | `wav_takx.cpp` | WAVE and AIFF audio is stored as TAK-X at Maximum and Extreme and comes back byte for byte (D-0110) | verified | `720270a` | `WavTakx.*`; reference archive in `format-1.1c`; run `52961755489` |
| TRF-02 | `gif_rebuild.cpp` | GIF images are stored as pixels and written again byte for byte; another encoder's image stays as it is (D-0100) | verified | `ebd9375` | `GifRebuild.*`; reference archive in `format-1.1c`; run `52484869091` |
| TRF-03 | `base64_split.cpp` | Base64 in a text is stored decoded and comes back byte for byte (D-0101) | verified | `ebd9375` | `Base64Split.*`; reference archive in `format-1.1c`; run `52484869091` |
| TRF-04 | `column_split.cpp` | CSV and JSON lines are stored by columns and come back byte for byte (D-0103) | verified | `4e16b8f` | `ColumnSplit.*`; reference archive in `format-1.1c`; run `52699294195` |

## First- & Second-Pass Review Defects Tracking

| Defect | Summary | Status | Commit(s) | Guard / Revert Check |
|---|---|---|---|---|
| D-01 | `zstd-rebuild` v2 compat break (`v0.2.0`/`v0.2.1` custom window rejected); fixed via v3 + restored v1/v2 inverse | verified | `cbcd307`, `4cdf4b7` | `v021-zstd-v2-long27.pkra` + `ZstdRebuildLdmWindowCap*` + Rule 19 revert check passed |
| D-02 / D-1 / D-2 / D-4 | Conformance unit test compile failures | verified | `d01b814`, `cbcd307`, `01578dc`, `7a77d4f` | Builds cleanly with 0 warnings on `clang-cl`, `MSVC`, and `g++ 15.2.0` |
| D-03 | `OutputFile` lock/handle closed before verify & rename | verified | `37fe0d9`, `d617173` | `TempFileRemainsLockedAgainstConcurrentSweepAndWriteDuringVerify` + `CancelDuringPostWriteVerify*` + Windows & Linux Rule 19 revert checks passed |
| D-04 | Linux xattrs set after `chmod` failed on `0444` files | verified | `1d5a446`, `d617173` | `PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs` + Linux Rule 19 revert check passed |
| D-05 | Non-Linux `current_umask()` mutated process umask concurrently | verified | `1d5a446`, `d617173` | Static `kInitialUmask` initialized once at startup; compiled & tested on Linux |
| D-06 | `block_decode_memory` failed on uncompiled method instead of falling back | verified | `1d5a446` | `ConformanceFormat.InvalidPipelineShapes*` + Rule 19 revert check passed |
| D-07 | Uncaught exception in `BatchPool` worker called `std::terminate` | verified | `1d5a446`, `01578dc` | `ConformanceTransforms.ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline` (part 4) |
| D-08 | `password.cpp` swallowed `SIGINT`/`SIGTERM`/`SIGHUP` instead of re-raising | verified | `1d5a446`, `d617173`, `be9a4ba` | `full.Cli.PasswordPromptRestoresTermiosAndReraisesSigint` (`tests/cli/password_pty_sigint.py`) PASS on Linux & macOS CI (`48529419041`, `48544834043`) + WSL2 Rule 19 revert check (`src/cli/password.cpp`: PASS -> FAIL `exit=5` -> PASS) |
| D-09 / D-5 | `xor-delta` v1 changed to `stride` 1..256; restored `distance` 1..64 (Decision `3A`) | verified | `cbcd307`, `4cdf4b7` | `XorDeltaUsesDistanceParameterAcrossRange1To64` + `v021-xor-delta-dist8.pkra` + Rule 19 revert check passed |
| D-10 (Pt 1) | `sodium_init()` check (confirmed not a defect: already checked at `writer.cpp:48-49`) | closed-doc | — | Verified in `src/archive/writer.cpp:48-49` |
| D-3 | Hollow verify-before-commit test (`container-split` ignored `hint.ready`) | verified | `37fe0d9` | Rewritten with `deflate-rebuild` + Rule 19 revert check (`decompose.cpp:640` deleted -> test failed!) |
| D-6 | `fuzz_transform` deadline removed instead of bounded (restored 5 s bound; Zopfli `BFINAL` timeout fixed in `3c099d8`) | verified | `1d5a446`, `d617173`, `3c099d8` | `fuzz.yml` run `48216439132` (`fuzz_transform`: 11,237 Windows + 12,671 Linux units × 300 s, 0 timeouts) + `fuzz/regressions/transform/deflate_zopfli_single_block_timeout.bin` |
| D-7 | Windows `fuzz.ps1` corpus persistence hollow (added `-PersistDir` + `-merge=1`) | verified | `1d5a446`, `6d8b0dd`, `3c099d8` | Verified live in `.github/workflows/fuzz.yml` (`48216439132`, 9/9 Windows + 9/9 Linux PASS) |
| D-8 | ZIP local-vs-CD mismatch returned empty `zip_layout` | verified | `cbcd307` | `RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases` + Rule 19 revert check passed |
| D-9 | Brotli decode probe lacked false-positive guard & test | verified | `1d5a446`, `01578dc` | Tightened probe + 500×4 KiB random-byte test in `ConformanceIdentify.*` |
| D-10 (Pt 2) | Quake `PACK` detector matched large Git packfiles | verified | `1d5a446` | Rejects `PACK\0\0\0\2` + Rule 19 revert check passed |
| D-11 (Pt 2) | `test_leaks.cpp` diagnostic dump on `!= 0` | verified | `1d5a446`, `d695b40` | `full.Leaks.RepeatedJobsLeaveNoAllocationBehind` passed on `win-coverage` Debug (`0` blocks / `0` bytes, 8.29 s) |
| D-12 | Garbled comment in `cmake/deps/zstd.cmake:14` | verified | `1d5a446` | Fixed cleanly |
| D-13 | `docs/formats.md` edited by hand instead of `scripts/formats-doc.py` | verified | `1d5a446` | Regenerated (`1,979` formats) & checked by `check-docs-counts.py` |
| D-14 | Duplicated `jls_ends_at_eoi` helper | verified | `1d5a446` | Deduplicated into `src/transforms/pixel_codecs.{hpp,cpp}` |
| D-15 | Upstream `zstd 1.6.0` `fastcover.c:604` omitted `NULL` check on `segmentFreqs` `calloc()`, crashing under tight memory caps (`0xC0000005`), and OOM during dictionary training left `dict_state == training` while `ingest_scan_entries` treated OOM as a per-item skip (`std::future_error` `"no state"`) | verified | `54f1f62`, `a3e8ecd` | `cmake/deps/patches/zstd-1.6.0-fastcover-oom-null-check.patch` (listed in `THIRD_PARTY_NOTICES.txt`) + OOM propagation in `dictionary.cpp`/`create.cpp`/`analyze.cpp`/`zstd.cpp`; guarded by `full.Cli.MemoryCapNestedTasksDoNotHang` (`160..24 MiB`): `verify-pr6-evidence` `48883983637` (**50/50 PASS** patched vs **12/50 PASS, 38/50 FAIL** reverted at `36`/`24 MiB` with `Access violation`) and 17/17 green CI `48883987533` (`win-release`/`win-coverage`/`win-debug` `732/732`, `macos` `678/678`) |
| N-1 | `main` carried unverified breaking code | verified | `fbf2af5`–Step 8 | Delegated Decision `1B`: fixed forward on `fix/0.2.2-verified` with clean-tree verification before merge |
| N-2 | Public `v0.2.1` release notes falsely claimed determinism `"fixed on main"` | verified | `fbf2af5` | Live GitHub release notes corrected via `gh release edit` (recorded in [VERIFICATION.md](VERIFICATION.md)) |
| N-3 | `BscMismatchedLzpHashRejectedBeforeDecode` ran `bsc` encode in fast tier | verified | `cbcd307` | Replaced with synthetic valid Adler-32 28-byte libbsc header (0 `bsc` encode, 0 ms) |
| N-4 | Ledger cited replaced Rule 11 & unsupported build timestamps; no `docs/VERIFICATION.md` | verified | `fbf2af5`, Step 8 | Replaced with [VERIFICATION.md](VERIFICATION.md) and clean per-item ledger |
| N-5 | Unreachable `break` in `deflate64.cpp` | verified | `cbcd307` | Throws `std::logic_error` mapped to `ErrorCode::internal` |
| N-6 | `selftest.cpp` transform KAT loop stopped on first non-applying transform | verified | `cbcd307` | Restored full KAT loop (`141 passed, 0 failed, 3 skipped`) |
| N-7 | Weak/hollow conformance tests (`P2-02`, `A1-02`, `P1-07`, `B8`, `D1`, `E2`, `E3`) | verified | `cbcd307`, `01578dc`, `cb4560d` | Rewritten and proven with Rule 19 revert checks in [VERIFICATION.md](VERIFICATION.md) |

---

## Verification Record

All owner decisions, permissions, clean-tree CI and local verification runs, and Rule 19 scratch-worktree revert checks are logged in [VERIFICATION.md](VERIFICATION.md). GitHub Actions CI was re-enabled on standard free runners on 2026-12-08 by owner decision and serves as the evidence of record alongside local runs.

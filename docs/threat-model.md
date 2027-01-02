# Threat model

Threat model for Packer (see also [SECURITY.md](../SECURITY.md) and
[docs/reports/security-assessment.md](reports/security-assessment.md)): what is protected, from whom, by which
controls, and which tests show that each control works. Keep it current:
a change that adds a parser, a limit, or a way to write files updates this
file in the same commit.

## Scope

**Assets**

- The files on the computer that runs Packer: extraction never writes
  outside its destination, never through a link it did not create, and
  never replaces a file without consent; creation never modifies its
  sources.
- The process: no input may execute code, crash it, hang it, or make it use
  more memory, time, or disk than the documented limits.
- The user's data in an archive: accidental damage is detected and reported
  per file; what is restored is bit-exact or reported as not restored.
- The user's privacy: nothing leaves the computer except by the user's own
  action.

**Untrusted inputs**

| Input | Read by | Notes |
|---|---|---|
| Archives (`.pkra`) | reader, all decoders, inverse stream transforms | the main attack surface: every byte may be chosen by an attacker |
| Source trees | scanner, identification, structural parsers (ZIP, TAR, ar/.deb, gzip, zlib, bzip2, Zstandard, LZ4, XZ, PNG, JPEG, WAVE, PE/ELF/Mach-O headers), forward transforms | names, links, contents, and concurrent changes are untrusted |
| Profiles, settings, saved layouts, job history | configuration readers | may come from another user or a damaged disk |
| The command line and GUI input | CLI parser, GUI | trusted: the user's own choices, including limits they raise |

**Out of scope**

- An attacker who already runs code as the same user (they can do what
  Packer can do).
- Deliberate modification of an archive that is then recomputed: the
  digests are unkeyed (see "Integrity is not authenticity").
- Side channels (timing, power) and denial of service by limits the user
  sets very high on purpose.

## Threats and controls

| Threat | Controls | Evidence |
|---|---|---|
| Buffer overflows | Every length is checked against the bytes that remain before it is used (D-0014); decoders check output sizes and treat truncation and trailing bytes as corruption (D-0021); release builds use Control Flow Guard, CET shadow stacks, ASLR with high-entropy addresses, and DEP, for third-party code too | `fast.Codecs/EveryCodec.CorruptTruncatedAndMismatchedInputIsRejected/*` (16 codecs), `fast.Filters/EveryFilter.MalformedInputIsRejectedOrBounded/*`, fourteen fuzz targets under AddressSanitizer (D-0016), `full.Security.ReleaseArtifactsAreHardenedAndOffline` |
| Integer overflows | Minimal varints only; sizes and offsets added with overflow checks; counts compared with the remaining bytes before multiplication | `fast.Serialize.RejectsNonMinimalOverflowAndTruncatedVarints`, `fast.StreamGraph.SharedInputsAreCountedPerUseWithoutOverflow`, `fast.Format.HugeCountsAreRejectedBeforeAllocation` |
| Malformed headers | Magic, size, and XXH3 checksum of the header, every block header, the index, and the trailer verified before use; the archive identifier seeds every structure checksum, so a block or index from another archive is rejected; unknown mandatory features refused (D-0013, D-0014) | `fast.Format.HeaderRoundTripAndCorruption`, `fast.Format.HeaderRejectsNewerReaderAndUnknownMandatoryFeatures`, `fast.Format.TrailerAndBlockHeaderRoundTrip`, `fast.Archive.DetectsTruncationAndAppendedData`, fuzz targets `index` and `archive` |
| Excessive resource allocation | Hard format limits (below) checked before allocating (with bounded incremental index-vector parsing); each block's decode memory is recomputed from its validated stage parameters (`max(recorded, recomputed)`) and compared with `--memory-limit` before anything is decoded; `--index-limit`, `--chunk-ref-limit`, and `--kdf-memory-limit` bound index, reference-walk, and KDF costs; decoders (`zstd`, `brotli`, `lzma`, `lzma2`, `bzip2`, `ppmd`, `jpeg-jxl`) run under a `CappedAllocator` or explicit header-parameter caps (`bsc` LZP hash, `zpaq` direct model compilation without encoder allocation) (D-0021); optional multi-codec/filter/estimate/transform OOMs during creation skip the candidate cleanly with a one-line warning and `--json`/`--explain` entry (exit `1`), explicit user-chosen codecs (`--codec`, the GUI single-codec selector, or a `codec:` format rule, including Zopfli) store that block uncompressed with a warning and `--json`/`--explain` entry (exit `1`), and required allocations (buffers, dictionary training, extraction, and verification) end with exact exit code `5`, never a crash (D-0047); thread stacks committed when a thread starts, so stack growth cannot fail (D-0065) | `fast.Archive.MemoryLimitIsEnforcedBeforeDecoding`, `fast.Engine.DecodeMemoryLimitIsCheckedUpFront`, `fast.Optimizer.DecoderMemoryLimitFiltersCandidates`, `full.Cli.MemoryCapEndsWithADocumentedExitCode` and `full.Cli.MemoryCapDictExit5AndZopfliExit1` (process memory capped at 12-200 MiB, plus dedicated dictionary-training OOM exit-5 and Zopfli OOM exit-1 cases: exit `0`, `1`, or `5`, exact exit `5` on required OOMs and at 40 MiB create and 25/12 MiB extract/verify, never a crash, no temporary file left; POSIX `packer_testtool memcap` sets `MALLOC_ARENA_MAX=1` in the capped child process so glibc does not reserve 64 MiB `PROT_NONE` per-thread virtual arenas against `RLIMIT_AS`), `full.Security.ReleaseArtifactsAreHardenedAndOffline` (stack commit equal to the reserve) |
| Decompression bombs | Extraction: a block decodes to exactly its recorded size or is corrupt; a derived stream's reconstruction is accounted from the index and refused above 2 GiB held or 8 GiB produced before decoding (D-0032); extraction writes only the declared entry sizes, and refuses before writing anything when they exceed the destination's free space or `--max-output` (D-0062: repeated chunk and stream references let a small archive declare any size); `inspect` shows the content size as a multiple of the archive. Creation (archiving a bomb): the parts of every level of a file's decomposition share one budget (64 times the file, at most 1 GiB), and every byte `deflate-rebuild`, `bzip2-rebuild`, `zstd-rebuild`, `lz4-rebuild`, and `xz-rebuild` decompress counts against it whether or not the stream is reproduced (`D-0062`, `D-0085`; `zstd-rebuild` caps frame windows at 512 MiB and `xz-rebuild` caps liblzma decoder memory at 256 MiB); `container-split` separates only disjoint pieces, and the stream rebuilders scan in order so overlapping container entries are decompressed at most once. Index (opening, listing, inspecting): a chunk range may repeat without bound and derived streams may read the same input many times, so validation costs one step per range (prefix sums and a tree of maxima) and the reader refuses an index whose implied chunk references exceed 2^28 before any walk over it (D-0064) | `fast.Format.RepeatedChunkRangesValidateInTimeOfTheirCount`, `fast.Archive.IndexesImplyingTooManyChunkReferencesAreRefused`, `fast.Bombs.*` (gzip and bzip2 bombs stored as they are, a 42.zip-style nested ZIP within the budget, overlapping ZIP entries inflated once, unreproduced streams charged to the budget, a 256 TiB reference-amplified archive refused before writing, the output limit), `fast.StreamRebuilders.ExpansionBudgetsAndMalformedInverseInputsAreRejected`, `fast.DeflateRebuildArchive.ReconstructionIsRefusedBeforeExceedingReaderLimits`, `fast.Codecs/EveryCodec.CorruptTruncatedAndMismatchedInputIsRejected/*` |
| Crafted recovery records | The layout follows from two numbers of a control sector that must lie at the place the layout gives it; percentages outside 1 to 50 and a trailer copy that does not fit are refused before anything is allocated or written; the work is linear in the size of the file, and the search for a record ends after 2^20 contradicting parts (D-0096). A record is no signature: a repair restores what the record says, and the content digests are checked afterwards by `verify` | `fast.Recovery.ARecordWithoutItsArchiveIsRefused`, `fast.Recovery.TheRecordOfAnInnerArchiveIsNotUsed`, fuzz targets `recovery` and `repair` |
| Deeply nested archives | Creation: `max_nesting_depth` (default 8), expansion ratio and size budgets, per-item deadline (D-0032); reading: derived-stream nesting at most 32, dependency chains at most 16 | `fast.Decomposition.DepthLimitEndsTheDescent`, `fast.Decomposition.BudgetCountsThePartsOfEveryLevel`, `fast.Format.DerivedStreamDepthIsBounded`, `fast.Format.DependencyChainsAreBoundedInDepth` |
| Cyclic transformation graphs | Derived streams may only name earlier streams, and the reader's stream graph also rejects cycles by depth-first search, missing inputs, and excess nesting (D-0032) | `fast.StreamGraph.CyclesMissingInputsAndDeepNestingAreRejected`, `fast.Format.ValidationRejectsInconsistentIndexes` |
| Path traversal | Archive names are relative component lists; `..`, absolute, drive, device, and reserved names are rejected or, with `--names map`, renamed and reported (D-0018, [docs/cli.md](cli.md)) | `fast.Engine.UnsafeNamesAreRejectedOrMappedNeverEscape`, `full.RoundTrip.HostileNames` |
| Symbolic-link attacks | Links are not created unless `--links restore`; links are created after all regular content; each parent directory is probed for pre-existing redirects before any write, `resume` probe, or leftover temporary-file sweep (D-0018) | `fast.Engine.NeverWritesThroughAnExistingJunction`, `fast.Engine.NeverWritesThroughAnExistingSymlink`, `fast.Engine.CaseCollisionsAreDetected` |
| Corrupt indexes | The index is stored twice and the copy is used when the primary is damaged with a corruption error (exit 1 with a warning; `unsupported` and `limit_exceeded` are reported directly); `verify` compares the copy with the index and warns when they differ, so lost redundancy is reported; every structure is validated before use: header/index `reserved == 0`, `format_major == 1`, single Zstd index frame without trailing bytes, well-formed `utf8`/`wtf8` names, chunk digests verified on read, references in range, identifier order, sizes consistent (D-0013, D-0014) | `fast.Archive.FallsBackToSecondaryIndexWhenPrimaryIsDamaged`, `fast.Corruption.VerifyReportsADamagedIndexCopy`, `fast.Format.EveryTruncationOfTheIndexBodyIsRejected`, `fast.Format.ValidationRejectsInconsistentIndexes`, fuzz target `index`; `full.Corruption.EveryFlippedBitAndTruncationIsDetectedOrHarmless` (every bit position of an archive flipped once and 163 truncations: 2,276 damaged copies, each reported, none restored with different content) |
| Malicious codec parameters | Every block pipeline is validated on decode (`filters* + 1 codec`); stored parameters are validated via `check_params` on read; decoders compare the stream's declared window, dictionary, LZP hash, or model size with the stored parameters before allocating (`zstd` rejects unknown content size, checksums, and skippable frames; `kanzi` checks zero padding bits); ZPAQ blocks run only the exact compiled model programs this build writes, compared byte for byte (D-0021) | `fast.Params.RejectsOutOfRangeAndMalformedStoredParameters`, `fast.Zstd.InvalidParametersAreErrorsNotCrashes`, `fast.Filters.InvalidParametersAreRejected`, `fast.Zpaq.BlockWithAForeignModelProgramIsRejectedBeforeItRuns`, fuzz target `codec` |
| Unsafe temporary files | Output is written to `<name>.<random>.packer-tmp` next to its destination, created exclusively (`CREATE_NEW`, no sharing; POSIX `O_EXCL`, mode 0600), synced, and (for archives with verification enabled) verified in full before being renamed into place (with parent directory `fsync` on POSIX); `bench` and `selftest` use owner-private (`0700` on POSIX) work directories beside the first input rather than shared temp paths | `fast.Engine.CancellationLeavesNoArchive`, `full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles` |
| Unexpected process termination | The temporary-name protocol above: a final name only ever holds a complete, verified file; an archive is flushed and post-write verified before its rename (`packer update` has no `--no-verify`, confirms the old archive did not change before replacing it, and closes the old reader before atomic rename); Ctrl+C, Ctrl+Break, closing the console, SIGINT, and SIGTERM cancel the job, which removes its temporary files and exits 5. A process that is killed runs no cleanup: the next creation or update of the same archive, and the next extraction into the same folders (after ancestor redirect probes), remove the temporary files it left for those outputs and report each one (CLI note, JSON `leftovers`, GUI message); one a running process still writes is kept and reported (Windows refuses the deletion of a file open without sharing; POSIX writers hold an advisory lock) | `full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles` (mutation-checked: fails when the handler declines the event); `full.Cli.KilledRunsLeaveNoIncompleteOutput` (terminates creation and extraction mid-write; no incomplete file under a final name, the next run removes and reports the leftovers), `scripts/check-update.py` (50+ random `SIGKILL` runs during `update`), and `fast.Archive.LeftoverTemporariesAreRemovedUnlessInUseOrUnrelated`, both mutation-checked |
| Concurrent filesystem mutation | Source files are opened without following symlinks or reparse points (`O_NOFOLLOW \| O_NONBLOCK` on POSIX; `FILE_FLAG_OPEN_REPARSE_POINT` on Windows) and their file identity (device + inode, or volume serial + file index), size, and timestamps are compared against the scanned entry before and after reading; a file swapped for a link or that keeps changing is reported (`changed_during_read`) and left out; locked files are reported or abort the job (`--on-unreadable`) | `fast.Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently`, `fast.Engine.LockedInputIsSkippedAndReportedOrAborts` |
| Dependency vulnerabilities | Every dependency is pinned by version and SHA-256 and built from source (D-0001); versions chosen for decoder hardening and known fixes (docs/dependency-audit.md); offline builds from the verified cache; published advisories tracked per library, with the update procedure (docs/dependency-vulnerabilities.md) | docs/dependency-audit.md, docs/dependency-vulnerabilities.md (Brotli CVE-2026-111497 fixed by the update to 1.2.1, D-0055), `full.Deps.StaticLinkProbe` |

## Limits on untrusted archives

Format limits are fixed (src/archive/format.hpp); reader limits are the
defaults of `archive::ReadLimits`, and `--memory-limit` sets the per-block
decode memory.

| Limit | Value |
|---|---|
| Decoded index | 1 GiB default (`--index-limit`; format maximum 4 GiB) |
| Block decoded size | 4 GiB |
| Per-block decode memory | 4 GiB, or `--memory-limit` (recomputed per stage) |
| Derived stream held in memory for reconstruction | 2 GiB |
| Bytes produced by inverse transforms for one stream | 8 GiB |
| Derived-stream nesting | 32 |
| Block dependencies | 16 per block, chains 16 deep |
| Entries, blocks | 2^31 each |
| Chunks, streams | 2^32 each |
| Name length, path depth | 64 KiB, 4,096 parent directory links (at most 4,097 path components) |
| Metadata value, records per entry | 64 MiB, 65,536 (at most `2^24` sparse ranges per entry) |
| Blocks decoded ahead | 512 MiB of decode memory |
| Files rebuilt ahead (D-0114) | 32 MiB of results, 96 MiB for the work on them, and 128 MiB of blocks, over all threads; a file that needs more is rebuilt by the thread that writes |
| Memory to repair an archive | 128 MiB for the sectors of a part, 40 MiB for its checksums, and 256 KiB for each thread (17 at most) |
| Chunk references an index implies | `2^28` default (`--chunk-ref-limit`), each stored stream's ranges once and every file's through derived streams per use, where an empty stream counts as one (D-0064) |
| Bytes an extraction writes | the destination's free space (`--no-space-check` turns this off), and `--max-output` when set, checked before anything is written (D-0062) |
| Argon2id cost of an encrypted archive | 1 GiB default (`--kdf-memory-limit`) and 16 passes, checked before the key is derived (D-0067) |

## Isolation of third-party decoders

Running untrusted decoders in a separate, statically built worker process was
evaluated (`D-0049`) and not adopted for format v1:

- Every decoder that sees archive bytes (zstd, LZ4, Brotli, liblzma,
  libdeflate, zlib, Snappy, libbsc, bzip2, PPMd, libzpaq, Brunsli, LZFSE,
  Kanzi, libFLAC, TAK-X, CharLS, libwebp, libjxl with Highway/skcms, and the
  first-party filters and transforms) is built from pinned source, runs
  under the checks and allocation caps above, and is exercised by the fuzz
  targets under AddressSanitizer. libzpaq's interpreter, the one decoder
  that executes archive-supplied programs, runs only the exact programs
  this build writes.
- A worker would add an IPC protocol, itself a parser of untrusted data,
  and copy every block across a process boundary, while the remaining risk
  (a memory-safety defect in a pinned decoder) is also reduced by Control
  Flow Guard, CET, ASLR, and DEP.
- Recorded as L-029; a worker remains the planned response if fuzzing or a
  published advisory shows a decoder that cannot be fixed in place.

## Integrity is not authenticity

The BLAKE3-256 file digests and XXH3 structure checksums are unkeyed. They
detect accidental damage; they do not show who made an archive, because
anyone who changes an archive on purpose can recompute them. A `verify`
that passes means the archive is intact as written. Check an archive
received from someone else against a signature or digest obtained from its
author through another channel. Encrypted archives (below) are
authenticated under the password. The user-facing statement is in
docs/cli.md.

## Encrypted archives (D-0067)

- **What is protected.** Block payloads and the index are sealed with
  XChaCha20-Poly1305 (libsodium) after compression, in 1 MiB segments whose
  associated data names the archive identifier, the block, the segment
  position, and whether it is the last. Names, metadata, decoded sizes,
  methods, and contents are inside. Reordering, truncating, substituting
  a segment or block, or moving one between archives fails authentication
  (`fast.Crypto.*`, `fast.EncryptedArchive.*`). Metadata is always sealed
  with the content: a mode that leaves names readable was not offered
  (D-0067).
- **What is visible.** The archive identifier, feature bits, the number of
  blocks and their sealed sizes, the sealed size of the index, and the
  Argon2id parameters (format-v1.md section 4.3).
- **Keys.** A random 256-bit data key per archive, wrapped under a key
  derived from the password with Argon2id (3 passes, 256 MiB by default)
  and a random salt; block and index keys are derived from it with
  `crypto_kdf`. Nonces are (block id, segment), unique because every
  archive has its own data key and each block is sealed once. When `packer
  update` updates an encrypted archive, it opens each copied block and re-seals
  it under a fresh archive identifier, fresh salt, and fresh data key (keeping
  the original Argon2id cost parameters) so no nonce ever repeats across
  updates (`fast.Update.EncryptedArchiveResealsWithFreshKeySaltAndPreservedKdfCost`,
  fuzz target `update`). A wrong
  password and an altered key record fail alike (exit 3). The strength of
  an encrypted archive is the strength of its password; Argon2id makes
  each guess cost 256 MiB and several passes.
- **Hostile archives.** The key record is parsed with fixed sizes and a
  checksum; its Argon2id memory is checked against a limit (1 GiB) and its
  passes against 1-16 before anything is derived, so a crafted record
  cannot make opening allocate or run without bound. Payload checksums
  over the sealed bytes find damage without the password. The archive
  fuzz target opens encrypted seed archives with their password.
- **Key material in memory.** Packer keeps passwords and keys in
  libsodium's guarded allocations (locked where the system allows, zeroed
  when released) and copies a password only into such memory. Copies it
  does not control remain: the console's input line, and Dear ImGui's text
  edit buffer while a GUI password field is being edited (L-036).
- **Passwords are never arguments** or configuration values ([docs/cli.md](cli.md)):
  the console prompt turns echo off, and `--password-stdin` reads standard
  input unbuffered.

## Privacy and network

- Packer opens no network connections: no telemetry, update checks, license
  checks, or remote resources. `full.Security.ReleaseArtifactsAreHardenedAndOffline`
  checks that neither executable imports a networking library (WinSock,
  WinHTTP, WinINet, URL monikers, DNS, IP helper, and others), with a
  negative test that a probe importing `ws2_32.dll` is reported; the static
  link allowlist (packaging/windows-dll-allowlist.txt) contains none. The
  GUI's SDL3 loads display, GPU, audio, and input components of the
  operating system at run time (platform-system exception, D-0017), none of
  them networking libraries.
- Logs (`<config>/logs`) and job reports (`<config>/jobs`) stay in the
  configuration folder; they contain names and messages, never file
  contents. Packer writes no crash dumps.
- Reports can be exported or printed without file and folder names
  (`--no-names`, GUI "Include file and folder names"):
  `fast.Report.NamesAreLeftOutConsistentlyAndMessagesLoseTheirPaths`,
  `fast.Report.RealCreationAndExtractionReportsKeepNoNames`,
  `fast.Cli.JsonReportsCanLeaveOutNames`, and the GUI model's export test.

## Build hardening

| Mitigation | Windows (clang-cl / MSVC) | Linux (CI-verified: L-001) and macOS (Tier 3 CLI/engine: L-002) |
|---|---|---|
| Control-flow protection | `/guard:cf` for first- and third-party code, `/CETCOMPAT` | - |
| Address-space layout randomization | `/DYNAMICBASE /HIGHENTROPYVA` | position-independent executables (`-fPIE -pie`, or `-static-pie` on `linux-musl-static`, verified by `scripts/verify-hardening.sh`) |
| Data-execution prevention | `/NXCOMPAT` | `-z noexecstack` (Linux, verified by `scripts/verify-hardening.sh`) |
| Stack protection | `/GS` everywhere, `/sdl` for first-party code | `-fstack-protector-strong`, `_FORTIFY_SOURCE=3` on Linux (GCC/glibc) / `_FORTIFY_SOURCE=2` on macOS (Apple Clang) for first-party code |
| Relocation hardening | - | `-z relro -z now` (Linux Full RELRO, verified by `scripts/verify-hardening.sh`) |

Invariant checks stay on in release builds: every validation in the reader
and the decoders runs in every configuration, and a violated invariant
fails the operation with an error rather than continuing.

## Residual risks

- The free-space check (D-0062) compares the declared sizes with the free
  space when extraction starts; other writers can still fill the volume
  meanwhile, and a sparse file counts its whole size. When a write fails,
  the failing file is reported and no partial file remains under its final
  name. Fault injection (a test hook in the file layer that no CLI or GUI path
  installs) covers a full volume, read errors, and denied permissions
  during creation, extraction, and verification:
  `fast.Fault.FullVolumeDuringCreationLeavesNoArchiveAndNoTemporaryFile`,
  `fast.Fault.FullVolumeDuringExtractionKeepsOnlyCompleteFiles`,
  `fast.Fault.ReadErrorsAreReportedAndNeverTrusted`,
  `fast.Fault.PermissionFailuresAreReportedPerItem`; allocation failure by
  `full.Cli.MemoryCapEndsWithADocumentedExitCode`.
- Extraction probes each destination parent for redirects before writing,
  but another process with write access to the destination can still swap a
  directory for a link between the probe and the write. Extract into a
  folder other users cannot write to.
- Third-party decoders run in-process (L-029).
- Deleted or replaced file bytes can remain inside solid blocks copied by
  `packer update` while kept blocks stay within the 25% per-block and 3%
  whole-archive dead-byte limits, and as the old version that a changed file
  refers to (L-040). `packer delete` and `packer update --purge-deleted` write
  an archive that holds none of them (D-0106). The old archive's bytes stay on
  the disk until they are overwritten, and what a kept file has in common with
  a deleted one stays in the archive.
- An update reads the old archive's blocks and takes over their methods and
  parameters. They pass the limits of extraction first, and the `update` and
  `archive` fuzz targets cover that way.
- Undefined behavior that the libraries rely on by design: the LZMA SDK's
  branch converters access memory at unaligned
  addresses, which x86, x64, and ARM64 support, and Brotli's encoder forms
  an offset from a null pointer after a failed allocation without using
  it. The UndefinedBehaviorSanitizer runs exclude exactly those checks in
  those files (L-030); every other check runs on all code and found one
  defect reachable from Packer, in its Snappy adapter, which is fixed
  (D-0052). Both sanitizer tiers and all six fuzz targets ran clean in
  Phase 11.

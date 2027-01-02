# Decision log

Significant technical decisions (see also [docs/known-limitations.md](known-limitations.md)). Each entry records the
alternatives considered and the evidence. Entries are append-only; a reversed
decision gets a new entry that supersedes the old one.

<a id="d-0001"></a>
## D-0001 Primary dependency mechanism: CMake FetchContent from pinned archives (Phase 0)

- **Decision:** every third-party library is downloaded at configure time from
  its upstream release archive, verified against a SHA-256 pinned in
  `dependencies/manifest.cmake`, cached in `.deps/dl/`, and built from source by
  first-party target definitions in `cmake/deps/<name>.cmake`.
- **Alternatives:** vcpkg `x64-windows-static` (manifest mode), Conan 2,
  vendoring sources in git.
- **Rationale:** first-party target definitions give one place to force the
  static CRT, disable unused subsystems, guarantee exactly one copy of each
  building block, and apply symbol prefixing (`full.StaticLink.NoDuplicateSymbols`). The download cache
  lives inside the repository tree, so nothing is written to user-wide or
  system-wide locations, and a pre-populated `.deps/dl` builds
  offline ([docs/build.md](build.md), [docs/threat-model.md](threat-model.md)). vcpkg would add a second toolchain, a registry
  baseline, and a user-wide binary cache. Vendoring would put megabytes of
  third-party sources into git history.
- **Evidence:** `cmake --preset win-release` populated `build/win-release/_deps`
  from `.deps/dl/googletest-1.17.0.tar.gz` with hash verification.

<a id="d-0002"></a>
## D-0002 Unit-test framework: GoogleTest 1.17.0 (Phase 0)

- **Decision:** GoogleTest, registered per test case with CTest through
  `gtest_discover_tests`. Tier is a CTest label (`fast`, `full`, `extended`).
- **Alternatives:** Catch2 v3, doctest.
- **Rationale:** `GTEST_SKIP()` output is recognised by `gtest_discover_tests`
  as a skip, so skipped tests are reported as skipped, never passed
  ([docs/feature-coverage-matrix.md](feature-coverage-matrix.md)). BSD-3-Clause; used only in test binaries, never shipped.

<a id="d-0003"></a>
## D-0003 Language mode pinning on MSVC (Phase 0)

- **Decision:** C++23 builds use `/std:c++23preview`; C++26 builds use
  `/std:c++latest` (clang-cl: `-std=c++23` / `-std=c++2c`).
- **Evidence:** CMake 4.4.4 maps `CXX_STANDARD 23` to `-std:c++latest` on
  MSVC 19.51, which would make the two configurations identical. A probe
  compiled with cl 19.51 reported `_MSVC_LANG` 202302 for `/std:c++23preview`
  and 202400 for `/std:c++latest`; `/std:c++23` is rejected (D9002).

<a id="d-0004"></a>
## D-0004 Reproducible-build flags (Phase 0)

- **Decision:** MSVC `/Brepro`, `/experimental:deterministic` with `/pathmap`
  for the source and build trees, linker `/Brepro`, release PDB referenced by
  `/PDBALTPATH:%_PDB%` (no absolute path). No `__DATE__`/`__TIME__`; the build
  description contains version, compiler, standard and distribution only.
- **Evidence:** `/pathmap` without `/experimental:deterministic` produced
  warning D9007 in the first build; the flag was added.

<a id="d-0005"></a>
## D-0005 Format identification: owned signature engine instead of libmagic (Phase 1)

- **Decision:** an embedded, first-party signature table with structural
  validators and entropy measurement ([docs/formats.md](formats.md)).
- **Alternatives:** libmagic (file 5.x, BSD-2-Clause).
- **Rationale:** libmagic targets POSIX, needs a regex engine and a compiled
  `magic.mgc` database, and returns text descriptions rather than the
  structural facts (stream offsets, container layout) the planner needs.
  Identification is advisory ([docs/optimizer.md](optimizer.md)), so an owned engine that covers the
  formats with processing consequences is sufficient and smaller.

<a id="d-0006"></a>
## D-0006 DEFLATE precompression without preflate-rs (Phase 1)

- **Decision:** implement Precomp's technique natively: inflate a candidate
  stream, re-deflate it with the pinned reference zlib 1.3.1 over the
  parameter space (level, window bits, memory level, strategy), and admit the
  stream only when the re-encoded bytes match exactly. The transform
  identifier names the zlib version (pinned encoder, [docs/format/compatibility.md](format/compatibility.md)). The C++ preflate library is
  evaluated in Phase 6 as an additional, independently versioned transform.
- **Alternatives:** preflate-rs (requires a Rust toolchain, not installed), Precomp as
  a library (program-oriented, global state).
- **Consequence:** streams produced by non-zlib encoders gain nothing until a
  diff-based reconstructor is integrated (recorded L-003).

<a id="d-0007"></a>
## D-0007 GUI stack: SDL3 + Dear ImGui (docking) + ImPlot, SDL_Renderer backend (Phase 1)

- **Decision:** SDL3 3.4.16 (static) with the SDL_Renderer backend of Dear ImGui
  1.92.9-docking and ImPlot 1.0. Fonts use ImGui's built-in rasterizer; no
  FreeType.
- **Alternatives:** RmlUi + SDL3 + FreeType; Qt (excluded: static-linking
  licensing); native Win32.
- **Rationale:** SDL_Renderer picks Direct3D 11/12 or OpenGL and falls back to
  its software renderer, which satisfies the no-GPU / VM / remote-desktop
  requirement ([docs/known-limitations.md](known-limitations.md)). One framework, MIT/Zlib licensed, no runtime DLLs.
  ImPlot 1.0 requires ImGui's obsolete-function shims, so
  `IMGUI_DISABLE_OBSOLETE_FUNCTIONS` is not defined.

<a id="d-0008"></a>
## D-0008 Binary delta via Zstandard prefix referencing (Phase 1)

- **Decision:** similarity-based delta coding compresses a target stream with
  `ZSTD_CCtx_refPrefix` against a base stream already stored in the archive;
  the block records the base reference, and references are constrained to
  point to earlier blocks so chains are acyclic and depth-bounded.
- **Alternatives:** HDiffPatch, xdelta3.
- **Rationale:** reuses the core codec, no additional parser of untrusted
  patch formats, decoder is the audited Zstandard decoder.

<a id="d-0009"></a>
## D-0009 Shuffle, bit-shuffle, delta, and RLE transforms are first-party (Phase 1)

- **Decision:** implement these small, fully specified transforms natively.
- **Alternatives:** Blosc2 filters.
- **Rationale:** each is a few dozen lines with a trivially provable inverse;
  integrating Blosc2 would add its container and codec stack.

<a id="d-0010"></a>
## D-0010 Integrity primitives (Phase 1)

- **Decision:** BLAKE3-256 for file content digests and content addressing
  (at least 256 bits for deduplication, [docs/optimizer.md](optimizer.md)); XXH3-64 for structure checksums (header,
  index, block payloads) that detect accidental corruption.
- **Note:** unkeyed digests do not authenticate ([docs/threat-model.md](threat-model.md)); documented for users.

<a id="d-0011"></a>
## D-0011 Single-copy and symbol hygiene enforcement (Phase 1)

- **Decision:** every dependency exposes only its public headers through
  `packer_expose_headers`; reference zlib is built with `Z_PREFIX`; xxHash is
  header-only with `XXH_INLINE_ALL`; zstd builds its private xxHash copy under
  its own namespace; `scripts/check-duplicate-symbols.ps1` runs as the
  `full.StaticLink.NoDuplicateSymbols` test and fails on any C-linkage symbol
  defined by two libraries. A negative test proves the check detects a
  collision.
- **Evidence:** first run found lz4's bundled `xxhash.h` shadowing xxHash 0.8.3
  and libbsc's `version` file shadowing the C++ `<version>` header; both fixed by
  exposing only public headers.

<a id="d-0012"></a>
## D-0012 Format parsers are owned and minimal (Phase 1)

- **Decision:** no libarchive/libzip/minizip-ng/image/media libraries. Owned
  bounded parsers locate DEFLATE streams in ZIP, gzip, zlib, and PNG containers.
- **Rationale:** reconstruction needs raw compressed-stream offsets and bytes,
  which decoding libraries do not expose; every parser enlarges the attack
  surface ([docs/threat-model.md](threat-model.md)).

<a id="d-0013"></a>
## D-0013 Archive container design (Phase 2)

- **Decision:** own container format v1 (`.pkra`, docs/format/format-v1.md):
  header | blocks | index | redundant index copy | trailer. The index is a
  single zstd-compressed record at the end; content is addressed through
  blocks -> chunks -> streams -> entries, where streams are either stored
  (chunk ranges) or derived (inverse transform of earlier streams).
- **Rationale:** one append-only pass while writing (no seeking back except
  to rewrite the 64-byte header); chunks give deduplication and solid blocks
  without format changes; derived streams express precompression and nested
  decomposition as a DAG validated in identifier order; a redundant index copy
  survives a damaged primary. The archive identifier seeds every structure
  checksum so blocks/indexes copied from another archive are rejected.
- **Alternatives:** 7z container (no derived-stream graph, LZMA-centric
  headers), ZIP (per-file compression, no dedup/solid model), zstd seekable
  format (no metadata model).
- **Consequences:** a lost trailer makes the archive unreadable by the normal
  path; block headers duplicate their descriptors so a Phase 11 salvage tool
  can rebuild an index.

<a id="d-0014"></a>
## D-0014 Canonical encodings and fail-closed parsing (Phase 2)

- **Decision:** minimal varints only, strictly increasing section numbers and
  parameter indices, exact consumption of every length-delimited structure,
  count-versus-remaining-bytes checks before allocation, unknown optional
  data skipped, unknown mandatory data rejected as *unsupported*.
- **Rationale:** every value has exactly one encoding, which the fuzz
  targets check (decode/encode must be a fixed point); malformed input can
  neither force large allocations nor be interpreted two ways.

<a id="d-0015"></a>
## D-0015 Profile schema and migration (Phase 2)

- **Decision:** profile and settings files are JSON with an integer
  `schema_version` (currently 1). Parsing reports unknown keys as warnings and
  type errors as errors; validation against the registry rejects unknown or
  unavailable methods, unknown parameters, out-of-range values, experimental
  methods in unlabeled profiles, and contradictory policies. Migration is a
  chain of single-version upgrade steps (`kMigrations` in
  src/config/profile.cpp); version 1 is the first released schema, so the
  chain is empty and the mechanism is exercised by the newer/older-version
  rejection tests. Newer versions are refused; settings fall back to defaults
  and the unreadable file is preserved as `<name>.unreadable-N`.
- **Version 2 (Phase 5):** adds optional keys with defaults that keep
  version 1 behavior:
  - `optimization`: `weights`, `candidate_deadline_ms`,
    `min_savings_percent`, `max_concurrent_candidates`.
  - `resources`: `max_task_memory_mib`, `max_decode_memory_mib`,
    `max_dictionary_mib`.

  The 1 -> 2 step only records the upgrade
  (`fast.Optimizer.ProfileSchemaV1IsMigrated`). docs/profiles.md is the
  field reference.
- **Built-in profiles** are materialized from the registry, so each is valid
  in every distribution and only names methods the build contains.

<a id="d-0016"></a>
## D-0016 Fuzzing campaign definition (Phase 2)

- **Decision:** libFuzzer with MSVC `/fsanitize=fuzzer` + ASan (`win-fuzz`
  preset). Minimum campaign per target: 300 s wall time, 10 s per-input
  timeout, 2048 MiB RSS limit, seeded from `packer_fuzz_seedgen` output plus
  committed reproducers in `fuzz/regressions/<target>/`; passing means exit
  0 with no crash/timeout/leak/OOM artifact (`scripts/fuzz.ps1`). In addition,
  every target is linked into a replay driver that runs the seeds plus a fixed
  number of deterministic mutations in the full test tier (`full.Fuzz.*`), so
  fuzz entry points run on every build, including the sanitizer presets.
- **Note:** coverage-instrumented builds produce only fuzz executables;
  seed generation uses the ordinary build.

<a id="d-0017"></a>
## D-0017 OS API sets in the static-link allowlist (Phase 3)

- **Decision:** `api-ms-win-core-synch-l1-2-0.dll` is allowlisted by exact
  name. The static MSVC STL imports `WaitOnAddress`/`WakeByAddress*` from it
  for `std::atomic::wait` and `std::jthread` stop tokens; the API set
  resolves to `kernelbase.dll`, an operating-system component present on
  every supported Windows version. UCRT forwarders (`api-ms-win-crt-*`) stay
  rejected, so a dynamically linked C runtime is still detected
  (`full.StaticLink.VerifierRejectsDynamicCrt`).
- **Rationale:** Static-link policy ([docs/reports/static-link.md](reports/static-link.md)) allows OS-provided system libraries; listing the
  API set by name (not by wildcard) keeps every new import a visible review.

<a id="d-0018"></a>
## D-0018 Extraction safety defaults (Phase 3)

- **Decision:** extraction defaults are conservative extraction safety defaults
  ([docs/threat-model.md](threat-model.md)): unsafe names are rejected (`--names map` renames them and
  reports each change), case/normalization collisions are rejected
  (`--collisions rename` appends " (n)"), existing files make the item fail
  (`--existing skip|overwrite`), links are not created (`--links restore`
  recreates symlinks, junctions, and hard links; otherwise hard links become
  copies and symlinks are skipped with a warning), and security descriptors
  are not applied (`--restore-security`). Output never passes through an
  existing redirect: each parent directory is probed, and symlinks are
  created after all regular content. Every file is written to a temporary
  name, its BLAKE3 digest verified, then renamed into place; a mismatch
  leaves no output for that item.
- **Durability:** extraction does not call `FlushFileBuffers` per file by
  default (`--sync` opts in). The crash-consistency requirement is about
  process termination, which the temporary-name protocol already covers;
  flushing every file made a 43 MB extraction take 7.79 s instead of 0.50 s.
  Archive creation always flushes before the final rename.
- **Up-front checks:** missing decoders and per-block decode memory above
  `--memory-limit` are detected from the index before anything is written.

<a id="d-0019"></a>
## D-0019 Sparse files (Phase 3)

- **Decision:** on Windows, files with `FILE_ATTRIBUTE_SPARSE_FILE` record
  their allocated ranges (`FSCTL_QUERY_ALLOCATED_RANGES`) in the entry's
  sparse map; content is archived in full (holes compress to almost nothing).
  On extraction the file is marked sparse and sized before writing, then only
  the recorded ranges and any non-zero bytes outside them are written. The
  map is treated as untrusted: non-zero data is never dropped. Setting the
  size first matters: extending a sparse file by appending made NTFS allocate
  an extra 64 KiB cluster run.

<a id="d-0020"></a>
## D-0020 GUI architecture (Phase 3)

- **Decision:** `packer_gui_model` (src/gui/model.*) holds all GUI state and
  starts engine jobs on worker threads; results come back as closures queued
  for the interface thread (`Model::post`/`poll`), and a wake callback pushes
  an SDL user event so the idle loop (`SDL_WaitEventTimeout`) redraws only
  when something changed. Rendering (src/gui/views.cpp, main.cpp) only reads
  and edits the model. The model is unit-tested without a window
  (`fast.GuiModel.*`), and the real executable is exercised end to end by
  `fast.Gui.OffscreenSmoke` (SDL offscreen video driver + software renderer,
  create -> open -> verify -> extract, frame capture to
  `smoke-frame.bmp`).
- **Renderer:** SDL_Renderer with the platform default (Direct3D 11/12 or
  OpenGL), falling back to the software renderer when none can be created or
  with `--software-renderer`.
- **Times:** local-time display uses the C runtime (`localtime_s`), because
  `std::chrono` time zones load the system ICU DLL, which the static-link
  policy does not allow.
- **Layout:** a default dock layout (Create | Archive over Messages) is built
  when no `gui-layout.ini` exists in the configuration directory.

<a id="d-0021"></a>
## D-0021 Codec adapter rules (Phase 4)

- **Decision:** every block codec adapter (src/codecs/*.cpp) follows the same
  rules, specified per method in docs/format/methods.md:
  - The payload is the library's own raw format with no extra framing, except
    where the format lacks something the decoder must check: LZMA2 carries a
    dictionary-size property byte, and PPMd ends with the PPMd end marker so a
    wrong recorded size is detected.
  - Before allocating, the decoder compares the stream's declared resource
    needs (zstd window, Brotli WBITS, LZMA2 dictionary, bzip2 block size,
    ZPAQ model memory, libbsc header sizes) with the stored parameters, and
    rejects the block when they exceed them.
  - Where the library accepts an allocator (Brotli, liblzma, bzip2, PPMd),
    the decoder runs under `CappedAllocator` (src/codecs/alloc.hpp), limited
    to the recorded working memory.
  - Truncated input, trailing bytes, and output of the wrong size are
    corruption (`fast.Codecs/EveryCodec.*`).
  - `check_params` rejects in-range values the library cannot use (gaps such
    as `dict_log` 1..11, nice length below the match finder's minimum), so a
    profile is refused before a job starts.
  - Codecs without dictionary support reject block dependencies.
  - Encoders run single-threaded per block, so the output depends only on the
    input and the parameters.
- **Library hooks:** `libzpaq::error` throws and the adapter catches it;
  `bz_internal_error` records the failure for the calling thread. Neither
  terminates the process.
- **ZPAQ programs:** a ZPAQ block carries ZPAQL programs, and libzpaq's
  interpreter has no instruction limit, so a crafted block could hang the
  decoder. The encoder writes explicit model strings that depend only on
  the level and the block size (libzpaq's expansions, without level 5's
  input-dependent periodic models). The decoder accepts only blocks whose
  HCOMP and PCOMP are byte-identical to that model's, and compares them before
  they run. It also caps the bytes decoded before postprocessing.
  `fast.Zpaq.BlockWithAForeign*IsRejectedBeforeItRuns` patch each program into
  a self-jump. With the corresponding check removed, each test hangs until
  killed (checked in Phase 4).
- **PPMd end marker:** the LZMA SDK keeps its single-symbol encoder
  `static`, so `cmake/deps/ppmd7enc_endmark.c` compiles `Ppmd7Enc.c`
  unchanged and exports one function that encodes the end marker. The SDK
  sources are not modified.
- **libbsc:** ST7 and ST8 are not offered, because libbsc implements them only
  in its CUDA build. libbsc disables LZP only when both the hash size and the
  minimum length are 0, so the adapter passes 0 for both when `lzp_hash` is 0.
  libbsc does not promise a frozen block format, so bsc is marked
  `stable_public_format = false` and excluded from the Archive Preservation
  profile.
- **Parameters not offered:** GUI codec parameter controls are offered only where
  the linked library implements them:
  - zstd worker threads: block-level parallelism is used instead (`Threads`).
  - zstd dictionaries: the codec accepts a prefix, but training and selection
    are Phase 8.
  - Processing deadlines and execution limits for context-mixing codecs: no
    linked library implements them; job-level time budgets are Phase 5.
- **Selection until Phase 5:** one pipeline per job: the first enabled codec
  in the order zstd, lzma2, brotli, lz4, deflate, then the remaining enabled
  codecs in registry order. Before Phase 4 the list held only those five, so
  `--codec bsc|bzip2|ppmd|snappy|zpaq` silently stored every block raw;
  `full.RoundTrip.Codec.*` now requires the chosen codec to be used.
- **Algorithm manager:** the GUI edits a working copy of the selected
  profile's codec settings (enabled state and parameters); the single-codec
  override in the Create panel uses its parameters from that copy. Codecs
  this build cannot run are listed with the reason and cannot be enabled.

<a id="d-0022"></a>
## D-0022 Adaptive optimizer (Phase 5)

- **Decision:** each solid block's representation is chosen by
  `optimize_block` (src/engine/optimizer.cpp) in ten evaluation stages,
  documented in [docs/optimizer.md](optimizer.md). The default `choose_pipeline` of
  D-0021 is removed.
- **Selection is reproducible:**
  - Sizes are measured; times come from a static single-thread throughput
    table per codec and level (`modeled_speed`).
  - Measured times would make the choice depend on machine load and thread
    count. Deterministic archives (D-0013) must be identical for any thread
    count and any `max_concurrent_candidates`.
  - Wall-clock deadlines only reduce the number of candidates tried, and they
    are ignored in deterministic mode.
- **Objectives** are soft preferences: seven cost models cover the ten
  optimization objectives (mapped in [docs/optimizer.md](optimizer.md)). Budgets and
  limits are hard constraints:
  - decoder memory, dictionary size, task memory, and total memory;
  - temporary storage;
  - the hard time limit and a required size target;
  - minimum savings.

  Hard limits filter candidates or fail the job before commit; they are never
  weighed against the objective.
- **Bounded worst case:** a codec is chosen only when its stored cost
  (payload + block header + both descriptors) is below storing the block
  raw. Before this rule the optimizer compared payload with raw size, so
  blocks of a few hundred bytes could gain a codec whose larger descriptor
  outweighed its savings. This was found while documenting the bound; the
  test `fast.Optimizer.CodecIsChosenOnlyWhenItsStoredCostBeatsStoringRaw`
  failed before the fix. The resulting bound is checked by
  `fast.Optimizer.BoundedWorstCaseOverhead`.
- **Format rules:** the first rule that forces a choice (`store` or
  `codec:<key>`) routes a stream to its own lane, so its blocks hold only
  matching content. Rules with `auto` or `no_transforms` keep automatic
  selection. `route_for` is shared by creation and estimation, so the
  planner's rule test shows the lane creation will use.
- **Content lanes:** with `solid.group_by_type`, text, executables,
  already-compressed data, and other binary data fill separate solid
  blocks. Incompressible lanes are then stored after a 64 KiB LZ4 probe,
  without trying every codec.
- **Rejected:** a global per-job codec trial on the first block. Content
  differs across blocks, and a per-block decision costs one sample
  compression per candidate, bounded by `max_candidates` and the deadlines.

<a id="d-0023"></a>
## D-0023 Estimation subsystem (Phase 5)

- **Decision:** `packer analyze` and the GUI strategy planner share
  `analyze_inputs` (src/engine/analyze.cpp).
- **Sizes:** each profile's lanes are formed as creation forms them. Real
  blocks, or evenly spaced parts of them, are compressed by the real optimizer
  within a sample budget (default 32 MiB per profile). A lane that fits the
  budget is estimated exactly.
- **Ranges:** derived from the spread of the samples, with a finite-population
  correction, and at least +-2%. Lanes without samples use format heuristics
  with +-50% and are labeled heuristic.
- **Overhead:** the archive's fixed overhead is modeled from the header,
  trailer, and a model index encoded with the real index encoder.
- **Time:** measured sample times are scaled to real block sizes by the
  optimizer's stage model (candidates sampled on 1 MiB, the best compressed
  in full, the chosen decoded), then divided across the job's parallelism.
  Reading time is added from the measured read rate and per-file open cost.
- **Not used yet:** historical benchmark statistics. The benchmark suite that
  records them is Phase 12 (L-012).
- **Uncertainty:** every estimate carries:
  - its basis text;
  - a confidence (high: exact or broad real-size coverage; medium: all lanes
    measured; low: heuristics);
  - a target-feasibility verdict;
  - `"guarantee": false` in JSON.

  Measured and heuristic lanes are labeled separately ([docs/optimizer.md](optimizer.md)).
- **Validation:** on build/win-release/_deps (159 MB, 6,752 files, 32 MiB
  budget) the actual archive fell inside the estimated range for Quick,
  Balanced, and Maximum. `fast.Analyze.SampledEstimateRangeContainsTheActualArchive`
  checks the same property on a mixed corpus.

<a id="d-0024"></a>
## D-0024 Self-test known answers (Phase 5)

- **Decision:** `packer selftest` (and Help > Self-test in the GUI) checks:
  - the hash functions against published vectors;
  - each compiled codec by decoding an embedded vector
    (src/engine/selftest_vectors.inc) to a fixed 4 KiB plaintext;
  - round trips at default, minimum, and maximum levels;
  - a create/verify/extract cycle in a temporary folder.
- **Vectors:** generated once per codec method version by
  `packer_testtool kat`. Existing entries are never regenerated.
  - A codec library update that changes its encoder output does not fail the
    test: only decoding is checked against the vector, and round trips cover
    encoding.
  - A decoder change that alters output fails it, which protects archives
    already written.
- **Transforms** that are not compiled are reported as skipped with the
  reason, never as passing ([docs/cli.md](cli.md)).

<a id="d-0025"></a>
## D-0025 GUI working settings and profile manager (Phase 5)

- **Decision:** the GUI edits a working copy of the selected profile. The
  copy covers:
  - codec settings;
  - single-codec override;
  - resources;
  - objective and priorities;
  - solid blocks;
  - format rules.

  Every panel (Create, Algorithms, Resources, Strategy planner) edits the same
  copy, and `effective_profile` applies it to jobs. The working copy is
  discarded when another profile is selected.
- **Saving:** "Save working settings as" writes a user profile and
  selects it; built-in profiles are never modified.
- **Staleness:** the planner keys its last analysis by the inputs, the
  effective profile JSON, the compared profiles, and the sample budget. Any
  change marks the analysis stale, and "Approve and create" is disabled
  until it is re-run.
- **Strategy overrides:** a per-format override is a leading format rule
  `type:<format>`, so overrides are ordinary rules that the CLI and saved
  profiles understand.
- **CLI parity:** `profiles diff|rename|delete` give the CLI the GUI's
  profile operations. Rename and delete act on user profile files only,
  found by the name inside each file.

<a id="d-0026"></a>
## D-0026 Block filters (Phase 6a)

- **Decision:** ten block filters, registry kind `filter`, ids
  `0x0040`-`0x0049`: delta, delta-of-delta, byte shuffle, bit shuffle, RLE,
  and branch converters for x86, ARM, ARM Thumb, ARM64, and RISC-V.
  Bitstreams: docs/format/methods.md "Block filters".
- **Implementations:** the branch converters and delta come from the LZMA
  SDK 25.01 (`Bra.c`, `Bra86.c`, `Delta.c`), already vendored for PPMd and
  public domain. They are called once per block with start offset 0, so
  they produce the xz/7z filter bytes; the agreement with xz 5.8.1's
  independent converters is tested. liblzma's converters are not used
  directly because it exposes them only inside its filter chains (the
  `lzma_bcj_*_encode` helpers in 5.8.1 cover x86, ARM64, and RISC-V only).
  Shuffles, delta-of-delta, and RLE are native (D-0009).
- **Stability:** delta and the branch converters are `stable_public_format`
  (the xz/7z definitions); the native filters are not, so a preservation
  profile may enable only the public ones (the built-in Archive
  Preservation profile keeps transformations off).
- **Selection:** optimizer stage 6 (docs/optimizer.md "Block filters"). The
  sample decides; heuristics only limit which filters are tried (at most
  three per block) so that blocks without structure pay no sampling cost.
- **Identification:** 32-bit ARM now recommends `bcj-armthumb` before
  `bcj-arm` (PE `0x01c4` is Thumb-2, and most ELF ARM code is Thumb-2), and
  RISC-V ELF recommends `bcj-riscv`. Since 0.10.0 `bcj-arm` comes first for an ELF
  executable whose entry point is even, which is in ARM code ([D-0117](#d-0117)).
- **Known answers:** self-test vectors for the filters are appended to
  `selftest_vectors.inc` (filter output stored behind `store`).
  Regenerating the table reproduced every existing codec entry byte for byte
  before the new entries were appended.
- **Fuzzing:** the codec target's method list appends the filters after the
  codecs, so the codec index of every existing seed is unchanged.

<a id="d-0027"></a>
## D-0027 Stream transforms and DEFLATE reconstruction (Phase 6b)

- **Decision:** derived streams (format-v1.md kind 1) carry stream
  transforms. The first is `deflate-rebuild` (`0x0080` v1): DEFLATE bodies
  in gzip, ZIP, PNG, and zlib data are replaced by their decompressed data
  when the pinned zlib 1.3.1 re-encodes it bit-exactly. Bitstream:
  docs/format/methods.md "Stream transforms"; selection: docs/optimizer.md
  "Stream transforms".
- **Pinned encoder ([docs/format/compatibility.md](format/compatibility.md)):** version 1 is zlib 1.3.1, vendored and
  linked statically with prefixed symbols. `fast.DeflateRebuild.PinnedEncoderMatchesReferenceZlib`
  compares its output with an independent zlib 1.3.1 build (Python's) on
  eleven settings, and `packer selftest` decodes a stored known-answer vector
  (`selftest_transform_vectors.inc`, two gzip members at levels 9 and 1) and
  checks that the forward transform derives the stored table again.
- **Representation:** two parts (residual, inflated) and a table of
  settings and segments, so one derived stream covers every body in a file
  and the inflated data of all bodies sits in one stream for the block
  optimizer. Segments carry PNG image data split over IDAT chunks without
  copying the container bytes into the table.
- **Safety:** the inverse is run and compared before a derived stream is
  written, the reader checks the output digest, the expansion of the
  forward transform is bounded, and the inverse validates every field before
  use. The `transform` fuzz target covers the inverse on arbitrary
  parameters and parts and the forward-then-inverse round trip on arbitrary
  input; its seeds include all four container kinds, and the archive target
  has a seed with a derived stream.
- **Not applied blindly to everything:** profiles enable it (Balanced,
  Maximum, Extreme, Custom), format rules (`store`, `no_transforms`) exclude
  files, and streams outside 64 B-256 MiB are skipped. It is applied
  whenever it reproduces a stream; there is no per-stream benefit test
  (L-014). Measured with `packer create` on a corpus built like the one in
  `fast.DeflateRebuildArchive.TransformedFilesExtractAndVerifyBitExactly`
  (gzip, PNG with a zTXt chunk, ZIP, and text, all holding the same
  8-word synthetic text: 169,263 bytes): Maximum stores 27,147 bytes with
  the transform and 115,391 without; Balanced stores 119,728 with and
  119,341 without, because zstd level 9 does not find the repeats between
  the inflated copies of that low-entropy text. On the concatenated text
  alone (857,617 bytes) zstd level 3 gives 42,228 bytes, level 9 116,852,
  level 19 25,204, and xz 24,168.
  On mixed real files (a ZIP of documents, a PNG, a gzip of a 100 KiB Markdown specification, and
  text) Balanced stored 239,205 bytes with the transform and 315,281 without.
- **Alternatives:** preflate-rs needs a Rust toolchain (`D-0006`); C++ preflate
  (diff-based reconstruction for other encoders) is evaluated in Phase 6d.
  Recompressing bzip2, xz, and zstd streams is not implemented (L-015).

<a id="d-0028"></a>
## D-0028 Brunsli JPEG repacking (Phase 6c)

- **Decision:** `jpeg-brunsli` (`0x0082` v1) stores JPEG files as Brunsli
  streams; the inverse is Brunsli's decoder. Bitstream:
  docs/format/methods.md "jpeg-brunsli".
- **Dependency:** Brunsli (MIT, `LICENSE` read from the archive), built from
  `c/common`, `c/dec`, `c/enc` against the project's brotli 1.2.0 and linked
  statically; the export header upstream generates with CMake is replaced by
  an empty-macro header for the static build. Pinned to commit
  `c18b9625ef045b0b89ebb4439ae2339e2160df71` (2026-09-10) instead of the only
  release, v0.1 (2020): the 115 commits after it include decoder hardening
  (metadata size limit, rejection of malformed header fields, a fallback-copy
  fix). The archive is a GitHub commit archive pinned by SHA-256 like every
  other dependency.
- **Pinned decoder ([docs/format/compatibility.md](format/compatibility.md)):** the JPEG writer in Brunsli's decoder
  re-creates the entropy-coded data, so method version 1 is bound to this
  commit (`pinned_encoder` in the registry). `packer selftest` decodes a stored
  vector (tests/data/jpeg/optimized.jpg, 1,770 bytes -> 1,470-byte Brunsli
  stream) and checks that encoding derives the same stream; the deflate-rebuild
  entry was reproduced byte for byte when the table was regenerated.
- **Resource safety:** Brunsli sizes its coefficient arrays from the image
  geometry alone (up to 65535 x 65535 with 15x15 sampling and four
  components: about 34 GB). Both directions read the geometry first (JPEG SOF,
  Brunsli header) and refuse more than 512 MiB of coefficients; library
  exceptions are caught. The `transform` fuzz target covers the inverse on
  arbitrary input and the forward-then-inverse round trip, with JPEG seeds;
  the archive target has a seed with a Brunsli derived stream.
- **Measured:** the eight synthetic fixtures (tests/data/jpeg, generated by
  scripts/gen-test-jpegs.py with Pillow 12.3.0: baseline 4:4:4, 4:2:0 with
  partial MCUs, grayscale, progressive, optimized tables, restart markers,
  Exif and comment, CMYK) all repack smaller and rebuild exactly. Five JPEG
  photos from the Windows installation (3,355,637 bytes; not committed) were
  stored by Balanced in 2,637,148 bytes with the transform and 3,357,171
  without (78.6% vs 100.05%), and extracted bit-exactly.
- **Not a stable public format:** Brunsli has no ratified specification, so
  preservation profiles may not enable it (L-016).

<a id="d-0029"></a>
## D-0029 JPEG XL lossless JPEG transcoding not integrated (Phase 6c)

- **Evaluated:** libjxl v0.13.0 (released 2026-11-11), BSD-3-Clause with
  Google's royalty-free patent grant (`PATENTS`). Its JPEG reconstruction
  produces ISO/IEC 18181 files, a standardized format, which would let
  preservation profiles repack JPEG. Upstream publishes static Windows x64
  builds (8,196,177-byte 7z), so a static link is feasible.
- **Decision:** not integrated in Phase 6. Lossless JPEG transcoding needs the
  libjxl encoder and decoder plus highway (SIMD dispatch) and a
  color-management library (skcms or lcms2) on top of brotli; the repository
  is 40 MB with ten submodules. Brunsli, already integrated (D-0028), gives
  lossless JPEG repacking (21.4% smaller on the measured photos) with one
  small dependency; libjxl's ratio on the same files was not measured. The
  latest release is also eight days old.
- **Registry:** `jpeg-jxl` (`0x0083`) is listed as not compiled with this
  reason, so `packer transforms`, the self-test, and the GUI show it as
  unavailable rather than hiding it.
- **Revisit when:** a preservation profile needs JPEG repacking (L-016).

<a id="d-0030"></a>
## D-0030 Diff-based DEFLATE reconstruction (preflate) not integrated (Phase 6d)

- **Question:** should DEFLATE streams that zlib 1.3.1 does not reproduce
  exactly (L-003) be reconstructed from a prediction plus corrections, as
  preflate does?
- **Measured need:** of the two PNG files shipped in `C:\Windows\Web\Screen`
  on the build host, `deflate-rebuild` rebuilt one (img103.png, 3,364,840
  compressed bytes) and could not rebuild the other (img101.png). For
  img101.png, Python's independent zlib 1.3.1 at level 9, memLevel 9,
  filtered strategy matches the first 1,491,681 of its 1,497,710 body bytes;
  only the last 6,029 differ, so the encoder was zlib-like with a different
  ending. A diff-based method would cover such near misses; exact matching
  cannot. The failed attempt also cost 6.97 s of `create` time for that file
  (one near-complete re-encode at level 9; L-017).
- **Candidates:** preflate (C++, Apache-2.0): last pushed 2018-09-29, no tags
  or releases, no upstream fuzzing; its inverse runs preflate's own DEFLATE
  re-implementation, which would become a pinned encoder ([docs/format/compatibility.md](format/compatibility.md)) of
  unmaintained code parsing untrusted correction data. preflate-rs (Rust,
  maintained and fuzzed upstream) needs a Rust toolchain, which is not
  installed (`D-0006`).
- **Decision:** not integrated. An unmaintained, unfuzzed parser in the
  extraction path conflicts with the untrusted-input threat model ([docs/threat-model.md](threat-model.md)), and the measured loss is the
  generic compression of streams that are already compressed (they are
  stored as they are, never incorrectly). The registry keeps `preflate`
  (`0x0081`) as not compiled with its reason.
- **Revisit when:** a Rust toolchain is approved (`D-0006`): preflate-rs is the
  candidate, with the round-trip, known-answer, and fuzz requirements of
  D-0027.

<a id="d-0031"></a>
## D-0031 GUI Transformation manager (Phase 6e)

- **Question:** how does the GUI make reversible transformations selectable in the GUI
  ([docs/user-manual.md](user-manual.md)) without a second source of truth beside profiles?
- **Decision:** a Transformations panel edits the same working copy of the
  selected profile as the other panels (D-0025). It lists every block filter
  and stream transform in the registry, unavailable ones included, with
  kind, applicability, constraints (whole-stream memory, pinned encoder,
  stable public format, untrusted-input safety), status, library, and
  license. A filter is a profile `codecs` entry of kind filter and a stream
  transform is a `transforms` entry; `effective_profile` applies both, so a
  saved profile carries the selection and the CLI sees the same keys
  (`--set transforms.<key>=false`).
- **Rules shown, not hidden:** a transformation cannot be enabled when it is
  unavailable in this build (with the registry's reason), when a
  preservation profile is selected and it is not a stable public format, or
  when it is experimental and the profile is not. An enabled one is marked
  as having no effect when the Create panel forces a single codec (which
  runs without filters) or, for RLE, when none of bzip2, bsc, or ppmd is
  enabled.
- **Transformation coverage list:** a coverage table names the method behind each
  requested transformation, or why none is available (preflate D-0030,
  JPEG XL D-0029, MP3 L-005; structural decomposition and nested archives in
  Phase 7, binary delta in Phase 8, format-aware text processing not
  implemented).
- **Evidence:** `fast.GuiModel.TransformationManagerEditsFiltersAndStreamTransforms`
  (edits reach the created archive, blockers, inactive states, preservation,
  coverage names only registry methods), `fast.Gui.OffscreenSmoke`
  (smoke-transforms.bmp).

<a id="d-0032"></a>
## D-0032 Transformation graph and decomposition limits (Phase 7a)

- **Question:** how are nested transformations ([docs/optimizer.md](optimizer.md)) kept
  reversible and bounded on both sides?
- **Graph:** the format already stores a DAG: a derived stream names its
  method and version and lists earlier streams as inputs (nesting <= 32).
  `archive::StreamGraph` makes it explicit for readers: built after index
  validation, it rejects missing inputs, cycles (by depth-first search, not
  only by identifier order), and excess nesting; gives the reconstruction
  order; and accounts for each derived stream's peak memory and inverse
  output. `ArchiveReader` refuses a reconstruction exceeding
  `max_whole_stream` (2 GiB) or `max_reconstruction_bytes` (8 GiB) before
  decoding anything. Shared inputs are counted once per use, so an index
  that reuses one expensive stream many times is refused rather than
  decoded repeatedly.
- **Limits (profile schema 3, `resources`):** `max_nesting_depth` (default
  8, 0-16; 0 turns stream transforms off), `max_expansion_ratio` (default 64,
  1-1024; all parts of an item's decomposition against the item's size),
  `max_expanded_mib` (default 1024, 16-2048; the item plus its parts), and
  `item_deadline_seconds` (default 60, 0-86400; no new transform attempted
  on an item after it, ignored in deterministic mode). The 2048 MiB ceiling
  keeps every archive this build writes within a default reader's 2 GiB,
  because a stream's peak memory never exceeds the sum of its own size and
  its parts' sizes. A limit reached stores the affected part as it is
  (falling back to the simpler verified representation).
- **Change from Phase 6:** the fixed expansion rule (16 x size, at least
  64 MiB, at most 1 GiB) is replaced by the profile budget. A stream whose
  inflated data exceeds 64 times its size is no longer transformed by
  default; such streams are already small, so the absolute loss is small,
  and the ratio is configurable.
- **Evidence:** `fast.StreamGraph.*` (4), `fast.DeflateRebuildArchive.ReconstructionIsRefusedBeforeExceedingReaderLimits`,
  `fast.DeflateRebuildArchive.DecompositionLimitsBoundTheTransform`,
  `fast.Profiles.DecompositionLimitsMigrateRoundTripAndAreBounded`.

<a id="d-0033"></a>
## D-0033 Container decomposition and recursive transformation (Phase 7b)

- **Question:** how does Packer process nested content (archives
  in archives, ZIP-based documents, compressed containers) without
  depending on a container parser to read archives back?
- **Decision:** one public transform, `container-split` (`0x0086` v1), cuts
  a stream into a skeleton and separated pieces; its inverse only
  interleaves them using the gaps in its parameters (docs/format/methods.md).
  The parsers that find the pieces (TAR headers, the ZIP central directory,
  sub-stream boundaries reported by `deflate-rebuild`) run only when
  writing. Decomposition is recursive: every part is offered transforms
  again, one level deeper, so a DOCX image is reached as
  `deflate-rebuild` (inflate the entries) -> `container-split` (separate the
  image's inflated data) -> `jpeg-brunsli`, and a ZIP stored inside a ZIP is
  split at both levels.
- **Rules:** pieces are separated only when identification recommends a
  transformation for them, so containers of plain data are archived exactly
  as in Phase 6; a transform's first part (residual or skeleton) is offered
  only a transform its parent names, which stops `deflate-rebuild` residuals
  and skeletons from being re-offered the transform that produced them;
  splitting is skipped when the depth limit leaves no level for the pieces.
  The D-0032 limits (depth, budget over all levels, item deadline) bound the
  descent; reaching one stores the part as it is.
- **Alternatives:** per-format container transforms (a "zip-entries"
  method that re-creates ZIP headers) were rejected: they would put a ZIP
  writer into the format and every reader, while the skeleton already holds
  those bytes exactly. Full TAR/ZIP member extraction into archive entries
  was rejected for the same reason and because the original file must be
  restored bit-exactly. Formats left as they are: L-018.
- **Evidence:** `fast.ContainerSplit.*` (6), `fast.Decomposition.*` (9:
  DOCX-like chain to depth 3, tar.gz, stored-entry ZIP with skeleton
  rebuild, ZIP in ZIP, plain containers unchanged, depth limit, budget,
  determinism with 1 vs 4 threads, analyze estimate within 20 bytes of the
  archive), self-test known-answer vector `container-split`,
  `fast.GuiModel.NestedDecompositionIsReportedAndShownInTheArchive`,
  `full.Cli.InspectTree`; fuzz campaigns (Phase 7, 300 s): transform 8,371
  executions, archive 146,003 (nested-chain seed), no artifacts.
- **Measurement (recursive decomposition):** archive bytes with recursion /
  without container-split / without stream transforms, all verified:

  | Sample (input bytes) | Balanced | Maximum |
  |---|---|---|
  | 6 OOXML templates bundled with an editor extension (183,609) | 75,411 / 75,302 / 84,280 | 67,583 / 67,215 / 82,709 |
  | 3 ODF documents, WavPack manuals (234,495) | 208,346 / 207,695 / 235,855 | 183,570 / 185,362 / 235,855 |
  | 7 Android SDK and JDK JARs (592,701) | 469,626 / 469,624 / 499,007 | 434,253 / 434,253 / 469,938 |
  | 4 GitHub release .tar.gz (1,926,173) | 1,927,731 in every mode | 1,927,731 in every mode |

  Recursion reaches nested images (OOXML thumbnails through three levels,
  ODF pictures through two) and gains 1.0% on ODF under Maximum; it loses
  0.1-0.5% where the separated image already compresses well, because
  the extra streams' index entries outweigh the block savings (L-014).
  Only one JAR and no GitHub tarball has DEFLATE streams zlib 1.3.1
  reproduces (L-003), so recursion has nothing to open there. Decision:
  keep recursion on in the transforming profiles (it is bounded, exact,
  and gains where nested content is large), and leave the benefit model
  to Phase 10.

<a id="d-0034"></a>
## D-0034 Chunk-level deduplication (Phase 8a)

- **Question:** how does Packer store repeated content once ([docs/optimizer.md](optimizer.md):
  whole-file, fixed-block, content-defined/FastCDC chunking, cryptographic
  addressing, duplicate embedded resources, cross-document redundancy)
  without fragmenting the solid blocks the codecs depend on, and with which
  chunk size?
- **Decision:** two mechanisms, both expressed with existing format
  structures (format-v1.md "Deduplication"; docs/optimizer.md
  "Deduplication"):
  - **Shared streams:** a stream with the size and BLAKE3-256 digest of an
    earlier one is not stored again. Entries, alternate streams, and
    decomposition parts reference the same stream, so a duplicate document
    shares its derived stream and an image embedded in several documents is
    transformed once. A file as large as an earlier stream is hashed before
    anything is written, so a duplicate adds no bytes to any block.
  - **Repeat runs:** with `fastcdc` (default) or `fixed` chunking each
    stream is cut into content chunks that are only hashed. New bytes go to
    the lane's open block as without deduplication (one archive chunk per
    stream per block). A run of consecutive content chunks whose digests the
    scope holds, found contiguously in one earlier archive chunk, becomes one
    chunk descriptor over those block bytes (descriptors may overlap). A
    repeat in the same open block that every enabled codec reaches is left
    to the codec (not in the `compressed` or a `store` lane, not
    high-entropy bytes the optimizer may store without trying a codec).
  - Scopes `archive`, `group` (per lane, so a group's streams need only its
    blocks), and `file`. Equality is decided by BLAKE3-256 only; the gear
    fingerprint only places boundaries. Default average chunk: 8 KiB
    (chunks of 2-32 KiB) in every builtin profile that chunks; Quick and
    Fast Extraction use whole-file deduplication.
  - `analyze` applies the same chunking to its samples, against each sample
    block and the earlier samples in the scope, in archive order, and adds
    the extra chunk descriptors to the index model (L-012 for what it cannot
    see).
- **Alternatives:**
  - One archive chunk per content chunk (implemented first and measured):
    every stream, repeated or not, paid one descriptor of about 40 bytes
    per content chunk in both index copies. Balanced at 16 KiB: snapshots
    414,090 bytes (no deduplication: 410,025), sources 29,991,271 (no
    deduplication: 29,840,706). Replaced by repeat runs: 408,214 and
    29,492,565.
  - Referencing every in-block repeat under profiles whose codecs all match
    far back: Maximum stores the binaries corpus, one 64 MiB block that
    LZMA2 matches across, in 4,613,836 bytes at 64 KiB chunks against
    4,604,859 without deduplication. The codec-reach rule (Maximum: 4 MiB,
    Brotli's default window) leaves closer repeats to the codecs; on these
    corpora it changed no archive (their in-block repeats are identical
    files, shared as streams, or further apart), and
    `fast.Dedup.InBlockRepeatsTheCodecReachesAreLeftToIt` shows it at work.
  - Hashes (deduplication evaluation): XXH3-64 is 2.4-6.7x faster than BLAKE3
    on the same chunks (below) but is not a content address (64 bits, not
    collision resistant; deduplication requires at least 256 bits or byte
    comparison); it stays the structure checksum (D-0010). BLAKE3-256 hashes
    8 KiB chunks at 2,400-2,700 MiB/s on one thread, far above the codecs'
    speed, so create time does not show it.
  - FastCDC implementations: technique implemented natively
    (docs/dependency-audit.md). Two loops per chunk (harder condition before
    the average, easier after) instead of selecting the mask per byte made
    chunking 2.0-2.4x faster with identical boundaries (below).
  - Binary delta libraries (HDiffPatch, xdelta3): D-0008; delta coding is
    Phase 8c.
- **Evidence:** `fast.Chunking.*` (3: boundaries independent of feeding,
  sizes within bounds, resynchronization after an insertion vs fixed),
  `fast.Dedup.*` (8: identical files share one stream, shifted content
  stored once with FastCDC and not with fixed chunks, analyze estimate of
  repeats between lanes within 3%, file and group scopes, duplicate
  documents and embedded resources, in-block repeats left to a codec that
  reaches them, output independent of threads), `fast.DedupProfile.*` (2),
  `fast.Decomposition.AnalyzeEstimatesTheDecomposedArchive` (repeats
  between lanes, within 512 bytes), `fast.Decomposition.NestedArchivesAreDeterministic`
  (the shared JPEG is decomposed once).
- **Throughput** (scratchpad microbenchmark linked against the release
  engine library, 256 MiB of pseudo-random bytes, one thread, Intel Core
  i5-1135G7 laptop; absolute speeds vary by about 30% between runs with the
  CPU's boost state, so comparisons are from the same run):

  | Operation | 4 KiB | 8 KiB | 16 KiB | 64 KiB |
  |---|---|---|---|---|
  | BLAKE3-256 per chunk (MiB/s) | 1,569 | 2,413 | 3,827 | 4,175 |
  | XXH3-64 per chunk (MiB/s) | 10,532 | 9,555 | 9,699 | 10,068 |
  | FastCDC, mask per byte (first version, MiB/s) | | 864-906 | 745-1,088 | 956-995 |
  | FastCDC, two loops (MiB/s) | | 1,726-2,090 | 2,020-2,190 | 2,019-2,136 |

  Chunk counts were identical for both loops (28,840, 14,389, and 3,587
  over the 256 MiB; mean 9,308, 18,657, and 74,857 bytes, about 1.14x the
  average).
- **Measurement (combined deduplication result):** archive bytes
  from `packer create --deterministic`, every archive verified (`packer
  verify` exit 0); three corpora assembled from this project's tree:
  snapshots (2,683,878 bytes, 262 files: two revisions of its docs, src,
  and tests, 119 and 143 files), binaries (47,016,960 bytes: the 12
  statically linked executables of a release build, which share library
  code), sources (118,425,306 bytes, 5,985 files: the 19 dependency source
  trees).

  | Corpus, profile | Off | Whole-file | Fixed 64 KiB | FastCDC 8 KiB (default) | 16 KiB | 32 KiB | 64 KiB | 256 KiB |
  |---|---|---|---|---|---|---|---|---|
  | snapshots, Balanced | 410,025 | 407,305 | 407,287 | 408,907 | 408,214 | 407,292 | 407,287 | 407,285 |
  | binaries, Balanced | 11,543,033 | 11,543,033 | 11,543,037 | **8,673,708** (-24.9%) | 9,006,106 | 9,406,568 | 10,855,764 | 11,543,033 |
  | sources, Balanced | 29,840,706 | 29,830,427 | 29,376,163 | 29,379,619 (-1.5%) | 29,492,565 | 29,647,181 | 29,726,678 | 29,830,427 |
  | snapshots, Maximum | 363,808 | 361,570 | | 361,570 | | | 361,568 | |
  | binaries, Maximum | 4,604,859 | 4,604,859 | | 4,600,431 (-0.1%) | 4,605,412 | | 4,613,836 | |
  | sources, Maximum | 25,921,331 | 25,778,699 | | 25,739,648 (-0.7%) | | | | |

  Balanced create time at the default is within the run-to-run variation of
  no deduplication (binaries 2.0 s vs 3.2 s, sources 38 s vs 36 s; times on
  this laptop vary by about 30% between runs). Balanced's zstd level 9 matches only within
  its window (the blocks are 32 MiB), so the binaries' shared library code
  is found only by deduplication; Maximum's LZMA2 dictionary covers the
  whole 47 MB block, and deduplication adds little there, as documented in
  [docs/optimizer.md](optimizer.md). Small chunks find more: 8 KiB is best or within 0.4% of the best
  in every row (snapshots under Balanced lose 1.6 KB against whole-file
  matching, because Balanced also enables LZ4 and so references even the
  repeats zstd would have matched), and its index (L-019) covers 8 GiB of
  distinct data with the default memory budget. `analyze` (Balanced,
  default sample budget) estimated snapshots at 407,266-410,252 (actual
  408,907) and sources at 22,656,817-34,037,529 (actual 29,379,619); for
  binaries it sampled 28.6% in one block and estimated 11,145,251-17,105,680
  against 8,673,708 actual: most repeats are of content outside the sample
  (L-012), and without deduplication the same single-sample range
  (12,360,999-18,979,002) also misses the actual 11,543,033 bytes.

<a id="d-0035"></a>
## D-0035 Shared dictionaries (Phase 8b)

- **Question:** how does Packer use shared dictionaries ([docs/optimizer.md](optimizer.md),
  evaluating Zstandard dictionary-training facilities",
  configurable dictionary size and training effort) when every block is
  already a solid block of at least 1 MiB, and when does a dictionary pay
  for its own stored bytes ([docs/optimizer.md](optimizer.md): costs are not additive where
  streams share dictionaries)?
- **Decision** (docs/optimizer.md "Shared dictionaries"):
  - A lane's dictionary is trained from its first block with zstd's ZDICT
    trainers on a worker thread while the next block fills (k=200, d=8,
    single-threaded: `training_effort` 1 FastCover at acceleration 10, 2
    FastCover at acceleration 1, 3 COVER for text, FastCover otherwise), on
    at most `min(32 x size, 8 MiB)` bytes cut at stream boundaries. Only the
    raw content is kept (ZDICT's header and entropy tables are dropped):
    zstd version 1 already reads one dependency as a raw-content prefix and
    lz4 its last 64 KiB, so the format is unchanged except that it now says
    which blocks may have dependencies (one, lone dictionary codec) and
    bounds dependency chains at depth 16 (format-v1.md Section 9 rule 5).
  - Before each later block of the lane, the lane's dictionary-capable
    candidates compress the block's first MiB and first 2 MiB with and
    without the dictionary; the second MiB's savings are extrapolated over
    the rest of the block. The dictionary is stored, in a block of its own
    sealed just before that block, once the accumulated savings reach its
    cost (compressed size plus header and descriptors); after eight blocks
    that do not, it is dropped. The first block that could use it decides
    nothing alone unless its savings already cover the cost, which bounds
    the loss when the lane ends early (ski rental).
  - In a lane with a stored dictionary the optimizer tries each kept zstd or
    lz4 candidate also with the dictionary and keeps whichever measures
    smaller including the dependency in the block descriptor; the block
    then lists the dictionary stream as its one dependency.
  - Lanes need analysis depth >= 1 (dictionary candidates are chosen only by
    measurement) and a dictionary-capable candidate; `store` and
    `compressed` lanes never train.
- **Evaluation of the training facilities** (scratchpad benchmark linked
  against the build's zstd 1.5.7 and lz4: files of a corpus concatenated in
  path order and cut into blocks; block 0 trains a 112 KiB dictionary,
  blocks 1.. are compressed without and with it; zstd level 9, lz4 level 1;
  Intel Core i5-1135G7):

  | Dictionary (sources corpus, 40 blocks of 1 MiB) | Training | Content | Compressed | zstd, blocks 1-40 | lz4, blocks 1-40 |
  |---|---|---|---|---|---|
  | none | | | | 12,061,074 | 18,350,861 |
  | last 112 KiB of block 0 | | 114,688 | 8,038 | 12,050,325 | 18,350,215 |
  | FastCover, fixed k/d | 0.03 s | 32,738 | 11,763 | 12,024,932 | 18,343,402 |
  | FastCover, k/d search | 0.32 s | 27,139 | 12,267 | 12,022,993 | 18,343,254 |
  | COVER, fixed k/d | 0.94 s | 114,526 | 36,912 | 11,993,948 | 18,342,564 |
  | COVER, k/d search | 2.00 s | 114,527 | 30,648 | 11,997,853 | 18,343,199 |

  On the snapshots corpus (2 blocks of 1 MiB after block 0) COVER saved
  44,769 bytes of zstd output (401,496 to 356,727) for a dictionary of
  48,342 compressed bytes; at 16 and 32 KiB FastCover dictionaries saved
  7,144 and 13,311 bytes for 7,024 and 13,560. ZDICT's full dictionaries
  (entropy tables, `ZSTD_CCtx_refCDict`) compressed the same blocks within
  0.002% of the raw-content prefix (12,025,084 vs 12,024,932 bytes; 1 MiB
  inputs build their own tables), so the format-compatible raw prefix loses
  nothing. Training time on 3.5 MiB: FastCover 0.50 s, its search 2.34 s,
  COVER 3.81 s, COVER's search 19.03 s; inside `create` COVER took 86.50 s on
  the 3,169,776-byte sample of the sources' binary lane where FastCover took
  0.04 s, so COVER is used only for text at effort 3. FastCover's parameter
  search returned much smaller dictionaries (13-27 KB of 112 KiB) that saved
  less, and is not used. lz4 gains at most 0.05%: its dictionary is the
  last 64 KiB and its matches are short.
- **Measurement** (`create --deterministic` with `dictionaries.enabled` true
  and false, each archive verified; the D-0034 corpora and `logs`, 40
  generated files of 1.2 MiB naming entries of one vocabulary of 3,000
  random 32-character identifiers):

  | Corpus | Profile | Dictionaries on | Off | Change | Decision (per lane) |
  |---|---|---|---|---|---|
  | logs | Balanced | 4,882,726 | 4,882,726 | 0 | 47,481 B estimated over the 1 later block < cost 62,282 B |
  | logs | Fast Extraction | 5,106,362 | 5,493,525 | -7.0% | stored after 2 test blocks (89,871 >= 61,144), read by 11 blocks |
  | logs | Balanced, solid off | 5,786,114 | 7,670,110 | -24.6% | stored after 2 test blocks (84,227 >= 58,624), read by 47 blocks |
  | logs | Maximum | 3,313,549 | 3,313,549 | 0 | one block, nothing trained |
  | binaries | Balanced | 8,673,708 | 8,673,708 | 0 | 34,024 < 72,666 |
  | binaries | Fast Extraction | 21,334,485 | 22,170,527 | -3.8% | stored after 3 test blocks (94,939 >= 70,352), read by 8 blocks |
  | binaries | Balanced, solid off | 14,887,841 | 14,887,841 | 0 | 44,864 over 8 blocks < 70,065 |
  | binaries | Maximum | 4,600,431 | 4,600,431 | 0 | one block |
  | snapshots | Balanced / Fast Extraction / Maximum | 408,907 / 785,357 / 361,570 | 408,911 / 785,359 / 361,572 | 2-4 B | no lane had a later block |
  | snapshots | Balanced, solid off | 526,276 | 526,278 | 2 B | 19,610 < 44,426 |
  | sources | Balanced | 29,379,619 | 29,379,619 | 0 | binary 0 < 5,781; text 7,118 < 45,059 |
  | sources | Fast Extraction | 37,548,309 | 37,548,309 | 0 | 12,919 over 8 blocks < 37,980 |
  | sources | Balanced, solid off | 31,264,158 | 31,264,154 | +4 B | three lanes, none stored |
  | sources | Maximum | 25,739,648 | 25,739,648 | 0 | 0 < 40,195 |

  Where nothing was stored the archives differ by at most 4 bytes: the
  settings differ, so the deterministic archive UUID derived from them (and
  the index record it seeds) differs. The test costs time where codecs are
  fast: Fast Extraction took 3.93 s instead of 2.00 s on logs, 3.32 s
  instead of 1.46 s on binaries, and 16.48 s instead of 8.53 s on sources,
  where nothing was stored (the test compresses the first 1 and 2 MiB of up
  to eight blocks twice with every dictionary-capable candidate, on the
  thread that reads the input); on Balanced and Maximum the differences
  were within run-to-run variation (the machine was shared with builds).
- **Alternatives:**
  - Storing every trained dictionary: in every lane the decision above
    rejected, the estimated savings stayed below the dictionary's own stored
    bytes, so archives would grow.
  - A slice of the lane's first block referenced by a chunk descriptor as
    the dictionary (no stored bytes): every later block would need the whole
    first block decoded, and the tail of block 0 saved only 10,749 bytes
    over 40 blocks (above).
  - A new zstd method version with ZDICT dictionaries (entropy tables): no
    measurable gain on blocks of 1 MiB and more (above).
  - Testing every candidate codec with and without the dictionary before
    each block: the gate would cost about as much as the block's own
    optimization; L-020 records what the cheaper estimate misses.
- **Evidence:** `fast.Dictionary.*` (5: training deterministic and raw;
  stored when it pays, read by later blocks, verified, extracted whole and
  per file, inspect counts the dependency; not stored when the vocabulary
  changes; nothing trained when disabled, at depth 0, or without a
  dictionary codec; output independent of threads), `fast.Solid.*` (2:
  larger blocks find redundancy across more files; content groups fill
  separate blocks), `fast.Pipeline.DependenciesReachOnlyALoneCodecThatReadsThem`,
  `fast.Format.DependencyChainsAreBoundedInDepth`,
  `fast.Registry.CapabilityReportCoversIntegrityAndFormat` (chunkers,
  trainers, `raw_dictionary` only for zstd and lz4); fuzz seeds
  `archive/dictionary-zstd.pkra` and `dictionary-lz4.pkra` (a dependency
  chain of depth 2).

<a id="d-0036"></a>
## D-0036 Similarity detection and delta coding (Phase 8c)

- **Question:** how does Packer detect similar files and code them as
  binary deltas ([docs/optimizer.md](optimizer.md): similarity-based chunk grouping and binary delta
  compression", user limits for similarity thresholds and delta-chain
  depth; "evaluate HDiffPatch, xdelta3"), when costs are not additive
  where streams share delta bases ([docs/optimizer.md](optimizer.md))?
- **Decision** (docs/optimizer.md "Similarity detection and delta coding"):
  - Streams of 64 KiB up to a quarter of the delta-base budget are
    sketched: bottom-64 MinHash over XXH3-64 hashes of the 32 bytes ending
    at gear-fingerprint anchors (about one per 256 bytes). An inverted index
    finds the most similar kept stream at or above `similarity_threshold`
    whose delta chain is shorter than `max_delta_depth`. Kept bases use at
    most an eighth of the memory budget.
  - A base the solid block's codec will reach (same open block, within the
    longest history among the profile's codecs) is left to the codec.
    Otherwise a quick test (zstd default level: the bytes chunk
    deduplication would store, alone, against the whole stream after the
    base) decides; a delta gets a block of its own whose one dependency is
    the base stream (format 1.0 already lets a lone zstd or lz4 stage read
    one dependency as raw content, D-0008, D-0035). Open blocks holding the
    base are sealed first, because a block reads only earlier blocks.
  - In the delta block the optimizer measures every admitted zstd/lz4
    candidate also with the base; `BlockMethod::reach_dependency` widens
    zstd's window over base and block and turns on long-distance matching
    (the `zstd --patch-from` technique). The smallest measured result wins.
  - Chains are acyclic by construction (dependencies are earlier blocks)
    and bounded twice: `max_delta_depth` (1-8) in the writer, and the
    validator's dependency depth of 16 (D-0035).
  - On in Maximum and Extreme; off in Balanced (regression below), Fast
    Extraction ("short dependency chains"), Quick, and Archive
    Preservation.
- **Evaluation:**
  - HDiffPatch and xdelta3 were not benchmarked: neither is among the
    pinned dependencies, and fetching one only for a comparison is a new
    download this phase does not make (recorded in [docs/known-limitations.md](known-limitations.md), not
    blocking). Zstandard prefix referencing needs no second patch format
    and its decoder is the audited zstd decoder (D-0008); its ratio depends
    on the match finder reaching the base, which the first measurement
    below showed (level 3 without long-distance matching found no savings
    in 8.8 MB of rebuilt executables; with it the quick test estimated
    2.06 MB).
  - Measurement: `create --deterministic` with similarity on and off, each
    archive verified and extracted, every file compared by SHA-256 with its
    source (all bit-exact). `versions`: the Phase 8a and the current builds
    of packer.exe, packer-gui.exe, packer_unit_tests.exe, and
    packer_fuzz_seedgen.exe (8 files, 44,197,376 bytes); `binaries`, `snapshots`,
    `sources`, `logs` as in D-0034 and D-0035.

    | Corpus | Profile | Similarity on | Off | Change | Deltas |
    |---|---|---|---|---|---|
    | versions | Balanced | 10,600,958 | 11,320,569 | -6.4% | 2 of 2 similar; 1 block sealed early |
    | versions | Balanced, threshold 25% | 6,834,274 | 11,320,569 | -39.6% | 7 of 7 |
    | versions | Balanced, solid off | 12,481,986 | 14,453,444 | -13.6% | 2 |
    | versions | Fast Extraction | 17,249,414 | 20,732,506 | -16.8% | 2 |
    | versions | Maximum | 4,804,184 | 4,804,184 | 0 | 2 similar, left to the codec |
    | binaries | Balanced | 9,071,017 | 8,673,708 | +4.6% | 6 of 6; 1 block sealed early |
    | binaries | Balanced, threshold 25% | 6,453,379 | 8,673,708 | -25.6% | 10 of 10 |
    | binaries | Balanced, solid off | 10,438,748 | 14,887,841 | -29.9% | 6 |
    | binaries | Fast Extraction | 13,437,982 | 21,334,485 | -37.0% | 6 |
    | binaries | Maximum | 4,600,431 | 4,600,431 | 0 | 6 similar, left to the codec |
    | sources | Balanced (threshold 50% and 25%) | 29,369,164 | 29,379,619 | -0.04% | 5 of 10 (of 30 at 25%); 5 (25) left to the codec; 2 blocks sealed early |
    | sources | Balanced, solid off | 31,190,620 | 31,264,158 | -0.24% | 7 of 10 |
    | sources | Fast Extraction | 37,414,806 | 37,548,309 | -0.36% | 3 of 10 |
    | snapshots | Balanced, Fast Extraction, 25% | 408,909 / 785,357 / 408,909 | 408,907 / 785,357 / 408,907 | 0-2 B | 1 similar, left to the codec |
    | snapshots | Balanced, solid off | 512,321 | 526,276 | -2.7% | 1 |
    | logs | Balanced, Fast Extraction, 25%, solid off | 4,882,726 / 5,106,362 / 4,882,726 / 5,786,122 | 4,882,726 / 5,106,362 / 4,882,726 / 5,786,114 | 0-8 B | no stream 25% similar to another (random lines over one vocabulary) |

    Where nothing was delta-coded the archives differ by at most 8 bytes
    (the settings, and with them the deterministic UUID, differ). Time:
    reading similar-size streams whole and sketching them cost little
    (versions Balanced 2.27 s against 2.29 s); the quick test and the delta
    blocks' extra trials did not (sources Balanced 50.67 s against 43.52 s,
    binaries Fast Extraction 8.38 s against 5.06 s; the machine was shared
    with builds during part of the runs).
- **Alternatives:**
  - Giving the quick test the end of the open block as context (to model
    what the solid block gives a stream): fewer deltas and larger archives:
    versions at 25% 8,102,907, binaries Balanced 9,183,740, binaries Fast
    Extraction 15,227,657, binaries at 25% 7,758,363 (against the chosen
    test's 6,834,274, 9,071,017, 13,437,982, 6,453,379).
  - Bases only in sealed blocks (no early seal): under Balanced no base was
    ever sealed when its similar stream arrived (versions and binaries
    unchanged from off); binaries without solid blocks 11,218,141 instead
    of 10,438,748.
  - Leaving a base to the codec only within the shortest history among the
    codecs (the chunk-deduplication rule): Maximum on versions grew from
    4,804,184 to 6,045,044 (+25.8%): lzma2 and bsc reach the whole 64 MiB
    block, and the deltas split it.
  - Similarity-based chunk grouping (reordering streams so similar ones
    share a block): the solid block then holds them within the codec's
    history, but every block in the lane would wait for the whole input to
    be sketched before any is sealed; the writer streams sequentially, so
    similar streams that arrive while their base is still open are left to
    the codec instead, which is the same grouping where it is free.
  - A delta format of its own (copy/insert instructions, as VCDIFF or
    bsdiff): a second decoder of untrusted patch data, and zstd with the
    base as prefix already encodes copies as matches.
- **Evidence:** `fast.Similarity.*` (6: sketch resemblance under scattered
  edits, insertion, unrelated content; scattered edits delta-coded, every
  delta block reads its base, archive under half the size, verified,
  extracted whole and one delta file alone; chains of 1 and 2 respected,
  measured from the archive's index; base in the same solid block left to
  the codec; nothing delta-coded when off, in the file scope, at depth 0,
  or without zstd; output independent of threads); fuzz seed
  `archive/delta.pkra` (a delta block made by create); L-021.

<a id="d-0037"></a>
## D-0037 Job queue, history, and resumable extraction (Phase 9a)

- **Question:** how does the GUI queue archival and extraction jobs
  ([docs/user-manual.md](user-manual.md): prioritization, concurrency limits, job-specific profiles,
  history, saved results, retries, safe cancellation, resumable operations
  where the format and implementation support them, exportable reports)
  without promising crash-resumable compression?
- **Decision:**
  - The queue lives in `gui::Model` (src/gui/model.cpp). A job captures its
    options when queued (effective profile, inputs, destination, policies),
    so later edits in the panels do not change it. Queued jobs start by
    priority (higher first, queue order among equals), at most
    `queue.max_concurrent_jobs` at a time (settings, 1-64; the Jobs panel
    offers 1-16); opening an archive starts at once. Job states change only
    on the interface thread, where completion events are applied, so the
    order is observable in tests without timing assumptions.
  - Finished jobs (state, times, duration, result line) are kept in
    `<config>/jobs/history.json` (schema 1, the last 200), and each job's
    report in `<config>/jobs/<id>.json`. Reports are the CLI's `--json`
    form, built by src/engine/report_json.* for both, so saved, exported, and
    command-line reports are one format. A damaged history file is set aside
    as `history.json.bad` and a new history is started.
  - Retry queues a finished job of the current session again with the
    options it was queued with. Jobs of earlier sessions are records: their
    options are not persisted, and their inputs may have changed since.
  - Cancel drops a queued job (recorded as cancelled) or asks a running one
    to stop at the engine's next safe point: creation removes its partial
    archive, extraction discards the file it was writing.
  - Resume applies to extraction. A file is written under a temporary name
    and renamed into place only after its digest matched (D-0018), so a
    destination file is complete or absent; its metadata and alternate
    streams are applied after the rename and can be missing after an
    interruption. `ExistingPolicy::resume` (CLI `--existing resume`) keeps
    a file whose size and BLAKE3 digest match the entry, still restoring its
    metadata and alternate streams, and rewrites everything else; links are
    recreated. Verification, analysis, and the self-test are re-run. Creation
    is not resumable (L-023).
  - With `queue.continue_on_error` off, a failed job pauses the queue; the
    Jobs panel pauses and resumes it otherwise (running jobs continue).
- **Alternatives:**
  - Restoring queued jobs after a restart: every option would need to be
    serialized and revalidated, and a creation would start from the
    beginning anyway. Queued jobs are recorded as cancelled when the
    application closes.
  - Resuming with the `skip` policy: it keeps files whose content differs
    and leaves their metadata unapplied.
  - Checkpointed creation (periodic partial index records and a recovery
    path): a format extension with its own verification; not in format 1.0.
- **Evidence:** `fast.GuiModel.JobQueuePrioritiesLimitsHistoryRetryResumeAndReports`
  (priorities, limits of one and two, duplicate output refused, cancel
  before start, retry, failed extraction resumed, queue paused by a
  failure, history and reports after a restart, identifiers never reused),
  `fast.GuiModel.DamagedJobHistoryIsSetAsideAndAFreshOneStarted`,
  `fast.Engine.ResumeKeepsCompleteFilesAndRewritesTheRest`,
  `full.RoundTrip.CliContract` (resume step), `fast.Gui.OffscreenSmoke`
  (three jobs queued at once, report export, `smoke-jobs.bmp`).

<a id="d-0038"></a>
## D-0038 Live monitor, engine statistics, and safe pause (Phase 9b)

- **Question:** how does the GUI show live Monitor visualizations
  (compression and decompression throughput, CPU, memory, archive output
  over time, per-stage time, codec selection frequency, per-format savings,
  deduplication effectiveness, temporary storage, candidate evaluation
  progress) and offer pause, resume, cancel, and retry where the operation
  supports them, without the interface waiting on engine work?
- **Decision:**
  - `engine::Progress` (src/engine/progress.hpp) carries `LiveStats` under
    its mutex: seconds per stage, the chosen method per finished block,
    per-format input bytes and archive bytes, blocks queued and finished,
    candidate configurations considered, duplicate chunks, streams, and
    bytes; atomics hold temporary-file bytes and their limit. Creation adds
    per block in `write_front` (method, candidates, and the block's bytes in
    the archive file divided among its formats in proportion to their bytes
    in it); extraction, verification, and analysis add stage times. Encoder
    and dictionary-training times are summed over threads; the reading stage
    is the coordinating thread's time without its waits for encoders and
    block writes.
  - Per-format savings cover bytes stored in blocks: the input without what
    deduplication removed, plus stored dictionaries (an exact identity,
    checked by `fast.Engine.LiveStatisticsAgreeWithTheCreationReport`).
    Deduplication is shown separately as duplicate bytes over input bytes.
  - Pause: `Progress::pause_requested` is set by the interface; the engine
    waits in `pause_point` at safe points on its coordinating thread:
    between entries and between read or decoded buffers (creation,
    extraction, verification), between sample batches and streams
    (analysis), between checks (self-test). Blocks already handed to encoder
    threads finish. A pause asked for before the engine starts applies at
    its first safe point, so a queued job can be held. Time paused is left
    out of `elapsed_seconds()` (throughput, durations, reports); a
    cancellation ends the wait, and the job then cancels as before.
    Post-write verification follows its job's pause (`pause_from`).
    Opening an archive has no pause point. Time paused still counts toward
    a profile's time budget (L-024).
  - The GUI model samples twice a second (`Model::sample_monitor`): bytes
    since the previous sample of running creations (compression) and of
    extractions and verifications (decompression), including jobs that
    finished in between; process working set and CPU; engine buffers,
    archive output, and temporary storage of running jobs. The last 600
    samples (five minutes) are kept. `Model::job_statistics` returns a
    running job's statistics, else those of the job that finished last.
  - The Monitor panel draws the time series and bar charts with ImPlot
    (already linked, D-0007) and the per-format table; it pauses, resumes,
    and cancels a running job and retries a finished one. The Jobs panel
    gains Pause and Resume for running jobs.
- **Alternatives:**
  - Pausing encoder threads mid-block: a block encode is one library call
    (zstd, LZMA, Brotli, ...) without a safe suspension point; suspending
    threads from outside could hold locks the interface needs.
  - Statistics as per-job report fields only: the monitor needs them while
    the job runs.
  - Sampling on the engine side: the engine would need a timer thread per
    job; the interface already polls once per frame.
- **Evidence:** `fast.Engine.LiveStatisticsAgreeWithTheCreationReport`,
  `fast.Engine.PauseHoldsAJobAtASafePointUntilResumedOrCancelled`
  (creation, extraction, verification; elapsed time frozen while paused),
  `fast.Engine.InnerProgressFollowsTheJobsPauseControl`,
  `fast.GuiModel.MonitorPausesJobsAndSamplesThroughputAndStatistics`
  (every input byte counted once as compression and once as decompression),
  `fast.Gui.OffscreenSmoke` (`smoke-monitor.bmp`).

<a id="d-0039"></a>
## D-0039 Diagnostic log files and the log viewer (Phase 9b)

- **Question:** how are the GUI's events kept across sessions ([docs/user-manual.md](user-manual.md):
  persistent, rotating diagnostic logs stored locally, a control that
  opens their location, a logging level in the settings) and searched in the
  interface (Messages panel: severity filters and searchable events)?
- **Decision:**
  - Every `Model::message` is kept in memory for the viewer (the last 2000)
    and, at or above `settings.logging.level` (debug, info, warning, error;
    default info), appended to `<config>/logs/packer-gui.log` as one line:
    UTC time with milliseconds, the level, and the text with line breaks
    replaced by spaces. The file is flushed after each line, so a crash
    loses nothing already reported.
  - Rotation by size (src/gui/diagnostic_log.*): when a line would take the
    file past `logging.max_file_kib` (16-65536, default 1024), it becomes
    `packer-gui.1.log`, older files shift up by one, and the oldest beyond
    `logging.max_files` (1-50, default 5) is deleted; files beyond a lowered
    limit are deleted at the next rotation. A new session appends.
  - Debug messages record each job's start (priority, jobs running) and end
    (state, duration, bytes, time per stage).
  - A write failure is reported once in the viewer and not retried into
    the file.
  - The settings gain a `logging` section. The schema version stays 1: the
    section is additive, a file without it keeps the defaults, and older
    versions ignore it. Invalid values fall back to their defaults with a
    notice, like every other setting.
  - The Messages panel filters by severity (with counts) and by a
    case-insensitive search, copies the shown lines, opens the log folder,
    and sets the logging level; the Settings window sets the level and the
    rotation limits and opens the folder.
- **Alternatives:**
  - Rotation by date: a busy day could grow one file without bound; size
    bounds the disk use (`max_file_kib` x `max_files`).
  - Logging from the CLI too: the CLI reports to stdout/stderr and its
    `--json` reports; a log file would duplicate them.
  - A logging library (spdlog and others): one more dependency for about a
    hundred lines.
- **Evidence:** `fast.GuiModel.DiagnosticLogRotatesAndFollowsTheLoggingLevel`
  (level filter, line format, rotation across three 16 KiB files, debug job
  events, one file kept, appending in a new session),
  `fast.Settings.LoggingRoundTripsAndInvalidValuesFallBackToDefaults`,
  `fast.Gui.OffscreenSmoke` (log file written; `smoke-log.bmp`: every
  severity, filtered by a search).

<a id="d-0040"></a>
## D-0040 Archive explorer and per-entry content attribution (Phase 9c)

- **Question:** how does the archive explorer ([docs/user-manual.md](user-manual.md)) show where an
  entry's content is stored when content is deduplicated across entries,
  split into chunks shared between blocks, derived through stream
  transforms, and compressed in blocks holding many entries, and how are
  damaged blocks traced to the entries they affect?
- **Decision:**
  - `engine::ContentMap` (src/engine/content_map.*) is built once per
    opened archive from the index alone (no decoding). It attributes
    archive bytes per chunk reference: a block's stored size is divided
    among its chunk descriptors in proportion to their lengths, and a
    chunk's share is divided equally among the entry references to it
    (an entry's content stream, the inputs of derived streams, alternate
    streams). The shares of an archive's entries add up to the stored size
    of every block an entry reads; blocks only dictionaries or delta bases
    live in (read by other blocks, not by entries) stay unattributed and
    are shown as "shared dictionaries".
  - Per entry it reports: the content stream and its decomposition, the
    transforms and block filters applied, each block read (method, raw and
    stored size, the entry's bytes and attributed bytes, streams the block
    reads), chunk references and how many are shared, entries stored as
    the same stream and entries sharing chunks (20 named, all counted),
    BLAKE3-256, and every metadata field recorded.
  - Corruption diagnostics: `affected_entries(blocks)` returns the entries
    whose content reads a damaged block directly or through a block that
    reads a stream stored in it. `verify --structure` lists them, one
    problem per entry (at most 1,000 listed, all counted in
    `affected_entries`).
  - CLI: `inspect --entry PATH [--json]`.
  - GUI: the Archive panel's Entries section is a folder tree beside a
    listing of the selected folder (breadcrumb; double-click opens a
    folder) with name, type, size, archive bytes attributed, codec, and
    time; folders total the size and attributed bytes below them. A filter
    lists matching entries from the whole archive instead. Selecting an
    entry shows its details below; the selection checkboxes drive
    selective extraction as before. After a verification of the open
    archive, entries with problems and the folders above them are shown
    in red with the problem as a tooltip, "Only entries with problems"
    lists them, and each problem in the Verification section opens its
    entry in the explorer. A verification finishing after another archive
    was opened no longer replaces that archive's results.
- **Alternatives:**
  - Attributing a block's bytes to the first entry that references it:
    order-dependent, and a deduplicated copy would look free while the
    original carries the whole cost.
  - Decoding blocks to measure each entry's compressed contribution
    exactly: not defined for a block compressed as one stream; the index
    gives a proportional estimate at no decoding cost.
  - A tree built from ImGui tree nodes for every entry: not virtualizable;
    the folder tree walks only expanded folders, and the listing is
    clipped, so archives with millions of entries stay responsive.
- **Evidence:** `fast.Engine.ContentMapAttributesArchiveBytesAndFindsSharedContent`,
  `fast.Engine.StructureCheckNamesTheEntriesOfADamagedBlock`,
  `full.Cli.InspectEntry`, `full.Cli.InspectEntryJson`,
  `full.Cli.InspectEntryMissing`,
  `fast.GuiModel.ExplorerTreeDetailsAndDamagedEntries` (tree order, folder
  totals, attribution adding up to the blocks' stored bytes, details,
  structure-check and full-verification marks, reset on reopening),
  `fast.Gui.OffscreenSmoke` (`smoke-explorer.bmp`: a damaged copy of the
  smoke archive after a structure check, with an entry's details).

<a id="d-0041"></a>
## D-0041 Format policy rules: priority, aspects, exclusion, inheritance (Phase 9c)

- **Question:** how do format rules support the format-policy strategies ([docs/profiles.md](profiles.md),
  per file type, MIME category, file-name pattern, or directory;
  exclusion with every excluded item reported; rule priority, inheritance,
  overrides, and conflict resolution; a tester explaining which policy
  applies), given that Phase 5 rules were "first match wins" over file
  names and detected types (L-010)?
- **Decision:**
  - Patterns: file-name glob, `path:<glob>` (the path in the archive),
    `dir:<glob>` (a directory's name; matches the directory and
    everything below it, so a directory's policy is inherited by its
    contents), `type:<format, category label, or content group>`, and
    `mime:<glob>` over the detected MIME type.
  - Actions belong to one of four aspects: inclusion (`exclude`,
    `include`), method (`auto`, `store`, `codec:<key>`), transforms
    (`no_transforms`, `depth:<n>`), and solid group (`solid:<name>`).
  - Conflict resolution: rules are evaluated by `priority` (-1000..1000,
    default 0), higher first, then in list order. For each aspect the first
    matching rule applies and later matching rules of that aspect are
    overridden; rules of different aspects combine (a `*.c ->
    solid:sources` rule and a `type:text -> codec:zstd` rule both apply).
    An `include` rule of higher priority overrides an `exclude` rule, and
    a high-priority rule overrides any profile rule below it (the
    Strategy planner's per-format overrides are inserted first).
  - Exclusion is decided while the inputs are scanned, before any content
    is read, so `exclude` and `include` accept name, path, and directory
    patterns only (validation rejects `type:` and `mime:` with them). An
    excluded directory is not read; it is listed once, and nothing below
    it can be included again. Every excluded item is listed with the rule
    that excluded it in the creation report (text, `excluded` in JSON, the
    GUI job report); `--exclude` patterns are reported the same way.
    `analyze` scans once with the first profile's exclusion rules.
  - `depth:<n>` limits nested processing to n levels below a matching
    stream wherever it occurs (e.g. `type:zip -> depth:1` for untrusted
    archives); `no_transforms` and `store` mean 0. The limit applies to the
    stream's parts too and never raises `resources.max_nesting_depth`.
  - `solid:<name>` routes matching streams to the lane `solid <name>`, so
    related files (e.g. sources and headers) share solid blocks apart
    from the content groups. A forced method keeps a lane of its own
    within the group. Lane names count rules from 1, as the rule list and
    the explanations do (they counted from 0 before).
  - Inheritance between profiles: `format_rules_from` names a built-in or
    user profile whose rules follow the profile's own, recursively (cycles
    and unknown bases are errors). Inherited rules come after the
    profile's own, so at equal priority the profile's rules win; they are
    marked with the profile they come from. Jobs and the tester use the
    combined list; saved and exported profiles keep only their own rules.
  - Tester: `packer rules <path>...` (and the GUI rule tester) lists every
    matching rule with whether it applies or which rule overrides it, then
    the outcome per aspect and the lane.
  - GUI: a Format policies panel holds the working profile's rules (order,
    priority, add, remove), the profile to inherit from with its rules
    shown read-only, validation messages, the tester for a typed path and
    for each analyzed file (with its detected type), and the items the last
    analysis excluded. The Strategy planner's per-format overrides are
    rules of priority 1000.
  - The profile schema stays 4: `priority` and `format_rules_from` are
    optional additions; an older build ignores them with an "unknown key"
    warning and rejects the new actions as invalid, so it never silently
    archives excluded items.
- **Alternatives:**
  - Keeping "first match wins" across all actions: a naming rule and a
    content rule could not both apply, and an exception for one file would
    need every other rule duplicated.
  - Specificity ordering (deeper directories or longer patterns first):
    implicit and hard to explain; an explicit priority with list order as
    the tie-breaker is what the tester can state in one line.
  - Exclusion by content type: needs every file opened during the scan;
    excluded content must not be read at all for the common cases
    (temporary files, build trees).
  - Listing every file below an excluded directory: requires reading the
    directory tree the rule is meant to skip.
- **Evidence:** `fast.Policy.PrioritiesAspectsDirectoriesAndExplanations`,
  `fast.Policy.ExclusionsAreListedAndSolidGroupsShareBlocks`,
  `fast.Profiles.FormatRulePrioritiesActionsAndInheritance`,
  `fast.Decomposition.FormatRulesLimitNestedProcessingPerType`,
  `full.Cli.RulesExplainOverrides`, `full.Cli.RulesDirectoryAndInclude`,
  `full.Cli.RulesJson`, `fast.GuiModel.PolicyRulesInheritOverrideExplainAndReportExclusions`,
  `fast.Gui.OffscreenSmoke` (`smoke-policies.bmp`); existing rule tests unchanged in behavior
  (`fast.Optimizer.FormatRulesForceStoreAndCodecs`,
  `fast.Analyze.FormatRulesRouteLanesAsCreateDoes`, lane names now from 1).

<a id="d-0042"></a>
## D-0042 Integrated benchmarking: real runs, repeated, compared byte for byte (Phase 9d)

- **Question:** how does the application benchmark codecs, parameter
  settings, transformations, deduplication approaches, and complete
  strategies ([docs/benchmarks.md](benchmarks.md)) so that results are measured, not
  estimated, and repeatable?
- **Decision:**
  - A candidate is a complete profile. Every run archives the same inputs
    through `create_archive` (post-write verification off, since the
    benchmark extracts the archive itself), extracts it with
    `extract_archive` (every file's BLAKE3 verified), and the first run's
    extraction is compared with the inputs byte for byte, including the
    number of files. Archives and extractions go to a fresh directory
    under the work directory (default: the system temporary directory)
    and are removed after each run.
  - Candidate kinds: a codec alone (`select_single_codec` on the base
    profile, with block filters, stream transforms, deduplication,
    dictionaries, delta coding, and format rules choosing a method off, so
    every codec compresses the same blocks of the same layout; inclusion
    and solid-group rules stay; parameters by name); a complete profile; and
    controlled ablation: the base profile as reference and one variant per
    feature with only that feature off (deduplication, dictionaries, delta
    coding, block filters, stream transforms, solid blocks). A feature the
    base already has off is noted, not run.
  - Measured per run: archive size, wall time of creation and extraction,
    processor time of the process over creation (as a share of all
    logical processors), the largest temporary storage creation used, and
    peak memory as the growth of the process resident set over its level
    at the start of the step, sampled every 2 ms. Reported per candidate:
    mean, minimum, maximum, and sample standard deviation over the runs,
    ratio and MiB/s from the means, block payload bytes and the overhead
    (archive size minus payloads: headers, index, metadata, descriptors),
    the chosen methods, and the complete settings.
  - Each report records the processor brand string, logical processors,
    installed memory, OS version, product version, compiler, C++
    standard, build type, distribution, and every compiled method's
    library and version.
  - Archives carry a random identifier unless `--deterministic` is given,
    so sizes can differ by a few bytes between runs (reported); the
    deterministic option gives exactly repeating sizes but lifts time
    budgets and candidate deadlines, so it is not the default.
  - A candidate that fails (e.g. settings creation refuses) is reported
    with its error and the others still run; exit code 4 when a round trip
    fails, 1 when a candidate could not run.
  - GUI: a Benchmark panel builds the candidates on the working profile
    (its own input list, or the archive inputs), runs them as a job in
    the queue (kind "benchmark", kept in the history with its JSON
    report), and shows the results in a table sortable by every measured
    column and filterable by name and kind, with bar charts of size,
    times, and memory and a ratio/compression-speed scatter chart; the
    results export as CSV or JSON (with settings).
- **Alternatives:**
  - Benchmarking codecs on raw buffers outside the archive pipeline:
    measures something users never get (no blocks, no container, no
    verification) and cannot report representation overhead.
  - Peak memory from the operating system's process peak: it cannot be
    reset between candidates in one process; sampling the resident set
    is a measurement per step, and memory the process kept from earlier
    steps is documented as not counted again.
  - Running each candidate in a child process for exact peak memory and
    isolation: doubles the start-up cost for small inputs and is not
    needed by the GUI, which benchmarks in its job queue.
- **Evidence:** `fast.Bench.CandidatesFromSpecsProfilesAndAblation`,
  `fast.Bench.MeasuresRoundTripsAndAggregatesRepeatedRuns`,
  `fast.Bench.ExtractionComparisonFindsChangedMissingAndExtraFiles`,
  `fast.Bench.FailingCandidatesAreReportedAndInvalidOptionsRejected`,
  `full.Cli.BenchCodecs`, `full.Cli.BenchAblationJson`,
  `full.Cli.BenchBadCodecParameter`, `full.Cli.BenchCsvRefusesToReplace`,
  `full.Cli.BenchCsvWritten`,
  `fast.GuiModel.BenchmarkComparesCandidatesInTheQueueSortsFiltersAndExports`,
  `fast.Gui.OffscreenSmoke` (`smoke-bench.bmp`).

<a id="d-0043"></a>
## D-0043 Third-party notices generated from the fetched sources (Phase 9d)

- **Question:** where do the third-party notices the About view must show
  ([docs/dependency-audit.md](dependency-audit.md)) come from, so they always match what is linked?
- **Decision:** generate them at configure time from the dependency
  manifest and the license files of the fetched, hash-verified sources
  (cmake/PackerNotices.cmake), with an explicit license file per
  dependency and a configuration error when one is missing or empty.
  The text is embedded in the engine library as bytes (no string-literal
  limits), so `packer notices` and the GUI About view show the same text,
  and is written beside the executables as THIRD_PARTY_NOTICES.txt, which
  the package script copies. Test-only dependencies are left out; the GUI
  libraries are listed only when the GUI is built.
- **Alternatives:** a hand-maintained THIRD_PARTY_NOTICES file in the
  repository: drifts from the manifest when versions change; reading the
  file beside the executable at run time: the About view would be empty
  when the file is missing.
- **Evidence:** `fast.Notices.ListEveryLinkedLibraryWithItsLicenseText`,
  `full.Cli.NoticesListLicenses`, `fast.Gui.OffscreenSmoke`
  (`smoke-about.bmp`).

<a id="d-0044"></a>
## D-0044 Settings: resource ceilings, temporary storage, layout recovery (Phase 9d)

- **Question:** what do the settings' global resource limits, the
  temporary-storage location, and recovery of a stored
  window layout ([docs/user-manual.md](user-manual.md)) mean for jobs and the GUI?
- **Decision:** `resources.max_threads`, `max_memory_mib`, and
  `max_temp_storage_mib` in the settings are ceilings applied to every job
  profile the GUI runs (creation, analysis including compared profiles,
  benchmark candidates) by `config::apply_resource_ceilings`: a profile
  may ask for less, never more; a profile's 0 (all processors, automatic
  2 GiB, unlimited) takes the ceiling only when the ceiling is lower than
  what 0 stands for, so a high ceiling never raises an automatic setting.
  The dashboard shows the budgets after the ceilings. `temp_dir` (empty:
  the system temporary folder) holds work files that have no destination
  of their own: the benchmark's archives and extractions. Archives and
  restored files keep their temporary names in the destination folder
  (the final rename must be atomic, [docs/threat-model.md](threat-model.md), which a move from another
  volume is not). The window layout is saved by the application, not by
  Dear ImGui, behind a version line; a missing file gives the default
  layout, and a file from another layout version or one that is not
  well-formed ImGui ini text (lines of sections, `key=value`, comments,
  with a docking section) is preserved as `.unreadable-N` beside the
  original, a warning says why, and the default layout is built. The
  layout version is raised whenever the windows of the default layout
  change, so new windows are never left undocked by an old layout. The
  ceilings apply to the job profile only: saving the working settings as
  a profile keeps the profile's own limits. The layout reader is a
  configuration parser (src/config/layout.*), covered by the `profile`
  fuzz target, which also checks that accepted text is returned unchanged.
- **Alternatives:** applying the settings limits as defaults instead of
  ceilings: a profile could then exceed what the user set for the
  machine; writing archives in the temporary folder and moving them:
  not atomic across volumes and doubles the writes; letting ImGui parse
  any file: it ignores what it does not understand, so a damaged or old
  layout would give a broken arrangement with no notice.
- **Evidence:** `fast.Settings.TempFolderAndResourceCeilings`,
  `fast.GuiModel.SettingsCeilingsLimitJobsAndTheTempFolderHoldsBenchmarkFiles`,
  `fast.GuiLayout.SavedLayoutsRoundTripAndBadOnesAreSetAside`,
  `fast.Gui.OffscreenSmoke` (starts from an earlier build's layout and
  checks it is replaced; `smoke-settings.bmp`), `full.Fuzz.profile.Replay`
  (layout seed).

<a id="d-0045"></a>
## D-0045 Per-item extraction outcomes (Phase 9d)

- **Question:** how does an extraction report each item as restored,
  skipped, failed, or restored with metadata differences ([docs/cli.md](cli.md))
  without the report growing with the archive for nothing?
- **Decision:** the engine records one outcome per selected entry
  (`ExtractReport::items`, archive order): `failed` when any failure
  names it (including one of its alternate streams), else `skipped` when
  a policy left it out (existing file, link policy, special file), else
  `restored with differences` when it was written with a reported
  difference (metadata the file system or the options did not take, an
  alternate stream not restored, a mapped, renamed, or escaped name, a
  hard link written as a copy, sparse layout not restored), else
  `restored`; entries after an early stop are `not reached`. Failures and
  warnings carry the entry index, so each item's notes are its messages
  (`engine::item_notes`). The JSON report always counts every outcome and
  lists the items not restored exactly as recorded; `--items` (and the
  GUI's report export) list every item. The CLI summary counts the items
  by outcome; the GUI table filters by outcome and opens an item in the
  explorer.
- **Alternatives:** listing every item in every JSON report: a large
  archive's report (and each saved GUI job report) would repeat every
  path to say "restored"; classifying from the warning text: fragile, and
  the failure and warning lists do not say which entry an alternate
  stream belongs to.
- **Evidence:** `fast.Engine.EveryExtractedItemHasAnOutcome` (all five
  outcomes, notes, JSON listing, selection), `full.Cli.ExtractItems`,
  `full.Cli.ExtractItemsJson`, `fast.Gui.OffscreenSmoke`
  (`smoke-extract-items.bmp`).


<a id="d-0046"></a>
## D-0046 Phase 10 throughput: unsampled losers, blocks decoded ahead, concurrent tests

- **Question:** where do creation and extraction spend time that does not
  change their result, and how is it removed without changing what is
  written (Phase 10; L-008)?
- **Decision (creation, optimizer stage 4):** the optimizer scores every
  candidate with modeled encode and decode times (the static speed model)
  plus its stored size. The modeled cost with no payload at all is a floor
  under any score a candidate can reach. The most promising candidates by
  modeled score are sampled first (one when the sample is the whole block,
  else `max_full`); every other candidate is sampled only while its floor
  is at or below the best exact score (whole-block sample) or the
  `max_full`-th best estimate (sliced sample). A candidate above that bar
  could neither be selected nor become a stage 7 contender, so it is
  recorded as `filtered` ("cannot be selected under <objective>: its
  modeled time alone scores X, a sampled candidate Y") and never encoded.
  Size-leaning objectives (minimize size; custom weights favouring size)
  have floors near zero and sample everything as before;
  `constrained_size` ranks by target first and is not pruned. Under the
  balanced objective LZMA2 preset 6 is never selectable (0.153 s/MB of
  modeled time against zstd level 9's at most 0.107 s/MB including the
  whole size term), so Balanced no longer samples it, while archives stay
  byte-identical.
- **Decision (extraction and verification):** `ArchiveReader::read_order`
  lists the blocks that reading a list of streams decodes, at first use
  (derived streams through their inputs; a block that reads dependencies
  after the blocks of those streams, itself left out). `decode_ahead`
  starts worker threads, each with its own handle on the archive, that
  decode those blocks in that order with the same checks as on demand
  (header against the index, decode memory against the limit, payload
  checksum), while the decode memory of blocks decoded ahead and not yet
  used stays within a budget (512 MiB by default, the settings' memory
  ceiling in the GUI, `max_memory_mib` in create's post-write pass; one
  block at a time when a block needs more). `block()` takes a block decoded
  ahead, waiting while it is being decoded; taking one passes over the
  earlier blocks not yet taken and releases them (a skipped file's
  blocks); a block not decoded ahead, passed over, or reading
  dependencies is decoded on the caller's thread as before. Writing,
  digests, inverse transforms, and metadata stay on the extracting
  thread, so results, messages, and exit codes do not depend on the
  thread count. `extract --threads` and `verify --threads` (default: one
  per logical processor; 1 decodes on the extracting thread); the GUI
  uses the job thread count after the settings' ceilings; create's
  post-write verification uses the creation's thread count.
- **Decision (creation, concurrent work with a sequential result):** a
  lane's dictionary test (D-0035) encodes the block's first 1 MiB and
  2 MiB with and without the dictionary for each dictionary codec; those
  encodings now run at once, so the estimate, the decision, and the archive
  are those of encoding them one after another. DEFLATE reconstruction
  tries the most likely zlib settings (the previous stream's, or the
  header's hint) alone, then the rest of its search order `threads` at a
  time (create's and analyze's thread count, `TransformContext::threads`);
  a try stops once an earlier one in the order has matched, and the first
  match in the order is recorded, as in a sequential search.
- **Decision (extraction writes):** a commit renames with
  `MOVEFILE_WRITE_THROUGH` only when it is durable (`--sync`); otherwise
  write-through made every extracted file wait for the rename to reach the
  disk. Windows metadata restore opens the file once, asking for ownership
  and DACL rights only when security restore is requested, and reads the
  attributes through that handle.
- **Correction:** `--codec store` (and the GUI's single-codec choice
  "store") kept the profile's stream transforms, so `deflate-rebuild`
  stored inflated PNG and PDF data raw; without a codec, stream
  transforms are off.
- **Alternatives:** applying the dictionary test one block later, so it
  could run while the next block fills: the dictionary then reached one
  block fewer, and on the binaries corpus Fast Extraction grew from
  11,789,969 to 12,250,372 bytes (12,189,452 without dictionaries); it saved
  little time because the next block is read in milliseconds. Renaming the
  temporary file through its open handle (`FileRenameInfo`) before closing
  it: no faster than `MoveFileExW` on this host. Measured trial times instead of modeled ones in the
  score: decisions would depend on machine load and break
  `--deterministic`; decoding whole streams in parallel per file: files
  share blocks (solid blocks, deduplicated chunks), so blocks would be
  decoded several times or need a shared cache with locking on every
  chunk; writing files on several threads: output order, partial-failure
  reporting, and the existing-file and link passes would depend on
  timing.
- **Evidence:** `fast.Optimizer.TrialsThatCannotBeSelectedAreNotSampled`,
  `fast.Archive.DecodingAheadGivesTheSameBytesAndErrorsInAnyOrder`,
  `fast.Engine.ParallelDecodingRestoresAndReportsLikeSequential`,
  `fast.Dictionary.OutputIsIndependentOfThreads`,
  `fast.Dictionary.StoredWhenItPaysAndReadByTheLanesLaterBlocks`,
  `fast.DeflateRebuild.SearchingOnSeveralThreadsChoosesTheSameSettings`,
  `fast.Profiles.StoreAloneTurnsCodecsFiltersAndStreamTransformsOff`; the
  20 Packer rows of the benchmark corpora (5 corpora, 4 profiles) give
  byte-identical archives from the builds before and after these changes,
  all restored bit-exactly, with the times in docs/benchmarks.md.

<a id="d-0047"></a>
## D-0047 Running out of memory and failed listings are reported, never fatal or silent (Phase 10)

- **Question:** what do creation, extraction, and verification do when
  memory runs out, and what does a scan do when a directory or
  alternate-stream listing fails part way ([docs/threat-model.md](threat-model.md): excessive resource
  allocation, unexpected process termination; criterion 22)?
- **Found:** during the Phase 10 measurements another process used up the
  machine's memory. One creation by the earlier build exited 0 with an
  archive 3.6% smaller than usual whose extraction (also exit 0) did not
  restore the corpus; two others reported "out of memory" (exit 5).
  Capping a process's committed memory with a Job Object
  (`scripts/memory-cap.py`) then reproduced, in the earlier and the current
  build, crashes (access violation) and a hang when creating with Maximum
  at 300, 200, and 120 MiB, and crashes (fail-fast) when extracting below
  60 MiB. The hung creation's threads were all in `BrotliAllocate` calling
  `exit()`: Brotli's encoder ends the process when an allocation fails
  unless built with `BROTLI_ENCODER_CLEANUP_ON_OOM`, and `exit()` on a
  worker thread runs the static destructors while other workers still run
  (the concurrency runtime's destructor waits for its tasks: the hang;
  globals destroyed while in use: the access violations). The extraction
  crashes were `std::bad_alloc` leaving a decode-ahead thread (D-0046),
  which terminates the process.
- **Decision (Brotli):** the library is built with
  `BROTLI_ENCODER_CLEANUP_ON_OOM`, so a failed allocation returns from the
  call and frees what was allocated. In that mode the encoder can still
  report a finished stream after a refused allocation (with its second
  allocation refused it returned a 1-byte stream that does not decode to
  the input), so the adapter gives the encoder its own allocator and fails
  the encoding with `out_of_memory` whenever an allocation was refused,
  whatever the library returned; the optimizer then treats the candidate
  as failed, with a warning, like any failed encoding. Decoders whose
  memory the system refused (Brotli, bzip2, LZMA2) report `out_of_memory`
  instead of a corrupt stream.
- **Decision (decoding ahead, extraction, verification):** nothing thrown
  leaves a decode-ahead thread. An exception, or an `out_of_memory` result,
  stops decoding ahead (releasing the blocks it held) and leaves that block
  and the rest to the extracting thread, which reports a failure as usual,
  so less memory is in use when it tries. An extraction whose item failed
  for lack of memory exits 5, as documented, instead of 3; a verification
  that runs out of memory fails with `out_of_memory` (exit 5) instead of
  listing a damaged entry (exit 4), because the content was not checked.
- **Decision (listings):** `FindNextFileW` ending with anything but
  `ERROR_NO_MORE_FILES` (POSIX: `readdir` returning null with `errno` set)
  is a scan issue, "cannot list directory ...; listing incomplete": the
  entries listed are archived and creation exits 1 with the warning. Before,
  the listing just ended and the entries not yet listed were left out with
  exit 0, a path that produces a smaller archive whose creation and
  extraction both exit 0 (the earlier build's process and archive were not
  kept, so this cause of the failure above is inferred, not reproduced). A
  failed `FindNextStreamW`, or a failed `FindFirstStreamW` other than "no
  streams" or a file system without named streams, is a scan issue too, and
  the item is archived without its alternate streams.
- **Alternatives:** keeping Brotli's default and making its allocations
  infallible: not possible from outside the library; decoding every encoded
  block before keeping it: post-write verification (on by default) already
  decodes the whole archive, and the cost would fall on every block.
- **Evidence:** `fast.Brotli.EncoderReturnsAndFreesEverythingWhenAnAllocationFails`
  (killed by `exit()` inside Brotli before the build change; 16 KiB of text
  at qualities 5 and 11 with every allocation in turn refused);
  `scripts/memory-cap.py` on the sources and mixed corpora with Maximum:
  creation capped at 350 down to 60 MiB and 200 down to 50 MiB ends with
  exit 5, or with exit 1 (a candidate's failure reported, such as
  "brotli: out of memory" at 350 MiB, the call that used to end the
  process) and a bit-exact restore; extraction capped at 150 down
  to 15 MiB and 100 down to 15 MiB ends with exit 0 and a bit-exact restore
  or with exit 5; verification of the mixed archive capped at 100 down to
  15 MiB passes or exits 5. No crash or hang in any run.
- **Clarification (0.2.5):** all three out-of-memory paths remain as decided
  here and are enforced by injected-failure unit tests (`OomPolicy.*`):
  1. Optional candidates, estimates (compressibility/filter probes,
     dictionary/delta estimates, transform-guard estimates), and optional
     stream transforms that run out of memory are skipped; the job finishes
     with another candidate, emits a one-line warning naming what was
     skipped and the active memory cap, lists each skipped entry in `--json`
     (`skipped_candidates`) and `--explain` (`skipped candidates:`), and
     exits `1`.
  2. A codec chosen explicitly by the user (`--codec`, the GUI's
     single-codec selector, or a `codec:` format rule, including Zopfli)
     that runs out of memory stores that block uncompressed, emits a one-line
     warning naming the codec and the active memory cap, lists it in
     `--json` and `--explain`, and exits `1`. This fixes 0.2.4's two faults:
     a failed sample previously fell back without a warning, and Zopfli
     previously ended the process with `exit(1)`.
  3. Required allocations (dictionary training — which is on by default in
     all built-in profiles — input and block buffers, extraction, and
     verification) end the job with exit `5` without leaving an archive or
     temporary files. An archive written under a tight memory cap can be
     roughly twice its uncapped size.

<a id="d-0048"></a>
## D-0048 Scheduling: background priority, processor features, and what was evaluated (Phase 10)

- **Question:** which parts of the resource-aware scheduler were
  missing after D-0046, and which of its "where beneficial" items pay on
  this design (criterion 26)?
- **Decision (background priority):** `--background`, accepted by every
  CLI command, puts the process in Windows background processing mode
  (`PROCESS_MODE_BACKGROUND_BEGIN`: processor, I/O, and memory priority;
  elsewhere nice 10) before any work. The GUI setting
  `queue.background_priority` ("Background priority" in the Jobs panel)
  sets the below-normal priority class and raises the interface thread two
  levels, so job threads run at base priority 6 while the window stays at
  8, the normal level; background processing mode is not used there
  because it would also lower the window's I/O and memory priority.
  `sysinfo::set_process_priority`; a refusal is a warning and the work
  runs at normal priority.
- **Decision (processor features):** `sysinfo::system_info` reports the
  instruction-set extensions both the processor and the operating system
  support (CPUID, and XGETBV for the AVX and AVX-512 register state):
  `packer capabilities` (`processor.features`), the benchmark environment
  (CLI, JSON, GUI), and the About window. The libraries choose their code
  at run time themselves; Packer adds no first-party SIMD code. BLAKE3's
  SSE2, SSE4.1, AVX2, and AVX-512 implementations are compiled only for x86
  targets and its NEON implementation for ARM64 (before, the x86 files
  were compiled with x86 flags on every architecture; the ARM64 build is
  not verified here, Tier 3).
- **Evaluation (SIMD, i5-1135G7, MSVC 19.51 /O2, scratch programs over the
  pinned sources):**
  - BLAKE3, 256 MiB, best of 5, two rounds: AVX-512 4,485-4,905 MiB/s,
    AVX2 2,465-2,530, SSE4.1 1,111-1,157, SSE2 926-1,059, portable 336-388,
    all with the same digest. Runtime dispatch kept.
  - libdeflate on an 8 MiB log, best of 5, two rounds, paths selected
    with its test switch `LIBDEFLATE_DISABLE_CPU_FEATURES`: CRC-32
    19,162-22,695 MiB/s with AVX-512/VPCLMULQDQ, 13,180-16,532 with AVX2
    and PCLMULQDQ, 1,388-1,475 generic; Adler-32 21,870-24,570,
    13,645-17,437, 12,829-14,174; decompression 700-889 MiB/s on every
    path, because its BMI2 decompressor needs
    `__attribute__((target("bmi2")))`, which MSVC does not have. Runtime
    dispatch kept.
  - zstd: runtime BMI2 dispatch (`DYNAMIC_BMI2`) is compiled only by GCC
    and Clang; under MSVC BMI2 code needs `/arch:AVX2` for the whole
    library, which would stop the program on processors without AVX2, so
    the portable code is kept (the clang-cl preset gets the dispatch).
  - NEON: not measurable on this x64 host.
- **Evaluation (buffer reuse):** a zstd context reused for every block
  against a new one per block, as `src/codecs/zstd.cpp` does, on an 8 MiB
  log cut into 1, 4, and 16 MiB blocks (Packer's blocks are at least
  1 MiB), best of 3: level 3 compression 0.035/0.043, 0.043/0.034,
  0.033/0.034 s (new/reused), level 9 0.176/0.154, 0.168/0.172,
  0.221/0.229 s, decompression equal within 1 ms. No consistent gain, so
  contexts are not pooled; decoded blocks are reused through the reader's
  256 MiB block cache, and a whole-block sample encoding is reused as the
  result (D-0046).
- **Evaluation (asynchronous file I/O):** input is read on the
  coordinating thread while blocks encode on worker threads, so reading
  already overlaps encoding; in the Phase 10 profile reading, identifying,
  and deduplicating the sources corpus took 0.31 s of a 1.25 s creation
  without stream transforms. Extraction of many small files is bound by
  creating and renaming them (L-008, docs/benchmarks.md), which overlapped
  writes would not shorten. Not adopted (L-028).
- **Decision (bounds):** `extract --threads` and `verify --threads` start
  at most 256 decoding threads, like creation; the GUI queue holds at most
  1,000 jobs (`Model::kMaxJobs`; opening an archive is not counted) and
  refuses more with a message.
- **Correction:** closing the GUI with jobs queued wrote the job history
  file, flushed to the disk, once per cancelled job (37.7 s for 1,000
  jobs); it is written once (0.09-0.24 s).
- **Also found:** `full.RoundTrip.Codec.lz4` failed once in the clean
  a pre-0.1.0 clean checkout with "sparse layout differs": NTFS reported the
  range the test's generator had just written past the old end of its
  sparse file as unallocated, so the archive recorded a map without it;
  extraction wrote the non-zero bytes outside the map, as designed, and the
  restored file had the range. Reproduced in 9 of 150 generations under
  six concurrent generators; the generator now flushes the file before
  closing it (0 of 150).
- **Alternatives:** background processing mode in the GUI (lowers the
  window's I/O and memory priority too); a pool of codec contexts (no
  measured gain); overlapped I/O (no measured bottleneck); a disk-backed
  deduplication index and delta-base store instead of bounded in-memory
  ones (L-019, L-027).
- **Evidence:** `fast.SystemInfo.BackgroundPriorityModesAndProcessorFeatures`,
  `fast.GuiModel.BackgroundPrioritySettingLowersJobsAndIsKept`,
  `fast.GuiModel.TheJobQueueRefusesJobsBeyondItsLimit` (37.7 s before the
  history correction, 0.09 s after), `fast.Settings.RoundTripAndValidation`,
  `full.Cli.VerifyAtBackgroundPriority`,
  `full.Cli.CapabilitiesListProcessorFeatures`, `full.RoundTrip.Codec.lz4`.

<a id="d-0049"></a>
## D-0049 Security hardening: threat model, isolation, privacy, mitigations (Phase 11)

- **Question:** how does the threat model ([docs/threat-model.md](threat-model.md)) apply beyond the parsing rules of
  D-0014, D-0018, D-0021, and D-0032?
- **Threat model:** docs/threat-model.md lists the assets, the untrusted
  inputs, each threat with its controls and tests, the limits
  on untrusted archives, and the residual risks.
- **Isolation (evaluated, not adopted):** a statically built worker for
  the decoders would add an IPC protocol (a new parser of untrusted data)
  and copy each block across a process boundary. The decoders are pinned,
  built from source, bounded by declared-resource checks and allocation
  caps, and fuzzed under AddressSanitizer; libzpaq runs only the programs
  this build writes. In-process decoding is kept (L-029); a worker is the
  planned response to a decoder defect that cannot be fixed in place.
- **Privacy:** Packer opens no network connections, and
  `full.Security.ReleaseArtifactsAreHardenedAndOffline` checks that neither
  executable imports a networking library. Reports can be shared without
  names: `engine::report_without_names` replaces each name found under
  `archive`, `destination`, `item`, `path`, and `paths` by `<name N>`
  everywhere in the report (both separator forms, at path boundaries so a
  short name never replaces part of a word), then each other quoted name in
  a message by `'<name>'` (a quote opened after a boundary, so "the
  archive's" is not one) and each absolute path by `<path>`. CLI
  `--no-names`; GUI `reports.include_file_names` for exported reports
  (job history keeps full reports locally).
- **Mitigations:** third-party code was compiled without Control Flow
  Guard (dumpbin: guardN on 375 of 545 objects of packer.exe); the
  toolchain now adds `/guard:cf /GS` (`-fstack-protector-strong` with GCC
  and Clang) for every target, and guardN covers 545 of 545.
  scripts/verify-hardening.ps1 checks ASLR, high-entropy addresses, DEP,
  CFG, and CET compatibility.
- **Measured:** CFG on third-party code costs nothing measurable: a build
  with it and one without extracted the sources corpus (2,240 files) in
  3.48-4.43 s and 3.75-4.34 s, and created archives within run-to-run
  noise. The same measurement showed that where an executable lives
  matters on this host: one byte-identical packer.exe extracted that corpus
  in 5.52-5.98 s from the repository's build folder and in 3.17-4.57 s from
  a copy in a scratch folder (docs/benchmarks.md).
- **Evidence:** `full.Security.ReleaseArtifactsAreHardenedAndOffline`,
  `full.Security.VerifierRejectsUnhardenedExecutable`,
  `full.Security.VerifierRejectsNetworkingImports`,
  `fast.Report.NamesAreLeftOutConsistentlyAndMessagesLoseTheirPaths`,
  `fast.Report.RealCreationAndExtractionReportsKeepNoNames`,
  `fast.Cli.JsonReportsCanLeaveOutNames`,
  `fast.GuiModel.PolicyRulesInheritOverrideExplainAndReportExclusions` (export without
  names), `fast.Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently`.

<a id="d-0050"></a>
## D-0050 Crash recovery, reference archives, and an extract-only build (Phase 11)

- **Question:** how do crash recovery ([docs/threat-model.md](threat-model.md)) and decoder longevity
  ([docs/format/compatibility.md](format/compatibility.md), reference archives, an extract-only build) apply?
- **Crash recovery:** a killed process runs no cleanup, so its temporary
  files (`<name>.<12 hex digits>.packer-tmp`) stay. `create` and `extract`
  list the folders they write into once, before writing, and remove the
  temporary files left for their own outputs (an archive's name; the files
  an extraction writes), reporting each (CLI note, JSON `leftovers`, GUI
  message). Temporary files of other names are left alone. A file a running
  process still writes is kept and reported as a warning: Windows refuses to
  delete it because writers open it without sharing; POSIX writers take an
  advisory `flock` that the cleanup tests. Alternatives rejected: a scan of
  the whole destination tree (cost proportional to unrelated files, and it
  would remove other programs' or other jobs' files), and deletion by age
  (a slow writer would lose its output).
- **Reference archives:** tests/reference-archives/format-1.0 holds 38
  archives written by 0.1.0, one per codec, filter, and transform (the
  deterministic fuzz seeds) plus one per built-in profile, with a manifest of
  each archive's SHA-256 and every restored file's size and SHA-256 and
  every link's target. Sets are never regenerated; a format, codec, or
  transform version that writes something new adds a set. The test runs in
  the fast tier, so every build checks it; library upgrades must pass it
  (docs/format/compatibility.md).
- **Extract-only build (evaluated, not built):** encoders that separate
  cleanly are zstd's (1.01 MB of object files), Brotli's (1.26 MB),
  liblzma's (0.20 MB), libdeflate's (0.11 MB), LZ4HC (0.13 MB), and
  Brunsli's (2.94 MB): 5.6 MB of the 10.7 MB of third-party object files.
  zlib's encoder must stay (deflate-rebuild rebuilds original streams with
  it), and libbsc, libzpaq, PPMd, and bzip2 keep encoder and decoder in the
  same sources. The full executable is already one static file that
  restores every archive without an installation or a network, so the
  saving does not justify a second registry configuration and a second set
  of library builds to test and ship.
- **Evidence:** `full.Cli.KilledRunsLeaveNoIncompleteOutput`,
  `fast.Archive.LeftoverTemporariesAreRemovedUnlessInUseOrUnrelated` (both
  fail when the cleanup matches nothing), `fast.Compat.ReferenceArchivesRestoreBitExactly`
  (fails on a changed digest, a missing or extra item, or a changed link
  target).

<a id="d-0051"></a>
## D-0051 Fault injection, multi-thread stress, and leak detection (Phase 11)

- **Question:** how are storage exhaustion, I/O errors, permission
  failures, allocation failure, and concurrency tested ([docs/build.md](build.md))
  without changing the system (no small volume, quota, or ACL changes)?
- **Fault injection:** `fs::testing::set_fault_hook` installs a function
  that the file layer asks before each open, read, temporary-file creation,
  and write; it returns an operating-system error code (Windows:
  ERROR_DISK_FULL, ERROR_CRC, ERROR_ACCESS_DENIED; POSIX: ENOSPC, EIO,
  EACCES) or 0. The error then takes the same path as a real one, including
  the system's message text. Nothing in the CLI or the GUI installs a hook,
  and with none installed the cost is one atomic load per call.
  Alternatives rejected: a size-limited virtual disk or an NTFS quota
  (administrator rights and system changes), an environment variable read
  by the shipped executables (a test switch reachable by users).
  Allocation failure is injected at the process level instead: the
  memory-capped CLI runs of D-0047 (a Job Object; POSIX RLIMIT_AS).
- **Stress:** six jobs run concurrently in one process for three rounds,
  each creating a deterministic archive on 2 to 64 threads, extracting it
  (or the single-threaded reference) on 1 to 16 decode threads, and
  verifying on 1 to 8; every archive must equal the single-threaded one
  byte for byte and every restored file its input. It runs in the full
  tier (about 6.5 s on this host; 4 consecutive runs passed).
- **Corruption sweep:** every byte of a 2.1 KB archive (header, two blocks,
  index, index copy, trailer) gets one flipped bit, and the archive is cut
  at every 13th length; each damaged copy is verified and extracted. The
  first run found 577 flips that verification did not report, all in the
  index copy: `verify` read only the index in use, so a damaged copy went
  unnoticed until the index failed too and recovery was impossible. Both
  verification modes now compare the copy with the index byte for byte
  and warn (exit 1) when they differ; afterwards all 2,276 damaged copies
  are reported. A flip inside the Zstandard-compressed index can leave the
  decoded index (which its checksum covers) unchanged; once seen (1 of 2,113
  flips) and harmless, it is allowed, bounded at 8.
- **Leak detection:** AddressSanitizer on Windows has no leak checker, so
  Debug builds with the Microsoft CRT register
  `full.Leaks.RepeatedJobsLeaveNoAllocationBehind` (`ctest --preset
  win-debug-full`): after a warm-up round, three rounds of creation (with
  deduplication, solid blocks, and the JPEG transform), extraction, both
  verification modes, inspection, and analysis must leave no normal block
  of the debug heap allocated (`_CrtMemCheckpoint`, `_CrtMemDifference`).
  Result: 0 blocks, 0 bytes; a planted 4-byte leak per round fails it
  (3 blocks, 12 bytes). Application Verifier was not used: enabling it
  writes Image File Execution Options registry keys, a system change.
- **Evidence:** `fast.Fault.*` (4 tests), `full.Stress.ConcurrentJobsOnManyThreadsAgreeWithOneThread`,
  `full.Corruption.EveryFlippedBitAndTruncationIsDetectedOrHarmless`,
  `fast.Corruption.VerifyReportsADamagedIndexCopy` (fails without the
  comparison).

<a id="d-0052"></a>
## D-0052 Sanitizers on clang-cl, processor paths, and analysis tools (Phase 11)

- **Question:** how are UndefinedBehaviorSanitizer, cross-configuration
  decoding (compilers, SIMD paths, thread counts), differential testing,
  Windows analysis tools, and code coverage ([docs/reports/coverage.md](reports/coverage.md)) carried out, and
  what did they find?
- **clang-cl build:** the clang-cl presets had been configured but never
  built. Building `win-clangcl-ubsan` with clang-cl 22.1.3 needed four
  changes, none of which alters MSVC output:
  - libdeflate 1.24 appends `,evex512` to its AVX-512 target attributes;
    Clang 22 removed that feature and ignores a target attribute naming an
    unknown one, so the AVX-512 functions did not compile. libdeflate omits
    the suffix when `__EVEX512__` is defined, which cmake/deps/libdeflate.cmake
    now does for Clang 22 and later.
  - `/Zc:preprocessor` and `/Zc:throwingNew` are MSVC switches that
    clang-cl rejects as unused under `/WX`; they are passed to cl.exe only.
  - `Decomposer::put` had `const Hint& hint = {}` inside the class that
    defines `Hint`, which Clang refuses (default member initializers are
    not usable there yet); an overload without the hint replaces it.
  - With clang-cl, the Microsoft STL routes `std::find` over a 16-byte
    trivially comparable struct (deflate-rebuild's zlib parameters) to a
    vectorized search that static-asserts on the size; `std::find_if` is
    used instead.
- **UndefinedBehaviorSanitizer** (`ctest --preset win-clangcl-ubsan-full`,
  every check fatal): the first run failed 47 of 419 tests, all from
  reports in third-party code; first-party code had none.
  - libbsc 3.3.12: misaligned 2-, 4-, and 8-byte loads and stores in LZP
    (`lzp.cpp:489`) and the range coder (`rangecoder.h:66/75`). libbsc is
    now built in its portable mode `LIBBSC_NO_UNALIGNED_ACCESS` everywhere,
    which replaces them with memcpy and the x86-64 LZP encoder with the
    generic one. bsc output changes by -16 to +116 bytes per corpus (logs
    identical; public-text 730,531 -> 730,515, binaries 5,994,520 ->
    5,994,636, sources 6,886,862 -> 6,886,848); creation and verification
    times stayed within the run-to-run spread (`--codec bsc --threads 1`,
    best of 3: logs 5.93/6.66 s, public-text 1.10/0.51 s, binaries
    5.13/4.09 s, sources 12.64/10.85 s, before/after). Archives written
    before still restore (`fast.Compat.ReferenceArchivesRestoreBitExactly`
    includes a bsc archive).
  - Excluded with cmake/ubsan-ignorelist.txt (L-030), one check per entry:
    alignment in the LZMA SDK's branch converters (`Bra86.c:149`,
    `Bra.c:516`: 32-bit reads at any address by design on x86, x64, and
    ARM64, with no switch) and in libbsc's portable range coder (memcpy
    through a possibly odd `unsigned short *`); pointer overflow in
    Brotli's block splitter (`block_splitter_inc.h:440`: an offset from a
    null pointer after a failed allocation, not used).
  - Snappy (`snappy.cc:2204`), found once the run got further: an empty
    block followed by tags made Snappy's writer compute offsets from the
    empty output's null buffer (fuzz seed replayed by `full.Fuzz.codec.Replay`).
    Packer's adapter now accepts an empty block only as the one-byte
    header the encoder writes and does not call Snappy for it.
    `fast.Snappy.EmptyBlockWithTrailingTagsIsRefused` fails under UBSan
    without the change.
- **Processor paths and differential testing:** Packer has no SIMD code of
  its own (D-0048). `full.SimdPaths.EveryProcessorPathGivesTheSameResults`
  builds test-only copies of BLAKE3 and libdeflate from the same sources
  and flags: BLAKE3's dispatcher with a helper that selects each
  implementation (portable, SSE2, SSE4.1, AVX2, AVX-512 on this processor),
  each checked against all 35 upstream test vectors and against the
  portable digests of ten inputs fed in uneven pieces; libdeflate with its
  test switch `LIBDEFLATE_DISABLE_CPU_FEATURES`, run once per path (widest,
  AVX2, SSE2/PCLMULQDQ, generic: feature sets 0x800003ff, 0x8000001f,
  0x80000003, 0x80000000), each run comparing CRC-32 and Adler-32 at four
  alignments with zlib's, inflating libdeflate's raw, zlib, and gzip output
  at levels 1, 6, 9, and 12 with zlib, and decoding zlib's output at levels
  1, 6, and 9 with libdeflate. All four runs print the same output digest
  (265ad3c8); a mutant that folds the feature set into the digest fails the
  test. zstd's BMI2 dispatch is compiled by Clang only and is covered by
  the compiler comparison below. Thread counts: D-0051's stress test.
- **Windows analysis tools:** MSVC AddressSanitizer (`win-asan-full`), the
  debug CRT heap (D-0051), MSVC code analysis (`win-analyze`, below), and
  the image checks of scripts/verify-hardening.ps1 (D-0049). Application
  Verifier was not used (registry changes, D-0051).
- **Compilers** (scripts/cross-config.ps1, MSVC 19.51 Release
  `build/win-release` against clang-cl 22.1.3 UBSan RelWithDebInfo
  `build/win-clangcl-ubsan`, which has zstd's BMI2 dispatch): tests/data,
  docs, and src (139 files, 1,897,109 bytes, copied once per run) archived
  with each of six built-in profiles by both builds on 1 and 8 threads with
  `--deterministic`. All four archives of every profile are identical byte
  for byte (Quick 877,060 bytes, Balanced 484,784, Maximum 404,507, Extreme
  349,677, Archive Preservation 468,956, Fast Extraction 649,248), and each
  build verifies and extracts the other's archive bit-exactly. The clang-cl
  build also restores the reference archives written by MSVC
  (`fast.Compat.ReferenceArchivesRestoreBitExactly` in its full tier).
- **Coverage** (scripts/coverage.ps1, `win-coverage`: clang-cl source-based
  coverage, Debug, now with the GUI, which builds with clang-cl too): the
  fast and full tiers (453 tests, 654 raw profiles) cover first-party code
  `src/` at 88.63% of lines (21,375; 2,430 missed), 92.30% of functions,
  84.15% of regions, and 74.04% of branches (docs/reports/coverage.md).
  Without the GUI: 91.90% of lines, 78.06% of branches. The least covered
  files are GUI rendering (`gui/views.cpp` 70.11% of lines, drawn only by
  the offscreen smoke run), the Windows interface glue (`gui/platform.cpp`
  41.77%, `gui/i18n.cpp` 33.33%), and `config/layout.cpp` (54%). No
  coverage threshold is enforced; the report is evidence, not a gate.
  The run found that `full.StaticLink.NoDuplicateSymbols` reported
  `gmtime_s` in two libraries: unoptimized clang-cl code emits that UCRT
  header inline function as a select-any definition, which the checker now
  recognizes like the printf family; the release build was not affected.
- **MSVC code analysis** (`win-analyze`: `/analyze` on first-party code,
  dependency headers excluded with `/analyze:external-`): 9 distinct
  warnings, none a defect. C6336 (`i % 2 ? a : b` in the GUI smoke run) is
  parenthesized for clarity; C28020 at identify.cpp:111 is a false positive
  (the index is bounded by the loop, `i < 256`); seven C6262 notes give
  stack frames of 16-111 KB (libzpaq's encoder and decoder objects in
  zpaq.cpp, PPMd state in ppmd.cpp, a 64 KiB inflate buffer in
  deflate_rebuild.cpp, a directory buffer in scan.cpp), within the 1 MiB
  default stack of every Packer thread (no thread sets a smaller one). The
  preset's first build also failed to link: Debug configurations linked
  incrementally, and CMake's second manifest pass duplicated the
  application manifest (CVT1100), so no MSVC Debug executable could be
  built; incremental linking is now off in every configuration.
- **Fuzzing** (`scripts/fuzz.ps1 -SecondsPerTarget 300` after these
  changes): all six targets 300 s, no new artifacts (index 767,217
  executions, archive 13,520, profile 34,923, codec 4,553, identify
  204,061, transform 11,094; builds shared the processor).
- **Evidence:** `full.SimdPaths.EveryProcessorPathGivesTheSameResults`,
  `fast.Snappy.EmptyBlockWithTrailingTagsIsRefused`,
  `ctest --preset win-clangcl-ubsan-full` 420/420, `ctest --preset
  win-asan-full` 419/419 (the memory-cap test disabled there with its
  reason), `ctest --preset win-release-full`, scripts/cross-config.ps1
  (6 profiles identical), docs/reports/coverage.md, the `win-analyze` and
  full `win-debug` builds.
- **Alternatives rejected:** patching the LZMA SDK and Brotli sources
  (Packer builds pinned upstream archives unmodified, D-0001); turning the
  alignment check off for all third-party code (it would hide the next
  library's defect); Application Verifier (system change); a coverage
  threshold as a gate (coverage is reported, not required).

<a id="d-0053"></a>
## D-0053 Release package: SBOM, user manual, and a reproducible zip (Phase 12)

- **Question:** what does the portable release package contain ([docs/release.md](release.md),
  [docs/dependency-vulnerabilities.md](dependency-vulnerabilities.md)), how is the software bill of materials produced, and how is the
  package shown to be complete and reproducible ([docs/feature-coverage-matrix.md](feature-coverage-matrix.md), criterion 30)?
- **Contents:** `packer.exe`, `packer-gui.exe`, THIRD_PARTY_NOTICES.txt,
  `sbom.spdx.json`, USER-MANUAL.md (docs/user-manual.md), README.md,
  CHANGELOG.md, and `portable.txt` (configuration beside the executables),
  in `packer-<version>-windows-x64.zip` with a `.sha256` file beside it.
- **SBOM:** SPDX 2.3 JSON, generated at configure time by
  cmake/PackerSbom.cmake from dependencies/manifest.cmake, the same source
  as the notices: one package per library this configuration links (the
  test-only GoogleTest is left out), with its version, pinned archive URL
  and SHA-256, SPDX license, homepage, a `pkg:github` package URL, and a
  CONTAINS relationship from the Packer package. scripts/package.cmake fills
  in the revision (`git rev-parse HEAD`, `-modified` when tracked files
  differ) and the creation time from the commit time (`SOURCE_DATE_EPOCH`),
  so a package names its commit and two packages of one commit agree. SPDX
  was chosen over CycloneDX because it is an ISO standard (ISO/IEC
  5962:2021) and needs no tool beyond CMake to write.
- **Reproducible zip:** the packaging script had never been run by a test,
  and it failed: CMake's date parser rejects the ISO 8601 value
  (`2000-01-01T00:00:00Z`) passed to `tar --mtime`. With that fixed, two
  packages of one build still differed: libarchive writes each file's
  modification, access, and creation time into the ZIP "UT" field and
  `--mtime` replaces only the first, and the DOS time field is local time,
  so the bytes also depended on the time zone. The script now sets all
  three times of the staged files to 2000-01-01 UTC (Windows: one
  PowerShell command; it is part of Windows, so nothing is installed) and
  runs `cmake -E tar` with `TZ=UTC0`.
- **Evidence:** `full.Package.PortablePackageIsCompleteAndReproducible`
  (Release builds with the GUI, no sanitizer, no coverage) packages the
  build twice into separate directories and requires: identical zip
  SHA-256s and a matching `.sha256` file; every file of the list above,
  with both executables identical to the build's; an SBOM that parses as
  SPDX 2.3 with a filled-in revision and creation time, where every package
  has a name, version, download location, license, and SHA-256 and the
  package names equal the library sections of the notices; and the
  packaged `packer.exe version` running from the unpacked folder. It failed
  on the three defects above before they were fixed.
- **Alternatives rejected:** a Python or PowerShell zip writer (Python is
  not required to build; `Compress-Archive` records times as well); leaving
  timestamps as they are and publishing one checksum per build (a second
  packaging of the same build could not confirm it); CycloneDX (needs a
  generator or hand-written schema handling and is not an ISO standard).

<a id="d-0054"></a>
## D-0054 Reproducible builds, code signing, and dependency vulnerabilities (Phase 12)

- **Question:** do two clean builds of one revision give identical
  artifacts ([docs/release.md](release.md)), how is code signing prepared without credentials,
  and what does tracking published vulnerabilities ([docs/dependency-vulnerabilities.md](dependency-vulnerabilities.md)) find?
- **Reproducibility measured:** the Phase 11 clean-checkout build
  (`%TEMP%\packer-clean-checkout`, pre-0.1.0 Phase 11 revision) and a clean rebuild in
  the working tree (same compiler, MSVC 19.51.36263; the sources that reach
  the executables unchanged since that Phase 11 revision) were compared object by object
  (`scripts/compare-builds.py`, debug records ignored). 529 of 536 objects
  outside the tests are identical; the executables contain no build or
  source path. The other 7 (cli.cpp, codec.cpp, bench.cpp, create.cpp,
  report_json.cpp, views.cpp, liblzma's lzma2_decoder.c) differ in 1 to 3
  instructions each, always `mov ecx,eax` against `mov rcx,rax` (or the
  reverse) before a masking `and`; one such instruction is 1 byte longer,
  so every later function in the executable moves. Compiling
  lzma2_decoder.c 8 and 10 times with one command in one directory gave
  both variants (2 of 8, 3 of 10), also with `/cgthreads1`: it is
  nondeterminism inside the compiler, not a path or flag difference. The
  7 test objects that differ also embed the source path on purpose
  (`PACKER_TEST_SOURCE_DIR`); tests are not shipped. A second pair
  (a pre-0.1.0 Phase 12 clean checkout against the same rebuild) gave
  531 of 536 shipped objects identical; a different five (profile.cpp,
  bench.cpp, content_map.cpp, create.cpp, decompose.cpp) differed, each
  again in 1 to 3 register moves and nothing else.
- **Linking:** relinking identical objects gave identical executables once
  the old PDB was removed first; with the old PDB in place the linker
  merges into it and the PDB signature (and the `/Brepro` hash derived from
  it) changes. Clean builds always start without a PDB.
- **Decision:** document the compiler's register-move choice as the
  remaining difference ([docs/release.md](release.md); L-031) and ship
  scripts/compare-builds.py so any other difference is found and named.
  Alternatives rejected: building releases with clang-cl (the MSVC build is
  the Tier 1 release configuration and the one benchmarked; clang-cl's
  determinism was not measured either); `/O1` or other code-generation
  switches to avoid the pattern (changes performance and is not known to
  remove it); comparing executables after normalizing the moved code (would
  hide real differences).
- **Code signing:** scripts/sign.ps1 signs with signtool (SHA-256, RFC 3161
  time stamp) and verifies, only with `-Enable` and credentials from
  environment variables (certificate thumbprint, or PFX and password, and
  the time-stamping URL); `scripts/build.ps1 -Sign` runs it before
  packaging. CI runs the signing steps only when the repository variable
  `PACKER_SIGNING_ENABLED` is `true`, with the PFX and password in secrets.
  Tested: disabled path (exit 0), enabled without credentials (exit 1),
  and `-DryRun` with placeholder values (prints the commands, password
  hidden). No certificate was created: that would change the user's
  certificate store.
- **Vulnerabilities:** all 18 shipped libraries were checked on 2026-11-24
  against advisory databases and release notes, and each advisory against
  the functions Packer calls (docs/dependency-vulnerabilities.md). Relevant:
  Brotli 1.2.0's decoder out-of-bounds write CVE-2026-111497 (fixed in
  1.2.1), and decoder fixes in Zstandard 1.6.0 (streaming decompression,
  refPrefix), Snappy 1.3.0 (length overflow), and libbsc 3.4.1 (QLFC
  overflow, one-byte-block read). Not relevant: zlib 1.3.2/1.4 and XZ
  5.8.3/5.8.4 fixes concern functions Packer does not call; libzpaq's
  reported issue is in lrzip's copy and the adapter only runs its own
  postprocessor programs. Updating needs new source archives downloaded,
  which needs maintainer approval here: recorded as L-032, with the
  update procedure in the same document.
- **C++26:** `win-release-cxx26` (`/std:c++latest`, MSVC 19.51.36263) builds
  with no warnings under `/W4 /WX` and passes 453/453 tests of the fast and
  full tiers.
- **Integration example:** docs/integration-guide.md's engine example is
  tests/tools/integration_example.cpp, run as
  `fast.Integration.EngineExampleRoundTrips`.

<a id="d-0055"></a>
## D-0055 Dependency updates for published decoder defects (post-release)

- **Question:** the vulnerability review of D-0054 found a relevant
  advisory (Brotli CVE-2026-111497) and decoder fixes in three other
  libraries (L-032). The maintainer approved downloading the new source
  archives on 2026-11-24 (Q-6). Can they be applied without changing what
  existing archives decode to?
- **Downloads** (release or tag archives; SHA-256 recorded in
  dependencies/manifest.cmake): Brotli 1.2.1
  (`98d35d11a78dc453aebb7d10c3748f3f73ff78c8267c0dc697b8631f67bf7e8f`),
  Zstandard 1.6.0
  (`2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8`, equal
  to the published `.sha256`), Snappy 1.3.1
  (`893f708a0bf4b5529d555ffcee390e940e932fcf90261f682604475a76cd0247`),
  libbsc 3.4.1
  (`49c98200c0cf7bb942bc0313afb28c7a775f843532b2ced80bbf57ecae2090d4`). The
  license files of all four are unchanged.
- **Recipe changes:** cmake/deps/snappy.cmake reads the version from
  upstream's `project()` line instead of a hard-coded 1.2.2, and defines
  the RISC-V vector macros 1.3.1 added (both 0). cmake/deps/libbsc.cmake no
  longer defines `LIBBSC_NO_UNALIGNED_ACCESS`: 3.4.1 removed the macro and
  reads and writes unaligned data through memcpy or an alignment-1 type, so
  its UndefinedBehaviorSanitizer exclusion (rangecoder.h) was removed too.
  Brotli 1.2.1 changes only decode.c, decode.h (a new error code,
  BLOCK_SWITCH), and version.h; the adapter reports decoder errors through
  `BrotliDecoderErrorString`, so it needed no change.
- **Same output for existing archives:** with `--codec X --deterministic`
  on the public-text, logs, and binaries corpora, Zstandard, Brotli, and
  Snappy encode byte-identical output before and after; libbsc 3.4.1 differs
  by a few bytes (public-text 730911 -> 730927, binaries 5995022 ->
  5994906, logs equal). 24 archives were cross-verified between the
  previous release executable and the new build with 0 failures (the new
  build extracts the old BSC archives identically), and
  `fast.Compat.ReferenceArchivesRestoreBitExactly` and the selftest
  known-answer vectors pass.
- **Verification:** configure and build with 0 warnings; fast 380/380 and
  full 454/454 (release, then again after the libbsc changes: 454/454);
  `win-asan-full` 420/420 with 0 AddressSanitizer reports;
  `win-clangcl-ubsan-full` 421/421 with 0 runtime errors and the libbsc
  exclusion removed; fuzz campaign of the affected targets, 300 s each
  (`scripts/fuzz.ps1`): `fuzz_codec` 13715 runs, `fuzz_archive` 26985,
  `fuzz_transform` 12307, all PASS with 0 new artifacts.
- **Decision:** ship the four updates; close L-032; remove L-032's
  exclusion from L-030. The benchmark tables are re-measured after the
  codec additions that follow (docs/benchmarks.md states which tables
  predate this update).

<a id="d-0056"></a>
## D-0056 More lossless algorithms; BCJ2 x86 branch conversion (post-release)

- **Question:** the maintainer asked on 2026-11-24 for more lossless
  algorithms: generic ones (Kanzi, Deflate64, and others) and ones for
  specific file types (named as examples: an oxipng-like PNG optimizer and
  UPX for Win32 executables), from C/C++ sources or purely static libraries
  only. Selected: Kanzi, Deflate64 (native), Zopfli, LZFSE, BCJ2 for x86
  executables, PNG scanline unfiltering, WAV audio through FLAC, and any
  other eligible method. Selecting a library approves downloading its
  release source archive. Which of these fit the bit-exact lossless invariant (every
  transformation restores the original bytes exactly), and how is the work
  divided?
- **Scope decision:** this supersedes the Phase 1 audit's exclusion of
  Zopfli, LZFSE, and Kanzi as redundant (docs/dependency-audit.md): the
  maintainer wants them available. Work is done in batches, each implemented,
  verified (full tier, the affected fuzz targets, sanitizers), and committed
  before the next: A, BCJ2 and Deflate64 (D-0057); B, PNG scanline
  unfiltering and bzip2 stream rebuilding; C, Kanzi, Zopfli, LZFSE; D, WAV
  through libFLAC and raw images through CharLS (JPEG-LS); then reference
  archives, documentation, and a benchmark re-run.
- **Not chosen:** UPX (GPL-2.0-or-later with an exception covering only the
  programs it compresses, and a packed executable is a different file: the
  original bytes would not be restored); oxipng, OptiPNG, ECT, and similar
  PNG optimizers (they rewrite the file, so its bytes change; oxipng is
  Rust); bzip3 (LGPL-3.0; `0x000B` stays reserved); LZHAM, Lizard, CSC,
  density (unmaintained); PPMd variant I (its public-domain sources are in
  the 7-Zip source package, not the pinned LZMA SDK; not downloaded);
  preflate (D-0030; no Rust toolchain may be installed).
- **BCJ2:** stream transform `bcj2-x86` (`0x0087` v1) from the LZMA SDK
  25.01 already pinned (Bcj2.c, Bcj2Enc.c added to the build; no download).
  The four BCJ2 streams (MAIN, CALL, JUMP, RC) are its parts, each
  compressed on its own; the inverse is the SDK decoder with strict size
  checks (docs/format/methods.md). It is a stream transform rather than a
  block filter because it has four outputs. Identification recommends it
  for x86 and x86-64 PE and ELF files, together with the `bcj-x86` filter.
- **Measured** (archive bytes, `--deterministic`, with and without
  `--set transforms.bcj2-x86=...`):

  | File | Input | Balanced without / with | Maximum without / with | Extreme without / with |
  |---|---|---|---|---|
  | packer-gui.exe (corpus) | 7967232 | 3074689 / 3075547 (+0.03%) | 2555138 / 2515875 (-1.54%) | - |
  | packer.exe (corpus) | 4967936 | 1889828 / 1891384 (+0.08%) | 1576056 / 1550298 (-1.63%) | - |
  | packer_gui_tests.exe (corpus) | 5922816 | 2164366 / 2171755 (+0.34%) | 1803586 / 1777906 (-1.42%) | - |
  | packer_unit_tests.exe (corpus) | 6964224 | 2386252 / 2398041 (+0.49%) | 1995891 / 1959383 (-1.83%) | - |
  | System32\shell32.dll | 7915104 | 3127535 / 3109610 (-0.57%) | 2645902 / 2575058 (-2.68%) | 2198109 / 2142837 (-2.51%) |
  | SysWOW64\shell32.dll | 6238952 | 2580362 / 2567314 (-0.51%) | 2185994 / 2123989 (-2.84%) | 1844209 / 1795144 (-2.66%) |
  | Git's usr\bin\bash.exe | 2449886 | 1313278 / 1312066 (-0.09%) | 1071121 / 1042538 (-2.67%) | 831180 / 815593 (-1.88%) |

  Under Balanced, zstd level 9 compresses the call and jump streams to
  about a third of their size (they are big-endian absolute addresses), so
  the split gains little; Maximum's and Extreme's LZMA-family and BWT codecs
  model them well.
- **Decision:** on in Maximum and Extreme; Balanced (and Custom, which
  starts from it) turns it off explicitly, keeping the `bcj-x86` filter.
  The transform is a stable public format (the 7z BCJ2 streams), so a
  preservation profile may enable it. Transform known-answer vectors can
  now store up to four parts (`TransformAnswer::more_hex`); BCJ2's vector
  is 1 KiB of synthetic x86 branches (`bcj2_kat_input`); every seventh
  target lies outside the buffer and stays relative.
- **Verification (batch A, with D-0057):** build with 0 warnings; full tier
  472/472 (263.1 s); fuzz campaign, 300 s per target: `fuzz_codec` 11797
  runs and `fuzz_transform` 12613 runs, PASS with 0 new artifacts, seed
  generation 0 failures; `win-asan-full` 438/438 with 0 AddressSanitizer
  reports. `win-clangcl-ubsan-full` first failed 25 of 439 tests:
  UndefinedBehaviorSanitizer reported unaligned 32-bit stores and loads in
  the SDK's Bcj2.c (`SetUi32`, line 270) and Bcj2Enc.c (`GetUi32`, line
  275), the same deliberate access on x86 and x64 that D-0052 excluded for
  Bra86.c and Bra.c; the other failures were runs reaching BCJ2 (self-test,
  seed generation, CLI archives of executables). Both files joined that
  alignment exclusion (cmake/ubsan-ignorelist.txt, L-030); the rerun
  passed 439/439 with 0 runtime errors (304.3 s).

<a id="d-0057"></a>
## D-0057 Deflate64 codec, native (post-release)

- **Question:** the maintainer selected Deflate64 (ZIP method 9). Is there a
  library to integrate?
- **Findings:** no permissively licensed encoder exists. 7-Zip's Deflate64
  encoder and decoder are LGPL-2.1; zlib's `contrib/infback9` is a decoder
  only (zlib license, unsupported contributed code). The format is small:
  DEFLATE with a 65536-byte window, distance codes 30 and 31, and length
  symbol 285 redefined as 3 plus 16 extra bits.
- **Decision:** a native codec `deflate64` (`0x000C` v1,
  src/codecs/deflate64.cpp), appended after the existing codecs in the
  registry so the codec indices of fuzz inputs stay valid. The encoder
  follows zlib's design and per-level limits (hash chains over the window,
  greedy parsing at levels 1-3, lazy matching at 4-9), with blocks of up to
  32768 symbols written stored, fixed, or dynamic, whichever is smallest;
  code lengths are limited to 15 (7 for the code-length code) by zlib's
  method. The decoder follows zlib's inflater rules for code sets
  (docs/format/methods.md). zlib's infback9 is compiled for the tests only
  (`packer_test_infback9`, not shipped) as an independent reader.
- **One defect found while testing:** the encoder first built the fixed
  literal/length code from 286 lengths; the canonical 9-bit codes depend on
  the count of 8-bit codes including symbols 286-287, so bytes 144-255 were
  written 4 codes too low. The generic codec round trips caught it; the
  fixed table now has all 288 lengths.
- **Measured** (archive bytes with `--codec <c> --level <n>
  --deterministic`; every archive extracted and compared equal):

  | Corpus (input bytes) | deflate 6 | deflate 9 | deflate 12 | deflate64 1 | deflate64 6 | deflate64 9 |
  |---|---|---|---|---|---|---|
  | public-text (2928371) | 922496 | 910713 | 888032 | 1003502 | 899251 | 889593 |
  | logs (33554674) | 7069810 | 6752376 | 6576025 | 8761765 | 7712399 | 7309902 |
  | binaries (25822208) | 9708766 | 9678331 | 9440959 | 10205156 | 9683655 | 9648811 |

  On the logs, libdeflate's DEFLATE parsing beats zlib's design: zlib 1.3.1
  itself (raw DEFLATE of the concatenated logs) gives 7739543 bytes at
  level 6 and 7356023 at level 9, slightly more than Deflate64's archives.
  Elsewhere the larger window wins at the same level.
- **Profiles:** no built-in profile enables it: Maximum and Extreme list
  stronger codecs, and Archive Preservation keeps DEFLATE for its wider
  decoder support. It is a stable public format with independent decoders
  (7-Zip, infback9, .NET), so a preservation profile may enable it;
  `--codec deflate64` selects it.
- **Verification:** with D-0056 (batch A): `fast.Deflate64.*` 5/5,
  `fast.Codecs/EveryCodec.*/deflate64`, and `full.RoundTrip.Codec.deflate64`
  in the full tier; `fuzz_codec` 11797 runs PASS; the codec known-answer
  vector (`selftest_vectors.inc`) decodes and is re-encoded identically.

<a id="d-0058"></a>
## D-0058 PNG scanline unfiltering, bzip2 rebuilding, part hints (post-release)

- **Question:** batch B of D-0056. PNG files and bzip2 data are common
  inputs that the generic codecs barely compress. How can they be stored
  smaller while the original bytes are restored exactly?
- **PNG findings:** deflate-rebuild (D-0027) already stores PNG image data
  inflated when zlib 1.3.1 reproduces it, but still filtered: each row
  carries the filter its encoder chose to help DEFLATE, which switches
  context from row to row. Optimizers such as oxipng rewrite the file, so
  they cannot be used (D-0056). Unfiltering is exact and needs only the
  image header, which the inflated data does not contain.
- **Part hints:** a transform can now name a transform for one of its parts
  and pass what that transform's forward needs (`PartHint`,
  `TransformContext::hint`; not stored in the archive). deflate-rebuild
  hints `png-unfilter` for the PNG image data and passes the 13-byte IHDR
  content. When the PNG has other zlib streams (iCCP, zTXt, iTXt), the
  image data is a sub-stream of the inflated part: the decomposer runs the
  hinted transform on that sub-stream first and separates it with
  container-split only when the transform applies, reusing that output;
  otherwise a "not applied" record names the sub-stream's offset.
- **png-unfilter:** stream transform `0x0088` v1, first-party code, a
  stable public format (PNG filtering), so preservation profiles may enable
  it. Its parts are the filter types and the pixels, either raw samples or,
  for 8- and 16-bit non-palette images, LOCO-I median predictor residuals
  with green subtracted from red and blue (docs/format/methods.md). The
  encoder estimates the filtered data, the raw samples, and the residuals
  with deflate level 1 on up to 16 row bands (4 MiB in all) and keeps the
  smallest; it does not apply when the filtered data is estimated smallest.
- **bzip2-rebuild:** stream transform `0x0089` v1 with the pinned libbzip2
  1.0.8 (already a dependency): bzip2 streams anywhere in a file that
  libbzip2 reproduces from their decompressed data and block size are
  stored decompressed; streams under 64 bytes, damaged ones, and ones from
  other encoders stay as they are. Identification's `bzip2-recompress`
  recommendation maps to it. pbzip2 files are sequences of such streams and
  are rebuilt stream by stream.
- **Measured** (archive bytes, `--deterministic`, with and without
  `--set transforms.<key>=false`; every archive extracted and compared equal
  file by file):

  | Corpus (input bytes) | Balanced without / with | Maximum without / with | Applied |
  |---|---|---|---|
  | 104 PNG files of installed applications (17083240) | 19120919 / 18858820 (-1.37%) | 15626352 / 15355910 (-1.73%) | png-unfilter 30 of 41 attempts: 15 raw samples, 15 residuals |
  | 19 bzip2 files of the public-text, logs, and binaries corpora (16993092; 62305253 decompressed) | 16996982 / 15478245 (-8.94%) | 16996982 / 9324167 (-45.14%) | bzip2-rebuild 19 of 19 |

  The PNG files cover the layouts: 40 RGBA, 30 RGB, 23 palette (1-, 2-,
  and 8-bit, 6 interlaced), 8 gray with alpha, 1 gray, 2 interlaced RGBA.
  deflate-rebuild reproduces 47 of the 104 (L-003); png-unfilter is
  attempted on those whose image data deflate-rebuild rebuilt. Under
  Balanced the PNG archive is larger than its input with or without
  png-unfilter: zstd level 9 compresses the inflated image data to more
  than its DEFLATE size (L-014). Creating the bzip2 archive took 21.5 s
  under Balanced instead of 0.5 s: every stream is compressed again to
  check it, again by the inverse check, and again by the archive's
  verification.
- **Decision:** both transforms are on wherever transformations are on
  (Balanced, Maximum, Extreme, Custom). Transform records for forward
  outputs without a result now read "the transform found nothing to
  rebuild or store more compactly" instead of naming a stream, which did
  not fit png-unfilter. Highly compressible PNG files can run out of the
  item's decomposition budget (64 times the file size) before png-unfilter:
  deflate-rebuild, container-split, and png-unfilter each count the image
  data (docs/format/methods.md).
- **Tests:** `fast.PngUnfilter.*` (7: every layout rebuilt from parts
  checked against an independent filter and predictor, header guards,
  choice of form, malformed inverse input, hints from deflate-rebuild,
  archives with and without a text chunk) and `fast.Bzip2Rebuild.*` (6:
  every block size anywhere in a file, streams it cannot reproduce, the
  expansion budget, malformed inverse input, identification and profiles);
  `fast.DeflateRebuildArchive.TransformedFilesExtractAndVerifyBitExactly`
  now expects png-unfilter's record for its test PNG, whose Sub-filtered
  rows stay smallest. Self-test known-answer vectors for both transforms
  were appended (the existing four are generated again identically); the
  transform fuzz target gets PNG and bzip2 samples, and forward inputs can
  carry a hint.
- **Verification:** build with 0 warnings; full tier 485/485 (257.7 s);
  fuzz campaign, 300 s per target: `fuzz_transform` 14886 runs (peak RSS
  590 MB) and `fuzz_archive` 29804 runs (307 MB), PASS with 0 new
  artifacts, seed generation 0 failures; `win-asan-full` 451/451 (793.3 s)
  with 0 AddressSanitizer reports; `win-clangcl-ubsan-full` 452/452
  (265.4 s) with 0 runtime errors; `packer selftest` 82 passed, 0 failed,
  4 skipped (the LGPL and Rust methods that are not compiled).

<a id="d-0059"></a>
## D-0059 Zopfli, LZFSE, and Kanzi codecs (post-release)

- **Question:** batch C of D-0056. The maintainer selected Kanzi, Zopfli, and
  LZFSE as additional generic codecs. How is each added so that its blocks
  decode exactly, within declared memory, from untrusted archives?
- **Libraries:** Zopfli 1.0.3 (Apache-2.0, the encoder library only), lzfse
  1.0 (BSD-3-Clause, encoder and decoder), and kanzi-cpp 2.6.0 (Apache-2.0),
  each from its release tag archive pinned by SHA-256 and built unmodified.
  Kanzi 2.5.3, the newest 2.5.x as first selected, was integrated first and
  replaced (below).
- **zopfli** (`0x000D` v1, extended tier, stable public format): raw
  DEFLATE written by `ZopfliDeflate`, decoded by libdeflate like the deflate
  codec, so every inflater reads it. Its one parameter is the iteration
  count, 1..15, default 15 (Zopfli's default). On two files of the
  public-text corpus, 15 / 100 / 1000 iterations gave alice29.txt 52379 /
  52373 / 52367 bytes in 0.6 / 2.6 / 21.8 s and kppkn.gtb 34723 / 34649 /
  34585 bytes in 1.3 / 5.3 / 48.0 s: more than 15 saved 0.01-0.2% for four
  times the time or more. Zopfli ends the process when an allocation fails
  (L-033).
- **Zopfli's small inputs:** the 300-second codec fuzz campaign (D-0016)
  stopped on its 10-second per-input limit in a zopfli round trip. Zopfli's
  search for block boundaries tries every split point of ranges under 1024
  LZ77 symbols and rebuilds the Huffman trees for each, a near-fixed cost
  per call that the fuzzer's address sanitizer and coverage counters
  multiply. Zopfli built alone (15 iterations) on 16 KiB pieces of eight
  corpus files (text, protobuf, HTML, a PDF, URLs, a log, an executable):
  with block splitting the slowest piece took 0.06-0.67 s, without it
  0.04-0.19 s, and one block per piece changed the output by -0.26% to
  +0.70%. So inputs up to 16 KiB are written as one DEFLATE block, and
  larger ones are split as before. The input that timed out now takes
  0.02 s of CPU instead of 0.94 s in the release build, and the codec
  fuzz replay 14.9 s instead of 489 s. The benchmark archives below are
  byte-identical before and after the change.
- **lzfse** (`0x000E` v1, extended tier, no stable public format: Apple's
  library is the only specification): one LZFSE stream.
  `lzfse_decode_buffer` does not say whether the stream ended or how much
  input it used, so cmake/deps/lzfse_decode_exact.c calls the library's
  `lzfse_decode` and returns its status with the bytes written and read;
  the adapter requires the end-of-stream block, exactly the raw size, and
  no trailing bytes. The recorded decode memory is a fixed `raw + 64 KiB`,
  so it does not depend on the build's layout of the 47368-byte decoder
  state.
- **kanzi** (`0x000F` v1, extended tier, no stable public format): one
  Kanzi stream, bitstream version 7, with the transforms and entropy coder
  of Kanzi's level 0-9. Kanzi's decoder allocates from the stream header,
  so the adapter parses the header first and accepts only the version,
  checksum setting, entropy coder, transform chain, block size, and data
  size that the stored parameters and the raw size imply, then decodes
  with one job. An Extreme comparison found its history window missing:
  deduplication leaves repeats within the smallest history of the
  candidate codecs to them (D-0034), and a codec reporting none switched
  that off for all of them (Extreme on public-text with kanzi enabled but
  never chosen: 29 chunks deduplicated, 0.4% larger); reporting the Kanzi
  block as the history restored the identical archive.
- **Kanzi 2.5.3 replaced by 2.6.0:** `full.Fuzz.codec.Replay` (500
  mutations of every codec seed) ended with heap corruption (0xC0000374)
  on one mutated level-3 kanzi stream: its header passed the checks, and
  Kanzi 2.5.3's inverse transforms corrupted the heap while decoding the
  blocks, where no adapter check reaches. Kanzi 2.6.0 lists hardening
  against invalid and tampered bitstreams, with bound checks in the ROLZ,
  LZ, LZP, and other inverse transforms. Until the maintainer approved the
  download (Q-7), kanzi was not compiled and `0x000F` was reserved (L-034,
  now closed). Each library built alone with a decoding harness: the
  stream (fuzz/regressions/codec/kanzi-2.5.3-heap-corruption.bin, now
  replayed with the other regressions) ended 2.5.3 with 0xC0000374 in 3 of
  3 runs, and 2.6.0 rejected it with an exception in 3 of 3. 2.6.0 writes
  bitstream version 7 and still reads 2.5.3's version 6; no archive with a
  version 6 kanzi block was released, so the method stays at version 1 and
  its decoder requires version 7. The header layout and the level table
  are unchanged.
- **Measured** (`packer bench --deterministic`, one run per candidate,
  archive bytes; every archive extracted and compared equal):

  | Candidate | public-text (2928371) | logs (33554674) | binaries (25822208) |
  |---|---|---|---|
  | zopfli | 948641 (9.9 s) | 6573550 (90.8 s) | 10640318 (126.3 s) |
  | deflate level 12 | 950930 (0.52 s) | 6576025 (9.1 s) | 10613532 (4.7 s) |
  | deflate level 9 | 974366 | 6752376 | 10892580 |
  | lzfse | 919662 (0.12 s, extract 0.020 s) | 8188489 (1.3 s, 0.085 s) | 10986939 (0.75 s, 0.075 s) |
  | zstd level 3 | 900568 (0.08 s) | 8085814 (0.47 s) | 10871334 (0.50 s) |
  | lz4 level 1 | 1468088 | 13182772 | 15476084 |
  | kanzi level 3 | 890376 (0.13 s, 0.033 s) | 7809022 (1.4 s, 0.21 s) | 10834165 (0.74 s, 0.098 s) |
  | kanzi level 7 | 742333 (0.45 s, 0.23 s) | 4711347 (6.8 s, 2.4 s) | 7952663 (7.7 s, 3.3 s) |
  | kanzi level 8 | 698291 (1.9 s, 0.98 s) | 4384213 (23.9 s, 14.5 s) | 5531622 (25.6 s, 11.8 s) |
  | kanzi level 9 | 692709 (2.7 s, 2.5 s) | 4237113 (32.5 s, 16.5 s) | 4211463 (41.1 s, 20.3 s) |
  | bsc | 753971 | 4719276 | 5994902 |
  | ppmd order 8 | 738837 | 4777428 | 9489869 |
  | lzma2 preset 9 | 777688 | 5903610 | 4318744 |
  | zpaq level 5 | 669546 (22.5 s, 12.6 s) | 4240105 (274.8 s, 150.5 s) | 4129902 (270.8 s, 130.9 s) |

  (compress and extract seconds in parentheses where they matter; zopfli
  and kanzi from one run after the changes above, deflate, lzfse, zstd
  level 3, and lz4 from a second, the others from a third.) Zopfli is
  0.24% and 0.04% smaller than libdeflate's level 12 on the text and the
  logs and 0.25% larger on the executables, at 10-27 times its time.
  LZFSE is 1.1-2.1% larger than zstd level 3 and slower to compress, and
  29-38% smaller than LZ4 level 1. Kanzi level 9 was 0.07% smaller than
  zpaq level 5 on the logs and 2.0% larger on the executables, in 11-16%
  of its compression and extraction time there, and 3.5% larger on the
  text; level 8 was 7.1-7.7% smaller than bsc on all three. Against 2.5.3,
  level 7 differed by 2-3 bytes per corpus, and level 9 was 3.3% smaller
  on the text, 6 bytes larger on the logs, and 23.9% smaller on the
  executables (5531854 bytes with 2.5.3).
- **Memory measured** (one thread, peak private bytes): Zopfli's encoder
  took 38 MiB more than a store run on an 8 MiB log file and 22 MiB more on
  a 4.7 MiB executable, so its memory note reads 20-40 MB per thread
  instead of an estimated 150 MB. Kanzi 2.6.0's decoder stayed within its
  recorded bound on an 8 MiB block, as 2.5.3's had: level 9 581 MiB (bound
  635), level 8 190 MiB (237), level 7 68 MiB (80).
- **Decision:** zopfli, lzfse, and kanzi are available for `--codec` and
  profiles, and no built-in profile includes them yet: Zopfli's gain over
  deflate level 12 does not pay for 10-27 times its time, and LZFSE does
  not beat zstd level 3 in size or compression speed. Kanzi's levels 8 and
  9 are smaller than Maximum's bsc and ppmd on all three corpora; whether they
  join Maximum or Extreme is decided with the profile benchmark re-run at
  the end of this extension, which measures the profiles as a whole.
  Preservation profiles may use zopfli (raw DEFLATE), not lzfse or kanzi.
- **Security review:** no published advisories affect the pinned Zopfli,
  lzfse, and Kanzi (docs/dependency-vulnerabilities.md); since their
  releases, lzfse has two README commits, and Zopfli changed zopflipng, its
  LodePNG copy, a Rust port, the Makefile, and a format string.
- **UBSan:** the first `win-clangcl-ubsan-full` run failed 22 tests and
  did not run 14 that depend on the seed corpus: Zopfli's match finder
  (lz77.c, GetMatch) loads `size_t` words at any address; LZFSE's decoders
  copy matches from `dst[i - D]` with unsigned `i` and `D`, an index that
  wraps around (lzfse_decode_base.c:241, lzvn_decode_base.c:452 and 458);
  and LZFSE's encoder computes `nstates >> (k - 1)` with `k = 0`
  (lzfse_fse.c:45). Both decoders reject a distance beyond the output
  already written before the copy (lzfse_decode_base.c:221,
  lzvn_decode_base.c:431), so the wrapped index lands inside the output;
  the shifted value goes to `delta1`, which the encoder uses only for
  states below `s0 = 0`, never. The library sources stay unmodified: LZFSE
  is built with `-fno-strict-overflow` by GCC and Clang, which defines the
  wrapping (MSVC does not optimize on pointer overflow), and the three
  checks are excluded for those files (cmake/ubsan-ignorelist.txt, L-030),
  which AddressSanitizer and the codec fuzz target still cover. Kanzi
  produced no report.
- **Tests:** `fast.Zopfli.*` (4: registration, zlib inflates the output and
  it is smaller than libdeflate level 9, inputs spanning several master
  blocks are one stream, inputs up to 16 KiB are one DEFLATE block),
  `fast.Lzfse.*` (3: registration, block kind follows the input,
  multi-block streams decode and nothing may follow the end),
  `fast.Kanzi.*` (6: registration, every level round-trips and needs its
  own parameters, one or four threads give the same stream, the header is
  checked before decoding, the Kanzi block is the history and can be
  limited, decode memory covers the context-mixing models), the generic
  `fast.Codecs/EveryCodec.*` cases including the parameter extremes,
  `full.RoundTrip.Codec.zopfli`, `.lzfse`, and `.kanzi` through the CLI,
  the link probe (18 libraries), the notices list, and the 2.5.3 crash
  input as a codec fuzz regression. Self-test known-answer vectors for the
  three were appended (the existing entries are unchanged).
- **Verification:** release build with 0 warnings; full tier 519/519
  (310.4 s); fuzz campaign, 300 s per target: `fuzz_codec` 10200 runs (peak
  RSS 540 MB) and `fuzz_archive` 38747 runs (309 MB), PASS with 0 new
  artifacts, seed generation 0 failures; `win-asan-full` 485/485 (1226.8 s)
  with 0 AddressSanitizer reports; `win-clangcl-ubsan-full` 486/486
  (337.7 s) with 0 runtime errors after those exclusions; `packer
  selftest` 91 passed, 0 failed, 4 skipped (the LGPL and Rust methods that
  are not compiled).

<a id="d-0060"></a>
## D-0060 WAVE PCM audio as FLAC (post-release)

- **Question:** batch D of D-0056. The maintainer named WAV via FLAC among
  the format-specific methods. How are WAVE files stored as FLAC so that
  extraction restores every byte and the stored stream decodes anywhere?
- **Library:** libFLAC 1.5.0 (BSD-3-Clause; the latest release,
  2025-02-11), from Xiph's release archive pinned by SHA-256 (equal to
  Xiph's SHA256SUMS), the library only: no libFLAC++, tools, or Ogg.
- **Method:** stream transform `wav-flac` (`0x008A` v1, extended tier,
  public format). It applies to RIFF WAVE files with integer PCM samples
  (format 1, or WAVE_FORMAT_EXTENSIBLE with the PCM subformat), 8 to 32
  bits, 1 to 8 channels, at least 4096 bytes of whole sample frames, and
  only when the FLAC stream is smaller than the samples. Two parts: the
  file without its sample frames (headers, other chunks, a trailing partial
  frame) and the FLAC stream; parameters are the data offset, the frame
  count, the channel count, and the sample size. The inverse decodes the
  FLAC stream and writes the samples back in the file's byte order, so any
  FLAC encoder's stream of the same samples rebuilds the same file: no
  encoder is pinned. Identification recommends it for PCM WAVE files
  before the delta filter. A data chunk that extends past the end of the
  file (an interrupted recording) keeps the whole frames the file holds,
  and the rest is stored as it is.
- **Encoder settings:** libFLAC's level 8 (its strongest preset). Measured
  with a separate harness on the 16-bit WAVE files of C:\Windows\Media
  whose format chunk comes first (12749128 PCM bytes): level 8 3698059
  bytes in 1.64 s, level 7 +0.56% in 1.11 s, level 6 +2.57%, level 5
  +4.21% in 0.57 s, level 8 with the exhaustive model search -0.67% in
  3.38 s; the exhaustive search doubles the time for 0.7%, so level 8 is
  used as it is.
- **Same stream on every platform:** the self-test re-encodes its
  known-answer vector and requires the identical stream, and deterministic
  creation is expected to give identical archives. libFLAC's encoder
  computes its LPC windows with `cosf` and its order estimates with `log`,
  whose last bits differ between C libraries (and, in the Windows CRT,
  between processors with and without FMA3, `_set_FMA3_enable`). The
  arithmetic-only windows instead cost 1.0-2.6% (welch 3795276, welch and
  triangle with the exhaustive search 3745023, with the precision search
  3734000 bytes, against 3698059). So libFLAC is compiled with a forced
  include (cmake/deps/flac/portable_math.h) that sends `cosf` and `log` to
  cmake/deps/flac/portable_math.c, which computes them with IEEE double
  arithmetic only (argument reduction, Taylor and atanh series in fixed
  order); with `FLAC__NO_ASM`, no intrinsics, and no floating-point
  contraction (already the project's settings), the encoder's output
  depends only on IEEE arithmetic. The library sources are unmodified. On
  this machine, six builds of the harness gave byte-identical streams for
  all files: MSVC and clang-cl, each with the CRT's functions and with the
  portable ones, and MSVC with the CRT's FMA3 paths turned off.
- **Measured:** the 70 WAVE files of C:\Windows\Media (19633150 bytes,
  all 16-bit PCM; the transform applied to all 70), `--deterministic`:
  Balanced 8738522 bytes without wav-flac (delta-of-delta and zstd level 9,
  1.15 s) and 5351216 with it (38.8% smaller, 2.25 s); Maximum 7327593
  (delta-of-delta and Brotli 11, 93.56 s) and 5350794 (27.0% smaller,
  2.14 s, since the FLAC parts are stored as they are). Extraction took
  0.29 s and 0.28 s against 0.19 s and 0.25 s without the transform, and
  every extracted file was identical to its original.
- **Decision:** wav-flac is on wherever transformations are on (Balanced,
  Maximum, Extreme, Custom; not Quick, Fast Extraction, or Archive
  Preservation, which turn transformations off).
- **Security review:** libFLAC 1.5.0 has no open advisory: CVE-2020-0499
  (decoder) and CVE-2021-0561 (encoder) were fixed in 1.3.4, CVE-2020-22219
  in 1.4.0, and the OSS-Fuzz reports in OSV were fixed before 1.5.0 except
  OSV-2024-678 in the flac tool's ReplayGain synthesis, which is not built.
  Of the 35 commits after 1.5.0, those in libFLAC change the encoder's
  padding checks, assertion order, inline definitions, and the FMA
  intrinsics (not compiled); none changes the decoder. The decoder sees
  archive data: its output is bounded by the recorded frame count (a frame
  beyond it aborts decoding), every frame is CRC-checked, and the transform
  fuzz target gets a WAVE sample.
- **Tests:** `fast.WavFlac.*` (6: registration as a stable transform;
  8, 16, 24, and 32 bits with 1, 2, and 6 channels, as format 1 and as
  WAVE_FORMAT_EXTENSIBLE, rebuilt exactly, with the FLAC stream decoded
  independently by libFLAC; a data chunk cut short keeps its whole frames;
  ADPCM, float, MP3, short, 8-bit noise, 12-bit, and AVI files are left
  alone; malformed parts and parameters, including flipped bits in the
  FLAC stream, fail cleanly; WAVE files archived and extracted exactly
  with the transform on and off), the identification and transform-status
  assertions, the link probe (19 libraries), the notices list, a WAVE seed
  for the transform fuzz target, and a self-test known-answer vector (the
  existing entries are unchanged).
- **Verification:** release build with 0 warnings; full tier 525/525
  (278.3 s; the first run failed `full.Fuzz.GenerateSeeds`, whose count of
  transform samples had to become 12 with the WAVE sample); fuzz campaign,
  300 s per target: `fuzz_transform` 19362 runs (peak RSS 588 MB) and
  `fuzz_archive` 33336 runs (331 MB), PASS with 0 new artifacts, seed
  generation 0 failures; `win-asan-full` 491/491 (1385.9 s) with 0
  AddressSanitizer reports; `win-clangcl-ubsan-full` 492/492 (358.7 s)
  with 0 runtime errors; `packer selftest` 93 passed, 0 failed, 4 skipped.

<a id="d-0061"></a>
## D-0061 Keeping the original when a transform does not pay (post-release)

- **Question:** the maintainer asked that data no technique makes smaller be
  kept as it is, so that an archive never inflates it. Blocks already fall
  back to stored raw bytes ([docs/optimizer.md](optimizer.md) "Bounded worst case"), but a stream
  transform that inflates data (deflate-rebuild, bzip2-rebuild) is applied
  whenever it reproduces the stream (L-014), and its parts can take more
  than the original compressed file. Measured on 104 real PNG files
  (17,083,240 bytes), Balanced: 18,858,822 bytes with deflate-rebuild,
  17,035,645 without it.
- **Decision:** a guard in the decomposer (decompose.cpp `guarded`), for
  files (depth 0) when `optimization.transform_guard` is on (the default;
  profile schema 5). The file's decomposition is recorded into a sink that
  holds streams and derived streams until the decision; lookups of streams
  the archive already holds go to the real sink, and their reuse is
  recorded as a reference. When a transform applied and the stored parts
  it reaches total more than the file and a 64th:
  - the parts are grouped by the solid lane `route_for` gives each, and each
    group and the file as it is (in its own lane) are estimated: chunks
    the group repeats (FastCDC with the profile's chunk sizes, XXH3 of each
    chunk; per stream in the file scope) cost a chunk descriptor, and the
    rest is measured with `optimize_block` under the profile's optimizer
    configuration on a sample (all of it up to 1 MiB, else four windows of
    256 KiB spread evenly) and scaled to its size;
  - index entries are added: 2 x (11 + 44) bytes per stored stream (stream
    and chunk descriptors in both index copies) and 2 x (11 + 32 +
    parameters + 5 per input) per derived stream;
  - the parts are kept when estimated smaller than the file as it is; they
    are not measured when their raw size already is. Otherwise the
    transform records become "not applied" with the note "not kept: its
    parts would take about X bytes, the stream as it is about Y", and the
    file is stored as it is.
  The recording is replayed in the order the decomposer made its calls, so
  an archive in which every transform is kept is the same as without the
  guard.
- **Parts that do not inflate the file are not measured.** A first
  version measured every applied transform. On four x86-64 programs
  (25,822,208 bytes, Maximum) it dropped bcj2-x86 from all four and the
  archive grew from 3,849,862 to 4,036,755 bytes: the estimate of one
  program as it is (with the bcj-x86 filter) was 4.2% below the size its
  block took (1,508,373 against 1,575,114 bytes), within the noise of four
  256 KiB windows, while BCJ2's gain on one program was 1.6% (1,550,380
  against 1,576,138 bytes archived), and larger across the four, whose
  main streams match each other after BCJ2 (the same libraries at other
  addresses). On the 70 WAVE files (Maximum) it kept wav-flac everywhere
  but took 117.48 s instead of 2.18 s, measuring each file with Brotli 11.
  A block its codecs do not shrink is stored raw, so parts no larger than
  the file cannot take much more than it; only inflating transforms can.
- **Deduplication in the estimate.** Without it, a gzip file of log text
  repeating every 96 KiB was stored as it is under an LZ4-only profile
  (174,274 bytes) although transformed it took 57,960 bytes: chunk
  deduplication finds the repeats beyond LZ4's window. The test keeps this
  case.
- **Measured** (`--deterministic`, guard on / off):
  - 104 PNG files, Balanced: 16,424,444 / 18,858,822 bytes (24 files
    transformed, 23 kept as they are; input 17,083,240), 44.35 s / 42.50 s; every extracted file was
    identical to its original.
  - 4 programs, Maximum: 3,849,862 / 3,849,862 (72.15 s / 79.22 s).
  - 70 WAVE files, Maximum: 5,350,794 / 5,350,792 (3.47 s / 2.18 s).
  - logs (33,554,674 bytes), mixed files (8,768,113), public-domain text
    (2,928,371), Balanced: unchanged (7,004,536; 4,927,161; 820,607).
  - sources (31,815,233 bytes), Balanced: 7,552,299 / 7,477,722 (without
    deflate-rebuild 7,757,164): six chart PNG files are kept as they are
    although together their inflated pixels compress far better than
    alone; the 11 chart PNG files of that corpus alone are 503,171 /
    879,779 bytes. The guard sees one file at a time (L-014).
- **Profiles:** schema 5 adds `optimization.transform_guard` (bool, default
  true; version 4 files migrate with it on). The GUI's Resources panel has
  the switch ("Objective and priorities"). Tests of decomposition mechanics on small synthetic inputs,
  which transforms do not pay on, turn it off.
- **Tests:** `fast.TransformGuard.KeepsATransformOnlyWhenItsPartsAreSmaller`
  (a gzip file of log text repeating every 96 KiB: Balanced keeps
  deflate-rebuild; LZ4 alone with deduplication keeps it; LZ4 alone
  without deduplication stores the file as it is, in the blocks of an
  archive made with the transform off; without the guard that archive is
  larger; all four extract exactly); `fast.Optimizer.BoundedWorstCaseOverhead`
  adds gzip, PNG, and WAVE files of random content, which transforms open,
  within the bound; the migration tests count the 4 -> 5 step. Tests of
  decomposition mechanics on small inputs (Decomposition,
  DeflateRebuildArchive, Bzip2Rebuild, WavFlac, Bcj2, and the nested seed
  archive) turn the guard off, each with a comment.
- **Verification:** release build with 0 warnings; full tier 526/526
  (291.4 s); fuzz campaign, 300 s per target: `fuzz_transform` 17091 runs
  (peak RSS 593 MB) and `fuzz_archive` 33650 runs (310 MB), PASS with 0
  new artifacts, seed generation 0 failures; `win-asan-full` 492/492
  (1151.2 s) with 0 AddressSanitizer reports; `win-clangcl-ubsan-full`
  493/493 (346.1 s) with 0 runtime errors; `packer selftest` 93 passed,
  0 failed, 4 skipped.

<a id="d-0062"></a>
## D-0062 Archive bombs (post-release)

- **Question:** the maintainer asked that exploits such as DEFLATE and ZIP
  bombs be caught and prevented. Two directions: archiving a bomb (an
  input that inflates far beyond its size, which stream transforms open),
  and extracting one (an archive that writes far more than it holds).
- **Audit, creation:** the parts of every level of a file's decomposition
  share one budget (`resources.max_expansion_ratio`, 64 times the file,
  and `max_expanded_mib`, at most 1 GiB; D-0032), checked by the
  decomposer and passed to deflate-rebuild and bzip2-rebuild as the most
  they may inflate; nesting stops at `max_nesting_depth` (8);
  container-split separates only disjoint pieces; deflate-rebuild scans a
  file in order, so overlapping ZIP entries (Fifield's construction) are
  inflated once; jpeg-brunsli refuses geometry beyond the budget before
  decoding. One gap: deflate-rebuild and bzip2-rebuild charged the budget
  only for streams they reproduced. A stream that inflated but was not
  reproduced, or that stopped at the budget, cost the work again for every
  such stream: a ZIP of 15 entries of 1 GiB of zeros each (15,655,942
  bytes, built by zlib level 9) made deflate-rebuild inflate up to its
  budget (about 960 MiB) once per entry: 22.05 s under Balanced
  (`--deterministic`); now every byte inflated counts, reproduced or not:
  1.86 s, and the archive is byte-identical (64,798 bytes).
- **Audit, extraction:** a block decodes to exactly its recorded size, and
  reconstruction of a derived stream is refused above 2 GiB held or 8 GiB
  produced (D-0032), so decoding is bounded per block and per stream. The
  output is not: chunk references may repeat (deduplication, D-0034), and
  entries may share a stream, so an archive of a few kilobytes can declare
  any size (a test builds one of 256 TiB). Extraction wrote until the disk
  was full (threat model, residual risks).
- **Decision:** before anything is written, extraction adds up the bytes
  the index declares for the selected files and their alternate streams
  and for hard links written as copies (a sparse file counts its whole
  size, since its sparse map is not trusted), without the files that
  `--existing skip` or `resume` keeps, and refuses (`limit_exceeded`,
  exit 5) when they exceed the destination volume's free space
  (`GetDiskFreeSpaceExW`, `statvfs` on the nearest existing directory) or
  `--max-output <MiB>` (`ExtractOptions::max_output_bytes`). The message
  gives the bytes, the multiple of the archive's size, and the limit.
  `--no-space-check` (GUI: "Check free space first") turns the free-space
  part off, for compressed or deduplicating volumes; a free space that
  cannot be queried is not checked. A dry run runs the same check and
  prints the bytes the extraction would write (`planned_bytes` in
  `--json`). `inspect` shows the content as a multiple of the archive
  (`expansion` in `--json`). Ratios alone are not refused: an archive of a
  disk image of zeros is legitimately thousands of times smaller than its
  content.
- **Tests:** `fast.Bombs.*` (8): a gzip file of 256 MiB of zeros and a
  bzip2 file of 64 MiB of zeros archived as they are, extracted exactly;
  a ZIP of 8 stored ZIP files of 8 gzip files of 4 MiB of zeros each (the
  layers of 42.zip): at most 4 inflated, the later layers refused by the
  remaining budget, extracted exactly; 64 central directory entries over
  one local file inflated once; 16 streams from libdeflate (which zlib
  does not reproduce) and 16 flushed bzip2 streams: with 4 MiB to spare,
  3 inflated after the first and kept as they are; a crafted archive of a
  few kilobytes declaring 256 TiB (1,024 entries sharing a stream of
  4,096 references to a 64 MiB chunk) refused before the destination is
  created, by free space, by a dry run, and by the output limit without the
  free-space check, and `inspect` shows the multiple; the output limit
  counts what the run writes, without the files `--existing skip` keeps.
- **Verification:** release build with 0 warnings; full tier 534/534
  (373.7 s); fuzz campaign, 300 s per target: `fuzz_transform` 13122 runs
  (peak RSS 580 MB) and `fuzz_archive` 30829 runs (319 MB), PASS with 0
  new artifacts, seed generation 0 failures; `win-asan-full` 500/500
  (1262.5 s) with 0 AddressSanitizer reports; `win-clangcl-ubsan-full`
  501/501 (309.3 s) with 0 runtime errors (its first build ran out of
  memory while the ASan tier ran beside benchmarks and was rebuilt with 3
  jobs); `packer selftest` 93 passed, 0 failed, 4 skipped.

<a id="d-0063"></a>
## D-0063 Compact index (post-release)

- **Question:** the maintainer reported that LZMA2 with a large dictionary
  (7-Zip ultra) still beats Packer on varied data. Measured per corpus
  (docs/benchmarks.md "Against 7-Zip ultra"): Maximum was already smaller
  on audio, logs, mixed files, public texts, PNG files, and a varied set of
  162 MB in 6,411 files (44,901,853 bytes against 47,081,184), and larger
  on sources (6,486,805 against 6,290,387) and binaries (3,849,862 against
  3,824,179). On sources the blocks were 6,069,231 bytes: the index,
  208,627 bytes stored twice, made the difference.
- **Audit:** the index body of sources was 1,069,295 bytes before
  compression. Per copy, compressed with zstd level 19: chunks 86,243 bytes
  (one BLAKE3-256 digest each, 71,552 bytes, and offsets and lengths
  between them), streams 10,350, entries 44,507 (names 9,234, timestamps
  14,497, the rest sizes, references, and record headers). Every file of
  one chunk stored its digest twice (as the chunk's and the entry's), its
  size three times (chunk length, stream size, entry size), and its chunk's
  offset and stream reference although they follow from the previous ones.
  Chunk digests are written but never read; verification uses entry,
  derived-stream, and block checksums. The index was compressed at zstd
  level 12, which missed most repeated digests: level 19 gave 151,264 bytes
  instead of 208,579 for the same body, in 0.37 s.
- **Decision:** format 1.1 adds mandatory feature `compact_index` (bit 3),
  which every archive written now sets, so they need a 1.1 reader (older
  readers refuse them by `min_reader` before reading the index): a chunk's
  offset is 0 when it starts where the previous chunk of its block ended;
  a stored stream has no size (the sum of its chunks) and its chunk ranges
  start at a zigzag-coded distance from where the previous range ended; a
  file has no size (its stream's), its stream is a distance from the one
  after the previous file's, and its digest is left out when it equals the
  stream's (a derived stream's digest, or the digest of the single chunk a
  stored stream is). Decoding checks every implied reference before use;
  stream sizes come from prefix sums. The index is compressed at zstd
  level 19 up to 16 MiB of body (about a second) and level 15 above.
  `analyze` models the index the same way. A repeat run of chunk
  deduplication splits the stream holding it and the stream it repeats,
  and stores the digest of a file whose stream that is; which streams the
  runs fall in is not modeled, so up to two implied digests per run are
  added to the upper bound and half of them to the expected size (without
  them, `fast.Dedup.AnalyzeEstimatesRepeatedChunks` found the upper bound
  4 bytes below the archive, 575,112 against 575,116; attributing the runs
  to the largest streams instead put the lower bound of
  `fast.Decomposition.AnalyzeEstimatesTheDecomposedArchive` 16 bytes above
  its archive, whose runs fall in parts of decomposed files).
  Profile setting `verification.redundant_index` (schema 6, default true,
  GUI "Second copy of the index") leaves out the secondary copy for users
  who prefer the smaller archive to recovery from a damaged index. Not
  done: truncating digests (they are the integrity contract and what
  `--existing resume` compares), dropping the second copy by default
  (limiting blast radius so damage to one region does not make payload
  unlocatable), delta-coding timestamps (about 5 KB per copy on sources
  for metadata-record changes).
- **Measured** (single runs; sizes exact): sources Maximum 6,304,061 bytes
  (index 117,255 per copy), 6,186,808 with one copy, against 6,290,387 for
  7-Zip; the varied set Maximum 44,362,255 (index 344,840 per copy, from
  614,591) and Balanced 51,071,173 (from 51,602,603); binaries Maximum
  3,849,574. Both Maximum archives extract identical to their inputs.
- **Tests:** `fast.Format.CompactIndexImpliesSizesOffsetsAndDigests`
  (offsets, sizes, and digests restored, the encoding canonical, an
  implied digest from a stream of two chunks refused as corrupt),
  `fast.Archive.ArchivesUseTheCompactIndexOfFormat11` (format 1.1,
  `min_reader` 1.1, restores), `fast.Engine.TheSecondIndexCopyCanBeLeftOut`
  (no secondary record, smaller by one index record, extracts); every
  `format-1.0` reference archive still restores
  (`fast.Compat.ReferenceArchivesRestoreBitExactly`).
- **Verification:** release build with 0 warnings; full tier 539/539
  (281.8 s); fuzz campaign, 300 s per target: `fuzz_index` 1605805 runs
  (peak RSS 272 MB), `fuzz_profile` 102738 runs (571 MB), and
  `fuzz_archive` 45420 runs (323 MB, on the final build), PASS with 0 new
  artifacts, seed generation 0 failures; `win-asan-full` 505/505
  (1302.3 s) with 0 AddressSanitizer reports; `win-clangcl-ubsan-full`
  506/506 (369.3 s) with 0 runtime errors; `packer selftest` 93 passed,
  0 failed, 4 skipped. The first run of the chain failed 3 tests in each
  build (two migration counts one short for schema 6, and the analyze
  bound above), the second `full.Cli.MemoryCapEndsWithADocumentedExitCode`
  (D-0065) and the estimate of decomposed archives; all were fixed before
  this run.

<a id="d-0064"></a>
## D-0064 Index bombs (post-release)

- **Question:** following the maintainer's note on archive bombs (D-0062),
  can a small index make the reader itself work without bound?
- **Audit:** chunk ranges may repeat and overlap (D-0034), so the chunk
  references a stream makes are not bounded by the chunks the index holds:
  validation summed every stream's chunk lengths by walking each chunk of
  each range, and so did `inspect` (reference counts), the content map
  (attributing blocks to files, following derived streams without
  memoizing them, so a chain of streams each reading the one before twice
  doubles at every level), and the reader's block planning. An index of a
  few kilobytes repeating a range over 100,000 chunks 100,000 times made
  validation take 10^10 steps.
- **Decision:** validation takes one step per range: lengths from prefix
  sums, highest blocks from a tree of maxima over the chunks. When it opens
  an archive, the reader counts the chunk references the index implies,
  each stored stream's ranges once plus every file's, alternate stream's,
  and block dependency's through derived streams per use (saturating), and
  refuses above `ReadLimits::max_chunk_references` (2^28, about 2 TiB of
  content at the default 8 KiB chunks) with `limit_exceeded`. Every other
  walk over the index is bounded by that count.
- **Tests:** `fast.Format.RepeatedChunkRangesValidateInTimeOfTheirCount`
  (10^10 references validate in milliseconds, a wrong size is still
  found), `fast.Archive.IndexesImplyingTooManyChunkReferencesAreRefused`
  (30 derived streams each reading the previous twice behind a one-byte
  file: 1,073,741,825 references refused, opened with a wider limit).
- **Verification:** with D-0063 (same runs).
- **Correction in 0.3.0:** an empty stream held no chunk and so counted as no
  reference, which let the same chain of derived streams over an empty stream
  through, although walking it takes as many steps. Each use of an empty stream
  now counts as one reference. The same test covers it.

<a id="d-0065"></a>
## D-0065 Thread stacks are committed when a thread starts (post-release)

- **Question:** the full test tier once ended
  `full.Cli.MemoryCapEndsWithADocumentedExitCode` with an extraction under
  a 25 MiB memory cap exiting 0xC00000FD (stack overflow) instead of 0 or
  5; 40 reruns of that extraction, 32 of them four at a time, exited 5.
  Why can running out of memory crash the process?
- **Found:** MSVC and lld-link write a stack commit of 4 KiB (0x1000)
  and a reserve of 1 MiB by default, so every thread commits its stack a
  page at a time as it grows. When a job object or the system refuses the
  commit, Windows raises a stack overflow in the growing thread instead of
  any error the program can handle. A probe program that exhausts its heap
  under a 20 MiB cap and then uses 256 KiB of stack on a worker and on the
  main thread exited 0xC00000FD in 3 of 3 runs as linked by default and 0
  in 3 of 3 runs linked with `/STACK:1048576,1048576`. Separately, the
  decode-ahead constructor (D-0046) started its threads in a loop: a thread
  that failed to start after others had started destroyed joinable
  `std::thread` objects, which ends the process.
- **Decision:** every first-party Windows executable is linked with
  `/STACK:1048576,1048576`: the 1 MiB reserve is unchanged and committed
  when a thread starts, so a thread either starts with its whole stack or
  does not start. Committed pages cost commit charge, not physical memory,
  until they are touched. A decode-ahead thread that cannot start stops
  decoding ahead like a failed decode (D-0047): the threads started finish
  their block and the extracting thread decodes the rest. A
  `std::system_error` with `resource_unavailable_try_again` (a thread
  that cannot start) reaching the command line exits 5, "cannot start a
  thread (out of memory or a thread limit)", instead of 6 as an internal
  error. `scripts/verify-hardening.ps1` requires the stack commit to equal
  the reserve. POSIX threads map their stacks without committing them,
  as before.
- **Alternatives:** a larger commit below the reserve (growth past it
  fails the same way); `SetThreadStackGuarantee` (reserves room to handle
  an overflow, not to avoid it).
- **Evidence:** `full.Cli.MemoryCapEndsWithADocumentedExitCode` (12-200
  MiB caps: exit 0, 1, or 5); `full.Security.ReleaseArtifactsAreHardenedAndOffline`
  ("stack committed when a thread starts: present" for packer.exe and
  packer-gui.exe) and `full.Security.VerifierRejectsUnhardenedExecutable`
  (reports "MISSING (0x1000 of 0x100000)" for an executable linked by
  default).
- **Verification:** with D-0063 (same runs, all of them on executables
  linked with the committed stacks).

<a id="d-0066"></a>
## D-0066 7-Zip's LZMA2 encoder as an alternative (post-release)

- **Question:** after D-0063 the binaries corpus was still 0.7% larger
  under Maximum than with 7-Zip ultra (3,849,574 against 3,824,179 bytes),
  and the sources corpus 0.2% (6,304,061 against 6,290,387). Packer's
  blocks there are LZMA2 from liblzma; 7-Zip writes the same format with
  its own encoder.
- **Measured:** the LZMA SDK 25.01's single-threaded `Lzma2Enc` (the
  encoder in 7-Zip) against liblzma 5.8 on the same input and dictionary
  (32 MiB), in a probe program that also decoded every SDK stream with
  liblzma: binaries with BCJ, 25,822,208 bytes: liblzma preset 9 4,032,990,
  9e 4,036,646; SDK fb 64 (7-Zip `-mx9`) 4,023,849, fb 273 with its default
  depth 4,016,246, fb 273 mc 512 4,014,796 (-0.45%). Sources, 31,815,233
  bytes: liblzma 9 6,349,983, 9e 6,328,734; SDK fb 273 mc 512 6,315,478
  (-0.54%). Logs, 32 MiB: liblzma 9 5,901,722; SDK fb 273 mc 512
  5,934,201 (+0.55%). Neither encoder is smaller everywhere.
- **Decision:** lzma2 gains parameter `encoder` (0 = liblzma, 1 = 7-Zip's
  encoder from the LZMA SDK, which is public domain and already linked for
  PPMd and BCJ2; its LzmaEnc, Lzma2Enc, and match-finder sources are now
  compiled single-threaded). The stream format and the decoder are
  unchanged; the parameter is stored (format 1.1, index 6) only so that
  reports and `inspect` show which encoder wrote a block. The SDK encoder
  takes the same settings: dictionary as recorded (the size it would infer
  from the input is not used, so the property byte is liblzma's), match
  length `nice_len` (it needs at least 5; `check_params` says so), depth,
  match finder, literal and position bits. Codecs can offer the optimizer
  alternatives, parameters writing the same format another way, which it
  samples next to the parameter variants around the best sampled
  candidate (stage 5, depth 2 and above: Maximum, Extreme); lzma2 offers
  the other encoder, 7-Zip's with the extreme preset's settings (fb 273,
  mc 512). The candidate whose sample is smaller is kept, so logs stay with
  liblzma. Not chosen: making the SDK encoder the default (larger on logs);
  a second method id for the same format.
- **Measured** (Maximum, `--deterministic --threads 2`, single runs):
  binaries 3,831,954 bytes in 23.3 s, two lzma2 blocks by 7-Zip's encoder
  (+0.2% against 7-Zip ultra; the blocks are 3,821,684 bytes, the rest is
  the index with a digest per chunk); sources 6,279,137 in 50.2 s (-0.2%).
  Both extract identical to their inputs.
- **Tests:** `fast.Lzma2.SevenZipEncoderWritesAStreamLiblzmaDecodes` (a
  different stream with the same property byte, deterministic, decoded
  whatever encoder is recorded, `nice_len` 4 refused for the SDK encoder
  only, the alternative offered), `fast.Optimizer.ExplorationTriesTheCodecsOtherEncoder`
  (Maximum samples `lzma2(preset=9,extreme=1,dict_log=0,encoder=1)` as the
  alternative), and every parameter extreme of every codec
  (`fast.Codecs/EveryCodec.EveryParameterExtremeRoundTrips/lzma2`) now includes the
  encoder.
- **Verification:** release build with 0 warnings; full tier 541/541
  (265.6 s); fuzz campaign, 300 s per target: `fuzz_codec` 15526 runs
  (peak RSS 545 MB) and `fuzz_archive` 39777 runs (334 MB), PASS with 0
  new artifacts, seed generation 0 failures; `win-asan-full` 507/507
  (1152.4 s) with 0 AddressSanitizer reports; `win-clangcl-ubsan-full`
  508/508 (342.8 s) with 0 runtime errors, the LZMA SDK encoder sources
  checked without exclusions; `packer selftest` 93 passed, 0 failed, 4
  skipped.

<a id="d-0067"></a>
## D-0067 Optional archive encryption (post-release)

- **Question:** Optional authenticated encryption ([docs/threat-model.md](threat-model.md)) uses
  established libraries, secure nonces, a memory-hard password KDF with its
  parameters in the archive, compression before encryption, authentication
  of structure as well as content, optional protection of metadata,
  cleared key material, the overhead reported, and passwords never taken
  from arguments or configuration ([docs/cli.md](cli.md)). Recorded until now as L-006.
- **Decision:**
  - libsodium 1.0.22 (ISC), built from source as one static library:
    Argon2id (`crypto_pwhash`), XChaCha20-Poly1305 IETF, `crypto_kdf`, and
    guarded memory (`sodium_malloc`). No primitive or mode of Packer's own.
  - Key hierarchy: a random 256-bit data key per archive, wrapped with
    XChaCha20-Poly1305 under the Argon2id key of the password and a random
    salt (zero nonce: that key encrypts one message), with the record's
    parameters and the archive identifier as associated data; block and
    index subkeys from `crypto_kdf` (ids 1 and 2, context "PKRAkeys").
    Default cost 3 passes and 256 MiB (libsodium's "moderate"); readers
    accept 1-16 passes and refuse more Argon2id memory than
    `ReadLimits::max_kdf_memory` (1 GiB) before deriving anything.
  - Sealing: payloads, after compression, in 1 MiB segments, each its own
    AEAD message with nonce (id, segment) and associated data naming the
    domain, the archive, the block, the position, and whether it is the
    last segment. Random access stays per block (a block is opened as it is
    decoded, also in the prefetch workers) and per segment within it; moving,
    reordering, truncating at a segment boundary, or substituting fails.
    Nonces cannot repeat: every archive has its own data key, a block id is
    sealed once, and archives are never extended in place.
  - Format: mandatory feature bit 32 (format 1.1) puts a 128-byte
    encryption record after the header (blocks start at 192); block and
    index headers keep their checksums, now over the sealed bytes, so
    damage is found without the password, and leave decoded sizes to the
    sealed index (`raw_size` 0). format-v1.md section 4.3 is normative.
  - Metadata is always sealed with the content when encrypting: names are
    often as sensitive as contents, and a plaintext-index mode would need a
    second authentication scheme (a keyed MAC over the index) for little
    use. "Optional protection of metadata" is met by encryption itself
    being optional.
  - Passwords: typed on the console with echo off (twice for a new
    archive) or read unbuffered from standard input with
    `--password-stdin`; never arguments or settings. The GUI asks in its
    Create panel (twice) and when it opens an encrypted archive; it keeps
    the password of the open archive for its extraction and verification
    jobs. All copies Packer makes are in guarded memory zeroed on release
    (`SecretBytes`); copies held by the console and by Dear ImGui's edit
    buffer are L-036. A wrong password, a missing one, and an altered key
    record are `authentication_failed`, exit 3.
  - Encryption and deterministic mode exclude each other (the key and salt
    are random); the writer, the CLI, and the GUI refuse the combination.
  - The creation report, its JSON (`encryption_overhead_bytes`), and
    `inspect` give the encryption overhead: the record plus 16 bytes per
    started segment of every block and index copy, part of the archive
    size.
- **Not chosen:** AES-256-GCM through OpenSSL (a far larger library and
  build for the same functions, and GCM's 96-bit nonces would need counters
  instead of the archive-unique (id, segment) pairs); libsodium's
  secretstream (sequential only: no random access to blocks); encrypting
  each file separately (leaks file count and sizes, and defeats solid
  compression and deduplication).
- **Measured** (sources benchmark corpus, 2,239 files, 31,815,233 bytes,
  Balanced, `--threads 2`, single runs): plain 7,376,671 bytes, created in
  7.20 s, extracted in 4.56 s; encrypted 7,376,989 bytes, of which the
  report gives 304 as encryption overhead (record and 11 tags), created in
  7.98 s (two Argon2id derivations: creation and post-write verification),
  extracted in 5.87 s, identical to the corpus (`packer_testtool compare`:
  2,486 items).
- **Tests:** `fast.Crypto.*` (segment round trips at 0, 1, and around the
  segment size; wrong password, other archive, altered parameters;
  flipped, moved, swapped, and truncated segments; record checksum,
  unknown kdf, memory and pass limits; fresh salt and key per archive),
  `fast.EncryptedArchive.*` (create, verify, extract with the password and
  content absent from the file; layout, block headers without decoded
  sizes, overhead as the reader and writer count it; refusal without or
  with a wrong password, nothing written; the KDF memory limit; another
  archive's key record; damaged sealed index falls back to its copy;
  deterministic refused), `fast.GuiModel.EncryptedArchivesAreCreatedAndOpenedWithAPassword`,
  `full.Cli.EncryptedArchivesTakeThePasswordFromStdinOrTheConsole` (exit
  codes and messages above, `--password` refused, names and contents not
  in the file), `full.Deps.StaticLinkProbe` (20 libraries), and the archive
  fuzz target's encrypted seeds.
- **Verification:** release build with 0 warnings; full tier 553/553
  (271.3 s); fuzz campaign, 300 s per target: `fuzz_archive` 35306 runs
  (peak RSS 321 MB, the encrypted seeds among its corpus) and `fuzz_index`
  1744591 runs (385 MB), PASS with 0 new artifacts, seed generation 0
  failures; `win-asan-full` 518/518 (1176.0 s) with 0 AddressSanitizer
  reports; `win-clangcl-ubsan-full` 519/519 (320.6 s) with 0 runtime
  errors, libsodium checked without exclusions; `packer selftest` 93
  passed, 0 failed, 4 skipped.

<a id="d-0068"></a>
## D-0068 JPEG-LS for photographic PNG images (post-release)

- **Question:** the ledger's next format-specific step after D-0067: does a
  dedicated lossless image coder beat png-unfilter's pixels under Packer's
  generic codecs on real PNG files, and if so, how is it chosen without
  coding every image twice?
- **Measured first** (separate harness, the 104-file PNG corpus of the 7-Zip
  comparison; the 79 non-palette, non-interlaced 8-bit images; sizes include
  xz of the filter types): best of filtered, raw, and median-predicted pixels
  under xz preset 6 9,037,044 bytes; JPEG-LS (CharLS 2.4.5, lossless) of
  every image, the best of its interleave modes and color transforms per
  image, 12,553,841; the smaller of xz and the JPEG-LS form chosen below per
  image 8,378,699 (-7.3%; -8.1% with the best JPEG-LS variant per image).
  JPEG-LS wins on 22 images, all photographs (-3% to -20%), and loses on
  screenshots and synthetic images by up to 8 times. Against Packer's own
  result (Maximum, single-file archives): 720x720 RGB 321,692 bytes (pixels
  under ppmd) against 303,396 with JPEG-LS (-5.7%); 490x405 RGB 252,234
  against 218,461 (-13.4%).
- **Selection:** deflate level 1, png-unfilter's existing estimate, does not
  separate photographs from synthetic images: choosing JPEG-LS when it is
  below k times the best deflate estimate is never better than -1.7% against
  the xz baseline (k = 0.70) and +7.5% at k = 0.75. Against the best xz
  preset 0 estimate it works: k = 0.80 gives 8,402,443 bytes (-7.0%, 15
  images chosen, 1 of them larger than its xz size), k = 0.85 -6.96%,
  k = 1.00 -6.4% (11 larger). k = 0.80 is used, the more conservative choice
  because Packer's codecs beat xz preset 6 on the other forms. The xz
  estimates (raw LZMA2, not the .xz container whose index code has an open
  advisory in the pinned liblzma) run only when the JPEG-LS stream of the
  sampled rows is also below 4/5 of the smallest deflate estimate, so
  synthetic images cost one JPEG-LS pass of at most 4 MiB.
- **Decision:**
  - CharLS 2.4.5 (BSD-3-Clause, the latest release, which fixes
    GHSA-mqrg-gfc8-73ff and GHSA-vx55-856r-qqxw), its library sources only,
    static, through its C interface (no exceptions).
  - png-unfilter version 2, predictor 2: the pixels input is one lossless
    JPEG-LS stream of the image. Green subtraction with a half-range offset
    is done before coding, so the stream is baseline JPEG-LS; it equals
    CharLS's HP1 color transform in size (720x720 RGB: 303,835 against
    303,844 bytes, the difference being HP1's marker) and is 0.2-1.1%
    smaller than subtraction without the offset. RGB and RGBA use line
    interleave, gray and gray with alpha interleave none (planes).
  - Applies to 8- and 16-bit non-palette, non-interlaced images up to
    100,000 pixels wide and high (CharLS's limit). The 16-bit case is
    covered by tests but not by measurement: the corpus has no 16-bit PNG
    files, and the same 4/5 rule decides for them.
  - Readers accept any lossless JPEG-LS stream of the recorded frame and
    interleave mode (preset coding parameters included) and refuse other
    frames, interleave modes, near-lossless scans, and color transforms.
  - The encoder decodes every stream it writes again and compares it with
    the pixels before using it. CharLS 2.4.5's sample-interleave encoder
    loses alpha values: `quad<T>` inherits `triplet<T>`'s `operator==`,
    which compares three components, so run mode continues past pixels that
    differ only in alpha (a 44x44 RGBA image: 40 bytes wrong, alpha 6 decoded
    as 0). Packer never uses sample interleave and refuses it on reading.
    Not reported upstream.
  - The self-test decodes every vector of a transform, older method versions
    included, and derives only the current version's vector again (a later
    encoder may choose differently: the version 1 vector's 32x16 RGB image is
    now stored as JPEG-LS). The version 2 vector is that image's JPEG-LS
    stream; the version 1 vector stays and still decodes. A second image (32x24
    RGB rings, median predictor) joins the fuzz seeds, so the transform and
    archive seeds cover both predictors.
- **Not chosen:** JPEG-LS for every image (12.6 against 9.0 MB on the
  corpus); a separate method (deflate-rebuild hands its image data to
  png-unfilter by name, and the forms share the filter types and the
  estimate); CharLS's HP color transforms (an HP extension, no smaller);
  JPEG XL lossless (D-0029); interlaced images (the passes would each need
  a frame; 8 of the corpus' 104 images).
- **Measured end-to-end** (the same 104 PNG files, 17,083,240 bytes, Maximum,
  `--deterministic --threads 2`, single runs): 15,316,099 bytes against
  15,501,899 before this change (-1.20%; 7-Zip `-mx=9` 16,774,649). Of the 30
  files png-unfilter applies to (deflate-rebuild must reproduce the rest's
  zlib streams first), 8 photographs are stored as JPEG-LS, among them the
  720x720 RGB image (pixels 303,835 bytes, against a 442,103-byte xz preset 0
  estimate). Created in 170.5 s; extracted in 3.14 s against 3.38 s for the
  earlier archive with the same build, both identical to the corpus
  (`packer_testtool compare`: 104 items). The earlier archive was written by
  the AddressSanitizer build of the previous commit, so its creation time
  is not comparable.
- **Tests:** `fast.PngUnfilter.EveryJpegLsLayoutIsRebuiltFromAnIndependentStream`
  (gray, gray with alpha, RGB, and RGBA at 8 and 16 bits, 1x1 to 37x29,
  streams written through CharLS's own interface with default and preset
  coding parameters), `fast.PngUnfilter.PhotographsAreStoredAsJpegLs` (the
  four color types chosen, smaller, exact; interlaced images never),
  `fast.PngUnfilter.InverseRejectsMalformedJpegLs` (empty, truncated, and
  raw streams, another frame, sample interleave, a near-lossless scan,
  predictor 2 for interlaced, palette, 4-bit, and over-wide images, 300
  mutated streams each refused or exact in size), the earlier
  `fast.PngUnfilter.*` and `fast.Selftest.*`, `full.Deps.StaticLinkProbe`
  (21 libraries), and the transform and archive fuzz targets' seeds.
- **Verification:** release build with 0 warnings; full tier 556/556
  (259.3 s); `packer selftest` 94 passed, 0 failed, 4 skipped (both
  png-unfilter vectors); fuzz campaign, 300 s per target: `fuzz_transform`
  21954 runs (peak RSS 587 MB) and `fuzz_archive` 47947 runs (317 MB), PASS
  with 0 new artifacts, seed generation 0 failures; `win-asan-full` 521/521
  (1261.0 s) with 0 AddressSanitizer reports; `win-clangcl-ubsan-full`
  522/522 (322.5 s) with 0 runtime errors, CharLS checked without
  exclusions.

<a id="d-0069"></a>
## D-0069 Opt-in content-fidelity canonical PNG re-encoding (post-release, maintainer decision Q-8)

- **Question:** PNG files written by encoders other than reference zlib
  (7-Zip, zopfli, oxipng, libdeflate, older zlib builds) are not reproduced
  byte-for-byte by `deflate-rebuild`, leaving `png-unfilter` and JPEG-LS
  unreachable even though the decoded image pixels are identical. Can an
  explicit opt-in fidelity mode re-encode such files into a canonical form
  while preserving bit-exact restoration as the unconditional default?
- **Maintainer decision (Q-8):** approved as opt-in `optimization.fidelity =
  "content"`, off (`"bytes"`) in every built-in profile.
- **Design:**
  - `transforms::png_reencode` (`src/transforms/png_reencode.cpp`): parses a
    well-formed PNG (signature, `IHDR` first with valid length, valid IEEE
    CRC-32 on every chunk, a single contiguous run of `IDAT` chunks holding a
    complete preset-dictionary-free zlib stream within the decomposition
    budget, `IEND` last with no trailing bytes), inflates the image data,
    re-deflates it with pinned zlib 1.3.1 (level 6, window 15, memLevel 8,
    default strategy) into one `IDAT` chunk with every non-`IDAT` chunk
    preserved verbatim, and re-parses and re-inflates the result to verify
    exact image-data equality before returning it.
  - `Decomposer` (`src/engine/decompose.cpp`): at depth 0, tries the original
    file first; only when no transform applies (or the transform guard keeps
    none) does it invoke the lazy re-encoding callback and decompose the
    canonical PNG, keeping it only when estimated smaller than the original
    under the transform guard.
  - Archive metadata record 14 (`m_content_origin`, optional; `ContentOrigin`
    kind `1`, original byte size, original BLAKE3-256) records that the
    stored entry is a content-identical re-encoding while the entry's stream
    size and digest cover the canonical bytes extracted.
  - Profile schema version 7 adds `optimization.fidelity` (`"bytes"` default,
    `"content"` opt-in); CLI (`create`, `list`, `extract`, `inspect`, JSON
    reports), `bench` round-trip verification, and the GUI (`Resources`
    Fidelity selector, explorer metadata, create/extract summaries) report
    re-encoded entries explicitly.
- **Measured (104 real PNG files, 17,083,240 bytes, `Maximum`):** 13,156,950
  bytes instead of 15,316,099 (-14.1%); creation 366 s (vs 170 s), extraction
  11.2 s (level 9 measured larger at 13,185,789 bytes and 66.2 s extraction).
- **Tests:** `fast.PngReencode.*`, `fast.ContentFidelity.*`,
  `fast.GuiModel.ContentFidelityReencodesPngsAndReportsThem`, and forward
  `png_reencode`, `fidelity-content.json`, and `content-origin.pkra` seeds in
  the transform, profile, index, and archive fuzz corpora.

<a id="d-0070"></a>
## D-0070 Shipped Windows builds by clang-cl, lld-link, and ThinLTO (post-release, maintainer direction)

- **Question:** the maintainer asked that Packer be compiled and linked by
  Clang and LLVM with high optimization instead of MSVC. Until now MSVC
  19.51 (cl.exe, link.exe, lib.exe; `/O2 /Ob2`, no link-time code
  generation) built every shipped executable, and clang-cl 22.1.3 only the
  UndefinedBehaviorSanitizer and coverage presets.
- **Facts checked first** (`clang-cl -###`, VS-bundled clang 22.1.3):
  clang-cl's `/O2` is LLVM's `-O3` with loop and SLP vectorization, so the
  optimization level needs no change; clang-cl keeps MSVC's relaxed
  aliasing (`-relaxed-aliasing`); `/fp:precise` becomes
  `-ffp-model=precise`, which allows contracting `a*b+c` into one rounding
  (`-ffp-contract=on`), and clang-cl rejects `-ffp-contract=off` after it
  (`-Woverriding-option`, an error under `/WX`). Without `/fp:precise` the
  driver's flags are the same except for contraction and the complex
  arithmetic range, which is given explicitly.
- **Decision:**
  - `win-release` (and the distribution and CLI-only presets derived from
    it) uses clang-cl, lld-link, and llvm-lib from one LLVM installation
    (the Visual Studio-bundled one under `scripts/msvc-env.cmd`).
  - `PACKER_LTO=ON`: every C and C++ object, first- and third-party, is
    LLVM bitcode (`-flto=thin`), archived by llvm-lib and optimized across
    modules by lld-link (ThinLTO, its optimization and code generation at
    `-O3` with `/opt:lldlto=3`). The configuration stops if the archiver
    or linker is not the LLVM one, since lib.exe and link.exe cannot read
    bitcode.
  - Floating point: `-ffp-contract=off` and
    `-fcomplex-arithmetic=full` instead of `/fp:precise` under clang-cl;
    `/fp:precise` stays for MSVC.
  - The instruction set stays baseline x86-64 (Windows 10 22H2 is Tier 1
    and runs on processors without SSE4.2 or AVX2); codecs with SIMD paths
    select them at run time as before.
  - Unchanged: static runtime (`/MT`), Control Flow Guard, `/GS`, CET
    shadow-stack compatibility, high-entropy ASLR, committed thread stacks,
    `/Brepro`, path mapping (`-ffile-prefix-map`).
  - MSVC stays a supported and tested toolchain: `win-msvc-release` builds
    the same configuration with cl.exe and link.exe and runs in CI with the
    full tier; AddressSanitizer, fuzzing, `/analyze`, Debug, and the C++26
    preset stay on MSVC.
- **Verified** (2026-11-25, one machine, 8 logical processors): both
  builds of one revision, 0 warnings each (`win-release` 9 min 42 s from
  clean, every object LLVM bitcode). `win-release-full` 564/564 and
  `win-msvc-release-full` 564/564; `scripts/cross-config.ps1` between the
  two builds: every built-in profile gives identical archives on 1 and 8
  threads, and each build verifies and extracts the other's archives
  bit-exactly. A review then found that lld-link runs the ThinLTO
  optimization and code generation at its default level 2;
  `/opt:lldlto=3` makes them `-O3` like the compiler. Rebuilt with it
  (2026-11-25/26, together with the D-0071 and D-0072 changes, which both
  builds below include): 0 warnings each, `win-release-full` 567/567,
  `win-msvc-release-fast` 488/488, `packer selftest` 94 passed, 0
  failed, 4 skipped on both; `verify-static.ps1` and
  `verify-hardening.ps1` PASS (`packer.exe` 8,722,432 bytes against
  6,526,976 from MSVC, `packer-gui.exe` 12,547,072 against 9,531,392; the
  cause of the larger size was not measured).
- **Speed** (2026-11-26, the `/opt:lldlto=3` build; a timing script kept
  outside the repository: `create --deterministic --no-verify
  --no-security`, then `extract`, every logical processor unless noted,
  3 rounds alternating the two builds, mean wall time; every pair of
  archives identical, every extraction bit-exact; MSVC -> clang-cl):

  | Corpus, profile | Create (s) | Extract (s) |
  |---|---|---|
  | sources, Quick | 1.55 -> 1.55 (0%) | 2.45 -> 2.37 (-3%) |
  | logs, Quick | 0.58 -> 0.49 (-16%) | 0.36 -> 0.18 (-51%) |
  | sources, Balanced | 7.43 -> 6.74 (-9%) | 2.71 -> 2.52 (-7%) |
  | binaries, Balanced | 1.31 -> 1.10 (-16%) | 0.10 -> 0.10 (+2%) |
  | binaries, Balanced, 1 thread | 1.08 -> 1.08 (0%) | 0.10 -> 0.10 (+3%) |
  | logs, Balanced | 1.42 -> 1.41 (0%) | 0.11 -> 0.09 (-17%) |
  | audio, Balanced | 2.54 -> 1.69 (-33%) | 0.31 -> 0.23 (-27%) |
  | mixed, Balanced | 2.39 -> 2.31 (-3%) | 0.55 -> 0.44 (-20%) |
  | public-text, Balanced | 0.27 -> 0.23 (-15%) | 0.04 -> 0.04 (-14%) |
  | public-text, Maximum | 4.15 -> 3.94 (-5%) | 0.32 -> 0.29 (-8%) |
  | mixed, Maximum | 29.88 -> 29.47 (-1%) | 1.24 -> 1.17 (-6%) |
  | binaries, Maximum | 22.59 -> 21.91 (-3%) | 0.32 -> 0.29 (-10%) |
  | sources, Maximum | 36.18 -> 38.35 (+6%) | 3.74 -> 3.29 (-12%) |
  | audio, Maximum | 2.47 -> 1.46 (-41%) | 0.24 -> 0.20 (-15%) |

  The largest gains are libFLAC (audio) and extraction, which is faster
  in 12 of 14 rows. The two slower extractions (binaries, Balanced) are
  0.10 s on both builds. Several rows vary as much as they differ: the
  standard deviation reaches 0.42 s for MSVC's logs/Quick extraction and
  5.8 s for clang-cl's sources/Maximum creation, so the +6% there and the
  -51% on logs/Quick are within the spread. An earlier run at ThinLTO
  level 2 (2026-11-25, same method, revision without D-0071/D-0072)
  showed the same pattern, including slower extraction in two rows
  (sources/Quick +9%, binaries/Balanced on 1 thread +21%).
- **Not chosen:** `-march=x86-64-v2` or higher (excludes Windows 10
  machines that Tier 1 covers); full LTO (`-flto`: one serial
  optimization and code generation of the whole program per link, not
  measured); `-ffast-math` or reassociation
  (changes bit-exact floating-point results); profile-guided optimization (needs a
  training run per release and makes builds depend on it).

<a id="d-0071"></a>
## D-0071 The memory limit is part of the derived archive identifier (post-release)

- **Question:** in deterministic mode the archive identifier is derived
  from the inputs and the settings that shape the output.
  `resources.max_memory_mib` was left out as a resource limit, but it
  shapes the bytes in three places: the open-block budget
  (`max(block, budget / 3)`) decides when open blocks are sealed early,
  the deduplication index holds `budget / 16 / 128` chunk digests, and
  the delta-base pool keeps `budget / 8` bytes of similar streams. Two
  archives of the same inputs with different memory limits could then
  differ while carrying the same identifier.
- **Observed:** a real MSVC CMake build tree (560,690,049 bytes, 4,431 files) under Maximum
  with `solid.block_mib=256` and `codecs.lzma2.dict_log=28`: 34,187,855
  bytes with the automatic memory limit and 34,184,884 bytes with
  `resources.max_memory_mib=8192`; the two archives' SHA-256 digests
  differ (474b748e... and b00beb4b...).
- **Decision:** the memory limit stays in the settings hashed for the
  identifier. Threads, temporary storage, candidate concurrency, and the
  candidate deadline stay out: they never change the bytes in
  deterministic mode (`scripts/cross-config.ps1` compares 1 and 8
  threads).
- **Verified:** `fast.Optimizer.DerivedIdentifierCoversTheMemoryLimit`:
  the automatic limit and 64 MiB give different identifiers, the same
  limit twice gives the same identifier, and a different thread count
  does not change it.
- **Not chosen:** making the three budgets independent of the memory
  limit in deterministic mode (fixed sizes would exceed small limits or
  waste large ones); the format and readers are unchanged either way.

<a id="d-0072"></a>
## D-0072 Static library members shared with object files; COFF objects in their own lane (post-release, maintainer report)

- **Question:** a real build tree (560,690,049 bytes, 4,431 files, an MSVC CMake build with `.git`) is
  32,428,221 bytes as a 7-Zip archive (LZMA2, 256 MiB dictionary, one
  solid block) and much larger as a Packer archive: 34,513,209 bytes
  under Maximum (292 s) and 52,725,670 under Balanced (13 s).
- **Facts checked first:** `.lib` files are 196.4 MB of the tree and
  `.obj` files 153.8 MB. The libraries are ar archives whose 1,139
  members (162,508,611 bytes) are COFF object files; 161,860,458 bytes
  of them are byte-identical to `.obj` files elsewhere in the tree, and
  33,857,807 bytes are the linker's symbol tables. Identification knew
  ar only as a whole (content group `executable`, no transformation)
  and had no COFF detector, so a library and its own object files went
  to different lanes (`executable` and `binary`) and so to different
  solid blocks, where chunk deduplication found most of each member but
  left the bytes at member boundaries and delta coding the rest. A
  larger window alone does not close the gap: Maximum with 256 MiB
  blocks and a 256 MiB LZMA2 dictionary gave 34,187,855 bytes (-0.9%).
- **Decision:**
  - ar archives (not Debian packages) recommend `container-decompose`.
    `container-split`'s layout walks the 60-byte member headers and
    offers members of at least 512 bytes; the linker's tables (names
    starting with `/` and no digit) and short import descriptors stay in
    the skeleton (docs/format/methods.md). The format is unchanged: the
    skeleton and pieces are interleaved as for TAR and ZIP.
  - These pieces are separated for sharing, not for a transformation, so
    `create` keeps them even when no transformation applies and when
    the depth limit leaves no level below. A member identical to another
    stream (or to an object file stored earlier or later) is stored
    once through the existing whole-stream sharing (D-0034).
  - COFF object files are detected from content: a file header with a
    known machine (x86, x64, ARM64, ARM Thumb-2), no optional header,
    not marked executable, sections and symbol table within the file,
    and a printable first section name; or the `/bigobj` header with its
    class identifier. Detection runs after every signature-based
    detector. Extension hints: `.obj` and `.lib`.
  - A new content group, `object`, holds COFF objects and ar archives
    (and so a library's skeleton), with the executable lane's codec
    preference. It is a `type:` pattern for format rules.
  - Objects get no branch filter: their call targets are relocation
    fields, usually zero until linking.
- **Verified:** `fast.ContainerSplit.ArMembersAreSeparatedForSharing`
  (layout, tables, import descriptors, small members, odd padding, round
  trip, damaged header); `fast.Decomposition.LibraryMembersShareTheObjectFilesStream`
  (with `max_nesting_depth = 1`, both members shared with the object
  files, every block in the `object` lane, verified and restored);
  `fast.Identify.GroupsAndTransformRecommendations` (COFF and ar
  samples). `packer analyze` on that build tree: 929 COFF object files
  (153,759,457 bytes, every `.obj` in the tree) and 34 ar archives (the
  33 `.lib` files and one without an extension). The build tree with this build
  (`--deterministic --no-verify`):

  | Profile | Before | After | 7-Zip |
  |---|---|---|---|
  | Balanced | 52,725,670 (13 s) | 46,643,096 (9 s) | |
  | Maximum | 34,513,209 (292 s) | 32,212,152 (248 s) | 32,428,221 |

  Maximum shares 1,619 streams (167,953,288 bytes); extraction restored
  all 4,431 files bit-exactly (SHA-256 of every file compared, 12 s).
  `win-release-full` 567/567 and `win-msvc-release-fast` 488/488 with
  these changes.
- **Not chosen:** separating only members already known to be identical
  to another stream (a library can be read before its object files);
  rebuilding the linker's symbol tables from the members (33.9 MB here,
  left to the codec); a branch filter for objects (not measured, see
  above).

<a id="d-0073"></a>
## D-0073 Format identification extended to 1,897 formats by a signature database (post-release, maintainer direction)

- **Question:** the maintainer asked that identification cover more than
  1,000 file format types. It reported 124 keys from hand-written
  detectors (src/analysis/identify.cpp), several of them generic
  (`source` for every programming language, `xml`, `zip`, `text`).
- **Decision:**
  - A signature database extends the detectors without replacing them
    (src/analysis/signatures.hpp/.cpp). A signature is a set of clauses
    that must all match the first 64 KiB of a file: `offset=hex` (bytes at
    exactly that offset) or `offset~end=hex` (anywhere in a window of at
    most 4,096 bytes), `??` for any byte, at least 3 fixed bytes for a
    standalone signature. The most specific matching signature wins
    (fixed bytes). Malformed patterns are never matched and are refused by
    the tests.
  - Order: the hand-written detectors first (they validate structure);
    then standalone signatures (src/analysis/signature_table.inc); then
    text detection; then refinements: a signature whose parent is the key
    a detector reported (zip, ooxml, odf, apk, ole, mp4, tiff, gzip, xml,
    json, text, script) names the format more exactly (`docx`, `epub`,
    `m4a`, `kml`, `geojson`, `dng`, `sh-script` -> `shell`), keeping the
    detector's structure, transformations, and existing compression unless
    the signature states one. Text formats are chosen by extension once
    the content is text, JSON, or XML (src/analysis/text_format_table.inc:
    `.rs` text is `rust`, `.csproj` XML is `msbuild-project`).
  - A standalone signature of fewer than 8 fixed bytes that are all
    printable is skipped when the file is text, so text beginning with
    `DOS`, `MAC `, or `P4` stays text.
  - Formats found in text keep the text content group and the text codec
    order whatever their category (`Classification::text_content`), so an
    ASCII PBM image, a SQL dump, or a PCD point cloud is compressed with
    the other text; this replaces the hard-coded list (svg, rtf,
    postscript, ihex, srec, fits). A textual extension does not report a
    mismatch for such a format.
  - Extensions remain hints only (content matched nothing), and only an
    extension claimed by exactly one format is a hint.
  - The hand-written detector reports VHDX (`vhdxfile`) as `vhdx` instead
    of `vhd`. The generic `source` key remains only for `.m` and `.v`,
    whose language is ambiguous (Objective-C or MATLAB, Verilog or Coq).
  - `packer formats [--json]` lists every format with its basis;
    docs/formats.md is generated from it by scripts/formats-doc.py.
- **How the entries were produced:** a workflow of 32 agents in 16 domains
  (raster, camera and medical, 3D/CAD, audio, video, archives and disk
  images, compression, executables, documents and fonts, data/database/GIS,
  firmware and system, security and web, games, text content, languages by
  extension, data formats by extension) proposed 2,272 entries with their
  sources (format specifications, libmagic, PRONOM, FFmpeg probes) and an
  independent verifier per domain checked each against its source and
  against the existing detectors, dropping 28 and correcting others. A
  merge kept one entry per pattern, dropped keys of existing detectors and
  extensions the detectors decide (yaml, toml, ini, md, ...). A second
  workflow (10 judges, 10 verifiers) decided which of 711 entries linked by
  a shared extension, description, or MIME type are one format: 244 keys
  were merged into another (byte orders, versions of one specification
  such as the 16 Python bytecode magics and 11 ProTracker MOD tags,
  plain/raw Netpbm, duplicates across domains), and two more were merged
  after the tests (`pcl-pcd`, `psp-ciso`). Variants of one format share
  its key and category and keep their own descriptions. The tables are
  maintained in the repository from here on; the tests below guard them.
- **Verified:** 1,897 distinct keys (`packer formats`): 124 detector
  formats, 967 standalone signatures, 398 refinements (text 148, xml 109,
  script 32, json 31, zip 21, mp4 17, ole 14, odf 14, ooxml 7, tiff 3,
  gzip 2), 408 text formats by extension; 1,577 signature entries and 453
  text entries. `fast.Signatures.*` (7): every pattern is well formed;
  every standalone signature identifies a sample made of its clauses (with
  its category); every refinement identifies its clauses placed into its
  parent's sample; every text format is chosen by each of its extensions;
  unique extensions are hints; short printable signatures leave text as
  text; over 1,000 distinct keys including every sample's.
  `fast.Identify.*` with the samples' new keys (`odt`, `docx`, `shell`,
  `cpp`). One fuzz seed per signature (`full.Fuzz.GenerateSeeds`, now
  2.3 s instead of 18 s because seeds are written without the atomic
  write-through commit; `full.Fuzz.identify.Replay` 71 s). Classification
  cost: `packer analyze` (no sampling) of a 4,431-file build tree, 7
  alternating runs: median 1.93 s before and 1.95 s after, once search
  clauses scan for their first fixed byte, exact clauses are checked
  first, and the text test runs only after a signature matched (the first
  version took 2.61 s against 2.21 s). The same tree now reports Clang
  precompiled headers (94 MB), an MSVC program database, MSBuild projects,
  Git pack files, CMake, shell, Perl, and Tcl scripts by name; Balanced
  archives it in 46,591,572 bytes instead of 46,643,096 (before D-0074).
  The executable grows from 8,722,432 to 9,190,400 bytes.
- **Not chosen:** linking libmagic (a run-time database file and its own
  parser, against the static single-executable rule) or PRONOM/DROID
  (Java); identifying by extension alone; keeping per-variant keys, which
  would count one format several times.
- **Limitations:** L-035 (entries checked against documentation, not
  against real files).

<a id="d-0074"></a>
## D-0074 Size guard for the balanced objective (post-release, maintainer report)

- **Question:** on the maintainer's build tree (D-0072) Balanced stored two
  blocks with lz4 where zstd 9 was several times smaller. Under
  size/(10 MB/s) + 0.5 x compression time + decompression time, the time
  lz4 saves on a 4 MiB block is worth about 46 KB of size, so on
  redundant data lz4 wins at many times zstd's size (measured on a
  synthetic 4 MiB block: lz4 128,388 bytes against zstd 18,440, and lz4
  won).
- **Decision:** under `balanced` (Balanced, Archive Preservation, Custom),
  the reference candidates are those modeled at 20 MB/s or faster
  (lz4, zstd up to level 15, bsc). A candidate whose stored cost exceeds
  1.10 x the smallest reference candidate's ranks after every candidate
  within that bound; the score orders each group. Every reference
  candidate is sampled before floor pruning, and the pruning bar is taken
  from sampled candidates within the bound, so pruning never removes the
  candidate the guard selects. Guarded candidates are noted ("ranked
  last: ... is more than 1.10 x ..."), and `objective_formula` states the
  rule. A 1.10 bound, not a different size rate: a rate change still lets
  a 3x larger lz4 win on very compressible data and brings lzma2 sampling
  back into Balanced. lz4 stays a candidate, so the codec reach used by
  chunk deduplication is unchanged (D-0034). No format change.
- **Verified:** `fast.Optimizer.BalancedSizeGuardRanksMuchLargerCandidatesLast`
  (a 4 MiB block of a repeated 1 KiB period with 0.1% of bytes changed:
  the same score without the guard, `custom_weighted` 2/1/2/0, selects
  lz4; Balanced selects zstd, more than 10% smaller, noted and decoded);
  `fast.Optimizer.BalancedDeterministicOutputIndependentOfThreadsAndConcurrency`
  (1 thread vs 8 threads and 4 concurrent candidates, identical archives);
  `fast.Optimizer.TrialsThatCannotBeSelectedAreNotSampled` and the other
  optimizer tests unchanged. The build tree (560,690,049 bytes, 4,431
  files; `--deterministic --no-verify`, same build with D-0073):
  46,591,572 bytes without the guard (5.8 s) and 44,914,404 with it
  (5.8 s), one of the two lz4 blocks now zstd; full verification passed
  (6,746 entries, 15 blocks).
- **Not chosen:** removing lz4 from Balanced (also raises the codec reach
  from 0 to zstd's window, so it changes deduplication as well); the
  plan's `codecs.zstd.long=1` for Balanced, not measured yet.

<a id="d-0075"></a>
## D-0075 Reproducibility of the clang-cl build re-checked (post-release)

- **Question:** L-031 and docs/release.md described the MSVC build; the
  shipped executables are built by clang-cl with ThinLTO since D-0070,
  and their reproducibility had not been measured.
- **Facts:** scripts/compare-builds.py did not run: the LLVM bitcode
  magic numbers in it had been written as non-ASCII characters (a Python
  syntax error), so it is fixed. Two clones of a pre-0.1.0 build (2026-11-29) in different
  directories, each configured and built clean (`win-release`): every
  bitcode object differs, and the executables (same size) differ in 2,119
  bytes: `.text` identical; `.data` holds RTTI and exception type names
  of types in anonymous namespaces, which the MSVC-compatible mangling
  names `?A0x<hash>` with a hash of the main source file's path; plus the
  debug directory and the checksum. A test file compiled in two
  directories gives the same hash with a relative path and different
  hashes with an absolute path, with or without `-ffile-prefix-map`
  (clang 22.1.3). The first clone, moved aside and built again clean in
  the same directory: 779 of 779 shipped objects, 68 of 68 test objects,
  and both executables identical (packer.exe 5dd7db627c1c7229, packer-gui.exe
  fc81fed50e176f4c, XXH64 by the script).
- **Decision:** document it: a release is reproduced by building the same
  revision from the same checkout path (L-031, docs/release.md, feature
  matrix row 30). CMake and Ninja give the compiler absolute source paths;
  a compiler wrapper that rewrites them to relative paths would make the
  build depend on a second program and is not worth it while rebuilding
  from the release path reproduces it exactly.
- **Not chosen:** turning off RTTI (exceptions still need type
  descriptors); building in a fixed directory (a requirement placed on
  every user's machine).

<a id="d-0076"></a>
## D-0076 Balanced: zstd window as large as the block (post-release)

- **Question:** the plan for the maintainer's build tree (step 3) proposed
  `codecs.zstd.long=1` for Balanced, expecting the zstd window to grow
  from 4 to 32 MiB.
- **Facts:** on the build tree (560,690,049 bytes, 4,431 files;
  `--profile Balanced --deterministic --no-verify`, pre-0.1.0 baseline build,
  44,914,404 bytes): `long=1` gave 45,162,110 (+0.55%) and took about
  7.0 s against 6.1 s. Per block, long-distance matching saved 481,425
  bytes on the six `object` blocks and cost 583,582 on the text blocks
  and 141,327 on the precompiled-header blocks. Separating its two
  effects: `window_log=27` alone gave 44,257,525 (-1.46%), with no block
  more than 3.9 KB larger; long matching on top of a 2^23 window gave
  45,546,280. The window helps; long-distance matching itself does not.
  `window_log=27` against the current Balanced, three alternating runs
  each, every archive verified:

  | Corpus | Balanced | window_log=27 | Change | Median time |
  |---|---|---|---|---|
  | audio | 5,347,422 | 5,347,494 | +0.00% | 1.50 / 1.55 s |
  | binaries | 7,633,622 | 5,332,322 | -30.15% | 1.12 / 0.85 s |
  | diverse | 50,802,000 | 50,630,158 | -0.34% | 20.94 / 21.28 s |
  | logs | 7,004,815 | 7,130,694 | +1.80% | 1.30 / 1.39 s |
  | mixed | 4,927,934 | 4,928,091 | +0.00% | 1.82 / 1.87 s |
  | public-text | 821,241 | 821,241 | 0 | 0.22 / 0.20 s |
  | sources | 7,399,558 | 7,363,344 | -0.49% | 6.13 / 6.17 s |
  | build tree | 44,914,404 | 44,257,525 | -1.46% | 7.86 / 7.94 s |
  | total | 128,850,996 | 125,810,869 | -2.36% | |

  The logs corpus (one 32 MiB block of log text) grows with the window
  at every step (2^23 +0.98%, 2^24 +1.64%, 2^25 +1.80%): the level-9 lazy
  matcher takes longer matches at distant offsets that cost more to code.
  The other gains need 2^24 or more (build tree: 2^23 -0.86%, 2^24
  -1.41%), so no window keeps both. Extraction of the build tree with 1
  and 8 decoding threads, two runs each: peak working set 303 and 432-433
  MiB for both archives, times within the runs' spread (8.8-10.2 s).
- **Decision:** the built-in Balanced profile (and Custom, which copies
  it) sets `codecs.zstd.window_log=27`. zstd limits the window to the
  frame's content size, so on 32 MiB blocks this is a 32 MiB window and
  `decode_memory` (the smaller of window and block) is unchanged; 2^27 is
  `ZSTD_WINDOWLOG_LIMIT_DEFAULT`, the largest window a zstd decoder
  accepts without being told otherwise, and covers blocks up to 128 MiB if
  `solid.block_mib` is raised. Deduplication is unchanged: lz4 keeps
  Balanced's codec reach at 0 (D-0034). No format change; window_log was
  already a stored parameter. The optimizer cannot choose the window per
  block: its 1 MiB samples are smaller than either window, so both give
  the same sample result, and compressing every zstd block twice in full
  would cost more time than the logs case saves.
- **Verified:** `fast.Optimizer.BalancedZstdWindowCoversTheBlock` (12 MiB:
  6 MiB of 16-letter random text repeated once; Balanced selects
  `zstd(level=9,window_log=27,...)` and stores it in less than 0.7 x the
  bytes of the same profile with the window automatic, which misses the
  repeat 6 MiB back; decoded);
  `fast.Optimizer.BalancedDeterministicOutputIndependentOfThreadsAndConcurrency`;
  scripts/cross-config.ps1, Balanced, binaries corpus and src/ (136
  files, 27,961,920 bytes): clang-cl and MSVC builds on 1 and 8 threads
  write identical archives (5,823,845 bytes), each verified and extracted
  bit-exactly by the other build. Fast tier 498/498, full tier 577/577.
- **Not chosen:** `codecs.zstd.long=1` (measured above); a window of 2^23
  or 2^24 (logs still +0.98% or +1.64%; 2^23 keeps 59% of the build-tree
  gain). Archive Preservation and Maximum are not changed here (not
  measured).

<a id="d-0077"></a>
## D-0077 Identification checked on real files: UTF-16 text, delimited text, markup without a declaration (post-release)

- **Question:** L-035 records that the D-0073 entries were checked against
  documentation, not real files. How does identification fare on the
  files of a real Windows machine?
- **Method:** `packer analyze <dir> --files --sample-mib 0 --json` over
  C:\Windows\System32 and the Windows Fonts, Media, Web, INF, Cursors and
  Help folders (21,268 files; pre-0.1.0 baseline build), then each file's format
  against the formats that claim its extension (`packer formats --json`):
  match, a different format, a generic result (text, unknown) for an
  extension some format claims, or an extension no format claims. Only
  counts per extension leave the machine's scratch directory.
- **Facts:** 7,845 files matched their extension's format. Most of the
  rest were correct (MUI resource files and type libraries are PE files;
  Windows `.man` files are XML event manifests, not troff pages) or had
  extensions no format claims. Four defects:
  1. UTF-16 text (INF, INI, VBScript, PowerShell data files, 1,697 files)
     was always `text-utf16`: the text rules (XML declaration, JSON, RTF,
     text formats by extension, refinement signatures) read 8-bit bytes.
  2. INF files whose lines had a consistent number of commas were `csv`
     (101); refinement signatures applied only to text no other branch
     claimed, which excluded csv and tsv. INF files with `[Version]`
     beyond the signature's 4 KiB window were plain text (26).
  3. RTF license files ending in one NUL byte were `unknown` (12): any
     NUL made text binary.
  4. XML without a declaration was text, and HTML pages containing an
     inline `<svg` element were `svg` (seen in the first part of the
     Program Files scan: 190 `.html`, about 900 MSBuild and template
     files, 136 `.xml`).
  Also, `packer formats` listed each key with its first entry's
  extensions only (`powershell`: ps1, without psm1 and psd1).
- **Decision:**
  - UTF-16 text is classified by the 8-bit text rules on a copy of the
    head with one byte per code unit (code units of 0x80 and above become
    `?`); a result other than plain text is taken, with the encoding in
    the evidence, and refinement signatures read the same copy. Plain
    UTF-16 text stays `text-utf16`.
  - csv, tsv, and UTF-16 text are refined like plain text.
  - One NUL terminating a whole file is not part of its text. Longer zero
    runs still make the head binary (an Amiga `DOS` block padded with
    zeros stays `amiga-dos`): among the System32 files that are text up
    to trailing zeros, every one ended in exactly one NUL.
  - Markup beginning with an element or comment, with an end tag or
    empty-element tag in the head, is XML (HTML with an `.html`/`.htm`
    extension); this is checked after the text formats by extension and
    the configuration and markup extensions, so `.md` with leading HTML
    stays Markdown. HTML is recognized before SVG.
  - `windows-inf` is also a text format by extension (`.inf`), as only it
    claims that extension.
  - `known_formats()` gives each key the extensions of all its entries
    (23 rows of docs/formats.md gain extensions; still 1,897 formats).
- **Verified:** the same 21,268 files with the new build: 9,827 match
  (+1,982), 479 differ (was 2,187); all 1,915 changed files move from a
  generic result to a specific one (text-utf16 -> windows-inf 1,482, ini
  110, powershell 75, vbscript 14, xml 13; csv -> windows-inf 101; text
  -> xml 76, windows-inf 26, html 2, xslt 2; unknown -> rtf 12), none the
  other way. `fast.Identify.Utf16TextIsClassifiedLike8BitText`,
  `fast.Identify.DelimitedTextIsRefinedAndTakesItsTextFormat`,
  `fast.Identify.OneTerminatingNulKeepsTextText`,
  `fast.Identify.MarkupWithoutDeclarationIsXmlAndHtmlWithSvgIsHtml`; each
  fails on the previous classifier. `fast.Signatures.*` unchanged. Fast
  tier 502/502, full tier 582/582.
- **Not chosen:** naming container content by a refinement's extension
  when its clauses do not match (`.jar` without a `META-INF/` first
  member): several refinements list their parent's own extensions
  (`bgzf` claims `.gz`, `ome-tiff` claims `.tif`), so every gzip or TIFF
  file would be misnamed; the 248 `zip` files named `.jar` in Program
  Files are two copies of LibreOffice extension packages without class
  files in the head. Allowing any run of trailing zeros (binary data
  padded with zeros would become text).

<a id="d-0078"></a>
## D-0078 XZ Utils 5.8.4 (post-release)

- **Question:** the vulnerability status (2026-11-24) listed two liblzma
  releases after the pinned 5.8.1: 5.8.3 (CVE-2026-34743,
  `lzma_index_append`) and 5.8.4 (GHSA-5qpq-xqfv-j9pg, the `.lzma`, lzip,
  auto, and MicroLZMA decoders after an allocation failure, plus index
  and threaded-decoder fixes). None is reachable through the raw LZMA2
  buffer functions Packer calls, so the update was left for a routine
  refresh. Can it be applied without changing any archive?
- **Download:** xz-5.8.4.tar.gz from the project's GitHub release,
  SHA-256 `0014c7886930454fe8bd4228665b51af55eeae560ea135c9c4cd33f55b2591d9`;
  its detached signature verifies with GnuPG as made by key
  3690C240CE51B4670D30AD1C38EE757D69184620 (Lasse Collin). `COPYING` is
  unchanged.
- **Source changes against 5.8.1:** the same files under `src/liblzma`
  and `src/common`; no encoder source changed (`lzma_encoder*`,
  `lz_encoder*`, the match finders, `lzma2_encoder.c`). The LZMA2
  decoder now lets the LZMA decoder read at most one byte past a chunk's
  compressed size, so corrupt input is rejected before it produces much
  output; `lz_decoder.c` clears the dictionary size before freeing it
  (the allocation-failure fix). Upstream CMake now adds `/W4` with a few
  warnings disabled for MSVC; the build stays at 0 warnings, as
  `packer_third_party_target` compiles third-party targets with `/W0`.
  cmake/deps/xz.cmake needed no change.
- **Same output:** `create --codec lzma2 --level 9 --deterministic` on
  shell32.dll, mshtml.dll, and docs/ gives byte-identical archives with
  the previous build (5.8.1) and the new one, and the new build verifies
  the previous build's archives; `fast.Compat.ReferenceArchivesRestoreBitExactly`
  passes.
- **Verification:** release build with 0 warnings; fast tier 502/502;
  full tier 582/582.
- **Decision:** pin XZ Utils 5.8.4 (dependencies/manifest.cmake); the
  vulnerability table lists no advisory affecting the pin.

<a id="d-0079"></a>
## D-0079 Directory walk without recursion (post-release)

- **Question:** `packer analyze <user-downloads>` ended with an
  access violation (0xC0000005) after about 100 s, single-threaded, and
  the AddressSanitizer build ended the same way without a report. What
  input causes it, and why?
- **Facts:** running `analyze` on each entry of the folder separately
  (120 s timeout each) isolated one CMake build tree containing
  `build_test\_deps\blend2d-build`, a directory hierarchy with `asmjit`
  directories nested 992 deep (1,986 directories, no files;
  the deepest path is 7,013 characters). The scanner visited each
  directory by calling itself, so the depth was bounded by the 1 MiB
  stack (more than 1 KiB per level: two frames with a directory listing,
  a scan entry, and two WIN32_FIND_DATAW copies). The process ended with
  an access violation rather than the stack-overflow code, and the
  AddressSanitizer build printed no report. `create` and the GUI's
  input scan use the same walk.
- **Decision:** both scanners (Windows and POSIX) keep the directories
  whose children are still to be visited on a heap-allocated stack. The
  visit order (depth first, children sorted) and the moments at which
  listing errors are reported are the same, so scan results and archives
  are unchanged: deterministic archives of src/, tests/, and docs/ are
  byte-identical before and after. The POSIX scanner leaves a directory
  among the ancestors (cycle detection) until its subtree is done, as
  before.
- **Verified:** on the 992-deep tree `analyze`, `create`, `list`,
  `verify`, `inspect`, and `extract` succeed (1,986 items restored, the
  restored tree is 992 deep); the previous build still crashes on it.
  `full.Stress.DeeplyNestedDirectoriesAreArchivedAndRestored` (1,200
  levels) ends with an access violation on the previous scanner and
  passes in 8 s. The POSIX scanner compiles without warnings under GCC 15.2
  (`-Wall -Wextra`, syntax check in WSL); it was not run on Linux here.
  Full tier 583/583 (it includes the fast tier).
- **Not chosen:** creating directories relative to an open parent handle.
  Windows resolves every component of an absolute path on each call, so a
  tree of depth n costs on the order of n^2 component lookups: extracting
  2,000 nested directories takes about 20 s, and 2,000 existence checks
  plus directory creations from Python take 10 s on the same disk. Trees
  this deep are rare and the cost is the operating system's, so the
  absolute-path functions are kept.

<a id="d-0080"></a>
## D-0080 Formats found on real files (post-release, maintainer direction)

- **Question:** the real-file scans of D-0077 left extensions that no
  format claims and files that were only `unknown`, `text`, `xml`, or a
  container. Which of them are formats with a reliable signature or a
  distinctive extension?
- **Method:** the clusters of the System32, Windows, user-folder, and
  Program Files scans (extension, identified key, count, sample paths)
  were split into eight groups (XML dialects, DER and key formats, binary
  resources, two groups of text dialects, application binaries, PE
  family extensions). For each group one agent read the real files, wrote
  table rows, and checked each row on the files with the engine's window
  rule and on the `packer` build; a second agent tried to refute each
  row (wrong offsets, a format already present, matches on other files,
  a row losing to a more specific one). 101 entries were proposed and
  checked on 39,824 file samples (counted once per entry); 97 survived
  review, and four more were dropped here: `windows-etl` (its clauses
  mixed hexadecimal and decimal offsets), Perl `.al` (the extension is
  also Business Central AL source), a ClickOnce bootstrapper manifest
  (its namespace also occurs in the XSD schema that describes it), and
  `.toc` for PE (generic; `.iltoc` and `.ildll` stay). Not proposed:
  extensions shared by unrelated formats or without a common structure
  (`.dat`, `.data`, `.pb`, `.nls`, `.lm`, `.def`, `.in`, `.lang`, `.tpl`,
  `.stl`, generic `.xml`).
- **Decision:**
  - 57 signature rows (49 new formats, among them `ms-catalog`,
    `pkcs7-der`, `x509-der`, CryptoAPI key blobs, `gettext-mo`, `qt-qm`,
    `chromium-pak`, `windows-pri`, `xaml-xbf`, `windows-pnf`, Inno Setup
    logs, `fon` as a refinement of `mz`, `nupkg`, `etw-manifest`, and
    app package manifests) and 26 text formats by extension (`wmi-mof`,
    `windows-rc`, `idl`, `t4-template`, `hunspell-aff`, `source-map`,
    `windows-inf-loc`, among others): 75 new keys, 1,972 in all.
  - Existing keys gain extensions their files carry: `pe` (`mui`,
    `winmd`, `pyd`, `rll`, `node`, `tlb`, `olb`, `iltoc`, `ildll`),
    `elf` and `macho` (`node`), `zip` (`jar`, for archives without a
    manifest first, which D-0077 leaves `zip`), `pdb-msf7`, `bplist`,
    `apple-plist-xml`, `msbuild-project`; `resx` gains a second row
    (root element, msdata schema, and `text/microsoft-resx`), because
    the first lost to `xsd` on all 1,823 `.resx`/`.resw` files;
    `vsixmanifest` gains a row for version 1 manifests, and
    `appxmanifest` is recognized by its namespace instead of only by
    extension.
  - The six text refinements that match markup (`msbuild-sdk-project`,
    `qt-resource`, `drawio`, `freemind`, `freeplane`, `sami`) also refine
    `xml`: since D-0077, markup without a declaration is `xml`, which the
    text refinements did not see, so SDK-style projects had become
    `csproj` (29 files in the user folders).
  - An `mz` sample (DOS executable) joins the identification samples, as
    `fon` refines `mz`.
- **Verified:** the same folders scanned again (files present in both
  scans; per-file format before and after):

  | Folders | Files | Changed | From a specific format | Match their extension |
  |---|---|---|---|---|
  | System32 | 18,893 | 5,324 | 0 | 8,081 -> 17,863 |
  | Windows Fonts, Media, Web, INF, Cursors, Help | 2,375 | 600 | 0 | 1,746 -> 2,346 |
  | User folders | 98,170 | 1,926 | 30 | |
  | Program Files | 197,868 | 15,990 | 502 | 166,413 -> 188,008 |
  | Program Files (x86) | 105,649 | 16,615 | 256 | 90,395 -> 99,483 |

  The System32 and Windows baselines are D-0077 scans; the others predate
  D-0077, so their changes include D-0077's (`svg` -> `html` 190, `text`
  -> `xml`). Much of the rise in matches comes from extensions newly
  claimed by existing keys (`.mui` and `.tlb` are `pe`). Every change
  from a specific format was reviewed: intended (`win-app-manifest` ->
  `dotnet-config` 253, `xsd` -> `resx` 189, `xliff` -> `android-xml` 85
  for Android `strings.xml`, `man` -> `etw-manifest` 12, `xsd` ->
  `vs-snippet` 1, a snippet whose text mentions XSD); `msbuild-sdk-project`
  -> `csproj`/`fsproj` (55), which the `xml` refinements above correct
  (each of these files is `msbuild-sdk-project` again when analyzed by
  the final build); and three Hunspell `.aff` files in Latin-1, which the
  text check rejects (more than 1% of their bytes are not UTF-8): they
  were the forensic `aff` by extension hint and are now `unknown`, as two
  formats claim `.aff`. Files whose result was generic for a claimed
  extension fell from 5,592 to 554 (Program Files) and 1,961 to 115
  (Program Files (x86)). `fast.Identify.MarkupWithoutDeclarationIsXmlAndHtmlWithSvgIsHtml`
  checks an SDK project without a declaration, `fast.Signatures.*` checks
  every new row on its generated sample. Full tier 583/583.
- **Not chosen:** classifying 8-bit text in legacy code pages (the Latin-1
  `.aff` files) as text: a lower threshold for non-UTF-8 bytes would also
  accept binary data with few control bytes, and needs its own real-file
  check.

<a id="d-0081"></a>
## D-0081 Report text that is not UTF-8 (post-release)

- **Question:** `packer analyze <user-downloads> --files --json`
  (with the D-0079 fix) ran for 6,649 s and then ended with exit code 6,
  `internal error: [json.exception.type_error.316] invalid UTF-8 byte at
  index 60: 0x91`, and wrote no report. Where does text that is not UTF-8
  come from, and where else can it reach a JSON report?
- **Facts:** nlohmann::json refuses to write a string that is not valid
  UTF-8. Identification copied the name of a ZIP file's first member into
  the classification's structure text; ZIP names are often in a legacy
  code page (0x91 is a Windows-1252 quotation mark). The four bytes of an
  MP4 `ftyp` brand went into the evidence the same way. A review of every
  JSON output (three independent searches: file content, file and entry
  names, and every JSON writer; each finding checked by a second reviewer
  trying to refute it) found seven more ways, each confirmed by a test
  that fails on the previous code:
  - `analyze` kept the scanner's internal names in its record paths,
    duplicate groups, and issue texts (WTF-8 with unpaired surrogates on
    Windows, raw bytes on POSIX); `create` already shows them as display
    text.
  - `inspect` took the archive path through `path::string()`, which on
    Windows throws for an unpaired surrogate (and on POSIX keeps raw
    bytes), and the index's writer text unchecked.
  - `create` put an alternate stream's name and the archive path
    (`path::string()`) into two issue texts.
  - An `--exclude` pattern was quoted unchanged in the exclusion reason.
  - A `--set` value that is not JSON was stored as a string unchanged.
  - `profiles rename` accepted any bytes as the new name.
  Two further findings were refuted: self-test details and the GUI's
  extraction messages carry only library and operating-system text.
- **Decision:** text taken from file content, names, and command-line
  arguments is converted with `to_display_utf8` (invalid sequences and
  surrogates become U+FFFD) where it enters a report; the internal names
  used for reading files and matching format rules are unchanged, so
  routing and archives do not change. Settings that are stored must say
  what the user typed, so a `--set` entry or a profile name that is not
  UTF-8 is rejected (exit code 2, "--set expects UTF-8 text";
  `profile_name`: "must be UTF-8 text") rather than replaced. The
  `identify` fuzz target requires every text field of a classification to
  be valid UTF-8.
- **Verified:** the new tests `Analyze.ReportOfLegacyEncodedContentIsValidJson`,
  `Analyze.ReportOfNamesThatAreNotUnicodeIsValidJson`,
  `Profiles.SetValueThatIsNotUtf8IsAUsageError`, and the rename check in
  `Profiles.DiffRenameDelete` each fail on the previous code with the
  error seen on real files and pass with the fix; full tier 586/586. The
  same Downloads command now ends with exit code 0 after 6,109 s and
  writes a 585,038,854-byte report: 521,775 files, 523,149 records,
  393 formats, no issues. One record carries U+FFFD, a ZIP whose first
  member is `filename_with_?o?.txt` in a legacy code page.

<a id="d-0082"></a>
## D-0082 Optimizer models for post-release codecs and 256 MiB Extreme windows (post-release)

- **Question:** codecs `deflate64`, `zopfli`, `lzfse`, and `kanzi` (D-0057,
  D-0059) still fell through to the fallback `{50, 200}` MB/s speed model,
  `1.0` typical size factor, and end-of-lane preference order when enabled in
  user profiles; `Extreme` (`solid.block_mib = 256`) left `lzma2.dict_log` at
  `0` (preset 9's 64 MiB) and `zstd.window_log` at `0` (level 22's 128 MiB);
  and D-0059 deferred deciding whether `kanzi` joins `Maximum` or `Extreme`
  until measured across the full benchmark corpora.
- **Measured** (`create --deterministic --no-verify`, five benchmark corpora,
  131,561,924 input bytes):
  - `Extreme` (`lzma2` `dict_log = 28`, `zstd` `window_log = 28`) vs.
    `Extreme` + `kanzi(level=9)`:
    - `public-text` (2,928,371 B): 643,917 B vs. 643,917 B (0 B; `zpaq:5` + `lzma2` chosen).
    - `logs` (33,554,674 B): 4,239,395 B vs. 4,236,586 B (-2,809 B, -0.066%; `kanzi:9` chosen).
    - `binaries` (48,751,616 B): 5,813,077 B vs. 5,813,077 B (0 B; `zpaq:5` chosen).
    - `sources` (33,283,838 B): 5,353,439 B vs. 5,353,449 B (+10 B).
    - `mixed` (13,043,425 B): 4,588,142 B vs. 4,588,148 B (+6 B).
  - Across all five corpora (20,637,970 archive bytes), `kanzi(level=9)` won
    a single block (`logs`, -0.0136% overall) while allocating ~0.6-1.0 GiB
    for TPAQX context-mixing models on every sampled block; in `Maximum`
    (D-0059), `kanzi` level 8 slows `logs` extraction from 1.28 s to 14.5 s
    and loses to `bcj2-x86` + `lzma2(encoder=1)` on executables.
- **Decision:**
  - `modeled_speed`, `typical_size_factor`, lane `preference`, and the
    text/executable context-model heuristic in `src/engine/optimizer.cpp`
    now model `deflate64`, `zopfli`, `lzfse`, and `kanzi` (levels 0-9) from
    D-0057/D-0059's measured throughputs and ratios (so `lzfse` and `kanzi`
    levels 0-4 act as >= 20 MB/s reference codecs under the Balanced size
    guard while `zopfli` and `kanzi` 5-9 are treated as slow high-effort
    codecs).
  - `Extreme` sets `codecs.lzma2.dict_log = 28` and
    `codecs.zstd.window_log = 28` so both match windows span the full 256 MiB
    solid block (`Maximum`'s 64 MiB block already matches preset 9's 64 MiB
    dictionary).
  - `kanzi` stays opt-in (`--codec kanzi` or user profiles) rather than
    enabled in `Maximum` or `Extreme`.
- **Tests:** `fast.Optimizer.PostReleaseCodecsAreModeledAndExtremeCoversItsBlock`.

<a id="d-0083"></a>
## D-0083 Byte-accurate large-block scheduling and parallel Stage 7 contenders (post-release)

- **Question:** `Builder` in `src/engine/create.cpp` throttled in-flight block
  tasks by `inflight_budget / (block_size * 3)`, charging every sealed lane,
  dictionary, and delta block as if it filled the configured `solid.block_mib`
  (so under `Extreme`'s 256 MiB block size at the default 2 GiB memory budget,
  at most one block could run at a time even when sealed blocks were a few
  megabytes), held the uncompressed `Bytes` buffer until `write_front()`
  drained earlier blocks, and encoded Stage 7's full-block contenders (`max_full`
  2 in `Maximum`, 3 in `Extreme`) sequentially on one thread even when worker
  threads and memory were idle.
- **Decision:**
  - `Builder` tracks `inflight_bytes_` (`raw_size * 3` per block actually in
    flight) against `inflight_budget` alongside `threads`, allowing at least
    one block to run and running smaller blocks concurrently whenever their
    combined buffers fit in `inflight_budget`. Each task releases its `raw`
    `shared_ptr` immediately after `optimize_block` returns.
  - `Builder::launch` grants each block `block_threads`, bounded both by
    `threads / active_blocks` and by the remaining `inflight_budget` (`64 MiB`
    or `2 * raw_size` per extra contender, so tight `--max-memory` caps keep
    sequential Stage 7 memory usage).
  - `optimize_block` (`src/engine/optimizer.cpp`) encodes Stage 7's unmeasured
    contenders concurrently up to `threads` at a time and merges their results,
    errors, and `fallback_note` in deterministic contender order on the block's
    coordinating thread, keeping `--deterministic` archives byte-identical
    across thread counts. In non-deterministic runs with a single Stage 7
    contender, codecs that use `BlockContext::threads` (`kanzi`) receive the
    spare threads capped by `max_task_memory`.
- **Tests:** `fast.Optimizer.ParallelContendersAndLargeBlockSchedulingStayDeterministic`,
  `fast.Optimizer.DeterministicOutputIndependentOfThreadsAndConcurrency`,
  `full.Cli.MemoryCapEndsWithADocumentedExitCode`.

<a id="d-0084"></a>
## D-0084 Block-order extraction and verification (post-release)

- **Question:** `extract_archive` and `verify_archive` walked archive entries
  in directory/index order while `solid.group_by_type` routes text,
  executables, objects, compressed media, and binary files into separate solid
  lanes whose blocks seal at different times. When an archive's raw blocks
  exceeded `ReadLimits::block_cache_bytes` (256 MiB by default), alternating
  between files of different lanes evicted and re-decoded blocks repeatedly
  and defeated `decode_ahead`.
- **Decision:**
  - `archive::stream_positions` (`src/archive/reader.cpp`) computes in one
    bottom-up pass the earliest `(block, offset)` each stored or derived
    stream reads (`{0, 0}` for empty streams).
  - `extract_archive` (`src/engine/extract.cpp`) orders included regular files
    by `(first_block, first_offset, entry_index)`, feeds that stream sequence
    to `decode_ahead`, and creates each file's unreached ancestor directories
    on demand before writing the file; a second sweep in Pass 1 handles any
    remaining empty directories, name-rejected files, and special entries in
    archive order before hard links, symbolic links, and deepest-first
    directory metadata. `ExtractReport::items` stays in archive index order,
    and stopping at the first failure preserves per-item `not_reached`
    semantics.
  - `verify_archive` (`src/engine/verify.cpp`) orders entries by the same
    `(first_block, first_offset, entry_index)` key for both `decode_ahead` and
    stream checking.
  - `ArchiveReader::blocks_decoded()` (mirrored in `ExtractReport` and
    `VerifyReport`) counts block cache misses decoded during a run, and
    `ArchiveReader::plan_streams()` records each block's last planned reader
    (including derived-stream inputs and block dependencies) so cache eviction
    drops blocks with no remaining readers before still-live blocks when files
    straddle solid-lane block boundaries.
  - The block to drop is found in a set ordered by last planned reader and then
    by last use, not by walking the held blocks, so the work grows with the
    number of blocks and not with its square. Counters prove it, not a clock:
    `expiry_checks()` and `chunk_lookups()`.
- **Tests:** `fast.Archive.WorkGrowsWithTheNumberOfTinyBlocks`,
  `fast.Archive.TheLongestUnusedFinishedBlockIsEvictedFirst`,
  `fast.Engine.MultiLaneExtractionAndVerificationReadEachBlockOnce`,
  `fast.Engine.EveryExtractedItemHasAnOutcome`,
  `fast.Engine.NeverWritesThroughAnExistingJunction`.

<a id="d-0085"></a>
## D-0085 Zstandard, LZ4, and XZ stream reconstruction, container repacking, and content-fidelity gzip/zstd (post-release)

- **Question:** Repacking software distributions, OS packages, scientific
  datasets, and game/application asset bundles frequently encounters `.zst` /
  `.tar.zst`, `.lz4` / `.tar.lz4`, `.xz` / `.tar.xz`, `.deb` packages, ZIP
  members using methods 12/93/95, embedded compressed frames inside `.pak` /
  `.bundle` / Parquet / Arrow / SquashFS / RPM containers, and gzip/Zstandard
  archives produced by non-standard encoders (`libdeflate`, `pigz`, custom
  Zstandard windows). How should Packer precompress and recursively repack
  them while keeping `optimization.fidelity = "bytes"` bit-exact by default?
- **Decision:**
  - Three pinned-encoder stream transforms ([docs/format/compatibility.md](format/compatibility.md)) are added and enabled
    wherever `deflate-rebuild` and `bzip2-rebuild` are enabled (`Balanced`,
    `Maximum`, `Extreme`, `Custom`; off in `Archive Preservation`, `Quick`,
    and `Fast Extraction`):
    - `zstd-rebuild` (`0x008B`, version 1, pinned `zstd 1.6.0`): locates
      dictionary-free Zstandard frames (`0xFD2FB528`) anywhere in a stream,
      decompresses within the item's expansion budget (counting unmatched
      frames too, D-0062), and searches levels 1..22 across the frame header's
      content-size, XXH64 checksum, and single-pass vs. streaming modes in
      parallel, aborting at the first differing 64 KiB output chunk.
    - `lz4-rebuild` (`0x008C`, version 1, pinned `lz4 1.10.0`): locates
      dictionary-free LZ4 v1 frames (`0x184D2204`) with valid XXH32 header
      checksums anywhere in a stream, decompresses block by block (verifying
      optional block and content XXH32 checksums and uncompressed-block
      fallbacks), and searches fast level 0 and LZ4HC levels 2..12 with both
      independent and 64 KiB linked block histories.
    - `xz-rebuild` (`0x008D`, version 1, pinned `liblzma 5.8.4`): locates `.xz`
      streams (`FD 37 7A 58 5A 00` + CRC32-verified stream flags) anywhere in a
      stream (decoder capped at 256 MiB) and tests `lzma_easy_encoder` presets
      `0..9` and `0e..9e` with the stream's check type (`NONE`, `CRC32`,
      `CRC64`, `SHA256`); non-matching dictionary-size bytes in the `.xz`
      block header reject presets within ~24 bytes before match finding.
    - Multi-stream outputs record `part_boundaries` on `parts[1]` so
      `Decomposer::split_substreams` recursively separates and transforms
      transformable inner assets (JPEG -> `jpeg-brunsli`, PNG ->
      `png-unfilter`, WAV -> `wav-flac`, TAR -> `container-split`).
  - `deflate-rebuild` (`src/transforms/deflate_rebuild.cpp`) now scans for
    embedded gzip members (`1F 8B 08`) at arbitrary offsets outside already
    covered PNG/ZIP ranges, and `container-split` (`ar_layout` and
    `zip_layout` in `src/transforms/container_split.cpp`) splits `.deb`
    packages (`debian-binary` first member -> `control.tar.*` and `data.tar.*`
    at `>= 64` bytes for nested transforms) and passes `skeleton_transform`
    for ZIP skeletons holding method 8/12/93/95 entries.
  - `analysis::classify` (`src/analysis/identify.cpp`) recommends
    `zstd-recompress`, `lz4-recompress`, `xz-recompress`, and `.deb`
    `container-decompose`, maps ZIP methods 12/93/95 and container formats
    (`parquet`, `arrow`, `squashfs`, `cramfs`, `woff`, `rpm`, `uimage`,
    `android-boot`, `hdf5`, `mat`, `xar`), and scans the 64 KiB head of
    non-text binary/archive/firmware/scientific/database files for structurally
    valid embedded `zstd`, `lz4` (XXH32 header check), `xz` (CRC32 flags
    check), `bzip2` (block magic), and `gzip` headers.
  - Under opt-in `optimization.fidelity = "content"`, single-member `.gz` files
    that `deflate-rebuild` cannot reproduce and single-frame `.zst` files that
    `zstd-rebuild` cannot reproduce are re-encoded with the pinned encoder
    (`gzip_reencode` kind 2, `zstd_reencode` kind 3 in optional metadata record
    14 `content_origin`), verified to decompress to identical bytes, decomposed
    recursively (e.g. `.tar.gz` / `.tar.zst` -> TAR -> inner files), and kept
    only when the transform guard estimates a smaller archive.
- **Tests:** `fast.StreamRebuilders.*`, `fast.Selftest.AllChecksPass`
  (known-answer vectors for `zstd-rebuild`, `lz4-rebuild`, `xz-rebuild`),
  `fast.Identify.GroupsAndTransformRecommendations`,
  `full.Fuzz.GenerateSeeds`, `full.Fuzz.transform.Replay`,
  `full.Fuzz.archive.Replay`.

<a id="d-0086"></a>
## D-0086 Expanded codecs, reversible filters, stream rebuilders v2, media transforms, container splitters, and engine limitation fixes (post-release)

- **Question:** How can Packer resolve as many remaining precompression,
  codec, filter, container-repacking, dictionary/delta/dedup, and engine
  limitations (`L-001`, `L-003`, `L-007`, `L-014`, `L-015`, `L-017`, `L-018`,
  `L-020`, `L-021`, `L-022`, `L-024`) as possible while keeping all 91
  `format-1.0` and `format-1.1` reference archives, all existing self-test
  vectors, static linkage (24 pinned libraries), and default
  `optimization.fidelity = "bytes"` bit-exactness intact?
- **Decision:**
  - **New block codec & six reversible block filters**:
    - `lzma` (`0x0010`, version 1): raw LZMA1 block codec exposing independent
      `lc` (`0..4`), `lp` (`0..4`, `lc + lp <= 4`), and `pb` (`0..4`) context
      bits via both `liblzma` and 7-Zip's `LzmaEnc`, with Stage 5 parameter
      exploration testing `(lc=0, lp=2, pb=2)` on word-aligned binary/RISC
      blocks.
    - `xor-delta` (`0x004A`, stride `1..256`), `int-delta` (`0x004B`,
      ZigZag-encoded difference of little-endian 16/32/64-bit integers), `bcj-ppc` (`0x004C`, PowerPC),
      `bcj-sparc` (`0x004D`, SPARC), `bcj-ia64` (`0x004E`, IA-64), and
      `endian-swap` (`0x004F`, 16/32/64-bit byte-order reversal), wired into
      ELF/Mach-O/PE architecture hints and Stage 6 optimizer candidate chains.
  - **Brotli raw dictionaries, Large Window Brotli, dedup reach, and delta**:
    - `brotli` (`0x0003`) gains `raw_dictionary = true`
      (`BrotliEncoderPrepareDictionary` / `BrotliDecoderAttachDictionary`,
      raising internal quality to `max(5, quality)` when a dictionary is
      attached) and Large Window Brotli (`lgwin` `10..30`, up to 1 GiB).
    - `Maximum` (`lgwin = 26`, 64 MiB) and `Extreme` (`lgwin = 28`, 256 MiB)
      reach their entire solid blocks (`L-022`).
    - `dictionary_gain` checks rival non-dictionary codecs on lane samples, and
      `analyze_inputs` models per-lane dictionary savings (`L-020`).
    - Delta coding supports `brotli` alongside `zstd` and enforces a solid-seal
      margin before sealing an open block early (`L-021`).
  - **Upgraded v2 stream rebuilders & four new stream transforms**:
    - `deflate-rebuild` (`0x0080`, version 2): adds `Z_HUFFMAN_ONLY` / `Z_RLE` /
      `Z_FIXED`, `libdeflate 1.24` (`levels 1..12`), and `Zopfli 1.0.3`
      (`5`/`15` iterations up to 64 KiB) (`L-003`).
    - `zstd-rebuild` (`0x008B`, version 2): reconstructs custom `windowLog`
      (`10..29`) and `LDM` frames (`L-015`).
    - `xz-rebuild` (`0x008D`, version 2): parses `.xz` Block Headers via
      `lzma_block_header_decode` to reconstruct `BCJ` (`0x04..0x0B`), `Delta`
      (`0x03`), custom `dict_size`, and both streaming and buffered Block
      Headers (`L-015`).
    - `brotli-rebuild` (`0x008E`, version 1, pinned `brotli 1.2.1`): standard
      and Large Window `.br` stream reconstruction across qualities `0..11`,
      modes `0..2`, and one-shot vs. streamed `SIZE_HINT`.
    - `snappy-rebuild` (`0x008F`, version 1, pinned `snappy 1.3.1`): framed
      Snappy (`FF 06 00 00 "sNaPpY"`) reconstruction with Castagnoli CRC-32C
      verification, levels 1 & 2, and uniform or per-chunk descriptor tables.
    - `lzma-rebuild` (`0x0090`, version 1, pinned `liblzma 5.8.4`): `.lz`
      (`lzip` v1), standalone `.lzma` (`LZMA_Alone` known/unknown size, with or
      without EOPM), and ZIP method 14 LZMA reconstruction.
    - `image-filter` (`0x0091`, version 1, public): lossless 2D MED + green
      subtraction or CharLS JPEG-LS decorrelation for uncompressed 8/24/32-bit
      BMP, Truevision TGA (v1 & v2), and Netpbm binary PGM (`P5`) / PPM (`P6`).
    - `wav-flac` (`0x008A`, version 2, public): adds lossless AIFF and
      uncompressed AIFC (`NONE`, `twos`, `sowt`, `raw `) 8/16/24/32-bit PCM.
  - **Expanded container decomposition & content-fidelity re-encoding**:
    - `container-split` (`0x0086`) splits **ZIP64** (`0x06064B50` +
      `0x07064B50` + `0x0001`), **PAX/GNU TAR**, **SVR4 CPIO** (`070701` /
      `070702`), **ISO 9660** (Primary & Joliet directory trees with cycle
      guards), **Quake `.pak`**, **Doom `.wad`**, and **Godot `.pck`** v1/v2
      (`L-018`).
    - Opt-in `optimization.fidelity = "content"` adds `bzip2_reencode` (kind 4),
      `xz_reencode` (kind 5), and `zip_reencode` (kind 6, including streaming
      bit-3 data descriptors) with `ContentOrigin` provenance in record 14.
  - **POSIX & engine fixes**:
    - POSIX sparse capture (`SEEK_DATA`/`SEEK_HOLE`) and restoration (`L-007`),
      `TransformContext::expired()` item-deadline polling inside stream
      rebuilders (`L-017`), `Progress::paused_duration()` excluded from time
      budgets (`L-024`), net extra index descriptor cost in
      `Decomposer::recorded` (`L-014`), and enforced Linux CI in
      `.github/workflows/ci.yml` (`L-001`).
- **Tests:** `fast.Filters.*`, `fast.Codecs/EveryCodec.*`, `fast.WavFlac.*`,
  `fast.DeflateRebuild.*`, `fast.StreamRebuilders.*`, `fast.ImageFilter.*`,
  `fast.ContainerSplit.*`, `fast.Decomposition.*`, `fast.Selftest.*`,
  `full.Fuzz.*`.

<a id="d-0087"></a>
## D-0087 WebP and JPEG XL lossless encoding, decoding, and stream reconstruction (2026-12-04)

- **Context:** Users requested full lossless WebP (`VP8L`, RFC 9649) and JPEG XL
  (ISO/IEC 18181) encoding and decoding support, as well as resolution of `L-016`
  (standardized JPEG lossless transcoding usable in `Archive Preservation`).
- **Dependencies integrated (`dependencies/manifest.cmake`):**
  - `libwebp` 1.6.0 (`BSD-3-Clause`, `SHA256: 93a852c2...`), built statically with
    a fixed `webp/config.h` (`WEBP_HAVE_SSE2=1` on x86-64) so `clang-cl`, `MSVC`,
    and `GCC` emit bit-identical `VP8L` bitstreams.
  - `highway` 1.4.0 (`Apache-2.0`, `SHA256: e72241ac...`), built with
    `HWY_COMPILE_ONLY_STATIC` and `HWY_BASELINE_TARGETS=HWY_SSE2` on x86-64 for
    cross-compiler determinism.
  - `skcms` `2025.09.16` (`BSD-3-Clause`, `SHA256: 9bb4b5bb...`), baseline color
    transforms only (`SKCMS_DISABLE_HSW`, `SKCMS_DISABLE_SKX`).
  - `libjxl` 0.13.0 (`BSD-3-Clause` + patent grant, `SHA256: 24d18c9a...`),
    reusing Packer's static `brotli`, `highway`, and `skcms`, with bounded
    `JxlMemoryManager` allocation caps (`CappedAllocator`).
- **Transforms and re-encoders added:**
  - **`jpeg-jxl` (`0x0083`, version 1, `stable_public_format = true`, supersedes
    `D-0029` and resolves `L-016`):** transcodes Huffman-coded JPEGs into
    ISO/IEC 18181 JPEG XL containers carrying the `jBRD` bitstream
    reconstruction box and restores the original JPEG byte-for-byte. Allowed in
    `Archive Preservation`.
  - **`webp-rebuild` (`0x0092`, version 1, pinned `libwebp 1.6.0`):** bit-exact
    lossless `VP8L` stream reconstruction across presets `0..9` (plus default
    `method=4, quality=75`) and `exact = 0/1`, supporting both simple
    `RIFF WEBP VP8L` and extended `VP8X` + `ICCP`/`EXIF`/`XMP ` containers and
    routing decoded RGBA pixels via a raster hint to `image-filter` v2.
  - **`jxl-rebuild` (`0x0093`, version 1, pinned `libjxl 0.13.0`):** bit-exact
    lossless Modular stream reconstruction across bare `FF 0A` codestreams and
    ISOBMFF `JXL ` containers (`8`/`16`-bit, `1..4` channels, efforts `1..7`),
    routing `effort < 7` pixel buffers to `image-filter` v2.
  - **`image-filter` (`0x0091`, upgraded to version 2, public):** adds
    `pred_webp_lossless = 3` (`VP8L`), `pred_jxl_lossless = 4` (8-bit Modular),
    `pred_jxl_lossless_16le = 5` (16-bit Modular + 16-bit PNM `P5`/`P6`), and
    hinted raw raster buffers while keeping v1 inverse compatibility.
  - **Content-fidelity re-encoders (`webp_reencode` kind 7, `jxl_reencode`
    kind 8):** opt-in canonicalization for non-preset lossless `.webp` and
    `.jxl` files with provenance in metadata record 14.
- **Tests:** `fast.JpegJxl.*`, `fast.WebpRebuild.*`, `fast.JxlRebuild.*`,
  `fast.ImageFilterV2.*`, `fast.ContentFidelityWebpJxl.*`, `fast.Selftest.*`,
  `full.Deps.StaticLinkProbe` (`23/23`), `full.StaticLink.NoDuplicateSymbols`.

<a id="d-0088"></a>
## D-0088 Deterministic archives omit filesystem timestamps and exclude mtime from the archive UUID (2026-12-06)

- **Context:** Previously, `derive_uuid` (`src/engine/create.cpp`) hashed each
  entry's modification time (`e.meta.mtime_ns`) into the deterministic archive
  UUID, and `--deterministic` still stored host `mtime`, `btime`, and `atime`
  metadata records in the index. Because the UUID also seeds the XXH3
  block-header, block-payload, and index checksums, archiving two fresh Git
  checkouts of identical bytes produced different archive IDs, different index
  bytes, and ±2–8 bytes of zstd index-compression variance (which caused the
  intermittent `full.Cli.BenchAblationJson` sort-order flip in CI).
- **Guarantee:** Under `--deterministic`, identical input bytes, archive paths,
  non-timestamp metadata, shaping profile options, and Packer version always
  produce **byte-identical `.pkra` archives**, independent of file modification,
  creation, or access timestamps (`mtime`, `btime`, `atime`), thread count
  (`--threads`), candidate concurrency, wall-clock timing, or checkout time.
- **Decision:**
  - `derive_uuid` excludes `mtime_ns` and hashes only the Packer version,
    shaping profile settings (`D-0071`), and entry structure (`parent`, `type`,
    `size`, `link_target`, alternate-stream count, and `name`).
  - When `CreateOptions::deterministic` is enabled, `create_archive` clears
    `mtime_ns`, `btime_ns`, and `atime_ns` on every entry before writing the
    index. Because `m_mtime`, `m_btime`, and `m_atime` are optional metadata
    records in Format 1.0 and 1.1 (`docs/format/format-v1.md`), the on-disk
    format and all 91 reference archives are completely unchanged.
  - Scanner enumeration of Windows alternate streams and Linux extended
    attributes is sorted by name/key (`src/filesystem/scan.cpp`) so
    filesystem iteration order cannot perturb archive bytes.
- **Alternatives rejected:**
  - *Keep mtimes in entry metadata and remove only `mtime_ns` from `derive_uuid`*:
    two fresh checkouts or touched files would still produce different archive
    bytes whenever mtimes differed, breaking the reproducibility guarantee for
    build and release trees.
  - *Store synthetic epoch timestamps (`0` = 1970-01-01)*: extracting such an
    archive would stamp restored files with 1970 timestamps instead of leaving
    normal extraction timestamps; omitting the optional records is cleaner and
    slightly smaller.
- **Tests:** `fast.Engine.DeterministicArchiveBytesRepeatIdenticallyAcrossManyRuns`
  (60 runs cycling through 1, 2, and 8 threads while touching file mtimes
  before every run, asserting byte-identical archives, omitted timestamps, and
  bit-exact extraction), `fast.Optimizer.DerivedIdentifierCoversTheMemoryLimit`
  (touched mtime leaves derived UUID unchanged), and 200-run stress verification
  of `full.Cli.BenchAblationJson`.

<a id="d-0089"></a>
## D-0089 Timing-free test synchronization, indexed signature lookup, LZ4 rebuilder bounds, and deterministic CI fuzz replay (2026-12-06)

- **Context:** Four CI reliability and latency issues remained after `0.2.0`:
  1. Unit tests for pause/resume, monitor sampling, candidate deadlines, hard
     time limits, and concurrent file modification used `std::this_thread::sleep_for`
     polling loops or real wall-clock deadlines, making them vulnerable to slow
     debug/sanitizer/CI runners.
  2. `full.Fuzz.identify-signatures.Replay` took 567 s under `win-coverage`
     (approaching its 900 s timeout) because `match_signature` scanned all 1,147
     standalone signatures linearly per call, `textual_signature` re-parsed the
     hex pattern string on every match, and `fuzz/replay_main.cpp` read corpus
     files byte-by-byte through `std::istreambuf_iterator`.
  3. An earlier CI fuzz run (`47490817972`) failed on `fuzz_transform` with exit
     code 70 (10 s libFuzzer timeout) and uploaded no crash artifacts; commit
     `c242f16` bounded six stream rebuilders, leaving `lz4-rebuild` without
     deadline polling or lazy/bounded per-frame buffers.
  4. Running 60 s of randomized libFuzzer mutations inside the gating `ci.yml`
     workflow made `main` CI nondeterministic and failed to preserve crash
     artifacts on timeout.
- **Decision:**
  - **Injectable clocks and condition-variable pause sync:** Added an optional
    monotonic `clock` callback and `std::condition_variable` pause/resume
    handshake (`request_pause`, `wait_paused`) on `Progress` (`src/engine/progress.*`),
    an injectable `clock` on `OptimizerConfig` (`src/engine/optimizer.*`), a
    condition-variable watchdog with synchronous `check_hard_limit()` in
    `create_archive`, and `Model::wait_job_paused` in `src/gui/model.*`. Every
    `sleep_for` call and real wall-clock deadline in `tests/unit/` was replaced
    by condition-variable waits, latches, or fake clocks.
  - **Signature dispatch table & replay I/O:** Indexed each `ParentGroup` in
    `src/analysis/signatures.cpp` by a 256-entry `for_byte0` table of compact
    16-byte `FastEntry` pre-filters preserving exact `stable_sort` priority
    order, cached `standalone` and `is_textual` in `Index` for O(1) lookup,
    precomputed `Clause::first_fixed`, and switched `fuzz/replay_main.cpp` to
    bulk `ifstream::read`.
  - **LZ4 rebuilder bounds:** Updated `src/transforms/lz4_rebuild.cpp` to poll
    `ctx.expired()` in `Finder` and `reproduces`, allocate `decompress_one`'s
    `block_out` lazily, size `run_lz4_frame`'s compression buffer to
    `min(max_blk, data.size())`, and enforce a cumulative work budget in
    `inverse()` matching `c242f16`.
  - **Deterministic CI replay + scheduled randomized fuzzing:** Added
    `-DeterministicReplay` (`-runs=0` over generated seeds and committed
    `fuzz/regressions/<target>`) to `scripts/fuzz.ps1` for gating CI
    (`.github/workflows/ci.yml`), and moved open-ended randomized fuzzing (300 s
    per target, `D-0016`) to a scheduled / manually dispatched workflow
    (`.github/workflows/fuzz.yml`) that always uploads `fuzz-artifacts/`.
- **Verification:** Zero `sleep_for` calls remain in `tests/unit/`; all
  pause/deadline/GUI-model/signature/LZ4 unit tests and deterministic fuzz
  replays pass across Windows and Linux CI presets, including `win-coverage`.

<a id="d-0090"></a>
## D-0090 Deterministic host-identity omission, deadline policy, and 2026-12-06 laptop-only BSC investigation (2026-12-07)

- **Deterministic host identity and deadlines:**
  - *Question:* Even after `D-0088` omitted filesystem timestamps under
    `--deterministic`, archiving the same tree on two machines or under two
    user accounts still emitted different `uid`/`gid`/`owner`/`group` records
    on POSIX and different Windows security descriptors (`m_win_sd`), and
    wall-clock deadlines (`hard_time_limit`, `soft_time_budget`,
    `candidate_deadline`, `per_item_deadline`) could still alter codec or
    transform choices between faster and slower machines. Additionally,
    `deflate-rebuild` previously dispatched Zopfli candidates on a shared
    worker pool whose thread count changed trial scheduling.
  - *Decision:* Under `--deterministic`, `create_archive` omits host identity
    metadata (`uid`, `gid`, `owner`, `group`, `win_sd`) in addition to
    timestamps (`mtime`, `btime`, `atime`), clears wall-clock time budgets and
    deadlines so candidate selection cannot race against host speed, derives
    the archive UUID strictly from Packer version, shaping profile settings,
    and entry structure (`parent`, `type`, `size`, `link_target`,
    alternate-stream count, and `name` — excluding `mtime` and host identity),
    and runs `deflate-rebuild` Zopfli candidates through a deterministic
    sequential `BatchPool`. Format 1.0/1.1 is unchanged because all omitted
    metadata records are optional.
- **2026-12-06 laptop-only `bsc` investigation:**
  - *Facts:* On 2026-12-06, running `full.RoundTrip.Codec.bsc` under
    `win-coverage` (clang-cl Debug, `/Od`) on the maintainer's Windows 10 22H2
    laptop (Honor MagicBook, Intel Core i5-1135G7 Tiger Lake, 16 GiB RAM)
    reproduced a deterministic user-mode access violation (`0xC0000005`) in
    `libbsc 3.4.1`'s `bsc_qlfc_static_decode` (`ProbabilityCounter::UpdateBit`)
    followed within a minute by three system crashes (two hard lockups and one
    `IRQL_NOT_LESS_OR_EQUAL` `0xA` in `nt!MiAllocateWsle` with 8 GiB RAM free).
    Windows RAM diagnostics and `sfc` passed; release-build single-threaded
    `--codec bsc` succeeded on the same corpus.
  - *Cross-machine verification:* Temporary diagnostic CI runs
    (`47682751322` and `47687348291` on `origin/main` with the identical
    `clang-cl 22.1.3` compiler and generated corpus) passed `win-release`,
    clang-cl Debug, and `win-coverage` on AMD EPYC 7763 and AMD EPYC 9V45
    runners, and again under Intel SDE 10.13.1 emulating Tiger Lake (`-tgl`).
  - *Decision:* Because the fault does not reproduce on independent hardware
    or under Tiger Lake emulation and was accompanied by kernel crashes that
    user-mode code cannot trigger by itself, treat it as a probable hardware,
    firmware, or OS fault on that specific laptop. Do **not** add speculative
    workarounds to `src/codecs/bsc.cpp` or `libbsc`; keep `win-coverage` in
    `.github/workflows/ci.yml` as the continuous regression guard for Debug
    clang-cl `full.RoundTrip.Codec.bsc`.

<a id="d-0091"></a>
## D-0091 Diff-based DEFLATE reconstruction evaluated by measurement — no Rust (2026-12-20)

- **Question:** should Packer add a diff-based DEFLATE reconstructor (such as
  `preflate-rs`) to recover the DEFLATE bytes missed by `deflate-rebuild` v2
  in `fidelity = bytes` mode?
- **Measurement (`main` commit `44f8f54`, `bench.yml` `mode=sizes` runs
  `50580383806` and `50587427488`, byte-identical across all 9 pinned corpora):**
  - Total across all 9 corpora: `11,455,652 / 18,636,087` bytes reconstructed
    (**61.47%**), `3,788 / 4,234` streams; **missed `7,180,435` bytes
    (38.53%), `446` streams**.
  - Per corpus with DEFLATE streams:
    - `docs-office`: `3,850,870 / 10,274,594` B (`37.48%`, missed
      `6,423,724` B = **89.46%** of all missed DEFLATE bytes, `404` streams);
    - `sources`: `996,809 / 1,432,449` B (`69.59%`, missed `435,640` B,
      `9` streams);
    - `silesia`: `3,303,408 / 3,582,271` B (`92.22%`, missed `278,863` B,
      `23` streams);
    - `mixed`: `3,304,565 / 3,325,669` B (`99.37%`, missed `21,104` B,
      `5` streams);
    - `public-text`: `0 / 21,104` B (`0.00%`, missed `21,104` B, `5` streams);
    - `binaries`, `enwik8`, `logs`, `wav-cc0`: `0 / 0`.
  - On `docs-office`, `precomp+7z` stores `9,477,921` B versus
    `packer Maximum` at `13,686,241` B (`-4,208,320` B), reflecting both missed
    PDF/Office DEFLATE streams and unsplit OLE/embedded-media payloads (`L-018`).
- **Upper bound on missed DEFLATE input bytes (not net archive bytes recovered):**
  `7,180,435` bytes is an upper bound on the missed compressed DEFLATE input
  bytes across all 9 corpora — **not** the net archive bytes a diff-based
  method would recover. Actual net archive savings are strictly smaller: only
  the gain from solid recompression over DEFLATE minus ~1–5% correction-stream
  overhead. Almost all of that missed input (`6.42 MiB`, `89.46%`) sits in
  `docs-office`; `mixed` (`99.37%`) and `silesia` (`92.22%`) are already above
  `92%`.
- **What it would cost:**
  1. Permanently adding a Rust toolchain (`rustc`/`cargo`) to Packer's C++23
     build, sanitizer, coverage, musl `-static-pie`, fuzzing, SBOM, and
     offline-vendoring matrix, overturning `D-0006`.
  2. Pinning a Rust crate version (and its internal predictor and diff
     bitstream format) **forever** to guarantee bit-exact decoding of every
     archive written with it.
  3. The alternative C++ `preflate` codebase remains unmaintained since 2018
     and unfuzzed (`D-0030`).
- **Decision:** Do **not** add Rust or `preflate-rs` (`D-0006` and `D-0030`
  stand). Address `docs-office` in pure C++ instead through OLE compound-file
  splitting and embedded JPEG/PNG/WAV extraction (`container-split`, no format
  change) and expanded pure-C++ DEFLATE reach.

<a id="d-0092"></a>
## D-0092 Fit each codec and solid block to the active memory cap (Item 4)

- **Context:** Under a 200 MiB memory cap, `v0.2.4` and `v0.2.5` let heavy
  codecs run with uncapped window, dictionary, model memory, and solid block
  settings. Candidates failed at allocation time against the OS cap, falling
  back to weaker codecs or `store` (1.74–2.13× uncapped size) with run-to-run
  variation depending on concurrent thread timing, and a live 256 MiB container
  killed `v0.2.5` (`rc=137`). Tight-cap jobs could also print one warning per
  skipped candidate per block.
- **Decision:** Add `BlockMethod::fit_memory(params, raw_size, max_bytes)` to
  shrink window, dictionary, model memory, block size, or match-finder effort
  deterministically before trying a candidate. Compute a deterministic usable
  heap budget (`effective_memory_budget()`) from the smaller of
  `resources.max_memory_mib` and any OS process memory limit (`JobObject`,
  `RLIMIT_AS` with `80 MiB` POSIX overhead, or Linux cgroup v2 `memory.max` /
  v1 `memory.limit_in_bytes` with `(os_lim / 8) * 5` headroom when above
  `96 MiB`) — never from runtime RSS. In a container, the cgroup limit becomes
  the default cap and warnings append `" (cgroup)"`. When capped, cap the solid
  block size, partition open vs in-flight budgets, store the deterministic
  per-block `codec_memory_budget` on `OptimizerConfig`, fit dictionary/rival
  probes, drain in-flight blocks before capped dictionary/delta probes, run
  `train_dictionary()` synchronously and `dictionary_gain()` sequentially, and
  drop multi-codec candidates that cannot fit (keeping the single lightest
  candidate if none fit so creation does not jump straight to `store`, and
  reserving that fallback candidate's actual estimated encode memory in
  `estimate_block_encode_memory()`).
  Deduplicate repeated skip warnings per method (`({count} times, first on block
  N)`) in stderr and `--explain` (above 20 entries) while keeping every skip in
  `--json` `skipped_candidates`. User-chosen codecs (`--codec` / `codec:` rule)
  still attempt encoding if even minimum settings exceed the budget so `D-0047`
  Path 2 governs genuine OOM. When neither limit is set
  (`effective_memory_budget() == 0`), behavior and archive bytes are unchanged
  from `v0.2.5`.
- **Verification:** `MemoryFit.*` unit tests (6/6, incl.
  `OverBudgetFallbackReservesActualMemory`), capped-memory check in
  `scripts/cross-config.ps1`, never-merged PR #42 run `50932190025` (2/2
  `OVERALL=PASS`), and PR #45 run `50999650400` on `c55d815` (6/6
  `OVERALL=PASS`: Linux and Windows fallback revert proofs, `memory_cap.cmake`
  50/50 on `linux-clang`, `linux-static-core`, and `win-release`, repeat of
  `50932190025` with 50/50 exit `0` median `1.000x` Linux / `0.994x` Windows,
  live 256 MiB Docker `rc=0`, `1.000x`, `verify rc=0` vs `v0.2.5` `rc=137`, and
  `mixed` / `silesia` in 512 MiB and 1 GiB containers: `mixed` `1.001x` /
  `1.000x`, `silesia` `0.995x` / `1.002x`, all `verify_rc=0`). Archived in
  [reports/item4-memcap-50932190025-linux.txt](reports/item4-memcap-50932190025-linux.txt),
  [reports/item4-memcap-50932190025-windows.txt](reports/item4-memcap-50932190025-windows.txt),
  and the six `reports/item4-memcap-50999650400-*.txt` reports.

<a id="d-0093"></a>
## D-0093 Trade creation time for extraction time in slow blocks, order parallel trees, write small files on several threads (0.3.0)

- **Context:** With `v0.2.5`, `silesia` at Maximum spent most of its extraction
  in single-threaded decoding of 64 MiB `bsc` and `ppmd` blocks. Two releases of
  one project archived together ended up in different solid blocks, so the
  second gained nothing from the first. Many small files were created, checked
  and renamed one after another.
- **Decision:**
  1. A block won by a slow decoder is compressed again in slices of at most
     12 MiB, kept when they cost at most 0.35% more (`kSlowDecodeBlockCap`,
     `kSlowDecodeSplitMaxOverheadBps`). A block that is at least 95% one format
     skips the second pass (`kSlowDecodeSplitDominantFormatBps`), and the pass
     stops once its cost passes the limit.
  2. A lane that holds parallel trees and is larger than two solid blocks is
     ordered by the path below each tree.
  3. Up to four workers write files of at most 1 MiB when a job extracts at
     least 20 of them.
- **Cost accepted:** Maximum creates `silesia` at 0.80 of `v0.2.5`'s speed for
  2.39 times its extraction speed (run `51571157341`). Extraction with the
  worker pool holds more decoded data in memory; figures are in the changelog.
- **Measured at Maximum later:** the ordering was released for Maximum without a
  measurement above two solid blocks. `two-releases-large` (Go 1.23.0 and 1.25.0,
  244 MiB) compares `v0.3.0`, which orders, with a build that does not: 23,917,850
  against 27,872,453 bytes, and faster in both directions (run `51812391903`,
  `reports/item2-file-order-maximum-51812391903-linux.txt`). The threshold for
  keeping it was 1%.
- **Compatibility:** archive format 1.1 is unchanged. `v0.2.5` lists, verifies
  and extracts archives with split blocks and reordered files, which the
  `linux-prev-release-compat` CI job checks on every full run.
- **Verification:** `Optimizer.SlowDecodeBlock*`, the lane-ordering and
  `SmallFilePool*` tests; benchmark reports `reports/item5-r2-compare-linux-*`,
  `reports/item6-order-r3-compare-linux-51251288486.txt`,
  `reports/item3-small-file-*` and
  `reports/item2-max-speed-51571157341-linux.txt`.

<a id="d-0094"></a>
## D-0094 Bound what documents that inflate a lot cost (0.4.0)

- **Context:** Since pictures and sound inside PDF and old Office files are
  repacked, more of their data is inflated. In `docs-office`, one scan of 4.8 MB
  holds page masks that inflate to 68 MB, not counting the streams that inflate
  100 times or more. The archive became 15.7% smaller at Balanced and 18.3% at
  Maximum than with `v0.3.0`, but creation took up to 1.9 times as long and
  extraction up to 5.5 times the memory (run `51729489270`).
- **Decision:** six rules. The first three apply to PDF and old Office files, the
  fourth to every file rebuilt from many times its size, the fifth to every file
  with pictures inside, newer Office files included. `optimizer.md` describes them
  under "Documents that inflate a lot".
  1. Streams that inflate 48 times or more (100 times where
     `optimization.analysis_depth` is 0 or 1) stay compressed.
  2. A part larger than 16 MiB and four times the document goes to blocks of its
     own, at most 16 MiB each, which are read one after another.
  3. In these blocks a decoder may need at most four times the block size.
  4. Such a document is extracted after all other files.
  5. Files with pictures inside are rebuilt ahead on one thread instead of all.
  6. The guard's second measurement leaves out methods modeled below 2 MB/s.
- **Measured** against `v0.3.0` on `docs-office` with the code of the release
  (`1853e0b`, run `51873430629`, 5 rounds, Linux, 4 threads):

  | | Balanced | Maximum | Threshold |
  |---|---:|---:|---|
  | Archive | -15.4% | -17.0% | at least 15% smaller: met |
  | Creation speed | 0.61 | 0.87 | 0.8 at Maximum: met |
  | Creation peak | 0.89 | 1.40 | at most 1.5 times: met |
  | Extraction speed | 0.08 (0.04 -> 0.44 s) | 0.30 (0.15 -> 0.52 s) | none |
  | Extraction peak | 1.86 (79 MiB) | 1.71 (104 MiB) | at most 1.5 times: **missed** |

  The last round of the work gave 1.80 and 1.62 on `0dd07eb` (run `51842949520`).
  On Windows the same archives needed 54 and 73 MiB on that commit. The rest on
  Linux is freed memory that glibc keeps for each thread; `EXPERIMENTS.md` has the
  measurement.
- **Cost accepted:** the thresholds were stated for creation and memory; the
  extraction time was not limited, and reading one block at a time made it longer
  (0.28 -> 0.44 s at Balanced, 0.34 -> 0.51 s at Maximum between runs
  `51826349562` and `51838557377`). People who extract such documents often are
  better off without the repacking, which the changelog says first.
- **Without the repacking:** the format rule `no_transforms` for `type:pdf` and
  `type:ole` gives archives at most 0.04% larger than those of `v0.3.0`, which
  extract as fast and are created faster (1.83 -> 0.14 s at Balanced, 64.9 -> 49.4
  s at Maximum). Stopping after one level of nesting is no substitute: creation
  stays at 0.8 of the speed. The same run measured the defaults again, at 0.60 and
  0.83 of the creation speed (run `51846833012`).
- **Everything else:** the code before and after this change writes the same
  archive of 263 source files, byte for byte, at Balanced and Maximum. `mixed`,
  `sources` and `silesia` differ from `v0.3.0` by at most 0.001% in size (runs
  `51843051012` and `51843053709`). `sources` at Balanced extracted at 0.94 of
  the speed there (0.156 -> 0.166 s; the rounds overlap) and at 1.03 with the code
  of the release (run `51875112565`). At Extreme, `docs-office` is
  created at 1.16 and extracted at 1.48 times the speed (run `51843048321`).
- **Rejected:** compressing the second-best method of a block in full at Balanced:
  it did not change the choice it was made for. An allocator setting for the whole
  program, which would have touched every archive shortly before a release.
- **Compatibility:** archive format 1.1 is unchanged. `v0.2.5` lists, verifies
  and extracts an archive with such a document, which the
  `linux-prev-release-compat` CI job checks on every full run.
- **Verification:** `Decomposition.StreamsThatInflateALotStayCompressedInDocuments`,
  `Decomposition.BulkyDocuments*`, `Decomposition.DocumentsWithPicturesAreRebuiltAhead`,
  `DeflateRebuild.StreamsAboveTheInflationLimitStayCompressed`,
  `DeflateRebuild.InverseReadsOneStreamAtATime`,
  `Optimizer.BulkBlocksBoundTheDecoderMemory`. The sixth rule has no test of its
  own: one would need minutes at Maximum. A transform that takes its parts whole
  holds their sizes and not the blocks they lie in:
  `Archive.SmallTransformInputsLetTheirBlocksGo`,
  `full.Cli.MemoryCapSmallPartsLetTheirBlocksGo`.

<a id="d-0095"></a>
## D-0095 Rebuild documents on all threads within fixed memory (0.5.0)

- **Context:** With `D-0094` the pictures inside PDF and old Office files are
  repacked. Extracting `docs-office` then took 0.44 s at Balanced and 0.52 s at
  Maximum instead of 0.04 and 0.15 s, with peaks of 79 and 104 MiB instead of 42
  and 61 (run `51873430629`). Pictures were rebuilt one after another, the DEFLATE
  streams of the largest document on one thread, and glibc kept freed buffers for
  each thread.
- **Decision:** four rules. The first replaces rule 5 of `D-0094`, the second its
  "one after another" in rule 2.
  1. Pictures inside documents are rebuilt side by side while their coefficients
     (130 bytes for each block of 8 by 8 samples) fit into 24 MiB together. Memory
     is given out in the order asked for. A picture that needs more is rebuilt
     alone, and so is a `jpeg-jxl` one, whose size is not known in advance.
     Threads without a document of their own take the largest pictures left.
  2. The streams of a file rebuilt from many times its size are compressed on all
     threads. The next block is decoded when nothing uses any block but the last,
     so two are in memory at most.
  3. zlib gets data that crosses blocks in pieces of whole 32 KiB. After a piece
     that ends less than 262 bytes before a multiple of the window size, zlib moves
     its window earlier and loses a match over the largest distance.
  4. `packer extract` calls `mallopt(M_MMAP_THRESHOLD, 128 KiB)` when the archive
     holds such documents. The setting stays for the process, so the desktop
     program does not make the call.
- **Measured** (run `52007824584` against `0.4.0`, 4 threads, 5 rounds): extraction
  of `docs-office` takes 0.41 instead of 0.56 s at Balanced and 0.46 instead of
  0.65 s at Maximum, 1.38 and 1.40 times as fast. **The target was 2 times.** The
  peaks are 55 and 78 MiB instead of 81 and 104, within the target of 1.5 times
  those of `0.3.0`. The other corpora stay within the 3% allowed: `mixed` at
  Balanced took 0.222 instead of 0.205 s in this run, but 0.214 instead of 0.215 s
  in run `52038556493` with 25 rounds. The change was accepted with the one missed
  threshold.
- **Measured on the release's code** (run `52053663638`, another processor): 0.43
  instead of 0.55 s and 0.49 instead of 0.64 s, 1.28 and 1.30 times as fast, with
  peaks of 55 and 77 MiB instead of 81 and 106. Every corpus is in
  [release-0.5.0-against-0.4.0.md](reports/release-0.5.0-against-0.4.0.md).
- **Why not faster:** the work takes 0.88 instead of 0.68 s of processor time at
  Balanced and 1.26 instead of 0.98 s at Maximum. Half the time of `0.4.0` would
  need 3.1 and 3.9 busy processors out of four from start to end; the run had 2.2
  and 2.7.
- **Rejected:** the same allocator setting for every extraction: it costs page
  faults, and other archives have no such peak. One arena for all threads: it left
  up to 77 and 102 MiB in an experiment on WSL, against 64 and 88 with the
  threshold. Three blocks in memory instead of two: a simulation with the streams
  of the largest document gave 10 ms.
- **Compatibility:** archives, the format and the output do not change.
- **Verification:** `DeflateRebuild.InputInPiecesGivesTheSameStreams`,
  `DeflateRebuild.InverseHoldsTwoBlocksAtMost`,
  `Decomposition.PicturesOfADocumentAreRebuiltTogether`,
  `Decomposition.PicturesOfABulkyDocumentLeaveNoBlock`,
  `SystemInfo.LargeBuffersAreReturned`.

<a id="d-0096"></a>
## D-0096 A recovery record from which a damaged archive is repaired (format 1.2) (0.5.0)

- **Problem:** `salvage` rescues the files that damage has not touched. A backup
  medium that loses a few sectors still costs every file in those blocks. With
  parity the lost sectors themselves can be computed.
- **Decision:** `create --recovery <n>%` writes parity between the last index
  record and the trailer, and `repair` writes the archive as it was created.
  1. The unit of damage is a sector of 4096 bytes. Damaged sectors are found by
     their checksums, so the code only has to rebuild sectors whose places are
     known, and one parity sector repairs one lost sector, whichever it is.
  2. The code is a Reed-Solomon code over GF(2^64), computed with an additive FFT
     in `O(n log m)`. A field this large gives every sector of an archive of any
     size a place of its own, and its products are one instruction on x86-64
     (PCLMULQDQ, or VPCLMULQDQ for two at a time) and ARM (PMULL). Processors
     without them use tables.
  3. Parity above 16,384 sectors (64 MiB) is divided among segments of equal size,
     which bounds the memory to two buffers of 64 MiB and 256 KiB for each thread.
     A larger segment would spread the budget over more data: with 16,384 the
     number of random hits in one segment varies by 0.8% of its share (one standard
     deviation).
  4. The checksums are kept in control sectors at both ends of a segment's parity,
     with twice as many control sectors of parity for them. Each repeats the
     layout and the trailer, so any one of them is enough to begin. A third of them
     must be left for a repair, however little else is damaged. A run of damage
     within the budget reaches only one of the two ends, which is half of them.
  5. The record covers the stored bytes, the header included. It needs no
     password and does not know what the archive holds.
  6. The finished archive is read once more for the record. Without a record
     the writer waits every 64 MiB until all of it is written, and then has Linux
     drop these pages. With one it leaves them in the page cache and waits only for
     what came before the last 64 MiB, so that the disk works while the parity is
     computed. Up to 128 MiB are then not written yet; Linux can drop the others at
     any time. Before the archive gets its name all of it is flushed, as before.
- **Compatibility:** the record is announced by an optional feature bit, and
  readers since 0.2.0 accept bytes between the index and the trailer. An archive
  with a record is format 1.2 with `min_reader` 1.1, one without is written as
  before. CI has the released 0.2.5 and 0.4.0 verify and extract one.
- **Rejected:** cutting every archive into 512 slices, as an earlier attempt did:
  3% parity repaired 16 places, however large the archive was. Codes over GF(2^8)
  or GF(2^16) with interleaving: they need less arithmetic, but the budget then
  holds for each of many small groups, and random damage exceeds the share of one
  of them long before 3% are lost. Repairing the file in place: a crash or a
  second fault in the middle would leave less than there was.
- **Cost accepted:** 0.6% for checksums besides the parity, one more pass over the
  finished archive during creation, and memory that `resources.max_memory_mib`
  does not limit (L-039). Inserted or removed bytes are not repaired.
- **Measured** (run `52046291437`, an archive of 1 GiB with 3%, Linux runner):
  creation takes 8.29 instead of 7.83 s, 0.944 times the speed without a record,
  where 0.9 was the least allowed. The archive grows by 3.62%, and 7,865 sectors
  can be repaired. 100 random patterns of damage up to that number, also in the
  record itself, were all repaired to identical bytes, in 6.7 s each (median); one
  sector more was refused. A first version reached 0.707 (run `52018583616`): it
  read the archive back from the disk and multiplied one word at a time.
- **Verification:** `ErasureCode.*`, `Recovery.*`,
  `GuiModel.ADamagedArchiveWithARecoveryRecordIsRepaired`,
  `full.RoundTrip.CliContract`, `fast.Compat.ReferenceArchivesRestoreBitExactly`,
  fuzz targets `recovery` and `repair`, and the CI job `linux-recovery`.

<a id="d-0097"></a>
## D-0097 Incremental archive updates (`packer update`) (0.6.0)

- **Problem:** Keeping an archive of a large folder up to date by running
  `packer create` re-encodes every unchanged file, which on a `Maximum` archive
  can take minutes when only a handful of files changed.
- **Decision:** Add `packer update <archive> <input>...` (`src/engine/update.cpp`),
  which writes a new `.pkra` archive from the old one and encodes only what
  changed.
  1. **No format change:** Updated archives stay format 1.1 (or 1.2 when a
     recovery record is present) and are verified and extracted by `v0.4.0`.
  2. **Copy intact blocks without decoding:** Unchanged files (matched by
     lossless path key, size, and `mtime`, or BLAKE3 digest under
     `--check-content`, using `content_origin` original size/digest when
     present) and moved/renamed files (detected by hashing only newly appeared
     files whose size matches a gone file) reuse their old streams. A kept block
     is read directly as verified compressed payload via
     `ArchiveReader::read_block_payload()` and written without decoding.
  3. **Encrypted re-sealing:** Encrypted archives stay encrypted under a fresh
     archive UUID, fresh Argon2id salt, and fresh data key, keeping the original
     Argon2id `opslimit`/`memlimit`; copied blocks are opened and re-sealed
     under the new data key so no XChaCha20-Poly1305 nonce repeats.
  4. **Dead-byte limits, small-block joining, and rebuild thresholds:** Blocks
     with more than 25% dead raw bytes (computing union of live chunk intervals
     plus live dependent-block references to fixed point) are dropped and their
     surviving files are re-encoded. A whole-archive pass then batches drops of
     the deadest remaining blocks until kept dead bytes are at most 3% (both
     raw and estimated packed bytes) or the >50% fresh-rebuild threshold is
     reached. For solid profiles, small non-store, non-derived kept blocks left
     by earlier updates (below `min(solid_block / 8, total_raw / 8, 4 MiB)` and
     not depended on by a larger, store, or derived kept block) are joined
     strictly within their matching solid lane (`route_for`) so untouched lanes
     from the initial `create` are not re-encoded. If more than 50% of total
     content bytes must be encoded, the entire archive is rebuilt fresh.
  5. **Crash safety and verification:** The new archive is written to a
     temporary file, verified in full (`verify_archive`, no `--no-verify`),
     checked that the old archive's identity/size/mtime did not change during
     the run, and atomically renamed into place after closing the old reader
     handle (required on Windows).
  6. **Refused inputs and policies:** Deterministic archives (`--deterministic`)
     are refused naming `create`; damaged headers, indexes, index copies,
     blocks, or recovery records are refused naming `repair`; missing inputs
     and empty input folders (for non-empty archives) are refused; untouched
     top-level archive roots stay intact; unreadable input files keep their old
     archived version with a warning and exit 1 (or abort under
     `--on-unreadable abort`); `--keep-deleted` preserves missing paths;
     recovery record percentage is inherited unless overridden by
     `--recovery <n>%` (`0` removes it).
- **Cost accepted:** Deleted or replaced file bytes can remain inside kept
  blocks while at most 25% of a block is dead (L-040; use `create` for certain
  removal), and changed large files are stored whole again.
- **Since 0.9.0:** `packer delete` and `update --purge-deleted` leave no such byte
  ([D-0106](#d-0106)), and a changed file refers to what it still holds of its old
  version ([D-0105](#d-0105)).
- **Verification:** `fast.Update.*` (including 10 randomized update chains and
  block-dependency propagation), CLI contract tests, fuzz target `update`, CI
  job `linux-update` (`scripts/check-update.py`: 20 chains, 50+ random
  `SIGKILL` runs before rename, `v0.4.0` compatibility, and `sources` `Maximum`
  <= 0.10x create time), and `bench.yml` `mode=update` (`silesia` `Maximum`
  changed `xml` <= 0.10x create time).

<a id="d-0098"></a>
## D-0098 An archive names the built-in profile it was made with (0.7.0)

- **Problem:** `packer update` compressed new content at `Balanced` unless
  `--profile` was given. An archive made at `Maximum` got `Balanced` blocks that
  way, and became a `Balanced` archive when an update made it anew, with only a
  line in the report.
- **Decision:** The `writer` text of the index, which was the program and its
  version, ends with `; profile <name>` when the settings are those of a
  built-in profile. `update` and the desktop program read it and use that
  profile by default.
  1. **No format change.** The text is limited to 256 bytes and no reader
     interprets it, so 0.4.0 to 0.6.0 read these archives. It is read after
     the archive is open, because the index of an encrypted archive is sealed.
  2. **The settings count, not the name a profile gives itself:** an exported
     and edited profile keeps the name "Balanced". `same_as_builtin` compares
     all settings but threads, memory and temporary storage, and verification.
     A limit on the decoder's memory or on the dictionary counts, because it
     decides which codecs may be used.
  3. **The text is not trusted.** Only the exact name of a built-in profile
     counts; everything else is the same as no name.
  4. **An archive without a name** is updated at `Balanced` with a note and
     stays without one, because most of it may have been made otherwise.
     `--profile` gives it one. An update with changed settings takes it away.
- **Rejected:** storing the whole profile (kilobytes in every archive, and
  settings from an untrusted file would decide memory and time), and a new
  section of the index (older releases would skip it, but nothing needs it).
- **Cost accepted:** up to 30 bytes for each copy of the index before it is
  compressed.

<a id="d-0099"></a>
## D-0099 WAVE audio through TAK-X (measured, not in 0.7.0)

- **Method:** a stream transform `wav-takx` that takes the files that `wav-flac`
  takes and stores their samples as a TAK-X stream (TAK-X 2.16.0, MIT, by the
  author of Packer) instead of a FLAC stream.
- **Measured** on `wav-cc0` (32,482,096 bytes, Linux, four threads, five rounds
  with the released 0.6.0 in turns, run
  [`52422359106`](https://github.com/mkduncan/Packer/actions/runs/52422359106)):

  | | Balanced | Maximum | Creation | Extraction |
  |---|---:|---:|---:|---:|
  | `wav-flac` (0.6.0) | 16,738,004 | 16,738,034 | 1 | 1 |
  | `wav-takx`, preset 1 | 16,228,904 | 16,228,932 | 0.48 to 0.49 times as fast | 0.53 to 0.54 |
  | `wav-takx`, preset 2 | 16,099,181 | 16,099,211 | 0.15 times as fast | 0.42 to 0.43 |

- **Decision:** not in 0.7.0. On Windows the library's tables lie in writable
  static memory, so every start of the program takes 2.5 MiB more, whether
  there is audio or not. Under the 12 MiB of the memory tests the debug build
  and the coverage build ended with the wrong exit code because of it (runs
  [`52496905205`](https://github.com/mkduncan/Packer/actions/runs/52496905205),
  [`52523196504`](https://github.com/mkduncan/Packer/actions/runs/52523196504)).
  The limit of the tests stays. 3% for one kind of file does not justify more
  memory for all.
- **When it is tried again:** the tables have to be made when they are first
  used. The code is at `refs/pull/79/head`, commit `d810c9f`: preset 1, in
  Maximum and Extreme only, because creation misses the limit of half the speed
  that Balanced has. The number `0x0094` stays reserved for it.
- **Since 0.9.0:** it is in Packer, in that form ([D-0110](#d-0110)).

<a id="d-0100"></a>
## D-0100 GIF images as pixels (0.7.0)

- **Problem:** GIF packs its images with LZW, so Packer stored a GIF file nearly
  as large as it is.
- **Method:** stream transform `gif-rebuild` (`0x0095` v1, core tier). The pixels
  are a stream of their own, and the LZW codes are written again on extraction.
- **No encoder is bound.** LZW gives an encoder three choices: which string a
  code stands for, where the table is cleared, and how the bytes are divided into
  blocks. All images of the 115 files of `gif-docs` take the longest string each
  time. The other two choices are parameters, 5 to 12 bytes for most images and
  one byte when an image makes the choices of the image before.
- **Decision:** on in every profile with transformations. The transform guard
  measures each file.
- **Measured** against 0.6.0 on `gif-docs` (115 files, 24,272,407 bytes, all of
  them rebuilt; run
  [`52453898656`](https://github.com/mkduncan/Packer/actions/runs/52453898656)):

  | Profile | 0.6.0, bytes | 0.7.0, bytes | Creation | Extraction |
  |---|---|---|---|---|
  | Balanced | 24,140,421 | 19,844,481 (-17.8%) | 0.20 s to 6.01 s | 0.04 s to 0.72 s |
  | Maximum | 24,140,567 | 16,746,274 (-30.6%) | 0.17 s to 180.97 s | 0.04 s to 2.95 s |

- **GIFs inside other files:** in `silesia`, `mozilla` holds 714 of them and `samba`
  81, and Packer opens both files. Maximum makes `mozilla` 10.9% and `samba` 8.9%
  smaller, and the corpus 3.29% (Balanced: 0.43%). Alone, `mozilla` takes as long
  as before. The whole corpus takes 199.4 s instead of 133.5 s at Maximum (257.9 s
  instead of 166.8 s on another processor). Probably
  the pixels fill one more block, which is packed when the other threads have
  nothing left to do; that was not measured (runs
  [`52453908882`](https://github.com/mkduncan/Packer/actions/runs/52453908882),
  [`52463564135`](https://github.com/mkduncan/Packer/actions/runs/52463564135)).
- **Cost accepted:** 0.6.0 only copied these files; now their pixels are
  compressed.
- **Rejected:** a list of corrections for images whose encoder does not take the
  longest string. None of the 115 files needs one; such an image stays as it is.
- **Compatibility:** 0.6.0 and older name the unknown method and refuse the files
  that use it; the rest of the archive extracts. `--set transforms.gif-rebuild=false` makes archives that they read whole.

<a id="d-0101"></a>
## D-0101 Base64 in texts, decoded (0.7.0)

- **Problem:** Base64 writes three bytes as four characters. A codec gets most of
  that back, but a picture in it is never seen as a picture, and the repeated
  parts of two attachments do not look alike.
- **Method:** stream transform `base64-split` (`0x0096` v1, core tier). Each run is
  decoded and becomes a stream, so that a JPEG in an e-mail goes through
  `jpeg-brunsli` and equal attachments are stored once.
- **What counts as a run:** at least 2048 characters in one line, or in lines of one
  length. Its index entries cost more than a shorter one gives. At least 40
  different characters keep out hexadecimal digits, DNA, and numbers, which are
  easier to compress as they are.
- **Decision:** on in every profile with transformations. The parts are always
  smaller than the text, so the transform guard measures them (`measure_parts`);
  otherwise a text could grow, because its Base64 is no longer beside text like
  it.
- **Cost accepted:** the classifier reads up to 1 MiB of a text instead of 64 KiB,
  because the attachment of an e-mail or the first picture of a notebook often
  lies behind that. Base64 that begins later in a file is not found.
- **Measured** against 0.6.0 on `base64-text` (19 files, 48,095,273 bytes; run
  [`52453898656`](https://github.com/mkduncan/Packer/actions/runs/52453898656)):

  | Profile | 0.6.0, bytes | 0.7.0, bytes | Creation | Extraction |
  |---|---|---|---|---|
  | Balanced | 25,687,995 | 19,537,980 (-23.9%) | 0.80 s to 16.95 s | 0.09 s to 4.04 s |
  | Maximum | 25,092,587 | 17,744,083 (-29.3%) | 91.31 s to 101.72 s | 0.31 s to 14.36 s |

- **Rejected:** the alphabet of URLs (`-` and `_`), lines shorter than 24
  characters, and Base64 inside binary files.
- **Compatibility:** as for `gif-rebuild`, with `--set transforms.base64-split=false`.

<a id="d-0102"></a>
## D-0102 Pixels in a lane of their own, and files whose bytes may be plain (0.8.0)

- **Problem:** 0.7.0 unpacks the pixels of GIF images and packs them like any
  other binary data. `gif-docs` (24 MB) took 283 s to create at Maximum.
- **Where the time went** (run
  [`52658460839`](https://github.com/mkduncan/Packer/actions/runs/52658460839)):
  - In `gif-docs` at Maximum the transform guard took 240 s of the 283 s, one
    file after the other, nearly all of it in Brotli at level 11. On pixels it
    takes ten times as long as the other codecs together, for less than 1%.
  - In `silesia` at Maximum the pixels of 795 images made the last block of
    binary data longer. It was cut into four parts, and Brotli took 17 s for
    each of two of them.
  - In `base64-text` at Balanced one thread put all attachments of an e-mail
    together again.
- **Decision:**
  - Palette indices get the lane `pixels`. The transform names them, because
    nothing in the bytes shows what they are. The lane has no Brotli and no block
    filters, and above 16 MiB only one of the two LZMA2 encoders: 7-Zip's takes
    four times as long for 4% of them.
  - When the parts of a file are larger than the file, the guard measures its
    lanes side by side.
  - One picture of a file can take many times the bytes of another as large. So
    the guard scales its sample by what zstd's fastest level makes of the sample
    and of the whole, instead of by raw bytes.
  - The images of a GIF, and the small inner parts of a file, are rebuilt on
    several threads, within the memory budget. The result does not depend on
    their number.
- **Files whose bytes may be plain:** a TIFF or DICOM file holds compressed or
  plain pixels, and was counted as compressed in either case. An uncompressed
  TIFF of 550,332 bytes in one of the mailboxes was therefore stored as it is.
  Now its bytes decide. From 64 KiB such files get the lane `mixed`; smaller ones
  are not worth a block of their own and join the other binary data.
- **Compatibility:** nothing changes in what is stored, so 0.7.0 reads these
  archives.
- **Measured** against 0.7.0, three rounds with four threads (run
  [`52697721060`](https://github.com/mkduncan/Packer/actions/runs/52697721060)):

  | Corpus | Profile | 0.7.0, bytes | 0.8.0, bytes | Creation | Extraction |
  |---|---|---|---|---|---|
  | `gif-docs` | Balanced | 19,844,481 | 19,193,873 (-3.3%) | 7.08 s to 5.93 s | 0.79 s to 0.80 s |
  | | Maximum | 16,746,270 | 16,488,689 (-1.5%) | 216.56 s to 60.69 s | 3.18 s to 3.26 s |
  | `base64-text` | Balanced | 19,537,972 | 18,939,829 (-3.1%) | 20.81 s to 20.56 s | 4.59 s to 2.11 s |
  | | Maximum | 17,744,077 | 15,881,251 (-10.5%) | 120.31 s to 161.88 s | 15.96 s to 8.04 s |
  | `silesia` | Balanced | 57,010,967 | 56,982,142 (-0.1%) | 5.33 s to 5.44 s | 0.59 s to 0.60 s |
  | | Maximum | 43,156,466 | 43,082,923 (-0.2%) | 200.95 s to 167.15 s | 2.76 s to 2.33 s |

- **Cost accepted:**
  - `base64-text` takes a third longer to create at Maximum, because pictures that
    were stored are now compressed.
  - Several pictures at once need more memory: `gif-docs` at Balanced 329 MiB
    instead of 201 to create and 236 instead of 159 to extract, at Maximum 430
    instead of 330 to extract.

<a id="d-0103"></a>
## D-0103 Tables by columns (0.8.0)

- **Problem:** in a CSV file, and in JSON with a record in each line, the cells that
  look alike are a line apart, with the cells of all other columns between them.
- **Method:** stream transform `column-split` (`0x0097` v1, core tier). The cells of
  a column stand together. The text between the cells is stored once for all lines
  that share it, exactly as it is, so that every separator, space, quotation mark
  and key comes back. A line of another shape is stored as it is.
- **What counts as a table:** a CSV, TSV or JSON file of at least 32 KiB in whose
  first 64 KiB nine of ten lines have the same number of fields, or most lines are
  JSON records of few kinds. When more than a quarter of the text has no columns,
  the file is left alone. A smaller file shares a block with others like it, and
  gains nothing.
- **Decision:** on in every profile with transformations. The parts are as large as
  the file, so the transform guard measures them each time.
- **Measured** against 0.7.0 on `tables` (7 files, 69,377,345 bytes: six CSV files
  and one of JSON lines, from two sources), three rounds with four threads (run
  [`52702333616`](https://github.com/mkduncan/Packer/actions/runs/52702333616)). The
  goal was at least 5% at Balanced:

  | Profile | 0.7.0, bytes | 0.8.0, bytes | Creation | Extraction |
  |---|---|---|---|---|
  | Balanced | 12,673,956 | 11,848,303 (-6.5%) | 1.50 s to 1.78 s | 0.11 s to 0.25 s |
  | Maximum | 9,768,551 | 9,043,729 (-7.4%) | 57.48 s to 76.92 s | 1.85 s to 1.22 s |

  Peak memory does not grow. The eight other corpora without GIF images or Base64
  have no such file: none of their archives grows by more than 36 bytes (run
  [`52702337030`](https://github.com/mkduncan/Packer/actions/runs/52702337030)).
- **Cost accepted:** a table takes twice as long to extract at Balanced, and a third
  longer to create at Maximum. `silesia` gets 75,018 bytes (0.17%) larger at
  Maximum than without this method (runs
  [`52697721060`](https://github.com/mkduncan/Packer/actions/runs/52697721060) and
  [`52709859360`](https://github.com/mkduncan/Packer/actions/runs/52709859360)), which
  takes back what D-0102 gained there. Which of its files that is was examined for
  0.9.0 ([D-0108](#d-0108)).
- **Rejected:** storing the difference to the line before in columns of whole
  numbers. That made eight tables 1.5% smaller at Balanced and 3.4% larger at
  Maximum (run [`52694983727`](https://github.com/mkduncan/Packer/actions/runs/52694983727)).
- **Compatibility:** 0.7.0 and older name the unknown method and refuse the files
  that use it; the rest of the archive extracts.
  `--set transforms.column-split=false` makes archives that they read whole.

<a id="d-0104"></a>
## D-0104 Updates do not cut a large block that they make anew (0.8.0)

- **Problem:** some updates of a small archive take as long as `create`. In
  `sources` at Balanced one text block of 27.7 MB holds 83% of the content. Ten
  changed files take 0.3 s, but after a few such updates the dead bytes pass 3%,
  and the block is made anew.
- **Tried:** cutting such a block into four, six or eight, so that the next update
  makes only one part of it anew. The goal was that no update takes more than half
  of `create`, and that the archive stays within 5% of a new one.
- **Measured** with ten updates of ten changed files each and four threads (run
  [`52712808116`](https://github.com/mkduncan/Packer/actions/runs/52712808116),
  never merged; the runs before it are in the [ledger](VERIFICATION.md)):

  | Files, profile | Parts | Slowest update, as a share of `create` | Largest archive against a new one |
  |---|---|---|---|
  | `sources`, Balanced, 10 series | 4 | 0.14 to 0.84 | +2.9% to +7.0% |
  | the same | 6 | 0.15 to 0.85 | +3.5% to +8.7% |
  | `sources`, Balanced, 5 series | 8 | 0.14 to 0.85 | +3.4% to +5.8% |
  | `mixed`, Balanced, 2 series | 4 | 0.78 and 1.00 | +1.1% and +2.4% |
  | `sources`, Maximum, 1 series | 4 | 0.47 | +3.5% |

- **Decision:** rejected. The update that cuts the block still takes most of the
  time of `create`, and cutting makes the archives larger: in one of the ten
  series up to 7.0% with four parts, in two of them up to 8.7% with six. In one
  more series no block was made anew, and the archive ended 5.8% larger.
- **What may help:** most of that time goes into trying methods for a block whose
  old one names the method that won. That alone was not enough ([D-0105](#d-0105)).

<a id="d-0105"></a>
## D-0105 Updates use the old version of a changed file, and the method that won before (0.9.0)

- **Problem:** some updates of a small archive took as long as `create`, or longer
  ([D-0104](#d-0104)). Ten changed files leave dead bytes in the largest block, and
  once these pass 3% of the archive, the block is made anew with a full search.
- **Tried first:** taking over the method of the old block, and other limits for
  dead bytes. With a limit of 1.5% the slowest of ten updates still took 0.92 of the time
  of `create` at Maximum, and as long as `create` at Balanced (run [`52907356632`](https://github.com/mkduncan/Packer/actions/runs/52907356632)):
  one large block that is packed once takes most of that time by itself.
- **Decision:**
  1. A block that is packed anew gets the method that won for the old block that
     held most of it. The profile's search runs only when the result is more than
     1% larger than at the old block's ratio, or when the block holds mostly new
     bytes, is smaller than 1 MiB, or has a dictionary.
  2. A changed file of 64 KiB or more refers to the pieces of its old version that
     it still holds, and what is new is packed with the lost pieces as a dictionary.
     A smaller file is packed with its whole old version as the dictionary. What a
     new block reads counts as used, so the old block stays.
  3. Bytes that only other blocks read count as dead once they pass a tenth of
     what is kept. A file that has cost 256 KiB in this way, or whose version is
     read through two others, is packed whole again.
  4. An unchanged file keeps the parts that it was made of when one of its blocks
     goes. What the other blocks hold of it stays there, and the rest is read from
     the old archive. Nothing is taken apart again. The first version did that, and
     kept the blocks as well, so an archive could hold a large part twice: ten
     updates of `mixed` grew by up to 17% (run
     [`52930271850`](https://github.com/mkduncan/Packer/actions/runs/52930271850)).
  5. A block that is stored as it is, like that of a video, is made anew by copying.
     It goes when a twentieth of it is dead, or a 400th of the archive.
  6. A block whose lost pieces take more than a 400th of the archive is made anew at
     once, as long as such blocks hold no more than an eighth of the content.
- **Trust:** anybody can have made the archive. What it says about methods only
  chooses among the methods, levels, and filters that the profile would try, and
  every limit of the search and of extraction applies to the choice. The fuzz
  target for archives updates and deletes with such archives.
- **Measured** against 0.8.0 (run [`52954763019`](https://github.com/mkduncan/Packer/actions/runs/52954763019)):

| Ten updates of | Slowest against `create`, 0.8.0 | 0.9.0 | Largest against a new archive, 0.8.0 | 0.9.0 |
|---|---|---|---|---|
| ten files of `sources`, Balanced, ten series | 0.15 to 1.03 | 0.15 to 0.30 | +5.77% | +0.16% |
| ten files of `sources`, Maximum | 1.01 | 0.11 | +1.81% | +0.19% |
| one file of `mixed`, Balanced, four series | 0.21 to 1.08 | 0.22 to 0.49 | +2.02% | +0.14% |
| two files of `silesia`, Balanced, two series | 1.02 to 1.10 | 0.64 to 0.66 | 0.00% | +0.02% |

`silesia` has twelve files. Two of them are most of a block or more, and that is packed anew.

- **Cost accepted:** an archive is at most 0.14% larger than 0.8.0 makes it, and the smallest updates of `sources` take 0.41 s instead of 0.37 s, because the old versions are read.
- **Compatibility:** no new method. 0.8.0 reads and updates these archives.

<a id="d-0106"></a>
## D-0106 `packer delete` and `update --purge-deleted` leave no byte of what is gone (0.9.0)

- **Problem:** `update` copies a block with up to a quarter of dead bytes, so
  deleted content could stay in the archive, and nothing removed an entry whose
  input folder is gone.
- **Decision:** a block stays only when a kept entry uses each of its bytes. Any
  other block is packed anew from the parts that are still used, and so is a block
  that reads one of those as a dictionary or as a delta base. The parts of a file
  that was taken apart are treated in the same way. A part that a kept file shares
  stays: it is content of that file. Nothing refers to old versions in this mode.
- **Safety:** as with `update`, the new archive is written beside the old one,
  verified in full, and renamed onto it.
- **What stays outside the archive:** the bytes of the old file on the disk. The
  documentation says so, because no program can erase them reliably on solid-state
  disks, in snapshots, or in backups.
- **Evidence:** the tests give entries markers and look for them in every decoded
  block, dictionary, and name: `Delete.*` in `tests/unit/test_delete.cpp`, for solid
  blocks, shared pieces, deltas, tables stored by columns, and rebuilt streams. The
  kills at every step and the full disk are in `linux-update`
  (`scripts/check-update.py`).
- **Rejected:** overwriting the old archive before it is removed. It would give up
  the only good copy, and would promise what a solid-state disk does not do.

<a id="d-0107"></a>
## D-0107 One set of patterns for `list`, `extract`, and `delete` (0.9.0)

- **Decision:** a pattern without a slash means the name of an entry in any folder,
  as for `create --exclude`. One with a slash goes from the top, folder by folder,
  and `**` stands for any number of folders. A name without `*` and `?` is compared
  exactly, as before. A pattern that matches nothing is an error: a typing mistake
  must not look like an empty result.
- **`list` shows shares:** in a solid block no file has a size of its own. A block's
  bytes are divided in proportion to the content that each file has in it, and
  rounded so that the shares of all files add up to the bytes of the blocks.
- **Measured** with 100,000 entries: one file by a pattern takes 0.198 s, and by its name 0.206 s (run [`52952215025`](https://github.com/mkduncan/Packer/actions/runs/52952215025)).
- **Compatibility:** an entry whose name holds `*` or `?` needs `--literal`.

<a id="d-0108"></a>
## D-0108 The cells of tables get blocks of their own (0.9.0)

- **Question of [D-0103](#d-0103):** which files of `silesia` grew through
  `column-split`. The answer is `samba`, and not its tables: alone, it is 54,277
  bytes smaller with the method. In the whole of `silesia` the cells of two of its
  parts joined the block of the texts, moved about 811 KB from one block to
  another, and made the archive 75,068 bytes larger (run
  [`52908494648`](https://github.com/mkduncan/Packer/actions/runs/52908494648)).
  One of the two parts is a C header with 71,785 numbers, which had been taken for
  JSON lines.
- **Decision:** the cells go into blocks of their own, as the pixels of pictures do
  ([D-0102](#d-0102)), with the same methods as texts. A number that is followed by
  a letter, as in `0x41`, is not JSON.
- **Measured:** five rounds against 0.8.0 with four threads (run [`52959743755`](https://github.com/mkduncan/Packer/actions/runs/52959743755) and [`52959755764`](https://github.com/mkduncan/Packer/actions/runs/52959755764)): `silesia` at Maximum takes 43,131,419 bytes instead of 43,157,947 (0.7.0: 43,156,466), and `tables` 8,819,685 instead of 9,043,729, in 47 instead of 78 seconds. Creating `tables` needs 678 MiB instead of 419. At Balanced `tables` is 0.24% larger.
- **Compatibility:** no new method.

<a id="d-0109"></a>
## D-0109 How long a job will still take (0.9.0)

- **Problem:** `create` showed the per cent of the bytes read. At Maximum all bytes
  are read after a few seconds, so the display stood at 100% for a minute or more,
  first while the blocks were packed and then while the archive was checked.
- **Decision:** each block tells a meter how long its next step and the rest of it
  should take. The expected times are the modeled ones that choose the methods
  ([D-0022](#d-0022)), corrected by what this computer needed for the samples, for
  whole blocks, and for the checks so far. It counts processor time. The rest of the
  job is the longest block, or the work of all blocks at the rate that the job has
  had, whichever is longer, and then the check of the archive. While a step runs,
  the clock counts it down.
- **Tried first:** the work divided among all threads. At half of the time that was
  up to 182% off for `sources` and 76% for `silesia` (run
  [`52939908584`](https://github.com/mkduncan/Packer/actions/runs/52939908584)): blocks
  that wait for memory leave threads idle, and one slow codec corrected all others.
  With processor time, `sources` was still 128% off (run
  [`52948575449`](https://github.com/mkduncan/Packer/actions/runs/52948575449)): PPMd
  had the best sample of the largest block, and its blocks are cut and packed again,
  but Brotli won the whole block. A codec with a large window now counts 5% less than
  its sample says. `silesia` was up to 45% off (run
  [`52957805079`](https://github.com/mkduncan/Packer/actions/runs/52957805079)), because
  two of the six slices of a block take five times as long as the others. A slice that
  is packed alone now speaks for itself.
- **What it must not do:** the measured times are for the display only. No decision
  of the optimizer reads them, so archives stay the same bytes on every computer.
- **Measured** at half of the time of `create` at Maximum with four threads, on two
  computers with three rounds each (run
  [`52965337622`](https://github.com/mkduncan/Packer/actions/runs/52965337622)): 5% to 18%
  off for `sources`, and 1% to 24% for `silesia`. At other times it can be further off:
  after 80% of `silesia` the display said two minutes where 37 seconds were left. Jobs
  of a few seconds, as at Balanced, end before the meter has learned anything.
- **Output into a file** (`--progress`) has not changed.

<a id="d-0110"></a>
## D-0110 WAVE audio through TAK-X at Maximum and Extreme (0.9.0)

- **What changed since [D-0099](#d-0099):** TAK-X 2.18.0 makes its tables when a
  stream first needs them. A program that links it no longer takes 2.5 MiB of
  memory at every start. With 12 MiB of memory, 900 of 900 runs of `verify` and
  `extract` in three Windows builds, the coverage build among them, ended with exit
  code 5 (run [`52972676978`](https://github.com/mkduncan/Packer/actions/runs/52972676978));
  for D-0099, 238 of 720 runs of the coverage build had ended with 3.
- **Method:** as in D-0099: stream transform `wav-takx` (`0x0094` v1, extended
  tier). It takes the files that `wav-flac` takes, and the samples are a TAK-X
  stream of preset 1 instead of a FLAC stream. Only TAK-X's library is built, not
  its compatibility code for TAK 2.3.3 (LGPL).
- **Measured** on `wav-cc0` (11 files, 32,482,096 bytes) against 0.8.0, five rounds
  in turns with four threads (run
  [`52930985996`](https://github.com/mkduncan/Packer/actions/runs/52930985996)):
  16,228,926 bytes instead of 16,738,068 (-3.0%). Creation is 0.52 times as fast,
  extraction 0.50 times, and creation takes 142 MiB of memory at most instead of 88.
- **Decision:** on in Maximum and Extreme. Creation takes about twice as long, so
  Balanced keeps `wav-flac`.
- **Not in a preservation profile:** no encoder is bound, but TAK-X has a single
  implementation, while many programs decode FLAC.
- **Compatibility:** 0.8.0 and older name the unknown method and refuse the files
  that use it; the rest of the archive extracts. `--set transforms.wav-takx=false`
  makes archives that they read whole.

<a id="d-0111"></a>
## D-0111 Zopfli is asked only where it can be the encoder, and xz-rebuild is off (0.10.0)

- **Problem:** 475 Office files of 62.9 MB took five to eighteen minutes at Balanced,
  for which 7-Zip needs four seconds, and three `.tar.xz` files of 34.1 MB two minutes
  ([L-041](known-limitations.md#l-041) of 0.9.0). Nearly all of that went into tries of
  `deflate-rebuild` with Zopfli, which needs a hundred times as long as other encoders,
  on streams that Zopfli had not written, and into the search of `xz-rebuild`, whose
  result was then dropped at Balanced.
- **Decision on Zopfli:** libdeflate packs the inflated stream once, at level 12. A
  stream that is more than 1% and 4 bytes larger than that is not Zopfli's, because
  Zopfli's output is among the smallest there is. After eight streams in a file that
  passed this and that no setting of Zopfli explains, the rest of the file is not asked,
  unless a stream before them was Zopfli's.
- **The limit was checked** on 120 PNG files of the game data, which `zopflipng` packed
  anew with 1 to 50 iterations, and on 300 small texts packed with `zopfli` (run
  [`53228699953`](https://github.com/mkduncan/Packer/actions/runs/53228699953)). From five
  iterations on, one stream of the 420 is above the limit: 1,316 bytes, for which
  libdeflate needs 1,248. With three iterations there are two, with two iterations six,
  and with one twelve. The files that this run made with the programs' own settings take
  529,248 instead of 529,240 bytes, and 25.0 instead of 68.4 seconds to pack.
- **Decision on xz:** `xz-rebuild` is off at Balanced and Maximum and on at Extreme. At
  Maximum it saves 1.9 MB of the three `.tar.xz` files for 32 seconds more at extraction,
  60 KB for each of them. A method that is slower to read back than what Maximum has must
  save 100 KB for each second that it adds. `--set
  transforms.xz-rebuild=true` switches it on.
- **Measured** at Balanced with four threads against 0.9.0 (same run, on an EPYC 7763):
  Office files 1,086 to 18.2 seconds, `.tar.xz` 125.9 to 0.15, the ISO image 44.9 to 2.7,
  PDF files 57.8 to 8.6 (EPYC 9V74). No archive is larger by more than 4 bytes.
- **Compatibility:** nothing changes in the format.

<a id="d-0112"></a>
## D-0112 ZIP files with many members are opened in sections (0.10.0)

- **Problem:** seven JAR files stayed 61% larger than with the best other tool. The table
  of DEFLATE streams in the parameters of `deflate-rebuild` may have 64 KiB, and the
  encoder counted 44 bytes for each stream, where an entry takes about 11. So the
  streams behind the first 1,489 stayed packed.
- **Decision:** the entries are counted as they are written. A file with more streams
  than one table holds is cut into consecutive sections by `container-split`
  ([D-0033](#d-0033)), and each section is rebuilt with a table of its
  own. Up to 1,048,576 streams of a file are taken.
- **The guard looks at 8 MiB of a ZIP file** instead of 1 MiB for each lane
  ([D-0061](#d-0061)), when its parts are larger than 4 MiB. Files of a source tree are
  like each other over distances that the small sample leaves out. Without this, a large
  ZIP file was kept packed although it gets smaller, or opened although it does not.
- **Measured** against 0.9.0 with four threads (run
  [`53228699953`](https://github.com/mkduncan/Packer/actions/runs/53228699953)): the seven JAR
  files take 12,922,378 instead of 18,073,814 bytes at Balanced (-28.5%) and 10,390,306
  instead of 16,680,356 at Maximum (-37.7%); the source ZIP files of git, Redis, and Django
  19,817,785 instead of 25,205,268 (-21.4%) and 16,416,538 instead of 23,230,682 (-29.3%).
  No other corpus is larger.
- **The price:** a file that is opened has to be packed again when it is extracted. The
  JAR files take 0.66 seconds instead of 0.32 and 124 MiB instead of 67 at Balanced.
- **Compatibility:** 0.9.0 and older releases read the archives.

<a id="d-0113"></a>
## D-0113 Maximum without zstd and Brotli, and with one LZMA2 encoder (0.10.0)

- **Problem:** Maximum tried zstd 19, Brotli 11, and two LZMA2 encoders beside bsc and
  PPMd, and kept the smallest result. Without zstd, Brotli, and liblzma's encoder none of
  the twelve corpora gets more than 0.5% larger.
- **Decision:** Maximum has 7-Zip's LZMA2 encoder with the settings `extreme`, bsc, and
  PPMd. 7-Zip's encoder searches for matches on a second thread, when the job has one
  (`LzFindMt.c`; the output is the same as with one). Extreme keeps every codec and
  both encoders.
- **Pixels of pictures** get 7-Zip's encoder without `extreme`, which takes twice as long
  there for 2%: `gif-docs` in 32.3 seconds and 16,343,549 bytes instead of 75.7 seconds and
  16,066,239 (0.9.0: 78.0 and 16,488,687; run
  [`53242497096`](https://github.com/mkduncan/Packer/actions/runs/53242497096)).
- **A flag of the SDK's threads** (`stopWriting`) is set by one thread while another reads
  it, and is a plain `int` there. `cmake/deps/lzfindmt_atomic.c` compiles the file with the
  flag as an atomic one; ThreadSanitizer found it. `LzFindOpt.c` doubles a negative offset
  with a shift, which C leaves undefined; `cmake/deps/lzmasdk.cmake` makes that a
  multiplication, and UndefinedBehaviorSanitizer found it.
- **Delta blocks** of similar files ([D-0036](#d-0036)) need a codec that reads a base.
  zstd still writes those, and nothing else, when similarity detection is on and no
  codec of the profile can do it. With a single codec chosen (`--codec`) it does not.
- **Measured** at Maximum with four threads against 0.9.0 (run
  [`53231754727`](https://github.com/mkduncan/Packer/actions/runs/53231754727)): `docs-office`
  72.1 to 16.6 seconds, `sources` 72.5 to 17.3, `mixed` 24.3 to 9.4, `tables` 50.0 to 18.6,
  `silesia` 175.2 to 71.8, `binaries` 59.2 to 29.1, `enwik8` 21.2 to 15.4. Of the twelve
  corpora none is more than 0.43% larger (`sources`). Archives are the same with 1, 2, and
  8 threads.
- **The price is mail:** 5,575,730 instead of 5,258,608 bytes (+6.0%), 1.2% less than
  7-Zip's 5,642,077. `--set codecs.brotli.enabled=true` brings Brotli back.
- **Compatibility:** nothing changes in the format.

<a id="d-0114"></a>
## D-0114 Files side by side, to the end of an archive (0.10.0)

- **Problem:** when an archive was read, files were rebuilt on several threads only
  within its first 16 MiB, and one after another from there on. When it was made, one
  thread searched the files for what can be unpacked, and the others helped only inside
  a file.
- **Reading:** the files that will be read next are rebuilt ahead of use in a window of
  32 MiB that moves along the archive. A file that is written makes room for the next.
  `packer test` uses it too. The blocks under those files take at most 128 MiB and the
  work on them at most 96 MiB besides, whatever the archive says; a file that needs more
  is left to the thread that writes, which then has all threads for it. Pictures inside
  documents keep the limit of [D-0095](#d-0095), and files that are pictures have one of
  160 MiB together.
- **Making:** each thread searches a file of its own among the next ones. What it finds
  (the outputs of transforms and what the guard measured) is kept under a digest of
  everything that it was made from, and the thread that walks through the files takes it
  from there instead of computing it again. A file gets as many of the threads as it is
  of the bytes that are left. Nothing is decided by the threads, and the
  archive is the same with any number of them.
- **Memory:** the file that the walk comes to next takes what it needs, as before. What
  the other threads take beside it, and what is found and not yet used, stays within
  96 MiB: a thread says what it is about to take, for outputs, for their copies, and for
  the encoders of a measurement, and waits until there is room. At least eight times its
  size is counted for a file in work, and 48 times for a JPEG image, whose search needs
  about that. The files in work may expand together to what the profile allows for one
  file. A file of more than 12 MiB is left to the walk with all threads inside it: two
  APK files had taken 1.45 times as long when each had one thread.
- **With a memory limit** files are searched one after another as before, because a
  transform that finds no memory would otherwise depend on the file beside it.
- **Measured** at Balanced with four threads (runs [`53254825828`](https://github.com/mkduncan/Packer/actions/runs/53254825828),
  [`53274766156`](https://github.com/mkduncan/Packer/actions/runs/53274766156)): game data is made in 31 seconds instead of 81 and read in 5.7
  instead of 17.9, the Office files are made in 7.8 seconds and read in 1.2 instead of 1.7, and
  `docs-office` is made in 1.35 instead of 2.45. Reading takes 17 to 19 MiB more.
- **The price is memory in making:** blocks now arrive fast enough to be packed four at a
  time where the search used to hold them up. Against 0.9.0 the peak of `gif-docs` rises from
  318 to 590 MiB and that of `base64-text` from 449 to 797; game data takes 88 MiB more and the
  Office files 135.
- **Compatibility:** nothing changes in the format, and archives are the same bytes as
  before this change.

<a id="d-0115"></a>
## D-0115 Quick and Fast Extraction pack with zstd (0.10.0)

- **Problem:** both profiles chose LZ4 for nearly every block. `zstd -3 --long` made
  smaller files than Quick in the same time, and `zstd -9 --long` than Fast Extraction.
- **Decision:** Quick has zstd at level 3 with its long matcher, in blocks of 16 MiB as
  before. Fast Extraction has zstd at level 12 in blocks of 4 MiB as before. `--set
  codecs.lz4.enabled=true` brings LZ4 back in both, with the level it had.
- **Larger blocks for Quick** were measured and left out (run
  [`53254825828`](https://github.com/mkduncan/Packer/actions/runs/53254825828)): with 64 MiB
  `binaries` is 23,926,280 bytes instead of 29,972,060, and the other corpora differ by
  less than 0.5%; but fewer blocks are read at once, and `silesia` takes 0.32 seconds to
  extract instead of 0.23, and 496 MiB to make instead of 265.
- **Reading:** a shared dictionary (D-0035) stood in the way of several threads: blocks
  that read one were decoded one after another by the thread that writes, which LZ4 was
  fast enough to hide. They are now decoded ahead like others when the dictionary has at
  most 1 MiB.
- **Measured** against 0.9.0 with four threads, 15 rounds (run [`53274766156`](https://github.com/mkduncan/Packer/actions/runs/53274766156)): Quick makes
  logs, sources, tables, `binaries`, `enwik8`, `silesia`, and `public-text` 32 to 41% smaller,
  `mixed` 24%, and `docs-office`, which holds packed files, 7%. It takes 1.3 to 1.8 times as
  long to create, and at most 0.02 seconds longer to extract. Fast Extraction makes the same
  seven 20 to 32% smaller, `mixed` 16%, and `docs-office` 0.3%, in at most 1.03 times the
  time, and takes at most 0.04 seconds longer to extract; `enwik8` takes 0.10 instead of 0.14.
- **Compatibility:** nothing changes in the format.

<a id="d-0116"></a>
## D-0116 Blocks that grow while their content repeats (0.10.0)

- **Problem:** `binaries` holds versions of the same programs, and a block that ends at
  32 MiB cuts the second version from the first.
- **Decision:** when a block is full, one window of 32 bytes in 256, chosen by its
  content, is compared between its halves. When 16% or more of the second half was
  in the first, the block may become twice as large, up to 128 MiB. An eighth was too
  little: one block of `base64-text` with 15.6% grew and made the archive 0.25% larger (run
  [`53269360188`](https://github.com/mkduncan/Packer/actions/runs/53269360188)). A window that occurs
  in the second half several times counts once: the pictures of an animation repeat
  nearby, and a larger block made `gif-docs` 0.6% and `base64-text` 1.2% larger. It does so only where
  a codec looks for repeats, in profiles with blocks of 32 or 64 MiB and an analysis depth
  of 1 or more, and when the open blocks, the encoder, and the decoder stay within the
  limits of the profile.
- **Which codec:** a sample of 1 MiB does not show why the block was grown. In a prototype
  LZ4 won the sample of a block of 134 MB that held Office files and made them 11% larger.
  So a grown block is not offered to LZ4, and above 48 MiB zstd uses its long matcher.
  [D-0076](#d-0076) left that matcher out for blocks of 32 MiB, where it still is not used.
- **Measured** against 0.9.0 (runs [`53274766156`](https://github.com/mkduncan/Packer/actions/runs/53274766156), [`53254825828`](https://github.com/mkduncan/Packer/actions/runs/53254825828)): `binaries` takes 18,497,625
  instead of 26,617,371 bytes at Balanced and 13,433,750 instead of 14,801,259 at Maximum. At Balanced
  it is made in 1.8 seconds instead of 1.1 and read in 0.18 instead of 0.14, because one thread
  packs and reads the large block. No other corpus has a block that grows.
- **Idea:** rzip (A. Tridgell, 1999) and the long mode of zstd (2017).
- **Compatibility:** nothing changes in the format. A grown block is read back by one
  thread, and its memory is that of a block of Extreme at most.

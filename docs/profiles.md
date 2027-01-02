# Profiles

A profile is a JSON document that holds every setting of a compression job. Seven profiles are built in: Quick, Balanced, Maximum,
Extreme, Archive Preservation, Fast Extraction, and Custom. They are created
from the registry, so they name only methods this build contains. User
profiles live in `<config-dir>/profiles/*.json`. The CLI and the GUI share
them.

- CLI: `packer profiles list|show|validate|export|import|diff|rename|delete`
  (docs/cli.md); `create --profile <name|file>` with `--set key=value`
  overrides.
- GUI: the Profiles panel offers use, save working settings as, save,
  duplicate, rename, delete, import, export, compare, and validation. The
  Create, Algorithms, Transformations, Resources, and Strategy planner panels
  edit a working copy of the selected profile (D-0025, D-0031).

## Schema version 7

Unknown keys are reported as warnings and wrong types as errors. Every key
is optional and missing keys take the defaults below. Version 1-6 files
are migrated on load (version 3 added the `resources` decomposition limits,
version 4 the deduplication scope, similarity, and delta settings and the
`dictionaries` object, version 5 `optimization.transform_guard`, version 6
`verification.redundant_index`, version 7 `optimization.fidelity`).
Files with a newer version are refused (D-0015).

| Key | Type | Default | Meaning |
|---|---|---|---|
| `schema_version` | integer | 7 | required |
| `profile_name` | string | | required, unique (duplicate user profile names and names shadowing a built-in are reported as notices when loading user profiles) |
| `description` | string | "" | |
| `experimental` | bool | false | must be true for any experimental-tier method to be enabled |
| `preservation` | bool | false | only stable, publicly specified formats may be enabled |
| `optimization.objective` | string | `balanced` | `minimize_archive_size`, `balanced`, `maximize_speed`, `fast_extraction`, `minimize_memory`, `constrained_size_fastest`, `custom_weighted` (docs/optimizer.md) |
| `optimization.time_budget_seconds` | integer | 0 | soft budget; 0 = none |
| `optimization.hard_time_limit` | bool | false | cancel and write nothing when the budget ends (needs a budget) |
| `optimization.target_archive_ratio` | number or null | null | archive/input target in (0, 1] |
| `optimization.target_is_best_effort` | bool | true | false: fail before writing a larger archive |
| `optimization.analysis_depth` | 0-3 | 1 | 0 modeled only, 1 sample, 2 trial and explore, 3 exhaustive |
| `optimization.max_candidates` | 1-64 | 4 | codec configurations considered per block |
| `optimization.weights.size`, `.compression_speed`, `.decompression_speed`, `.memory` | 0-100 | 60, 20, 20, 0 | priorities for `custom_weighted` |
| `optimization.candidate_deadline_ms` | 0-3600000 | 0 | per-block trial budget; 0 = none |
| `optimization.min_savings_percent` | 0-99 | 0 | blocks saving less are stored raw |
| `optimization.max_concurrent_candidates` | 1-16 | 1 | candidate trials run in parallel per block |
| `optimization.transform_guard` | bool | true | a file goes through its stream transforms only when its parts are estimated smaller than the file as it is (D-0061) |
| `optimization.fidelity` | string | `bytes` | `bytes` (default in every built-in profile: every file restores byte-for-byte identically) or `content` (opt-in: PNG, single-member `.gz`, single-frame `.zst`, single-stream `.bz2`, single-stream `.xz`, single-volume ZIP/JAR/OOXML/EPUB/ODF archives, lossless `.webp`, and lossless `.jxl` that pinned stream rebuilders cannot reproduce may be re-encoded into an equivalent stream with identical decoded content when smaller, recorded in metadata record 14; D-0069, D-0085, D-0086, D-0087) |
| `resources.max_memory_mib` | 0 or at least 64 | 0 | total job memory; 0 = 2 GiB |
| `resources.max_threads` | 0-1024 | 0 | 0 = all logical processors (more than 256 is capped) |
| `resources.max_temp_storage_mib` | integer | 0 | limit for the archive's temporary file; 0 = unlimited |
| `resources.max_task_memory_mib` | 0 or at least 16 | 0 | memory per block task; must hold three solid blocks |
| `resources.max_decode_memory_mib` | 0 or at least 8 | 0 | decoder memory any block may require (when non-zero, must be at least `solid.block_mib`, or 1 MiB when solid is off) |
| `resources.max_dictionary_mib` | integer | 0 | cap on codec windows and dictionaries; 0 = codec settings |
| `resources.max_nesting_depth` | integer | 8 | 0-16; stream transforms applied to the parts of other stream transforms, at most this deep; 0 = no stream transforms, 1 = on whole items only (docs/optimizer.md) |
| `resources.max_expansion_ratio` | integer | 64 | 1-1024; the parts of an item's decomposition, at every level, total at most this many times the item's size |
| `resources.max_expanded_mib` | integer | 1024 | 16-2048; an item and all its decomposition parts total at most this; within the 2 GiB a reader holds by default |
| `resources.item_deadline_seconds` | integer | 60 | 0-86400; no new stream transform is attempted on an item after this long (0 = none; ignored with `--deterministic`) |
| `codecs.<key>` | bool or object | from the profile | `{"enabled": bool, "<param>": value}` with the registry's parameter keys (`packer codecs`); `lc`, `lp`, and `pb` of `lzma2` and `lzma`, `mode`, `npostfix`, and `ndirect` of `brotli`, and `content` of `kanzi` follow the content of a block unless they are set here (D-0117, docs/optimizer.md "Settings that fit the content"); Quick enables `zstd` at level 3 with its long matcher, Fast Extraction `zstd` at level 12; `codecs.lz4.enabled = true` brings `lz4` back in either (D-0115); Balanced and Custom set `codecs.zstd.window_log = 27` (D-0076); Maximum enables `lzma2` (`extreme = 1`, `encoder = 1`, 7-Zip's), `bsc`, and `ppmd` with `memory_mib = 64`; `zstd` and `brotli` are off there and have windows of 64 MiB when they are switched on, for example with `codecs.brotli.enabled = true` (D-0113); Extreme sets `codecs.lzma2.dict_log = 28`, `codecs.lzma.dict_log = 28`, `codecs.zstd.window_log = 28`, `codecs.brotli.lgwin = 28`, and `codecs.ppmd.memory_mib = 256` to span its 256 MiB solid blocks (D-0082, D-0086) |
| `transforms.<key>` | bool | from the profile | stream transforms (`packer transforms`), e.g. `transforms.deflate-rebuild`, `transforms.jpeg-brunsli`, `transforms.jpeg-jxl`, `transforms.container-split`, `transforms.bcj2-x86`, `transforms.png-unfilter`, `transforms.bzip2-rebuild`, `transforms.wav-flac`, `transforms.zstd-rebuild`, `transforms.lz4-rebuild`, `transforms.xz-rebuild`, `transforms.brotli-rebuild`, `transforms.snappy-rebuild`, `transforms.lzma-rebuild`, `transforms.image-filter`, `transforms.webp-rebuild`, `transforms.jxl-rebuild`, `transforms.gif-rebuild`, `transforms.base64-split`, `transforms.column-split`, `transforms.wav-takx`; on in Balanced, Maximum, Extreme, and Custom, except `bcj2-x86`, `jpeg-jxl`, and `wav-takx`, which Balanced and Custom leave off (`D-0056`, `D-0087`, `D-0110`), and `xz-rebuild`, which is on only in Extreme (`D-0111`); a preservation profile may enable only stable public formats, which excludes pinned rebuilders and `jpeg-brunsli` but allows `jpeg-jxl` (`L-016` resolved), `container-split`, `png-unfilter`, `image-filter`, `bcj2-x86`, `wav-flac`, `gif-rebuild`, and `base64-split`. A transform missing from a profile file is off |
| `deduplication.enabled` | bool | true | store repeated content once (docs/optimizer.md "Deduplication", D-0034) |
| `deduplication.chunking` | string | `fastcdc` | `fastcdc` (content-defined chunks), `fixed` (equal-size chunks), or `whole-file` (identical streams only, no chunk references); Quick and Fast Extraction use `whole-file` |
| `deduplication.average_chunk_kib` | 4-4096 | 8 | FastCDC average (chunks between a quarter and four times this); the size of fixed chunks |
| `deduplication.scope` | string | `archive` | where a repeat may be found: `archive`, `group` (the same content group or format-rule lane, so a stream never needs another group's blocks), or `file` (within one stream; identical files are not shared) |
| `deduplication.similarity_detection` | bool | false | delta-code untransformed streams of 64 KiB or more against a similar earlier stream when a quick test shows savings (docs/optimizer.md "Similarity detection and delta coding", D-0036); on in Maximum and Extreme; never within the `file` scope; needs analysis depth 1 or more and zstd or Brotli |
| `deduplication.similarity_threshold` | 1-100 | 50 | minimum estimated resemblance (share of shared content features), in percent, for a delta base |
| `deduplication.max_delta_depth` | 1-8 | 2 | longest chain of delta blocks extracting one stream may need to decode |
| `dictionaries.enabled` | bool | true | train a shared dictionary per lane and store it when its measured savings exceed its cost (docs/optimizer.md "Shared dictionaries", D-0035); needs analysis depth 1 or more |
| `dictionaries.size_kib` | 4-1024 | 112 | largest dictionary content |
| `dictionaries.training_effort` | 1-3 | 2 | 1 FastCover (acceleration 10), 2 FastCover (acceleration 1), 3 COVER for text (FastCover otherwise) |
| `solid.enabled` | bool | true | false: 1 MiB blocks |
| `solid.block_mib` | 1-4095 | 32 | maximum solid block size; blocks of 32 or 64 MiB may grow to 128 MiB while their content repeats (docs/optimizer.md "Blocks that grow", D-0116) |
| `solid.group_by_type` | bool | true | separate blocks for text, executables, object files and static libraries, compressed data, formats that may hold either, and other binary data |
| `verification.post_write_archive_verification` | bool | true | re-read and verify the archive after writing; verification before commit is unconditional |
| `verification.redundant_index` | bool | true | write a second copy of the index before the trailer, used when the first is damaged ([format-v1.md](format/format-v1.md) Section 12); false saves the index's size again (D-0063) |
| `format_rules` | array | [] | `{"pattern", "action", "priority"}` (D-0041). Patterns: a file-name glob (`*.log`), `path:<glob>` (path in the archive), `dir:<glob>` (a directory and everything below it), `type:<format, category, or group>`, `mime:<glob>`. Actions by aspect: `exclude`, `include` (inclusion; name, path, and directory patterns only); `auto`, `store`, `codec:<key>` (method); `no_transforms`, `depth:<n>` (nested processing, 0-99 levels); `solid:<name>` (solid group). `priority` -1000..1000 (default 0, written only when set): rules are evaluated by priority, then in list order, and the first matching rule of each aspect applies; the others are overridden (`packer rules` explains) |
| `format_rules_from` | string | absent | a profile (built-in or user) whose rules follow this profile's own, recursively; jobs and `packer rules` use the combined list, saved and exported profiles keep their own |

Validation (`packer profiles validate`) reports problems with each key's
path. It also rejects contradictions, for example a task memory larger than
the total memory, a hard limit without a budget, or `constrained_size_fastest`
without a target. It warns about extreme settings such as blocks above
1 GiB, exhaustive analysis with more than 8 candidates, savings thresholds of
50% or more, and candidate deadlines below 100 ms.

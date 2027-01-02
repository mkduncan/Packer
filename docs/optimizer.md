# Adaptive optimizer, content identification, and estimation

This document describes how Packer chooses the representation of each solid
block, how it identifies content ([docs/formats.md](formats.md)), and how `analyze`
and the GUI strategy planner estimate an archive before it is written. Decisions: D-0022 (optimizer), D-0023 (estimation).
Code: src/engine/optimizer.cpp, src/analysis/identify.cpp,
src/engine/analyze.cpp.

## Where the optimizer runs

Creation reads the inputs in scan order and routes each stream to a **lane**
(`route_for`, shared by `create` and `analyze`):

1. The stream's format policy (src/engine/policy.*, D-0041) is resolved
   from the profile's format rules: rules are evaluated by `priority`
   (higher first), then in list order, and for each aspect (inclusion,
   method, transforms, solid group) the first matching rule applies.
2. A `solid:<name>` rule puts the stream in the group `solid <name>`;
   otherwise, with `solid.group_by_type`, it joins its content group, so
   text, executables, object files and static libraries, already-compressed
   data, formats that hold compressed or plain data (such as TIFF and
   DICOM, from 64 KiB and when their bytes look plain), the pixels that
   `gif-rebuild` unpacks, and the cells that `column-split` puts together
   fill separate solid blocks; otherwise all streams
   share `all`. The lane `pixels` is not tried with Brotli or block filters,
   and above 16 MiB with one LZMA2 encoder only (D-0102); 7-Zip's encoder runs
   there without `extreme` (D-0113).
3. A rule forcing the method (`store`, `codec:<key>`) gives the stream a
   lane of its own within that group, named
   `rule <n> (<pattern> -> <action>)` with `n` counted from 1 as the rules
   are listed (prefixed with `solid <name>, ` inside a solid group). `auto`
   keeps automatic selection.

Within a lane, files keep the scan order (depth first) unless the lane holds
parallel trees, for example two releases of one project side by side, and is
larger than two solid blocks of the profile. Then files with the same path below their tree
are placed next to each other, so both versions fall into one solid block
(`src/engine/create.cpp`, D-0093). Two solid blocks are 64 MiB in Balanced and
128 MiB in Maximum; smaller lanes are not reordered. On two releases of Go
(244 MiB) at Maximum the ordered archive is 14.2% smaller than the unordered one
([report](reports/item2-file-order-maximum-51812391903-linux.txt)).

A pattern is a case-insensitive file-name glob (`*.log`); `path:<glob>`
(the path in the archive); `dir:<glob>` (a directory's name: the
directory and everything below it); `type:<name>`, where `<name>` is a
detected format (`jpeg`), a category label (`image`, `structured data`),
or a content group (`text`, `executable`, `object`, `compressed`,
`mixed`, `pixels`, `binary`); or
`mime:<glob>` (`mime:audio/*`). `no_transforms` and `depth:<n>` limit
nested processing below a matching stream (`store` implies none);
`exclude` and `include` decide inclusion while the inputs are scanned
(`packer rules` and the GUI rule tester explain the outcome for a path).

Each lane fills solid blocks of `solid.block_mib` (1 MiB when solid
compression is off). A lane's open block may also be sealed early when the
open-block memory budget (`max_memory_mib / 3`) is reached or when an earlier
open block holds bytes needed by a delta base. Every full block is optimized on
a worker thread.

### Blocks that grow (D-0116)

A block that is full may become twice as large, up to 128 MiB, when its second
half repeats its first (`repeats_far`, src/engine/create.cpp): of the windows of
32 bytes one in 256 is chosen by its content, and 16% or more of those in
the second half must occur in the first. One that occurs in the second half
several times counts once, because what repeats nearby, as in the pictures of an
animation, needs no larger block. Several versions of a program then share
a block instead of starting anew every 32 MiB. This needs blocks of 32 or 64 MiB,
an analysis depth of 1 or more, and a lane whose codec looks for repeats, and it
keeps to `resources.max_decode_memory_mib`, to the budget for open blocks, and to
the memory of the encoders. A grown block is not offered to `lz4`, which would not
see the repeats, and above 48 MiB `zstd` uses its long matcher.

## Stored cost

The optimizer compares candidates by the bytes they add to the archive:

`StoredCost = payload + block header (48 bytes) + the block descriptor in the index (two copies when verification.redundant_index is true, one copy when false)`

(`block_overhead`, src/engine/optimizer.cpp). Codec parameters are part of
the descriptor, so they are counted. A stream transform's derived-stream
descriptor (method, parameters, inputs, digest) belongs to no block and is not
part of this cost: transforms are decided before blocks are formed ("Stream
transforms" below, known-limitations.md L-014). Within a block the cost is exact: the
candidate that is committed is the one that was measured. Deduplication
("Deduplication" below) removes repeated content before blocks are formed;
its references are index records outside any block's cost.

## Deduplication (D-0034)

Repeated content is stored once (`src/engine/dedup.cpp`,
`src/engine/create.cpp`). Equality is decided only by BLAKE3-256 digests,
never by the rolling fingerprint that finds chunk boundaries.

- **Chunks:** with `deduplication.chunking` = `fastcdc`, each stream is cut
  where a gear-hash fingerprint of the last 64 bytes has its top bits zero:
  no cut in the first quarter-average bytes, a harder condition (two more
  bits) before the average and an easier one (two fewer) after it, and a
  forced cut at four times the average (normalized chunking, FastCDC). An
  insertion moves only the boundaries next to it, so shifted copies still
  match (`fast.Chunking.FastCdcResynchronizesAfterAnInsertionFixedDoesNot`).
  `fixed` cuts every `average_chunk_kib`. Content chunks are only hashed:
  new bytes are appended to the lane's open block as without deduplication
  (one archive chunk per stream per block), so data without repeats adds no
  index records. A run of consecutive content chunks whose digests the scope
  holds, found contiguously in one earlier archive chunk, becomes a single
  chunk descriptor over those bytes of the earlier block (the earlier chunk
  itself when the run covers all of it); descriptors may overlap
  (format-v1.md). Each repeat run costs one descriptor of about 40 bytes.
  A content chunk that crossed a block boundary is not indexed. Boundaries
  do not depend on how a stream is read
  (`fast.Chunking.BoundariesDoNotDependOnHowTheStreamIsFed`).
- **Codec reach:** a repeat of bytes in the same open block is stored again
  when every enabled codec matches that far back (the shortest history among
  them for a full block, after `resources.max_dictionary_mib`): the codec
  encodes it as a match for a few bytes, while a descriptor costs index
  records and breaks the block's context. Repeats in other blocks or lanes,
  which no codec sees, are always referenced (except a stream's own earlier
  blocks in a document's bulk lane, D-0094), and so are repeats that may
  never reach a codec: in a `store` lane, in the `compressed` lane, or of
  bytes with an order-0 entropy of at least 7.9 bits per byte (blocks like
  that are stored when a fast probe saves under 1%, stage 2). A profile
  with a small-window codec (LZ4, DEFLATE, Snappy) references every repeat;
  Maximum and Extreme, whose codecs all reach as far as their blocks of 64 MiB
  and 256 MiB, leave repeats across the entire block to their codecs
  (`fast.Dedup.InBlockRepeatsTheCodecReachesAreLeftToIt`; D-0034, D-0086).
- **Streams:** a stream identical (size and digest) to an earlier one is
  not stored again: entries, alternate streams, and decomposition parts
  then reference the same stream. A file as large as an earlier stream is
  hashed before anything is stored, so a duplicate adds no bytes to the
  blocks. A duplicate is not
  decomposed again: an identical document shares its derived stream, and
  an image embedded in several documents is transformed once
  (`fast.Dedup.DuplicateDocumentsAndEmbeddedResourcesAreStoredOnce`).
- **Scope:** `archive` matches anywhere; `group` only within the same lane
  (content group or format-rule lane), so extracting a stream needs only
  that group's blocks; `file` only within one stream, and identical files
  are stored separately.
- **Memory:** the chunk digest index may use a sixteenth of
  `resources.max_memory_mib` (about 128 bytes per chunk, 1 M chunks with
  the 2 GiB default, about 8 GiB of distinct data at the default 8 KiB
  average, which D-0034 chose by measurement); beyond it new chunks are
  stored without being indexed and the report says so (L-019).
- **Reports:** `create` prints repeated chunks and shared streams with
  their bytes; `inspect` counts references beyond the first to each chunk
  and stream (`deduplication` in `--json`); the GUI shows both. `analyze`
  models identical streams (exact up to 128 KiB, same size, head, and tail
  beyond) and removes repeated chunks from each sample block as create
  stores them, against that block and the earlier samples in the scope
  (`dedup_block`; the extra chunk descriptors go into the index model);
  repeats of content outside the samples are not estimated
  (known-limitations.md L-012).

Deduplication changes which bytes reach the blocks, not how blocks are
compressed; the measurement in D-0034 is of the combined result.

## Shared dictionaries (D-0035)

A lane's blocks are compressed independently, so each one starts with an
empty codec history. A shared dictionary gives the codecs that read raw
dictionary content (`zstd`, `lz4`, and `brotli`, `raw_dictionary` in the method
registry; methods.md) the lane's common strings at the start of every block
(src/engine/dictionary.cpp, the `Builder` in src/engine/create.cpp):

- **Eligible lanes:** `dictionaries.enabled`, analysis depth 1 or more
  (dictionary candidates are only chosen by measurement), a candidate codec
  that reads raw dictionaries (the lane's `codec:<key>` rule codec, else the
  enabled codecs), and not the `store` or `compressed` lanes.
- **Training:** when a lane's first block is sealed (not the final flush,
  when no later block can follow), up to `min(32 x size, 8 MiB)` bytes of
  it, cut at stream boundaries and every 128 KiB (every k-th piece when the
  block is larger), go to zstd's trainer on a worker thread while the next
  block fills: `training_effort` 1 FastCover at acceleration 10, 2
  FastCover at acceleration 1, 3 COVER for the `text` lane (FastCover
  elsewhere: COVER took 86 s on 3 MiB of binary data). Parameters k=200,
  d=8; single-threaded, so the result does not depend on scheduling. The
  dictionary's content (ZDICT's header and entropy tables removed) is at
  most `dictionaries.size_kib`.
- **Benefit test:** before each later block of the lane is given its id,
  its first MiB and its first 2 MiB are compressed by the lane's
  dictionary-capable candidates with and without the dictionary, and compared
  against the lane's strongest non-dictionary rival codec (so a dictionary is
  not stored when a rival codec without a dictionary already wins the block);
  the savings of the second MiB are extrapolated over the rest of the block
  (text gains mostly at a block's start, machine code throughout: on the
  binaries corpus a dictionary read by four 4 MiB blocks saved 799 KB while
  their first MiBs predicted 88 KB). The savings add up until they
  reach the dictionary's cost: its smallest compressed size plus its block
  header and the block, chunk, and stream descriptors in both index copies.
  Then the dictionary is stored as a stream in a block of its own, sealed
  just before that lane block, and the block and every later one of the
  lane may read it. After eight blocks whose savings do not add up to the
  cost the dictionary is dropped. Waiting for accumulated savings bounds the
  loss to the dictionary's cost when the lane ends soon after (the
  ski-rental rule).
- **Selection:** in a lane with a stored dictionary each kept candidate that
  reads raw dictionaries is also tried with it (codec only: filters never
  read dependencies). The candidate's cost includes the dependency in the
  block descriptor; the measured result decides, so a block whose best
  representation does not read the dictionary does not depend on it. The
  block records the dictionary's stream as its one dependency
  (format-v1.md Section 5); the decision says `+ dictionary (stream N)`.
- **Reads:** extracting a file from such a block decodes the dictionary's
  block too (one extra block, the size of the dictionary), and the reader
  counts the dictionary's bytes into the block's decode memory.
- **Reports:** `create` prints dictionaries trained and stored, their bytes,
  and the blocks that read one, and lists per lane why its dictionary was
  or was not stored, with the estimated savings, the cost, and the training
  time (`dictionaries` in `--json`; the GUI's result panel); `inspect`
  counts dependency streams and the blocks reading them (`dependencies`).
  `analyze` models per-lane dictionary training and rival-codec checks across
  multi-block lanes (`D-0086`, L-020).

Packer's blocks are at least 1 MiB (solid off) and the lanes' own content
dominates their history, so a dictionary pays for itself only when many
blocks share a vocabulary their own content rarely repeats: on log-like text
it saved 7-25% where the lane has many blocks (Fast Extraction, solid off),
on binaries 3.8% under Fast Extraction, and on the source and snapshot
corpora it was never stored (D-0035 measurement).

## Similarity detection and delta coding (D-0036)

`deduplication.similarity_detection` (on in Maximum and Extreme) codes a
stream against a similar earlier stream, so near-copies whose every chunk
differs (rebuilt executables, edited documents) are stored as the
differences. Within the file scope there is none.

- **Sketch:** every untransformed file stream (streams with no stream
  transform candidate; decomposition parts are not sketched) of 64 KiB up to a
  quarter of the delta-base budget whose lane can use it (analysis depth >= 1,
  a lane given to a codec, zstd or Brotli among its candidates) is read whole
  and sketched: a gear
  fingerprint marks anchors about every 256 bytes, the 32 bytes ending at
  each anchor are hashed with XXH3-64, and the 64 smallest distinct hashes
  are kept (bottom-k MinHash). Resemblance is the share of the 64 smallest
  hashes of both sketches' union that both hold (an estimate of the Jaccard
  similarity of the feature sets); an edit changes only the features near
  it and an insertion shifts none.
- **Base:** an inverted index from hash to stream finds the 16 kept streams
  sharing the most hashes; the one with the highest resemblance at or above
  `similarity_threshold`, whose chain of delta blocks is shorter than
  `max_delta_depth`, is the base (the most recent stream on ties; the same lane
  in the group scope). Kept streams and their content use at most an eighth of
  the memory budget, dropped oldest first.
- **Left to the codec:** when the whole base is in the open block the new
  stream would join, the stream fits in it, and the distance is within the
  longest history among the profile's codecs, the solid block's codec will
  find the base itself, so the stream is stored as usual.
- **Quick test:** zstd (level clamped to 1–6; or Brotli clamped to 1–5 when
  zstd is not enabled) compresses the bytes chunk deduplication would store
  for the stream (its chunks the scope does not hold) alone, and the whole
  stream after the base with long-distance matching and a window spanning both.
  The delta is made only when the second plus a block's header and descriptor
  is smaller — and, when making the delta would force an open block holding
  the base to seal early, saves at least 1/32 of the unsaved stream size.
- **Delta block:** the stream gets a block of its own (lane `delta
  (<lane>)`), which `zstd` packs in Maximum, where it is off for all other blocks (D-0113). Open blocks holding part of the base are sealed first, since a
  block reads only earlier blocks. The optimizer measures the lane's
  candidates as usual and every admitted candidate that reads a raw
  dictionary (zstd, lz4, brotli) also with the base, with zstd's window widened
  to span base and block and long-distance matching on (as zstd's
  `--patch-from`), within `resources.max_dictionary_mib`; a variant whose
  decoder memory plus the base exceeds `resources.max_decode_memory_mib`
  is skipped. The smallest measured result is kept, so a block that does
  better without the base does not depend on it. The decision says `+ delta
  base (stream N)`; the block lists the base stream as its one dependency
  (format-v1.md Section 5), and the validator bounds chains at depth 16.
- **Reads:** extracting a delta-coded file decodes its base first (and the
  base's own base, up to `max_delta_depth`), and the base's bytes count
  into the block's decode memory.
- **Reports:** `create` prints the similar streams, those delta-coded, their
  bytes, and the delta blocks that read their base, with notes on streams
  left to the codec or failing the quick test, early-sealed blocks, and
  dropped bases (`deltas` in `--json`; the GUI result panel). `inspect`
  counts the streams blocks depend on (`Dependencies:`, dictionaries and
  delta bases together). `analyze` does not model deltas (L-021).

## Deduplication, dictionaries, and delta coding together (Phase 8)

The three act on one input in order: whole-stream sharing and chunk
references remove repeated bytes, delta coding codes a similar stream's
remaining bytes against its base, and a lane's shared dictionary helps its
later blocks; solid blocks group what is left per content lane (D-0022).
Measured with `create --deterministic` in three variants per profile: all
three off (`--set deduplication.enabled=false --set
dictionaries.enabled=false --set deduplication.similarity_detection=false`),
the profile's own settings (Balanced: deduplication and dictionaries;
Maximum: all three), and all three on. Every archive was verified and
extracted, and every file compared with its source by SHA-256 (30 of 30
bit-exact). Corpora as in D-0034 to D-0036; sizes in bytes, change against
all off:

| Corpus (input bytes) | Profile | All off | Profile settings | All on |
|---|---|---|---|---|
| versions (44,197,376) | Balanced | 15,657,712 | 11,320,569 (-27.70%) | 10,600,958 (-32.30%) |
| versions | Maximum | 4,788,304 | 4,804,184 (+0.33%) | 4,804,184 (+0.33%) |
| binaries (47,016,960) | Balanced | 11,543,033 | 8,673,708 (-24.86%) | 9,071,017 (-21.42%) |
| binaries | Maximum | 4,604,859 | 4,600,431 (-0.10%) | 4,600,431 (-0.10%) |
| snapshots (2,683,878) | Balanced | 410,025 | 408,907 (-0.27%) | 408,909 (-0.27%) |
| snapshots | Maximum | 363,806 | 361,572 (-0.61%) | 361,572 (-0.61%) |
| logs (50,335,440) | Balanced | 4,882,726 | 4,882,726 (0) | 4,882,726 (0) |
| logs | Maximum | 3,313,549 | 3,313,549 (0) | 3,313,549 (0) |
| sources (118,425,306) | Balanced | 29,840,706 | 29,379,619 (-1.55%) | 29,369,164 (-1.58%) |
| sources | Maximum | 25,921,331 | 25,739,648 (-0.70%) | 25,739,648 (-0.70%) |

Where the baseline wins:

- **binaries, Balanced, all on (+4.6% against the profile's settings):**
  delta coding splits streams out of the 32 MiB solid blocks that zstd and
  LZMA2 would have matched across (L-021); the reason similarity detection
  is off in Balanced.
- **versions, Maximum (+0.33% against all off, pre-D-0086 measurement):**
  in the 0.1.0 Maximum profile measured here, Brotli used its default 4 MiB
  window (`lgwin = 22`), so the codec-reach rule left only repeats within 4 MiB
  to the codecs and turned farther repeats inside one 64 MiB block into chunk
  references (L-022). Since D-0086, Maximum sets `codecs.brotli.lgwin = 26`
  (64 MiB) so Brotli's window matches its 64 MiB solid block; the table above
  retains the original Phase 8 measurements pending a full re-run.

The logs corpus has no repeated chunks or similar streams; the archives
are identical. Times were measured while a fuzz campaign used the same
machine and are not compared here.

## Evaluation stages

| # | Stage | Implementation |
|---|---|---|
| 1 | Lightweight inspection | Each stream is classified from at most 64 KiB of its head (below); the block records its most common formats. |
| 2 | Compressibility estimation | Order-0 entropy of the block sample. For the `compressed` lane, or entropy of at least 7.9 bits/byte, a fast LZ4 probe on 64 KiB decides: if it saves less than 1%, the block is stored. |
| 3 | Candidate filtering | Enabled codecs (`zstd` also for a delta block in a profile without a codec that reads one, D-0113), ordered by the lane's preference (`analysis::codec_preference`). `admit` applies hard limits with three parameter rewrites where supported: lowering dictionary/window size to fit `max_dictionary_mib`, lowering memory/window parameters to fit `max_decode_memory_mib`, and enforcing codec-specific parameter rules; codecs that still exceed decoder memory, `max_input`, or `check_params` are excluded. The best `max_candidates` by modeled cost are kept. |
| 4 | Representative sampling | Skipped when `analysis_depth == 0` or when there is only one candidate and no filter candidates. Otherwise the block (or 4 evenly spaced 256 KiB slices when larger than 1 MiB) is compressed by each candidate (`max_concurrent_candidates` at a time), skipping candidates whose modeled time alone cannot beat the best measured score (`D-0046`). When the sample is the whole block, the result is kept and reused in stage 7. |
| 5 | Parameter exploration | Depth 2 or more: the level of the best sampled candidate is varied (halfway toward its maximum for size-leaning objectives and the maximum itself at depth 3, or halfway toward its minimum otherwise), and any codec-defined `alternatives` (such as alternative encoders or strategies) are sampled as well. |
| 6 | Reversible transformation evaluation | Block filters before the best sampled codec (below). A filter+codec chain is kept only when its sample is at least 1% smaller than the codec's alone; it then competes in stage 7 by measured cost. |
| 7 | Full compression | The `max_full` best candidates by rank: 1 at depth 0-1, 2 at depth 2, 3 at depth 3. The count is reduced so that the raw block, every full result, and a decode check fit in `max_task_memory_mib`. Unmeasured contenders run concurrently within the block's granted threads and memory budget, and their results are merged in contender order so `--deterministic` output stays independent of thread count (D-0083). |
| 8 | Archive-cost calculation | The exact stored cost of each fully compressed candidate. |
| 9 | Round-trip verification | The best measured candidate is decoded and compared before it is accepted. If verification fails, the next one is tried. |
| 10 | Selection and commitment | The block is committed with a decision record. It is stored raw when the best candidate's stored cost is not below the cost of storing the block raw (block bytes plus the store header and descriptors), or when it saves less than `min_savings_percent`. |

Every block gets a decision record (`BlockDecision`) with:
- its lane and content;
- the entropy;
- each candidate with its stage, sample sizes, estimated or measured stored
  cost, and the reason it was filtered, not sampled, or failed;
- the chosen method and the reason for the choice.

`packer create --explain` prints these records. `packer analyze --explain`
prints them for the sample blocks. The GUI planner shows them under
"Candidate strategies per sample".

## Settings that fit the content (D-0117)

LZMA, Brotli, and Kanzi have settings for kinds of content. `settle_by_content`
(src/engine/content_settings.cpp) sets them for a candidate before it is sampled, by what
identification says of the streams in the block. More than three quarters of the block
have to be of one kind (the first five rows together make text), and the setting is
for what the codec is given: behind a block
filter that is its output, so `bcj-x86 + lzma2` gets the setting for x86 code, and
behind `byte-shuffle` and `bit-shuffle` nothing is set.

| Content | `lzma`, `lzma2` (`lc`/`lp`/`pb`) | `brotli` at quality 4-9 | `brotli` at 10 and 11 | `kanzi` (`content`) at levels |
|---|---|---|---|---|
| General, and what no row names | 3/0/2 | generic, NPOSTFIX 0, NDIRECT 0 | the same | `general` |
| Text | 4/0/0 | - | - | `text` at 1, 2, 7 |
| Source code | 4/0/0 | - | - | `text` at 1, 2; `binary` at 5-7 |
| HTML | 3/0/0 | - | - | `text` at 1, 2; `binary` at 5-7 |
| XML, SVG | 3/0/0 | - | - | `text` at 1, 2, 5, 7 |
| Tables in text (CSV, TSV, JSON) | 4/0/1 | - | - | `text` at 1, 2 |
| UTF-16 text | - | NPOSTFIX 1 | - | `text` at 1, 2, 5 |
| DNA (FASTA) | - | - | - | `DNA` at 1, 5-7; `binary` at 4 |
| Fonts (TrueType, OpenType, and the tables inside WOFF) | 3/0/1 | mode `font` | - | `binary` at 3-7 |
| x86 code | 4/0/2 | - | mode `font` at 10 | `programs` at 1-3, 5-7; behind a filter `binary` at 4-7 |
| ARM64 code | 2/2/2 | NPOSTFIX 3 | mode `font` | `programs` at 1-3, 5-7; behind a filter `binary` at 5-7 |
| ARM code | 2/2/2 | NPOSTFIX 2 | mode `font` | `binary` at 4, 5, 7; behind a filter at 6, 7 |
| PowerPC code | 2/2/2 | NPOSTFIX 2 | mode `font` | `binary` at 4, 5, 7; behind a filter at 4-7 |
| SPARC code | 2/2/2 | NPOSTFIX 2 | mode `font` | `binary` at 4, 7; behind a filter at 4-7 |
| ARM Thumb code | 3/1/1 | NPOSTFIX 2 | mode `font` at 11 | `binary` at 7 |
| RISC-V code | 3/1/1 | NPOSTFIX 3 | mode `font` at 10 | `binary` at 4, 7 |
| IA-64 code | 0/4/4 | NPOSTFIX 3 | mode `font` | `binary` at 4-7 |
| Integers of 2 bytes | 1/1/1 | NPOSTFIX 1 | - | `samples` at 1, 2; `binary` at 7 |
| Integers of 4 bytes | 1/2/1; behind a filter 2/1/2 | NPOSTFIX 3, NDIRECT 120 | mode `font` | `samples` at 1; `binary` at 3-7 |
| Integers of 8 bytes | 1/2/1; behind a filter 2/1/2 | NPOSTFIX 3, NDIRECT 120 | - | `samples` at 1; `binary` at 3-6 |
| Floating-point numbers of 4 bytes | 0/4/3 | NPOSTFIX 3, NDIRECT 120 | mode `font` | `samples` at 1, 2, 5-7 |
| Floating-point numbers of 8 bytes | 0/4/3 | NPOSTFIX 3, NDIRECT 120 | mode `font` at 11 | `binary` at 3-6 |
| Sound of 16 bits | 0/1/1 | - | - | `samples` at 1, 2, 5-7 |
| Sound of 24 bits | - | - | - | `samples` at 2, 5 |
| Pixels of 3 bytes | 4/0/0 | - | - | `samples` at 1, 2, 5-7 |
| Pixels of 4 bytes | 4/0/2 | NPOSTFIX 3, NDIRECT 120 | mode `font` | `samples` at 1-4; `binary` at 5-7 |

"-" is the general setting: no other made such content at least 0.1% smaller in the
measurements ([benchmarks.md](benchmarks.md#kinds)), or not reliably. Brotli's qualities
10 and 11 search NPOSTFIX and NDIRECT themselves, and its mode `text` is never chosen
because it changes nothing in this version of the library.

- At an analysis depth of 0 or 1 (Quick, Fast Extraction, Balanced, and Custom) one
  setting is tried for each block and method, which takes no time of its own.
- From depth 2 on (Maximum, Extreme) the candidates that stage 7 would pack completely
  have their sample packed with the general setting too, and the smaller one is used. The
  note of the candidate has both sizes. The transform guard's measurements leave this out.
- A value that the profile gives (`--set codecs.lzma2.pb=0`) is used as it is. Values
  that the content decides and that do not go with it (`lc` + `lp` above 4) leave the
  general setting.
- The decision record names the setting and why: `text: lc 4, pb 0`. `packer create
  --explain`, `packer analyze`, `packer inspect`, and the desktop program show it.

## Splitting blocks won by a slow decoder

`bsc`, `ppmd`, `zpaq` from level 3 and `kanzi` from level 7 decode a block on
one thread, so a 64 MiB block won by one of them limits extraction speed. When
such a codec wins a block larger than 12 MiB, the optimizer compresses the
block a second time in independent slices of at most 12 MiB, and keeps the
slices if together they cost at most 0.35% more than the whole block (D-0093).
That second pass is skipped when one identified format fills at least 95% of
the block, which in every measured case made slices lose by more than the
limit, and it stops as soon as the slices compressed so far cost more than the
limit allows. Neither rule depends on the number of threads. `--explain` says
which of them applied.

Text corpora of one format (`enwik8`, `logs`) keep whole blocks and create at
the speed of 0.2.5. Mixed corpora such as `silesia` pay for the second pass
when they are created and gain it back at every extraction.

## Block filters (stage 6)

The enabled filters are the profile's (`codecs` entries of kind filter; the
built-in profiles with transformations on (Balanced, Maximum, Extreme,
Custom) enable every filter; Quick, Archive Preservation, and Fast
Extraction enable none. A preservation profile may enable only the public
filters: delta and the branch converters). `--codec` disables all filters. Candidates are chosen from the
block sample before stage 4, at most three:

1. **Branch converters** that identification recommends for machine code
   making up at least a quarter of the block (x86/x86-64 PE and ELF:
   `bcj-x86`; AArch64: `bcj-arm64`; 32-bit ARM: `bcj-armthumb` and
   `bcj-arm`, in the other order when the entry point is in ARM code; RISC-V: `bcj-riscv`; PowerPC: `bcj-ppc`; SPARC: `bcj-sparc`;
   IA-64: `bcj-ia64`). At most two.
2. **Numeric filters** (skipped when `analysis_depth == 0` or the block sample
   is smaller than 4096 bytes) for lanes that are neither `text` nor
   `compressed`, or when identification recommends `delta` (PCM WAVE,
   uncompressed BMP, NumPy arrays). On up to 256 KiB of the sample, each
   enabled filter among `delta` (distance 1, 2, 3, 4, 8), `delta-of-delta`
   (width 1, 2, 4, 8), `xor-delta` (stride 1, 2, 4, 8), `int-delta`
   (width 2, 4, 8), `byte-shuffle` (element 2, 4, 8), `bit-shuffle`
   (element 2, 4, 8), and `endian-swap` (width 2, 4, 8) is applied and scored
   by the order-0 entropy of its output (for byte shuffle and bit shuffle, the
   mean entropy of its output planes, since a permutation keeps the overall
   byte histogram; for endian-swap, the delta entropy of consecutive
   elements). Each filter's best width is a candidate when it lowers entropy
   by at least 0.3 bits/byte; the two largest gains are kept.
3. **RLE** when at least half the sample's bytes repeat their predecessor,
   tried only before bzip2, bsc, or ppmd (LZ matches already code runs).

No block filters are tried at `analysis_depth == 0`. Each candidate is sampled with the best sampled codec and its parameters
(with one codec candidate, a filter candidate is reason enough to sample).
Filter time is modeled at 1500 MB/s in both directions (400 MB/s for bit
shuffle). A rejected chain is recorded as `filtered` with both sample
sizes. Format rules that force a codec (`codec:<key>`) skip stage 6.

## Stream transforms

Stream transforms run before blocks are formed, on each file stream and on
the parts they produce (`stream_transform_candidates` in optimizer.cpp and
`Decomposer` in decompose.cpp, shared by `create` and `analyze`). A stream is
offered transforms when:

- The stream is between 64 bytes and 256 MiB (it is held whole in memory).
- Identification recommends a transformation that this build registers and
  the profile enables (`transforms.<key>`). `deflate-recompress` maps to
  `deflate-rebuild`; it is recommended for gzip, ZIP (and ZIP-based
  documents), PNG, PDF, zlib data, HDF5, MAT, XAR, CramFS, WOFF, and embedded
  gzip streams. `jpeg-recompress` maps to `jpeg-brunsli`; it is recommended
  for JPEG. `container-decompose` maps to `container-split`; it is recommended
  for ZIP (before `deflate-recompress`/`zstd-recompress`/`bzip2-recompress`/`xz-recompress`),
  TAR, static libraries (`ar`), and Debian `.deb` packages. `bcj2-x86` is
  recommended for x86 and x86-64 PE and ELF files (D-0056), together with the
  `bcj-x86` block filter. `bzip2-recompress` maps to `bzip2-rebuild` (D-0058).
  `zstd-recompress` maps to `zstd-rebuild`, `lz4-recompress` to `lz4-rebuild`,
  and `xz-recompress` to `xz-rebuild` (D-0085), recommended for `.zst`, `.lz4`,
  and `.xz` streams, ZIP methods 93/95, Parquet, Arrow, SquashFS, RPM, U-Boot
  and Android boot images, and non-text binary/archive/firmware/scientific
  containers whose first 64 KiB contain valid embedded Zstandard, LZ4, XZ,
  bzip2, or gzip frame headers. `wav-takx` and `wav-flac` are
  recommended for PCM WAVE and AIFF files, in this order, before the `delta`
  filter (D-0060, D-0110).
- Or a parent transform hints the transform for this part: deflate-rebuild
  hints `png-unfilter` for the PNG image data it inflated and passes the
  image header with it (D-0058). A hinted sub-stream of a part is separated
  by container-split when its transform applies to it, even when
  identification recommends nothing for it, and that output is used for the
  separated part; when the transform does not apply, a record says so and
  the sub-stream is separated only if identification recommends a transform.
- No format rule matching the stream says `store` or `no_transforms`.
- `resources.max_nesting_depth` is not 0.

The forward transform may produce parts totalling up to the decomposition
budget (`decomposition_budget`): `resources.max_expansion_ratio` x the
stream's size (default 64), and at most `resources.max_expanded_mib` minus
the stream's size (default 1024 MiB). If it applies, the inverse is run on its
output and compared with the original before anything is stored; a mismatch
or error keeps the original stream. The parts become ordinary stored streams
routed into lanes by their own content (the original name still selects
format rules), so the block optimizer chooses codecs and filters for the
inflated data like any other data. The file's stream is a derived stream
listing the parts (docs/format/methods.md "Stream transforms").

### Files searched side by side (D-0114)

With more than one thread and no memory limit for the encoders, each thread
searches one of the next files for what can be unpacked (`SearchAhead`,
src/engine/search_ahead.cpp). The outputs of transforms and the guard's
measurements are kept under a digest of everything that they were made from, and
the thread that walks through the files in order takes them from there instead of
computing them again. A file that is a large part of what is left is searched with
several threads, so that it does not end last. The threads decide nothing, and the
archive is the same with any number of them. What is found and not yet used, and
what the threads take, stays within 96 MiB beside the file that comes next, which
takes what it needs. A thread waits before it takes more, and at least eight times
its size is counted for a file in work and 48 times for a JPEG image, for which
Brunsli needs that much, so large photos are packed nearly one after another. A file
of more than 12 MiB is left to the walk, which has all threads for it.

An extraction rebuilds the next files ahead of their turn in the same way, in a
window of 32 MiB that moves along the archive (`DerivedPrefetcher`,
src/archive/reader.cpp). The blocks under them take at most 128 MiB.

### Keeping the original (D-0061)

A transform that inflates data (deflate-rebuild, bzip2-rebuild) can make an
item larger than it was when the profile's codecs store the inflated data
in more bytes than the original compressor did. With
`optimization.transform_guard` (on by default), each file's decomposition
is recorded first, and when a transform applied and the stored parts it
reaches total more than the file and a 64th, the file is measured:

- The parts are grouped by the solid lane each would go to. Each group, and
  the file as it is in its own lane, is estimated with the profile's chunk
  deduplication (repeated chunks of the group cost a chunk descriptor) and
  then its block selection (`optimize_block`, the same candidates and
  objective as the blocks) on a sample: all of it up to 1 MiB, else four
  windows of 256 KiB spread over it, scaled to its size; of a ZIP file whose parts
  are larger than 4 MiB, 8 MiB are looked at (D-0112). With more than
  1 MiB of pixels among the parts it is scaled by what zstd's fastest level
  makes of the sample and of the whole. When every group has to be measured,
  the groups are measured side by side (D-0102).
- Index entries count: a stored stream's descriptor and chunk descriptor,
  and a derived stream's descriptor with its digest, parameters, and
  inputs, in both index copies.
- The parts are kept when they are estimated smaller than the file as it
  is (without measuring them when their raw size already is). Otherwise
  the file is stored as it is, and its transform records say "not kept"
  with both estimates (`create --json`, `--explain`).

Parts that do not inflate the file (bcj2-x86, container-split, jpeg-brunsli,
wav-flac, wav-takx) are kept without a measurement (but not base64-split, whose parts are smaller only because Base64 is wasteful, and column-split, whose parts are as large as the file): a block its codecs do not shrink
is stored raw, so they take little more than the file at worst, and their
gains across files in a solid block (the main streams of programs linked
from the same libraries match each other after BCJ2, the x86-filtered files
do not) are beyond a per-file estimate. The decision is made per file,
before blocks are formed, so similar files whose inflated parts would match
each other are each judged alone (L-014). The recording is replayed in the
order the decomposer made it, so an archive is unchanged when every
transform is kept.

### Documents that inflate a lot (D-0094)

Scanned pages and masks in PDF and old Office files can inflate to dozens or
hundreds of times their size. Inflating such a stream saves at most its
compressed size, while every inflated byte costs time and memory in both
directions. Two rules bound that cost; they apply to these files only:

- **A stream that inflates too much stays compressed.** The limit is 100 times
  in profiles with `optimization.analysis_depth` 0 or 1 (Balanced) and 48 times
  above (Maximum, Extreme). The transform record says how many streams were
  left ("N streams inflating 48 times or more kept as is"). With other files
  every stream is inflated, whatever its ratio.
- **The inflated data gets blocks of its own.** When a part of the document is
  larger than 16 MiB and more than four times the document, it goes to a lane
  of its own (`<lane> (bulk)` in `analyze`) whose blocks hold at most 16 MiB. A
  repeat of an earlier block of the same stream is stored again instead of
  referenced, so the stream never returns to a block it has left.

Three more rules keep the memory of both directions low:

- **Decoders stay small.** In such a block a method may use a dictionary of at
  most the block limit (16 MiB) and need at most four times that much to be
  decoded, which excludes `bsc`. A profile with a single codec, or a format rule
  that names one, is not limited.
- **Extraction holds two blocks at most.** This applies to every file rebuilt
  from more than 16 MiB and more than four times its own size. Its blocks are not
  decoded ahead, unless their codec is slow (`bsc`, `ppmd`, `zpaq`, `kanzi`,
  `bzip2`), and each is released after its last use. All threads compress the
  streams again; the next block is decoded when only the last one is still in
  use (`D-0095`). With one thread, only one block is held. These files are
  extracted after all others, so nothing decoded ahead for another file is in
  memory beside them.
- **Pictures inside files share 24 MiB.** A picture takes ten times its size and
  more while it is rebuilt. Those inside a document, a newer Office file or a ZIP
  archive are rebuilt on all threads, as many at a time as fit into 24 MiB with
  their coefficients; a larger one is rebuilt alone, and so is one repacked with
  `jpeg-jxl`, which does not tell its size (`D-0095`). Files that
  are pictures share 160 MiB (`D-0114`).

The guard above measures documents a second time on up to 8 MiB when the first
sample speaks against splitting them narrowly. This second measurement leaves
out methods modeled below 2 MB/s (Brotli 11, Zopfli, `zpaq`, and `kanzi` from
level 8).

### Recursive decomposition (D-0033)

Each part a transform produces is decomposed the same way, one level deeper
(`Decomposer` in create.cpp). A stream is offered its candidate transforms in
order; the first whose inverse reproduces it is applied, and the others are
not tried. Three rules steer the descent:

- **Sub-streams.** When a part holds several independent streams (the data
  `deflate-rebuild` inflated from each DEFLATE stream of one file), the
  sub-streams that identification recommends a transformation for are
  separated with `container-split` and decomposed individually. This is how
  a JPEG inside a deflated ZIP entry (an image in a DOCX) reaches
  `jpeg-brunsli`.
- **Remainders.** A transform's first part (the `deflate-rebuild` residual,
  the `container-split` skeleton) is offered only a transform its parent
  names: the skeleton of a ZIP with deflated entries is offered
  `deflate-rebuild`, so the entries left in it are still inflated. Other
  remainders are stored, because they would only be offered the transform
  that produced them again.
- **Worthwhile splits.** `container-split` separates only pieces that have a
  transformation to try, and is not applied when the depth limit leaves no
  level to transform them.

Limits (profile `resources`, D-0032): a part at depth
`max_nesting_depth` is stored as it is; the parts of every level count
against the item's decomposition budget, and a transform whose parts exceed
what remains, or any transform once the budget is used up, is not applied;
after `item_deadline_seconds` no new attempt starts on the item (ignored
with `--deterministic`, so deterministic archives do not depend on timing).
A limit never fails the job: the part is stored, and the attempt is recorded
with the reason.

Every attempt is recorded (`TransformRecord`: item, part, depth, method,
applied, note). `part` is the path of part indices from the item (empty for
the item itself, `2/1` for the first part of its second part), and `depth`
is 1 for a transform applied to the item.
`packer create` prints `transforms: <method> applied to N of M streams`,
`--explain` prints one line per attempt, and `--json` lists them under
`transforms`; `packer inspect --tree` shows the resulting stream tree of each
file. `packer analyze` decomposes candidate streams exactly as create would,
once per distinct decomposition setting among the compared profiles
(`decomposition_key`), within its sample budget, and estimates the stored
parts in their place; its basis states how many streams were estimated this
way. The modeled index uses the parts' real digests, so repeated content
(the same image in several documents) is modeled as create writes it.

Profiles: the built-in profiles with transformations on (Balanced, Maximum,
Extreme, Custom) enable the 21 stream transforms listed in
[docs/profiles.md](profiles.md) (`deflate-rebuild`, `jpeg-brunsli`,
`container-split`, `png-unfilter`, `bzip2-rebuild`, `wav-flac`,
`zstd-rebuild`, `lz4-rebuild`, `xz-rebuild`, `brotli-rebuild`,
`snappy-rebuild`, `lzma-rebuild`, `image-filter`, `webp-rebuild`,
`jxl-rebuild`, `gif-rebuild`, `base64-split`, `column-split`, plus `bcj2-x86`, `jpeg-jxl`,
and `wav-takx` in Maximum and Extreme;
Quick, Fast Extraction, and Archive Preservation leave stream transforms off
by default). `bcj2-x86` is on in Maximum and Extreme only: its call and jump
streams suit their LZMA-family and BWT codecs, while with Balanced's zstd it
changed executables by -0.6% to +0.5% (D-0056). So is `wav-takx`: it makes WAVE
files 3% smaller than `wav-flac` does, in twice the time (D-0110).
Pinned-encoder transforms (`deflate-rebuild`, `bzip2-rebuild`, `zstd-rebuild`,
`lz4-rebuild`, `xz-rebuild`, `brotli-rebuild`, `snappy-rebuild`,
`lzma-rebuild`, `webp-rebuild`, `jxl-rebuild`, and `jpeg-brunsli`) are not
stable public formats and may not be enabled in a preservation profile;
`container-split`, `png-unfilter`, `image-filter`, `bcj2-x86`, `wav-flac`,
`gif-rebuild`, `base64-split`, `column-split`, and `jpeg-jxl` (ISO/IEC 18181) are public. `wav-takx` binds no encoder, but
TAK-X has one implementation, so a preservation profile may not enable it either. When opt-in
`optimization.fidelity = "content"` is set, PNG, single-member `.gz`,
single-frame `.zst`, single-stream `.bz2`, single-stream `.xz`, single-volume
ZIP/JAR/APK/OOXML/EPUB/ODF containers (matched via `base_format` as well as
`format`), lossless `.webp`, and lossless `.jxl` files that pinned stream
rebuilders did not decompose are re-encoded with the pinned encoder, verified
to decode to identical bytes, decomposed, and kept only when estimated smaller
than the original, recording provenance in metadata record 14 (D-0069, D-0085,
D-0086, D-0087).

Transforms that do not expand the stream (`bcj2-x86`, `container-split`,
`jpeg-brunsli`, `jpeg-jxl`, `wav-flac`, `wav-takx`) are kept whenever they reproduce the
stream without a per-file benefit test, while expanding transforms
and `base64-split` and `column-split` are controlled by `optimization.transform_guard` (above); inverse time during
extraction is not charged to the block objective (known-limitations.md L-014).

## Objectives

Objectives are soft preferences that rank candidates. Each candidate's cost
uses its measured or estimated stored size and its modeled times
(`objective_formula`):

| Objective | How to select it | Cost model |
|---|---|---|
| Smallest archive | `minimize_archive_size` | smallest stored size; ties go to faster decoding |
| Fastest compression | `maximize_speed` | size/(500 MB/s) + compression time + 0.2 x decompression time |
| Fastest decompression | `fast_extraction` | size/(100 MB/s) + 0.05 x compression time + decompression time |
| Minimum memory | `minimize_memory` | least decoder memory, then smallest size |
| Minimum temporary storage | `minimize_archive_size` with `resources.max_temp_storage_mib` | The archive's temporary file is the job's only temporary storage, so the smallest archive minimizes it; the limit is a hard constraint. |
| Balanced efficiency | `balanced` | size/(10 MB/s) + 0.5 x compression time + decompression time; a candidate stored more than 1.10 x the smallest candidate modeled at 20 MB/s or faster ranks after all others (size guard, D-0074) |
| Maximum compression under a time budget | `minimize_archive_size` with `time_budget_seconds` | as smallest archive; the budget limits the work (below) |
| Maximum compression under a memory budget | `minimize_archive_size` with `max_memory_mib`, `max_task_memory_mib`, `max_decode_memory_mib` | as smallest archive; the limits filter candidates and reduce parallelism |
| Constrained size, minimum time | `constrained_size_fastest` with `target_archive_ratio` | Candidates whose size meets the target come first, ranked by compression plus decompression time. If none meets it, the smallest wins. |
| Custom weighted | `custom_weighted` with `optimization.weights` | the size weight is applied per 10 MB/s of size, the time weights per second, the memory weight per 64 MiB |

The times are modeled from a static table of single-thread throughput per
codec and level (`modeled_speed`), covering all 15 compressing codecs
including `deflate64`, `zopfli`, `lzfse`, `kanzi` levels 0-9, and `lzma` (D-0082, D-0086).
Measured times are not used, so the choice does not depend on machine load
(D-0022).

The size guard keeps the balanced score from preferring a fast codec whose
output is much larger: the time a block saves with lz4 instead of zstd
is worth at most about 50 KB of size per 4 MiB block at 10 MB/s, so on
redundant data lz4 could win at several times zstd's size. The reference candidates — every candidate whose modeled encode speed is at
least 20 MB/s (for example `store`, `lz4`, `snappy`, `zstd` up to level 15,
`deflate` up to level 6, `deflate64` up to level 3, `brotli` up to quality 4,
`bsc`, `lzfse`, and `kanzi` levels 0–4) — are
all sampled before any candidate is pruned, and only candidates within
the guard set the pruning bar, so pruning never removes the candidate the
guard would select. A guarded candidate's note says so ("ranked last").

Balanced (and Custom, which starts from it) sets `codecs.zstd.window_log=27`
(D-0076): level 9 alone picks a 4 MiB window for a 32 MiB block, so repeats
further back in the block were not found. 2^27 is the largest window a
zstd decoder accepts by default, and zstd never uses more window than the
block holds, so the recorded decoder memory is unchanged. Long-distance
matching (`codecs.zstd.long`) stays off: with the same window it made the
build-tree archive larger, not smaller. Extreme sets `codecs.lzma2.dict_log=28`
and `codecs.zstd.window_log=28` so both match windows span its full 256 MiB
solid block (D-0082).

## Hard constraints

These are never traded against the objective:

- **Decoder memory** (`max_decode_memory_mib`): candidates needing more are
  excluded, so the archive extracts within that memory. This also applies to
  the `store` fallback: if `max_decode_memory_mib` is smaller than the raw
  block size, profile validation rejects the configuration (or block
  optimization fails naming `resources.max_decode_memory_mib` and
  `solid.block_mib`).
- **Dictionary size** (`max_dictionary_mib`): parameters are lowered to fit,
  or the codec is excluded.
- **Task memory** (`max_task_memory_mib`): limits how many candidates are
  compressed in full. Validation requires room for three solid blocks.
- **Total memory** (`max_memory_mib`, default 2 GiB): bounds Packer's modeled
  job footprint — one third holds the open blocks of the lanes, up to one
  sixteenth holds the chunk deduplication index, up to one eighth holds delta
  bases, and the remainder bounds the byte footprint (`3 x raw_size`) of
  blocks in flight (D-0083). It does not impose an OS-level RSS cap on
  third-party codec/transform internal scratch allocations (see L-027).
- **Temporary storage** (`max_temp_storage_mib`): if the archive's temporary
  file would grow beyond it, the job fails and writes nothing
  (`fast.Optimizer.TemporaryStorageLimitWritesNoArchive`).
- **Hard time limit** (`hard_time_limit` with `time_budget_seconds`): the job
  is cancelled when the budget ends and writes nothing
  (`fast.Optimizer.HardTimeLimitWritesNoArchive`).
- **Required target** (`target_archive_ratio` with `target_is_best_effort`
  false): if the archive would be larger than the target, the job fails before
  committing it (`fast.Optimizer.TargetSizeIsBestEffortUnlessRequired`).
- **Minimum savings** (`min_savings_percent`): a block that saves less is
  stored raw.

## Time budgets

The soft deadline is 80% of `time_budget_seconds` from the job start. This
keeps 20% for blocks in flight, the index, and post-write verification.
`candidate_deadline_ms` is a per-block budget for trials. Once either
deadline has passed in a block:

- no new trials start (the first candidate always runs);
- sampling and exploration are skipped;
- only one candidate is compressed in full.

That candidate is still verified before commit. Deadlines never skip
verification: correctness is not traded for time. In deterministic mode
deadlines are ignored, so the output does not depend on timing.

## Target size

`target_archive_ratio` is best effort unless `target_is_best_effort` is
false. The CLI and GUI report the target and whether it was met.
`analyze` reports, per profile, whether the target is "likely",
"uncertain", or "unlikely by current evidence", based on the estimate's
range. No prediction is shown as a measurement.

## Determinism

The selection depends only on:
- the block's bytes;
- the lane;
- the profile.

Sizes are measured and times modeled. With `--deterministic` (D-0013, D-0088,
D-0090), timestamps and host identity metadata are omitted, time deadlines are
disabled, and archives are byte-identical for any thread count and any
`max_concurrent_candidates`
(`fast.Optimizer.DeterministicOutputIndependentOfThreadsAndConcurrency`).

## Bounded worst case

A codec is chosen only when its whole stored cost is below the cost of
storing the block raw. The comparison includes the payload, the header, and
the descriptors with the codec's parameters and decoder memory
(`fast.Optimizer.CodecIsChosenOnlyWhenItsStoredCostBeatsStoringRaw`). A
block therefore never costs more than storing it raw, and — provided no shared
dictionary block was stored and no kept-unmeasured stream transform expanded
the data — the archive is never larger than its raw content plus a fixed
overhead:

`archive bytes <= raw bytes + 4 KiB per archive + (256 bytes + 2 x name length) per item + 160 bytes per block`

- **Per archive:** 64-byte header, 64-byte trailer, and the framing of
  the two index copies.
- **Per item:** the entry record in both index copies: name, type, size,
  timestamps, attributes, and stream references.
- **Per block:** at most the store overhead: a 48-byte header, a 38-byte
  store descriptor in each index copy, and a ~40-byte chunk descriptor when
  a stream spans the block (up to ~164 bytes uncompressed; compressed index
  entries keep total overhead below 160 bytes per block). That figure assumes
  5-byte varints, which cover blocks up to the 4095 MiB maximum.

Metadata beyond the default capture counts as item content, like file
data. This covers security descriptors (opt-in), alternate-stream names,
and link targets.

`fast.Optimizer.BoundedWorstCaseOverhead` creates archives of incompressible
inputs from 0 bytes to 3 MiB plus 5 bytes. It checks the bound for the
Quick, Balanced, Maximum, and Archive Preservation profiles.

## Content identification

`analysis::classify` looks at a file's first 64 KiB, its size, and its name.
It returns a structured record:
- format, MIME type, and category;
- confidence and evidence;
- structure and existing compression;
- recommended transforms and candidate codecs;
- entropy, compressibility, and estimated ratio;
- processing risk;
- whether the content contradicts the extension.

Classification is content-first:

- Signatures are confirmed by structural validators where the format allows
  it. Examples: PNG IHDR CRC, the first ZIP local header, TAR header
  checksums, PE and ELF headers.
- A damaged header lowers the confidence.
- Text is recognized by its byte statistics: UTF-8, UTF-16 with a BOM, and
  legacy 8-bit text.
- The extension is only a hint when the content is inconclusive.

Work is linear in the bytes read, so the time per file is bounded. Tests
`fast.Identify.*`; fuzz target `fuzz_identify`.

Identification is advisory. It orders candidates and forms lanes, and every
committed representation is verified. A wrong classification can cost ratio
but never correctness.

## Estimation

`packer analyze` and the GUI strategy planner estimate the archive for one or
more profiles without writing it. The method is described in docs/cli.md
(`analyze`). In short:

- **Classification:** each file's head (up to 64 KiB) is classified; above
  128 KiB, the tail is hashed for duplicate detection.
- **Duplicates:** exact duplicates and likely duplicates (same size, head,
  and tail) are grouped. Hard links are counted once.
- **Sizes:** each profile's lanes are formed as creation forms them. Real
  blocks, or evenly spaced parts of them, are compressed by the real
  optimizer within the sample budget. Lanes that fit the budget are measured
  in full (note: cross-block chunk deduplication and similarity deltas are not
  modeled identically to `create`, so even full-lane measurements remain
  estimates rather than byte-exact predictions). The others get a range from
  the spread of their samples (at least ±2%). Lanes without samples use format
  heuristics (±50%) and are labeled heuristic.
- **Overhead:** the header, the trailer, and a model of the index are added.
- **Time, memory, and temporary storage:** the stage model above is applied
  to the measured sample times, the measured read rate, the thread count,
  and the memory budget.
- **Confidence:** high when every lane is measured in full, or when every lane
  is measured with real-size samples covering at least half the bytes. Medium
  when every lane is measured and either at least 5% of bytes were covered or
  at least four samples were taken. Low otherwise.

Estimates are labeled as estimates, with `"guarantee": false` in JSON.
`fast.Analyze.SampledEstimateRangeContainsTheActualArchive` checks that
the actual archive falls within the range.

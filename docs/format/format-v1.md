# Packer archive format, version 1.2 (`.pkra`)

Status: normative for format 1.2. Format 1.1 is 1.2 without the recovery
record (Section 14); every 1.1 reader reads a 1.2 archive and ignores the
record. Format 1.0 is 1.1 without mandatory
feature bits 3 (`compact_index`, D-0063) and 32 (`encryption`, D-0067); an
archive without them is read by every 1.0 reader. The reference implementation is
`src/archive/format.hpp` and `src/archive/codec.cpp`; where this document and
the code disagree, that is a defect to be fixed in one of them, recorded in
the decision log.

## 1. Conventions

- All fixed-width integers are **little-endian**: `u8`, `u16`, `u32`, `u64`.
- `varint` is unsigned LEB128: 7 data bits per byte, least significant group
  first, high bit set on every byte except the last. At most 10 bytes; the
  10th byte may only be `0x00` or `0x01`. **Encodings must be minimal**: a
  multi-byte varint whose last byte is `0x00` is invalid. Every value
  therefore has exactly one encoding.
- `svarint` is a signed value mapped with ZigZag
  (`(v << 1) ^ (v >> 63)`) and stored as a varint.
- `bytes` is `varint length` followed by that many bytes. Every `bytes` field
  has a maximum length stated below; a length above it is invalid.
- `str` is `bytes` holding a name or text (see Section 7 for encodings).
- `digest` is 32 bytes: BLAKE3-256 (unkeyed, default output length).
- `xxh3(data, seed)` is XXH3-64 (xxHash 0.8 `XXH3_64bits_withSeed`).
- Offsets are absolute byte positions from the start of the file.
- A reader must reject every structure that is not exactly as specified:
  wrong magic, wrong size, failing checksum, trailing bytes inside a
  length-delimited structure, out-of-range values, non-minimal varints.

## 2. File layout

```
+--------------------+  offset 0
| Header (64 bytes)  |
+--------------------+  offset 64
| Encryption record  |  128 bytes, only when encrypted (Section 4.3)
+--------------------+  data_begin: 64, or 192 when encrypted
| Block 0            |  Block header (48 bytes) + payload
| Block 1            |
| ...                |
+--------------------+  primary_index_offset
| Index record       |  index header (48 bytes) + index payload
+--------------------+  secondary_index_offset (optional)
| Index record copy  |  byte-identical copy of the primary record
+--------------------+
| Recovery record    |  only when made with one (Section 14)
+--------------------+  archive_size - 64
| Trailer (64 bytes) |
+--------------------+  archive_size
```

Blocks occupy `[data_begin, primary_index_offset)` in increasing offset
order with no overlap; gaps are permitted but never written by the reference writer.
The archive is created under a temporary name, synced, and — when post-write
verification is enabled — verified in full before being renamed into place, so
a file at the final archive path is complete and verified.

## 3. Archive identifier and checksum seed

The header carries a 16-byte `uuid`. Writers generate it from a
cryptographically secure random source (libsodium `randombytes_buf` in the
reference writer), except in deterministic mode, where it is derived so that
identical inputs and settings produce identical archives.

The reference writer derives the deterministic `uuid` as the first 16 bytes of
the BLAKE3-256 digest over length-prefixed encodings of: the application
version, the canonical JSON of the output-shaping profile settings (omitting
profile name/description, thread count, temp-storage limit, deadlines/time
budgets, and verification toggles), and for each scanned entry in archive
order its `(parent, type, size, link_target, alt_stream_count)` tuple and
entry name. File content bytes are not hashed into `uuid` because the header
is written before blocks are streamed; deterministic archives also omit
filesystem timestamps (`mtime`, `btime`, `atime`) and host identity metadata
(`uid`, `gid`, `owner`, `group`, Windows security descriptors, and extended
attributes; see D-0088 and D-0090). Consequently, two deterministic archives
with identical tree metadata and shaping settings share a `uuid` and checksum
seed even if their file contents differ; every file, chunk, and derived stream
is still verified against its BLAKE3-256 digest.

`seed = le64(uuid[0..8]) XOR le64(uuid[8..16])` seeds the block-header,
block-payload, and index checksums, binding blocks and indexes to an archive's
identifier so blocks copied from another archive with a different `uuid` fail
verification instead of being silently accepted.

## 4. Header (64 bytes, offset 0)

| Offset | Type | Field | Value |
|---:|---|---|---|
| 0 | u8[8] | magic | `9F 50 4B 52 41 0D 0A 1A` (`\x9F` `PKRA` CR LF SUB) |
| 8 | u16 | format_major | 1 |
| 10 | u16 | format_minor | 1, or 2 with a recovery record; readers do not act on it |
| 12 | u32 | header_size | 64 |
| 16 | u64 | mandatory_features | see 4.1 |
| 24 | u64 | optional_features | see 4.2 |
| 32 | u16 | min_reader_major | 1 |
| 34 | u16 | min_reader_minor | 0 or 1 (1 whenever mandatory bit 3 or bit 32 is set) |
| 36 | u8[16] | uuid | |
| 52 | u32 | reserved | 0 (non-zero is corrupt) |
| 56 | u64 | header_checksum | `xxh3(bytes[0..56), 0)` |

The magic's first byte is non-ASCII and it contains CR LF and SUB so that
text-mode transfer corruption is detected immediately.

A reader refuses the archive with error class *corrupt* when `format_major` is
0 or `reserved` is non-zero, and with error class *unsupported* when
`format_major` is greater than the major version it implements (1), when
`(min_reader_major, min_reader_minor)` is greater than the format version it
implements, or when `mandatory_features` contains a bit it does not
implement. A writer sets `min_reader_*` to the lowest format version able to
read what it wrote (`1.0` when neither bit 3 nor bit 32 is set, `1.1`
otherwise).

### 4.1 Mandatory feature bits

A reader must understand every set bit or refuse the archive.

| Bit | Name | Meaning |
|---:|---|---|
| 0 | shared_chunks | at least one chunk is referenced by more than one stream range (deduplication) |
| 1 | derived_streams | the index contains derived (transformed) streams |
| 2 | block_dependencies | at least one block depends on streams (dictionary, delta base) |
| 3 | compact_index | the index leaves out what it implies: chunk offsets, stored-stream and file sizes, and file digests equal to their stream's, and stores chunk and stream references as distances (Section 8.2); format 1.1, so `min_reader` is 1.1 |
| 32 | encryption | block payloads and the index are sealed under a password (Section 4.3); format 1.1, so `min_reader` is 1.1 |

All other bits are reserved and must be zero in format 1.1.

### 4.2 Optional feature bits

Informational; unknown bits are ignored.

| Bit | Name | Meaning |
|---:|---|---|
| 0 | redundant_index | a secondary index copy is present |
| 1 | deterministic | written in deterministic mode |
| 2 | statistics | reserved for an optional statistics section |
| 3 | recovery_record | a recovery record lies before the trailer (Section 14); format 1.2 |

The header is written first with provisional feature bits and rewritten in
place, with a new checksum, before the archive is committed. The index
repeats both feature words; a reader rejects an index whose
`mandatory_features` differ from the header's.

### 4.3 Encryption (mandatory feature `encryption`)

An encrypted archive stores a 128-byte encryption record at offset 64,
directly after the header, and its blocks start at offset 192. The header,
the encryption record, the block headers, the index headers, and the trailer
stay readable; block payloads and index payloads are sealed. Every primitive
is libsodium's (D-0067); nothing below is a construction of Packer's own.

| Offset | Type | Field | Value |
|---:|---|---|---|
| 0 | u32 | magic | `0x4E454B50` (bytes `50 4B 45 4E`, "PKEN") |
| 4 | u32 | record_size | 128 |
| 8 | u8 | kdf | 1 = Argon2id v1.3 (`crypto_pwhash`, `crypto_pwhash_ALG_ARGON2ID13`) |
| 9 | u8 | cipher | 1 = XChaCha20-Poly1305, IETF variant (`crypto_aead_xchacha20poly1305_ietf`) |
| 10 | u8 | flags | 0 |
| 11 | u8 | segment_log | 12 to 24; the reference writer uses 20 (1 MiB segments) |
| 12 | u32 | reserved | 0 |
| 16 | u64 | opslimit | Argon2id passes, 1 to 16 |
| 24 | u64 | memlimit | Argon2id memory in bytes, at least 8192 |
| 32 | u8[16] | salt | random |
| 48 | u8[48] | wrapped_key | the data key sealed under the password key |
| 96 | u8[24] | reserved | 0 |
| 120 | u64 | record_checksum | `xxh3(bytes[0..120), seed)` |

An unknown `kdf` or `cipher` makes the archive *unsupported*; any other
invalid field makes it *corrupt*. A reader enforces a configurable limit on
`memlimit` (1 GiB by default) before it derives anything.

Keys:

1. Password key `K_p = Argon2id(password, salt, opslimit, memlimit)`, 32
   bytes.
2. Data key `K_d`: 32 random bytes per archive, stored as
   `wrapped_key = XChaCha20-Poly1305(K_d, key K_p, nonce 24 zero bytes,
   AD "PKRAkey1" || uuid || kdf || cipher || u8 segment_log || u64 opslimit ||
   u64 memlimit || salt)`. The zero nonce is safe because `K_p` encrypts this
   one message (its salt is fresh). A wrong password and an altered record
   both fail to authenticate and cannot be told apart.
3. Subkeys: `K_block = crypto_kdf_derive_from_key(subkey id 1, context
   "PKRAkeys", K_d)`, `K_index` likewise with subkey id 2.

Sealing a payload `P` under key `K`, domain `D`, and identifier `id`: `P`
is cut into segments of `2^segment_log` bytes (the last may be shorter; an
empty `P` is one empty segment). Segment *i* of *n* becomes its ciphertext
followed by a 16-byte tag, encrypted with nonce `le64(id) || le64(i) ||
8 zero bytes` and AD `D || uuid || le64(id) || le64(i) || u8(i == n - 1)`.
Block payloads use `K_block`, domain "PKRAblk1", and the block id; index
payloads use `K_index`, domain "PKRAidx1", and id 0 (both index copies hold
the same sealed bytes). The sealed size is
`|P| + 16 * max(1, ceil(|P| / 2^segment_log))`. Because the AD names the
archive, the block, the position, and the last segment, a segment moved to
another archive, block, or position, reordered, or a payload cut short at a
segment boundary fails authentication.

No key and nonce pair repeats: every archive draws its own data key, a
writer seals each block id once, and archives are never extended in place.
When `packer update` updates an encrypted archive, it writes a new archive
with a fresh `uuid`, fresh `salt`, and fresh data key (keeping the original
`opslimit` and `memlimit`), opening each copied block and sealing its
compressed payload under the new archive's key.

Not hidden: the archive identifier, the feature bits, the number of blocks
and their sealed sizes, the sealed size of the index, and the Argon2id
parameters. Names, metadata, decoded sizes, methods, chunk layout, and
contents are inside the sealed payloads. An encrypted archive is not
reproducible (its data key and salt are random), so a writer does not
combine encryption with deterministic mode.

A block is checked in this order: its header checksum, the payload checksum
over the sealed bytes (which finds damage without the password), the
authentication of each segment, then decoding.

## 5. Blocks

A block is a 48-byte block header followed by `stored_size` payload bytes.

| Offset | Type | Field |
|---:|---|---|
| 0 | u32 | magic `0x4C424B50` (bytes `50 4B 42 4C`, "PKBL") |
| 4 | u32 | header_size = 48 |
| 8 | u64 | block_id (position of the block in the index block list) |
| 16 | u64 | stored_size (payload bytes) |
| 24 | u64 | raw_size (bytes after full decoding) |
| 32 | u64 | payload_checksum = `xxh3(payload, seed)` |
| 40 | u64 | header_checksum = `xxh3(bytes[0..40), seed)` |

The block header duplicates the index's descriptor so that blocks can be
located and checked independently if the index is lost (`packer salvage` walks
the archive for `PKBL` headers, checks header and payload checksums, combines
the readable parts of the two index copies, and writes the verified block
payloads as they are when no index can be read). A reader compares every field
with the index descriptor and rejects any mismatch.
In an encrypted archive `stored_size` and `payload_checksum` describe the
sealed payload, and `raw_size` is 0: the decoded size is recorded only in
the sealed index.

### 5.1 Block pipelines

A block is produced by a **pipeline** of 1 to 8 stages applied in order:
zero or more *filters* (reversible transforms such as delta or byte shuffle)
followed by exactly one *codec*. A reader rejects any pipeline that does not
have this shape (for example, two codecs or a pipeline ending in a filter) as
*corrupt*. Each stage records the method identifier,
method version, its serialized stored parameters (Section 6), and the size
of the data entering that stage. Decoding applies the stages in reverse
order; the decoded size of stage *k* must equal its recorded input size, and
the size entering stage 0 equals `raw_size`. Readers validate every stage's
stored parameters against its method schema and recompute the stage decoder
memory requirement from the validated parameters before checking resource
limits (an archive cannot bypass memory limits by recording a smaller
`decode_memory`).

Codecs decode into a buffer of exactly the recorded size and must report an
error when the encoded data would produce more or fewer bytes.

Block dependencies are stream identifiers whose reconstructed contents are
supplied to the block's decoder as dictionaries or delta bases, in the
recorded order. Every stream a block depends on must be reconstructible
entirely from earlier blocks (validated, Section 9). In version 1.0 only a
block whose single stage is a codec with dictionary support has
dependencies, exactly one (methods.md, common rules).

## 6. Methods and parameters

Methods are identified by permanent 16-bit identifiers (`src/registry/method_ids.hpp`).
An identifier is never reused for a different bitstream; incompatible
changes receive a new identifier or a new **method version**. A decoder for
version *N* of a method decodes every version 1..*N*.

| Range | Use |
|---|---|
| `0x0000` | store (identity; always available) |
| `0x0001`-`0x003F` | general-purpose codecs |
| `0x0040`-`0x007F` | block filters |
| `0x0080`-`0x00FF` | stream transforms (precompression, repacking) |
| `0x0100`-`0x3FFF` | reserved for future assignment |
| `0x4000`-`0x7FFF` | experimental methods |
| `0x8000`-`0xFFFF` | private use; never written by release builds |

Assigned identifiers: store `0x0000`, zstd `0x0001`, lz4 `0x0002`,
brotli `0x0003`, lzma2 `0x0004`, deflate `0x0005`, snappy `0x0006`, bsc
`0x0007`, bzip2 `0x0008`, ppmd `0x0009`, zpaq `0x000A`, bzip3 (reserved)
`0x000B`, deflate64 `0x000C`, zopfli `0x000D`, lzfse `0x000E`, kanzi `0x000F`,
lzma `0x0010`; delta `0x0040`, byte_shuffle `0x0041`, bit_shuffle `0x0042`,
bcj_x86 `0x0043`, bcj_arm `0x0044`, bcj_armthumb `0x0045`, bcj_arm64
`0x0046`, bcj_riscv `0x0047`, rle `0x0048`, delta_of_delta `0x0049`,
xor_delta `0x004A`, int_delta `0x004B`, bcj_ppc `0x004C`, bcj_sparc `0x004D`,
bcj_ia64 `0x004E`, endian_swap `0x004F`;
deflate_rebuild `0x0080`, preflate (reserved) `0x0081`, jpeg_brunsli
`0x0082`, jpeg_jxl `0x0083`, mp3_packmp3 (reserved) `0x0084`,
jpeg_packjpg (reserved) `0x0085`, container_split `0x0086`, bcj2_x86 `0x0087`,
png_unfilter `0x0088`, bzip2_rebuild `0x0089`, wav_flac `0x008A`, zstd_rebuild
`0x008B`, lz4_rebuild `0x008C`, xz_rebuild `0x008D`, brotli_rebuild `0x008E`,
snappy_rebuild `0x008F`, lzma_rebuild `0x0090`, image_filter `0x0091`,
webp_rebuild `0x0092`, jxl_rebuild `0x0093`, wav_takx `0x0094`,
gif_rebuild `0x0095`, base64_split `0x0096`, column_split `0x0097`. Each method's bitstream and
parameters are specified in `docs/format/methods.md` as the method is
implemented. deflate64, zopfli, lzfse, kanzi, lzma, xor_delta..endian_swap,
bcj2_x86, png_unfilter, bzip2_rebuild, wav_flac, zstd_rebuild, lz4_rebuild,
xz_rebuild, brotli_rebuild, snappy_rebuild, lzma_rebuild, image_filter,
jpeg_jxl, webp_rebuild, jxl_rebuild, gif_rebuild, base64_split, column_split, and wav_takx were
assigned or activated after the untagged 0.1.0 commit (`2e66478`) (D-0056 to D-0060, D-0085, D-0086, D-0087, D-0100, D-0101, D-0103, D-0110); new identifiers do not change the format version, and a
reader without a method names it when it meets a block or stream that uses
it (Section 13).

**Stored parameters** (`bytes`, at most 65536 bytes):

```
varint count
repeat count times:
  varint index    -- position in the method's parameter schema; strictly increasing
  svarint value   -- within the schema's [min, max]
```

Only parameters the method declares as *stored* may appear. Parameters that
are not stored take the schema default when decoding; a decoder must not
depend on any encoder setting that is not stored.

## 7. Names and encodings

Each entry name is one path component (no separators). `name_encoding`:

| Value | Name | Content |
|---:|---|---|
| 0 | utf8 | well-formed UTF-8 |
| 1 | wtf8 | WTF-8: UTF-8 that may encode unpaired UTF-16 surrogates (Windows names) |
| 2 | raw_bytes | arbitrary bytes (POSIX names that are not valid UTF-8) |

Readers validate that `utf8` names are well-formed UTF-8 and `wtf8` names are
well-formed WTF-8 during index validation (rejecting invalid sequences as
*corrupt*), and restore names exactly from these encodings. Extraction refuses
components that are empty, `.`, `..`, contain a path separator (`/` on all
platforms, and `\` on Windows) or NUL, or
are invalid on the target platform, and reports them instead of altering
them silently (see [docs/threat-model.md](../threat-model.md) and `D-0018`).

Symbolic link targets are stored as recorded (WTF-8 on Windows, bytes on
POSIX) in the `link_target` field.

## 8. Index record

### 8.1 Index header (48 bytes)

| Offset | Type | Field |
|---:|---|---|
| 0 | u32 | magic `0x58494B50` ("PKIX") |
| 4 | u32 | header_size = 48 |
| 8 | u64 | raw_size (decoded index body size, at most 4 GiB) |
| 16 | u64 | stored_size (payload bytes following this header) |
| 24 | u32 | compression: 0 = none, 1 = Zstandard frame |
| 28 | u32 | reserved = 0 (non-zero is corrupt) |
| 32 | u64 | raw_checksum = `xxh3(index body, seed)` |
| 40 | u64 | header_checksum = `xxh3(bytes[0..40), seed)` |

With compression 0, `raw_size` must equal `stored_size` (any mismatch is
*corrupt*). With compression 1, the payload must be a single Zstandard frame
with no trailing bytes (`ZSTD_findFrameCompressedSize == payload_size`) whose
frame content size is present and equals `raw_size`; trailing bytes or
additional frames are *corrupt*. Readers enforce a configurable limit on
`raw_size` (`--index-limit`, default 1 GiB) before allocating.

In an encrypted archive the payload is the sealed form of what would
otherwise be stored (the frame or the body), `raw_size` is 0, and
`raw_checksum = xxh3(sealed payload, seed)`. The decoded size is the
opened payload's length (compression 0) or its frame content size
(compression 1), checked against the limit before allocating.

### 8.2 Index body

```
u8      body_format = 1 (any other value is corrupt)
varint  mandatory_features   (must equal the header's)
varint  optional_features
str     writer               (<= 256 bytes; diagnostics only)
section*
```

The reference writer puts its name and version into `writer` and, since 0.7.0,
`; profile <name>` when the archive has the settings of a built-in profile. No
reader needs it to read the archive. `packer update` takes the name as its
default and accepts only the exact name of a built-in profile there.

Each section is `varint tag` + `bytes payload` (payload at most 4 GiB), where
`tag = (section_number << 1) | optional_bit`. Section numbers must be
strictly increasing. Known section numbers (1–5) are dispatched by number
regardless of `optional_bit`; an unknown section with the optional bit set is
skipped, and an unknown section without it makes the archive *unsupported*.
Each section's payload must be consumed exactly. Sections 2-5 are required.

| Number | Section |
|---:|---|
| 1 | required methods |
| 2 | blocks |
| 3 | chunks |
| 4 | streams |
| 5 | entries |

Every list starts with a `varint count`. Before allocating, readers check
the count against the format limit (Section 10) and against the remaining
payload bytes divided by the minimum encoded element size.

**1. Required methods** - `count` (<= 65536) pairs `varint id`, `varint
version`, sorted strictly increasing by (id, version). Every method used by a
block stage or derived stream must be listed, so a reader can report all
missing capabilities before decoding anything.

**2. Blocks** - per block:

```
varint offset            -- archive offset of the block header
varint stored_size
varint raw_size          -- <= 4 GiB
varint decode_memory     -- largest stage decoder working memory, bytes
u64    payload_checksum
varint stage_count       -- 1..8
  stage: varint method_id (<= 0xFFFF), varint method_version (<= 0xFFFF),
         bytes params (<= 65536), varint input_size (<= 4 GiB)
varint dependency_count  -- 0..16
  varint stream_id
```

**3. Chunks** - per chunk: `varint block`, `varint offset` (within the
block's raw data), `varint length`, `digest` (BLAKE3-256 of the chunk).
With compact_index the second field is `varint offset_code`: 0 means the
offset where the previous chunk of the same block ended (0 for a block's
first chunk), any other value is the offset plus 1. A chunk whose block
does not exist, or whose end overflows 64 bits, makes the index corrupt.

**4. Streams** - per stream:

```
u8     kind              -- 0 stored, 1 derived
varint size
kind 0 (stored):  varint range_count, then (varint first_chunk, varint chunk_count)*
kind 1 (derived): varint method_id, varint method_version, bytes params (<= 65536),
                  varint input_count (<= 2^20), varint input_stream_id*, digest
```

With compact_index a stored stream has no `size` (it is the sum of its
chunks' lengths), and each `first_chunk` is stored as the zigzag-coded
distance `first_chunk - expected`, where `expected` is where the previous
chunk range of any stored stream ended (0 at first); zigzag maps a
distance d to `2d` when d >= 0 and `-2d - 1` otherwise. A range that
reaches past the chunk list makes the index corrupt. Derived streams are
unchanged.

A stored stream is the concatenation of its chunk ranges, in order. A
derived stream is the output of the inverse of a stream transform applied to
its input streams, in order, with the recorded parameters; `digest` is the
BLAKE3-256 of that output and must be verified before the output is used.

Deduplication (D-0034) is expressed with these structures only: chunk
descriptors of one block may overlap (a later descriptor can cover bytes an
earlier one covers, so repeated content is referenced where it was first
stored); a chunk may appear in the ranges of several streams, or several
times in one stream (mandatory feature `shared_chunks`); and a stream may be
referenced by several entries, alternate streams, and derived-stream inputs.
How a writer chooses chunk boundaries is not part of the format; readers
resolve every reference by block, offset, and length and verify each chunk's
digest.

**5. Entries** - per entry:

```
varint parent            -- 0 = archive root, otherwise (entry index + 1) of a directory
u8     name_encoding     -- Section 7
str    name              -- <= 65536 bytes, non-empty
u8     type              -- 0 file, 1 directory, 2 symlink, 3 hardlink, 4 special
type 0 file:     varint size, varint stream_id, digest (BLAKE3-256 of the content)
                 with compact_index: varint (distance << 1 | implied), and the
                 digest only when implied = 0
type 1 directory: (nothing)
type 2 symlink:  u8 link_kind (0 file symlink, 1 directory symlink, 2 junction), str target
type 3 hardlink: varint target_entry (index of an earlier file entry)
type 4 special:  u8 kind (0 fifo, 1 char device, 2 block device, 3 socket), varint device
metadata
```

With mandatory feature compact_index a file's `size` is its stream's
size, and `distance` is the zigzag-coded `stream_id - expected`, where
`expected` is one more than the previous file entry's stream (0 at first);
a stream that does not exist makes the index corrupt. `implied = 1` means
the entry's digest is its stream's digest, which every reader already has:
a derived stream's `digest`, or the `digest` of the single chunk a stored
stream consists of (one range of one chunk whose length is the stream's
size). An entry with `implied = 1` whose stream is neither makes the index
corrupt. Writers set `implied` whenever the two digests are equal, so a
file that is one chunk or one derived stream stores its digest once
instead of twice. Alternate data streams (metadata record 12) are
unchanged.

**Metadata** - `varint record_count` (<= 65536), then records of
`varint tag` + `bytes value` (value <= 64 MiB), `tag = (number << 1) |
optional_bit`. Records may appear in any order. Known record numbers (1–14)
are dispatched by number regardless of `optional_bit`; unknown optional
records are preserved by tools that rewrite indexes and otherwise ignored, and
an unknown mandatory record makes the archive *unsupported* (without retrying
the secondary index copy). Writers emit each scalar record (1–10, 14) at most
once; if a scalar record repeats, readers take the last value. Records 11
(extended attribute) and 12 (alternate data stream) may repeat once per
attribute or stream, and record 13 appends sparse ranges. Inside records 11
and 12, `name` is bounded by `65536` bytes (`max_name`); inside record 13,
`count` is bounded by `2^24` ranges (`max_sparse_ranges`) in addition to the
`64 MiB` value limit.

| Number | Opt | Record | Value encoding |
|---:|:-:|---|---|
| 1 | yes | mtime | svarint nanoseconds since 1970-01-01T00:00:00Z |
| 2 | yes | btime (creation) | svarint ns |
| 3 | yes | atime | svarint ns |
| 4 | yes | Windows attributes | varint (<= 0xFFFFFFFF) |
| 5 | yes | POSIX mode | varint (<= 0xFFFFFFFF) |
| 6 | yes | uid | varint (<= 0xFFFFFFFF) |
| 7 | yes | gid | varint (<= 0xFFFFFFFF) |
| 8 | yes | owner name | raw text |
| 9 | yes | group name | raw text |
| 10 | yes | Windows security descriptor | self-relative SD bytes |
| 11 | yes | extended attribute | str name (<= 65536 bytes), bytes value |
| 12 | **no** | alternate data stream | str name (<= 65536 bytes), varint size, varint stream_id, digest |
| 13 | yes | sparse data ranges | varint count (<= 2^24), (varint offset, varint length)* |
| 14 | yes | content origin | varint kind, varint size, digest |

Alternate data streams are mandatory because their content falls under the
bit-exact restoration contract.

Content origin (D-0069, D-0085) marks a file whose stored content is a
re-encoding of the file that was archived, made only when the creating
profile allows it (`optimization.fidelity = content`): the entry's size and
digest are those of the stored content, which is what extraction writes, and
the record gives the original's size and BLAKE3-256 digest.
- Kind 1: a PNG file whose image data (the concatenated IDAT chunks) was
  inflated and deflated again by zlib 1.3.1 at level 6 (window 15, memLevel 8,
  default strategy) into one IDAT chunk, every other chunk unchanged, so the
  inflated image data is identical.
- Kind 2: a single-member gzip file whose payload was inflated, verified
  against its CRC-32 and ISIZE trailer, and deflated again by zlib 1.3.1 at
  level 6 (`XFL = 0`, optional `FHCRC` updated, all other header metadata and
  the 8-byte trailer preserved), so `gunzip` produces identical bytes.
- Kind 3: a single-frame dictionary-free Zstandard file whose content was
  decompressed and compressed again by zstd 1.6.0 at level 3 (preserving the
  presence of the XXH64 content checksum and recording the content size), so
  Zstandard decompression produces identical bytes.
- Kind 4: a single-stream `.bz2` file whose payload was decompressed and
  compressed again by libbzip2 1.0.8 at block size 9, so bzip2 decompression
  produces identical bytes.
- Kind 5: a single-stream `.xz` file whose payload was decompressed and
  compressed again by liblzma 5.8.4 `lzma_easy_encoder` at preset 6 preserving
  the original stream check type, so XZ decompression produces identical bytes.
- Kind 6: a single-volume unencrypted ZIP/JAR/OOXML/EPUB/ODF archive containing
  stored and/or DEFLATE entries (including streaming bit-3 data descriptors)
  whose DEFLATE entries were inflated, verified against their CRC-32s, and
  deflated again by zlib 1.3.1 at level 6 preserving entry names, timestamps,
  attributes, extra fields, and comments, so unzipping produces identical
  entries and bytes.
- Kind 7: a single-frame lossless WebP (`VP8L`) file whose RGBA pixels were
  decoded and re-encoded by libwebp 1.6.0 at lossless preset 6 (`exact = true`)
  preserving `VP8X` flags and `ICCP`/`EXIF`/`XMP ` metadata chunks, so WebP
  decoding produces identical RGBA pixels and metadata.
- Kind 8: a single-frame lossless sRGB JPEG XL (`.jxl`) file whose 8-bit or
  16-bit integer pixels were decoded and re-encoded by libjxl 0.13.0 lossless
  Modular at effort 7 preserving any ISOBMFF metadata boxes, so JPEG XL
  decoding produces identical pixels and metadata.
The record is optional: a reader that does not know it extracts the stored
content all the same.

## 9. Validation rules

A reader validates the decoded index completely before trusting any value:

1. Blocks are in increasing offset order, do not overlap, and lie within
   `[data_begin, primary_index_offset)` (Section 2) including their
   48-byte headers;
   `stages[0].input_size == raw_size`; every stage method is listed in the
   required methods.
2. Every chunk's block exists and `[offset, offset + length)` lies within
   that block's `raw_size`.
3. Every stored stream's ranges are non-empty and within the chunk list,
   and the sum of chunk lengths equals the stream size.
4. Every derived stream has at least one input, every input identifier is
   smaller than its own identifier (the stream graph is a DAG in identifier
   order), nesting depth is at most 32, and its method is listed.
5. Every block dependency names a stream whose data comes only from blocks
   with smaller identifiers (no block depends on itself or a later block),
   and dependency chains are at most 16 deep: a block without dependencies
   has depth 0, and a block with dependencies has depth one more than the
   deepest block its dependency streams read (through derived streams'
   inputs).
6. Every entry's parent is 0 or an earlier directory entry; path nesting is
   at most 4096 parent directory links (depth 0 for top-level entries, i.e. at
   most 4097 path components); names are non-empty and well-formed for their
   `name_encoding` (`utf8` / `wtf8`); a file's stream exists and has the
   file's size; a hard link targets an earlier file entry; every alternate
   stream references an existing stream of the recorded size.
7. The index's `mandatory_features` equal the header's.

Content verification (`verify`, extraction, and dependency loading): every
reconstructed file is checked against its entry digest, every chunk read from
a block against its chunk digest (`verification_failed` on mismatch), every
derived stream against its stream digest, and every block payload against its
checksum before decoding.

Walk accounting (informative; D-0064): a chunk range may repeat any number
of times, so validation sums lengths and computes highest blocks and
dependency depths per range (via prefix sums and segment trees in
`O((B + C + R) log C)` time), not per chunk, and the reference reader refuses
(*limit exceeded*) an index
whose chunk references, counting each stored stream's ranges once and each
file's, alternate stream's, and block dependency's through derived streams
per use (a use of an empty stream counts as one reference), exceed a
configurable limit (`--chunk-ref-limit`, default `2^28`), so that no walk over the index is longer than that.

Reconstruction accounting (informative; src/archive/graph.cpp): the streams
form a typed graph (derived streams name their method, version, and inputs).
The reference reader builds it after validation, rejecting missing inputs,
cycles, and nesting beyond 32, and before reconstructing a derived stream
computes the most bytes held at once (inputs already rebuilt while the next
is rebuilt, then all inputs plus the output) and the bytes the inverse
transforms produce (every derived stream on the way, once per use). It
refuses a stream whose figures exceed its limits (defaults 2 GiB and 8 GiB)
before any work, so a small index cannot demand unbounded memory or
decoding.

## 10. Limits

Both writers and readers enforce these limits (writers fail with
*limit exceeded* before committing an archive that would exceed any of them):

| Quantity | Limit |
|---|---|
| decoded index body | 4 GiB (readers also apply `--index-limit`, default 1 GiB) |
| writer string | 256 bytes |
| block raw size | 4 GiB |
| entries / blocks | 2^31 |
| chunks / streams | 2^32 |
| pipeline stages | 8 |
| stored parameters | 65536 bytes |
| block dependencies | 16 |
| block dependency depth | 16 |
| transform inputs | 2^20 |
| derived-stream nesting | 32 |
| name / link target | 65536 bytes |
| path depth (parent links) | 4096 (at most 4097 components) |
| metadata records per entry | 65536 |
| metadata value | 64 MiB |
| sparse data ranges per entry | 2^24 |

Readers additionally enforce configurable resource limits: per-block decode
memory (`raw_size` + intermediate buffers + recomputed `decode_memory`, via
`--memory-limit`), the largest stream reconstructed in memory, total work,
index body size (`--index-limit`), index chunk references
(`--chunk-ref-limit`), and Argon2id key-derivation memory
(`--kdf-memory-limit`).

## 11. Trailer (64 bytes, at archive_size - 64)

| Offset | Type | Field |
|---:|---|---|
| 0 | u8[8] | magic `50 4B 52 41 45 4E 44 1A` ("PKRAEND" SUB) |
| 8 | u64 | primary_index_offset |
| 16 | u64 | secondary_index_offset (0 = none) |
| 24 | u64 | index_record_size (index header + payload) |
| 32 | u64 | archive_size (total file size including the trailer) |
| 40 | u8[16] | uuid (equals the header's) |
| 56 | u64 | trailer_checksum = `xxh3(bytes[0..56), 0)` |

A reader rejects the archive when `archive_size` differs from the file size
(truncation or appended data), when the identifiers differ, or when an index
record would extend outside `[data_begin, archive_size - 64)`. A secondary record,
when present, starts at or after the end of the primary record. Bytes between
the last index record and the trailer are permitted; the reference writer puts
only a recovery record there.

## 12. Index recovery

If the primary index record fails any check of Sections 8-9 with a
corruption error, the reader decodes the secondary copy (when present) and
reports a warning naming the primary failure. If both fail, the archive is
reported corrupt. Other errors (unsupported features, limits, a key record
that does not authenticate) are reported directly and are not retried with
the secondary copy. Verification compares
the two records byte for byte and reports a difference as a warning.

## 13. Compatibility policy

- A minor version increase adds only optional sections, optional metadata
  records, optional feature bits, new method identifiers, or new mandatory
  feature bits (an archive that sets one has `min_reader` at that minor
  version, so older readers refuse it before reading anything else); 1.x
  readers read every 1.y archive that uses only methods and mandatory
  features they implement, and report precisely which ones are missing
  otherwise. Format 1.1 added mandatory features compact_index (D-0063)
  and encryption (D-0067). Format 1.2 added the recovery record, an optional
  feature: `min_reader` stays 1.1.
- Incompatible changes require a new major version.
- Method identifiers and versions are permanent (Section 6).
- The reference-archive corpus (`tests/reference-archives/`) holds archives
  written by each released version; every later release must restore them
  bit-exactly (`fast.Compat.ReferenceArchivesRestoreBitExactly`). Version
  mapping, supported decoders, the compatibility testing matrix, and the
  library upgrade rule: compatibility.md.

## 14. Recovery record (format 1.2, optional)

A recovery record holds parity from which damaged parts of the archive are
computed. It protects the stored bytes, so repairing an encrypted archive
needs no password. It is no signature: whoever can change the archive can
write a matching record.

### 14.1 Sectors and segments

A sector is 4096 bytes. The writer fills the archive with zeros after the last
index record up to a multiple of 4096, `record_offset`; the record follows,
and the trailer follows the record. `n = record_offset / 4096` sectors are
protected, from the header to those zeros. With `p` percent of recovery (1 to
50), the record has `m = ceil(n * p / 100)` parity sectors.

The sectors are divided among `G = ceil(m / 16384)` segments. A quantity `q`
(`n` or `m`) is shared out in order: segment `g` gets `floor(q / G)`, and the
first `q mod G` segments get one more. A segment with `n_g` data and `m_g`
parity sectors has

- `K = ceil((n_g + m_g) / 496)` control sectors with checksums, and
- `P = max(2 * K, min(m_g, 8))` control sectors with parity of those.

The record is the parts of all segments in order. A part is
`A = ceil((K + P) / 2)` control sectors, the `m_g` parity sectors, and the other
`K + P - A` control sectors. A damaged run of up to `m_g` sectors can therefore
reach only one of the two groups of control sectors.

### 14.2 Control sector

| Offset | Type | Field | Value |
|---:|---|---|---|
| 0 | u32 | magic | `0x31524B50` (bytes `50 4B 52 31`, "PKR1") |
| 4 | u32 | index | 0 to K + P - 1; the first K hold checksums |
| 8 | u64 | record_offset | |
| 16 | u32 | parity_sectors | `m`, of all segments |
| 20 | u32 | segment | `g` |
| 24 | digest | segment_digest | see below |
| 56 | u8[64] | trailer | the archive's trailer (Section 11) |
| 120 | u64[496] | payload | |
| 4088 | u64 | checksum | `xxh3(bytes[0..4088), 0)` |

For `segment_digest` the segment's data sectors are taken in shares of 64, the
last of which may be smaller. It is the BLAKE3-256 of the BLAKE3-256 digests of
the shares, one after the other.

The payloads of the control sectors 0 to K - 1, one after the other, are the
`xxh3(sector, seed)` of the segment's data sectors and then of its parity
sectors, filled up with zeros. The payloads of the control sectors K to
K + P - 1 are their parity (Section 14.3, with rows of 496 words).

Every control sector states where the record begins and how large it is, so its
own offset follows from its index and segment. A reader accepts it only at that
offset: an archive stored inside another one has a record of its own.

### 14.3 Code

The parity is a Reed-Solomon code over the field GF(2^64) of polynomials over
GF(2) modulo `x^64 + x^4 + x^3 + x + 1`. A `u64` is the polynomial whose
coefficient of `x^i` is bit `i`. The code works on rows of equal length, here
the sectors as 512 words of `u64`, and on each column of words by itself.

The basis `b_0, b_1, ...` has `b_0 = 1`, and `b_(i+1)` is the root of
`y^2 + y = b_i` whose bit 0 is clear. The first 32, in hexadecimal:

    0000000000000001 19C9369F278ADC02 A181E7D66F5FF794 5DB84357CE785D08
    B973D466F5C9D0CA 521AC889831A075E 033CE8BEDDC8A656 B5846C4E07B91010
    4087B8CBB37A32EC 00D0D3888C0AE17C AFD5AC70237F2222 E3F5AF99CC3AAAF8
    5A1DB3B16A0B58B8 09947C54FE7EE248 0E8EAF0E0068F544 A2A113500B4B4F5A
    E96F9805D6CE0BB0 53496F8B5C9EDD4C AD325CB6F4AC2A9E 4A8DCF8BD7EDE826
    A3E9C552B6434210 5FA92AD9C9BC7ED0 A389F910CD7734DE E916F3DFCA4609D8
    F89578714BD28F96 564DDA59237A3352 AD33BC6CC75AED38 57A3104FCD0E5F34
    B0F502E4CD60039A EB42E79F91F49F8C 54E5BF3774B3F850 B66864E6EC14B4D2

Position `i` stands for the field element `w(i)`, the sum of the `b_k` for which
bit `k` of `i` is set. For `a` parity rows let `M` be the smallest power of two
that is not below `a`. The parity rows are at the positions `0` to `a - 1`, and
data row `j` is at position `M + j`. The code word on a column is defined by its
data and by this rule: for every `t >= 1` take the polynomial of degree below
`M` that has the data's values at the positions `t * M` to `t * M + M - 1`,
with 0 where there is no data row. The parity at position `i` is the value of
the sum of these polynomials at `w(i)`.

Any `a` rows, data or parity, can be computed from the others (`M - a` parity
values that are never stored count as lost). `src/core/erasure_code.cpp`
computes both directions with the additive FFT of Lin, Chung and Han in
`O(n log M)` operations.

### 14.4 Repair

1. Find a control sector that is valid at its offset, from the end of the file
   on. Its fields give the layout, the size of the archive, and the trailer.
2. For each segment read the control sectors. With at least `K` valid ones the
   checksums are known, if need be through the parity.
3. Compare every data and parity sector with its checksum. A sector that cannot
   be read or lies beyond the end of the file is lost. A segment with more than
   `m_g` lost sectors cannot be repaired.
4. Compute the lost data sectors. Write the record anew from the data, compare
   the digest of each segment, and add the trailer.

The result is the archive as it was created, byte for byte. A reader refuses a
record as corrupt unless `ceil(n / 100) <= m <= ceil(n / 2)`, and the archive size
in the trailer copy is the one that the layout gives. A record cannot claim more
data than the file holds, because the control sector that was found lies behind
all of it.

What this repairs: any damage with at most `m_g` lost sectors in each segment, as
long as `K` control sectors of the segment are left. Loss of control sectors
stops a repair only when more than `P >= 8` of them are lost at once (or more
than `P >= m_g`, when `m_g` is below 8). What it does not repair: bytes inserted
or removed in the middle, after which every later sector is out of place.

# Method bitstreams and parameters (format 1.0 and 1.1)

This file is normative for archive format 1.0 and 1.1 writers and readers. It
specifies, for every registered method, the exact payload of a block stage or
derived stream and the meaning of its parameters. Identifiers and the
stored-parameter encoding are defined in [format-v1.md](format-v1.md) Section
6; methods added after format 1.0 do not raise `min_reader` on their own
(a reader checks `required_methods`), while stored parameter 6 of `lzma2`
(`encoder`) and mandatory features `compact_index` / `encryption` are format
1.1. Parameter tables list the schema in index order; the index is the value
written in the stored-parameter record, and only parameters marked *stored*
may appear there. The tables match `packer codecs --json` for this build.

Common rules for every codec:

- The decoder is given the payload and the exact `raw` size (the `input_size`
  entering that stage in the block descriptor). Output shorter or longer than
  that size, bytes after the end of the coded stream, and a stream that ends
  early are all corruption.
- A codec never reads dictionary or delta-base streams unless its section
  says so. A block that lists dependencies for a codec without dictionary
  support is corrupt. The codecs with dictionary support (`zstd`, `lz4`,
  `brotli`) read
  exactly one dependency and only as the block's only stage: a block whose
  dependencies are not one, or that has a filter stage, is corrupt.
- `decode_memory` in the block descriptor is the value the encoder computed
  with the formula given below (bytes; `raw` is the stage's `input_size`). The
  formulas include the output buffer. On read, readers validate every stage's
  stored parameters against its method schema (`check_params`, mapping failure
  to *corrupt*) and recompute `decode_memory` per stage, using
  `max(recorded, recomputed)` for memory-limit enforcement so a forged
  descriptor cannot bypass `--memory-limit`. A decoder also checks the coded
  stream's own declared resource needs (window, dictionary, model size)
  against the stored parameters *before* allocating, and fails rather than
  exceeding them.
- Encoders produce payloads that depend only on the input and the parameters
  (independent of thread count; `kanzi` may use internal worker jobs whose
  bitstream output is independent of job count, while all other codecs encode
  single-threaded per block and parallelize across blocks).

## store (`0x0000`, version 1)

Payload: the raw bytes, unchanged. No parameters. `decode_memory = raw`.
Limits: `raw <= 4 GiB` (block raw size limit).

## zstd (`0x0001`, version 1)

Payload: exactly one Zstandard frame (RFC 8878) with the frame content size
field present, no content checksum, and no dictionary ID. A decoder rejects
skippable frames, frames without a content size (`ZSTD_CONTENTSIZE_UNKNOWN`),
frames whose declared content size differs from the raw size, frames with a
content checksum or dictionary ID, frames with trailing bytes, and frames
whose window size exceeds `2^window_log` (or `2^31` when `window_log == 0`).
When the block lists one dependency, its bytes are a
raw-content prefix (`ZSTD_CCtx_refPrefix`), and the decoder must supply the
same prefix.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | -7..22 | 3 | yes |
| 1 | `window_log` | 0..31 (0 = from level and block size; otherwise 10..31) | 0 | yes |
| 2 | `long` | 0..1 | 0 | yes |

`level` and `long` are diagnostic. `window_log` values `1..9` are invalid and
rejected as *corrupt* during parameter validation. `window_log` bounds the
frame window; decoding uses `ZSTD_d_stableOutBuffer` and a capped allocator
bounded by `decode_memory`.
`decode_memory = min(window, max(raw, 1)) + 256 KiB`, where `window` is
`2^window_log`, or `raw` when `window_log` is 0.
Limits: `raw <= 4 GiB`.

## lz4 (`0x0002`, version 1)

Payload: one raw LZ4 block (the LZ4 block format, no frame). An empty block
is the single byte `0x00`. With one dependency, the last 64 KiB of it are the
dictionary prefix for both encoder and decoder.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | 1..12 (1 = fast compressor, 2..12 = LZ4HC) | 1 | yes |
| 1 | `acceleration` | 1..65537 (level 1 only) | 1 | no |

`level` is diagnostic; all levels produce the same block format.
`decode_memory = raw + 4096`.
Limits: `raw <= LZ4_MAX_INPUT_SIZE` (`0x7E000000`, ~2.11 GB).

## deflate (`0x0005`, version 1)

Payload: one raw DEFLATE stream (RFC 1951, no zlib or gzip wrapper). The
decoder must consume the whole payload and produce exactly the raw size.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | 0..12 (libdeflate levels; 10..12 use optimal parsing) | 6 | yes |

`level` is diagnostic. `decode_memory = raw + 64 KiB`.
Limits: `raw <= 2^32 - 1`.

## deflate64 (`0x000C`, version 1)

Payload: one raw Deflate64 stream ("enhanced deflating", compression method
9 of the PKWARE ZIP APPNOTE): DEFLATE (RFC 1951) with three changes. The
window is 65536 bytes; distance codes 30 and 31 are valid (base 32769 and
49153, 14 extra bits each) in fixed and dynamic blocks; length symbol 285
means 3 plus a 16-bit extra value (lengths 3..65538) instead of 258, and 284
with extra value 31 codes 258. The decoder must consume the whole payload,
up to the byte holding the last bit, and produce exactly the raw size.

Code sets follow zlib's inflater: an over-subscribed set is invalid; an
incomplete set is valid only as a single one-bit code, and never for the
code-length code; a distance set without codes is valid until a distance is
needed; the end-of-block symbol must have a code; HLIT is at most 286
(symbols 286 and 287 are invalid lengths, also in fixed blocks).

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | 1..9 (zlib's search limits; 1-3 greedy, 4-9 lazy) | 6 | yes |

`level` is diagnostic. `decode_memory = raw + 16 KiB`.
Limits: `raw <= 2^32 - 2`.

Encoder and decoder are native (D-0057): no permissively licensed Deflate64
encoder exists. The encoder follows zlib's design (hash chains over the
64 KiB window, lazy matching, a block per 32768 symbols written stored,
fixed, or dynamic, whichever is smallest). Independent decoders: zlib's
`contrib/infback9` (which the tests use to read every level's output),
7-Zip, and .NET's `System.IO.Compression`.

## zopfli (`0x000D`, version 1)

Payload: one raw DEFLATE stream (RFC 1951), read exactly as the deflate
codec's: the decoder must consume the whole payload and produce exactly the
raw size. Every inflater reads it (Packer decodes it with libdeflate). The
encoder is Zopfli 1.0.3: `ZopfliDeflate` with block type 2 (Zopfli chooses
stored, fixed, or dynamic per block) and Zopfli's default options except the
iteration count, and block splitting is off for inputs of at most 16 KiB.
It cuts the input into 1,000,000-byte master blocks, splits each into
DEFLATE blocks (an input of at most 16 KiB stays one block), and searches
each for the smallest encoding it finds. The encoder's choices do not change
the format.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `iterations` | 1..15 (optimization passes per DEFLATE block) | 15 | yes |

`iterations` is diagnostic. `decode_memory = raw + 64 KiB`.
Limits: `raw <= 2^32 - 1`.

## snappy (`0x0006`, version 1)

Payload: raw Snappy format (varint uncompressed length, then elements). The
encoded length must equal the raw size. No parameters.
`decode_memory = raw + 4096`.
Limits: `raw <= 2^32 - 1`.

## brotli (`0x0003`, version 1)

Payload: one Brotli stream (RFC 7932 for `lgwin <= 24`, or Large Window Brotli
with `BROTLI_PARAM_LARGE_WINDOW = 1` when `lgwin > 24` and `quality >= 3`). Let
`w = max(min(lgwin, 24), 18)` when `quality <= 1`, `min(lgwin, 24)` when
`quality == 2`, and `lgwin` otherwise. The stream header's WBITS must not
exceed `w`, and a Large Window header (`0x11` + 6-bit WBITS) is permitted only
when `w > 24`. When the block lists one dependency, its bytes (at most
`2^30 - 1` bytes; a dependency of `>= 2^30` bytes is refused as
`invalid_argument` on encode and `corrupt` on decode; an empty dependency is
ignored and no dictionary is attached) are attached as a raw dictionary
(`BrotliEncoderPrepareDictionary` with `BROTLI_SHARED_DICTIONARY_RAW` /
`BrotliDecoderAttachDictionary`; the encoder raises internal quality to at
least 5 when a non-empty dictionary is attached so Brotli's dictionary hashers
run).

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `quality` | 0..11 | 9 | yes |
| 1 | `lgwin` | 10..30 | 22 | yes |
| 2 | `mode` | 0..3 (0 = generic, 1 = text, 2 = font, 3 = by content) | 3 | yes, never 3 |
| 3 | `npostfix` | -1..3 (RFC 7932's NPOSTFIX; -1 = by content) | -1 | no |
| 4 | `ndirect` | -1..120 (NDIRECT, a multiple of `2^npostfix`, at most `15 x 2^npostfix`; -1 = by content) | -1 | no |

`quality` is diagnostic apart from its effect on `w`, and `mode` is
diagnostic: a decoder reads NPOSTFIX and NDIRECT from the stream. An encoder may
leave the last three to the content of the block (docs/optimizer.md "Settings that
fit the content"); the archive holds the mode that was used.
`decode_memory = raw + 1.5 x 2^w + 4 MiB` (covering `BrotliEnsureRingBuffer`'s peak when growing from `2^(w-1)` to `2^w` across meta-blocks).
Limits: `raw <= 2 GiB`, dependency `< 2^30` bytes.

## lzma2 (`0x0004`, version 1)

Payload: one dictionary-size property byte, encoded as for the `.xz` LZMA2
filter (values 0..40), followed by a raw LZMA2 stream (chunks, ending with the
`0x00` end marker). The dictionary actually used is
`d = min(D, bit_ceil(max(raw, 4096)))`, where `D` is `2^dict_log` when
`dict_log` is non-zero and the preset's dictionary size otherwise. The
property byte declares `d` rounded up to the next `2^n` or `3 * 2^(n-1)`; a
decoder rejects a property outside `[d, 1.5 d + 1]`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `preset` | 0..9 (as `xz -0` .. `-9`) | 6 | yes |
| 1 | `extreme` | 0..1 (`xz -e`) | 0 | yes |
| 2 | `dict_log` | 0..30 (0 = from the preset; otherwise 12..30) | 0 | yes |
| 3 | `match_finder` | 0..5 (0 = preset default, 1 = hc3, 2 = hc4, 3 = bt2, 4 = bt3, 5 = bt4) | 0 | no |
| 4 | `depth` | 0..1000 (0 = automatic) | 0 | no |
| 5 | `nice_len` | 0..273 (0 = from the preset; otherwise at least the match finder's minimum: 2 for bt2, 3 for hc3/bt3, 4 for hc4/bt4; at least 5 with `encoder` 1) | 0 | no |
| 6 | `encoder` | 0..1 (0 = liblzma, 1 = 7-Zip's encoder from the LZMA SDK) | 0 | yes (format 1.1) |
| 7 | `lc` | -1..4 (`lc + lp <= 4`; -1 = by content) | -1 | no |
| 8 | `lp` | -1..4 (`lc + lp <= 4`; -1 = by content) | -1 | no |
| 9 | `pb` | -1..4 (-1 = by content) | -1 | no |

An LZMA2 stream says its own `lc`, `lp`, and `pb` in the property byte
`(pb * 5 + lp) * 9 + lc` of a chunk; a decoder accepts every value in these ranges,
which an encoder may leave to the content of the block (docs/optimizer.md
"Settings that fit the content").
`preset`, `extreme`, and `dict_log` determine `d`. `encoder` records which
encoder wrote the stream; both write the format above and a decoder ignores
it (D-0066).
`decode_memory = raw + 1.5 d + 256 KiB`.
Limits: `raw <= 4 GiB`.

## bzip2 (`0x0008`, version 1)

Payload: one complete `.bz2` stream (`BZh` followed by the block-size digit,
then blocks and the stream trailer). The digit must not exceed `block_size`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `block_size` | 1..9 (x 100,000 bytes) | 9 | yes |
| 1 | `work_factor` | 0..250 (0 = library default 30) | 0 | no |

`decode_memory = raw + 192 KiB + 400,000 x block_size`.
Limits: `raw <= 2^32 - 1`.

## bsc (`0x0007`, version 1)

Payload: one libbsc block in the block format of libbsc 3.3.12 and 3.4.1
(the two read each other's blocks; D-0055) with no optional features
(no multithreading, no fast mode, no CUDA): a 28-byte header holding the block
length, data length, mode word, and Adler-32 checksums, then the coded data.
The header's block length must equal the payload size and its data length the
raw size. An empty block is an empty payload.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `sorter` | 0..4 (0 = BWT, 1 = ST3, 2 = ST4, 3 = ST5, 4 = ST6) | 0 | yes |
| 1 | `coder` | 0..2 (0 = QLFC static, 1 = QLFC adaptive, 2 = QLFC fast) | 0 | yes |
| 2 | `lzp_hash` | 0..28 (0 = LZP disabled; otherwise 10..28) | 15 | yes |
| 3 | `lzp_min_len` | 4..255 (ignored when LZP is disabled) | 72 | yes |

`sorter`, `coder`, and `lzp_min_len` are diagnostic; `lzp_hash` is normative
for memory bounding: before calling `bsc_decompress`, the decoder reads the
32-bit little-endian mode word at header offset 8 (`hdr_lzp_hash = (mode >> 16)
& 0xFF`, `hdr_lzp_min = (mode >> 8) & 0xFF`) and rejects the block as *corrupt*
when `lzp_hash == 0` and `(hdr_lzp_hash != 0 || hdr_lzp_min != 0)`, or when
`lzp_hash > 0` and `hdr_lzp_hash > lzp_hash`. Values `1..9` for `lzp_hash` are
invalid. `decode_memory = 7 raw + L + 1 MiB`, where `L` is `4 x 2^lzp_hash`,
or 0 when LZP is disabled. ST7 and ST8 are not offered because libbsc
implements them only in its CUDA build. libbsc does not promise a frozen block
format, so bsc is excluded from the Archive Preservation profile.
Limits: `raw <= 1 GiB`.

## ppmd (`0x0009`, version 1)

Payload: PPMd variant H (the LZMA SDK's `Ppmd7` model) coded with the 7z
range coder, as in 7-Zip's PPMd method, followed by the PPMd end marker
(symbol -1) and the 5-byte range-coder flush. The model is initialized with
`order` and `m = min(memory_mib MiB, max(1 MiB, 4 raw), 0xFFFFFFFF - 36)`
bytes of memory, so small blocks use small models. The decoder decodes
exactly the raw size, then requires the end marker, a finished range decoder,
and no remaining payload bytes.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `order` | 2..64 | 6 | yes |
| 1 | `memory_mib` | 1..2048 | 16 | yes |

`decode_memory = raw + m + 1 MiB`.
Limits: `raw <= 4 GiB`.

## zpaq (`0x000A`, version 1)

Payload: exactly one ZPAQ block (ZPAQ specification 2.06), starting at offset 0
with the 13-byte locator tag (`37 6B 53 74 A0 31 83 D3 8C B2 28 B0 D3`) and
`zPQ`, block level `2` for Packer levels 1–2 (0 COMP components) or block
level `1` for Packer levels 3–5 (COMP components present), block type `1`,
holding exactly one segment with an empty filename, a comment equal to the
decimal representation of `raw`, and no SHA-1 (`sha1[0] == 0`). The block
carries its model (ZPAQL), so any ZPAQ decoder reads it.
Let `a` be the smallest value with `2^(20+a) - 4096 >= raw` (the block-size
argument) and `b = 2^(20+a)`. The block is produced by libzpaq 7.15
`compressBlock` with the model string for `level` (`h = 19 + a + (a <= 6)`,
`s = 21 + a`):

| Level | Model string |
|---|---|
| 1 | `x{a},1,5,0,3,{h}` (LZ77, unmodeled) |
| 2 | `x{a},1,4,0,7,{s},1` (LZ77 with suffix-array search, unmodeled) |
| 3 | `x{a},2,12,0,7,{s},1c0,0,511i2` (LZ77 with an order-0/1 model) |
| 4 | `x{a},0ci1,1,1,1,2am` (context mixing) |
| 5 | `x{a},0w1i1c256ci1,1,1,1,1,1,2ac0,2,0,255i1c0,3,0,0,255i1c0,4,0,0,0,255i1mm16ts19t0` (context mixing) |

These are libzpaq's expansions of a bare level digit, except that level 5
omits the periodic models libzpaq adds after analyzing the input, so the
programs depend only on `level` and `a`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | 1..5 | 3 | yes |

Decoding rules (libzpaq's interpreter has no instruction limit, so ZPAQL from
an archive is never run unless it is known):

- Byte 16 (ZPAQ block level) must equal `2` for levels 1–2 and `1` for levels
  3–5; byte 17 (block type) must equal `1`.
- The block's COMP/HCOMP header must be byte-identical to the header compiled
  from the model string for `level` and `a` (checked before decoding, compiled
  directly via `libzpaq::makeConfig` + `Compiler` without running the encoder).
- The single segment must have an empty filename, a comment equal to the
  decimal string of `raw`, no SHA-1 trailer, and no second segment.
- Its PCOMP (postprocessor) must be identical to that model's PCOMP. This is
  checked after the PCOMP is loaded and before it processes any data.
- The model may decode at most `2 raw + 64 KiB` bytes before postprocessing
  (checked strictly on every slice, including the final partial slice).
- The model memory the block declares must not exceed `M(level, b)`:
  `3 b + 8 MiB` for levels 1-2, `6 b + 16 MiB` for level 3, `10 b + 64 MiB`
  for level 4, and `16 b + 256 MiB` for level 5.

`decode_memory = raw + M(level, b)`.
Limits: `raw <= 2^31 - 4096`.

## lzfse (`0x000E`, version 1)

Payload: one LZFSE stream as lzfse 1.0's `lzfse_encode_buffer` writes it: a
sequence of blocks, each starting with a 4-byte magic, ending with the
end-of-stream magic `bvx$`. The encoder writes `bvx2` blocks (LZ77 with
finite-state entropy coding and compressed tables) for inputs of 4096 bytes
or more, `bvxn` blocks (LZVN) for smaller inputs, and one `bvx-` block (raw
data) when neither is smaller; the decoder also reads `bvx1` blocks. The
decoder is lzfse 1.0's `lzfse_decode` through an entry point that reports
how many payload bytes it read (cmake/deps/lzfse_decode_exact.c): it must
reach the end-of-stream block having produced exactly the raw size, and the
end-of-stream magic must be the last payload bytes. No parameters.

`decode_memory = raw + 64 KiB` (lzfse 1.0's decoder state is 47368 bytes on
x64). LZFSE has no published specification; Apple's library is its
reference, so lzfse is excluded from the Archive Preservation profile.
Limits: `raw <= 2^32 - 2`.

## kanzi (`0x000F`, version 2)

Payload: one Kanzi stream, bitstream version 7, as kanzi-cpp 2.6.0's
`CompressedOutputStream` writes it with no block checksums and with the data
size in the header. The header, most significant bit first: the type
`0x4B414E5A` ("KANZ", 32 bits), the version 7 (4 bits), the block checksum
size 0 (2), the entropy coder (5), the transform chain (48: eight 6-bit
transform types), the Kanzi block size divided by 16 (28), the size width `w`
(2), the raw size (`16 w` bits, absent when the raw size is 0), 15 zero padding
bits, and a 24-bit header checksum. Kanzi blocks of at most the Kanzi block
size follow, then an empty block. The stream is defined by the kanzi-cpp
implementation (Kanzi's Java and Go ports read it); Kanzi changes its
bitstream between releases (2.5.3 wrote version 6), so kanzi is excluded
from the Archive Preservation profile.

The entropy coder is that of Kanzi's compression level. So are the transforms with
`content` 1:

| Level | Transforms | Entropy coder | Default Kanzi block |
|---|---|---|---|
| 0 | `NONE` | `NONE` | 4 MiB |
| 1 | `LZX` | `NONE` | 4 MiB |
| 2 | `DNA+LZ` | `HUFFMAN` | 4 MiB |
| 3 | `TEXT+UTF+PACK+MM+LZX` | `HUFFMAN` | 4 MiB |
| 4 | `TEXT+UTF+EXE+PACK+MM+ROLZ` | `NONE` | 4 MiB |
| 5 | `TEXT+UTF+BWT+RANK+ZRLT` | `ANS0` | 4 MiB |
| 6 | `TEXT+UTF+BWT+SRT+ZRLT` | `FPAQ` | 8 MiB |
| 7 | `LZP+TEXT+UTF+BWT+LZP` | `CM` | 16 MiB |
| 8 | `EXE+RLT+TEXT+UTF+DNA` | `TPAQ` | 16 MiB |
| 9 | `EXE+RLT+TEXT+UTF+DNA` | `TPAQX` | 32 MiB |

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | 0..9 | 3 | yes |
| 1 | `block_mib` | 0..256 (0 = the level's default) | 0 | yes |
| 2 | `content` | 0..6 (0 = by content, 1 = general, 2 = text, 3 = programs, 4 = samples, 5 = DNA, 6 = binary) | 0 | yes, in version 2, never 0 |

Version 2 (0.10.0, D-0117) has the parameter `content`, which names the transforms.
A block with `content` 1 is written as version 1, without the parameter, and is
what version 1 always wrote. The transforms for the others:

| Level | 2 text | 3 programs | 4 samples | 5 DNA | 6 binary |
|---|---|---|---|---|---|
| 1 | `TEXT+UTF+PACK+LZX` | `EXE+LZX` | `MM+RLT+LZX` | `DNA+PACK+LZX` | level's |
| 2 | `TEXT+UTF+PACK+LZ` | `EXE+LZ` | `MM+LZP+LZ` | level's | level's |
| 3 | level's | `EXE+LZX` | `MM+LZX` | level's | `LZX` |
| 4 | level's | level's | `MM+ROLZ` | level's | `ROLZ` |
| 5 | `LZP+TEXT+UTF+BWT+RANK+ZRLT` | `EXE+LZP+BWT+RANK+ZRLT` | `MM+LZP+BWT+RANK+ZRLT` | `DNA+BWT+RANK+ZRLT` | `LZP+BWT+RANK+ZRLT` |
| 6 | `LZP+TEXT+UTF+BWT+SRT+ZRLT` | `EXE+LZP+BWT+SRT+ZRLT` | `MM+LZP+BWT+SRT+ZRLT` | `DNA+PACK+BWT+SRT+ZRLT` | `LZP+BWT+SRT+ZRLT` |
| 7 | `LZP+TEXT+UTF+BWT` | `EXE+LZP+BWT` | `MM+LZP+BWT` | `DNA+BWT` | `LZP+BWT` |

"level's" is the chain of the first table; levels 0, 8, and 9 have no other. Packer
chooses `content` by what a block holds (docs/optimizer.md "Settings that fit the
content"); a reader only needs the stored value.

The Kanzi block size is `B = min(K, max(1024, raw rounded up to a multiple
of 16))`, where `K` is `block_mib` MiB, or the level's default when
`block_mib` is 0. The encoder may use several Kanzi jobs; the stream does not
depend on their number.

Decoding rules: before Kanzi reads the stream, the decoder requires version
7, no block checksums, the entropy coder of `level`, the transform chain of `level` and `content`,
block size `B`, a declared size equal to the raw size, and all 15 padding bits
equal to 0; anything else is corrupt, so a payload cannot select larger models
or blocks than the stored parameters. Kanzi then checks the header checksum
and decodes the blocks one after the other. The stream must produce exactly
the raw size, and the empty block must end at the last payload byte.

`decode_memory = raw + 7 * B + 16 MiB`, plus for levels 8 and 9 the TPAQ models
`k * S(B) + 4 * k * min(2^24, 16 * B) + 76 * k * 2^16 + 2^24 + 2^16 + min(B, 64 MiB)`,
with `k = 1` at level 8 and `k = 4` at level 9, and `S(B) = 2^22` for `B < 1 MiB`,
`2^24` for `B < 4 MiB`, `2^26` for `B < 16 MiB`, `2^27` for `B < 64 MiB`, and
`2^28` otherwise.
Limits: `raw <= 2^32 - 1`.

## lzma (`0x0010`, version 1)

Payload: 5 LZMA1 property bytes — 1 byte `(pb * 5 + lp) * 9 + lc` (`lc + lp <= 4`,
`pb <= 4`) followed by the 32-bit little-endian dictionary size `dict` — and one
raw LZMA1 stream terminated by its end-of-payload marker (EOPM). The dictionary
actually used is `d = min(D, bit_ceil(max(raw, 4096)), 1 GiB)`, where `D` is
`2^dict_log` when `dict_log` is non-zero and the preset's dictionary size
otherwise; a decoder rejects property bytes where `lc`, `lp`, or `pb` differ
from the stored parameters, where `lc + lp > 4` or `pb > 4`, or where `dict`
is outside `[max(d, 4096), floor(1.5 * d) + 1]`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `preset` | 0..9 | 6 | yes |
| 1 | `extreme` | 0..1 | 0 | yes |
| 2 | `dict_log` | 0..30 (0 = from preset; otherwise 12..30) | 0 | yes |
| 3 | `lc` | -1..4 (`lc + lp <= 4`; -1 = by content) | -1 | yes, never -1 |
| 4 | `lp` | -1..4 (`lc + lp <= 4`; -1 = by content) | -1 | yes, never -1 |
| 5 | `pb` | -1..4 (-1 = by content) | -1 | yes, never -1 |
| 6 | `match_finder` | 0..5 | 0 | no |
| 7 | `depth` | 0..1000 | 0 | no |
| 8 | `nice_len` | 0..273 | 0 | no |
| 9 | `encoder` | 0..1 (0 = liblzma, 1 = 7-Zip LZMA SDK) | 0 | yes (format 1.1) |

`decode_memory = raw + floor(1.5 * d) + 512 KiB`.
Limits: `raw <= 1 GiB`.

# Block filters

A block filter is a stage before the codec (format-v1.md Section 6: zero to
seven filters, then exactly one codec). Rules common to every filter:

- A filter's decoder is given its input (the next stage's output) and the
  `input_size` recorded for its own stage, which is the size it must produce.
- Filters never read block dependencies; a filter stage in a block that lists
  dependencies is corrupt.
- Every filter except `rle` is *same-size*: its input and output have the
  same length, and a decoder rejects an input whose length differs from the
  recorded size.
- `decode_memory = 4096` for every filter. The intermediate buffers between
  stages are counted by the block's memory formula (format-v1.md).
- Parameter values outside the table's range, or rejected by the filter's own
  rule, make the block corrupt.

Filters marked *public* produce the same bytes as the xz/7-Zip filter of the
same name (implementation: LZMA SDK 25.01 `Bra.c`, `Bra86.c`, `Delta.c`;
`fast.Filters.BranchConvertersAgreeWithXz` compares the x86, ARM, ARM-Thumb,
ARM64, RISC-V, PowerPC, SPARC, and IA-64 converters against the pinned
liblzma 5.8.4). All block filters accept inputs up to `2^32 - 1` bytes. The
others are specified completely here; `fast.Filters.KnownAnswers` and the
self-test vectors pin their output.

## delta (`0x0040`, version 1, public)

`out[i] = in[i] - in[i - distance]` (mod 256), where bytes before the start
count as 0. Decoding adds instead. Identical to the xz/7z Delta filter.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `distance` | 1..256 | 1 | yes |

## delta-of-delta (`0x0049`, version 1)

The input is read as `n = floor(size / w)` little-endian unsigned integers of
`w` bytes; the trailing `size mod w` bytes are copied unchanged. With
`v[-1] = d[-1] = 0`, `d[i] = v[i] - v[i-1]` and the output integer is
`d[i] - d[i-1]`, both modulo `2^(8w)`, written little-endian in place of
`v[i]`. Decoding: `d[i] = out[i] + d[i-1]`, `v[i] = d[i] + v[i-1]`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `width` | 1, 2, 4, 8 | 4 | yes |

## byte-shuffle (`0x0041`, version 1)

With element size `e` and `n = floor(size / e)` elements, output byte
`b * n + i` is input byte `i * e + b` (byte `b` of element `i`); the trailing
`size mod e` bytes are copied unchanged. This is Blosc's shuffle layout.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `element` | 2..16 | 4 | yes |

## bit-shuffle (`0x0042`, version 1)

With element size `e`, the input's first `G * 8 * e` bytes are processed as
`G = floor(size / (8e))` groups of 8 elements; the rest is copied unchanged.
For group `g` and byte position `b` within the element, the 8 bytes
`x[r] = in[(8g + r) e + b]` (r = 0..7) form an 8x8 bit matrix that is
transposed into `t`: bit `r` of `t[c]` is bit `c` of `x[r]`. Output byte `(8b + c) G + g` is `t[c]`. Plane `8b + c`
therefore holds bit `c` of byte `b` of every element, one byte per group.
Decoding applies the same transpose to the plane bytes.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `element` | 1..16 | 4 | yes |

## rle (`0x0048`, version 1)

A sequence of packets. Control byte `c < 128`: the next `c + 1` bytes are
literals. Control byte `c >= 128`: the next byte is repeated `c - 125` times
(3..130). Decoding fails if a packet runs past the input or the output, or
if the output is not exactly the recorded size. The encoder emits a run for
every repetition of 3 or more bytes (longest first, at most 130 per packet)
and groups other bytes into literal packets of at most 128. No parameters.
The output is at most `size + ceil(size / 128)` bytes.

## bcj-x86, bcj-arm, bcj-armthumb, bcj-arm64, bcj-riscv, bcj-ppc, bcj-sparc, bcj-ia64 (`0x0043`–`0x0047`, `0x004C`–`0x004E`, version 1, public)

Branch converters: relative branch and call targets in machine code are
replaced by absolute ones (encoding) and back (decoding), so repeated calls
to one function produce repeated bytes. Each is the xz/7z BCJ filter for its
architecture with start offset 0, applied in one pass over the whole stage
input; a trailing partial instruction is left unchanged. No parameters.

| Key | Id | Architecture |
|---|---|---|
| `bcj-x86` | `0x0043` | x86 and x86-64 (E8/E9 call and jump) |
| `bcj-arm` | `0x0044` | 32-bit ARM (BL) |
| `bcj-armthumb` | `0x0045` | ARM Thumb-2 (BL pairs) |
| `bcj-arm64` | `0x0046` | AArch64 (BL, ADRP) |
| `bcj-riscv` | `0x0047` | RISC-V (JAL, AUIPC pairs) |
| `bcj-ppc` | `0x004C` | Big-endian PowerPC (32-bit BL) |
| `bcj-sparc` | `0x004D` | SPARC (30-bit CALL) |
| `bcj-ia64` | `0x004E` | IA-64 / Itanium (128-bit bundle branch slots) |

## xor-delta (`0x004A`, version 1)

`out[i] = in[i] ^ in[i - distance]` (bytes before the start count as 0). Decoding
XORs with `out[i - distance]`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `distance` | 1..64 | 4 | yes |

## int-delta (`0x004B`, version 1)

Reads `n = floor(size / width)` little-endian unsigned integers of `width`
bytes (`v[-1] = 0`). For each element `i`, compute the modular difference
`d = (v[i] - v[i - 1]) mod 2^(8 * width)` with top sign bit `s = (d >> (8 * width - 1)) & 1`,
and write the ZigZag-encoded little-endian integer
`z = ((d << 1) ^ (0 - s)) mod 2^(8 * width)`; trailing `size mod width` bytes
are copied unchanged. Decoding computes
`d = ((z >> 1) ^ (0 - (z & 1))) mod 2^(8 * width)` and
`v[i] = (v[i - 1] + d) mod 2^(8 * width)`. (For example, `[10, 9, 12]` at
`width = 2` gives `d = [10, -1, +3]` -> `z = [20, 1, 6]` -> bytes
`14 00 01 00 06 00`.)

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `width` | 2, 4, 8 | 4 | yes |

## endian-swap (`0x004F`, version 1)

Reverses the byte order of each `width`-byte element across `floor(size / width)`
elements (trailing `size mod width` bytes unchanged). Self-inverse.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `width` | 2, 4, 8 | 2 | yes |

# Stream transforms

A stream transform is the method of a derived stream (format-v1.md, stream
descriptors, kind 1). Rules common to every transform:

- The decoder is given the derived stream's inputs in the order the
  descriptor lists them, its parameter bytes, and its recorded size. Output
  of any other size is corruption, and the reader checks the output against
  the stream's BLAKE3-256 digest.
- Transforms work on whole buffers: the inputs and the output are held in
  memory, and a reader refuses a derived stream larger than its whole-stream
  limit (2 GiB by default) before decoding.
- Parameter values outside their range, parameter bytes left unread, and
  input bytes left unused are corruption.
- An input of a derived stream may itself be derived (format-v1.md: nesting
  at most 32, inputs only from earlier streams); readers reconstruct inputs
  first and account for the whole chain's memory and output before decoding
  (format-v1.md "Reconstruction accounting").
- Outside `--deterministic` mode, a per-item deadline
  (`resources.item_deadline_seconds`) may stop forward candidate searches early
  so slow transforms or late candidates are skipped on loaded machines; in
  `--deterministic` mode deadlines are disabled and candidate selection is
  strictly deterministic (D-0090).

## deflate-rebuild (`0x0080`, version 2, pinned encoder)

DEFLATE reconstruction. The original stream contains DEFLATE data (gzip
members, ZIP entries, PNG image data, zlib streams) that one of the three
pinned encoders — **zlib 1.3.1** (levels 1–9, strategies 0–4), **libdeflate
1.24** (levels 1–12), or **Zopfli 1.0.3** (iterations 1–15, block splitting
off or on) — reproduces byte for byte. Version 1 streams carry only zlib 1.3.1
entries (`strategy` `0..4`); version 2 extends `strategy` to `0x10`
(libdeflate) and `0x20` / `0x21` (Zopfli). Decoders of version 2 decode both
version 1 and version 2.

Inputs: exactly two.

| Input | Content |
|---|---|
| 0 residual | the original bytes outside the rebuilt DEFLATE bodies, in order |
| 1 inflated | the decompressed data of every rebuilt body, concatenated in table order |

Parameters (`varint` as in format-v1.md):

```
varint count                 -- rebuilt DEFLATE bodies, 1-4096, in order of position
count times:
  u8     level               -- zlib: 1-9; libdeflate: 1-12; Zopfli: iterations 1-15
  u8     mem_level           -- zlib: 1-9; libdeflate/Zopfli: must be 15
  u8     window_bits         -- zlib: 9-15 (deflateInit2 windowBits = -window_bits);
                             -- libdeflate/Zopfli: must be 15
  u8     strategy            -- v1 & v2: 0 default, 1 filtered, 2 Huffman only, 3 RLE, 4 fixed (zlib)
                             -- v2 only: 0x10 libdeflate; 0x20 Zopfli (blocksplitting=0);
                             --          0x21 Zopfli (blocksplitting=1)
  varint inflated_size       -- bytes of input 1 this body is encoded from
                             -- (for Zopfli 0x20/0x21: <= 64 KiB per body and <= 64 KiB total per record)
  varint segments            -- 1-65536
  segments times:
    varint gap               -- residual bytes placed before this segment
    varint length            -- at least 1: bytes of the re-encoded body placed here
```

The parameter record is at most 65536 bytes (format-v1.md), which the
encoder respects by bounding the table at 24 + 20 x segments bytes per body.
In version 2, Zopfli bodies (`strategy` `0x20` or `0x21`) are bounded to
`<= 64 KiB` per body and `<= 64 KiB` total inflated bytes across all Zopfli
bodies in one derived stream; exceeding the cumulative total returns
`limit_exceeded` on decode and stops offering Zopfli candidates on encode.
Version 1 streams reject any `strategy` outside `0..4` as *corrupt*.

Decoding:

1. Start with empty output, residual position 0, and inflated position 0.
2. For each body in table order, let `body_len` be the sum of its segment
   lengths and `data` be the next `inflated_size` bytes of input 1:
   - **zlib (`strategy` `0..4`):** encode `data` with zlib 1.3.1
     `deflateInit2(level, Z_DEFLATED, -window_bits, mem_level, strategy)`,
     supplying input in pieces of `2^30` bytes with `Z_NO_FLUSH` and the final
     piece with `Z_FINISH`.
   - **libdeflate (`strategy == 0x10`, v2):** allocate a compressor with
     `libdeflate_alloc_compressor(level)` and run one call to
     `libdeflate_deflate_compress(c, data, inflated_size, out, body_len)` with
     output capacity equal to `body_len`.
   - **Zopfli (`strategy == 0x20` or `0x21`, v2):** initialize default
     `ZopfliOptions` via `ZopfliInitOptions(&zo)`, set `zo.numiterations = level`
     and `zo.blocksplitting = strategy & 1`, and run one call to
     `ZopfliDeflate(&zo, 2, 1, data, inflated_size, &bp, &out, &size)` (dynamic
     block type 2, final block 1, initial bit pointer `bp = 0`).
   The encoded length must equal `body_len`. For each segment, append `gap`
   residual bytes, then the next `length` bytes of the encoded body.
3. After the table, all of input 1 must have been consumed. Append the rest
   of the residual. The output must have the recorded size.

Segments place a body that a container splits into pieces: in PNG the image
data is one zlib stream over consecutive IDAT chunks, and the chunk length,
type, and CRC bytes between the pieces stay in the residual. Gzip, ZIP, and
zlib bodies have one segment. Headers, trailers, and checksums are never
recomputed; they are residual bytes.

Level 0 (stored blocks) is not allowed: zlib's stored-block output depends
on the output buffer size, so it is not a function of the settings alone.

Encoder (informative; any encoder producing a valid table is conforming):

- Containers searched, in order: PNG (the first run of IDAT chunks, after
  the 2-byte zlib header; filtered strategy tried first), gzip members at
  offset 0 and at any later `1F 8B 08` header outside already covered ranges
  (D-0085), ZIP local headers with method 8 that are not encrypted, then
  zlib headers anywhere outside the ranges already found.
- Each body is inflated (bounded by the expansion limit), then encoded with
  the candidate settings until one reproduces it: the last matching setting
  first, fixed-Huffman levels `{6, 9, 1}` when the first DEFLATE block uses
  fixed codes, zlib levels 1–9 ordered by the zlib FLEVEL or gzip XFL hint
  with memLevel 8 then 9 for default and (levels 4–9) filtered strategies,
  `Z_RLE` (`{6, 9, 1}`), `Z_HUFFMAN_ONLY` (1), `Z_FIXED` (6), then (for
  `window_bits == 15`) libdeflate 1.24 levels `{6, 12, 9, 1, 5, 7, 3, 2, 4, 8,
  10, 11}`, and finally (for `inflated_size <= 64 KiB` within both the 64 KiB
  matched-bytes cap and the 256 KiB sequential Zopfli search budget) Zopfli
  1.0.3 at 15 iterations (default then opposite `blocksplitting`) and 5
  iterations. Zopfli candidates are evaluated sequentially in index order so
  budget consumption never depends on thread count. A candidate is abandoned
  at the first differing 16 KiB of output.
- Bodies under 64 bytes, bodies whose inflated data is not larger than the
  body, and bodies that no setting reproduces are left in the residual. A
  stream with no reproducible body is stored without the transform.

## bzip2-rebuild (`0x0089`, version 1, pinned encoder)

bzip2 reconstruction (D-0058). The original stream contains bzip2 streams
(a `BZh1`..`BZh9` header and the blocks that follow, to the end-of-stream
marker and its CRC) that libbzip2 1.0.8 reproduces exactly from the
decompressed data and the block size of the header. The derived stream
stores the decompressed data instead, and the bytes around the streams.

Version 1 means **libbzip2 1.0.8** (pinned encoder, [compatibility.md](compatibility.md)): the decoder must produce
the bytes libbzip2 1.0.8's `BZ2_bzCompress` produces. Builds link the pinned
libbzip2 statically, and the self-test decodes a stored known-answer vector
with it. The work factor does not change libbzip2's output; the decoder
uses the library default (30). Version 1 imposes no cumulative stream-block
budget beyond `count <= 4096` and the 65536-byte parameter table limit, so
every version 1 record written by Packer 0.1.0 remains decodable.

Inputs: exactly two.

| Input | Content |
|---|---|
| 0 residual | the original bytes outside the rebuilt streams, in order |
| 1 data | the decompressed data of every rebuilt stream, concatenated in table order |

Parameters:

```
varint count                 -- rebuilt streams, 1-4096, in order of position
count times:
  u8     block_size          -- 1-9, the header digit (block size x 100 000 bytes)
  varint data_size           -- bytes of input 1 this stream is compressed from
  varint gap                 -- residual bytes placed before this stream
  varint length              -- at least 1: bytes of the re-compressed stream
```

Decoding:

1. Start with empty output, residual position 0, and data position 0.
2. For each stream in table order: append `gap` residual bytes; compress
   the next `data_size` bytes of input 1 with libbzip2 1.0.8,
   `BZ2_bzCompressInit(block_size, 0, 30)`, the input supplied in pieces of
   2^30 bytes with `BZ_RUN` and the rest with `BZ_FINISH`; the compressed
   stream must have exactly `length` bytes, which are appended.
3. After the table, all of input 1 must have been consumed. Append the rest
   of the residual. The output must have the recorded size.

Encoder (informative): headers followed by a block magic
(`31 41 59 26 53 59`) are searched anywhere in the stream; each candidate is
decompressed (bounded by the expansion limit) and compressed again with its
header's block size, and kept when the result is identical. Streams under
64 bytes, damaged or truncated streams, and streams from other encoders
(for example lbzip2, or libbzip2 with flushes) stay in the residual.
Multi-stream files composed of independent single-block libbzip2 streams
(such as `pbzip2` output whose blocks libbzip2 1.0.8 reproduces identically)
are rebuilt stream by stream and their boundaries are reported for
`container-split`; streams produced by `pbzip2` or `lbzip2` whose bitstream
differs from libbzip2 1.0.8 stay in the residual (see `L-015`).

## zstd-rebuild (`0x008B`, version 3, pinned encoder)

Zstandard frame reconstruction (D-0085, D-0086). The original stream contains
dictionary-free Zstandard frames (RFC 8878 magic `0xFD2FB528`) that zstd
1.6.0 reproduces byte for byte from the decompressed content, compression
level, frame header flags, and (in version 2 and version 3) custom `windowLog`
(`10..29`) and long-distance matching (`LDM`).

Version 1, version 2, and version 3 bind **zstd 1.6.0** (pinned encoder,
[compatibility.md](compatibility.md)), linked statically and checked by stored
known-answer vectors in `packer selftest`. Version 1 streams reject bits 3 and 4
as *corrupt*. Version 2 (written by 0.2.0 and 0.2.1) and version 3 (0.2.2+)
share the same parameter layout; version 3 enforces the per-frame custom window
cap below identically on encode and decode, while version 2 retains 0.2.0/0.2.1
decoding compatibility (no per-frame custom window cap and cumulative window
accounting capped at `2^27` per frame).

Inputs: `0` residual, `1` concatenated decompressed data. Parameters:

```
varint count                 -- rebuilt frames, 1-4096, in order of position
count times:
  u8     level               -- 1-22
  u8     flags               -- bit 0 (0x01): XXH64 content checksum
                             -- bit 1 (0x02): content size in header
                             -- bit 2 (0x04): single-pass all-at-once feed (valid only when bit 1 is set)
                             -- bit 3 (0x08, v2/v3 only): custom window_log byte follows flags
                             -- bit 4 (0x10, v2/v3 only): ZSTD_c_enableLongDistanceMatching = 1
                             -- bits 5..7 must be 0
  [u8    window_log]         -- present iff v2/v3 and (flags & 0x08); 10..29
  varint data_size           -- bytes of input 1 this frame is compressed from
  varint gap                 -- residual bytes placed before this frame
  varint length              -- at least 1: bytes of the re-compressed frame
```

Limits (exceeding a limit returns `limit_exceeded` on decode):

- **Version 3 (enforced identically on encode and decode):**
  - Custom `window_log`: `2^window_log <= max(8 MiB, 4 * data_size)`.
  - Cumulative working window across all frames in one record:
    `sum(frame_win_cost) <= max(512 MiB, 64 * input_1_size)`, where
    `raw_win = 2^(window_log ? min(window_log, 29) : (level >= 20 ? 25 : 23))`
    and `frame_win_cost = min(raw_win, max(data_size, 64 KiB))` when
    `flags & 0x06` is non-zero, or `raw_win` otherwise.
- **Versions 1 and 2 (0.2.0/0.2.1 compatibility on decode):**
  - No per-frame custom `window_log` cap.
  - Cumulative working window across all frames in one record:
    `sum(2^(window_log ? min(window_log, 27) : (level >= 20 ? 25 : 23))) <= max(512 MiB, 64 * input_1_size)`.

Decoding: for each frame, append `gap` residual bytes, then encode the next
`data_size` bytes of input 1 with a fresh single-threaded `ZSTD_CCtx` at
`ZSTD_c_compressionLevel = level`, optional `ZSTD_c_windowLog = window_log`
(when bit 3 is set), optional `ZSTD_c_enableLongDistanceMatching = 1` (when
bit 4 is set), `ZSTD_c_checksumFlag = flags & 1`, and
`ZSTD_c_contentSizeFlag = (flags >> 1) & 1`. Call
`ZSTD_CCtx_setPledgedSrcSize(c, data_size)` whenever bit 1 or bit 2 is set
(`flags & 0x06`). When bit 2 is set, feed all `data_size` bytes in one
`ZSTD_compressStream2(..., ZSTD_e_end)` loop; otherwise feed input in steps of
at most 128 KiB, using `ZSTD_e_continue` while bytes remain after the step and
`ZSTD_e_end` on the final (or only) step. The frame must have exactly `length`
bytes. Append the remaining residual and verify exact output size and full
consumption of input 1.

## lz4-rebuild (`0x008C`, version 1, pinned encoder)

LZ4 frame reconstruction (D-0085). The original stream contains dictionary-free
LZ4 v1 frames (`0x184D2204`) that lz4 1.10.0 reproduces byte for byte.

Version 1 means **lz4 1.10.0** (pinned encoder, [compatibility.md](compatibility.md)), linked statically and checked by
a stored known-answer vector in `packer selftest`. Version 1 imposes no
cumulative stream budget beyond `count <= 4096` and the 65536-byte parameter
table limit.

Inputs: `0` residual, `1` concatenated decompressed data. Parameters:

```
varint count                 -- rebuilt frames, 1-4096, in order of position
count times:
  u8     level               -- 0 (fast acceleration 1) or 2-12 (LZ4HC)
  u8     flg                 -- LZ4 frame FLG byte: version bits 7..6 = 01, bits 1..0 = 0
  u8     bd                  -- LZ4 frame BD byte: bits 7 and 3..0 = 0, block max size 4..7 (64 KiB..4 MiB)
  varint data_size           -- bytes of input 1 this frame is compressed from
  varint gap                 -- residual bytes placed before this frame
  varint length              -- at least 1: bytes of the re-compressed frame
```

Decoding: for each frame, append `gap` residual bytes; write the 4-byte magic
(`04 22 4D 18`), `flg`, `bd`, optional 8-byte little-endian `data_size`
(`flg & 0x08`), and the header descriptor byte
`(xxh32(header_fields, 0) >> 8) & 0xFF`; split the next `data_size` bytes of
input 1 into blocks of at most the maximum block size selected by `bd` (64 KiB,
256 KiB, 1 MiB, or 4 MiB). Let `n` be the block's uncompressed size:

- **Independent blocks (`flg & 0x20` set):** call one-shot
  `LZ4_compress_default(src, dst, n, n - 1)` when `level == 0`, or
  `LZ4_compress_HC(src, dst, n, n - 1, level)` when `level` is `2..12`, with
  output capacity `n - 1`. If compression returns `csize > 0` and `csize < n`,
  emit the compressed block; otherwise emit an uncompressed block
  (`0x80000000 | n` followed by the `n` raw bytes).
- **Linked blocks (`flg & 0x20` clear, `data_size > 0`):** create one
  `LZ4_stream_t` (`LZ4_createStream`) for `level == 0` or one `LZ4_streamHC_t`
  (`LZ4_createStreamHC` followed by `LZ4_resetStreamHC_fast(ctx, level)`) for
  `level` `2..12` over the contiguous `data_size`-byte input buffer. Compress
  each block with `LZ4_compress_fast_continue(ctx, src, dst, n, LZ4_compressBound(n), 1)`
  or `LZ4_compress_HC_continue(ctx, src, dst, n, LZ4_compressBound(n))`. If
  `csize <= 0` or `csize >= n`, emit an uncompressed block and reload the
  stream dictionary from the last `min(off + n, 64 KiB)` bytes of the input
  using `LZ4_loadDict` / `LZ4_loadDictHC`.

Append the 4-byte XXH32 block checksum over the emitted block bytes when
`flg & 0x10` is set. After all blocks, write the 4-byte `0` EndMark and, when
`flg & 0x04` is set, the 4-byte XXH32 content checksum over the `data_size`
input bytes. Each frame must equal `length` bytes, all of input 1 must be
consumed, and the output must match the recorded size.

## xz-rebuild (`0x008D`, version 2, pinned encoder)

XZ stream reconstruction (D-0085, D-0086). The original stream contains `.xz`
streams (`FD 37 7A 58 5A 00`) that liblzma 5.8.4 reproduces byte for byte.
Version 1 covers `lzma_easy_encoder` presets `0..9` and `0e..9e`; version 2
adds `check` bit 6 (`0x40`, single-call `lzma_stream_buffer_encode`) and bit 7
(`0x80`, explicit pre-filter and LZMA2 dictionary size). Version 1 streams
reject bits 6 and 7 as *corrupt*.

Inputs: `0` residual, `1` concatenated decompressed data. Parameters:

```
varint count                 -- rebuilt streams, 1-4096, in order of position
count times:
  u8     preset_code         -- bits 0..6: preset 0-9; bit 7: LZMA_PRESET_EXTREME
  u8     check_byte          -- bits 0..5: check (0 NONE, 1 CRC32, 4 CRC64, 10 SHA256)
                             -- bit 6 (0x40, v2 only): buffered single-call encoder (data_size <= 64 MiB)
                             -- bit 7 (0x80, v2 only): custom chain fields follow
  [u8    pre_filter]         -- present iff v2 and (check_byte & 0x80):
                             --   0 = none, 0x03 = Delta, 0x04..0x0B = BCJ filter ID
  [u8    delta_dist]         -- present iff pre_filter == 0x03 (dist = delta_dist + 1, 1..256)
  [u32   dict_size]          -- present iff v2 and (check_byte & 0x80): LE u32, [4096, 256 MiB]
  varint data_size           -- bytes of input 1 this stream is compressed from
  varint gap                 -- residual bytes placed before this stream
  varint length              -- at least 1: bytes of the re-compressed stream
```

Limits (enforced identically on encode and decode; exceeding any returns
`limit_exceeded` on decode):

- Buffered mode (`check_byte & 0x40`): `data_size <= 64 MiB`.
- Per-stream encoder memory (`lzma_easy_encoder_memusage` /
  `lzma_raw_encoder_memusage`): `<= 768 MiB` (which further bounds `dict_size`
  for high-memory presets; e.g. preset 9 with a 256 MiB dictionary exceeds
  768 MiB and is refused).
- Cumulative dictionary budget across all streams in a v2 record:
  `sum(effective_dict) <= max(512 MiB, 16 * input_1_size)`, where
  `effective_dict` is `dict_size` when custom or the preset's default
  dictionary size otherwise.

Decoding: for each stream, append `gap` residual bytes, then encode the next
`data_size` bytes of input 1 with liblzma 5.8.4:

- Build `preset = (preset_code & 0x7F) | ((preset_code & 0x80) ? LZMA_PRESET_EXTREME : 0)`.
- When neither bit 6 nor bit 7 is set, initialize `lzma_easy_encoder(&s, preset, check)`
  and run `lzma_code` in `2^30`-byte pieces (`LZMA_RUN`, then `LZMA_FINISH`).
- Otherwise build a filter chain ending in `LZMA_FILTER_LZMA2` whose
  `lzma_options_lzma` come from `lzma_lzma_preset(&lo, preset)` with
  `lo.dict_size = dict_size` when `dict_size != 0`. If `pre_filter != 0`,
  prepend `{pre_filter, options}` where `options` is `lzma_options_delta{LZMA_DELTA_TYPE_BYTE, delta_dist + 1}`
  for `pre_filter == 0x03` and `nullptr` for BCJ filters `0x04..0x0B`.
  - If bit 6 (`buffered`) is set: encode in one call to
    `lzma_stream_buffer_encode(filters, check, nullptr, ...)` (which records
    Compressed Size and Uncompressed Size in the XZ Block Header).
  - If bit 7 is set alone: initialize `lzma_stream_encoder(&s, filters, check)`
    and stream in `2^30`-byte pieces (`LZMA_RUN`, then `LZMA_FINISH`).

Each stream must produce exact `length` bytes; append the remaining residual
and verify exact output size and full consumption of input 1.

## jpeg-brunsli (`0x0082`, version 1, pinned decoder)

Lossless JPEG repacking. The original stream is a Huffman-coded JPEG
(baseline or progressive); the derived stream stores its Brunsli
representation, whose coefficient modeling is about a fifth smaller, and
Brunsli's decoder writes the original JPEG bytes back.

Version 1 means the Brunsli decoder at upstream commit
`c18b9625ef045b0b89ebb4439ae2339e2160df71` (2026-09-10) (pinned decoder, [compatibility.md](compatibility.md)): its
JPEG writer re-creates the entropy-coded data, so version 1 is defined by that
implementation, built from source and linked statically. A Brunsli version
whose decoder output differs would be a new method version. The self-test
decodes a stored known-answer vector (a 1,770-byte JPEG).

Inputs: exactly one, the Brunsli stream (format as written by
`EncodeBrunsli`: a signature section `0A 04 42 D2 D5 4E`, a header section,
then metadata, quantization, histogram, DC, and AC sections). Parameters:
none (zero bytes; any parameter byte is corruption).

Limits: recorded output size `<= 256 MiB` (larger values are refused as
`limit_exceeded`).

Decoding: Brunsli `DecodeBrunsli` on the input; its output must have the
recorded size (any trailing bytes inside the input that Brunsli fails to parse
cause `DecodeBrunsli` to fail as *corrupt*). Before decoding, the header
section's varint fields (width, height, version and component count,
subsampling) are read and the coefficient memory, the sum over components of
MCU-aligned blocks x 130 bytes, must not exceed 512 MiB; a larger image is
refused as a resource limit (`limit_exceeded`) without calling the library.
The MCU-aligned block count must also be at most 8 per byte of the recorded
size; a larger count is corruption. A coded block takes at least one bit of a
DC scan, so only degenerate JPEGs exceed the bound, and the encoder does not
transform them. A fallback stream (version 1 in the header: the original JPEG
stored inside) needs no coefficient memory.

Encoder (informative): applied when the input is at most 256 MiB, starts with
a JPEG SOI marker, its first SOF segment before any scan gives a geometry
within the same budget and block bound (8 blocks per input byte),
`EncodeBrunsli` succeeds, and the Brunsli stream is smaller than the input.
Arithmetic-coded and lossless JPEG, and files Brunsli cannot represent
exactly, are left alone.

## bcj2-x86 (`0x0087`, version 1, public)

x86 branch conversion into separate streams: the BCJ2 coder of the 7z
format, from the LZMA SDK 25.01 (`C/Bcj2.c`, `C/Bcj2Enc.c`; D-0056). E8
(CALL), E9 (JMP), and 0F 80-8F (Jcc) instructions whose 32-bit relative
target lies inside the stream have their target replaced by the absolute
address, written big-endian to CALL (E8) or JUMP (E9, 0F 8x); the opcode
bytes stay in MAIN, and RC holds one range-coded decision per marker
(converted or not).

Inputs: exactly 4, in this order: MAIN, CALL, JUMP, RC, the four BCJ2
streams of 7z for a stream whose first byte is at address 0. No parameters.
Limits: recorded output size `<= 256 MiB` (larger values return
`limit_exceeded`).

Decoding: CALL and JUMP must be multiples of 4 bytes, MAIN + CALL + JUMP
must add up to the recorded size, and RC must have at least 5 bytes; the
SDK's BCJ2 decoder then rebuilds the stream in one call. A range-coder
error, output shorter than the recorded size, a converted branch cut off by
the end of the stream, a range coder that does not end with code 0, and
bytes left unread in any input are corruption. The output is checked against
the stream's digest like every derived stream.

Encoder (informative): this build uses the SDK encoder's defaults (relative
limit 0x0F000000) with the stream's size as the file size, so only targets
inside the stream are converted, and does not apply the transform when no
branch was converted. The decoder accepts any BCJ2 encoder's streams, so the
encoder is not pinned. Identification recommends it for x86 and x86-64 PE
and ELF files, alongside the `bcj-x86` filter (which the optimizer may still
choose for MAIN or for executables the transform was not applied to).
Maximum and Extreme enable it; Balanced does not (D-0056).

## png-unfilter (`0x0088`, version 2, public)

PNG scanline unfiltering (D-0058, D-0068). The original stream is a PNG
image's data after inflation: for each row of each pass, one filter type
byte (0-4) and the row filtered with that type (PNG specification,
"Filtering"). The derived stream stores the filter types and the
unfiltered pixels: as they are or as residuals of a median predictor,
which generic codecs compress better than PNG's per-row filters for many
images, or as a JPEG-LS stream, which is smaller still for photographs.
Version 2 adds predictor 2 (JPEG-LS); version 1 streams are version 2
streams with predictor 0 or 1.

Inputs: exactly two, the filter types (one byte per row, passes in order)
and the pixels (every pass's rows without filter bytes, passes in order).
Parameters:

```
varint width                 -- 1 to 2^31-1
varint height                -- 1 to 2^31-1
u8     bit_depth             -- PNG bit depth
u8     color_type            -- PNG color type: 0, 2, 3, 4, 6, with PNG's valid depths
u8     interlace             -- 0 none, 1 Adam7
u8     predictor             -- 0 raw samples, 1 median predictor with green subtraction, 2 JPEG-LS
```

Rows are `ceil(width_p x channels x bit_depth / 8)` bytes for a pass of
width `width_p` (one pass without interlace; the seven Adam7 passes,
empty passes omitted). The filter types input must have one byte per row,
the pixels input every row's bytes, and together they must add up to the
recorded size.

Predictor 1 applies only to bit depths 8 and 16 and color types other than
3 (palette). Within each pass, each sample `s` (a byte, or a big-endian
16-bit value) is stored as `s - median(a, b, c)` modulo 2^bit_depth, where
`a`, `b`, and `c` are the same channel's samples to the left, above, and
above-left (0 outside the pass) and the median is LOCO-I's: `min(a, b)` if
`c >= max(a, b)`, `max(a, b)` if `c <= min(a, b)`, else `a + b - c`. For
color types 2 and 6, the red and blue residuals then have the green
residual of the same pixel subtracted (modulo 2^bit_depth).

Predictor 2 applies to the samples predictor 1 applies to, without
interlacing (interlace 0), in images at most 100000 pixels wide and high.
The pixels input is then one JPEG-LS stream (ISO/IEC 14495-1, ITU-T T.87)
and its size is the stream's; the filter types input is as above. The
stream holds one lossless frame (NEAR 0) of `width` x `height` samples of
`bit_depth` bits with as many components as the color type has channels:

- the samples are coded as their values (16-bit samples are not split into
  bytes);
- for color types 2 and 6, red is coded as `(red - green + 2^(bit_depth-1))`
  modulo 2^bit_depth and blue likewise; green and alpha as they are;
- color types 2 and 6 use line interleave (ILV 1), color types 0 and 4 none
  (ILV 0, one scan per component).

Preset coding parameters (LSE), SPIFF headers, comments, and application
data segments are allowed. A frame of other dimensions, depth, or
components, another interleave mode, near-lossless coding, a color
transform (HP's APP8 extension), trailing bytes after the EOI marker (`FF D9`),
a missing EOI marker, and a stream that does not decode to the frame's size are
corruption. Version 1 streams reject `predictor == 2` as *corrupt*.

Decoding: decode the JPEG-LS stream (if 2) and undo its sample
transformation, or undo the predictor (if 1) pass by pass from the first row,
then write each row's filter type and the row filtered with it, where the
filter's left, upper, and upper-left bytes are the unfiltered bytes `bpp`
bytes to the left (`bpp` = bytes per complete pixel, at least 1) and in the
previous row of the same pass (0 outside the pass). A filter type above 4,
an invalid header combination, the predictor on samples it does not apply
to, input sizes other than the header's (but for the JPEG-LS stream), and
parameter bytes left unread are corruption.

Encoder (informative): this transform applies only with the image header,
which deflate-rebuild passes for the PNG image data it rebuilds (a part
hint, not stored); the input's size must match the header and every filter
type must be 0-4. The encoder estimates the filtered input, the raw
samples, and (where it applies) the predictor residuals with deflate level 1
on up to 16 row bands of at most 4 MiB in all, and does not apply when the
filtered input is estimated smallest and predictor 2 is not used. Where
predictor 2 applies, the
encoder also codes the sampled rows as JPEG-LS (CharLS 2.4.5, default
coding parameters) and, when that stream is smaller than 4/5 of the
smallest deflate estimate, compresses the sampled rows of the three other forms with
xz preset 0; it uses predictor 2 when the JPEG-LS stream is smaller than
4/5 of the smallest xz size, after decoding the whole image's stream again
and comparing it with the pixels. (Deflate's estimates do not separate
photographs, where JPEG-LS is smaller, from synthetic images, where it is
often several times larger.) The image data counts against the
item's decomposition budget (64 times the file size by default) for
deflate-rebuild, for container-split when the PNG has other zlib streams,
and for this transform, so images that inflate to more than about 20 to 30
times their file size stay filtered.

## wav-flac (`0x008A`, version 2, public)

WAVE and AIFF/AIFC PCM audio as FLAC (D-0060, D-0086). The original stream is a
RIFF WAVE or IFF AIFF/AIFC file with integer PCM samples. The derived stream
stores the file without its sample frames and the sample frames as a FLAC
stream (RFC 9639), which every FLAC decoder reads. Version 1 covers little-endian
RIFF WAVE (`channels` in `1..8`, top bits 7..6 zero); version 2 adds flag bits
on the `channels` byte: `0x80` (big-endian multi-byte PCM, AIFF and AIFC
`NONE`/`twos`, valid only when `bytes > 1`) and `0x40` (signed two's-complement
8-bit PCM, AIFF and AIFC `NONE`/`twos`/`sowt`, valid only when `bytes == 1`, as
opposed to unsigned 8-bit in WAVE and AIFC `raw `). Version 1 streams reject
non-zero flag bits `0xC0` as *corrupt*.

Inputs: exactly two, the file without its sample frames (the bytes before
the first sample, then the bytes after the last whole sample frame) and a
FLAC stream. Parameters:

```
varint data_offset           -- position of the first sample in the original
varint frames                -- whole sample frames
u8     channels_and_flags    -- bits 0..5: channels (1 to 8)
                             -- bit 6 (0x40, v2 only): signed 8-bit PCM (requires bytes == 1)
                             -- bit 7 (0x80, v2 only): big-endian PCM (requires bytes > 1)
u8     bytes                 -- bytes per sample, 1 to 4
```

Cross-checks (corruption on violation): `channels` outside `1..8`, `bytes`
outside `1..4`, bit 7 set with `bytes == 1`, bit 6 set with `bytes != 1`, bits
6 or 7 set in a version 1 stream, `data_offset > input_0_size`, or
`input_0_size + frames * channels * bytes != recorded_size`.

Decoding: the output is the first `data_offset` bytes of the first input,
then `frames x channels x bytes` bytes of samples, then the rest of the
first input. The FLAC stream's STREAMINFO block
must give `channels` channels, `8 x bytes` bits per sample, and `frames`
samples per channel (other metadata blocks are ignored), every frame must
have that channel count and bit depth, and the frames must hold exactly
`frames` sample frames with nothing after the last; a decoding error,
including a frame CRC mismatch, is corruption. Samples are written frame by
frame in channel order in `bytes` bytes:
- `bytes == 1`: two's-complement signed byte `v` when bit 6 (`signed_8bit`) is
  set, otherwise unsigned byte `v + 128`.
- `bytes` in `2..4`: two's-complement value written big-endian when bit 7
  (`big_endian`) is set, otherwise little-endian.

Encoder (informative): applies to
- RIFF WAVE files whose `fmt ` chunk precedes `data` and has format 1 (PCM) or
  `0xFFFE` (`WAVE_FORMAT_EXTENSIBLE` with `KSDATAFORMAT_SUBTYPE_PCM`), 8/16/24/32
  bits per sample, 1 to 8 channels, and block alignment `channels * bytes`;
- IFF `FORM`/`AIFF` and `FORM`/`AIFC` files with one `COMM` chunk (1 to 8
  channels, 8/16/24/32 bits per sample; for AIFC, compression type `NONE` or
  `twos` big-endian signed, `sowt` little-endian signed, or 8-bit `raw `
  unsigned) and one `SSND` chunk (honouring the 4-byte `offset` field before
  sample frames; frame count is `min(comm_frames, available_frames)`).
Chunks before the sample chunk must lie within the file, with at least 4096
bytes of whole sample frames (a truncated sample chunk keeps the whole frames
present), at most 256 MiB in all, and only when the FLAC stream is smaller
than the samples. libFLAC 1.5.0 encodes at level 8 without the streamable-subset
limits, with the file's sample rate where FLAC can record it (otherwise 44100 Hz;
the rate does not affect decoding). libFLAC is built without assembly or
intrinsics, without floating-point contraction, and with portable `cosf` and
`log`, so its stream is the same on every platform (D-0060).

## wav-takx (`0x0094`, version 1, public)

WAVE and AIFF/AIFC PCM audio as TAK-X (D-0099). It stores the same files in the
same way as version 2 of [wav-flac](#wav-flac-0x008a-version-2-public), with a
TAK-X stream (`TKX2`) in the place of the FLAC stream. The stream's format is
specified in
[`TAKX_FORMAT.md`](https://github.com/mkduncan/TAKX-Audio-Codec/blob/v2.18.0/docs/TAKX_FORMAT.md)
of TAK-X 2.18.0. TAK-X is lossless, so any encoder's stream rebuilds the file:
the method is bound to no encoder.

Inputs: exactly two, the file without its sample frames and a TAK-X stream.
Parameters, and the checks on them, are those of version 2 of `wav-flac`,
the flag bits `0x40` and `0x80` included.

Decoding: the output is the first `data_offset` bytes of the first input,
then `frames x channels x bytes` bytes of samples, then the rest of the first
input. The TAK-X stream must be a lossless one with `channels` channels, integer
samples of `bytes` bytes, and `frames` sample frames, and it must end with its
footer at the end of the second input; an error of the decoder, including a
CRC mismatch, is corruption. TAK-X gives 8-bit samples unsigned and longer ones
as little-endian two's complement. Bit 6 (`0x40`) inverts the top bit of each
sample, and bit 7 (`0x80`) reverses the bytes of each sample.

Encoder (informative): applies to the files that `wav-flac` applies to, and only
when the TAK-X stream is smaller than the samples. TAK-X 2.18.0 encodes with
preset 1, with the file's sample rate where it can record it (1 to 768000 Hz,
otherwise 44100 Hz; the rate does not affect decoding), and without a seek table
or MD5. Its stream is the same on every platform, with every number of threads,
and with or without SIMD.

## gif-rebuild (`0x0095`, version 1, public)

GIF image data as pixels (D-0100). GIF packs an image with LZW, which leaves a
codec little to find. This method stores the pixels instead and writes the LZW
codes again. The format is all that is needed: the method is bound to no encoder.

Inputs: exactly two, the file without the image data of the `n` images that were
taken out, and their pixels one after another, a byte (a palette index) each.
Parameters:

```
varint n                 1 <= n <= 65536
repeat n times:
  u8 flags               0x80: all choices as in the image before, and only gap
                         and pixels follow; it may not have a list. Otherwise
                         0x01 a clear code comes first, 0x02 there is no end
                         code, 0x04 list of clear codes, 0x08 list of data
                         blocks, 0x10 zero bytes at the end; no other bit
  with 0x04:  varint k, then k varints c[0..k-1]
  else:       varint c   codes before a clear code; 0: there is none
  with 0x08:  varint k, then k bytes, the size of each data block
  else:       u8 size    of each data block but the last
  with 0x10:  varint zeros
  varint gap             bytes of the first input before the image data, >= 1
  varint pixels          of this image
```

Decoding: for each image, `gap` bytes are copied from the first input. The last
one of them is the image's LZW minimum code size `m`, 2 to 8. Then its codes are
written, least significant bit first, from `m + 1` bits on. The table begins with
the `2^m` single pixels; `2^m` is the clear code, `2^m + 1` the end code.

1. With `0x01`, a clear code is written.
2. While pixels are left: the code of the longest string in the table that the
   next pixels begin with is written. If a pixel follows and the table has fewer
   than 4096 entries, the string with that pixel becomes the next entry.
3. Codes get one bit longer, up to 12, as a decoder needs it: it adds an entry
   with every code but the first after a clear code (or the beginning), and the
   change comes after the code with which its table has `2^bits` entries.
4. A clear code empties the table to its beginning and sets the length to
   `m + 1`. It is written before the next string when `c` codes came since the
   last one (or the beginning). With a list, it is written when the number of
   codes since then is the next value of the list, more than once where the
   values say so, and also after the last string.
5. Without `0x02`, the end code is written. The last byte is filled with zero
   bits, and `zeros` zero bytes follow.

The bytes are divided into data blocks, each with its size in a byte before it.
The empty block that ends the image data is part of the first input. After the
last image, the rest of the first input is copied. A pixel of `2^m` or more, a
list that is not used up, a block size of 0, blocks that do not end with the
data, pixels that are left, and a size other than the recorded one are
corruption.

Encoder (informative): follows the blocks of a `GIF87a` or `GIF89a` file and
decodes each image. An image is taken out when the decoding above gives its data
blocks again. That needs an encoder which always took the longest string, as
nearly all do; other images stay in the file as they are. The method is kept
when the transform guard estimates its parts smaller than the file.

## base64-split (`0x0096`, version 1, public)

Base64 in a text, decoded (D-0101): attachments in e-mails, pictures and fonts in
HTML, notebooks, and JSON. Each run is a stream of its own, which is identified,
transformed, and compressed like a file.

Inputs: exactly `n + 1`, the text without its runs, then the decoded runs in
their order. Parameters:

```
varint n                 1 <= n <= 8192
repeat n times:
  varint gap             bytes of the text before the run (after the run before)
  u8 layout              0: line and line_end of the run before; 1: one line; 2:
  with 2:  varint line       characters in a line, >= 1
           varint k, then k bytes line_end, 1 <= k <= 64
```

Decoding: `gap` bytes are copied from the text, then the run is written: the
part in Base64 (RFC 4648, Section 4, the alphabet with `+` and `/`) with its
padding, and `line_end` after every `line` characters but not after the last
one. After the last run, the rest of the text is copied. An empty part, a
`layout` of 0 for the first run, a gap beyond the text, and a size other than
the recorded one are corruption.

Encoder (informative): takes runs of at least 2048 characters with at least 40
different ones, in one line or in lines of one length of 24 characters or more
(the last may be shorter), with the same line end throughout: LF or CR LF, also
as JSON writes them (`\n`, `\r\n`), and the spaces or tabs after it. Only
complete groups of four characters are taken, and padding only where an encoder
would write the same. A text is searched when one of its first 1,048,576 bytes
begins such a run. The transform guard measures the parts, although they are
smaller than the text, and keeps the text when it is estimated smaller.

## column-split (`0x0097`, version 1, public)

Tables by columns (D-0103): CSV and other delimited text, and JSON with a record
in each line. The cells of a column stand together, where a codec finds more in
common than in a line.

Inputs: two or three, the layout, the cells, and, when a line has no columns, the
lines that are stored as they are. Parameters: one byte of flags, `0x01` line ends
are CR LF (otherwise LF), `0x02` the last line has no line end, `0x04` a cell that
begins with `"` may hold line ends; no other bit.

The layout:

```
varint columns           <= 4096
repeat columns times:
  varint size            bytes of the column in the second input
varint shapes            <= 1024
repeat shapes times:
  varint cells           <= 4096
  varint k, then k bytes the text before the first cell
  repeat cells times:
    varint column        of the cell, < columns
    varint k, then k bytes the text after it
repeat until the end:
  varint shape           0: the lines are stored as they are; otherwise the number
                         of a shape, from 1
  varint lines           >= 1, how many lines in a row have it
```

The second input holds the columns one after another. In a column each cell is
followed by LF. The third input holds its lines in the same way.

Decoding: for each line, the texts of its shape are written with the next cell of
each column between them, or the next line of the third input, and then a line
end. With `0x04`, a cell that begins with `"` goes on to the `"` that closes it
(`""` inside stands for one) and from there to the next LF. With `0x02`, the last
line end is taken back. Sizes that do not add up to the second input, a missing or
unused cell or line, and a size other than the recorded one are corruption.

Encoder (informative): looks at the first 65,536 bytes of a CSV, TSV or JSON file
of at least 32,768 bytes. Delimited text (`,`, tab, `;` or `|`, the one that gives
the most columns) needs the same number of fields in nine of ten lines. Its shape
is the first, and lines with another number of fields are stored as they are. In
JSON, a cell is a string that is no key, a number, or a word such as `true`; cells
below the same keys share a column, and so do the items of an array, but not the
fields of a record that is an array. When more than a quarter of the text has no
columns, the file is left alone. The transform guard measures the parts, although
they are not larger than the text, and keeps the text when it is estimated
smaller.

## container-split (`0x0086`, version 1, public)

Structural decomposition. The original stream is cut into a skeleton and
`n` separated pieces, so that each piece can be identified, transformed, and
compressed on its own (D-0033). The format depends on no container parser:
decoding only interleaves the skeleton and the pieces.

Inputs: exactly `n + 1`, the skeleton first, then the pieces in their
original order. Parameters:

```
varint n                 1 <= n <= 65536
repeat n times:
  varint gap             skeleton bytes that precede piece k (after piece k-1)
```

Decoding: the input sizes must add up to the recorded size. For each piece
in order, `gap` bytes are copied from the skeleton, then the piece; after the
last piece, the rest of the skeleton. A gap beyond the skeleton's remaining
bytes, a part count other than `n + 1`, `n = 0`, and parameter bytes left
unread are corruption. The output is checked against the stream's digest
like every derived stream.

Encoder (informative): a writer chooses the pieces (inputs larger than the
256 MiB `kMaxTransformInput` ceiling are not container-split during `create`;
see `L-018`). This build separates

- regular TAR members (types `0`, NUL, `7`) of at least 64 bytes, walking
  512-byte ustar, pre-POSIX, POSIX.1-2001 PAX (`x`/`g` `size=` overrides), and
  GNU (`L`/`K` long name) headers from the start;
- stored (method 0), unencrypted ZIP and ZIP64 (`0x06064B50` record +
  `0x07064B50` locator + `0x0001` extra fields, including SFX-prefixed ZIP64)
  entries of at least 64 bytes whose compressed and uncompressed sizes match,
  found through the central directory and verified against their local file
  headers (signature, method, encryption bit, and name length); skeletons with
  compressed entries are routed in order through every applicable rebuilder
  (`deflate-rebuild` for method 8, `bzip2-rebuild` for method 12,
  `lzma-rebuild` for method 14, `zstd-rebuild` for method 93, and `xz-rebuild`
  for method 95), chaining each rebuilder's residual to the next;
- SVR4 CPIO (`070701` newc and `070702` crc) regular-file members of at least
  64 bytes up to `TRAILER!!!`;
- ISO 9660 disc image extents (`CD001\x01` Primary and Joliet Supplementary
  Volume Descriptors, iterative cycle-safe directory walk) of at least 64 bytes;
- Quake/Half-Life `PACK` (`.pak`), Doom `IWAD`/`PWAD` (`.wad`), and unencrypted
  Godot Engine `GDPC` v1/v2/v3 (`.pck`, respecting pack flags and rejecting
  encrypted directories or entries) entries of at least 64 bytes;
- ar members (static libraries) of at least 512 bytes, and Debian `.deb`
  package members (`debian-binary` first member -> `control.tar.*` and
  `data.tar.*`, D-0085) of at least 64 bytes, walking 60-byte member headers
  after `!<arch>\n` until one lacks its terminator or a decimal size within the
  input; the linker's tables (names starting with `/` and no digit) and short
  import descriptors (`00 00 FF FF`, version below 2) stay in the skeleton;
- RPM v3/v4 packages (`ED AB EE DB` 96-byte lead, 8-byte-aligned signature
  header section, immutable header section, and trailing compressed payload
  exposed as one piece of at least 64 bytes);
- complete JPEG (at least 512 bytes), PNG (256), and RIFF/WAVE (512) files
  inside PDF (`%PDF-`) and OLE/CFB v3 and v4 files (`.doc`, `.xls`, `.ppt`),
  found by their signature in the first 256 MiB and walked by their markers or
  chunks to their end; in an OLE file also stream parts of at least 512 bytes
  that lie in one piece and start with a zlib, gzip, or ZIP signature, found
  through its FAT and directory;
- sub-streams whose boundaries another transform reported, for example the
  separate streams that `deflate-rebuild`, `bzip2-rebuild`, `zstd-rebuild`,
  `lz4-rebuild`, `xz-rebuild`, `brotli-rebuild`, `snappy-rebuild`, or
  `lzma-rebuild` decompressed from one file (their data part lists where each
  stream's data begins).

Pieces never overlap and stay in input order; if the parameters would exceed
64 KiB, later pieces stay in the skeleton. During `create`, only pieces that
identification recommends a transformation for are separated, so a container
of plain data is stored exactly as before; ar members are the exception
(D-0072): they are separated so that a member identical to another stream,
typically the object file the library was built from, is stored once.

## brotli-rebuild (`0x008E`, version 1, pinned encoder)

Brotli stream reconstruction (D-0086). The original stream begins with one or
more back-to-back Brotli streams (RFC 7932 or Large Window Brotli) that
**reference brotli 1.2.1** reproduces byte for byte from their decompressed
data and stream settings. Version 1 binds brotli 1.2.1 (linked statically and
checked by a stored known-answer vector in `packer selftest`).

Inputs: exactly two: `0` residual (bytes outside rebuilt streams), `1`
concatenated decompressed data of all rebuilt streams in order.

Parameters:

```
varint count                 -- rebuilt streams, 1-4096, in order of position
count times:
  u8     quality             -- 0..11
  u8     lgwin               -- 10..24 when !(flags & 0x04), 10..30 when (flags & 0x04)
  u8     flags               -- bits 0..1: mode (0 GENERIC, 1 TEXT, 2 FONT; 3 is invalid)
                             -- bit 2 (0x04): Large Window Brotli (requires quality >= 3)
                             -- bit 3 (0x08): streamed 64 KiB chunks without SIZE_HINT
                             -- bits 4..7 must be 0
  varint data_size           -- bytes of input 1 this stream is compressed from
  varint gap                 -- residual bytes placed before this stream
  varint length              -- at least 1: bytes of the re-compressed stream
```

Limits (enforced on both encode and decode; exceeding the window budget
returns `limit_exceeded` on decode): cumulative window across all streams
`sum(2^lgwin) <= max(1 GiB, 64 * input_1_size)`. Parameter table `<= 65536`
bytes.

Decoding:

1. Start with empty output, residual position 0, and data position 0.
2. For each stream: validate `quality`, `lgwin`, `flags` (including `mode <= 2`,
   `(flags & 0xF0) == 0`, and `quality >= 3` when `flags & 0x04` is set), and
   check the cumulative window budget. Append `gap` residual bytes.
3. Encode the next `data_size` bytes of input 1 with brotli 1.2.1:
   - Special case: when `!(flags & 0x08)`, `data_size == 0`, `lgwin == 16`, and
     `!(flags & 0x04)`, emit the single byte `0x06` (matching
     `BrotliEncoderCompress` on empty input).
   - Otherwise create a fresh `BrotliEncoderState`, set `BROTLI_PARAM_QUALITY`,
     `BROTLI_PARAM_LGWIN`, `BROTLI_PARAM_MODE`, optional
     `BROTLI_PARAM_LARGE_WINDOW = 1` (if bit 2 is set), and (when bit 3 is
     clear) `BROTLI_PARAM_SIZE_HINT = min(data_size, 2^30)`. Call
     `BrotliEncoderCompressStream` feeding all input at once with
     `BROTLI_OPERATION_FINISH` (when bit 3 is clear), or in 64 KiB chunks using
     `BROTLI_OPERATION_PROCESS` and `BROTLI_OPERATION_FINISH` on the final
     chunk (when bit 3 is set).
   The emitted stream must have exact `length` bytes.
4. Require no unread parameter bytes, full consumption of input 1, and that
   appending the remaining residual produces exact `recorded_size` bytes.

Corruption conditions: part count != 2, `count` outside `1..4096`, reserved
flag bits set, invalid `quality`/`lgwin`/`mode` combination, `gap`/`data_size`
out of range, `length == 0`, re-encoded size != `length`, trailing parameter
bytes, unused input 1 bytes, or output size != `recorded_size`.

Encoder (informative): decodes back-to-back from offset 0 (`max_input = 512 MiB`),
skipping streams with `< 8` compressed bytes or `< 32` decompressed bytes, and
tries qualities `{11, 6, 9, 4, 5, 1, 0, 2, 3, 7, 8, 10}` across modes `{0, 1, 2}`
and one-shot / streamed modes at the header's exact `lgwin`.

## snappy-rebuild (`0x008F`, version 1, pinned encoder)

Snappy framed stream reconstruction (D-0086). Rebuilds Snappy framed streams
(`FF 06 00 00 "sNaPpY"` stream identifier followed by Castagnoli CRC-32C data
chunks `0x00` compressed and `0x01` uncompressed) anywhere in a stream that
**snappy 1.3.1** reproduces byte for byte at level 1 or level 2. Version 1
binds snappy 1.3.1 (checked by a stored known-answer vector in `packer selftest`).

Inputs: exactly two: `0` residual, `1` concatenated decompressed data.

Parameters:

```
varint count                 -- rebuilt streams, 1-4096, in order of position
count times:
  u8     flags               -- 0x01 / 0x02: uniform 64 KiB chunks at level 1 / 2,
                             --   emitting 0x00 when compressed_len < plain_len else 0x01
                             -- 0x41 / 0x42: uniform 64 KiB chunks at level 1 / 2, always 0x00
                             -- 0x80: explicit chunk table follows
  [varint chunk_count]       -- present iff flags == 0x80; 1..16384
  [chunk_count times:        -- present iff flags == 0x80:
    u8     mode              --   0 = uncompressed 0x01, 1 = level 1, 2 = level 2
    varint chunk_ulen]       --   0..65536 (sum must equal data_size)
  varint data_size           -- bytes of input 1 this stream is compressed from
  varint gap                 -- residual bytes placed before this stream
  varint length              -- at least 10: bytes of the re-compressed stream
```

Decoding:

1. For each stream: append `gap` residual bytes, then emit the 10-byte stream
   identifier `FF 06 00 00 73 4E 61 50 70 59`.
2. For each chunk of `plain` (`<= 65536` bytes) from the next `data_size` bytes
   of input 1, compute masked Castagnoli CRC-32C
   `mcrc = (((crc32c(plain) >> 15) | (crc32c(plain) << 17)) + 0xA282EAD8) mod 2^32`:
   - Under `flags == 0x80`, iterate the explicit `(mode, chunk_ulen)` table;
     mode `0` writes `0x01`, 24-bit LE `(4 + chunk_ulen)`, 32-bit LE `mcrc`,
     and `plain`; mode `1` or `2` compresses `plain` with
     `snappy::RawCompress(..., CompressionOptions{mode})` and writes `0x00`,
     24-bit LE `(4 + clen)`, 32-bit LE `mcrc`, and the compressed payload.
   - Under `flags` in `{0x01, 0x02, 0x41, 0x42}`, cut `data_size` into 64 KiB
     chunks (last chunk may be shorter), compress each with
     `CompressionOptions{flags & 0x0F}`, and emit a `0x00` chunk when
     `(flags & 0x40)` is set or `clen < slen`, else a `0x01` raw chunk.
3. Each stream must emit exact `length` bytes. Require no unread parameter
   bytes, full consumption of input 1, and exact `recorded_size` output.

Corruption conditions: part count != 2, `count` outside `1..4096`, invalid
`flags`, empty or `> 16384` explicit chunk table, `mode > 2`, `chunk_ulen > 65536`,
sum of `chunk_ulen != data_size`, `length < 10`, out-of-range gaps/sizes,
re-encoded size != `length`, trailing parameters, unused input 1, or output
size mismatch.

Encoder (informative): scans `FF 06 00 00 "sNaPpY"` anywhere in inputs up to
2 GiB (`>= 32` byte body), verifies every chunk's masked CRC-32C, tries levels
1 and 2 per compressed chunk, collapses to compact `0x01`/`0x02`/`0x41`/`0x42`
flags whenever uniform, and respects `kMaxParams = 65536`.

## lzma-rebuild (`0x0090`, version 1, pinned encoder)

LZMA1 stream reconstruction (D-0086) bound to **liblzma 5.8.4** (checked by a
stored known-answer vector in `packer selftest`). Rebuilds lzip v1 members
(`LZIP\x01`), standalone `LZMA_Alone` (`.lzma`) streams, and ZIP method 14
LZMA entries.

Inputs: exactly two: `0` residual, `1` concatenated decompressed data.

Parameters:

```
varint count                 -- rebuilt streams, 1-4096, in order of position
count times:
  u8     flavor              -- 0x00: lzip v1 member ("LZIP\x01" + ds_byte + LZMA1 EOPM + 20B trailer)
                             -- 0x01: LZMA_Alone unknown size (0xFF x 8) with EOPM
                             -- 0x02: LZMA_Alone explicit 64-bit size, no EOPM
                             -- 0x82: LZMA_Alone explicit 64-bit size, with EOPM
                             -- 0x03: ZIP method 14, no EOPM
                             -- 0x83: ZIP method 14, with EOPM
  u8     preset_code         -- bits 0..6: preset 0..9; bit 7: LZMA_PRESET_EXTREME
  if flavor == 0x00:
    u8   ds_byte             -- lzip dictionary code: bits = ds & 0x1F (12..28),
                             --   frac = (ds >> 5) & 7 (must be 0 if bits == 12),
                             --   dict = (1 << bits) - ((1 << bits) >> 4) * frac in [4096, 256 MiB]
  else:
    if (flavor & 0x7F) == 3:
      u8 ver_major           -- ZIP method-14 SDK major version byte
      u8 ver_minor           -- ZIP method-14 SDK minor version byte
    u8   props_byte          -- (pb * 5 + lp) * 9 + lc (< 225, lc + lp <= 4, pb <= 4)
    u32  dict_size           -- LE u32 in [4096, 256 MiB]
  varint data_size           -- bytes of input 1 this stream is compressed from
  varint gap                 -- residual bytes placed before this stream
  varint length              -- at least 1: bytes of the re-compressed stream
```

Limits (enforced identically on encode and decode; exceeding either returns
`limit_exceeded` on decode):

- Per-stream encoder memory (`lzma_raw_encoder_memusage`): `<= 768 MiB`.
- Cumulative effective dictionary across all streams in one record:
  `sum(eff_dict) <= max(512 MiB, 16 * input_1_size)`.

Decoding: for each stream, append `gap` residual bytes, initialize
`lzma_lzma_preset(&opt, (preset_code & 0x7F) | ((preset_code & 0x80) ? LZMA_PRESET_EXTREME : 0))`,
and stream the next `data_size` bytes of input 1 in `2^30`-byte pieces
(`LZMA_RUN`, then `LZMA_FINISH`):

- **lzip (`flavor == 0x00`):** set `opt.dict_size = decode_lzip_ds(ds_byte)`,
  `opt.lc = 3`, `opt.lp = 0`, `opt.pb = 2`, filter `LZMA_FILTER_LZMA1`. Emit
  the 6-byte header `"LZIP\x01" || ds_byte`, the raw LZMA1 payload from
  `lzma_raw_encoder`, and the 20-byte lzip trailer: LE `u32` CRC-32 of
  `data` (`lzma_crc32`), LE `u64` `data_size`, LE `u64` total member size
  (`6 + comp_written + 20`).
- **LZMA_Alone (`base_f` `1` or `2`) and ZIP method 14 (`base_f == 3`):**
  decode `(lc, lp, pb)` from `props_byte`, set `opt.dict_size = dict_size`, set
  `opt.ext_flags = (base_f == 1 || (flavor & 0x80)) ? LZMA_LZMA1EXT_ALLOW_EOPM : 0`,
  and use filter `LZMA_FILTER_LZMA1EXT`.
  - For `base_f` `1` or `2`: emit the 13-byte header
    `props_byte || le32(dict_size) || le64(base_f == 1 ? 0xFFFFFFFFFFFFFFFF : data_size)`
    followed by the `lzma_raw_encoder` payload.
  - For `base_f == 3`: emit the 9-byte header
    `[ver_major, ver_minor, 5, 0, props_byte] || le32(dict_size)` followed by
    the `lzma_raw_encoder` payload.

Each stream must emit exact `length` bytes. Require no unread parameter bytes,
full consumption of input 1, and exact `recorded_size` output.

Corruption conditions: part count != 2, `count` outside `1..4096`, invalid
`flavor` (including `0x81`), `preset_code & 0x7F > 9`, invalid `ds_byte` or
`props_byte`, `dict_size` outside `[4096, 256 MiB]`, `length == 0`, out-of-range
gaps/sizes, re-encoded size != `length`, trailing parameters, unused input 1,
or output size mismatch.

Encoder (informative): searches ZIP method 14 entries via EOCD/CD, then
`LZIP\x01` members anywhere outside covered ranges, then standalone `.lzma`
at offset 0 (inputs up to 2 GiB, `body >= 18`, `unpacked > body`, decoder
capped at 256 MiB), trying presets `{6, 9, 6e, 9e, 0..5, 7, 8, 0e..5e, 7e, 8e}`
with the last matched preset first.

## image-filter (`0x0091`, version 2, public)

Lossless spatial decorrelation and pixel coding for uncompressed 8-bit and
16-bit raster images (BMP 8/24/32-bit, Truevision TGA v1/v2 8/24/32-bit,
Netpbm binary PGM `P5` and PPM `P6` 8-bit and 16-bit, plus hinted raw pixel
buffers exposed by `webp-rebuild` and `jxl-rebuild`; D-0086, D-0087). Stores
public formats and binds no encoder version.

Inputs: exactly two: `0` skeleton (the bytes before `data_offset`, then the
`row_pad` alignment padding bytes at the end of every row in top-to-bottom
order, then any bytes after `data_offset + height * (row_bytes + row_pad)`),
and `1` coded pixel payload.

Parameters:

```
varint data_offset           -- byte offset of the first pixel row in the original file
varint width                 -- 1..65536
varint height                -- 1..65536
u8     channels              -- 1..4 (v1 forbids 2)
u8     row_pad               -- 0..3 per-row alignment padding bytes
u8     predictor             -- 1..2 (v1) or 1..6 (v2):
                             --   1: 8-bit 2D MED (LOCO-I) + green subtraction (channels 1, 3, 4)
                             --   2: 8-bit lossless ISO/IEC 14495-1 JPEG-LS (channels 1, 3)
                             --   3 (v2): 8-bit lossless RFC 9649 WebP VP8L (channels 3, 4; W, H <= 16383)
                             --   4 (v2): 8-bit lossless ISO/IEC 18181 JPEG XL Modular (channels 1..4)
                             --   5 (v2): 16-bit LE lossless JPEG XL Modular (channels 1..4)
                             --   6 (v2): 16-bit BE lossless JPEG XL Modular (channels 1..4)
```

Decoding:

1. Validate `width`, `height`, `channels`, `row_pad`, and `predictor` against
   method version and geometry constraints. Let `bps = (predictor == 5 ||
   predictor == 6) ? 2 : 1`, `row_bytes = width * channels * bps`,
   `stride = row_bytes + row_pad`, `pix_bytes = row_bytes * height`, and
   `span_bytes = stride * height`. Verify `data_offset + span_bytes <= recorded_size`
   and `input_0_size == recorded_size - pix_bytes`.
2. Decode `pix_bytes` of raw pixels from input 1:
   - **Predictor 1:** require `input_1_size == pix_bytes`. Undo per-row 2D MED
     + green subtraction from row 0 to `height - 1`: for each pixel byte
     `i` in the row, let `g = e[i - (i % channels) + 1]` when `channels >= 3`
     and `(i % channels)` is `0` or `2` (else `0`), and set
     `p[i] = (e[i] + g + med(a, b, c)) mod 256` where `a`, `b`, `c` are the
     reconstructed left, upper, and upper-left bytes of the same channel (0
     outside the image).
   - **Predictor 2:** verify input 1 starts with SOI (`FF D8`) and ends at EOI
     (`FF D9`) with no trailing bytes; decode lossless JPEG-LS (NEAR 0, 8-bit,
     matching `width`/`height`/`channels`, line interleave for 3 channels / none
     for 1 channel, no HP color transform); for 3 channels undo centered green
     subtraction `(c0 + c1 - 128) mod 256`, `(c2 + c1 - 128) mod 256`.
   - **Predictor 3:** verify RIFF `WEBP` header and `riff_size + 8 == input_1_size`
     (no trailing bytes), single-frame lossless `VP8L`, matching geometry, and
     decode RGB (3 ch) or RGBA (4 ch).
   - **Predictors 4, 5, 6:** decode single-frame non-animated lossless JPEG XL
     under a bounded allocator (`clamp(8 * pix_bytes + 64 MiB, 64 MiB, 1 GiB)`)
     matching `width`, `height`, `depth` (8 or 16), color/alpha channels, and
     endianness (LE for 5, BE for 6), rejecting any trailing input bytes.
3. Reassemble the output of `recorded_size` bytes: copy `data_offset` prefix
   bytes from input 0, then for each row copy `row_bytes` from `pixels` and
   `row_pad` padding bytes from input 0, then copy the remaining suffix bytes
   from input 0.

Corruption conditions: part count != 2, trailing parameter bytes, invalid
dimensions/channels/`row_pad`/predictor or version/predictor mismatch, geometry
overflow, `skeleton.size != recorded_size - pix_bytes`, codec decode error,
trailing bytes after JPEG-LS/WebP/JXL, or pixel buffer size mismatch.

Encoder (informative): accepts inputs up to 256 MiB with `pix_bytes >= 512`.
For 16-bit rasters (`<= 32 MiB`), tries JXL Modular effort 7 against fast
LZMA2. For 8-bit rasters, samples up to 16 row bands (`<= 4 MiB`), compares
raw vs MED+green under zlib level 1, and (when `pix_bytes <= 32 MiB`) samples
JPEG-LS, WebP VP8L preset 4, and JXL Modular effort 5; when the best pixel
coder beats both deflate and fast LZMA2 by at least 20% (or strictly beats both
for hinted rasters), encodes the full image (JXL effort 7, WebP preset 6, or
JPEG-LS), verifies pixel identity, and marks parts terminal.

## jpeg-jxl (`0x0083`, version 1, public)

Lossless JPEG bitstream transcoding and exact reconstruction via ISO/IEC 18181
JPEG XL (D-0087; resolves `L-016`). Forward transcodes a Huffman-coded JPEG
into an ISO/IEC 18181 JPEG XL container holding the DCT coefficients and the
standardized `jBRD` JPEG bitstream reconstruction box; inverse reconstructs the
exact original JPEG byte stream. Because ISO/IEC 18181 is a ratified public
standard with independent decoders, `stable_public_format = true` and
preservation profiles may enable it.

Inputs: exactly one, the ISO/IEC 18181 JPEG XL container (`>= 12` bytes).
Parameters: none (zero bytes; any parameter byte is corruption).

Limits: recorded size `1..256 MiB`, coefficient memory
`ceil(xsize / 8) * ceil(ysize / 8) * num_color_channels * 130 <= 512 MiB`
(`limit_exceeded` if exceeded), and bounded decoder allocator `768 MiB`
(`limit_exceeded` if exceeded).

Decoding: run libjxl `JxlDecoder` under a 768 MiB `CappedAllocator`, subscribing
to `JXL_DEC_BASIC_INFO`, `JXL_DEC_JPEG_RECONSTRUCTION`, and `JXL_DEC_FULL_IMAGE`.
On `JXL_DEC_BASIC_INFO`, reject `xsize`/`ysize` outside `1..65535`, animated
streams, `num_color_channels` outside `1..4`, coefficient memory `> 512 MiB`
(`limit_exceeded`), or `blocks > 8 * recorded_size` (*corrupt*). On
`JXL_DEC_JPEG_RECONSTRUCTION` (at most once), bind an output buffer of
`recorded_size + 1` bytes so overflow triggers `JXL_DEC_JPEG_NEED_MORE_OUTPUT`
(*corrupt*). After `JXL_DEC_SUCCESS`, require both reconstruction and full-image
events, exact `written == recorded_size`, and zero unread input bytes
(`JxlDecoderReleaseInput == 0`).

Corruption conditions: part count != 1, non-empty params, `recorded_size == 0`
or `> 256 MiB`, container `< 12` bytes, missing/duplicate `jBRD` box, invalid
geometry, `blocks > 8 * recorded_size`, output size mismatch, trailing bytes,
or decoder error.

Encoder (informative): parses the first JPEG SOF segment before any scan, checks
the same aligned upper-bound coefficient memory (`max(mcu_blocks, full_blocks) * 130 <= 512 MiB`)
and `blocks <= 8 * input_size` so forward never emits a stream inverse refuses,
encodes with `JxlEncoderUseContainer(true)`, `JxlEncoderStoreJPEGMetadata(true)`,
effort 7, Brotli effort 9, compressed boxes enabled, and keeps the result only
when strictly smaller than the JPEG.

## webp-rebuild (`0x0092`, version 1, pinned encoder)

Lossless WebP (`VP8L`, RFC 9649) stream reconstruction bound to **libwebp
1.6.0** (D-0087; checked by a stored known-answer vector in `packer selftest`).
Reconstructs simple `RIFF WEBP VP8L` files and extended `VP8X` containers
carrying `ICCP`/`EXIF`/`XMP ` metadata chunks around a single non-animated
lossless `VP8L` chunk.

Inputs: exactly two: `0` RIFF/metadata skeleton (the original file with the
`VP8L` chunk payload and its optional odd-length pad byte removed), and `1`
decoded `width x height x 4` RGBA pixel buffer.

Parameters:

```
varint vp8l_offset           -- >= 20: byte offset of the VP8L payload in the original file
varint vp8l_size             -- exact VP8L chunk payload length (excluding RIFF pad byte)
varint width                 -- 1..16383
varint height                -- 1..16383
u8     preset                -- 0..9: WebPConfigLosslessPreset(cfg, preset)
                             -- 10:   WebPConfigInit defaults (lossless=1, method=4, quality=75)
u8     flags                 -- bit 0 (0x01): exact = 1 (preserve RGB under alpha == 0)
                             -- bit 1 (0x02): odd-length RIFF pad byte present
                             -- bits 2..7 must be 0
[u8    pad_byte]             -- present iff (flags & 0x02) is set
```

Limits: `recorded_size` in `20..128 MiB`; `width * height * 4 <= 128 MiB`.

Decoding: validate parameters (`preset <= 10`, `(flags & ~3) == 0`,
`width`/`height` in `1..16383`), verify `input_1_size == width * height * 4`,
`vp8l_offset >= 20`, `vp8l_offset + vp8l_size + has_pad <= recorded_size`, and
`input_0_size == recorded_size - (vp8l_size + has_pad)`. Re-encode input 1
with pinned libwebp 1.6.0 (`WebPConfigInit`, `WebPConfigLosslessPreset(preset)`
for `0..9`, `lossless = 1`, `exact = flags & 1`, `thread_level = 0`,
`WebPPictureImportRGBA`, `WebPEncode`), extract the `VP8L` chunk payload, and
require its length to equal `vp8l_size`. Assemble the output as
`skeleton[0..vp8l_offset) || vp8l_payload || [pad_byte] || skeleton[vp8l_offset..]`
and verify length equals `recorded_size`.

Corruption conditions: part count != 2, `recorded_size` outside `20..128 MiB`,
invalid preset/flags/dimensions, pixel buffer size mismatch, invalid offset or
skeleton length, trailing parameter bytes, or re-encoded VP8L size mismatch.

Encoder (informative): accepts simple or `VP8X` single-frame non-animated
lossless WebP (`<= 128 MiB`, only `VP8X`/`VP8L`/`ICCP`/`EXIF`/`XMP ` chunks),
decodes RGBA, searches presets `{6, 10, 4, 5, 3, 2, 1, 0, 7, 8, 9}` and exact
alpha `{false, true}` (skipping impossible exact combinations), and emits a
raster hint on part 1 for `image-filter` v2.

## jxl-rebuild (`0x0093`, version 1, pinned encoder)

Lossless JPEG XL Modular stream reconstruction bound to **libjxl 0.13.0**
(D-0087; checked by a stored known-answer vector in `packer selftest`).
Reconstructs bare `FF 0A` codestreams and ISOBMFF `JXL ` containers carrying
metadata boxes around a single `jxlc` codestream box (excluding `jBRD`/`jxlp`
containers) for 8-bit and 16-bit 1–4 channel sRGB/grayscale images.

Inputs: exactly two: `0` container skeleton (empty for bare codestreams, or
the ISOBMFF container bytes before and after the `jxlc` payload), and `1`
decoded little-endian pixel buffer (`width x height x channels x (depth / 8)`).

Parameters:

```
varint cs_offset             -- byte offset of the bare codestream in the original file
varint cs_size               -- >= 2: exact codestream length in bytes
varint width                 -- 1..16384
varint height                -- 1..16384
u8     channels              -- 1..4 (1 gray, 2 gray+alpha, 3 RGB, 4 RGBA)
u8     depth                 -- 8 or 16
u8     effort                -- 1..7 (JXL_ENC_FRAME_SETTING_EFFORT)
```

Limits: `recorded_size` in `2..128 MiB`;
`width * height * channels * (depth / 8) <= 128 MiB`.

Decoding: validate parameters (`width`/`height` in `1..16384`, `channels` in
`1..4`, `depth` 8 or 16, `effort` in `1..7`, `cs_size >= 2`), verify
`input_1_size == width * height * channels * (depth / 8)`,
`cs_offset + cs_size <= recorded_size`, and
`input_0_size == recorded_size - cs_size`. Re-encode input 1 with pinned
libjxl 0.13.0 (`JxlEncoderUseContainer(false)`, `uses_original_profile = true`,
sRGB grayscale or RGB color encoding, `JxlEncoderSetFrameLossless(true)`,
`JXL_ENC_FRAME_SETTING_EFFORT = effort`, little-endian `UINT8`/`UINT16` pixel
format), extract the bare codestream, and require its length to equal `cs_size`.
Assemble the output as `skeleton[0..cs_offset) || codestream || skeleton[cs_offset..]`
and verify length equals `recorded_size`.

Corruption conditions: part count != 2, `recorded_size` outside `2..128 MiB`,
invalid dimensions/channels/depth/effort, pixel buffer size mismatch, invalid
offset/`cs_size`/skeleton length, trailing parameter bytes, or re-encoded
codestream size mismatch.

Encoder (informative): accepts bare `FF 0A` or single-`jxlc` ISOBMFF containers
(`<= 128 MiB`), decodes non-animated identity-orientation sRGB/grayscale
8/16-bit images with unpremultiplied alpha, searches efforts
`{7, 3, 1, 2, 4, 5, 6}`, and emits a raster hint on part 1 for `image-filter`
v2 whenever `matched_effort < 7`.

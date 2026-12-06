# Method bitstreams and parameters (format 1.0)

This file specifies, for every method a 1.0 writer can emit, the exact
payload of a block stage and the meaning of its parameters. Identifiers and
the stored-parameter encoding are defined in [format-v1.md](format-v1.md)
Section 6. Parameter tables list the schema in index order; the index is the
value written in the stored-parameter record, and only parameters marked
*stored* may appear there. The tables match `packer codecs --json` for this
build.

Common rules for every codec:

- The decoder is given the payload and the exact raw size recorded in the
  block descriptor. Output shorter or longer than that size, bytes after the
  end of the coded stream, and a stream that ends early are all corruption.
- A codec never reads dictionary or delta-base streams unless its section
  says so. A block that lists dependencies for a codec without dictionary
  support is corrupt. The codecs with dictionary support (`zstd`, `lz4`,
  `brotli`) read
  exactly one dependency and only as the block's only stage: a block whose
  dependencies are not one, or that has a filter stage, is corrupt.
- `decode_memory` in the block descriptor is the value the encoder computed
  with the formula given below (bytes; `raw` is the block's raw size). The
  formulas include the output buffer. A decoder checks the coded stream's
  own declared resource needs (window, dictionary, model size) against the
  stored parameters *before* allocating, and fails rather than exceeding them.
- Encoders run single-threaded per block (parallelism is across blocks), so
  a payload depends only on the input and the parameters.

## store (`0x0000`, version 1)

Payload: the raw bytes, unchanged. No parameters. `decode_memory = raw`.

## zstd (`0x0001`, version 1)

Payload: exactly one Zstandard frame (RFC 8878) with the frame content size
field present, no content checksum, and no dictionary ID. A decoder rejects
a frame whose declared content size differs from the raw size. When the block lists one dependency, its bytes are a
raw-content prefix (`ZSTD_CCtx_refPrefix`), and the decoder must supply the
same prefix.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | -7..22 | 3 | yes |
| 1 | `window_log` | 0..31 (0 = from level and block size; otherwise 10..31) | 0 | yes |
| 2 | `long` | 0..1 | 0 | yes |

`level` and `long` are diagnostic. `window_log` bounds the frame window; the
decoder limits the window to `window_log` (or 31 when 0).
`decode_memory = min(window, max(raw, 1)) + 256 KiB`, where `window` is
`2^window_log`, or `raw` when `window_log` is 0.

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

## deflate (`0x0005`, version 1)

Payload: one raw DEFLATE stream (RFC 1951, no zlib or gzip wrapper). The
decoder must consume the whole payload and produce exactly the raw size.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `level` | 0..12 (libdeflate levels; 10..12 use optimal parsing) | 6 | yes |

`level` is diagnostic. `decode_memory = raw + 64 KiB`.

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

## snappy (`0x0006`, version 1)

Payload: raw Snappy format (varint uncompressed length, then elements). The
encoded length must equal the raw size. No parameters.
`decode_memory = raw + 4096`.

## brotli (`0x0003`, version 1)

Payload: one Brotli stream (RFC 7932 for `lgwin <= 24`, or Large Window Brotli
with `BROTLI_PARAM_LARGE_WINDOW = 1` when `lgwin > 24` and `quality >= 3`). Let
`w = max(min(lgwin, 24), 18)` when `quality <= 1`, `min(lgwin, 24)` when
`quality == 2`, and `lgwin` otherwise. The stream header's WBITS must not
exceed `w`, and a Large Window header (`0x11` + 6-bit WBITS) is permitted only
when `w > 24`. When the block lists one dependency, its bytes (up to `2^30 - 1`
bytes) are attached as a raw dictionary (`BrotliEncoderPrepareDictionary` with
`BROTLI_SHARED_DICTIONARY_RAW` / `BrotliDecoderAttachDictionary`; the encoder
raises internal quality to at least 5 when a dictionary is attached so Brotli's
dictionary hashers run).

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `quality` | 0..11 | 9 | yes |
| 1 | `lgwin` | 10..30 | 22 | yes |
| 2 | `mode` | 0..2 (0 = generic, 1 = text, 2 = font) | 0 | yes |

`quality` and `mode` are diagnostic apart from their effect on `w`.
`decode_memory = raw + 1.5 x 2^w + 4 MiB` (covering `BrotliEnsureRingBuffer`'s peak when growing from `2^(w-1)` to `2^w` across meta-blocks).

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

`preset`, `extreme`, and `dict_log` determine `d`. `encoder` records which
encoder wrote the stream; both write the format above and a decoder ignores
it (D-0066).
`decode_memory = raw + 1.5 d + 256 KiB`.

## bzip2 (`0x0008`, version 1)

Payload: one complete `.bz2` stream (`BZh` followed by the block-size digit,
then blocks and the stream trailer). The digit must not exceed `block_size`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `block_size` | 1..9 (x 100,000 bytes) | 9 | yes |
| 1 | `work_factor` | 0..250 (0 = library default 30) | 0 | no |

`decode_memory = raw + 192 KiB + 400,000 x block_size`.

## bsc (`0x0007`, version 1)

Payload: one libbsc block in the block format of libbsc 3.3.12 and 3.4.1
(the two read each other's blocks; D-0055) with no optional features
(no multithreading, no fast mode, no CUDA): a 28-byte header holding the block
length, data length, and Adler-32 checksums, then the coded data. The header's
block length must equal the payload size and its data length the raw size. An
empty block is an empty payload.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `sorter` | 0..4 (0 = BWT, 1 = ST3, 2 = ST4, 3 = ST5, 4 = ST6) | 0 | yes |
| 1 | `coder` | 0..2 (0 = QLFC static, 1 = QLFC adaptive, 2 = QLFC fast) | 0 | yes |
| 2 | `lzp_hash` | 0..28 (0 = LZP disabled; otherwise 10..28) | 15 | yes |
| 3 | `lzp_min_len` | 4..255 (ignored when LZP is disabled) | 72 | yes |

The block header records what the decoder needs; the stored values are
diagnostic and determine `decode_memory = 7 raw + L + 1 MiB`, where `L` is
`4 x 2^lzp_hash`, or 0 when LZP is disabled. ST7 and ST8 are not offered
because libbsc implements them only in its CUDA build. libbsc does not
promise a frozen block format, so bsc is excluded from the Archive
Preservation profile.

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

## zpaq (`0x000A`, version 1)

Payload: exactly one ZPAQ level-2 block (ZPAQ specification 2.06), starting
at offset 0 with the 13-byte locator tag and `zPQ`, holding one segment and
no SHA-1. The block carries its model (ZPAQL), so any ZPAQ decoder reads it.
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

- The block's COMP/HCOMP header must be byte-identical to the header the model
  string for `level` and `a` produces. This is checked before decoding.
- Its PCOMP (postprocessor) must be identical to that model's PCOMP. This is
  checked after the PCOMP is loaded and before it processes any data.
- The model may decode at most `2 raw + 64 KiB` bytes before postprocessing.
- The model memory the block declares must not exceed `M(level, b)`:
  `3 b + 8 MiB` for levels 1-2, `6 b + 16 MiB` for level 3, `10 b + 64 MiB`
  for level 4, and `16 b + 256 MiB` for level 5.

`decode_memory = raw + M(level, b)`.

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
end-of-stream magic must be the last payload bytes. The raw size is at most
2^32 - 2 bytes. No parameters.

`decode_memory = raw + 64 KiB` (lzfse 1.0's decoder state is 47368 bytes on
x64). LZFSE has no published specification; Apple's library is its
reference, so lzfse is excluded from the Archive Preservation profile.

## kanzi (`0x000F`, version 1)

Payload: one Kanzi stream, bitstream version 7, as kanzi-cpp 2.6.0's
`CompressedOutputStream` writes it with no block checksums and with the data
size in the header. The header, most significant bit first: the type
`0x4B414E5A` ("KANZ", 32 bits), the version 7 (4 bits), the block checksum
size 0 (2), the entropy coder (5), the transform chain (48: eight 6-bit
transform types), the Kanzi block size divided by 16 (28), the size width `w`
(2), the raw size (`16 w` bits, absent when the raw size is 0), 15 zero bits,
and a 24-bit header checksum. Kanzi blocks of at most the Kanzi block size
follow, then an empty block. The stream is defined by the kanzi-cpp
implementation (Kanzi's Java and Go ports read it); Kanzi changes its
bitstream between releases (2.5.3 wrote version 6), so kanzi is excluded
from the Archive Preservation profile.

The transforms and entropy coder are those of Kanzi's compression level:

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

The Kanzi block size is `B = min(K, max(1024, raw rounded up to a multiple
of 16))`, where `K` is `block_mib` MiB, or the level's default when
`block_mib` is 0. The encoder may use several Kanzi jobs; the stream does not
depend on their number.

Decoding rules: before Kanzi reads the stream, the decoder requires version
7, no block checksums, the entropy coder and transform chain of `level`,
block size `B`, and a declared size equal to the raw size; anything else is
corrupt, so a payload cannot select larger models or blocks than the stored
parameters. Kanzi then checks the header checksum and decodes the blocks one
after the other. The stream must produce exactly the raw size, and the empty
block must end at the last payload byte.

`decode_memory = raw + 7 B + 16 MiB`, plus for levels 8 and 9 the TPAQ models
`x S(B) + 4 x min(2^24, 16 B) + 76 x 2^16 + 2^24 + 2^16 + min(B, 64 MiB)`,
with `x = 1` at level 8 and 4 at level 9, and `S(B)` = 2^22 for `B` under
1 MiB, 2^24 under 4 MiB, 2^26 under 16 MiB, 2^27 under 64 MiB, and 2^28
otherwise.

## lzma (`0x0010`, version 1)

Payload: 5 LZMA1 property bytes — 1 byte `(pb * 5 + lp) * 9 + lc` (`lc + lp <= 4`,
`pb <= 4`) followed by the 32-bit little-endian dictionary size `d` — and one
raw LZMA1 stream terminated by its end-of-payload marker (EOPM). The dictionary
actually used is `d = min(D, bit_ceil(max(raw, 4096)))`, where `D` is
`2^dict_log` when `dict_log` is non-zero and the preset's dictionary size
otherwise; a decoder rejects property bytes declaring `lc + lp > 4`, `pb > 4`,
or a dictionary above `1.5 d + 4096`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `preset` | 0..9 | 6 | yes |
| 1 | `extreme` | 0..1 | 0 | yes |
| 2 | `dict_log` | 0..30 (0 = from preset; otherwise 12..30) | 0 | yes |
| 3 | `lc` | 0..4 (`lc + lp <= 4`) | 3 | yes |
| 4 | `lp` | 0..4 (`lc + lp <= 4`) | 0 | yes |
| 5 | `pb` | 0..4 | 2 | yes |
| 6 | `match_finder` | 0..5 | 0 | no |
| 7 | `depth` | 0..1000 | 0 | no |
| 8 | `nice_len` | 0..273 | 0 | no |
| 9 | `encoder` | 0..1 (0 = liblzma, 1 = 7-Zip LZMA SDK) | 0 | yes |

`decode_memory = raw + d + 256 KiB`.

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
`fast.Filters.BranchConvertersAgreeWithXz` compares the x86, ARM64, and
RISC-V converters with xz 5.8.1). The others are specified completely here;
`fast.Filters.KnownAnswers` and the self-test vectors pin their output.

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

## bcj-x86, bcj-arm, bcj-armthumb, bcj-arm64, bcj-riscv (`0x0043`-`0x0047`, version 1, public)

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

`out[i] = in[i] ^ in[i - stride]` (bytes before the start count as 0). Decoding
XORs with `out[i - stride]`.

| # | Key | Range | Default | Stored |
|---|---|---|---|---|
| 0 | `stride` | 1..256 | 4 | yes |

## int-delta (`0x004B`, version 1)

Reads `n = floor(size / width)` little-endian unsigned integers of `width`
bytes (`v[-1] = 0`) and writes `v[i] - v[i - 1]` modulo `2^(8 * width)`
little-endian; trailing `size mod width` bytes are copied unchanged.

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

## deflate-rebuild (`0x0080`, version 2, pinned encoder)

DEFLATE reconstruction. The original stream contains DEFLATE data (gzip
members, ZIP entries, PNG image data, zlib streams) that one of the three
pinned encoders — **zlib 1.3.1** (levels 1–9, strategies 0–4), **libdeflate
1.24** (levels 1–12), or **Zopfli 1.0.3** (5 or 15 iterations, bounded to
`<= 64 KiB` bodies) — reproduces byte for byte. Version 1 streams carry only
zlib 1.3.1 entries (`strategy` `0..4`); version 2 extends `strategy` bit 4
(`0x10`, `libdeflate`, `level` `1..12`, `mem_level = 15`, `window_bits = 15`)
and `0x20` (`zopfli`, `level` = iterations `1..15`, `mem_level = 15`,
`window_bits = 15`, `inflated_size <= 64 KiB`). Decoders of version 2 decode
both version 1 and version 2.

Inputs: exactly two.

| Input | Content |
|---|---|
| 0 residual | the original bytes outside the rebuilt DEFLATE bodies, in order |
| 1 inflated | the decompressed data of every rebuilt body, concatenated in table order |

Parameters (`varint` as in format-v1.md):

```
varint count                 -- rebuilt DEFLATE bodies, 1-4096, in order of position
count times:
  u8     level               -- 1-9
  u8     mem_level           -- 1-9
  u8     window_bits         -- 9-15 (raw DEFLATE: deflateInit2 windowBits = -window_bits)
  u8     strategy            -- 0 default, 1 filtered, 2 Huffman only, 3 RLE, 4 fixed
  varint inflated_size       -- bytes of input 1 this body is encoded from
  varint segments            -- 1-65536
  segments times:
    varint gap               -- residual bytes placed before this segment
    varint length            -- at least 1: bytes of the re-encoded body placed here
```

The parameter record is at most 65536 bytes (format-v1.md), which the
encoder respects by bounding the table at 24 + 20 x segments bytes per body.

Decoding:

1. Start with empty output, residual position 0, and inflated position 0.
2. For each body in table order: encode the next `inflated_size` bytes of
   input 1 with zlib 1.3.1, `deflateInit2(level, Z_DEFLATED, -window_bits,
   mem_level, strategy)`, the input supplied in pieces of 2^30 bytes with
   `Z_NO_FLUSH` and the last piece with `Z_FINISH` (one call for inputs
   below 1 GiB). The encoded length must equal the sum of the segment
   lengths. For each segment, append `gap` residual bytes, then the next
   `length` bytes of the encoded body.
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
  the candidate settings until one reproduces it: levels 1-9 ordered by the
  zlib header's FLEVEL or the gzip XFL hint, memLevel 8 then 9, the default
  strategy and (at levels 4-9) filtered, and the last matching setting first.
  A candidate is abandoned at the first differing 16 KiB of output.
- Bodies under 64 bytes, bodies that do not shrink when inflated, and bodies
  that no setting reproduces are left in the residual. A stream with no
  reproducible body is stored without the transform.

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
uses the library default (30).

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
pbzip2's multi-stream files are a sequence of libbzip2 streams and are
rebuilt stream by stream; the data part then lists where each stream's data
begins, so container-split can separate them.

## zstd-rebuild (`0x008B`, version 2, pinned encoder)

Zstandard frame reconstruction (D-0085, D-0086). The original stream contains
dictionary-free Zstandard frames (RFC 8878 magic `0xFD2FB528`) that zstd
1.6.0 reproduces byte for byte from the decompressed content, compression
level, frame header flags, and (in version 2) custom `windowLog` (`10..29`) and
long-distance matching (`LDM`).

Version 1 and version 2 bind **zstd 1.6.0** (pinned encoder, [compatibility.md](compatibility.md)), linked statically and
checked by stored known-answer vectors in `packer selftest`. In version 2,
`flags` adds bit 3 (`0x08`: custom `u8 window_log` in `10..29` follows `flags`)
and bit 4 (`0x10`: `ZSTD_c_enableLongDistanceMatching = 1`).

Inputs: `0` residual, `1` concatenated decompressed data. Parameters:

```
varint count                 -- rebuilt frames, 1-4096, in order of position
count times:
  u8     level               -- 1-22
  u8     flags               -- bit 0: XXH64 content checksum; bit 1: content size in header;
                             -- bit 2: single-pass pledged size (valid only when bit 1 is set)
  varint data_size           -- bytes of input 1 this frame is compressed from
  varint gap                 -- residual bytes placed before this frame
  varint length              -- at least 1: bytes of the re-compressed frame
```

Decoding: for each frame, append `gap` residual bytes, then encode the next
`data_size` bytes of input 1 with a fresh single-threaded `ZSTD_CCtx` at
`ZSTD_c_compressionLevel = level`, `ZSTD_c_contentSizeFlag = (flags >> 1) & 1`,
`ZSTD_c_checksumFlag = flags & 1`, calling `ZSTD_CCtx_setPledgedSrcSize` and a
single `ZSTD_e_end` call when `flags & 4` is set, or streaming in 64 KiB
`ZSTD_e_continue` chunks followed by `ZSTD_e_end` otherwise; the frame must
have `length` bytes. Append the remaining residual and verify exact output size
and consumption of all input 1 bytes.

## lz4-rebuild (`0x008C`, version 1, pinned encoder)

LZ4 frame reconstruction (D-0085). The original stream contains dictionary-free
LZ4 v1 frames (`0x184D2204`) that lz4 1.10.0 (`LZ4_compress_fast_continue` /
`LZ4_compress_HC_continue`) reproduces byte for byte.

Version 1 means **lz4 1.10.0** (pinned encoder, [compatibility.md](compatibility.md)), linked statically and checked by
a stored known-answer vector in `packer selftest`.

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

Decoding: for each frame, append `gap` residual bytes; write the 4-byte magic,
`flg`, `bd`, optional 8-byte little-endian `data_size` (`flg & 0x08`), and the
header descriptor byte `(xxh32(header_fields, 0) >> 8) & 0xFF`; split the next
`data_size` bytes of input 1 into blocks of the maximum size `bd` selects,
encoding each independently or with up to 64 KiB of linked history
(`!(flg & 0x20)`), falling back to an uncompressed block (`0x80000000 | n`)
when the compressed block is not strictly smaller than `n`, and appending an
XXH32 block checksum when `flg & 0x10`; write the 4-byte `0` EndMark and
optional XXH32 content checksum (`flg & 0x04`). Each frame must equal `length`
bytes, all of input 1 must be consumed, and the output must match the recorded
size.

## xz-rebuild (`0x008D`, version 2, pinned encoder)

XZ stream reconstruction (D-0085, D-0086). The original stream contains `.xz`
streams (`FD 37 7A 58 5A 00`) that liblzma 5.8.4 reproduces byte for byte.
Version 1 covers `lzma_easy_encoder` presets `0..9` and `0e..9e`; version 2
adds `check` bit 6 (`0x40`: single-call `lzma_stream_buffer_encode` writing
Compressed/Uncompressed Size in the Block Header, `data_size <= 64 MiB`) and
bit 7 (`0x80`: explicit filter chain `u8 prefilter` — `0` none, `0x03` Delta
followed by `u8 dist_minus_1`, or `0x04..0x0B` BCJ filter ID — plus `u32 LE
dict_size` in `[4096, 256 MiB]`).

Inputs: `0` residual, `1` concatenated decompressed data. Parameters:

```
varint count                 -- rebuilt streams, 1-4096, in order of position
count times:
  u8     preset_code         -- bits 0..6: preset 0-9; bit 7: LZMA_PRESET_EXTREME
  u8     check               -- 0 NONE, 1 CRC32, 4 CRC64, 10 SHA256
  varint data_size           -- bytes of input 1 this stream is compressed from
  varint gap                 -- residual bytes placed before this stream
  varint length              -- at least 1: bytes of the re-compressed stream
```

Decoding: for each stream, append `gap` residual bytes, initialize
`lzma_easy_encoder` with `(preset_code & 0x7F) | ((preset_code & 0x80) ? LZMA_PRESET_EXTREME : 0)`
and `check`, supply `data_size` bytes of input 1 in pieces of 2^30 bytes with
`LZMA_RUN` and finish with `LZMA_FINISH`, requiring exact `length` output
bytes; append the remaining residual and verify exact output size and full
consumption of input 1.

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

Decoding: Brunsli `DecodeBrunsli` on the input; its output must have the
recorded size. Before decoding, the header section's varint fields (width,
height, version and component count, subsampling) are read and the
coefficient memory, the sum over components of MCU-aligned blocks x 130
bytes, must not exceed 512 MiB; a larger image is refused as a resource
limit (`limit_exceeded`) without calling the library. The MCU-aligned block
count must also be at most 8 per byte of the recorded size; a larger count is
corruption. A coded block takes at least one bit of a DC scan, so only
degenerate JPEGs exceed the bound, and the encoder does not transform them. A fallback stream
(version 1 in the header: the original JPEG stored inside) needs no
coefficient memory.

Encoder (informative): applied when the input starts with a JPEG SOI marker,
its first SOF segment before any scan gives a geometry within the same
budget and block bound (8 blocks per input byte), `EncodeBrunsli` succeeds, and the Brunsli stream is smaller than the
input. Arithmetic-coded and lossless JPEG, and files Brunsli cannot
represent exactly, are left alone.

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
transform (HP's APP8 extension), and a stream that does not decode to the
frame's size are corruption.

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
RIFF WAVE (`bytes` in `1..4`); version 2 adds flag bits on `bytes`: `0x80`
(big-endian multi-byte PCM, AIFF and AIFC `NONE`/`twos`) and `0x40` (signed
two's-complement 8-bit PCM, AIFF and AIFC `NONE`/`twos`, as opposed to unsigned
8-bit in WAVE and AIFC `raw `). AIFC `sowt` uses little-endian signed PCM.

Inputs: exactly two, the file without its sample frames (the bytes before
the first sample, then the bytes after the last whole sample frame) and a
FLAC stream. Parameters:

```
varint data_offset           -- position of the first sample in the original
varint frames                -- whole sample frames
u8     channels              -- 1 to 8
u8     bytes                 -- bytes per sample, 1 to 4
```

Decoding: the output is the first `data_offset` bytes of the first input,
then `frames x channels x bytes` bytes of samples, then the rest of the
first input; `data_offset` must not exceed the first input's size, and the
two must add up to the recorded size. The FLAC stream's STREAMINFO block
must give `channels` channels, `8 x bytes` bits per sample, and `frames`
samples per channel (other metadata blocks are ignored), every frame must
have that channel count and bit depth, and the frames must hold exactly
`frames` sample frames with nothing after the last; a decoding error,
including a frame CRC mismatch, is corruption. Samples are written frame by
frame in channel order, little-endian in `bytes` bytes: 8-bit samples
unsigned (the FLAC value plus 128), wider ones in two's complement.

Encoder (informative): applies to RIFF WAVE files whose `fmt ` chunk has
format 1 (PCM) or 0xFFFE (WAVE_FORMAT_EXTENSIBLE with the PCM subformat),
8, 16, 24, or 32 bits per sample, 1 to 8 channels, and a block alignment of
channels x bytes, whose chunks before the `data` chunk lie within the file,
with at least 4096 bytes of whole sample frames (a `data` chunk that
extends past the end of the file keeps the frames the file holds), at most
256 MiB in all, and only when the FLAC stream is smaller than the samples.
libFLAC 1.5.0 encodes at level 8 without the streamable-subset limits, with
the file's sample rate where FLAC can record it (otherwise 44100 Hz; the
rate does not affect decoding). libFLAC is built without assembly or
intrinsics, without floating-point contraction, and with portable `cosf`
and `log`, so its stream is the same on every platform (D-0060).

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

Encoder (informative): a writer chooses the pieces. This build separates

- regular TAR members (types `0`, NUL, `7`) of at least 64 bytes, walking
  512-byte ustar, pre-POSIX, POSIX.1-2001 PAX (`x`/`g` `size=` overrides), and
  GNU (`L`/`K` long name) headers from the start;
- stored (method 0), unencrypted ZIP and ZIP64 (`0x06064B50` record +
  `0x07064B50` locator + `0x0001` extra fields) entries of at least 64 bytes
  whose compressed and uncompressed sizes match, found through the central
  directory and checked against their local headers (while routing skeletons
  with method 8/12/14/93/95 entries to `deflate-rebuild`, `bzip2-rebuild`,
  `lzma-rebuild`, `zstd-rebuild`, or `xz-rebuild`);
- SVR4 CPIO (`070701` newc and `070702` crc) regular-file members of at least
  64 bytes up to `TRAILER!!!`;
- ISO 9660 disc image extents (`CD001\x01` Primary and Joliet Supplementary
  Volume Descriptors, iterative cycle-safe directory walk) of at least 64 bytes;
- Quake/Half-Life `PACK` (`.pak`), Doom `IWAD`/`PWAD` (`.wad`), and unencrypted
  Godot Engine `GDPC` v1/v2 (`.pck`) entries of at least 64 bytes;
- ar members (static libraries) of at least 512 bytes, and Debian `.deb`
  package members (`debian-binary` first member -> `control.tar.*` and
  `data.tar.*`, D-0085) of at least 64 bytes, walking 60-byte member headers
  after `!<arch>\n` until one lacks its terminator or a decimal size within the
  input; the linker's tables (names starting with `/` and no digit) and short
  import descriptors (`00 00 FF FF`, version below 2) stay in the skeleton;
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

Brotli stream reconstruction (D-0086) bound to **reference brotli 1.2.1**.
Inputs: `0` residual, `1` concatenated decompressed data. Parameters: `varint
count` (`1..4096`), then per stream `u8 quality` (`0..11`), `u8 lgwin`
(`10..30`, `<= 24` unless `flags & 0x04`), `u8 flags` (`bits 0..1` mode `0..2`,
`bit 2` Large Window Brotli, `bit 3` streamed 64 KiB chunks without
`SIZE_HINT`), `varint data_size`, `varint gap`, `varint length`.

## snappy-rebuild (`0x008F`, version 1, pinned encoder)

Snappy framed stream reconstruction (D-0086) bound to **snappy 1.3.1**.
Rebuilds Snappy framed streams (`FF 06 00 00 "sNaPpY"` + Castagnoli CRC-32C
data chunks) anywhere in a stream. Inputs: `0` residual, `1` concatenated
decompressed data. Parameters: `varint count` (`1..4096`), then per stream
`u8 flags` (`0x01`/`0x02` uniform 64 KiB chunks at level 1/2 with raw fallback
when incompressible, `0x41`/`0x42` always `0x00` compressed chunks, or `0x80`
followed by `varint chunk_count` and per-chunk `u8 kind` `0=raw, 1=lv1, 2=lv2`
+ `varint chunk_uncompressed_len`), `varint data_size`, `varint gap`, `varint
length`.

## lzma-rebuild (`0x0090`, version 1, pinned encoder)

LZMA1 stream reconstruction (D-0086) bound to **liblzma 5.8.4**. Rebuilds lzip
v1 members (`LZIP\x01`, `kind = 0`), standalone `LZMA_Alone` `.lzma` streams
(`kind = 1`, flags for explicit 64-bit size and EOPM), and ZIP method 14 LZMA
entries (`kind = 2`, preserving `[ver_major, ver_minor, 5, 0]` header bytes).
Inputs: `0` residual, `1` concatenated decompressed data. Parameters: `varint
count` (`1..4096`), then per stream `u8 header_flags` (`bits 0..1` kind `0..2`,
`bit 2` extreme, `bit 3` explicit size, `bit 4` EOPM), `u8 preset` (`0..9`),
optional `[u8 ver_major, u8 ver_minor]` when `kind == 2`, `varint data_size`,
`varint gap`, `varint length`.

## image-filter (`0x0091`, version 2, public)

Lossless spatial decorrelation and pixel coding for uncompressed 8-bit and
16-bit raster images (BMP 8/24/32-bit, Truevision TGA v1/v2 8/24/32-bit,
Netpbm binary PGM `P5` and PPM `P6` 8-bit and 16-bit, plus hinted raw pixel
buffers exposed by `webp-rebuild` and `jxl-rebuild`; D-0086, D-0087). Inputs:
`0` skeleton (headers, palettes, per-row alignment padding bytes, and footers),
`1` coded pixel payload. Parameters:
`varint data_offset`, `varint width` (`1..65536`), `varint height`
(`1..65536`), `u8 channels` (`1..4`), `u8 row_pad` (`0..3` per-row alignment
padding bytes), `u8 predictor`:
- `1`: 2D MED LOCO-I predictor with reversible green subtraction on channels 0 and 2 (8-bit);
- `2`: lossless ISO/IEC 14495-1 JPEG-LS stream with centered green subtraction (8-bit, 1 or 3 channels);
- `3` *(version 2)*: lossless RFC 9649 WebP (`RIFF WEBP VP8L`, `exact = 1`, 8-bit, 3 or 4 channels);
- `4` *(version 2)*: lossless ISO/IEC 18181 JPEG XL Modular codestream (8-bit, 1–4 channels);
- `5` *(version 2)*: lossless ISO/IEC 18181 JPEG XL Modular stream (16-bit little-endian samples, 1–4 channels);
- `6` *(version 2)*: lossless ISO/IEC 18181 JPEG XL Modular stream (16-bit big-endian samples, 1–4 channels, e.g. 16-bit Netpbm `P5`/`P6`).

## jpeg-jxl (`0x0083`, version 1, public)

Lossless JPEG bitstream transcoding and exact reconstruction via ISO/IEC 18181
JPEG XL (D-0087; resolves `L-016`). Forward transcodes a Huffman-coded JPEG
into an ISO/IEC 18181 JPEG XL container holding the DCT coefficients and the
standardized `jBRD` JPEG bitstream reconstruction box; inverse reconstructs the
exact original JPEG byte stream under pre-checked SOF geometry and bounded
allocator limits (`768 MiB`). Input: `0` the JPEG XL container (`1` part, empty
`params`). Because ISO/IEC 18181 is a ratified public standard with independent
decoders, `stable_public_format = true` and preservation profiles may enable it.

## webp-rebuild (`0x0092`, version 1, pinned encoder)

Lossless WebP (`VP8L`, RFC 9649) stream reconstruction bound to **libwebp
1.6.0** (D-0087). Reconstructs simple `RIFF WEBP VP8L` files and extended `VP8X`
containers carrying `ICCP`/`EXIF`/`XMP ` metadata chunks around a single
lossless `VP8L` chunk. Inputs: `0` RIFF/metadata skeleton (the file without its
`VP8L` chunk payload and optional pad byte), `1` decoded `width x height x 4`
RGBA pixel buffer (passed with a raster hint to `image-filter` v2). Parameters:
`varint vp8l_offset`, `varint vp8l_size`, `varint width`, `varint height`,
`u8 preset` (`0..9` for `WebPConfigLosslessPreset`, `10` for `WebPConfigInit`
default lossless `method=4, quality=75`), `u8 flags` (`bit 0` `exact = 1`,
`bit 1` odd-length RIFF pad byte present), optional `u8 pad_byte`.

## jxl-rebuild (`0x0093`, version 1, pinned encoder)

Lossless JPEG XL Modular stream reconstruction bound to **libjxl 0.13.0**
(D-0087). Reconstructs bare `FF 0A` codestreams and ISOBMFF `JXL ` containers
carrying metadata boxes around a single `jxlc` codestream box for 8-bit and
16-bit 1–4 channel sRGB/grayscale images. Inputs: `0` container skeleton (empty
for bare codestreams), `1` decoded little-endian pixel buffer (routed to
`image-filter` v2 when `effort < 7`). Parameters: `varint cs_offset`,
`varint cs_size`, `varint width`, `varint height`, `u8 channels` (`1..4`),
`u8 depth` (`8` or `16`), `u8 effort` (`1..7`).

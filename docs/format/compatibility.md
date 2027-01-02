# Archive compatibility and decoder longevity

The archive format and the application are versioned
independently; format rules are in [format-v1.md](format-v1.md) Section 13, method
identifiers and versions in [methods.md](methods.md).

## Version mapping

| Application | Writes format | Reads formats | Notes |
|---|---|---|---|
| 0.1.0 | 1.0 | 1.0 (and 1.y archives that use only methods and mandatory features 1.0 implements) | initial public commit (`2e66478`, untagged); reference set `format-1.0` |
| 0.2.0 | 1.1 (mandatory features compact_index and, when encrypted, encryption, so `min_reader` 1.1) | 1.0, 1.1 | compact index (D-0063); lzma2 records its encoder as stored parameter 6 (D-0066); encryption (D-0067); content_origin optional metadata record 14 kinds 1–8 (D-0069, D-0085, D-0086, D-0087); raw `lzma` codec, 6 additional block filters (`0x004A..0x004F`), Brotli raw dictionaries & Large Window, v2 stream rebuilders, `brotli-rebuild`, `snappy-rebuild`, `lzma-rebuild`, `image-filter` v2, `jpeg-jxl`, `webp-rebuild`, `jxl-rebuild`, and expanded `container-split` (D-0085, D-0086, D-0087); reference set `format-1.1`; every `format-1.0` reference archive still restores. Known 0.2.0/0.2.1 reader defects fixed in 0.2.2: compact-index archives holding only empty files (2-byte stored streams) were rejected by the 3-byte stream minimum check, and `bzip2-rebuild` v1 rejected 0.1.0 records with 17+ small level-9 streams |
| 0.2.1 | 1.1 (unchanged) | 1.0, 1.1 | no archive format or method changes; `--deterministic` omits optional timestamp metadata records and excludes mtime from derived archive UUID (`D-0088`); all 91 `format-1.0` and `format-1.1` reference archives unchanged and bit-exact |
| 0.2.2 | 1.1 (unchanged) | 1.0, 1.1 | restores 0.1.0 `bzip2-rebuild` v1 compatibility; fixes compact-index decoding of empty-file-only archives; introduces `zstd-rebuild` v3 for bounded custom windows while keeping v1/v2 decoding compatible with 0.2.0/0.2.1 archives; enforces strict header/index/pipeline validation, chunk digest verification, recomputed `decode_memory`, and writer-side limits; `--deterministic` also omits host identity metadata (`D-0090`); adds `compat-regressions` (6 archives) and `format-1.1b` (69 archives, 49/49 compiled methods, multi-segment encryption; 166 reference archives total) |
| 0.2.3 | 1.1 (unchanged) | 1.0, 1.1 | no archive format or method changes; bounds encoder working-set concurrency within `resources.max_memory_mib`, adds periodic 64 MiB temporary-file flushes, and completes full cross-platform conformance verification (all 166 reference archives unchanged and bit-exact) |
| 0.2.4 | 1.1 (unchanged) | 1.0, 1.1 | no archive format or method changes; immediate Ctrl+C/SIGINT response on Linux and macOS, tight-memory dictionary OOM crash fix and clean exit code 5 propagation, earlier mid-read changing-file and pre-commit cancellation checks, deterministic regression tests, and gating `clang-tidy` on Linux and Windows (all 166 reference archives unchanged and bit-exact) |
| 0.2.5 | 1.1 (unchanged) | 1.0, 1.1 | no archive format or method changes; restores D-0047 out-of-memory warning/fallback policy across optional candidates, user-chosen codecs (incl. Zopfli OOM recovery), and exact exit code 5 on required allocations; adds packaged CLI/GUI release smoke tests and reproducible pinned CI benchmark tables (all 166 reference archives unchanged and bit-exact) |
| 0.3.0 | 1.1 (unchanged) | 1.0, 1.1 | no archive format or method changes; blocks won by a slow decoder may be stored as several smaller blocks, and files of parallel trees may be stored in a different order (D-0093), which 0.2.x reads: CI has the released 0.2.5 list, verify, and extract such archives (all 166 reference archives unchanged and bit-exact) |
| 0.4.0 | 1.1 (unchanged) | 1.0, 1.1 | no archive format or method changes; pictures and sound inside PDF and old Office files are repacked, and a document that inflates a lot is stored in blocks of its own of at most 16 MiB (D-0094), which 0.2.x reads: CI has the released 0.2.5 list, verify, and extract such an archive (all 166 reference archives unchanged and bit-exact) |
| 0.5.0 | 1.1, or 1.2 with a recovery record (still `min_reader` 1.1) | 1.0, 1.1, 1.2 | optional recovery record before the trailer (D-0096, [format-v1.md](format-v1.md) Section 14). Older versions ignore it: CI has the released 0.2.5 and 0.4.0 verify and extract such an archive. An archive without a record is still format 1.1 |
| 0.6.0 | 1.1, or 1.2 with a recovery record (still `min_reader` 1.1) | 1.0, 1.1, 1.2 | no archive format or method changes; adds incremental `packer update` (D-0097) and desktop GUI update with preview. CI has the released 0.4.0 verify and extract updated archives, and all 170 reference archives remain unchanged and bit-exact |
| 0.7.0 | 1.1, or 1.2 with a recovery record (still `min_reader` 1.1) | 1.0, 1.1, 1.2 | no archive format changes; adds the stream transforms `gif-rebuild` (`0x0095`, D-0100) and `base64-split` (`0x0096`, D-0101), which every profile with transformations uses. 0.6.0 and older name them as unknown methods and refuse the files that use them. New reference set `format-1.1c`; the 170 archives before it are unchanged and bit-exact |
| 0.8.0 | 1.1, or 1.2 with a recovery record (still `min_reader` 1.1) | 1.0, 1.1, 1.2 | no archive format changes; adds the stream transform `column-split` (`0x0097`, D-0103), which every profile with transformations uses. 0.7.0 and older name it as an unknown method and refuse the files that use it. New reference archive in `format-1.1c`; the 172 archives before it are unchanged and bit-exact |
| 0.9.0 | 1.1, or 1.2 with a recovery record (still `min_reader` 1.1) | 1.0, 1.1, 1.2 | no archive format changes; adds the stream transform `wav-takx` (`0x0094`, D-0110), which only Maximum and Extreme use. 0.8.0 and older name it as an unknown method and refuse the files that use it. New reference archive in `format-1.1c`; the 173 archives before it are unchanged and bit-exact |

An archive records the format version, the writing application
(`Written by` in `packer inspect`), every method identifier and version its
blocks and streams use, and its mandatory features. Nothing outside the
archive is needed to restore it: no original files, encoder installation,
or network service. The release executables are statically linked
(`full.StaticLink.ReleaseArtifactsPassAllowlist`).

## Supported decoders

Every method that format 1.0 defines is decoded by 0.1.0 and by every later
1.x release. Method versions are permanent: a changed bitstream gets a new
version or identifier, never a reinterpretation of an old one.

| Method | Identifier, version | Kind | Decoder in 0.10.x |
|---|---|---|---|
| store | 0x0000 v1 | codec | built in |
| zstd | 0x0001 v1 | codec | Zstandard 1.6.0 |
| lz4 | 0x0002 v1 | codec | LZ4 1.10.0 |
| brotli | 0x0003 v1 | codec | Brotli 1.2.1 (including Large Window and raw dictionaries) |
| lzma2 | 0x0004 v1 | codec | liblzma (XZ Utils 5.8.4) |
| deflate | 0x0005 v1 | codec | libdeflate 1.24 |
| deflate64 | 0x000C v1 | codec | built in (native decoder) |
| zopfli | 0x000D v1 | codec | libdeflate 1.24 (raw DEFLATE written by Zopfli 1.0.3) |
| snappy | 0x0006 v1 | codec | Snappy 1.3.1 |
| bsc | 0x0007 v1 | codec | libbsc 3.4.1 |
| bzip2 | 0x0008 v1 | codec | bzip2 1.0.8 |
| ppmd | 0x0009 v1 | codec | PPMd var. H (LZMA SDK 25.01) |
| zpaq | 0x000A v1 | codec | libzpaq 7.15 (programs 1 to 5 of methods.md only) |
| lzfse | 0x000E v1 | codec | lzfse 1.0 |
| kanzi | 0x000F v1, v2 | codec | Kanzi 2.6.0 (bitstream version 7) |
| lzma | 0x0010 v1 | codec | liblzma (XZ Utils 5.8.4; raw LZMA1) |
| delta, byte-shuffle, bit-shuffle, bcj-x86, bcj-arm, bcj-armthumb, bcj-arm64, bcj-riscv, rle, delta-of-delta, xor-delta, int-delta, bcj-ppc, bcj-sparc, bcj-ia64, endian-swap | 0x0040 to 0x004F v1 | block filters | built in (BCJ converters from LZMA SDK 25.01) |
| deflate-rebuild | 0x0080 v1, v2 | stream transform | zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3 (pinned encoders rebuild original stream) |
| jpeg-brunsli | 0x0082 v1 | stream transform | Brunsli 0.1-c18b962 |
| jpeg-jxl | 0x0083 v1 | stream transform | libjxl 0.13.0 (ISO/IEC 18181 lossless JPEG `jBRD` reconstruction) |
| container-split | 0x0086 v1 | stream transform | built in |
| bcj2-x86 | 0x0087 v1 | stream transform | BCJ2 decoder of the LZMA SDK 25.01 |
| png-unfilter | 0x0088 v1, v2 | stream transform | built in + CharLS 2.4.5 (JPEG-LS) |
| bzip2-rebuild | 0x0089 v1 | stream transform | bzip2 1.0.8 (pinned encoder rebuilds original stream) |
| wav-flac | 0x008A v1, v2 | stream transform | any FLAC decoder (libFLAC 1.5.0 in Packer; WAVE and AIFF/AIFC) |
| zstd-rebuild | 0x008B v1, v2, v3 | stream transform | Zstandard 1.6.0 (pinned encoder rebuilds original frame) |
| lz4-rebuild | 0x008C v1 | stream transform | LZ4 1.10.0 (pinned encoder rebuilds original frame) |
| xz-rebuild | 0x008D v1, v2 | stream transform | liblzma (XZ Utils 5.8.4; pinned encoder rebuilds original stream) |
| brotli-rebuild | 0x008E v1 | stream transform | Brotli 1.2.1 (pinned encoder rebuilds original stream) |
| snappy-rebuild | 0x008F v1 | stream transform | Snappy 1.3.1 (pinned encoder rebuilds original framed stream) |
| lzma-rebuild | 0x0090 v1 | stream transform | liblzma (XZ Utils 5.8.4; pinned encoder rebuilds `.lz`, `.lzma`, ZIP-14) |
| image-filter | 0x0091 v1, v2 | stream transform | built in + CharLS 2.4.5 + libwebp 1.6.0 + libjxl 0.13.0 |
| webp-rebuild | 0x0092 v1 | stream transform | libwebp 1.6.0 (pinned encoder rebuilds lossless `VP8L` WebP) |
| jxl-rebuild | 0x0093 v1 | stream transform | libjxl 0.13.0 (pinned encoder rebuilds lossless JPEG XL) |
| wav-takx | 0x0094 v1 | stream transform | any TAK-X decoder (TAK-X 2.18.0 in Packer; WAVE and AIFF/AIFC) |
| gif-rebuild | 0x0095 v1 | stream transform | built in (GIF LZW, specified in methods.md) |
| base64-split | 0x0096 v1 | stream transform | built in (RFC 4648 Base64) |
| column-split | 0x0097 v1 | stream transform | built in (CSV and JSON lines, specified in methods.md) |

The library versions are pinned with source hashes in
dependencies/manifest.cmake (audit: docs/dependency-audit.md).

## Missing capabilities

A reader that lacks a method, a method version, or a mandatory feature
reports which one and writes nothing; it never decodes a block with a
different method because one is enabled in a profile or the GUI. Tests:
`fast.Engine.MissingDecoderFailsBeforeAnythingIsWritten`,
`fast.Format.HeaderRejectsNewerReaderAndUnknownMandatoryFeatures`,
`fast.Format.UnknownMandatoryMetadataIsRefusedOptionalIsPreserved`;
`packer inspect` lists each method as `available` or `UNAVAILABLE` with the reason, and
`Decodable here:`.

## Compatibility testing matrix

Each reference set (tests/reference-archives) is restored bit-exactly by
every application version from the one that wrote it on;
`fast.Compat.ReferenceArchivesRestoreBitExactly` runs in every test tier.

| Reference set | Methods it exercises | 0.1.0 | 0.2.0 / 0.2.1 | 0.2.2–0.2.5 |
|---|---|---|---|---|
| `format-1.0` | all 24 methods of 0.1.0 (11 codecs, 10 block filters, 3 stream transforms): each codec alone (`codec-*`), each filter before store (`codec-*`), deflate-rebuild and jpeg-brunsli (`derived-*`), container-split with deflate-rebuild and jpeg-brunsli three levels deep (`derived-nested`), zstd and lz4 dictionary blocks, a zstd delta block; profile archives add solid lzma2 (Maximum), zpaq (Extreme), zstd and deflate (Archive Preservation), lz4 (Quick, Fast Extraction), shared streams, and directory trees | restores 38 of 38 archives, 190 files and links bit-exactly | restores 38 of 38 archives, 190 files and links bit-exactly | restores 38 of 38 archives, 190 files and links bit-exactly |
| `format-1.1` | 35 of the 53 methods above (15 codecs, 10 block filters, 10 stream transforms, adding `deflate64`, `zopfli`, `lzfse`, `kanzi`, `bcj2-x86`, `png-unfilter` JPEG-LS and median modes, `bzip2-rebuild`, `wav-flac`, `zstd-rebuild`, `lz4-rebuild`, `xz-rebuild`), mandatory features `compact_index` and `encryption` (`encrypted-one`, `encrypted-several`), optional metadata record 14 (`content-origin`), dictionary and delta blocks, and all 7 built-in profiles | refuses cleanly (`min_reader` 1.1) | restores 53 of 53 archives, 220 files and links bit-exactly | restores 53 of 53 archives, 220 files and links bit-exactly |
| `compat-regressions` | 6 historical-binary compatibility guards: a build of the 0.1.0 commit (`2e66478`) 40 × 2 KiB level-9 `bzip2-rebuild` v1 (`v010-bzip2-multistream.pkra`), 0.2.0/0.2.1 empty-file-only compact-index archives (`v020-empty-compact.pkra`, `v021-empty-compact-20.pkra`, `v021-empty-compact-nodedup.pkra`), 0.2.1 `xor-delta` v1 `distance=8` (`v021-xor-delta-dist8.pkra`), and 0.2.1 streamed 1 MiB `zstd --long=27` `zstd-rebuild` v2 (`v021-zstd-v2-long27.pkra`) | restores 0.1.0 bzip2 archive; refuses format 1.1 archives | fails `v010-bzip2-multistream.pkra` and empty-file compact-index archives (fixed in 0.2.2) | restores 6 of 6 archives, 44 files bit-exactly |
| `format-1.1b` | all 49 methods of 0.2.2 (16 codecs incl. `lzma`, 16 block filters incl. `xor-delta`/`int-delta`/`bcj-ppc`/`bcj-sparc`/`bcj-ia64`/`endian-swap`, 17 stream transforms incl. `jpeg-jxl`/`brotli-rebuild`/`snappy-rebuild`/`lzma-rebuild`/`image-filter` v2/`webp-rebuild`/`jxl-rebuild` plus `deflate-rebuild` v2, `png-unfilter` v2, `wav-flac` v2, `xz-rebuild` v2, and `zstd-rebuild` v3), `dictionary-brotli`/`lz4`/`zstd`, `delta`, `content-origin`, `encrypted-multisegment.pkra` (2 XChaCha20-Poly1305 AEAD segments), structure variants, and all 7 built-in profiles | refuses cleanly (`min_reader` 1.1) | refuses `zstd-rebuild` v3 (`derived-zstd-rebuild.pkra`) | restores 69 of 69 archives, 251 files and links bit-exactly |
| `format-1.2` | archives with a recovery record of 1, 10, and 50 percent, and one of 10 percent in an encrypted archive (D-0096). The test also damages and repairs them | refuses cleanly (`min_reader` 1.1) | not tried | 0.2.5 (and 0.4.0) verifies the three that are not encrypted and ignores their records (CI job `linux-recovery`) |
| `format-1.1c` | `gif-rebuild` on a GIF file with two images (D-0100), `base64-split` on a text with two runs (D-0101), `column-split` on JSON lines of two kinds (D-0103), `wav-takx` on an AIFF file (D-0110) | refuses cleanly (`min_reader` 1.1) | not tried | not tried |
| `format-1.1d` | `kanzi` version 2: every chain of transforms that differs from its level's, at each level that has one (D-0117) | refuses cleanly (`min_reader` 1.1) | not tried | not tried; 0.9.0 says that it cannot decode `kanzi` |

All seven sets together: 201 archives, 836 files and links.

Every compiled method in Packer (all 16 codecs, 16 block filters, and 21 stream transforms = 53 methods) is covered by committed reference archives under `tests/reference-archives/`.

A new row is added for each release that writes a new set, and a new column
for each release, filled by running the test on that release.

## Third-party library upgrades

Upgrading a decoder library must not change the decoding of an existing
archive. An upgrade is accepted only when, with the upgraded library:

1. `fast.Compat.ReferenceArchivesRestoreBitExactly` passes (every
   reference archive restores bit-exactly), and
2. `packer selftest` passes (known-answer vectors for every codec and
   transform, including the pinned zlib encoder that deflate-rebuild needs to
   rebuild original streams bit-exactly).

An encoder change that alters what is written needs no new method version
as long as old archives still decode identically; a decoder that would read
old data differently is a new method version.

## Extract-only build

Evaluated in D-0050 and not built for 0.1.0: the full executable is a
single static file that already restores every archive without an
installation. An extract-only build would leave out the encoders that
separate cleanly (zstd, Brotli, liblzma, libdeflate, LZ4HC, the Brunsli
encoder: 5.6 MB of the 10.7 MB of third-party object files in the 0.1.0
Release build), but it
still needs zlib's encoder for deflate-rebuild, and libbsc, libzpaq, PPMd,
and bzip2 do not separate without patching.

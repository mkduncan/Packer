# Archive compatibility and decoder longevity

Section 18. The archive format and the application are versioned
independently; format rules are in format-v1.md section 13, method
identifiers and versions in methods.md.

## Version mapping

| Application | Writes format | Reads formats | Notes |
|---|---|---|---|
| 0.1.0 | 1.0 | 1.0 (and 1.y archives that use only methods and mandatory features 1.0 implements) | first release; reference set `format-1.0` |
| next (unreleased) | 1.1 (mandatory features compact_index and, when encrypted, encryption, so `min_reader` 1.1) | 1.0, 1.1 | compact index (D-0063); lzma2 records its encoder as stored parameter 6 (D-0066); encryption (D-0067); content_origin optional metadata record 14 (D-0069, D-0085); zstd-rebuild, lz4-rebuild, xz-rebuild (D-0085); reference set `format-1.1`; every `format-1.0` reference archive still restores |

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

| Method | Identifier, version | Kind | Decoder in 0.1.0 |
|---|---|---|---|
| store | 0x0000 v1 | codec | built in |
| zstd | 0x0001 v1 | codec | Zstandard 1.6.0 |
| lz4 | 0x0002 v1 | codec | LZ4 1.10.0 |
| brotli | 0x0003 v1 | codec | Brotli 1.2.1 |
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
| kanzi | 0x000F v1 | codec | Kanzi 2.6.0 (bitstream version 7) |
| delta, byte-shuffle, bit-shuffle, bcj-x86, bcj-arm, bcj-armthumb, bcj-arm64, bcj-riscv, rle, delta-of-delta | 0x0040 to 0x0049 v1 | block filters | built in (bcj from the LZMA SDK 25.01) |
| deflate-rebuild | 0x0080 v1 | stream transform | zlib 1.3.1 (its pinned encoder rebuilds the original stream) |
| jpeg-brunsli | 0x0082 v1 | stream transform | Brunsli 0.1-c18b962 |
| container-split | 0x0086 v1 | stream transform | built in |
| bcj2-x86 | 0x0087 v1 | stream transform | BCJ2 decoder of the LZMA SDK 25.01 |
| png-unfilter | 0x0088 v1 | stream transform | built in |
| bzip2-rebuild | 0x0089 v1 | stream transform | bzip2 1.0.8 (its pinned encoder rebuilds the original stream) |
| wav-flac | 0x008A v1 | stream transform | any FLAC decoder (libFLAC 1.5.0 in Packer) |
| zstd-rebuild | 0x008B v1 | stream transform | Zstandard 1.6.0 (its pinned encoder rebuilds the original frame) |
| lz4-rebuild | 0x008C v1 | stream transform | LZ4 1.10.0 (its pinned encoder rebuilds the original frame) |
| xz-rebuild | 0x008D v1 | stream transform | liblzma (XZ Utils 5.8.4; its pinned encoder rebuilds the original stream) |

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

| Reference set | Methods it exercises | 0.1.0 | next (unreleased) |
|---|---|---|---|
| `format-1.0` | all 23 methods of 0.1.0: each codec alone (`codec-*`), each filter before store (`codec-*`), deflate-rebuild and jpeg-brunsli (`derived-*`), container-split with deflate-rebuild and jpeg-brunsli three levels deep (`derived-nested`), zstd and lz4 dictionary blocks, a zstd delta block; profile archives add solid lzma2 (Maximum), zpaq (Extreme), zstd and deflate (Archive Preservation), lz4 (Quick, Fast Extraction), shared streams, and directory trees | restores 38 of 38 archives, 190 files and links bit-exactly | restores 38 of 38 archives, 190 files and links bit-exactly |
| `format-1.1` | all 35 methods above (`deflate64`, `zopfli`, `lzfse`, `kanzi`, `bcj2-x86`, `png-unfilter` JPEG-LS and median modes, `bzip2-rebuild`, `wav-flac`, `zstd-rebuild`, `lz4-rebuild`, `xz-rebuild`), mandatory features `compact_index` and `encryption` (`encrypted-one`, `encrypted-several`), optional metadata record 14 (`content-origin`), dictionary and delta blocks, and all 7 built-in profiles | refuses cleanly (`min_reader` 1.1) | restores 53 of 53 archives, 220 files and links bit-exactly (91 archives, 410 items in all) |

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

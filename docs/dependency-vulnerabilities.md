# Dependency vulnerability tracking

Published vulnerabilities are tracked for every library Packer
ships (see also [docs/threat-model.md](threat-model.md) and [docs/dependency-audit.md](dependency-audit.md)), and this file documents how a dependency is updated. Versions and
archive hashes are pinned in dependencies/manifest.cmake (the lockfile); the
SBOM in each release package lists the same versions.

## Status (checked 2026-12-05)

"Relevant" means the vulnerable code is reachable through the functions
Packer calls (listed per library). Sources are at the end of this file;
entries marked * were confirmed by reading the advisory or release page
itself, the others come from advisory databases and project pages found
during the same review and were not re-read.

| Library (pinned) | Functions Packer uses | Advisories affecting the pin | Relevant | Newer release | Action |
|---|---|---|---|---|---|
| Brotli 1.2.1 | `BrotliDecoderDecompressStream`, `BrotliEncoderCompressStream`; Brunsli's metadata coding | none known; 1.2.0 had **CVE-2026-111497** (GHSA-9v8h-qqgm-4m35)*: out-of-bounds write in the C decoder (`c/dec/decode.c`), critical (CVSS 4.0 9.2), affects 1.0.3-1.2.0 | - | - | **updated from 1.2.0 (D-0055)**: 1.2.1 changes only decode.c, decode.h, and version.h (a block switch without block types is now the error BLOCK_SWITCH) |
| Zstandard 1.6.0 | `ZSTD_compress`, `ZSTD_decompress`, `ZSTD_decompressStream`, `ZSTD_CCtx_refPrefix`, `ZSTD_DCtx_refPrefix` | none known; 1.5.7 had the issues fixed in 1.6.0*: uninitialized memory exposed by streaming decompression of malformed data, use-after-free of a `ZSTD_DCtx_refPrefix()` prefix after `ZSTD_DCtx_reset()`, and CVE-2026-124851 | - | - | **updated from 1.5.7 (D-0055)**; archive SHA-256 matches the published `.sha256` |
| Snappy 1.3.1 | `RawCompress`, `RawUncompress`, `GetUncompressedLength` | none known; 1.2.2 had the decompressor uint32_t overflow fixed in 1.3.0* | - | - | **updated from 1.2.2 (D-0055)** |
| libbsc 3.4.1 | block compress/decompress, no OpenMP | none known; 3.3.12 had the QLFC signed overflow, one-byte-block out-of-bounds read, and truncated-archive detection fixed in 3.4.1* | - | - | **updated from 3.3.12 (D-0055)**; unaligned accesses now go through memcpy, so the UBSan exclusion was removed |
| liblzma (XZ Utils) 5.8.4 | `lzma_raw_buffer_encode`, `lzma_raw_buffer_decode`, `lzma_properties_*` | none known; 5.8.1 had CVE-2026-34743* (`lzma_index_append`, fixed 5.8.3), GHSA-5qpq-xqfv-j9pg* (`.lzma`/lzip/auto/microlzma decoders after an allocation failure, fixed 5.8.4), and the threaded-decoder progress synchronization* (5.8.4), none reachable from these functions | - | - | **updated from 5.8.1 (D-0078)**: no encoder source changed; the LZMA2 decoder now stops a chunk at its compressed size plus one byte, so corrupt input is rejected earlier |
| zlib 1.3.1 | `deflate`, `inflate` (and their init/end) | 1.4*: `inflateGetDictionary`, `inflateSync`, `inflatePrime`, `deflatePrime`, `deflateResetKeep`, `inflateBack` fixes; CVE-2026-85091 (`gzwrite`), CVE-2026-27171 (`crc32_combine64`); 1.3.2*: audit fixes in `gzprintf`, `inflateCopy`, `deflateCopy` | no: none of these functions is called | 1.3.2, 1.4* | none required. zlib is the **pinned encoder** for DEFLATE reconstruction ([docs/format/compatibility.md](format/compatibility.md)): an update must show that every recorded parameter set still reproduces the same bytes (see the procedure) |
| LZMA SDK 25.01 | PPMd (Ppmd7), branch converters (Bra, Bra86), BCJ2 (Bcj2, Bcj2Enc), Delta | none found for these sources; 26.01-26.06 fix archive-handler and XZ-decoder CVEs and "some bugs and vulnerabilities" without naming components | not found | 26.06 | at the next update, diff `Ppmd7*.c`, `Bra*.c`, `Bcj2*.c`, `Delta.c` against 26.06. CVE-2023-31102 (`Ppmd7.c`) is fixed in the pin |
| libzpaq 7.15 | `libzpaq::Compressor`/`Decompresser`, NOJIT | CVE-2023-39741 names `PostProcessor::write` in lrzip 0.651's bundled copy; not confirmed for upstream 7.15 | mitigated: the adapter runs only postprocessor programs byte-identical to its encoder's (D-0021), compared before any data is processed; fuzzed by the `codec` target | none (7.15 is the latest) | none; re-assess if upstream publishes a fix |
| Brunsli (c18b962) | JPEG encode/decode | none found | uses Brotli (above) | none | links the updated Brotli 1.2.1; `fast.JpegBrunsli.*` and the reference archives pass |
| bzip2 1.0.8 | `BZ2_bzBuffToBuffCompress`, `BZ2_bzDecompress` | CVE-2026-42250 (`bzip2recover` tool only) | no: the tool is not built | none confirmed | none |
| Zopfli 1.0.3 | `ZopfliInitOptions`, `ZopfliDeflate` (encoder only; libdeflate decodes) | none for the library; CVE-2022-44081 (a crash in LodePNG's `pngdetail`) is attributed to distribution zopfli packages, which bundle LodePNG for the `zopflipng` tool | no: zopflipng and LodePNG are not built | none (the commits since 1.0.3 change zopflipng, its LodePNG copy, a Rust port, the Makefile, and a format string in `cache.c`) | none |
| LZFSE 1.0 | `lzfse_encode_buffer`, `lzfse_decode` (through cmake/deps/lzfse_decode_exact.c), the scratch-size functions | none found | - | none (two README commits since 1.0) | none |
| Kanzi 2.6.0 | `CompressedOutputStream`, `CompressedInputStream`, `TransformFactory::getType`, `EntropyEncoderFactory::getType` | none published; 2.6.0* hardened decoding of invalid and tampered bitstreams (bound checks in the ROLZ, LZ, LZP, and other inverse transforms, BWT primary-index checks, exception-safe reallocations); a mutated stream that corrupted 2.5.3's heap is rejected by 2.6.0 (D-0059) | yes: the inverse transforms decode archive data | none | the adapter restricts the header to the stored level before decoding |
| libFLAC 1.5.0 | `FLAC__stream_encoder_*` (init_stream, process_interleaved, finish), `FLAC__stream_decoder_*` (init_stream, process_until_end_of_stream) | none open: CVE-2020-0499 (decoder) and CVE-2021-0561 (encoder) were fixed in 1.3.4, CVE-2020-22219 (encoder) in 1.4.0; the OSS-Fuzz reports are fixed before 1.5.0 except OSV-2024-678, in the flac tool's ReplayGain synthesis | yes: the decoder reads archive data | none (1.5.0 is the latest; the libFLAC commits since change encoder padding checks, assertions, inline definitions, and FMA intrinsics, none the decoder) | none; fuzzed by the `transform` target |
| TAK-X 2.16.0 | `takx_encoder_*` (config_init, create, write_frames, finish, destroy), `takx_decoder_*` (open, get_info, read_frames, close) | none published | yes: the decoder reads archive data | none at the check (2026-12-29); the work on 2.17.0 changes the programs, not the library | none; fuzzed by the `transform` target, also with its checksums repaired |
| CharLS 2.4.5 | `charls_jpegls_encoder_*` (set_frame_info, set_interleave_mode, encode_from_buffer), `charls_jpegls_decoder_*` (read_header, get_frame_info, get_near_lossless, get_interleave_mode, get_color_transformation, get_destination_size, decode_to_buffer) | none for the pin: GHSA-mqrg-gfc8-73ff* (integer overflow of the pixel stride, 2.3.0 to 2.4.3, fixed in 2.4.4) and GHSA-vx55-856r-qqxw* (heap overflow when a later scan uses another interleave mode, up to 2.4.4, fixed in 2.4.5); CVE-2025-2357* and the other DCMTK reports concern DCMTK's own copy of CharLS 1.x | yes: the decoder reads archive data | none (2.4.5 is the latest) | none; fuzzed by the `transform` target (checked 2026-11-25) |
| libwebp 1.6.0 | lossless `VP8L` encode/decode (`WebPConfigInit`, `WebPEncode`, `WebPDecodeRGBA`, `WebPGetFeatures`) in `image-filter` v2, `webp-rebuild`, and `webp_reencode` | none known for 1.6.0; CVE-2023-4863 / CVE-2023-5129 (VP8L Huffman table overflow) were fixed in 1.3.2 and 1.5.0 added OSS-Fuzz hardening | yes: the lossless decoder reads archive and input data | none (1.6.0 is the pinned 2025-06 release) | none; fixed SSE2 DSP target set for determinism; fuzzed by the `transform` target (D-0087, checked 2026-12-05) |
| Highway 1.4.0 | portable SIMD primitives (`HWY_COMPILE_ONLY_STATIC`, SSE2 baseline) used by `libjxl` | none known | indirect (SIMD support library for `libjxl`) | none (1.4.0) | none (D-0087, checked 2026-12-05) |
| skcms (commit 96d9171) | baseline ICC profile parsing and transform used by `libjxl` | none known standalone; tracked through Chromium/Skia advisories | indirect (color-profile helper for `libjxl`) | rolling commit | none; baseline transform only (`SKCMS_DISABLE_HSW`, `SKCMS_DISABLE_SKX`; D-0087, checked 2026-12-05) |
| libjxl 0.13.0 | `JxlEncoder*`, `JxlDecoder*` (ISO/IEC 18181 lossless JPEG `jBRD`, Modular pixel coding, `jxl-rebuild`, `jxl_reencode`) | none open for the linked sources in 0.13.0; CVE-2024-11403/11498, CVE-2025-12474, and CVE-2026-1837/52584/82522 affect `< 0.12.0`; CVE-2025-70103 affected `lib/extras/dec/pnm.cc` in 0.12.0 (`lib/extras/` is not built by Packer) | yes: the decoder reads archive and input data under a bounded `JxlMemoryManager` (`CappedAllocator`) | none (0.13.0) | none; reuses pinned Brotli 1.2.1, Highway 1.4.0, and skcms; fuzzed by the `transform` target (D-0087, checked 2026-12-05) |
| libsodium 1.0.22 | `crypto_pwhash` (Argon2id), `crypto_aead_xchacha20poly1305_ietf_*`, `crypto_kdf_derive_from_key`, `randombytes_buf`, `sodium_malloc`/`sodium_free`, `sodium_memzero` | none for the pin; CVE-2025-69277* (`crypto_core_ed25519_is_valid_point` accepted points outside the main subgroup) affects 1.0.20 and earlier and is fixed in 1.0.21 | no: no Ed25519 function is called | none | none (checked 2026-11-25) |
| LZ4 1.10.0 | `lib/lz4.c`, `lz4hc.c` | none (CVE-2025-62813 was rejected by its CNA) | no | 1.11.0, 1.11.1 | none required |
| libdeflate 1.24 | whole-buffer compress/decompress | none found | - | 1.25, 1.26 (build fixes) | none |
| BLAKE3 1.8.2 | C implementation | none found | - | 1.8.3-1.8.7 (no C security fixes) | none |
| xxHash 0.8.3 | XXH3-64 | none found | - | 0.8.4 | none |
| nlohmann/json 3.12.0 | profile and settings parsing | none found | - | none | none |
| SDL3 3.4.16 | video, events, render, dialog | none found for SDL itself | - | 3.4.18, 3.4.20 | none |
| Dear ImGui 1.92.9-docking | GUI | none found | - | 1.92.9b, 1.93.0 | none |
| ImPlot 1.0 | GUI charts | none found | - | 1.1 | none |

GoogleTest is a test-only dependency and is not shipped.

## Tracking procedure

1. **Sources.** For each library in dependencies/manifest.cmake: its GitHub
   security advisories page (`<homepage>/security`), the GitHub Advisory
   Database and OSV.dev (query by package name and version), the project's
   release notes or NEWS file, and the oss-security mailing list archive.
   The SBOM's package URLs (`pkg:github/<owner>/<repo>@<version>`) can be
   fed to an OSV or SBOM scanner.
2. **When.** Before every release, and at least monthly. A new advisory for
   a shipped library is triaged within one week.
3. **Triage.** Decide relevance from the functions Packer calls (the table
   above; `grep` the adapters in src/codecs/, src/transforms/, src/gui/).
   Decoders reachable from an archive are the attack surface (docs/threat-model.md).
   Record the result in this file, with sources.
4. **Relevant and fixed upstream:** update (below) and release.
   **Relevant and not fixed:** mitigate in the adapter (input checks before
   the library sees the data, as for libzpaq), or mark the method
   unavailable for untrusted input, and record it in docs/known-limitations.md.

## Update procedure

1. Edit the library's `packer_dep(...)` entry in dependencies/manifest.cmake:
   `VERSION`, `URL` (a release archive or tag archive, never a branch), and
   `SHA256` of that archive, taken from the project's published checksum or
   signature where it has one.
2. Configure (`cmake --preset win-release`): the archive is downloaded once
   into `.deps/dl/`, its SHA-256 is verified, and the build uses it. The
   notices (cmake/PackerNotices.cmake) and SBOM (cmake/PackerSbom.cmake) are
   regenerated from the manifest; check the license file still matches.
3. Adjust cmake/deps/<name>.cmake if the source list changed. Packer builds
   the upstream sources unmodified (D-0001).
4. Verify:
   - `ctest --preset win-release-full` (includes the codec round trips, the
     selftest known-answer vectors that prove old payloads still decode, the
     reference-archive corpus `fast.Compat.ReferenceArchivesRestoreBitExactly`,
     and the fuzz regression replays);
   - for a **pinned encoder or decoder** (zlib for DEFLATE reconstruction,
     Brunsli for JPEG; [docs/format/compatibility.md](format/compatibility.md)): `fast.DeflateRebuild*`,
     `fast.JpegBrunsli.*`, and the reference archives prove recorded streams
     are still reproduced bit-exactly; a library update that changes any of
     them needs a new method version, never a silent change;
   - the sanitizer presets (`win-asan-full`, `win-clangcl-ubsan-full`) and a
     fuzz campaign of the affected targets (`scripts/fuzz.ps1`);
   - `scripts/verify-static.ps1` and `full.StaticLink.NoDuplicateSymbols`.
5. Update docs/dependency-audit.md, this file, CHANGELOG.md, and the
   decision log; rebuild the release package (scripts/package.cmake), whose
   SBOM then names the new version.

## Sources

- Brotli*: https://github.com/advisories/GHSA-9v8h-qqgm-4m35 ; https://github.com/google/brotli/releases/tag/v1.2.1
- Zstandard*: https://github.com/facebook/zstd/releases/tag/v1.6.0
- Snappy*: https://github.com/google/snappy/releases
- libbsc*: https://github.com/IlyaGrebnov/libbsc/releases
- XZ Utils*: https://raw.githubusercontent.com/tukaani-project/xz/master/NEWS ; https://github.com/tukaani-project/xz/security
- zlib*: https://github.com/madler/zlib/releases ; https://zlib.net/ChangeLog.txt
- LZMA SDK: https://www.7-zip.org/history.txt ; https://www.7-zip.org/sdk.html
- libzpaq: http://mattmahoney.net/dc/zpaq.html ; https://cvefeed.io/vuln/detail/CVE-2023-39741
- Brunsli: https://github.com/google/brunsli/security
- bzip2: https://cert.pl/en/posts/2026/05/CVE-2026-42250/ ; https://sourceware.org/bzip2/
- Zopfli: https://osv.dev/vulnerability/AZL-45012 ; https://github.com/google/zopfli/compare/zopfli-1.0.3...master
- LZFSE: https://github.com/lzfse/lzfse/compare/lzfse-1.0...master
- Kanzi*: https://github.com/flanglet/kanzi-cpp/releases/tag/2.6.0 ; https://github.com/flanglet/kanzi-cpp/compare/2.5.3...2.6.0
- libFLAC: https://github.com/xiph/flac/blob/1.5.0/CHANGELOG.md ; https://github.com/xiph/flac/compare/1.5.0...master ; https://osv.dev/list?q=flac
- TAK-X: https://github.com/mkduncan/TAKX-Audio-Codec/blob/v2.16.0/CHANGELOG.md ; https://github.com/mkduncan/TAKX-Audio-Codec/security/advisories
- CharLS*: https://github.com/team-charls/charls/security/advisories/GHSA-mqrg-gfc8-73ff ; https://github.com/team-charls/charls/security/advisories/GHSA-vx55-856r-qqxw ; https://github.com/team-charls/charls/blob/2.4.5/CHANGELOG.md ; https://access.redhat.com/security/cve/CVE-2025-2357
- libwebp: https://github.com/webmproject/libwebp/releases/tag/v1.6.0 ; https://github.com/webmproject/libwebp/security
- Highway: https://github.com/google/highway/releases/tag/1.4.0
- skcms: https://skia.googlesource.com/skcms/+/96d9171
- libjxl: https://github.com/libjxl/libjxl/releases/tag/v0.13.0 ; https://github.com/libjxl/libjxl/security ; https://osv.dev/list?q=libjxl
- libsodium*: https://security-tracker.debian.org/tracker/CVE-2025-69277 ; https://osv.dev/GHSA-mrfv-m5wm-5w6w ; https://vuxml.freebsd.org/freebsd/583b63f5-ebae-11f0-939f-47e3830276dd.html
- LZ4: https://github.com/lz4/lz4/releases ; https://api.osv.dev/v1/vulns/CVE-2025-62813
- libdeflate: https://github.com/ebiggers/libdeflate/releases
- BLAKE3: https://github.com/BLAKE3-team/BLAKE3/releases
- xxHash: https://github.com/Cyan4973/xxHash/releases
- nlohmann/json: https://github.com/nlohmann/json/security
- SDL: https://github.com/libsdl-org/SDL/security
- Dear ImGui: https://github.com/ocornut/imgui/security
- ImPlot: https://github.com/epezent/implot/releases

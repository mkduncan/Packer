# Dependency audit and matrix

Dependency audit and licensing matrix (see also `dependencies/manifest.cmake` and
[docs/dependency-vulnerabilities.md](dependency-vulnerabilities.md)). Every row was checked against the
upstream release archive actually downloaded on 2026-11-18; archive SHA-256
values are pinned in `dependencies/manifest.cmake`. License statements were
read from the license files and the headers of the files that are linked, not
from repository metadata. This audit is engineering due diligence, not legal
advice; items marked **counsel** need review by legal counsel.

Tiers: **core** (mandatory), **extended** (included when validated),
**experimental** (opt-in), **excluded**. Distribution: **P** = Permissive
Production Build, **E** = Extended Open-Source Build, **X** = Experimental
Research Build.

## Integrated (built from source, statically linked)

| Library | Version | License (verified from) | Linked files | Static build | Tier / dist | Purpose | Notes |
|---|---|---|---|---|---|---|---|
| Zstandard | 1.6.0 | BSD-3-Clause (dual with GPL-2.0; BSD chosen) — `LICENSE` | `lib/{common,compress,decompress,dictBuilder}` | C sources, own target | core / P | codec, dictionaries, prefix delta, **pinned encoder** for `zstd-rebuild` (D-0085) | archive SHA-256 matches upstream `.sha256` file; local configure-time patch `cmake/deps/patches/zstd-1.6.0-fastcover-oom-null-check.patch` checks `calloc()` for `NULL` in `ZDICT_trainFromBuffer_fastCover()` (`fastcover.c:604`), listed in `THIRD_PARTY_NOTICES.txt` and to be removed once fixed upstream |
| LZ4 | 1.10.0 | BSD-2-Clause for `lib/` — `lib/LICENSE`; rest GPL-2.0+ — root `LICENSE` | `lib/lz4.c`, `lz4hc.c` only | C sources | core / P | fast codec, **pinned encoder** for `lz4-rebuild` (D-0085) | split license: `programs/` never linked |
| Brotli | 1.2.1 | MIT — `LICENSE` | `c/common`, `c/enc`, `c/dec` | C sources | core / P | text codec | 1.2.0 chosen over 1.1.0 (newer decoder hardening); 1.2.1 for CVE-2026-111497 (D-0055) |
| liblzma (XZ Utils) | 5.8.4 | 0BSD for liblzma — `COPYING` | `src/liblzma/**` | C sources, own config.h | core / P | LZMA2 and raw LZMA1 (`lzma`, `0x0010`) decoding, **pinned encoder** for `xz-rebuild` and `lzma-rebuild` (D-0085, D-0086); its BCJ converters cross-check the block filters in tests | not 5.6.0/5.6.1 (CVE-2024-3094); 5.8.1 fixes CVE-2025-31115; 5.8.3 CVE-2026-34743; 5.8.4 GHSA-5qpq-xqfv-j9pg |
| libdeflate | 1.24 | MIT — `COPYING` | `lib/**` | C sources | core / P | fast whole-buffer DEFLATE codec | |
| zlib (reference) | 1.3.1 | Zlib — `LICENSE` | all library sources | C sources, symbol-prefixed | core / P | **pinned encoder** for DEFLATE reconstruction ([docs/format/compatibility.md](format/compatibility.md)) | archive SHA-256 matches zlib.net publication |
| Brunsli | commit c18b962 (2026-09-10) | MIT — `LICENSE` | `c/common/*.cc`, `c/dec/*.cc`, `c/enc/*.cc` | C++ sources, empty export macro | core / P | **pinned decoder** for lossless JPEG repacking (D-0028) | commit archive pinned by SHA-256: the only release (v0.1, 2020) predates 115 commits of decoder hardening; uses the project's brotli |
| Snappy | 1.3.1 | BSD-3-Clause — `COPYING` | `snappy*.cc` | C++ sources, own config | core / P | low-latency codec | 1.3.1 for the decompressor overflow fix of 1.3.0 (D-0055) |
| libbsc | 3.4.1 | Apache-2.0 — `LICENSE`; embedded libsais Apache-2.0 | `libbsc/**` minus CUDA | C++ sources, OpenMP off | core / P | block-sorting codec | built without OpenMP and CUDA for deterministic, dependency-free builds; 3.4.1 for its decoder fixes (D-0055) |
| bzip2 | 1.0.8 | bzip2-1.0.6 (BSD-style) — `LICENSE` | `blocksort.c huffman.c crctable.c randtable.c compress.c decompress.c bzlib.c` | C sources | extended / P | BWT codec and **pinned encoder** for `bzip2-rebuild` (D-0058) | SHA-256 matches sourceware publication |
| LZMA SDK | 25.01 | Public domain — `DOC/lzma-sdk.txt` | `C/Ppmd7.c`, `C/Ppmd7Dec.c`, `C/Ppmd7Enc.c` (through a wrapper), `C/Bra.c`, `C/Bra86.c`, `C/Delta.c`, `C/Bcj2.c`, `C/Bcj2Enc.c`, `C/LzmaEnc.c`, `C/Lzma2Enc.c`, `C/LzFind.c`, `C/LzFindMt.c` (through a wrapper), `C/LzFindOpt.c`, `C/Threads.c`, `C/CpuArch.c` (the encoder's match finder may use a second thread, D-0113; the others are built with `Z7_ST`) | C sources | extended / P | PPMd (variant H) codec; branch converters and delta filter (D-0026); BCJ2 transform (D-0056); 7-Zip's LZMA2 encoder for the lzma2 codec (D-0066) | only these sources are compiled |
| libzpaq | 7.15 | Unlicense (public domain) + MIT for embedded libdivsufsort-lite — `COPYING`, `libzpaq.cpp` header | `libzpaq.cpp` | C++ source, `NOJIT` | extended / P | context-mixing high-ratio codec for Extreme profile | built with `NOJIT` so decoding is a portable integer interpreter |
| Zopfli | 1.0.3 | Apache-2.0 — `COPYING`, file headers | `src/zopfli/` blocksplitter, cache, deflate, hash, katajainen, lz77, squeeze, tree, util (not the gzip/zlib containers, the command-line tool, or zopflipng) | C sources | extended / P | exhaustive DEFLATE encoder of codec `zopfli` (D-0059) | encoder only, libdeflate decodes; ends the process when an allocation fails (L-033) |
| LZFSE | 1.0 | BSD-3-Clause — `LICENSE` | `src/lzfse_{decode,decode_base,encode,encode_base,fse}.c`, `src/lzvn_{decode,encode}_base.c` | C sources plus a decode entry point (cmake/deps/lzfse_decode_exact.c) | extended / P | LZFSE codec (D-0059) | the entry point calls the library's `lzfse_decode` and reports the bytes read, which `lzfse_decode_buffer` does not; the last release (2017), two documentation commits since |
| Kanzi (kanzi-cpp) | 2.6.0 | Apache-2.0 — `LICENSE`, file headers | `src/**` minus `app/` (command-line tool), `test/`, `api/` (C API), `msvc/` | C++ sources | extended / P | Kanzi codec, levels 0-9 (D-0059) | the adapter checks the stream header before the library allocates; 2.6.0 replaced 2.5.3, whose decoder corrupted the heap on a mutated stream (D-0059) |
| libFLAC | 1.5.0 | BSD-3-Clause — `COPYING.Xiph` (the tools, not built, are GPL) | `src/libFLAC/` bitmath, bitreader, bitwriter, cpu, crc, fixed, float, format, lpc, md5, memory, metadata_iterators, metadata_object, stream_decoder, stream_encoder, stream_encoder_framing, window, and on Windows `src/share/win_utf8_io` (no intrinsics files, Ogg, libFLAC++, or tools) | C sources with a fixed configuration header and a forced include of portable `cosf` and `log` (cmake/deps/flac/) | extended / P | FLAC encoder and decoder of the wav-flac transform (D-0060) | built with `FLAC__NO_ASM` so the encoder's stream does not depend on the processor or the C library; the latest release (2025-02-11) |
| TAK-X | 2.18.0 | MIT — `LICENSE` (`src/tak_compat`, not built, is LGPL-2.1-or-later) | `src/takx/` takx_c, codec, decode, decorrelate, encode, float, lpc, nlms, predictor, psycho, subframe (not the programs, the converters, or `src/tak_compat`) | C++ sources | extended / P | TAK-X encoder and decoder of the wav-takx transform (D-0099) | by the author of Packer; the encoder's stream is the same on every platform and with every number of threads (upstream checks this for each release); needs floating point without contraction |
| CharLS | 2.4.5 | BSD-3-Clause — `LICENSE.md` | `src/*.cpp` (the library: no tests, samples, benchmark, or fuzzing harness) | C++ sources, `CHARLS_STATIC` | extended / P | JPEG-LS (ISO/IEC 14495-1) encoder and decoder of png-unfilter's JPEG-LS form (D-0068) | archive SHA-256 recorded from the tag's source archive (the release has no signed assets); the latest release (2026-10-12), which fixes GHSA-mqrg-gfc8-73ff and GHSA-vx55-856r-qqxw; its encoder loses alpha values in the 4-component sample-interleave mode, which Packer neither writes nor accepts (D-0068) |
| libwebp | 1.6.0 | BSD-3-Clause — `COPYING`, `PATENTS` | `src/dec/*.c`, `src/dsp/*.c`, `src/enc/*.c`, `src/utils/*.c` | C sources, fixed `webp/config.h` (`WEBP_HAVE_SSE2=1` on x86-64) | extended / P | lossless WebP (`VP8L`, RFC 9649) pixel coder in `image-filter` v2, **pinned encoder** for `webp-rebuild`, and `webp_reencode` (D-0087) | fixed DSP target set ensures bit-identical `VP8L` output across clang-cl, MSVC, and GCC |
| Highway | 1.4.0 | Apache-2.0 — `LICENSE` | `hwy/aligned_allocator.cc`, `hwy/targets.cc`, `hwy/abort.cc`, `hwy/per_target.cc`, `hwy/print.cc` | C++ sources, `HWY_COMPILE_ONLY_STATIC`, `HWY_BASELINE_TARGETS=HWY_SSE2` on x86-64 | core / P | portable SIMD backend for `libjxl` (D-0087) | single static baseline target guarantees cross-compiler bit-identical JXL output |
| skcms | commit 96d9171 (2025-09-16) | BSD-3-Clause — `LICENSE` | `skcms.cc`, `skcms_TransformBaseline.cc` | C++ sources (`SKCMS_DISABLE_HSW`, `SKCMS_DISABLE_SKX`) | core / P | ICC color profile parser/transformer for `libjxl` (D-0087) | baseline transform only for deterministic cross-CPU behavior |
| libjxl | 0.13.0 | BSD-3-Clause + royalty-free patent grant — `LICENSE`, `PATENTS` | `lib/jxl/*.cc` minus test/gbench/box_test sources | C++ sources, `JXL_STATIC_DEFINE`, generated `jxl_export.h` / `jxl_cms_export.h` | core / P | ISO/IEC 18181 lossless JPEG transcoding + `jBRD` reconstruction (`jpeg-jxl`, resolves `L-016`), lossless Modular pixel coder (`image-filter` v2), **pinned encoder** for `jxl-rebuild`, and `jxl_reencode` (D-0087) | reuses Packer's `brotli`, `highway`, and `skcms`; bounded `JxlMemoryManager` via `CappedAllocator` |
| BLAKE3 | 1.8.2 | CC0-1.0 OR Apache-2.0 (OR Apache-2.0 WITH LLVM-exception) — `LICENSE_*` | `c/blake3*.c` incl. SSE2/SSE4.1/AVX2/AVX-512 intrinsics | C sources | core / P | 256-bit content digests, dedup addressing | runtime CPU dispatch with portable fallback |
| xxHash | 0.8.3 | BSD-2-Clause — `LICENSE` | `xxhash.h` (header-only) | header | core / P | XXH3-64 structure checksums and XXH32 LZ4 frame checksums (chunk boundaries use a gear hash, D-0034, D-0085) | |
| libsodium | 1.0.22 | ISC — `LICENSE` | `src/libsodium/**/*.c` (the file list of its MSVC project) | C sources with the MSVC project's `version.h`, `SODIUM_STATIC` | core / P | archive encryption: Argon2id, XChaCha20-Poly1305, `crypto_kdf`, guarded key memory (D-0067) | archive SHA-256 matches the release; 1.0.21 and later fix CVE-2025-69277 |
| nlohmann/json | 3.12.0 | MIT — `LICENSE.MIT` | `single_include/nlohmann/json.hpp` | header | core / P | profiles, configuration, JSON CLI output | |
| SDL3 | 3.4.16 | Zlib — `LICENSE.txt` | SDL3 static library (video, events, render, dialog; audio/joystick/haptic/sensor/camera disabled) | upstream CMake, `SDL_STATIC=ON` | core / P | windowing, input, renderer with software fallback, native file dialogs | loads OS display/GPU components at run time (platform-system exception) |
| Dear ImGui (docking) | 1.92.9-docking | MIT — `LICENSE.txt` | core + SDL3 platform + SDL_Renderer backends | C++ sources | core / P | GUI toolkit | Test Engine (separate license) not used |
| ImPlot | 1.0 | MIT — `LICENSE` | `implot*.cpp` | C++ sources | core / P | charts | |
| GoogleTest | 1.17.0 | BSD-3-Clause | gtest/gmock | C++ sources | test-only | unit tests | never shipped |

## Evaluated and not integrated (with reason)

| Project | License (source) | Decision | Evidence / rationale |
|---|---|---|---|
| zlib-ng | Zlib (GitHub metadata) | excluded (redundant) | libdeflate covers fast whole-buffer DEFLATE; reference zlib is required for reconstruction; a third DEFLATE implementation adds binary size and a symbol-collision surface (`full.StaticLink.NoDuplicateSymbols`) without a capability. |
| BZip3 | LGPL-3.0 (GitHub metadata) | excluded from P; E integration deferred | LGPL static-linking obligations (relinkable objects) not set up; libbsc provides the block-sorting capability under Apache-2.0. Recorded L-004. |
| Precomp (precomp-cpp) | Apache-2.0 | technique re-implemented natively | Program-oriented code with global state; last release 0.4.7 (2019). Its zlib-parameter reconstruction technique is implemented natively on the pinned reference zlib (D-0006). |
| preflate-rs | Apache-2.0 | infeasible in this environment | Requires a Rust toolchain (`D-0006`, `D-0030`); C/C++ build stays single-toolchain with native zlib/libdeflate/Zopfli fallback (`L-003`). |
| preflate (C++) | Apache-2.0 | not integrated (D-0030) | Last pushed 2018-09-29, no releases, no upstream fuzzing; its DEFLATE re-implementation would become a pinned encoder parsing untrusted correction data. Measured need: one of two Windows PNGs is a near miss for zlib 1.3.1 (L-003). |
| packJPG, packMP3, packARC | LGPL-3.0 | excluded from P | License; packJPG last pushed 2020. Recorded L-005. (`libjxl` 0.13.0 and Brunsli cover lossless JPEG repacking under permissive licenses; D-0028, D-0087.) |
| CMIX, PAQ8 family | GPL | excluded from P and E | GPL; determinism across compilers unproven. libzpaq provides a public-domain context-mixing codec instead. |
| FastCDC implementations | various | technique implemented natively (D-0034) | The algorithm (gear rolling hash with normalized chunking, Xia et al., USENIX ATC 2016) is about 40 lines in src/engine/dedup.cpp. The maintained stand-alone implementation is the Rust crate `fastcdc`, which needs a Rust toolchain (`D-0006`); other implementations are embedded in larger deduplication systems. Boundaries are tested for independence from how a stream is fed and for resynchronization after insertions. |
| HDiffPatch | MIT (repository files) | not integrated (redundant) | Binary delta is provided by Zstandard prefix referencing (`ZSTD_CCtx_refPrefix`, window spanning the base, long-distance matching, as `zstd --patch-from`) with the base stream as the block's dependency (D-0008, D-0036). Not benchmarked: it is not among the fetched dependencies (D-0036 evaluation). |
| xdelta3 | Apache-2.0 (3.1+) / GPL (older) | not integrated (redundant) | Same as HDiffPatch; VCDIFF would add a second patch-format parser of untrusted input. |
| Blosc2 | BSD-3-Clause | not integrated | Byte/bit shuffle are implemented natively as small, fully specified transforms (D-0009); Blosc2's container and codecs would duplicate existing ones. |
| libmagic (file) | BSD-2-Clause | not integrated | POSIX-oriented build, runtime regex engine and compiled `magic.mgc` database; an owned, embedded signature engine with structural validators is used (D-0005). |
| libarchive, libzip, minizip-ng | BSD/Zlib | not integrated | Reconstruction needs raw stream offsets and exact compressed bytes, which these readers do not expose; small owned parsers for ZIP/gzip/zlib/PNG locate DEFLATE streams. Fewer parsers = smaller attack surface ([docs/threat-model.md](threat-model.md)). |
| libpng, libjpeg-turbo, libtiff, libavif, libheif, LibRaw, giflib | various | not integrated | Decoding pixels does not enable bit-exact repacking; identification uses owned signatures (`libwebp` 1.6.0 and `libjxl` 0.13.0 are integrated above for lossless WebP and JPEG XL repacking, D-0087). |
| FFmpeg, libsndfile, libopus, libogg, WavPack | LGPL/GPL/BSD | not integrated | Decoding lossy media does not enable bit-exact repacking (`libFLAC` 1.5.0 is integrated above for lossless PCM WAVE repacking, D-0060). |
| qpdf, pugixml, libxml2, simdjson, SQLite, LIEF | various | not integrated | No processing decision or verified inverse depends on them; generic DEFLATE scanning covers PDF Flate streams. |
| LZHAM, CSC | various permissive | not integrated | Redundant with the integrated portfolio; LZHAM unmaintained. (Zopfli, LZFSE, and Kanzi, listed here until D-0059, are integrated.) |
| OpenSSL | Apache-2.0 | not integrated (D-0067) | libsodium provides every primitive archive encryption needs (Argon2id, XChaCha20-Poly1305, key derivation, guarded memory) behind a small API with no algorithm negotiation; OpenSSL would add a far larger library and build for the same functions. |

## License impact of first-party license options

| First-party license | Effect on permitted dependency set |
|---|---|
| All rights reserved / proprietary (default) | Permissive set only (as above). LGPL components would require relinkable objects; GPL excluded. |
| MIT / BSD / Apache-2.0 | Same permissive set; Apache-2.0 NOTICE handling required for libbsc, BLAKE3 (if Apache branch chosen; CC0 branch used). On Linux, `linux-musl-static` links against MIT-licensed musl rather than static LGPL glibc. |
| LGPL-3.0 | Could add BZip3, packJPG, packMP3 to the extended build. |
| GPL-3.0 | Could add PAQ8/CMIX to an experimental build (subject to determinism verification). |

## Third-party notices (D-0043)

At configure time `cmake/PackerNotices.cmake` writes THIRD_PARTY_NOTICES.txt
from the fetched, hash-verified sources: for every manifest entry that is
not test-only and is part of the build, its version, SPDX expression,
homepage, purpose, and license text (the file that applies to the parts
linked, e.g. `lib/LICENSE` for lz4, `COPYING.0BSD` for liblzma, the CC0
text for BLAKE3, the public-domain statement of `DOC/lzma-sdk.txt` for the
LZMA SDK). A shipped dependency without a mapped, non-empty license text
stops the configuration. The text is embedded in the executables
(`packer notices`, GUI About), copied beside them, and packaged by
`scripts/package.cmake`.

## Counsel review items

- Brotli, Snappy, libbsc, zstd: patent clauses (none known to restrict use).
- libjxl patent grant (integrated in D-0087).
- Product name collision (checked before public release).

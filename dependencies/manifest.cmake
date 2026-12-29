# Single source of truth for third-party dependencies.
#
# Every entry is pinned to an upstream release archive and its SHA-256.
# The build downloads each archive once into PACKER_DEPS_DOWNLOAD_DIR
# (default: <repo>/.deps/dl) and verifies the hash on every configure, so a
# pre-populated cache builds without network access.
#
# Fields: NAME VERSION URL SHA256 SPDX TIER (core|extended|experimental|test)
#         DIST (permissive|extended|experimental|test-only) HOMEPAGE MECHANISM PURPOSE
# This file is read by CMake (packer_dep); cmake/PackerNotices.cmake and
# cmake/PackerSbom.cmake turn it into THIRD_PARTY_NOTICES.txt and the SPDX
# SBOM. Audit evidence: docs/dependency-audit.md.

set(_M "downloaded at configure (pinned SHA-256), built from source as part of the build")

packer_dep(NAME googletest VERSION 1.17.0
  URL https://github.com/google/googletest/releases/download/v1.17.0/googletest-1.17.0.tar.gz
  SHA256 65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
  SPDX BSD-3-Clause TIER test DIST test-only
  HOMEPAGE https://github.com/google/googletest MECHANISM "${_M} (tests only, not shipped)"
  PURPOSE "Unit-test framework")

packer_dep(NAME zstd VERSION 1.6.0
  URL https://github.com/facebook/zstd/releases/download/v1.6.0/zstd-1.6.0.tar.gz
  SHA256 2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8
  SPDX BSD-3-Clause TIER core DIST permissive
  HOMEPAGE https://github.com/facebook/zstd MECHANISM "${_M}"
  PURPOSE "Zstandard codec, dictionary training, prefix-referenced delta")

packer_dep(NAME lz4 VERSION 1.10.0
  URL https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz
  SHA256 537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
  SPDX BSD-2-Clause TIER core DIST permissive
  HOMEPAGE https://github.com/lz4/lz4 MECHANISM "${_M}; lib/ only"
  PURPOSE "LZ4 and LZ4-HC codecs")

packer_dep(NAME brotli VERSION 1.2.1
  URL https://github.com/google/brotli/archive/refs/tags/v1.2.1.tar.gz
  SHA256 98d35d11a78dc453aebb7d10c3748f3f73ff78c8267c0dc697b8631f67bf7e8f
  SPDX MIT TIER core DIST permissive
  HOMEPAGE https://github.com/google/brotli MECHANISM "${_M}"
  PURPOSE "Brotli codec")

packer_dep(NAME xz VERSION 5.8.4
  URL https://github.com/tukaani-project/xz/releases/download/v5.8.4/xz-5.8.4.tar.gz
  SHA256 0014c7886930454fe8bd4228665b51af55eeae560ea135c9c4cd33f55b2591d9
  SPDX 0BSD TIER core DIST permissive
  HOMEPAGE https://tukaani.org/xz/ MECHANISM "${_M}; liblzma only"
  PURPOSE "LZMA2 and raw LZMA1 (0x0010) decoding, pinned encoder for xz-rebuild and lzma-rebuild; BCJ converters cross-check block filters in tests")

packer_dep(NAME libdeflate VERSION 1.24
  URL https://github.com/ebiggers/libdeflate/releases/download/v1.24/libdeflate-1.24.tar.gz
  SHA256 a0dda1c4b804742066db07b9510876edd09cc0ca06cdc32c5dfe1b2016a26463
  SPDX MIT TIER core DIST permissive
  HOMEPAGE https://github.com/ebiggers/libdeflate MECHANISM "${_M}"
  PURPOSE "Fast whole-buffer DEFLATE codec")

packer_dep(NAME zlib VERSION 1.3.1
  URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
  SHA256 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
  SPDX Zlib TIER core DIST permissive
  HOMEPAGE https://zlib.net MECHANISM "${_M}; symbol-prefixed (Z_PREFIX)"
  PURPOSE "Pinned reference DEFLATE encoder for bit-exact reconstruction")

packer_dep(NAME snappy VERSION 1.3.1
  URL https://github.com/google/snappy/archive/refs/tags/1.3.1.tar.gz
  SHA256 893f708a0bf4b5529d555ffcee390e940e932fcf90261f682604475a76cd0247
  SPDX BSD-3-Clause TIER core DIST permissive
  HOMEPAGE https://github.com/google/snappy MECHANISM "${_M}"
  PURPOSE "Snappy codec")

packer_dep(NAME libbsc VERSION 3.4.1
  URL https://github.com/IlyaGrebnov/libbsc/archive/refs/tags/v3.4.1.tar.gz
  SHA256 49c98200c0cf7bb942bc0313afb28c7a775f843532b2ced80bbf57ecae2090d4
  SPDX Apache-2.0 TIER core DIST permissive
  HOMEPAGE https://github.com/IlyaGrebnov/libbsc MECHANISM "${_M}; no OpenMP, no CUDA"
  PURPOSE "Block-sorting codec (BWT/ST + QLFC)")

packer_dep(NAME bzip2 VERSION 1.0.8
  URL https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz
  SHA256 ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269
  SPDX bzip2-1.0.6 TIER extended DIST permissive
  HOMEPAGE https://sourceware.org/bzip2/ MECHANISM "${_M}"
  PURPOSE "bzip2 codec")

packer_dep(NAME lzmasdk VERSION 25.01
  URL https://www.7-zip.org/a/lzma2501.7z
  SHA256 cbc3babd589d971e45971d787ff100be8aaa5eab15b2694497ec3e447009e1f2
  SPDX LicenseRef-Public-Domain TIER extended DIST permissive
  HOMEPAGE https://www.7-zip.org/sdk.html MECHANISM "${_M}; PPMd, branch-converter, delta, BCJ2, and LZMA/LZMA2 encoder sources only (C/Ppmd7*.c, Bra*.c, Delta.c, Bcj2*.c, Lzma*.c, LzFind*.c, CpuArch.c)"
  PURPOSE "PPMd variant H codec, BCJ and delta block filters, BCJ2 transform, and LZMA1/LZMA2 encoders")

packer_dep(NAME zpaq VERSION 7.15
  URL https://github.com/zpaq/zpaq/archive/refs/tags/7.15.tar.gz
  SHA256 64280d86cd38ad5ebc1c6415b17eb09ee292078d772176b90e16287687191efe
  SPDX "Unlicense AND MIT" TIER extended DIST permissive
  HOMEPAGE http://mattmahoney.net/dc/zpaq.html MECHANISM "${_M}; libzpaq only, NOJIT"
  PURPOSE "ZPAQ context-mixing codec (Extreme profile)")
packer_dep(NAME brunsli VERSION 0.1-c18b962
  URL https://github.com/google/brunsli/archive/c18b9625ef045b0b89ebb4439ae2339e2160df71.tar.gz
  SHA256 dfc22b0090ea90767879507bc8aaa90991a268554c4adf37c7808a895ba1b7a9
  SPDX MIT TIER core DIST permissive
  HOMEPAGE https://github.com/google/brunsli MECHANISM "${_M}; commit archive (no release since v0.1, 2020); c/common, c/dec, c/enc"
  PURPOSE "Lossless JPEG repacking (pinned decoder for exact JPEG reconstruction)")

packer_dep(NAME zopfli VERSION 1.0.3
  URL https://github.com/google/zopfli/archive/refs/tags/zopfli-1.0.3.tar.gz
  SHA256 e955a7739f71af37ef3349c4fa141c648e8775bceb2195be07e86f8e638814bd
  SPDX Apache-2.0 TIER extended DIST permissive
  HOMEPAGE https://github.com/google/zopfli MECHANISM "${_M}; the DEFLATE encoder only (no zopflipng)"
  PURPOSE "Zopfli codec (DEFLATE encoder; libdeflate decodes)")

packer_dep(NAME lzfse VERSION 1.0
  URL https://github.com/lzfse/lzfse/archive/refs/tags/lzfse-1.0.tar.gz
  SHA256 cf85f373f09e9177c0b21dbfbb427efaedc02d035d2aade65eb58a3cbf9ad267
  SPDX BSD-3-Clause TIER extended DIST permissive
  HOMEPAGE https://github.com/lzfse/lzfse MECHANISM "${_M}; library sources only"
  PURPOSE "LZFSE codec")

packer_dep(NAME kanzi VERSION 2.6.0
  URL https://github.com/flanglet/kanzi-cpp/archive/refs/tags/2.6.0.tar.gz
  SHA256 fc031685ede00321b4ba09e4c451564e35d9e7339ea67dfb3278a8dd4cfddfd9
  SPDX Apache-2.0 TIER extended DIST permissive
  HOMEPAGE https://github.com/flanglet/kanzi-cpp MECHANISM "${_M}; library sources only (no application, tests, or C API)"
  PURPOSE "Kanzi codec")

packer_dep(NAME flac VERSION 1.5.0
  URL https://github.com/xiph/flac/releases/download/1.5.0/flac-1.5.0.tar.xz
  SHA256 f2c1c76592a82ffff8413ba3c4a1299b6c7ab06c734dee03fd88630485c2b920
  SPDX BSD-3-Clause TIER extended DIST permissive
  HOMEPAGE https://xiph.org/flac/ MECHANISM "${_M}; libFLAC only (no libFLAC++, tools, or Ogg support)"
  PURPOSE "WAVE PCM audio as FLAC (wav-flac transform)")

packer_dep(NAME takx VERSION 2.17.0
  URL https://github.com/mkduncan/TAKX-Audio-Codec/archive/refs/tags/v2.17.0.tar.gz
  SHA256 56b1a77db998bea12cef787069c2ec3d9d98d2ab57514adfa2b74fa6f53fa5a3
  SPDX MIT TIER extended DIST permissive
  HOMEPAGE https://github.com/mkduncan/TAKX-Audio-Codec MECHANISM "${_M}; TAK-X library sources only, all MIT (no TAK 2.3.3 compatibility code, programs, or converters)"
  PURPOSE "WAVE PCM audio as TAK-X (wav-takx transform)")

packer_dep(NAME blake3 VERSION 1.8.2
  URL https://github.com/BLAKE3-team/BLAKE3/archive/refs/tags/1.8.2.tar.gz
  SHA256 6b51aefe515969785da02e87befafc7fdc7a065cd3458cf1141f29267749e81f
  SPDX "CC0-1.0 OR Apache-2.0" TIER core DIST permissive
  HOMEPAGE https://github.com/BLAKE3-team/BLAKE3 MECHANISM "${_M}; C implementation"
  PURPOSE "BLAKE3-256 content digests and content addressing")

packer_dep(NAME xxhash VERSION 0.8.3
  URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz
  SHA256 aae608dfe8213dfd05d909a57718ef82f30722c392344583d3f39050c7f29a80
  SPDX BSD-2-Clause TIER core DIST permissive
  HOMEPAGE https://github.com/Cyan4973/xxHash MECHANISM "${_M}; header-only"
  PURPOSE "XXH3-64 structure checksums")

packer_dep(NAME charls VERSION 2.4.5
  URL https://github.com/team-charls/charls/archive/refs/tags/2.4.5.tar.gz
  SHA256 b55c742ef96b5e9d63f813a75d0ba29944302abb5a6ab59756ad61fa017b1dd3
  SPDX BSD-3-Clause TIER extended DIST permissive
  HOMEPAGE https://github.com/team-charls/charls MECHANISM "${_M}; the library sources only"
  PURPOSE "JPEG-LS (ISO/IEC 14495-1) coding of PNG pixels (png-unfilter)")

packer_dep(NAME libwebp VERSION 1.6.0
  URL https://github.com/webmproject/libwebp/archive/refs/tags/v1.6.0.tar.gz
  SHA256 93a852c2b3efafee3723efd4636de855b46f9fe1efddd607e1f42f60fc8f2136
  SPDX BSD-3-Clause TIER extended DIST permissive
  HOMEPAGE https://developers.google.com/speed/webp MECHANISM "${_M}; libwebp, libwebpdemux, libwebpmux, and sharpyuv C sources"
  PURPOSE "WebP lossless (VP8L, RFC 9649) pixel coding and bit-exact WebP stream reconstruction")

packer_dep(NAME highway VERSION 1.4.0
  URL https://github.com/google/highway/archive/refs/tags/1.4.0.tar.gz
  SHA256 e72241ac9524bb653ae52ced768b508045d4438726a303f10181a38f764a453c
  SPDX "Apache-2.0 OR BSD-3-Clause" TIER core DIST permissive
  HOMEPAGE https://github.com/google/highway MECHANISM "${_M}; core SIMD library, static baseline target"
  PURPOSE "Portable SIMD primitives used by libjxl")

packer_dep(NAME skcms VERSION 2025.09.16-96d9171
  URL https://github.com/google/skcms/archive/96d9171c94b937a1b5f0293de7309ac16311b722.tar.gz
  SHA256 9bb4b5bba0b7c04f6c2bce9ff713d61e23c9a20c4945161ae16290498ad74627
  SPDX BSD-3-Clause TIER core DIST permissive
  HOMEPAGE https://skia.googlesource.com/skcms MECHANISM "${_M}; pinned commit archive, portable baseline"
  PURPOSE "ICC color-profile parser used by libjxl")

packer_dep(NAME libjxl VERSION 0.13.0
  URL https://github.com/libjxl/libjxl/archive/refs/tags/v0.13.0.tar.gz
  SHA256 24d18c9af2d1f5a17730b3f8d3f70a5c16e5ac303f5d9d5fe9dc00cf7ca82af2
  SPDX BSD-3-Clause TIER core DIST permissive
  HOMEPAGE https://github.com/libjxl/libjxl MECHANISM "${_M}; lib/jxl encoder, decoder, JPEG reconstruction, boxes, and CMS"
  PURPOSE "JPEG XL (ISO/IEC 18181) lossless JPEG transcoding, modular pixel coding, and stream reconstruction")

packer_dep(NAME libsodium VERSION 1.0.22
  URL https://download.libsodium.org/libsodium/releases/libsodium-1.0.22.tar.gz
  SHA256 adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349
  SPDX ISC TIER core DIST permissive
  HOMEPAGE https://libsodium.org MECHANISM "${_M}; every source of src/libsodium as one static library"
  PURPOSE "Archive encryption: Argon2id key derivation, XChaCha20-Poly1305, protected key memory")

packer_dep(NAME nlohmann_json VERSION 3.12.0
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  SHA256 42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
  SPDX MIT TIER core DIST permissive
  HOMEPAGE https://github.com/nlohmann/json MECHANISM "${_M}; header-only"
  PURPOSE "Profiles, configuration, JSON output")

packer_dep(NAME sdl3 VERSION 3.4.16
  URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.16/SDL3-3.4.16.tar.gz
  SHA256 7322236cd12090c3eb40b9728be4d49c76f66ad17d04369584d4ecad5cf77c68
  SPDX Zlib TIER core DIST permissive
  HOMEPAGE https://www.libsdl.org MECHANISM "${_M}; upstream CMake, static, unused subsystems off"
  PURPOSE "Windowing, input, renderer with software fallback, file dialogs")

packer_dep(NAME imgui VERSION 1.92.9-docking
  URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9-docking.tar.gz
  SHA256 61f2ec7ef19702e47689b77cc602e3aeeda423941bfbc5d8ecb6a02d05a9dd73
  SPDX MIT TIER core DIST permissive
  HOMEPAGE https://github.com/ocornut/imgui MECHANISM "${_M}"
  PURPOSE "Immediate-mode GUI toolkit with docking")

packer_dep(NAME implot VERSION 1.0
  URL https://github.com/epezent/implot/archive/refs/tags/v1.0.tar.gz
  SHA256 e4a9db64eef7bcc604e2a5ea380af124eb97aa3e8a6a96330079c88add0f7e93
  SPDX MIT TIER core DIST permissive
  HOMEPAGE https://github.com/epezent/implot MECHANISM "${_M}"
  PURPOSE "Charts in the GUI")

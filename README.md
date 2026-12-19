# Packer

[![CI](https://github.com/mkduncan/Packer/actions/workflows/ci.yml/badge.svg)](https://github.com/mkduncan/Packer/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++23](https://img.shields.io/badge/C%2B%2B-23%20%2F%2026-00599C.svg)](CMakePresets.json)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64%20%7C%20Linux%20x86--64-lightgrey.svg)](docs/build.md)

**Packer** is an intelligent, content-aware lossless archiver and repacker written in modern C++23. It ships as two fully static, zero-dependency, completely offline executables — a command-line tool (`packer`) and a desktop application (`packer-gui`) — backed by a shared static engine (`packer_engine`).

Unlike conventional archivers that treat every input as an opaque byte stream, Packer inspects files across **1,979 recognized formats** (126 hand-written detectors, 1,415 content signatures and refinements, 433 text formats by extension, and 5 extension-hint/fallback keys; about 94 select format-specific processing), recursively unpacks supported containers and **17 reversible stream transforms** (DEFLATE across zlib/libdeflate/Zopfli, Zstandard, LZ4, XZ, bzip2, Brotli, Snappy framed, lzip, `.lzma`, JPEG via Brunsli and JPEG XL `jBRD`, PNG, lossless WebP, lossless JPEG XL, BMP/TGA/PGM/PPM, WAV/AIFF/AIFC, ZIP/ZIP64, TAR/PAX, CPIO, ISO 9660, `.deb`, RPM, `.pak`, `.wad`, `.pck`, `ar`/`.lib`, and embedded compressed asset frames), deduplicates identical and similar content across files and containers, and runs a ten-stage adaptive per-block optimizer over **16 codecs** and **16 reversible block filters** to produce compact, independently decodable `.pkra` archives.

Every transformed representation is inverted and verified against the original bytes before it is committed, and every file is BLAKE3-256 verified on extraction before receiving its final name.

---

## Highlights & Benchmark Results

Measured at `0.2.0` (`scripts/bench-baselines.py`, 3 interleaved rounds on Intel Core i5-1135G7, 8 logical processors, 16 GiB RAM, Windows 10; every archive verified bit-exact; full timings, memory, tool versions, and ablation tables in [docs/benchmarks.md](docs/benchmarks.md)):

| Corpus | Raw Size | `packer Maximum` (size / create / extract) | Best External Baseline (size / create / extract) | Size vs. Best Baseline |
|---|---:|---:|---:|---:|
| **`silesia`** *(public standard corpus, 12 files)* | 211,938,580 B | **44,930,162 B** (21.20%) · 119.4 s / 18.6 s | `7-Zip -mx=9`: 48,688,183 B (22.97%) · 126.5 s / 4.3 s | **-7.72%** |
| **`binaries`** *(Packer's 4 static executables)* | 65,566,720 B | **8,201,119 B** (12.51%) · 62.0 s / 1.2 s | `7-Zip -mx=9`: 8,240,630 B (12.57%) · 21.1 s / 1.1 s | **-0.48%** |
| **`logs`** *(structured logs)* | 33,554,674 B | **4,599,259 B** (13.71%) · 26.2 s / 9.4 s | `bzip2 -9`: 5,486,016 B (16.35%) · 11.0 s / 6.1 s | **-16.16%** (-22.50% vs. 7-Zip) |
| **`mixed`** *(docs, media, containers)* | 17,041,121 B | **6,358,532 B** (37.31%) · 50.3 s / 2.2 s | `7-Zip -mx=9`: 7,332,635 B (43.03%) · 4.9 s / 0.5 s | **-13.28%** |
| **`public-text`** *(UTF-8 prose)* | 2,928,371 B | **706,381 B** (24.12%) · 9.6 s / 1.0 s | `brotli -q 11`: 769,539 B (26.28%) · 10.3 s / 0.06 s | **-8.21%** (-9.09% vs. 7-Zip) |
| **`sources`** *(C/C++/docs/assets)* | 33,283,838 B | **6,319,738 B** (18.99%) · 181.5 s / 9.1 s | `7-Zip -mx=9`: 6,493,651 B (19.51%) · 14.0 s / 8.5 s | **-2.68%** |

`packer Maximum` produces the smallest archive on **all 6 corpora** (**-0.48% to -16.16%** vs. the best external baseline) while restoring every file bit-exactly. The trade-off is compression and extraction speed: `7-Zip -mx=9` creates archives 2.9–12.9× faster on `binaries`, `mixed`, and `sources` and extracts `silesia` 4.3× faster. On `silesia`, `packer Maximum` and `7-Zip -mx=9` have comparable creation times within run-to-run variance (119.4 ± 6.2 s vs. 126.5 ± 39.8 s) with lower peak creation memory for Packer (1,840 MiB vs. 2,088 MiB), while on `logs` `packer Maximum` had a lower 3-run mean than `7-Zip -mx=9` (26.2 ± 3.8 s vs. 36.4 ± 3.5 s, ~1.96 SD).

<!-- BENCH-CI-START -->
*Reproducible CI benchmark tables (`.github/workflows/bench.yml`) will be generated here once two matching `bench.yml` runs are recorded.*
<!-- BENCH-CI-END -->

---

## Screenshots (`packer-gui`)

| Dashboard & Archive Explorer (3-level nested decomposition tree) |
|---|
| ![Packer GUI Dashboard and Archive Explorer](docs/images/gui-archive.png) |

| Integrated Benchmark Panel & Archive-Size Comparison Chart |
|---|
| ![Packer GUI Benchmark Panel](docs/images/gui-benchmark.png) |

| Live Monitor Panel (Throughput, CPU, Memory & Stage Timing Plots) |
|---|
| ![Packer GUI Live Monitor Panel](docs/images/gui-monitor.png) |

---

## Key Capabilities

### Intelligent Precompression & Recursive Repacking
- **10 bit-exact stream rebuilders** (pinned reference encoders verified by known-answer vectors):
  - `deflate-rebuild` v2 (zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3): ZIP, PNG, zlib, and standalone or arbitrary-offset embedded gzip streams
  - `zstd-rebuild` v3 (zstd 1.6.0): standalone and embedded Zstandard frames, including custom `windowLog` and `LDM`
  - `lz4-rebuild` (lz4 1.10.0): standalone and embedded LZ4 frames
  - `xz-rebuild` v2 (liblzma 5.8.4): standalone and embedded XZ streams, including BCJ/Delta filters and custom dictionary sizes
  - `bzip2-rebuild` (libbzip2 1.0.8): bzip2 streams
  - `brotli-rebuild` (brotli 1.2.1): standard RFC 7932 and Large Window `.br` streams
  - `snappy-rebuild` (snappy 1.3.1): standalone and embedded Snappy framed streams (`sNaPpY`)
  - `lzma-rebuild` (liblzma 5.8.4): `.lz` (`lzip` v1), standalone `.lzma`, and ZIP method 14 LZMA streams
  - `webp-rebuild` (libwebp 1.6.0): lossless WebP (`VP8L`) streams, including extended `VP8X` + `ICCP`/`EXIF`/`XMP ` containers
  - `jxl-rebuild` (libjxl 0.13.0): lossless JPEG XL (`.jxl`) bare codestreams and ISOBMFF containers (8/16-bit, 1–4 channels)
- **7 format-aware reversible transforms** (17 reversible stream transforms total):
  - `jpeg-brunsli` (Brunsli) & `jpeg-jxl` (libjxl 0.13.0 ISO/IEC 18181 `jBRD`): lossless JPEG repacking (~20–22% smaller on typical JPEGs, including standardized ISO/IEC 18181 output usable in preservation profiles)
  - `png-unfilter` (native + CharLS 2.4.5 JPEG-LS): scanline unfiltering and lossless JPEG-LS coding for photographic PNGs
  - `image-filter` v2 (native + CharLS 2.4.5 + libwebp 1.6.0 + libjxl 0.13.0): lossless 2D MED + green subtraction, JPEG-LS, WebP `VP8L`, or 8/16-bit JPEG XL Modular coding for uncompressed BMP, TGA, binary PGM/PPM, and hinted rasters
  - `wav-flac` v2 (libFLAC 1.5.0): lossless PCM WAVE and AIFF/AIFC audio coding
  - `bcj2-x86` (LZMA SDK): 4-stream x86 executable call/jump separation
  - `container-split`: recursive decomposition of TAR (including PAX/GNU), ZIP/ZIP64 (OOXML, ODF, EPUB, JAR, APK, methods 0/8/12/14/93/95), SVR4 CPIO, ISO 9660, Debian `.deb`, RPM, Quake `.pak`, Doom `.wad`, Godot `.pck`, `ar`/`.lib` static archives, and embedded compressed frames inside `.pak`/Parquet/Arrow/SquashFS/binary containers
- **Opt-in content-fidelity mode** (`--set optimization.fidelity=content`): off in all 7 built-in profiles; when explicitly enabled, allows canonical re-encoding via **8 content-fidelity re-encoders** (non-standard PNG, `.gz`, `.zst`, `.bz2`, `.xz`, single-volume ZIP/JAR/OOXML/EPUB/ODF, lossless `.webp`, and lossless `.jxl`) verified by decoded payloads, recording original size and BLAKE3 digest in metadata record `14`.

### Extensible Codec & Filter Portfolio
- **16 compiled block codecs**: `store`, `zstd`, `lz4`, `deflate` (libdeflate), `deflate64` (native), `snappy`, `brotli` (including raw dictionaries & Large Window Brotli up to 1 GiB), `lzma2` (liblzma & 7-Zip LZMA SDK), `lzma` (raw LZMA1 with independent `lc`/`lp`/`pb`), `bzip2`, `bsc` (libbsc), `ppmd` (PPMd var.H), `zpaq`, `zopfli`, `lzfse`, and `kanzi`.
- **16 reversible block filters**: `delta`, `delta-of-delta`, `int-delta`, `xor-delta`, `byte-shuffle`, `bit-shuffle`, `endian-swap`, `rle`, `bcj-x86`, `bcj-arm`, `bcj-armthumb`, `bcj-arm64`, `bcj-riscv`, `bcj-ppc`, `bcj-sparc`, and `bcj-ia64`.
- **1,979 content-identification format keys**: 126 hand-written detectors, 1,415 content signatures and refinements, 433 text formats by extension, and 5 extension-hint/fallback keys (about 94 select format-specific processing), routing files into five content lanes (`text`, `executable`, `object`, `compressed`, `binary`).

### Deduplication, Dictionaries, Delta Coding & Adaptive Optimization
- **Cross-file & intra-container deduplication**: whole-stream sharing plus FastCDC content-defined chunking addressed by BLAKE3-256.
- **Shared dictionaries & binary delta coding**: per-lane Zstandard dictionary training and MinHash similarity detection with bounded delta chains.
- **Ten-stage per-block optimizer**: probes and benchmarks candidate filter+codec pipelines per solid block under hard resource ceilings (memory, decode memory, dictionary size, temp storage, time limits, minimum savings) and seven optimization objectives (`minimize_archive_size`, `balanced`, `maximize_speed`, `fast_extraction`, `minimize_memory`, `constrained_size_fastest`, `custom_weighted`).
- **Parallel execution & block-order I/O**: byte-accurate parallel block scheduling, concurrent contender trials, deterministic multi-threaded archive creation (`--deterministic`), and block-ordered extraction/verification with Belady dead-block cache eviction.

### Desktop GUI & Automation-Ready CLI
- **Desktop GUI (`packer-gui`)**: built on SDL3, Dear ImGui, and ImPlot (with automatic software-renderer fallback for VMs/RDP). Includes Dashboard, Create, Archive Explorer, Algorithms, Transformations, Resources, Strategy Planner, Format Policies, Profiles, Jobs Queue & History, Live Monitor charts, Benchmark suite, Messages log viewer, Self-test, Settings, and About/Notices.
- **CLI (`packer`)**: scriptable subcommands with `--json` reports, `--no-names` redaction, `--explain` per-block decision records, `--background` process priority, stable exit codes (`0`–`6`), and `--existing resume` extraction recovery.

### Security, Integrity & Static Linkage
- **Zero third-party DLLs & zero networking**: all 28 shipped third-party libraries (25 engine + 3 GUI; 29 pinned including test-only GoogleTest) are statically linked from SHA-256-pinned archives (`/MT` on Windows); both executables import only OS libraries and zero networking libraries.
- **Exploit mitigations**: 64-bit high-entropy ASLR, DEP/NX, Control Flow Guard, CET shadow-stack compatibility, and pre-committed 1 MiB thread stacks on Windows (`scripts/verify-hardening.ps1`); on Linux, `scripts/verify-hardening.sh` verifies PIE (`ET_DYN`), non-executable stack (`NX`), and Full RELRO + `BIND_NOW` on `linux-gui`, `linux-clang`, and the zero-glibc `-static-pie` `linux-musl-static` build in GitHub Actions CI ([docs/VERIFICATION.md](docs/VERIFICATION.md)).
- **Fail-closed untrusted-archive handling**: pre-allocation bounds checks, archive-bomb output and free-space limits (`--max-output`), path-traversal/symlink/junction extraction guards, redundant archive indexes, and optional authenticated encryption (`--encrypt`: Argon2id + XChaCha20-Poly1305 via libsodium).

---

## Quick Start

### Command Line (`packer`)

```powershell
# Inspect inputs and estimate compressed size/time across profiles (no archive written)
packer analyze ./my-project --profile Balanced --profile Maximum

# Create a verified archive with the Balanced profile (default)
packer create backup.pkra ./my-project

# Create a maximum-density deterministic repack with per-block optimizer explanations
packer create release.pkra ./assets --profile Maximum --deterministic --explain

# Create an encrypted archive (Argon2id + XChaCha20-Poly1305)
packer create secret.pkra ./private --encrypt

# Opt-in content-fidelity mode (re-encodes non-standard PNG/gz/zst/bz2/xz/ZIP/WebP/JXL; off by default)
packer create media.pkra ./images --profile Maximum --set optimization.fidelity=content

# Verify archive integrity (full decode + BLAKE3 checks, or --structure for fast header/checksum check)
packer verify release.pkra

# Inspect archive structure, stream decomposition tree, or single-entry breakdown
packer inspect release.pkra --tree
packer inspect release.pkra --entry assets/textures/hero.png

# Extract safely (supports --existing fail|skip|overwrite|resume and selective paths)
packer extract release.pkra --output ./restored

# Benchmark codecs, profiles, or feature ablations with byte-for-byte round-trip verification
packer bench ./my-project --compare-profile Quick --compare-profile Balanced --ablate all

# Run built-in known-answer and round-trip self-test
packer selftest

# Get help for any command
packer create --help
```

### Example CLI Session

Real output from `packer 0.2.0` archiving a sample project containing logs (including a duplicate backup), JSON metrics, JPEG fixtures, documentation, and a gzipped tar archive containing a JPEG (starting in `0.2.1`, `--deterministic` omits file timestamps per [D-0088](docs/decision-log.md#d-0088), and starting in `0.2.2` it also omits host identity and disables time deadlines per [D-0090](docs/decision-log.md#d-0090)):

```text
$ packer create sample-project.pkra sample-project --profile Maximum --deterministic
created sample-project.pkra
  10 files, 5 directories, 0 links, 0 hard links
  5849382 bytes -> 196093 bytes (3.35%) in 14.68 s
  3 blocks (1 stored raw): bsc(sorter=0,coder=0,lzp_hash=15,lzp_min_len=72) x1, ppmd(order=36,memory_mib=16) x1, store x1
  post-write verification: passed
  objective: minimize_archive_size: smallest stored size (ties: faster decoding)
  deduplication (fastcdc, 8 KiB average, archive scope, repeats within 65536 KiB of a block left to its codec): 0 repeated chunks (0 bytes), 2 shared streams (2669475 bytes)
  deltas: 0 similar streams, 0 delta-coded (0 bytes), 0 read their base
  transforms: container-split applied to 1 of 1 streams
  transforms: deflate-rebuild applied to 1 of 1 streams
  transforms: jpeg-brunsli applied to 3 of 3 streams

$ packer list sample-project.pkra
dir                   0 2026-12-06 00:39:40 sample-project/
dir                   0 2026-12-06 00:39:40 sample-project/assets/
file              12002 2026-12-06 00:39:40 sample-project/assets/bundle.tar.gz
dir                   0 2026-12-06 00:39:40 sample-project/assets/photos/
file               3169 2026-12-06 00:39:40 sample-project/assets/photos/baseline-444.jpg
file               2187 2026-12-06 00:39:40 sample-project/assets/photos/exif-comment.jpg
file               2361 2026-12-06 00:39:40 sample-project/assets/photos/progressive.jpg
dir                   0 2026-12-06 00:39:40 sample-project/data/
file             487782 2026-12-06 00:39:40 sample-project/data/metrics.json
file            2667114 2026-12-06 00:39:40 sample-project/data/service-backup.log
file            2667114 2026-12-06 00:39:40 sample-project/data/service.log
dir                   0 2026-12-06 00:39:40 sample-project/docs/
file               3290 2026-12-06 00:39:40 sample-project/docs/CONTRIBUTING.md
file               1065 2026-12-06 00:39:40 sample-project/docs/LICENSE
file               3298 2026-12-06 00:39:40 sample-project/docs/README.md

$ packer inspect sample-project.pkra --tree
Archive:         sample-project.pkra
Format:          1.1  (uuid 1bdc253ffae66f954526f429ac0a5645)
Written by:      Packer 0.2.0
Size:            196093 bytes
Entries:         15 (10 files, 5 directories, 0 symlinks, 0 hard links, 0 special)
Content:         5849382 bytes (29.83 times the archive)
Blocks:          3 (3196752 raw -> 193157 stored bytes)
Chunks/streams:  10 / 15 (5 derived, nested 3 levels deep)
Decode memory:   up to 26480040 bytes per block
Deduplication:   0 repeated chunk references (0 bytes), 2 shared stream references (2669475 bytes)
Mandatory:       derived_streams, compact_index
Optional:        redundant_index, deterministic
Methods:
  store            id 0x0000 v1  blocks 1  streams 0  available
  bsc              id 0x0007 v1  blocks 1  streams 0  available
  ppmd             id 0x0009 v1  blocks 1  streams 0  available
  deflate-rebuild  id 0x0080 v2  blocks 0  streams 1  available
  jpeg-brunsli     id 0x0082 v1  blocks 0  streams 3  available
  container-split  id 0x0086 v1  blocks 0  streams 1  available
Decodable here:  yes
Decomposition trees:
  sample-project/assets/bundle.tar.gz
    deflate-rebuild (12002 bytes)
      1: stored (18 bytes)
      2: container-split (30720 bytes)
        2/1: stored (28359 bytes)
        2/2: jpeg-brunsli (2361 bytes)
          2/2/1: stored (1974 bytes)
  sample-project/assets/photos/baseline-444.jpg
    jpeg-brunsli (3169 bytes)
      1: stored (2312 bytes)
  sample-project/assets/photos/exif-comment.jpg
    jpeg-brunsli (2187 bytes)
      1: stored (1540 bytes)
  sample-project/assets/photos/progressive.jpg
    jpeg-brunsli (2361 bytes)
      1: stored (1974 bytes)

$ packer verify sample-project.pkra
full verification passed: 15 entries, 3 blocks, 5849382 bytes checked in 0.08 s

$ packer extract sample-project.pkra --output restored
extracted to restored
  10 files, 5 directories, 0 links, 0 hard links, 0 alternate streams
  5849382 bytes written, 0.10 s
  items: 15 restored, 0 restored with differences, 0 skipped, 0 failed
```

### Desktop Application (`packer-gui`)

```powershell
# Launch the GUI, open an archive, or pre-populate inputs
packer-gui
packer-gui release.pkra
packer-gui ./my-project --software-renderer
```

---

## Built-in Profiles

| Profile | Objective | Solid Block | Typical Use Case |
|---|---|---:|---|
| **`Quick`** | `maximize_speed` | 16 MiB | Fast staging backups and scratch archives |
| **`Balanced`** *(default)* | `balanced` | 32 MiB | General-purpose archival balancing ratio and throughput |
| **`Maximum`** | `minimize_archive_size` | 64 MiB | High-density distribution and repacking |
| **`Extreme`** | `minimize_archive_size` | 256 MiB | Maximum density with 256 MiB LZMA2/LZMA/Zstd/Brotli windows and ZPAQ |
| **`Archive Preservation`** | `balanced` | 16 MiB | Long-term archival using only stable public formats (ISO/IEC 18181 `jpeg-jxl` allowed; no pinned rebuilders) |
| **`Fast Extraction`** | `fast_extraction` | 4 MiB | Write-once, extract-many distributions prioritizing decode speed |
| **`Custom`** | `balanced` | 32 MiB | Starting template (configurable to `custom_weighted` or any objective and policy) |

All 7 built-in profiles enforce bit-exact restoration (`optimization.fidelity = "bytes"`). See [docs/profiles.md](docs/profiles.md) for the complete schema and `--set` override reference.

---

## Building from Source

### Prerequisites & Platform Support

- **Windows x64 (Tier 1, verified locally and in CI)**: Visual Studio 2022 (17.10+) or Visual Studio 2026 with C++ x64 build tools and bundled LLVM (`clang-cl`, `lld-link`, `llvm-lib`), CMake 3.28+, Ninja, Git, and PowerShell 7 (`pwsh`).
- **Linux x86-64 (Tier 2, verified in CI on Ubuntu 24.04 with GCC 14 & Clang 19 and Alpine 3.21 musl with GCC 14.2.0)**: GCC 13+ or Clang 19+, CMake 3.28+, Ninja, and X11/Wayland/OpenGL dev headers for `linux-gui`. All Linux presets — `linux-static-core`, `linux-gui` (including `fast.Gui.OffscreenSmoke`), `linux-clang`, `linux-musl-static` (`-static-pie` with `scripts/verify-static.sh` and `scripts/verify-hardening.sh`), `linux-asan-ubsan`, and `linux-tsan` — are verified in GitHub Actions CI ([docs/VERIFICATION.md](docs/VERIFICATION.md)); interactive desktop Wayland/X11 sessions remain manual ([L-001](docs/known-limitations.md#l-001)).
- **macOS (Tier 3, CLI/engine verified in gating `macos-15` ARM64 CI; GUI out of scope)**: CMake preset (`macos-release`, `-DPACKER_BUILD_GUI=OFF`), Mach-O/APFS portability fixes, 682 tests (`679` passed, `3` skipped: the Windows-only security-descriptor test plus both POSIX `RLIMIT_AS` memory-cap tests because macOS `setrlimit` rejects `RLIMIT_AS` with `EINVAL`), and `scripts/verify-static.sh` run as a gating job on `macos-15` ARM64 CI; desktop GUI is out of scope ([L-002](docs/known-limitations.md#l-002)).

All 29 pinned third-party libraries (28 shipped plus test-only GoogleTest) are downloaded automatically on first configure, verified by SHA-256 against [dependencies/manifest.cmake](dependencies/manifest.cmake), and cached under `.deps/dl/` for offline rebuilds.

### Windows Build, Test & Portable Package

```powershell
# Full one-command build, full test tier, static-link check, and portable zip package
pwsh scripts/build.ps1 -Preset win-release -Tier full -Verify -Package

# Fast inner-loop build and unit/smoke test tier
pwsh scripts/build.ps1 -Preset win-release -Tier fast

# Build with MSVC instead of clang-cl, or test C++26 mode
pwsh scripts/build.ps1 -Preset win-msvc-release -Tier full -Verify
pwsh scripts/build.ps1 -Preset win-release-cxx26 -Tier full -Verify
```

The portable package is written to `dist/packer-0.2.4-windows-x64.zip` (with `.sha256` checksum, `LICENSE`, `THIRD_PARTY_NOTICES.txt`, `sbom.spdx.json`, `USER-MANUAL.md`, `README.md`, `CHANGELOG.md`, and `portable.txt`). Published release binaries are currently unsigned (see [SECURITY.md](SECURITY.md) for SHA-256 verification instructions).

### Linux Build (Tier 2)

```bash
# Static CLI + engine (glibc host; verified in Ubuntu 24.04 CI and locally on Ubuntu 26.04 GCC 15.2.0)
cmake --preset linux-static-core && cmake --build --preset linux-static-core && ctest --preset linux-static-core-full

# CLI + desktop GUI (with offscreen GUI smoke test; verified in Ubuntu 24.04 CI)
cmake --preset linux-gui && cmake --build --preset linux-gui && ctest --preset linux-gui-full

# Optional musl static-PIE preset (verified in Alpine 3.21 CI with verify-static.sh and verify-hardening.sh)
cmake --preset linux-musl-static && cmake --build --preset linux-musl-static && ctest --preset linux-musl-static-full

# Deterministic release tarball (.tar.gz + .sha256, defaults to tar.gz on Linux)
cmake -DBUILD_DIR=build/linux-gui -DSOURCE_DIR=. -P scripts/package.cmake
cmake -DBUILD_DIR=build/linux-static-core -DSOURCE_DIR=. -DPKG_SUFFIX=-static -P scripts/package.cmake
```

See [docs/build.md](docs/build.md) for sanitizers (`win-asan`, `win-clangcl-ubsan`), coverage (`win-coverage`), static analysis (`win-analyze`), libFuzzer (`scripts/fuzz.ps1`), and offline builds.

---

## Repository Structure

```text
├── .github/            # CI and tag-triggered release workflows, plus issue/PR templates
├── cmake/              # Toolchain policy, target hardening, SBOM, notices, and dep recipes
├── dependencies/       # SHA-256-pinned third-party dependency manifest (29 pinned: 28 shipped, 1 test-only)
├── docs/               # User manual, format specs, benchmarks, screenshots, threat model, and reports
├── fuzz/               # 9 libFuzzer targets (9/9 Windows + Linux 300 s/target CI-verified), dictionaries, seedgen, regressions
├── packaging/          # OS dynamic-library import allowlists (Windows/Linux/macOS)
├── resources/          # Windows application manifest template and PE version resources
├── scripts/            # Build, static/hardening verification, doc-count check, packaging, fuzzing, benchmarks
├── src/
│   ├── analysis/       # Content identification (1,979 format keys) and structural validators
│   ├── archive/        # .pkra v1.0/v1.1 container codec, crypto, graph, reader, writer
│   ├── cli/            # `packer` command-line interface
│   ├── codecs/         # 16 block codec adapters and 16 block filters
│   ├── config/         # Versioned profiles (schema v7), settings, and layout persistence
│   ├── core/           # Error handling, serialization, BLAKE3/XXH3/XXH32, WTF-8, system info
│   ├── engine/         # Create, extract, verify, inspect, analyze, bench, optimizer, dedup, selftest
│   ├── filesystem/     # Long-path I/O, atomic writes, metadata capture/restore, non-recursive scan
│   ├── gui/            # `packer-gui` (SDL3 + Dear ImGui + ImPlot) and testable GUI model
│   ├── registry/       # Permanent method IDs, parameter schemas, and capability registry
│   └── transforms/     # 17 reversible stream transforms (10 bit-exact stream rebuilders) and 8 content-fidelity canonicalizers
└── tests/              # GoogleTest unit/integration suites, CLI contract tests, and 166 reference archives
```

---

## Verification & Quality

Verified in GitHub Actions CI on Windows x64 (`clang-cl 22.1.3` ThinLTO and `MSVC 19.51`, zero warnings under `/W4 /WX`; plus gating `clang-tidy` `22.1.3`), Linux x86-64 (`GCC 14`, `Clang 19`, and Alpine 3.21 musl `GCC 14.2.0`, zero compiler warnings under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`; plus gating `clang-tidy-19`), and macOS ARM64 (`macos-15`, Apple Clang, CLI/engine). All CI and local verification runs are logged in [docs/VERIFICATION.md](docs/VERIFICATION.md) and tracked per item in [docs/CONFORMANCE.md](docs/CONFORMANCE.md):

- **Test suite**: On unreleased `main`, 737 fast/full tests on `win-release` (635 `fast` + 103 `full` labels, including `fast.Docs.CountsAndLinksMatchCode`, with `full.Fuzz.GenerateSeeds` carrying both labels) + `>4 GiB` sparse round-trip test + `packer selftest` (141 passed, 0 failed, 3 skipped: license/toolchain-excluded `preflate`, `packmp3`, `packjpg`). On the tagged `v0.2.3` commit `090c3f1` (`release.yml` run `48620130144` — `macos` passed on re-run after one test failure in `full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles` — and push CI run `48596280694`; baseline CI runs recorded in [docs/VERIFICATION.md](docs/VERIFICATION.md)), every gating job passed: 731/731 on `win-release`, `win-msvc-release`, `win-release-cxx26`, `win-debug`, and `win-coverage`, 685/685 on `win-clangcl-ubsan`, 684/684 on `win-asan`, 723/723 on `linux-gui` and `linux-clang`, 678/678 on `linux-static-core` and `linux-musl-static`, 722/722 on `linux-asan-ubsan` and `linux-tsan`, 677/677 on gating `macos` (`macos-15` ARM64; on unreleased `main`, `682` tests: `679` passed, `3` skipped), plus `format`, `clang-tidy` (at `v0.2.3` `090c3f1`, non-gating over `src/` excluding `src/gui` with 147 clang-tidy + 1 `clang-analyzer-optin.performance.Padding` = 148 unique warnings, reduced to 143 on `main` `3e4edb8` run `48950187690`; on unreleased `main`, **gating** with `WarningsAsErrors: '*'` across all 84 `.cpp` files under `src/` including `src/gui` on both Linux `clang-tidy-19` and Windows `clang-tidy` `22.1.3` with zero CLI overrides, both temporary exemptions removed, `.clang-tidy`'s three pre-existing documented disables retained — `-bugprone-easily-swappable-parameters`, `-bugprone-narrowing-conversions`, `-performance-enum-size` — 0 warnings/errors, `46` `NOLINT` directives / `47` suppressed diagnostics with reasons counted incl. bare `NOLINT` by `scripts/count-nolint.py`, 0 silencing statements), and `win-cross-config` (7/7 profiles). Baseline `0.2.1` (`d144a93`, `47722218796`) and `0.2.2` (`d7af329`, `48486422724` / `48495430986`) CI runs and all subsequent runs are logged in [docs/VERIFICATION.md](docs/VERIFICATION.md). Per-preset counts differ only by optional targets and platform checks (GUI off in `win-asan`, `win-clangcl-ubsan`, `linux-static-core`, `linux-musl-static`, and `macos-release`; CRT heap leak test in `win-debug`/`win-coverage` in place of release packaging; `full.Cli.MemoryCapEndsWithADocumentedExitCode` and `full.Cli.MemoryCapNestedTasksDoNotHang` disabled under ASan and TSan shadow memory and reported `Skipped` on macOS where `setrlimit` rejects `RLIMIT_AS` with `EINVAL`; Windows-only PE/hardening/junction checks omitted on Linux/macOS).
- **Cross-compiler determinism & reproducibility**: `scripts/cross-config.ps1` verifies byte-identical deterministic archives across Clang and MSVC on 1 and 8 threads across all 7 built-in profiles. At `0.2.1`, the push CI run on `d144a93` (`47728536409`, `linux-gui`) failed `full.Stress.ConcurrentJobsOnManyThreadsAgreeWithOneThread` and the audit also identified a `deflate-rebuild` Zopfli thread-count dependence; `0.2.2`/`0.2.3` fix both and are verified in CI across `win-cross-config`, `linux-tsan` (`722/722`, 0 data races across engine + GUI in run `48620130144`), 1/2/8/16-thread multi-entry ZIP tests, and a 200-run stress loop ([docs/VERIFICATION.md](docs/VERIFICATION.md)). Benchmarks are reproducible by script; `clang-cl` release builds are byte-identical when built from the same source path ([L-031](docs/known-limitations.md#l-031)), while different checkout paths embed path-hashed anonymous-namespace RTTI names.
- **Format compatibility**: 166 permanent reference archives (38 `format-1.0` + 53 `format-1.1` + 6 `compat-regressions` written by a build of the `0.1.0` commit (`2e66478`) and released `0.2.0`/`0.2.1` binaries + 69 `format-1.1b` covering all 49/49 compiled methods and multi-segment encryption; 705 files and links) verified bit-exact on every run.
- **Sanitizers & fuzzing**: Verified in CI (`090c3f1`, release run `48620130144` / push CI `48596280694`) across Windows AddressSanitizer (`684/684`, 0 reports), Windows fatal UndefinedBehaviorSanitizer (`685/685`, 0 reports), Windows Debug CRT leak detection (`731/731`, 0 leaked blocks/bytes), Linux Clang 19 ASan+LSan+UBSan (`722/722`, 0 reports), Linux Clang 19 ThreadSanitizer (`722/722`, 0 races across engine + GUI), gating `clang-tidy` (`WarningsAsErrors: '*'` across all 84 `.cpp` files under `src/` including `src/gui` on both Linux `clang-tidy-19` and Windows `clang-tidy` `22.1.3` with zero CLI overrides, both temporary exemptions removed, `.clang-tidy`'s three pre-existing documented disables retained — `-bugprone-easily-swappable-parameters`, `-bugprone-narrowing-conversions`, `-performance-enum-size` — 0 warnings/errors, `46` `NOLINT` directives / `47` suppressed diagnostics with one-line reasons counted incl. bare `NOLINT` by `scripts/count-nolint.py`, 0 silencing statements; at `v0.2.3` `090c3f1` it was non-gating over `src/` excluding `src/gui` with 148 unique warnings, and 143 on `main` `3e4edb8` run `48950187690`, of which 135 were fixed and 8 originally suppressed before deleting 1 dead block), and all 9 libFuzzer + ASan targets (`index`, `archive`, `profile`, `codec`, `identify`, `transform`, `extract`, `cli`, `gui_files`): deterministic corpus replay (`-runs=0`) runs in gating CI, and the 300 s/target campaign in `.github/workflows/fuzz.yml` (`48729704572` on `main` commit `e3e048f`, covering `0.2.3` code, alongside `48216439132` on `3c099d8` and `48486425265` on `v0.2.2` `d7af329`) passed 9/9 targets on both Windows (`2,772,690` executions in `48729704572`, archived at [docs/reports/fuzz-windows-48729704572.log](docs/reports/fuzz-windows-48729704572.log); `4,275,273` in `48216439132`) and Linux (`20,547,775` executions in `48729704572`, archived at [docs/reports/fuzz-linux-48729704572.log](docs/reports/fuzz-linux-48729704572.log); `22,708,501` in `48216439132`; `23,320,465` total in `48729704572`) with `0` crashes, hangs, or timeouts; the first scheduled weekly campaign (`49162293149` on `main` `3e4edb8`, 2026-12-13) also passed 9/9 on both Windows (`3,276,503` executions, archived at [docs/reports/fuzz-windows-49162293149.log](docs/reports/fuzz-windows-49162293149.log)) and Linux (`37,662,729` executions, archived at [docs/reports/fuzz-linux-49162293149.log](docs/reports/fuzz-linux-49162293149.log); `40,939,232` total) with `0` findings ([docs/reports/security-assessment.md](docs/reports/security-assessment.md), [docs/VERIFICATION.md](docs/VERIFICATION.md)).
- **Code coverage**: 88.0% line coverage, 94.8% function coverage, 86.5% region coverage, and 75.1% branch coverage across `41,098` lines in `src/` (736 tests on `win-coverage`, push CI run `50488369025` on `5b29bd8`; exact `88.04%` / `94.76%` / `86.53%` / `75.10%` in [docs/reports/coverage.md](docs/reports/coverage.md)).

---

## Documentation

Browse the full documentation index in [docs/README.md](docs/README.md):

- [User Manual](docs/user-manual.md) · [CLI Reference](docs/cli.md) · [Profiles](docs/profiles.md) · [Supported Formats](docs/formats.md)
- [Adaptive Optimizer](docs/optimizer.md) · [Benchmarks](docs/benchmarks.md) · [Known Limitations](docs/known-limitations.md)
- [Archive Format v1](docs/format/format-v1.md) · [Method Bitstreams](docs/format/methods.md) · [Compatibility](docs/format/compatibility.md)
- [Build & Packaging](docs/build.md) · [Integration Guide](docs/integration-guide.md) · [Release Procedure](docs/release.md)
- [Threat Model](docs/threat-model.md) · [Security Assessment](docs/reports/security-assessment.md) · [Static-Link Report](docs/reports/static-link.md) · [Dependency Audit](docs/dependency-audit.md)

---

## Development Approach

Packer is designed, specified, and verified by the project author, who directs AI coding agents through the implementation. Every architectural decision, format specification, security boundary, benchmark methodology, and verification gate is reviewed and enforced through automated tests, sanitizers, fuzzing, and cross-compiler deterministic builds.

---

## Contributing & Security

- See [CONTRIBUTING.md](CONTRIBUTING.md) for development setup, coding standards, and verification expectations.
- See [SECURITY.md](SECURITY.md) to report security vulnerabilities privately.

## License

Packer is licensed under the [MIT License](LICENSE).

Release binaries statically link 28 permissive third-party libraries (25 engine + 3 GUI: BSD, MIT, Apache-2.0, ISC, Zlib, 0BSD, CC0, public domain; GoogleTest is pinned as a 29th test-only dependency). Full license texts are generated into `THIRD_PARTY_NOTICES.txt`, embedded in `packer notices` and the GUI **About** view, and itemized in `sbom.spdx.json` and [docs/dependency-audit.md](docs/dependency-audit.md).

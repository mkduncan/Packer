# Packer

[![CI](https://github.com/mkduncan/Packer/actions/workflows/ci.yml/badge.svg)](https://github.com/mkduncan/Packer/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++23](https://img.shields.io/badge/C%2B%2B-23%20%2F%2026-00599C.svg)](CMakePresets.json)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64%20%7C%20Linux%20%7C%20macOS-lightgrey.svg)](docs/build.md)

**Packer** is an intelligent, content-aware lossless archiver and repacker written in modern C++23. It ships as two fully static, zero-dependency, completely offline executables — a command-line tool (`packer`) and a desktop application (`packer-gui`) — backed by a shared static engine (`packer_engine`).

Unlike conventional archivers that treat every input as an opaque byte stream, Packer inspects files across **1,973 recognized formats**, recursively unpacks supported containers and reversible precompression layers (DEFLATE across zlib/libdeflate/Zopfli, Zstandard, LZ4, XZ, bzip2, Brotli, Snappy framed, lzip, `.lzma`, JPEG via Brunsli and JPEG XL `jBRD`, PNG, lossless WebP, lossless JPEG XL, BMP/TGA/PGM/PPM, WAV/AIFF/AIFC, ZIP/ZIP64, TAR/PAX, CPIO, ISO 9660, `.deb`, RPM, `.pak`, `.wad`, `.pck`, `ar`/`.lib`, and embedded compressed asset frames), deduplicates identical and similar content across files and containers, and runs a ten-stage adaptive per-block optimizer over **16 codecs** and **16 reversible block filters** to produce compact, independently decodable `.pkra` archives.

Every transformed representation is inverted and verified against the original bytes before it is committed, and every file is BLAKE3-256 verified on extraction before receiving its final name.

---

## Highlights & Benchmark Results

Measured across five benchmark corpora (`scripts/bench-baselines.py`, 3 interleaved rounds, every archive verified bit-exact; full methodology and ablation results in [docs/benchmarks.md](docs/benchmarks.md)):

| Corpus | Raw Size | `packer Maximum` | Best External Baseline | Improvement vs. Best Baseline |
|---|---:|---:|---:|---:|
| **`binaries`** (PE/DLL executables) | 49,984,512 B | **6,430,869 B** (12.87%) | `7-Zip -mx=9`: 6,506,646 B (13.02%) | **-1.16%** |
| **`logs`** (structured logs) | 33,554,674 B | **4,718,346 B** (14.06%) | `bzip2 -9`: 5,486,016 B (16.35%) | **-13.99%** (-20.49% vs. 7-Zip) |
| **`mixed`** (docs, media, containers) | 13,256,929 B | **5,249,492 B** (39.60%) | `7-Zip -mx=9`: 6,219,908 B (46.92%) | **-15.60%** |
| **`public-text`** (UTF-8 prose) | 2,928,371 B | **706,383 B** (24.12%) | `brotli -q 11`: 769,539 B (26.28%) | **-8.21%** (-9.09% vs. 7-Zip) |
| **`sources`** (C/C++/docs/assets) | 33,283,838 B | **6,387,617 B** (19.19%) | `7-Zip -mx=9`: 6,491,842 B (19.50%) | **-1.61%** |

`packer Maximum` produces the smallest archive on **all five corpora** while restoring every file bit-exactly.

---

## Key Capabilities

### Intelligent Precompression & Recursive Repacking
- **Bit-exact stream rebuilders** (pinned reference encoders verified by known-answer vectors):
  - `deflate-rebuild` v2 (zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3): ZIP, PNG, zlib, and standalone or arbitrary-offset embedded gzip streams
  - `zstd-rebuild` v2 (zstd 1.6.0): standalone and embedded Zstandard frames, including custom `windowLog` and `LDM`
  - `lz4-rebuild` (lz4 1.10.0): standalone and embedded LZ4 frames
  - `xz-rebuild` v2 (liblzma 5.8.4): standalone and embedded XZ streams, including BCJ/Delta filters and custom dictionary sizes
  - `bzip2-rebuild` (libbzip2 1.0.8): bzip2 streams
  - `brotli-rebuild` (brotli 1.2.1): standard RFC 7932 and Large Window `.br` streams
  - `snappy-rebuild` (snappy 1.3.1): standalone and embedded Snappy framed streams (`sNaPpY`)
  - `lzma-rebuild` (liblzma 5.8.4): `.lz` (`lzip` v1), standalone `.lzma`, and ZIP method 14 LZMA streams
  - `webp-rebuild` (libwebp 1.6.0): lossless WebP (`VP8L`) streams, including extended `VP8X` + `ICCP`/`EXIF`/`XMP ` containers
  - `jxl-rebuild` (libjxl 0.13.0): lossless JPEG XL (`.jxl`) bare codestreams and ISOBMFF containers (8/16-bit, 1–4 channels)
- **Format-aware reversible transforms**:
  - `jpeg-brunsli` (Brunsli) & `jpeg-jxl` (libjxl 0.13.0 ISO/IEC 18181 `jBRD`): lossless JPEG repacking (~20–22% smaller on typical JPEGs, including standardized ISO/IEC 18181 output usable in preservation profiles)
  - `png-unfilter` (native + CharLS 2.4.5 JPEG-LS): scanline unfiltering and lossless JPEG-LS coding for photographic PNGs
  - `image-filter` v2 (native + CharLS 2.4.5 + libwebp 1.6.0 + libjxl 0.13.0): lossless 2D MED + green subtraction, JPEG-LS, WebP `VP8L`, or 8/16-bit JPEG XL Modular coding for uncompressed BMP, TGA, binary PGM/PPM, and hinted rasters
  - `wav-flac` v2 (libFLAC 1.5.0): lossless PCM WAVE and AIFF/AIFC audio coding
  - `bcj2-x86` (LZMA SDK): 4-stream x86 executable call/jump separation
  - `container-split`: recursive decomposition of TAR (including PAX/GNU), ZIP/ZIP64 (OOXML, ODF, EPUB, JAR, APK, methods 0/8/12/14/93/95), SVR4 CPIO, ISO 9660, Debian `.deb`, RPM, Quake `.pak`, Doom `.wad`, Godot `.pck`, `ar`/`.lib` static archives, and embedded compressed frames inside `.pak`/Parquet/Arrow/SquashFS/binary containers
- **Opt-in content-fidelity mode** (`--set optimization.fidelity=content`): off in all 7 built-in profiles; when explicitly enabled, allows canonical re-encoding of non-standard PNG, `.gz`, `.zst`, `.bz2`, `.xz`, single-volume ZIP/JAR/OOXML/EPUB/ODF, lossless `.webp`, and lossless `.jxl` streams verified by decoded payloads, recording original size and BLAKE3 digest in metadata record `14`.

### Extensible Codec & Filter Portfolio
- **16 compiled block codecs**: `store`, `zstd`, `lz4`, `deflate` (libdeflate), `deflate64` (native), `snappy`, `brotli` (including raw dictionaries & Large Window Brotli up to 1 GiB), `lzma2` (liblzma & 7-Zip LZMA SDK), `lzma` (raw LZMA1 with independent `lc`/`lp`/`pb`), `bzip2`, `bsc` (libbsc), `ppmd` (PPMd var.H), `zpaq`, `zopfli`, `lzfse`, and `kanzi`.
- **16 reversible block filters**: `delta`, `delta-of-delta`, `int-delta`, `xor-delta`, `byte-shuffle`, `bit-shuffle`, `endian-swap`, `rle`, `bcj-x86`, `bcj-arm`, `bcj-armthumb`, `bcj-arm64`, `bcj-riscv`, `bcj-ppc`, `bcj-sparc`, and `bcj-ia64`.
- **1,973 content-identification formats**: structural validators + signature table routing files into content lanes (`text`, `executable`, `object`, `binary`, `structured`, `media`, `compressed`, etc.).

### Deduplication, Dictionaries, Delta Coding & Adaptive Optimization
- **Cross-file & intra-container deduplication**: whole-stream sharing plus FastCDC content-defined chunking addressed by BLAKE3-256.
- **Shared dictionaries & binary delta coding**: per-lane Zstandard dictionary training and MinHash similarity detection with bounded delta chains.
- **Ten-stage per-block optimizer**: probes and benchmarks candidate filter+codec pipelines per solid block under hard resource ceilings (memory, decode memory, dictionary size, temp storage, time limits, minimum savings) and seven optimization objectives (`minimize_size`, `balanced`, `maximize_speed`, `fast_extraction`, `minimize_memory`, `constrained_size`, `custom`).
- **Parallel execution & block-order I/O**: byte-accurate parallel block scheduling, concurrent contender trials, deterministic multi-threaded archive creation (`--deterministic`), and block-ordered extraction/verification with Belady dead-block cache eviction.

### Desktop GUI & Automation-Ready CLI
- **Desktop GUI (`packer-gui`)**: built on SDL3, Dear ImGui, and ImPlot (with automatic software-renderer fallback for VMs/RDP). Includes Dashboard, Create, Archive Explorer, Algorithms, Transformations, Resources, Strategy Planner, Format Policies, Profiles, Jobs Queue & History, Live Monitor charts, Benchmark suite, Messages log viewer, Self-test, Settings, and About/Notices.
- **CLI (`packer`)**: scriptable subcommands with `--json` reports, `--no-names` redaction, `--explain` per-block decision records, `--background` process priority, stable exit codes (`0`–`6`), and `--existing resume` extraction recovery.

### Security, Integrity & Static Linkage
- **Zero third-party DLLs & zero networking**: all 28 dependencies are statically linked from SHA-256-pinned archives (`/MT`); both executables import only OS DLLs and zero networking libraries.
- **Exploit mitigations**: 64-bit high-entropy ASLR, DEP/NX, Control Flow Guard, CET shadow-stack compatibility, and pre-committed 1 MiB thread stacks.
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

# Opt-in content-fidelity mode (re-encodes non-standard PNG/gzip/zstd; off by default)
packer create media.pkra ./images --profile Maximum --set optimization.fidelity=content

# Verify archive integrity (full decode + BLAKE3 checks, or --structure for fast header/CRC check)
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
| **`Quick`** | `maximize_speed` | 8 MiB | Fast staging backups and scratch archives |
| **`Balanced`** *(default)* | `balanced` | 32 MiB | General-purpose archival balancing ratio and throughput |
| **`Maximum`** | `minimize_size` | 128 MiB | High-density distribution and repacking |
| **`Extreme`** | `minimize_size` | 256 MiB | Maximum density with 256 MiB LZMA2/Zstd windows and ZPAQ |
| **`Archive Preservation`** | `balanced` | 16 MiB | Long-term archival using only stable public formats (ISO/IEC 18181 `jpeg-jxl` allowed; no pinned rebuilders) |
| **`Fast Extraction`** | `fast_extraction` | 16 MiB | Write-once, extract-many distributions prioritizing decode speed |
| **`Custom`** | `custom` | 32 MiB | Starting template for user-tuned weights and policies |

All seven built-in profiles enforce bit-exact restoration (`optimization.fidelity = "bytes"`). See [docs/profiles.md](docs/profiles.md) for the complete schema and `--set` override reference.

---

## Building from Source

### Prerequisites

- **Windows x64 (Tier 1, verified)**: Visual Studio 2022 (17.10+) or Visual Studio 2026 with C++ x64 build tools and bundled LLVM (`clang-cl`, `lld-link`, `llvm-lib`), CMake 3.28+, Ninja, Git, and PowerShell 7 (`pwsh`).
- **Linux x86-64 (Tier 2, experimental)** / **macOS (Tier 3, experimental)**: GCC 13+ or Clang 17+ / Apple Clang (Xcode 15+), CMake 3.28+, Ninja, and X11/Wayland/OpenGL dev headers for the GUI.

All 24 third-party libraries are downloaded automatically on first configure, verified by SHA-256 against [dependencies/manifest.cmake](dependencies/manifest.cmake), and cached under `.deps/dl/` for offline rebuilds.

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

The portable package is written to `dist/packer-0.1.0-windows-x64.zip` (with `.sha256` checksum, `LICENSE`, `THIRD_PARTY_NOTICES.txt`, `sbom.spdx.json`, `USER-MANUAL.md`, and `portable.txt`).

### Linux Build (Experimental)

```bash
# CLI + engine only
cmake --preset linux-static-core && cmake --build --preset linux-static-core && ctest --preset linux-static-core-full

# CLI + desktop GUI
cmake --preset linux-gui && cmake --build --preset linux-gui && ctest --preset linux-gui-full
```

See [docs/build.md](docs/build.md) for sanitizers (`win-asan`, `win-clangcl-ubsan`), coverage (`win-coverage`), static analysis (`win-analyze`), libFuzzer (`scripts/fuzz.ps1`), and offline builds.

---

## Repository Structure

```text
├── .github/            # CI workflows and issue/PR templates
├── cmake/              # Toolchain policy, target hardening, SBOM, notices, and dep recipes
├── dependencies/       # SHA-256-pinned third-party dependency manifest (24 libraries)
├── docs/               # User manual, format specs, benchmarks, threat model, and reports
├── fuzz/               # 6 libFuzzer targets, seed generator, and minimized regression inputs
├── packaging/          # OS dynamic-library import allowlists (Windows/Linux/macOS)
├── resources/          # Windows application manifest and PE version resources
├── scripts/            # Build, static/hardening verification, packaging, fuzzing, and benchmarks
├── src/
│   ├── analysis/       # Content identification (1,973 formats) and structural validators
│   ├── archive/        # .pkra v1.0/v1.1 container codec, crypto, graph, reader, writer
│   ├── cli/            # `packer` command-line interface
│   ├── codecs/         # 16 block codec adapters and 16 block filters
│   ├── config/         # Versioned profiles (schema v7), settings, and layout persistence
│   ├── core/           # Error handling, serialization, BLAKE3/XXH3/XXH32, WTF-8, system info
│   ├── engine/         # Create, extract, verify, inspect, analyze, bench, optimizer, dedup, selftest
│   ├── filesystem/     # Long-path I/O, atomic writes, metadata capture/restore, non-recursive scan
│   ├── gui/            # `packer-gui` (SDL3 + Dear ImGui + ImPlot) and testable GUI model
│   ├── registry/       # Permanent method IDs, parameter schemas, and capability registry
│   └── transforms/     # 14 reversible stream transforms and 6 content-fidelity canonicalizers
└── tests/              # GoogleTest unit/integration suites, CLI contract tests, and 91 reference archives
```

---

## Verification & Quality

Verified on Windows x64 (`clang-cl 22.1.3` ThinLTO and `MSVC 19.51.36263`, zero compiler warnings under `/W4 /WX`):

- **Test suite**: 600 fast/full tests + `>4 GiB` sparse round-trip test + `packer selftest` (100/100 checks) across `win-release` (Clang C++23), `win-msvc-release` (MSVC C++23), `win-release-cxx26` (MSVC C++26), and `win-debug` (CRT heap leak check: 0 leaks).
- **Cross-compiler determinism**: `scripts/cross-config.ps1` verifies byte-identical deterministic archives across Clang and MSVC on 1 and 8 threads across all 6 built-in profiles.
- **Format compatibility**: 91 permanent reference archives (`format-1.0` and `format-1.1`, 410 files and links) verified bit-exact on every run.
- **Sanitizers & fuzzing**: AddressSanitizer (0 reports), UndefinedBehaviorSanitizer with fatal checks (0 runtime errors), MSVC `/analyze` (0 defects), and 300 s-per-target libFuzzer + ASan campaigns across all 6 targets (0 crashes/hangs/OOMs).
- **Code coverage**: 89.95% line coverage, 93.70% function coverage, and 76.18% branch coverage across `src/` ([docs/reports/coverage.md](docs/reports/coverage.md)).

---

## Documentation

Browse the full documentation index in [docs/README.md](docs/README.md):

- [User Manual](docs/user-manual.md) · [CLI Reference](docs/cli.md) · [Profiles](docs/profiles.md) · [Supported Formats](docs/formats.md)
- [Adaptive Optimizer](docs/optimizer.md) · [Benchmarks](docs/benchmarks.md) · [Known Limitations](docs/known-limitations.md)
- [Archive Format v1](docs/format/format-v1.md) · [Method Bitstreams](docs/format/methods.md) · [Compatibility](docs/format/compatibility.md)
- [Build & Packaging](docs/build.md) · [Integration Guide](docs/integration-guide.md) · [Release Procedure](docs/release.md)
- [Threat Model](docs/threat-model.md) · [Security Assessment](docs/reports/security-assessment.md) · [Static-Link Report](docs/reports/static-link.md) · [Dependency Audit](docs/dependency-audit.md)

---

## Contributing & Security

- See [CONTRIBUTING.md](CONTRIBUTING.md) for development setup, coding standards, and verification expectations.
- See [SECURITY.md](SECURITY.md) to report security vulnerabilities privately.

## License

Packer is licensed under the [MIT License](LICENSE).

Release binaries statically link 24 permissive third-party libraries (BSD, MIT, Apache-2.0, ISC, Zlib, 0BSD, CC0, public domain). Full license texts are generated into `THIRD_PARTY_NOTICES.txt`, embedded in `packer notices` and the GUI **About** view, and itemized in `sbom.spdx.json` and [docs/dependency-audit.md](docs/dependency-audit.md).

# Packer

[![CI](https://github.com/mkduncan/Packer/actions/workflows/ci.yml/badge.svg)](https://github.com/mkduncan/Packer/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++23](https://img.shields.io/badge/C%2B%2B-23%20%2F%2026-00599C.svg)](CMakePresets.json)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64%20%7C%20Linux%20x86--64-lightgrey.svg)](docs/build.md)

**Packer** is an intelligent, content-aware lossless archiver and repacker written in modern C++23. It ships as two fully static, zero-dependency, completely offline executables — a command-line tool (`packer`) and a desktop application (`packer-gui`) — backed by a shared static engine (`packer_engine`).

Unlike conventional archivers that treat every input as an opaque byte stream, Packer inspects files across **1,980 recognized formats** (127 hand-written detectors, 1,415 content signatures and refinements, 433 text formats by extension, and 5 extension-hint/fallback keys; about 94 select format-specific processing), recursively unpacks supported containers and **21 reversible stream transforms** (DEFLATE across zlib/libdeflate/Zopfli, Zstandard, LZ4, XZ, bzip2, Brotli, Snappy framed, lzip, `.lzma`, JPEG via Brunsli and JPEG XL `jBRD`, PNG, lossless WebP, lossless JPEG XL, GIF, BMP/TGA/PGM/PPM, WAV/AIFF/AIFC, Base64 inside texts, the columns of CSV and JSON lines, ZIP/ZIP64, TAR/PAX, CPIO, ISO 9660, `.deb`, RPM, `.pak`, `.wad`, `.pck`, `ar`/`.lib`, and embedded compressed asset frames), deduplicates identical and similar content across files and containers, and runs a ten-stage adaptive per-block optimizer over **16 codecs** and **16 reversible block filters** to produce compact, independently decodable `.pkra` archives.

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

In the `0.2.0` laptop 6-corpus comparison above (which excluded `zpaq` and `precomp+7z`), `packer Maximum` was **-0.48% to -16.16%** smaller than those tested external settings while restoring every file bit-exactly. **On the 12 pinned CI corpora below** (`0.9.0`, run `52971612278`, `docs/reports/bench-ci.json`), `packer Maximum` is smaller than `7-Zip -mx=9` on 11 of 12 corpora (by `17.28%` on `docs-office`, `11,365,597 B` vs `13,739,709 B`; `+1.62%` larger on `binaries`, `14,801,259 B` vs `14,565,149 B`) and is the smallest of every tested tool on 4 of 12 corpora (`base64-text` `-34.73%`, `gif-docs` `-8.99%`, `mixed` `-4.40%`, `wav-cc0` `-13.16%`), while `zpaq -m5` produces smaller archives on `silesia` and the text corpora (`enwik8`, `logs`, `public-text`, `sources`, `tables`) and `precomp+7z` is smaller on `binaries` (`+2.27%`) and `docs-office` (`+19.92%`). The size on `docs-office` comes from repacking the pictures inside PDF and old Office files, and it has a price: `0.4.0` took 0.52 s to extract this archive where `0.3.0`, which does not repack them, took 0.15 s, with 104 MiB of memory instead of 61 MiB ([every corpus against `0.3.0`](docs/reports/release-0.4.0-against-0.3.0.md)). `0.5.0` recovers part of that: 0.49 s and 77 MiB where `0.4.0` takes 0.64 s and 106 MiB on the same machine ([every corpus against `0.4.0`](docs/reports/release-0.5.0-against-0.4.0.md)). The trade-off in the `0.2.0` laptop measurements is compression and extraction speed: `7-Zip -mx=9` creates archives 2.9–12.9× faster on `binaries`, `mixed`, and `sources` and extracts `silesia` 4.3× faster. On `silesia` (`0.2.0` laptop), `packer Maximum` and `7-Zip -mx=9` have comparable creation times within run-to-run variance (119.4 ± 6.2 s vs. 126.5 ± 39.8 s) with lower peak creation memory for Packer (1,840 MiB vs. 2,088 MiB), while on `logs` `packer Maximum` had a lower 3-run mean than `7-Zip -mx=9` (26.2 ± 3.8 s vs. 36.4 ± 3.5 s, ~1.96 SD).

<!-- BENCH-CI-START -->
### Reproducible CI Size & Deflate-Reconstruction Tables

Generated from committed CI benchmark results (`docs/reports/bench-ci.json`, commit `fa4e577`, produced by `.github/workflows/bench.yml` on `ubuntu-24.04`, `--deterministic --no-verify --no-security`; every extracted file verified by SHA-256). No absolute wall-clock times from hosted runners are quoted here.

| Corpus | Files | Raw Size | `packer Maximum` | Best External Baseline | Size vs. Best | `deflate-rebuild` Share |
|---|---:|---:|---:|---:|---:|---:|
| **`base64-text`** | 19 | 48,095,273 B | **15,881,251 B** (33.02%) | `zpaq` (zpaq -m5): 24,331,415 B (50.59%) | **-34.73%** | n/a |
| **`binaries`** | 4 | 78,922,688 B | **14,801,259 B** (18.75%) | `precomp+7z` (precomp -cn \| 7z -mx=9): 14,473,329 B (18.34%) | **+2.27%** | n/a |
| **`docs-office`** | 14 | 18,274,218 B | **11,365,597 B** (62.19%) | `precomp+7z` (precomp -cn \| 7z -mx=9): 9,477,921 B (51.86%) | **+19.92%** | 37.7% |
| **`enwik8`** | 1 | 100,000,000 B | **21,630,360 B** (21.63%) | `zpaq` (zpaq -m5): 19,625,098 B (19.63%) | **+10.22%** | n/a |
| **`gif-docs`** | 115 | 24,272,407 B | **16,488,687 B** (67.93%) | `precomp+7z` (precomp -cn \| 7z -mx=9): 18,117,596 B (74.64%) | **-8.99%** | n/a |
| **`logs`** | 4 | 33,554,674 B | **4,599,479 B** (13.71%) | `zpaq` (zpaq -m5): 4,182,760 B (12.47%) | **+9.96%** | n/a |
| **`mixed`** | 16 | 22,535,126 B | **7,786,120 B** (34.55%) | `precomp+7z` (precomp -cn \| 7z -mx=9): 8,144,839 B (36.14%) | **-4.40%** | 99.4% |
| **`public-text`** | 11 | 2,928,371 B | **706,185 B** (24.12%) | `zpaq` (zpaq -m5): 668,302 B (22.82%) | **+5.67%** | 0.0% |
| **`silesia`** | 12 | 211,938,580 B | **43,131,423 B** (20.35%) | `zpaq` (zpaq -m5): 40,070,701 B (18.91%) | **+7.64%** | 92.2% |
| **`sources`** | 2,317 | 33,283,514 B | **6,274,452 B** (18.85%) | `zpaq` (zpaq -m5): 5,533,890 B (16.63%) | **+13.38%** | 69.6% |
| **`tables`** | 7 | 69,377,345 B | **8,819,685 B** (12.71%) | `zpaq` (zpaq -m5): 7,403,653 B (10.67%) | **+19.13%** | n/a |
| **`wav-cc0`** | 11 | 32,482,096 B | **16,228,926 B** (49.96%) | `zpaq` (zpaq -m5): 18,688,276 B (57.53%) | **-13.16%** | n/a |

<details><summary>Full per-tool deterministic size table</summary>

# Deterministic CI Benchmark Size Tables

## base64-text (19 files, 48,095,273 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| packer | Maximum | 15,881,251 | 33.02% | yes |  |
| packer | Balanced | 18,939,831 | 39.38% | yes |  |
| zpaq | tar \| zpaq -m5 | 24,331,415 | 50.59% | yes |  |
| kanzi | tar \| kanzi -l 9 | 24,914,124 | 51.80% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 25,091,428 | 52.17% | yes |  |
| xz | tar \| xz -9 -T4 | 25,348,344 | 52.70% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 25,399,306 | 52.81% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 25,401,304 | 52.81% | yes | no streams precompressed |
| zstd | tar \| zstd --ultra -22 --long=31 | 25,642,162 | 53.32% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 26,491,087 | 55.08% | yes |  |
| bsc | tar \| bsc -b64p | 26,793,430 | 55.71% | yes |  |
| packer | Fast Extraction | 27,442,697 | 57.06% | yes |  |
| bzip2 | tar \| bzip2 -9 | 28,021,807 | 58.26% | yes |  |
| packer | Quick | 38,934,769 | 80.95% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

## binaries (4 files, 78,922,688 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 14,473,329 | 18.34% | yes | no streams precompressed |
| xz | tar \| xz -9 -T4 | 14,487,508 | 18.36% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 14,565,149 | 18.45% | yes |  |
| packer | Maximum | 14,801,259 | 18.75% | yes |  |
| zpaq | tar \| zpaq -m5 | 15,395,181 | 19.51% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 15,796,896 | 20.02% | yes |  |
| kanzi | tar \| kanzi -l 9 | 17,547,410 | 22.23% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 20,079,933 | 25.44% | yes |  |
| bsc | tar \| bsc -b64p | 22,713,564 | 28.78% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 24,507,278 | 31.05% | yes |  |
| packer | Balanced | 26,617,371 | 33.73% | yes |  |
| bzip2 | tar \| bzip2 -9 | 29,112,010 | 36.89% | yes |  |
| packer | Fast Extraction | 35,033,659 | 44.39% | yes |  |
| packer | Quick | 43,929,646 | 55.66% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

## docs-office (14 files, 18,274,218 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 9,477,921 | 51.86% | yes | precompressed |
| packer | Maximum | 11,365,597 | 62.19% | yes |  |
| packer | Balanced | 12,473,348 | 68.26% | yes |  |
| zpaq | tar \| zpaq -m5 | 13,575,261 | 74.29% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 13,689,876 | 74.91% | yes |  |
| kanzi | tar \| kanzi -l 9 | 13,711,123 | 75.03% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 13,739,709 | 75.19% | yes |  |
| xz | tar \| xz -9 -T4 | 13,743,340 | 75.21% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 13,781,544 | 75.42% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 14,132,972 | 77.34% | yes |  |
| bsc | tar \| bsc -b64p | 14,397,904 | 78.79% | yes |  |
| bzip2 | tar \| bzip2 -9 | 14,451,053 | 79.08% | yes |  |
| packer | Quick | 15,202,209 | 83.19% | yes |  |
| packer | Fast Extraction | 16,273,443 | 89.05% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 3,875,883 / 10,274,558 bytes (37.72%), 1,219 / 1,622 streams.

## enwik8 (1 files, 100,000,000 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| zpaq | tar \| zpaq -m5 | 19,625,098 | 19.63% | yes |  |
| kanzi | tar \| kanzi -l 9 | 20,035,695 | 20.04% | yes |  |
| packer | Maximum | 21,630,360 | 21.63% | yes |  |
| bsc | tar \| bsc -b64p | 21,658,024 | 21.66% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 23,172,126 | 23.17% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 24,799,155 | 24.80% | yes | no streams precompressed |
| 7-Zip | 7z LZMA2 -mx=9 | 24,799,447 | 24.80% | yes |  |
| xz | tar \| xz -9 -T4 | 24,864,852 | 24.86% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 25,273,103 | 25.27% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 25,741,953 | 25.74% | yes |  |
| bzip2 | tar \| bzip2 -9 | 29,009,365 | 29.01% | yes |  |
| packer | Balanced | 30,884,547 | 30.88% | yes |  |
| packer | Fast Extraction | 42,275,789 | 42.28% | yes |  |
| packer | Quick | 57,268,865 | 57.27% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

## gif-docs (115 files, 24,272,407 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| packer | Maximum | 16,488,687 | 67.93% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 18,117,596 | 74.64% | yes | precompressed |
| packer | Balanced | 19,193,873 | 79.08% | yes |  |
| zpaq | tar \| zpaq -m5 | 22,144,108 | 91.23% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 22,227,791 | 91.58% | yes |  |
| kanzi | tar \| kanzi -l 9 | 22,320,292 | 91.96% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 22,501,608 | 92.70% | yes |  |
| xz | tar \| xz -9 -T4 | 22,503,532 | 92.71% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 22,549,283 | 92.90% | yes |  |
| bsc | tar \| bsc -b64p | 22,771,050 | 93.81% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 22,796,645 | 93.92% | yes |  |
| bzip2 | tar \| bzip2 -9 | 23,135,170 | 95.31% | yes |  |
| packer | Fast Extraction | 23,819,284 | 98.13% | yes |  |
| packer | Quick | 24,285,751 | 100.05% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

## logs (4 files, 33,554,674 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| zpaq | tar \| zpaq -m5 | 4,182,760 | 12.47% | yes |  |
| kanzi | tar \| kanzi -l 9 | 4,228,832 | 12.60% | yes |  |
| packer | Maximum | 4,599,479 | 13.71% | yes |  |
| bsc | tar \| bsc -b64p | 4,717,622 | 14.06% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 5,002,907 | 14.91% | yes |  |
| bzip2 | tar \| bzip2 -9 | 5,486,016 | 16.35% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 5,779,605 | 17.22% | yes |  |
| xz | tar \| xz -9 -T4 | 5,902,276 | 17.59% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 5,928,352 | 17.67% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 5,934,398 | 17.69% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 5,934,437 | 17.69% | yes | no streams precompressed |
| packer | Balanced | 7,129,825 | 21.25% | yes |  |
| packer | Fast Extraction | 9,997,967 | 29.80% | yes |  |
| packer | Quick | 13,182,899 | 39.29% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

## mixed (16 files, 22,535,126 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| packer | Maximum | 7,786,120 | 34.55% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 8,144,839 | 36.14% | yes | precompressed |
| kanzi | tar \| kanzi -l 9 | 8,236,579 | 36.55% | yes |  |
| zpaq | tar \| zpaq -m5 | 8,422,762 | 37.38% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 9,269,645 | 41.13% | yes |  |
| xz | tar \| xz -9 -T4 | 9,278,628 | 41.17% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 9,384,365 | 41.64% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 9,749,583 | 43.26% | yes |  |
| packer | Balanced | 9,891,672 | 43.89% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 9,928,920 | 44.06% | yes |  |
| bsc | tar \| bsc -b64p | 10,551,124 | 46.82% | yes |  |
| bzip2 | tar \| bzip2 -9 | 10,741,159 | 47.66% | yes |  |
| packer | Fast Extraction | 12,398,167 | 55.02% | yes |  |
| packer | Quick | 14,526,293 | 64.46% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 3,304,565 / 3,325,669 bytes (99.37%), 105 / 110 streams.

## public-text (11 files, 2,928,371 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| zpaq | tar \| zpaq -m5 | 668,302 | 22.82% | yes |  |
| kanzi | tar \| kanzi -l 9 | 691,345 | 23.61% | yes |  |
| packer | Maximum | 706,185 | 24.12% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 738,228 | 25.21% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 749,282 | 25.59% | yes | precompressed |
| brotli | tar \| brotli -q 11 -w 24 | 769,539 | 26.28% | yes |  |
| bsc | tar \| bsc -b64p | 774,646 | 26.45% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 776,965 | 26.53% | yes |  |
| xz | tar \| xz -9 -T4 | 777,372 | 26.55% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 797,457 | 27.23% | yes |  |
| packer | Balanced | 819,815 | 28.00% | yes |  |
| bzip2 | tar \| bzip2 -9 | 840,617 | 28.71% | yes |  |
| packer | Fast Extraction | 1,102,192 | 37.64% | yes |  |
| packer | Quick | 1,467,278 | 50.11% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 21,104 bytes (0.00%), 0 / 5 streams.

## silesia (12 files, 211,938,580 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| zpaq | tar \| zpaq -m5 | 40,070,701 | 18.91% | yes |  |
| kanzi | tar \| kanzi -l 9 | 41,857,637 | 19.75% | yes |  |
| packer | Maximum | 43,131,423 | 20.35% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 46,447,427 | 21.92% | yes | precompressed |
| 7-Zip | 7z PPMd -mx=9 | 48,056,164 | 22.67% | yes |  |
| bsc | tar \| bsc -b64p | 48,197,492 | 22.74% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 48,688,121 | 22.97% | yes |  |
| xz | tar \| xz -9 -T4 | 48,779,076 | 23.02% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 49,768,146 | 23.48% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 52,287,294 | 24.67% | yes |  |
| bzip2 | tar \| bzip2 -9 | 54,594,182 | 25.76% | yes |  |
| packer | Balanced | 57,018,765 | 26.90% | yes |  |
| packer | Fast Extraction | 74,336,748 | 35.07% | yes |  |
| packer | Quick | 100,896,050 | 47.61% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 3,303,408 / 3,582,271 bytes (92.22%), 2,389 / 2,412 streams.

## sources (2,317 files, 33,283,514 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| zpaq | tar \| zpaq -m5 | 5,533,890 | 16.63% | yes |  |
| kanzi | tar \| kanzi -l 9 | 5,844,275 | 17.56% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 6,043,712 | 18.16% | yes | precompressed |
| packer | Maximum | 6,274,452 | 18.85% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 6,462,668 | 19.42% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 6,484,224 | 19.48% | yes |  |
| xz | tar \| xz -9 -T4 | 6,611,016 | 19.86% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 6,616,078 | 19.88% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 6,803,490 | 20.44% | yes |  |
| bsc | tar \| bsc -b64p | 7,304,864 | 21.95% | yes |  |
| packer | Balanced | 7,461,195 | 22.42% | yes |  |
| bzip2 | tar \| bzip2 -9 | 8,115,113 | 24.38% | yes |  |
| packer | Fast Extraction | 10,485,610 | 31.50% | yes |  |
| packer | Quick | 14,229,391 | 42.75% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 996,809 / 1,432,449 bytes (69.59%), 76 / 85 streams.

## tables (7 files, 69,377,345 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| zpaq | tar \| zpaq -m5 | 7,403,653 | 10.67% | yes |  |
| kanzi | tar \| kanzi -l 9 | 7,415,448 | 10.69% | yes |  |
| packer | Maximum | 8,819,685 | 12.71% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 9,941,626 | 14.33% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 10,274,305 | 14.81% | yes |  |
| xz | tar \| xz -9 -T4 | 10,297,624 | 14.84% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 10,305,971 | 14.85% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 10,322,822 | 14.88% | yes | no streams precompressed |
| bsc | tar \| bsc -b64p | 10,409,306 | 15.00% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 10,800,129 | 15.57% | yes |  |
| bzip2 | tar \| bzip2 -9 | 10,977,154 | 15.82% | yes |  |
| packer | Balanced | 11,877,288 | 17.12% | yes |  |
| packer | Fast Extraction | 16,756,105 | 24.15% | yes |  |
| packer | Quick | 24,602,671 | 35.46% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

## wav-cc0 (11 files, 32,482,096 bytes)

| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |
|---|---|---:|---:|---|---|
| packer | Maximum | 16,228,926 | 49.96% | yes |  |
| packer | Balanced | 16,738,040 | 51.53% | yes |  |
| zpaq | tar \| zpaq -m5 | 18,688,276 | 57.53% | yes |  |
| kanzi | tar \| kanzi -l 9 | 21,247,072 | 65.41% | yes |  |
| brotli | tar \| brotli -q 11 -w 24 | 21,636,550 | 66.61% | yes |  |
| 7-Zip | 7z LZMA2 -mx=9 | 21,987,046 | 67.69% | yes |  |
| precomp+7z | tar \| precomp -cn \| 7z -mx=9 | 22,799,842 | 70.19% | yes | no streams precompressed |
| xz | tar \| xz -9 -T4 | 22,919,992 | 70.56% | yes |  |
| bzip2 | tar \| bzip2 -9 | 23,750,279 | 73.12% | yes |  |
| 7-Zip | 7z PPMd -mx=9 | 23,759,734 | 73.15% | yes |  |
| bsc | tar \| bsc -b64p | 24,646,170 | 75.88% | yes |  |
| zstd | tar \| zstd --ultra -22 --long=31 | 24,905,778 | 76.68% | yes |  |
| packer | Fast Extraction | 26,645,537 | 82.03% | yes |  |
| packer | Quick | 28,333,688 | 87.23% | yes |  |

Deflate reconstruction (`deflate-rebuild`): 0 / 0 bytes (n/a), 0 / 0 streams.

</details>

<details><summary>Pinned tool versions & corpora licences</summary>

- **7z:** `7-Zip (z) 26.06 (x64) : Copyright (c) 1999-2026 Igor Pavlov : 2026-11-06`
- **brotli:** `brotli 1.2.1`
- **bsc:** `This is bsc, Block Sorting Compressor. Version 3.4.1, 18 November 2026.`
- **bzip2:** `bzip2, a block-sorting file compressor.  Version 1.0.8, 13-Jul-2019.`
- **kanzi:** `Kanzi 2.6.0 (c) Frederic Langlet`
- **packer:** `Packer 0.9.0 (GNU 14.2.0 release, C++23, permissive distribution, Linux-x86_64)`
- **precomp:** `Precomp v0.4.7 Unix 64-bit - ALPHA version - USE FOR TESTING ONLY`
- **tar:** `tar (GNU tar) 1.35`
- **xz:** `xz (XZ Utils) 5.8.4`
- **zpaq:** `zpaq v7.15 journaling archiver`
- **zstd:** `*** Zstandard CLI (64-bit) v1.6.0, by Yann Collet ***`

- **base64-text** (`Apache-2.0 (handson-ml3), GPL-2.0-only OR MIT (sf), MIT (viridis, ggplot2, MimeKit)`, SHA-256 `1b8d20e2f38f4958...`)
- **binaries** (`MIT (Packer) + permissive bundled libraries`, SHA-256 `19f186119cd521f3...`)
- **docs-office** (`CC0-1.0`, SHA-256 `77d803c1715e9bf3...`)
- **enwik8** (`GFDL-1.2-or-later / CC-BY-SA-3.0 (Wikipedia dump, via M. Mahoney Hutter Prize corpus)`, SHA-256 `0d2cf56418e86117...`)
- **gif-docs** (`CC-BY-3.0 (Godot docs), CC-BY-4.0 (.NET and Win32 docs)`, SHA-256 `bfcf60f0b8c8d830...`)
- **logs** (`MIT (generated by scripts/bench-corpus.py)`, SHA-256 `21dcac13ffce4af9...`)
- **mixed** (`MIT / BSD-3-Clause / Zlib (generated from pinned deps, repo JPEG fixtures, and v0.2.4 release binary)`, SHA-256 `a835044cb89a8374...`)
- **public-text** (`BSD-3-Clause / public-domain Canterbury texts (via pinned snappy 1.3.1)`, SHA-256 `eddac93cca3a8a4d...`)
- **silesia** (`Public domain / freely distributable research corpus (S. Deorowicz, 2003)`, SHA-256 `3c34b6deff8b05b0...`)
- **sources** (`BSD-3-Clause, 0BSD, LicenseRef-Public-Domain, Zlib`, SHA-256 `e2dd2f26c02e9ab4...`)
- **tables** (`CC-BY-4.0 (fivethirtyeight/data), Apache-2.0 (apache/druid)`, SHA-256 `34156a89e06fc5a8...`)
- **wav-cc0** (`CC0-1.0`, SHA-256 `59b5ca3e6b6e57ae...`)

</details>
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
- **11 bit-exact stream rebuilders** (pinned reference encoders verified by known-answer vectors):
  - `deflate-rebuild` v2 (zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3): ZIP, PNG, zlib, and standalone or arbitrary-offset embedded gzip streams
  - `zstd-rebuild` v3 (zstd 1.6.0): standalone and embedded Zstandard frames, including custom `windowLog` and `LDM`
  - `lz4-rebuild` (lz4 1.10.0): standalone and embedded LZ4 frames
  - `xz-rebuild` v2 (liblzma 5.8.4): standalone and embedded XZ streams, including BCJ/Delta filters and custom dictionary sizes; on in Extreme, elsewhere with `--set transforms.xz-rebuild=true`, because it takes long
  - `bzip2-rebuild` (libbzip2 1.0.8): bzip2 streams
  - `brotli-rebuild` (brotli 1.2.1): standard RFC 7932 and Large Window `.br` streams
  - `snappy-rebuild` (snappy 1.3.1): standalone and embedded Snappy framed streams (`sNaPpY`)
  - `lzma-rebuild` (liblzma 5.8.4): `.lz` (`lzip` v1), standalone `.lzma`, and ZIP method 14 LZMA streams
  - `webp-rebuild` (libwebp 1.6.0): lossless WebP (`VP8L`) streams, including extended `VP8X` + `ICCP`/`EXIF`/`XMP ` containers
  - `jxl-rebuild` (libjxl 0.13.0): lossless JPEG XL (`.jxl`) bare codestreams and ISOBMFF containers (8/16-bit, 1–4 channels)
  - `gif-rebuild` (built in, bound to no encoder): GIF images and animations, stored as pixels
- **10 format-aware reversible transforms** (21 reversible stream transforms total):
  - `jpeg-brunsli` (Brunsli) & `jpeg-jxl` (libjxl 0.13.0 ISO/IEC 18181 `jBRD`): lossless JPEG repacking (~20–22% smaller on typical JPEGs, including standardized ISO/IEC 18181 output usable in preservation profiles)
  - `png-unfilter` (native + CharLS 2.4.5 JPEG-LS): scanline unfiltering and lossless JPEG-LS coding for photographic PNGs
  - `image-filter` v2 (native + CharLS 2.4.5 + libwebp 1.6.0 + libjxl 0.13.0): lossless 2D MED + green subtraction, JPEG-LS, WebP `VP8L`, or 8/16-bit JPEG XL Modular coding for uncompressed BMP, TGA, binary PGM/PPM, and hinted rasters
  - `wav-flac` v2 (libFLAC 1.5.0): lossless PCM WAVE and AIFF/AIFC audio coding
  - `wav-takx` (TAK-X 2.18.0): the same files about 3% smaller, in Maximum and Extreme; archives with it need `0.9.0` or later
  - `base64-split`: Base64 in e-mails, HTML, notebooks, and JSON, stored decoded and compressed as what it is
  - `column-split`: CSV, TSV, and JSON with a record in each line, stored by columns
  - `bcj2-x86` (LZMA SDK): 4-stream x86 executable call/jump separation
  - `container-split`: recursive decomposition of TAR (including PAX/GNU), ZIP/ZIP64 (OOXML, ODF, EPUB, JAR, APK, methods 0/8/12/14/93/95), SVR4 CPIO, ISO 9660, Debian `.deb`, RPM, Quake `.pak`, Doom `.wad`, Godot `.pck`, `ar`/`.lib` static archives, pictures and sound inside PDF and `.doc`/`.xls`/`.ppt` files, and embedded compressed frames inside `.pak`/Parquet/Arrow/SquashFS/binary containers
- **Opt-in content-fidelity mode** (`--set optimization.fidelity=content`): off in all 7 built-in profiles; when explicitly enabled, allows canonical re-encoding via **8 content-fidelity re-encoders** (non-standard PNG, `.gz`, `.zst`, `.bz2`, `.xz`, single-volume ZIP/JAR/OOXML/EPUB/ODF, lossless `.webp`, and lossless `.jxl`) verified by decoded payloads, recording original size and BLAKE3 digest in metadata record `14`.

### Extensible Codec & Filter Portfolio
- **16 compiled block codecs**: `store`, `zstd`, `lz4`, `deflate` (libdeflate), `deflate64` (native), `snappy`, `brotli` (including raw dictionaries & Large Window Brotli up to 1 GiB), `lzma2` (liblzma & 7-Zip LZMA SDK), `lzma` (raw LZMA1 with independent `lc`/`lp`/`pb`), `bzip2`, `bsc` (libbsc), `ppmd` (PPMd var.H), `zpaq`, `zopfli`, `lzfse`, and `kanzi`.
- **16 reversible block filters**: `delta`, `delta-of-delta`, `int-delta`, `xor-delta`, `byte-shuffle`, `bit-shuffle`, `endian-swap`, `rle`, `bcj-x86`, `bcj-arm`, `bcj-armthumb`, `bcj-arm64`, `bcj-riscv`, `bcj-ppc`, `bcj-sparc`, and `bcj-ia64`.
- **1,980 content-identification format keys**: 127 hand-written detectors, 1,415 content signatures and refinements, 433 text formats by extension, and 5 extension-hint/fallback keys (about 94 select format-specific processing), routing files into five content lanes (`text`, `executable`, `object`, `compressed`, `binary`).

### Deduplication, Dictionaries, Delta Coding & Adaptive Optimization
- **Cross-file & intra-container deduplication**: whole-stream sharing plus FastCDC content-defined chunking addressed by BLAKE3-256.
- **Shared dictionaries & binary delta coding**: per-lane Zstandard dictionary training and MinHash similarity detection with bounded delta chains.
- **Ten-stage per-block optimizer**: probes and benchmarks candidate filter+codec pipelines per solid block under hard resource ceilings (memory, decode memory, dictionary size, temp storage, time limits, minimum savings) and seven optimization objectives (`minimize_archive_size`, `balanced`, `maximize_speed`, `fast_extraction`, `minimize_memory`, `constrained_size_fastest`, `custom_weighted`).
- **Parallel execution & block-order I/O**: byte-accurate parallel block scheduling, concurrent contender trials, deterministic multi-threaded archive creation (`--deterministic`), and block-ordered extraction/verification with Belady dead-block cache eviction.

### Desktop GUI & Automation-Ready CLI
- **Desktop GUI (`packer-gui`)**: built on SDL3, Dear ImGui, and ImPlot (with automatic software-renderer fallback for VMs/RDP). Includes Dashboard, Create, Archive Explorer, Algorithms, Transformations, Resources, Strategy Planner, Format Policies, Profiles, Jobs Queue & History, Live Monitor charts, Benchmark suite, Messages log viewer, Self-test, Settings, and About/Notices.
- **CLI (`packer`)**: scriptable subcommands with `--json` reports, `--no-names` redaction, `--explain` per-block decision records, `--background` process priority, stable exit codes (`0`–`6`), and `--existing resume` extraction recovery.
- **Quick updates (`packer update`)**: every block that is still used is copied as it is, a changed file refers to what it still holds of its old version, and a block that has to be packed anew gets the method that won last time.
- **Deleting (`packer delete`, `update --purge-deleted`)**: every block that holds a byte of a deleted file is packed anew without it, and the new archive replaces the old one in one step after it was verified. The bytes of the old archive file on the disk are out of reach ([docs/cli.md](docs/cli.md#delete)).
- **Finding files**: `list`, `extract`, and `delete` take patterns (`"*.txt"`, `"docs/**"`) and `--exclude`; `list` shows the share of the archive that each file takes.
- **Time left**: on a terminal, `create`, `update`, `extract`, `verify`, and `repair` show how long they will still take.

### Security, Integrity & Static Linkage
- **Zero third-party DLLs & zero networking**: all 29 shipped third-party libraries (26 engine + 3 GUI; 30 pinned including test-only GoogleTest) are statically linked from SHA-256-pinned archives (`/MT` on Windows); both executables import only OS libraries and zero networking libraries.
- **Exploit mitigations**: 64-bit high-entropy ASLR, DEP/NX, Control Flow Guard, CET shadow-stack compatibility, and pre-committed 1 MiB thread stacks on Windows (`scripts/verify-hardening.ps1`); on Linux, `scripts/verify-hardening.sh` verifies PIE (`ET_DYN`), non-executable stack (`NX`), and Full RELRO + `BIND_NOW` on `linux-gui`, `linux-clang`, and the zero-glibc `-static-pie` `linux-musl-static` build in GitHub Actions CI ([docs/VERIFICATION.md](docs/VERIFICATION.md)).
- **Fail-closed untrusted-archive handling**: pre-allocation bounds checks, archive-bomb output and free-space limits (`--max-output`), path-traversal/symlink/junction extraction guards, redundant archive indexes, optional parity that repairs a damaged archive (`--recovery`, `packer repair`), and optional authenticated encryption (`--encrypt`: Argon2id + XChaCha20-Poly1305 via libsodium).

---

## Quick Start

### Packages

Each [release](https://github.com/mkduncan/Packer/releases) holds one folder to unpack, without an installer:

| Package | Holds | Runs on |
|---|---|---|
| `packer-<version>-windows-x64.zip` | `packer`, `packer-gui` | Windows 10 and 11, x64 |
| `packer-<version>-linux-x64.tar.gz` | `packer`, `packer-gui` | Linux x86-64 with glibc (built and tested on Ubuntu 24.04) |
| `packer-<version>-linux-x64-static.tar.gz` | `packer` | Linux x86-64, any distribution |
| `packer-<version>-macos-arm64.tar.gz` (from 0.4.0) | `packer` | macOS 14 or later on Apple Silicon |

### macOS (Apple Silicon)

The macOS program is **not notarized**: Apple has not checked it, and macOS refuses to start a copy that was downloaded with a browser. Compare the download with `SHA256SUMS.txt` first (`shasum -a 256 -c --ignore-missing SHA256SUMS.txt`). Then unpack it, remove the browser's mark and start it, in Terminal:

<!-- macos-install -->
```bash
tar -xzf packer-0.9.0-macos-arm64.tar.gz
xattr -dr com.apple.quarantine packer-0.9.0-macos-arm64
./packer-0.9.0-macos-arm64/packer version
```

If the browser has already unpacked the archive, leave out the first line. There is no desktop program for macOS.

### Command Line (`packer`)

```powershell
# Inspect inputs and estimate compressed size/time across profiles (no archive written)
packer analyze ./my-project --profile Balanced --profile Maximum

# Create a verified archive with the Balanced profile (default)
packer create backup.pkra ./my-project

# Update an existing archive, encoding only what changed (preview with --dry-run)
packer update backup.pkra ./my-project

# Delete files so that the new archive holds none of their bytes (the old file's bytes stay on the disk until overwritten)
packer delete backup.pkra "*.tmp" my-project/private

# Create a maximum-density deterministic repack with per-block optimizer explanations
packer create release.pkra ./assets --profile Maximum --deterministic --explain

# Create an encrypted archive (Argon2id + XChaCha20-Poly1305)
packer create secret.pkra ./private --encrypt

# Opt-in content-fidelity mode (re-encodes non-standard PNG/gz/zst/bz2/xz/ZIP/WebP/JXL; off by default)
packer create media.pkra ./images --profile Maximum --set optimization.fidelity=content

# Verify archive integrity (full decode + BLAKE3 checks, or --structure for fast header/checksum check)
packer verify release.pkra

# Add 3% of parity, and repair the archive later while no more than that is damaged (limits: docs/cli.md)
packer create backup.pkra ./my-project --recovery 3%
packer repair backup.pkra

# Inspect archive structure, stream decomposition tree, or single-entry breakdown
packer inspect release.pkra --tree
packer inspect release.pkra --entry assets/textures/hero.png

# Extract safely (supports --existing fail|skip|overwrite|resume and selective paths)
packer extract release.pkra --output ./restored

# Find files by pattern, with the space each takes in the archive, and extract just those
packer list release.pkra "*.png" "docs/**"
packer extract release.pkra "*.png" --output ./restored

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

`packer list` of 0.9.0 shows what each file takes of the archive. The five files are in one block, so each has its share of that block:

```text
$ packer list docs-sample.pkra
type               size   packed share method       modified            name
dir                   0              0 -            2026-12-31 09:11:52 docs-sample/
file               1065            343 zstd         2026-12-31 09:11:52 docs-sample/LICENSE
file              51780          16669 zstd         2026-12-31 09:11:52 docs-sample/README.md
dir                   0              0 -            2026-12-31 09:11:52 docs-sample/format/
file              15527           4998 zstd         2026-12-31 09:11:52 docs-sample/format/compatibility.md
file              42276          13610 zstd         2026-12-31 09:11:52 docs-sample/format/format-v1.md
file              95692          30805 zstd         2026-12-31 09:11:52 docs-sample/format/methods.md
total: 5 files, 2 folders, 0 links, 206340 bytes, packed 66425 bytes (32.2%)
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

| Profile | Objective | Solid Block* | Typical Use Case |
|---|---|---:|---|
| **`Quick`** | `maximize_speed` | 16 MiB | Fast staging backups and scratch archives (zstd 3 with long matches) |
| **`Balanced`** *(default)* | `balanced` | 32 MiB | General-purpose archival balancing ratio and throughput |
| **`Maximum`** | `minimize_archive_size` | 64 MiB | High-density distribution and repacking |
| **`Extreme`** | `minimize_archive_size` | 256 MiB | Maximum density with 256 MiB LZMA2/LZMA/Zstd/Brotli windows and ZPAQ |
| **`Archive Preservation`** | `balanced` | 16 MiB | Long-term archival using only stable public formats (ISO/IEC 18181 `jpeg-jxl` allowed; no pinned rebuilders) |
| **`Fast Extraction`** | `fast_extraction` | 4 MiB | Write-once, extract-many distributions prioritizing decode speed (zstd 12) |
| **`Custom`** | `balanced` | 32 MiB | Starting template (configurable to `custom_weighted` or any objective and policy) |

\* In Balanced, Maximum, and Custom a block grows to at most 128 MiB while its content repeats, as in several versions of one program ([D-0116](docs/decision-log.md#d-0116)).

All 7 built-in profiles enforce bit-exact restoration (`optimization.fidelity = "bytes"`). See [docs/profiles.md](docs/profiles.md) for the complete schema and `--set` override reference.

---

## Building from Source

### Prerequisites & Platform Support

- **Windows x64 (Tier 1, verified locally and in CI)**: Visual Studio 2022 (17.10+) or Visual Studio 2026 with C++ x64 build tools and bundled LLVM (`clang-cl`, `lld-link`, `llvm-lib`), CMake 3.28+, Ninja, Git, and PowerShell 7 (`pwsh`).
- **Linux x86-64 (Tier 2, verified in CI on Ubuntu 24.04 with GCC 14 & Clang 19 and Alpine 3.21 musl with GCC 14.2.0)**: GCC 13+ or Clang 19+, CMake 3.28+, Ninja, and X11/Wayland/OpenGL dev headers for `linux-gui`. All Linux presets — `linux-static-core`, `linux-gui` (including `fast.Gui.OffscreenSmoke`), `linux-clang`, `linux-musl-static` (`-static-pie` with `scripts/verify-static.sh` and `scripts/verify-hardening.sh`), `linux-asan-ubsan`, and `linux-tsan` — are verified in GitHub Actions CI ([docs/VERIFICATION.md](docs/VERIFICATION.md)); interactive desktop Wayland/X11 sessions remain manual ([L-001](docs/known-limitations.md#l-001)).
- **macOS (Tier 3, CLI/engine verified in gating `macos-15` ARM64 CI; GUI out of scope)**: CMake preset (`macos-release`, `-DPACKER_BUILD_GUI=OFF`), Mach-O/APFS portability fixes, 682 tests (`679` passed, `3` skipped: the Windows-only security-descriptor test plus both POSIX `RLIMIT_AS` memory-cap tests because macOS `setrlimit` rejects `RLIMIT_AS` with `EINVAL`), and `scripts/verify-static.sh` run as a gating job on `macos-15` ARM64 CI, which also packages the CLI and tests the unpacked package; desktop GUI is out of scope ([L-002](docs/known-limitations.md#l-002)).

All 30 pinned third-party libraries (29 shipped plus test-only GoogleTest) are downloaded automatically on first configure, verified by SHA-256 against [dependencies/manifest.cmake](dependencies/manifest.cmake), and cached under `.deps/dl/` for offline rebuilds.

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

The portable package is written to `dist/packer-0.9.0-windows-x64.zip` (with `.sha256` checksum, `LICENSE`, `THIRD_PARTY_NOTICES.txt`, `sbom.spdx.json`, `USER-MANUAL.md`, `README.md`, `CHANGELOG.md`, and `portable.txt`). Published release binaries are currently unsigned (see [SECURITY.md](SECURITY.md) for SHA-256 verification instructions).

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
├── dependencies/       # SHA-256-pinned third-party dependency manifest (30 pinned: 29 shipped, 1 test-only)
├── docs/               # User manual, format specs, benchmarks, screenshots, threat model, and reports
├── fuzz/               # 14 libFuzzer targets (incl. salvage, repair, and update), dictionaries, seedgen, regressions
├── packaging/          # OS dynamic-library import allowlists (Windows/Linux/macOS)
├── resources/          # Windows application manifest template and PE version resources
├── scripts/            # Build, static/hardening verification, doc-count check, packaging, fuzzing, benchmarks
├── src/
│   ├── analysis/       # Content identification (1,980 format keys) and structural validators
│   ├── archive/        # .pkra v1.0-v1.2 container codec, crypto, graph, reader, writer, recovery record
│   ├── cli/            # `packer` command-line interface
│   ├── codecs/         # 16 block codec adapters and 16 block filters
│   ├── config/         # Versioned profiles (schema v7), settings, and layout persistence
│   ├── core/           # Error handling, serialization, BLAKE3/XXH3/XXH32, WTF-8, system info
│   ├── engine/         # Create, update, extract, verify, repair, inspect, analyze, bench, optimizer, dedup, selftest
│   ├── filesystem/     # Long-path I/O, atomic writes, metadata capture/restore, non-recursive scan
│   ├── gui/            # `packer-gui` (SDL3 + Dear ImGui + ImPlot) and testable GUI model
│   ├── registry/       # Permanent method IDs, parameter schemas, and capability registry
│   └── transforms/     # 21 reversible stream transforms (11 bit-exact stream rebuilders) and 8 content-fidelity canonicalizers
└── tests/              # GoogleTest unit/integration suites, CLI contract tests, and 201 reference archives
```

---

## Verification & Quality

Verified in GitHub Actions CI on Windows x64 (`clang-cl 22.1.3` ThinLTO and `MSVC 19.51`, zero warnings under `/W4 /WX`; plus gating `clang-tidy` `22.1.3`), Linux x86-64 (`GCC 14`, `Clang 19`, and Alpine 3.21 musl `GCC 14.2.0`, zero compiler warnings under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`; plus gating `clang-tidy-19`), and macOS ARM64 (`macos-15`, Apple Clang, CLI/engine). All CI and local verification runs are logged in [docs/VERIFICATION.md](docs/VERIFICATION.md) and tracked per item in [docs/CONFORMANCE.md](docs/CONFORMANCE.md):

- **Test suite**: generated CTest suite counts in [docs/reports/test-counts.md](docs/reports/test-counts.md) (including `fast.Docs.CountsAndLinksMatchCode`) + `>4 GiB` sparse round-trip test + `packer selftest` (150 passed, 0 failed, 3 skipped: license/toolchain-excluded `preflate`, `packmp3`, `packjpg`). On `648faa7`, the release commit of `0.9.0` (CI run [`53003816825`](https://github.com/mkduncan/Packer/actions/runs/53003816825)), every test passed: `964/964` on `win-release`, `win-msvc-release`, `win-release-cxx26`, `win-debug`, and `win-coverage`, `915/915` on `win-clangcl-ubsan`, `911/911` on `win-asan`, `952/952` on `linux-gui` and `linux-clang`, `904/904` on `linux-static-core`, `903/903` on `linux-musl-static`, `948/948` on `linux-asan-ubsan` and `linux-tsan`, and `902/902` on `macos`. Tests that do not apply skip themselves: 5 on `macos`, and one each on `linux-asan-ubsan` and `linux-musl-static`. Counts differ between presets because some leave the GUI out, and because platform checks and the memory-cap tests do not apply everywhere. The runs on each tagged commit are linked from its release notes; all others are in [docs/VERIFICATION.md](docs/VERIFICATION.md).
- **Cross-compiler determinism & reproducibility**: `scripts/cross-config.ps1` verifies in CI that Clang and MSVC builds write byte-identical deterministic archives on 1 and 8 threads, in all 7 built-in profiles and under a 200 MiB memory cap, and that each build extracts the other's archives. Benchmarks are reproducible by script; `clang-cl` release builds are byte-identical when built from the same source path ([L-031](docs/known-limitations.md#l-031)), while different checkout paths embed path-hashed anonymous-namespace RTTI names.
- **Format compatibility**: 201 permanent reference archives (38 `format-1.0` + 53 `format-1.1` + 6 `compat-regressions` written by a build of the `0.1.0` commit (`2e66478`) and released `0.2.0`/`0.2.1` binaries + 69 `format-1.1b` covering all 49 methods of 0.2.2 and multi-segment encryption + 4 `format-1.1c` with `wav-takx`, `gif-rebuild`, `base64-split`, and `column-split` + 27 `format-1.1d` with the transforms of `kanzi` for kinds of content + 4 `format-1.2` with a recovery record; 836 files and links) verified bit-exact on every run. On every full CI run the released `v0.2.5` also lists, verifies, and extracts archives written by the current build, among them one with split blocks and one with reordered files.
- **Sanitizers & fuzzing**: the same run (`53003816825`) reported nothing under Windows AddressSanitizer, fatal UndefinedBehaviorSanitizer on Windows, the Debug CRT leak check, Linux ASan + LSan + UBSan, and Linux ThreadSanitizer (engine and GUI). `clang-tidy` gates on Linux (19) and Windows (`22.1.3`) with `WarningsAsErrors: '*'` over all 101 `.cpp` files under `src/`; the `43` `NOLINT` directives each carry a reason, and `scripts/count-nolint.py` fails CI if their number rises. All 14 libFuzzer + ASan targets (`index`, `archive`, `profile`, `codec`, `identify`, `transform`, `extract`, `salvage`, `recovery`, `repair`, `update`, `repack`, `cli`, `gui_files`) replay their corpus in every full run, and `.github/workflows/fuzz.yml` runs each for 300 s on Windows and Linux every week and on each release commit; the campaign on `v0.9.0` (`53003825917`, 13 targets, `24,887,269` executions) found no crash, hang, or timeout ([docs/reports/security-assessment.md](docs/reports/security-assessment.md)).
- **Code coverage** of `0.9.0`: 88.3% line coverage, 94.8% function coverage, 86.7% region coverage, and 75.8% branch coverage across `57,242` lines in `src/` (964 tests on `win-coverage`, CI run `53003816825`; exact `88.29%` / `94.81%` / `86.72%` / `75.83%` in [docs/reports/coverage.md](docs/reports/coverage.md)). `v0.8.0` had `88.01%` / `94.68%` / `86.49%` / `75.42%`.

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

Release binaries statically link 29 permissive third-party libraries (26 engine + 3 GUI: BSD, MIT, Apache-2.0, ISC, Zlib, 0BSD, CC0, public domain; GoogleTest is pinned as a 30th test-only dependency). Full license texts are generated into `THIRD_PARTY_NOTICES.txt`, embedded in `packer notices` and the GUI **About** view, and itemized in `sbom.spdx.json` and [docs/dependency-audit.md](docs/dependency-audit.md).

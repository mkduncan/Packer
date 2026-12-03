# Benchmarks

Section 23. Two facilities measure Packer:

- `packer bench` (D-0042), inside the application and the GUI Benchmark
  panel: codecs with parameters, complete profiles, and ablation of
  deduplication, dictionaries, delta coding, block filters, stream
  transforms, and solid blocks, each through real creation and extraction
  with byte-for-byte comparison and repeated-run statistics.
- `scripts/bench-baselines.py`, a development workflow: Packer's profiles
  against external archivers and compressors on scripted corpora. The
  external programs are separately installed or built benchmark tools;
  Packer never runs them and does not need them.

## Reproducing

```powershell
# corpora from this repository's fetched sources and build, no download
python scripts/bench-corpus.py --build build/win-release --out <corpora>
# zstd's command-line program from the pinned zstd source (benchmark only)
scripts\msvc-env.cmd cmake --build --preset win-release --target packer_baseline_zstd
# 3 rounds of every row; JSON results, then the tables below
python scripts/bench-baselines.py --corpora <corpora> --work <scratch> --out results.json `
    [--packer-baseline <another packer.exe>]
python scripts/bench-baselines.py --report results.json
# temporary storage, overhead, and ablation, per corpus
packer bench <corpora>/<corpus>/data --ablate all --repeat 3 --deterministic --json
```

The external programs are looked up at fixed locations (7-Zip in
`C:\Program Files\7-Zip`; GNU tar from Git for Windows' `usr\bin`, and xz,
Brotli, and bzip2 from its `ucrt64\bin` or, in older installations,
`mingw64\bin`; zstd from `build/win-release/baselines`) or passed with
`--sevenzip`, `--tar`, `--xz`, `--brotli`, `--bzip2`, `--zstd`; a program
not found is reported as not measured. `--packer <exe>` measures another
Packer build, `--packer-baseline <exe>` adds a second build's rows to the
same rounds (the Phase 10 comparison below), and `--tools` limits the rows
to the named tools.

## Corpora

| Corpus | Contents | Source |
|---|---|---|
| public-text | Canterbury large-corpus texts (alice29, asyoulik, lcet10, plrabn12) and Snappy's benchmark files (HTML, URL list, protocol buffer, PDF, JPEG, binary table) | Snappy's test data at the pinned snappy commit |
| sources | C sources, headers, documentation, build and test files | the pinned zstd, xz, LZMA SDK, and zlib source trees |
| binaries | 4 statically linked executables | the build (`packer.exe`, `packer-gui.exe`, both unit-test programs), so it changes with the code |
| logs | 4 synthetic server logs of 8 MiB | generated with fixed seeds |
| mixed | a ZIP and a tar.gz of sources, gzip-compressed logs, the JPEG test fixtures, public texts, a PDF, a JPEG, one executable | generated from the above with fixed timestamps |

## Method

- Every program runs as its own process, started and timed by the script:
  wall time; CPU time (user plus kernel, `GetProcessTimes`); peak working
  set (`GetProcessMemoryInfo`). Single-stream compressors run after GNU
  tar (`--sort=name --format=gnu`, fixed owner and time) in a pipeline;
  both processes run at once, and their CPU times and peak working sets
  are added. Extraction is the reverse pipeline.
- Packer: `create --deterministic --no-verify --no-security` (the
  baselines store no security descriptors and do not read the archive back
  after writing; Packer's default post-write verification would add a full
  decode) and `extract --output`.
- After every extraction each restored file is compared by SHA-256 with
  the corpus manifest, and the restored tree must hold exactly its files
  ("Bit-exact").
- Each corpus is measured in 3 rounds, each round running every row once,
  so that a change in the machine's speed during the measurement falls on
  all rows alike: the archive size (every run of every row gave the same
  size), and the mean and sample standard deviation of the times. MiB/s is
  the corpus size over the mean time.
- Threads: Packer, 7-Zip, xz `-T0`, and zstd `-T0` use every logical
  processor; Brotli and bzip2 are single-threaded.
- zstd is built from the same pinned source and options as Packer's zstd
  (assembly decoders disabled), so its decoder is slower than official
  zstd binaries'.
- Temporary storage and stored overhead (archive bytes beyond the block
  payloads) are reported for Packer by `packer bench` (below); the external
  programs' temporary files are not measured.
- Compatibility (which readers open the result): Packer archives need a
  Packer 1.x reader; ZIP: any ZIP reader; 7z: 7-Zip, p7zip, libarchive;
  `.tar.xz`: xz-utils, 7-Zip, libarchive; `.tar.zst`: zstd 1.x, libarchive
  (an archive made with `--long=27` needs `--long=27` to decode);
  `.tar.br`: brotli; `.tar.bz2`: bzip2, 7-Zip, libarchive.

## Results

Re-measured on 2026-12-03 (`623f781`, Clang 22.1.3 + `lld-link` ThinLTO, format
1.1 compact index, 3 interleaved rounds per corpus, 75 of 75 rows bit-exact).
Where an executable lives matters on this host: one byte-identical build
extracted the sources corpus in 5.52-5.98 s when run from the repository's
build folder and in 3.17-4.57 s when run from a copy in the scratch folder (4
alternating runs each, Phase 11), so compared builds must run from the same
folder.

Measured 2026-12-03T00:37:57-0500 on 11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz (8 logical processors, 16 GiB), Windows-10-10.0.19045-SP0; 3 runs per row.

Programs: packer: Packer 0.1.0 (Clang 22.1.3 release, C++23, permissive distribution, Windows-AMD64); 7z: 7-Zip 26.06 (x64) : Copyright (c) 1999-2026 Igor Pavlov : 2026-11-06; tar: tar (GNU tar) 1.35; xz: xz (XZ Utils) 5.8.4; brotli: brotli 1.2.1; bzip2: bzip2, a block-sorting file compressor.  Version 1.0.8, 13-Jul-2019.; zstd: *** Zstandard CLI (64-bit) v1.6.0, by Yann Collet ***.

Packer's libraries: Brunsli c18b962 (2026-09-10), Kanzi (kanzi-cpp) 2.6.0, LZMA SDK (Igor Pavlov) 25.01, Zopfli 1.0.3 (libdeflate decodes), brotli (Google) 1.2.1, CharLS 2.4.5, libFLAC 1.5.0, libbsc 3.4.1, libbzip2 1.0.8, libdeflate 1.24, liblzma (XZ Utils) 5.8.4, libzpaq (Matt Mahoney) NOJIT interpreter 7.15, lz4 (reference implementation) 1.10.0, lzfse (Apple) 1.0, snappy (Google) 1.3.1, zlib (reference) 1.3.1, zstd (reference implementation) 1.6.0.

#### binaries (4 files, 49,984,512 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 6,430,869 | 12.87% | 36.05 (2.03) | 1.3 | 64.30 | 878 | 0.59 (0.08) | 80.5 | 127 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 6,506,646 | 13.02% | 12.79 (0.77) | 3.7 | 18.57 | 506 | 0.49 (0.05) | 97.8 | 61 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 6,997,378 | 14.00% | 11.92 (0.46) | 4.0 | 16.37 | 381 | 0.47 (0.02) | 102.5 | 61 | yes |
| xz | tar \| xz -9 -T0 | 7,199,936 | 14.40% | 23.25 (1.32) | 2.1 | 23.15 | 560 | 0.49 (0.04) | 97.7 | 114 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 7,534,305 | 15.07% | 153.80 (13.72) | 0.3 | 151.88 | 222 | 0.35 (0.15) | 137.4 | 29 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 7,953,088 | 15.91% | 21.99 (1.46) | 2.2 | 21.77 | 213 | 0.15 (0.01) | 325.6 | 60 | yes |
| packer | Balanced | 12,805,986 | 25.62% | 1.81 (0.19) | 26.4 | 2.67 | 177 | 0.17 (0.02) | 274.8 | 108 | yes |
| xz | tar \| xz -6 -T0 | 14,100,468 | 28.21% | 13.50 (0.72) | 3.5 | 25.95 | 259 | 0.57 (0.04) | 83.5 | 87 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 16,891,861 | 33.79% | 2.13 (0.13) | 22.4 | 2.07 | 81 | 0.44 (0.14) | 109.4 | 29 | yes |
| 7-Zip | zip Deflate -mx=9 | 18,175,390 | 36.36% | 15.94 (1.16) | 3.0 | 48.54 | 48 | 0.42 (0.05) | 113.0 | 7 | yes |
| bzip2 | tar \| bzip2 -9 | 18,226,693 | 36.46% | 6.26 (0.33) | 7.6 | 6.14 | 18 | 3.03 (0.44) | 15.7 | 14 | yes |
| 7-Zip | zip Deflate -mx=5 | 18,376,545 | 36.76% | 2.14 (0.20) | 22.3 | 6.52 | 44 | 0.40 (0.03) | 118.1 | 7 | yes |
| zstd | tar \| zstd -3 -T0 | 18,732,834 | 37.48% | 0.31 (0.03) | 155.1 | 0.83 | 78 | 0.15 (0.01) | 320.2 | 15 | yes |
| packer | Fast Extraction | 21,150,846 | 42.31% | 3.30 (0.30) | 14.5 | 9.91 | 203 | 0.10 (0.01) | 501.1 | 63 | yes |
| packer | Quick | 26,550,905 | 53.12% | 1.55 (0.27) | 30.8 | 0.89 | 121 | 0.08 (0.01) | 583.8 | 78 | yes |

#### logs (4 files, 33,554,674 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 4,718,346 | 14.06% | 8.49 (0.50) | 3.8 | 11.21 | 271 | 1.05 (0.03) | 30.6 | 171 | yes |
| bzip2 | tar \| bzip2 -9 | 5,486,016 | 16.35% | 4.10 (0.11) | 7.8 | 4.19 | 17 | 1.88 (0.06) | 17.0 | 14 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 5,779,605 | 17.22% | 85.18 (3.16) | 0.4 | 84.24 | 204 | 0.22 (0.00) | 144.8 | 28 | yes |
| xz | tar \| xz -9 -T0 | 5,902,276 | 17.59% | 29.09 (2.07) | 1.1 | 29.13 | 348 | 0.46 (0.03) | 70.0 | 81 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 5,934,428 | 17.69% | 19.47 (0.67) | 1.6 | 28.38 | 365 | 0.44 (0.05) | 72.9 | 44 | yes |
| xz | tar \| xz -6 -T0 | 5,957,628 | 17.75% | 20.35 (1.24) | 1.6 | 26.95 | 215 | 0.38 (0.01) | 84.1 | 64 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 5,959,099 | 17.76% | 29.37 (2.04) | 1.1 | 29.21 | 195 | 0.10 (0.00) | 319.2 | 45 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 6,018,338 | 17.94% | 16.45 (0.22) | 1.9 | 22.32 | 365 | 0.40 (0.02) | 80.3 | 44 | yes |
| 7-Zip | zip Deflate -mx=9 | 6,596,525 | 19.66% | 12.67 (0.31) | 2.5 | 47.55 | 41 | 0.21 (0.02) | 155.0 | 7 | yes |
| 7-Zip | zip Deflate -mx=5 | 6,658,911 | 19.84% | 1.67 (0.09) | 19.2 | 6.23 | 37 | 0.19 (0.01) | 169.7 | 7 | yes |
| packer | Balanced | 7,129,909 | 21.25% | 1.77 (0.03) | 18.1 | 1.77 | 105 | 0.12 (0.02) | 276.3 | 45 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 7,343,627 | 21.89% | 1.44 (0.16) | 22.2 | 1.42 | 64 | 0.18 (0.01) | 181.2 | 28 | yes |
| zstd | tar \| zstd -3 -T0 | 8,078,534 | 24.08% | 0.23 (0.02) | 136.2 | 0.55 | 54 | 0.10 (0.00) | 322.7 | 15 | yes |
| packer | Fast Extraction | 9,998,021 | 29.80% | 2.63 (0.38) | 12.2 | 9.03 | 163 | 0.06 (0.00) | 571.3 | 49 | yes |
| packer | Quick | 13,182,981 | 39.29% | 0.77 (0.46) | 41.5 | 0.49 | 89 | 0.09 (0.04) | 368.6 | 50 | yes |

#### mixed (16 files, 13,256,929 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 5,249,492 | 39.60% | 36.16 (2.75) | 0.3 | 63.11 | 287 | 1.48 (0.06) | 8.6 | 60 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 6,219,908 | 46.92% | 2.20 (0.13) | 5.8 | 4.06 | 131 | 0.20 (0.02) | 61.8 | 19 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 6,308,223 | 47.58% | 2.11 (0.19) | 6.0 | 3.81 | 127 | 0.20 (0.01) | 64.5 | 18 | yes |
| packer | Balanced | 6,337,202 | 47.80% | 3.02 (0.34) | 4.2 | 4.30 | 94 | 0.54 (0.08) | 23.4 | 45 | yes |
| xz | tar \| xz -9 -T0 | 6,421,804 | 48.44% | 6.11 (0.28) | 2.1 | 6.00 | 209 | 0.35 (0.23) | 36.4 | 43 | yes |
| xz | tar \| xz -6 -T0 | 6,421,876 | 48.44% | 6.27 (0.84) | 2.0 | 6.15 | 124 | 0.23 (0.01) | 54.7 | 38 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 6,479,084 | 48.87% | 49.79 (0.51) | 0.3 | 48.73 | 153 | 0.12 (0.00) | 105.9 | 25 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 6,675,593 | 50.36% | 5.51 (0.76) | 2.3 | 5.45 | 175 | 0.07 (0.00) | 183.8 | 25 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 6,989,735 | 52.73% | 0.61 (0.01) | 20.8 | 0.60 | 48 | 0.11 (0.01) | 112.1 | 25 | yes |
| 7-Zip | zip Deflate -mx=9 | 7,175,359 | 54.13% | 7.59 (0.18) | 1.7 | 10.21 | 61 | 0.12 (0.00) | 109.4 | 7 | yes |
| 7-Zip | zip Deflate -mx=5 | 7,219,841 | 54.46% | 1.12 (0.07) | 11.3 | 1.38 | 56 | 0.12 (0.02) | 106.5 | 7 | yes |
| bzip2 | tar \| bzip2 -9 | 7,248,291 | 54.68% | 1.81 (0.22) | 7.0 | 1.83 | 17 | 1.14 (0.10) | 11.1 | 14 | yes |
| zstd | tar \| zstd -3 -T0 | 7,314,080 | 55.17% | 0.16 (0.01) | 78.0 | 0.22 | 32 | 0.07 (0.01) | 193.1 | 15 | yes |
| packer | Fast Extraction | 7,943,861 | 59.92% | 1.10 (0.13) | 11.5 | 2.55 | 128 | 0.04 (0.00) | 285.8 | 27 | yes |
| packer | Quick | 8,883,915 | 67.01% | 0.34 (0.03) | 37.1 | 0.31 | 40 | 0.05 (0.01) | 256.7 | 27 | yes |

#### public-text (11 files, 2,928,371 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 706,383 | 24.12% | 4.47 (0.24) | 0.6 | 6.19 | 48 | 0.31 (0.02) | 8.9 | 18 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 769,539 | 26.28% | 6.26 (0.48) | 0.4 | 6.10 | 48 | 0.04 (0.00) | 78.9 | 15 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 777,013 | 26.53% | 0.55 (0.09) | 5.1 | 0.98 | 46 | 0.06 (0.01) | 45.3 | 10 | yes |
| xz | tar \| xz -6 -T0 | 777,372 | 26.55% | 1.19 (0.11) | 2.4 | 1.17 | 58 | 0.06 (0.00) | 46.0 | 18 | yes |
| xz | tar \| xz -9 -T0 | 777,372 | 26.55% | 1.13 (0.06) | 2.5 | 1.14 | 106 | 0.06 (0.00) | 47.5 | 18 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 784,031 | 26.77% | 0.46 (0.02) | 6.0 | 0.90 | 46 | 0.05 (0.00) | 52.7 | 10 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 797,538 | 27.23% | 1.14 (0.09) | 2.4 | 1.16 | 159 | 0.03 (0.00) | 92.1 | 15 | yes |
| packer | Balanced | 820,015 | 28.00% | 0.41 (0.32) | 6.9 | 0.23 | 28 | 0.04 (0.01) | 62.1 | 12 | yes |
| bzip2 | tar \| bzip2 -9 | 840,617 | 28.71% | 0.40 (0.05) | 7.0 | 0.40 | 17 | 0.17 (0.03) | 16.0 | 14 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 862,433 | 29.45% | 0.13 (0.00) | 21.4 | 0.12 | 22 | 0.03 (0.00) | 86.2 | 15 | yes |
| zstd | tar \| zstd -3 -T0 | 897,766 | 30.66% | 0.06 (0.01) | 47.4 | 0.05 | 15 | 0.03 (0.00) | 88.2 | 15 | yes |
| 7-Zip | zip Deflate -mx=9 | 954,043 | 32.58% | 0.97 (0.02) | 2.9 | 3.48 | 53 | 0.04 (0.01) | 64.9 | 6 | yes |
| 7-Zip | zip Deflate -mx=5 | 961,998 | 32.85% | 0.19 (0.06) | 15.0 | 0.56 | 47 | 0.05 (0.01) | 61.1 | 6 | yes |
| packer | Fast Extraction | 1,102,378 | 37.64% | 0.31 (0.03) | 8.9 | 0.34 | 28 | 0.02 (0.00) | 120.1 | 9 | yes |
| packer | Quick | 1,467,486 | 50.11% | 0.10 (0.00) | 27.9 | 0.08 | 15 | 0.02 (0.00) | 120.3 | 9 | yes |

#### sources (2,319 files, 33,283,838 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 6,387,617 | 19.19% | 109.51 (8.50) | 0.3 | 146.01 | 463 | 3.56 (0.43) | 8.9 | 105 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 6,491,842 | 19.50% | 8.71 (0.60) | 3.6 | 13.51 | 335 | 2.65 (0.16) | 12.0 | 40 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 6,598,601 | 19.83% | 8.29 (0.80) | 3.8 | 12.36 | 335 | 2.54 (0.30) | 12.5 | 40 | yes |
| xz | tar \| xz -9 -T0 | 6,611,704 | 19.86% | 16.07 (1.43) | 2.0 | 16.82 | 420 | 1.80 (0.36) | 17.7 | 85 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 6,616,025 | 19.88% | 83.67 (6.88) | 0.4 | 83.04 | 218 | 1.80 (0.25) | 17.6 | 28 | yes |
| xz | tar \| xz -6 -T0 | 6,683,992 | 20.08% | 10.81 (0.90) | 2.9 | 16.21 | 236 | 1.84 (0.19) | 17.2 | 63 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 6,824,559 | 20.50% | 16.91 (1.08) | 1.9 | 16.68 | 198 | 1.48 (0.12) | 21.4 | 46 | yes |
| packer | Balanced | 7,502,100 | 22.54% | 13.18 (1.26) | 2.4 | 18.86 | 152 | 3.56 (0.53) | 8.9 | 65 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 7,943,338 | 23.87% | 2.00 (0.14) | 15.9 | 1.98 | 67 | 1.55 (0.11) | 20.5 | 29 | yes |
| bzip2 | tar \| bzip2 -9 | 8,116,192 | 24.38% | 4.65 (0.54) | 6.8 | 4.69 | 18 | 3.44 (0.66) | 9.2 | 14 | yes |
| zstd | tar \| zstd -3 -T0 | 8,732,244 | 26.24% | 0.95 (0.09) | 33.3 | 1.17 | 49 | 2.02 (0.21) | 15.7 | 15 | yes |
| packer | Fast Extraction | 10,526,698 | 31.63% | 2.99 (0.38) | 10.6 | 8.44 | 155 | 3.25 (0.38) | 9.8 | 43 | yes |
| 7-Zip | zip Deflate -mx=9 | 10,648,523 | 31.99% | 6.42 (0.42) | 4.9 | 33.02 | 68 | 2.44 (0.21) | 13.0 | 8 | yes |
| 7-Zip | zip Deflate -mx=5 | 10,791,675 | 32.42% | 1.10 (0.11) | 28.7 | 5.53 | 59 | 2.64 (0.23) | 12.0 | 8 | yes |
| packer | Quick | 14,269,833 | 42.87% | 1.65 (0.34) | 19.3 | 1.40 | 68 | 3.51 (0.52) | 9.0 | 52 | yes |

## Where the baselines win

Archive sizes are exact (every run of a row gave the same size); times are
means of 3 interleaved runs, so differences of less than about two standard
deviations are not meaningful. **Packer Maximum now produces the smallest
archive on all five corpora** (`binaries` -1.16% vs `7z -mx=9`, `logs`
-13.99% vs `bzip2 -9` and -20.49% vs `7z -mx=9`, `mixed` -15.60% vs
`7z -mx=9`, `public-text` -8.21% vs `brotli -q 11` and -9.09% vs `7z -mx=9`,
`sources` -1.61% vs `7z -mx=9`), thanks to the compact format 1.1 index
(D-0063), `bcj2-x86` (D-0056), the LZMA SDK encoder (D-0066), PNG scanline
unfiltering (D-0058/D-0068), Brunsli JPEG repacking, and stream rebuilders.
The baselines win in speed, small-file extraction time, and extraction memory:

- **Creation speed at maximum compression.** `7z LZMA2 -mx=9` creates
  `binaries` 2.8 times faster than Packer Maximum (12.79 s against 36.05 s for
  1.16% more bytes), `sources` 12.6 times faster (8.71 s against 109.51 s for
  1.61% more bytes, because Packer evaluates multiple codec contenders,
  PNG/DEFLATE/XZ stream transforms, and per-item transform guards), and
  `mixed` 16.4 times faster (2.20 s against 36.16 s for 18.5% more bytes). On
  `logs` and `public-text`, Packer Maximum is both smaller and faster to
  create than `7z -mx=9` (`logs`: 8.49 s vs 19.47 s) and `brotli -q 11`
  (`public-text`: 4.47 s vs 6.26 s).
- **Packer Balanced against slower settings of the baselines.** Balanced
  favours speed (`zstd` level 9 with a 128 MiB window, D-0076): on `binaries`
  it beats `xz -6` in size at 7.5 times the speed (12,805,986 bytes in 1.81 s
  against 14,100,468 in 13.50 s), while slower baselines (`7z -mx=9`, `xz -9`,
  `zstd -19 --long=27`) are 38-50% smaller in 12-23 s; on `logs` ZIP Deflate
  `-mx=5` is 6.6% smaller in similar time (6,658,911 bytes in 1.67 s against
  7,129,909 in 1.77 s); on `mixed` `7z -mx=9` is 1.9% smaller (6,219,908 in
  2.20 s against 6,337,202 in 3.02 s).
- **Quick against `zstd -3`.** On every corpus `zstd -3 -T0` makes a
  smaller archive in less wall time than Packer Quick (which chooses `lz4`
  level 1 under `maximize_speed`). Quick and Fast Extraction extract faster
  than `zstd -3` on `binaries` (584 and 501 MiB/s against 320), `logs` (369
  and 571 MiB/s against 323), `mixed` (257 and 286 MiB/s against 193), and
  `public-text` (120 MiB/s against 88).
- **Extracting many small files.** The `sources` corpus (2,319 files)
  extracts in 3.25-3.56 s across Packer's four profiles (ordered by block via
  D-0084); `zstd -19 --long=27` takes 1.48 s, `brotli -q 5` 1.55 s, `xz`
  1.80-1.84 s, `zstd -3` 2.02 s, and `7z` 2.54-2.65 s. Packer
  writes each file to a temporary name and renames it into place after its
  digest is verified (D-0018), and writes files on one
  thread (L-008); the per-file create and rename cost dominates on this
  host.
- **Memory.** When creating, Packer Maximum's peak working set is 48-463 MiB
  on `public-text`, `logs`, `mixed`, and `sources` (comparable to `xz -9` and
  `7z -mx=9` at 335-420 MiB) and 878 MiB on the 50 MiB `binaries` corpus
  (BCJ2 + parallel Stage 7 contenders, D-0083). When extracting, Packer
  Maximum uses 18-171 MiB against at most 18-114 MiB for `xz -9`.

Packer is smallest where it chooses a method per block, splits executables
with `bcj2-x86`, or rebuilds embedded streams. On `binaries` (50.0 MiB across
four executables), `bcj2-x86` plus LZMA2 (`encoder=1`) and cross-file chunk
deduplication beat `7z LZMA2 -mx=9` by 75,777 bytes. On `logs`, Maximum is
14.0% smaller than `bzip2 -9` and 20.5% smaller than `7z -mx=9` via `bsc`. On
`mixed` it is 15.6% smaller than `7z -mx=9` by rebuilding DEFLATE/gzip/XZ/zstd
streams, splitting TAR/ZIP containers, and repacking JPEGs with Brunsli and
PNGs with `png-unfilter`. On `public-text` it is 8.2% smaller than
`brotli -q 11` (PPMd + LZMA2 + Brunsli), and on `sources` it is 1.6% smaller
than `7z -mx=9`.

Fairness notes: Packer flushes the finished archive to the device before
renaming it into place (D-0018), which its creation times include; the
baselines do not flush. Packer's extraction verifies a BLAKE3 digest of
every file and renames each into place; 7-Zip checks CRC-32 values, and the
tar pipelines check the stream checksums of their formats.

## Against 7-Zip ultra (D-0063)

Single runs of `packer create --deterministic --threads 2` against
`7z a -t7z -mx=9 -ms=on` (solid LZMA2; 64 and 256 MiB dictionaries gave the
same sizes), on 2026-11-25, with other jobs on the machine, so times are
indicative only. `diverse` is 162,182,728 bytes in 6,411 files from local
software installations (fonts, a Python library and its DLLs, Git's shared
files with the Vim runtime, Perl modules, and gettext catalogs, Tcl, web
assets), not part of the reproducible corpora.

| Corpus | 7-Zip ultra | Packer | Profile | Difference |
|---|---:|---:|---|---:|
| diverse | 47,081,184 (241 s) | 44,362,255 (552 s) | Maximum | -5.8% |
| diverse | 47,081,184 | 51,071,173 (104 s) | Balanced | +8.5% |
| sources | 6,290,387 | 6,304,061 | Maximum | +0.2% |
| sources | 6,290,387 | 6,186,808 | Maximum, `verification.redundant_index=false` | -1.6% |
| binaries | 3,824,179 | 3,849,574 | Maximum | +0.7% |
| png (104 files) | 16,774,649 | 15,506,739 | Maximum | -7.6% |
| logs | 5,934,430 | 4,718,876 | Maximum | -20.5% |
| audio | 8,483,787 | 5,350,794 | Maximum | -36.9% |

The png, logs, and audio rows were written with format 1.0's index, which
was larger. On sources the compressed blocks (6,069,231 bytes) are smaller
than 7-Zip's whole archive; the index, stored twice, holds a BLAKE3-256
digest per file (the format's integrity check), timestamps, and names
(117,255 bytes per copy, from 208,627 in format 1.0). On binaries, 7-Zip's
LZMA encoder is about 0.3% smaller than liblzma on the same filter and
settings (packer.exe with BCJ: 1,570,218 bytes as a 7z archive against
1,575,113 as a raw xz stream), and Packer's preset-9 LZMA2 is the best of
its candidates there.

With D-0066 Maximum also samples 7-Zip's encoder wherever lzma2 leads:
binaries 3,831,954 bytes (+0.2% against 7-Zip ultra; blocks 3,821,684,
the rest the index with a BLAKE3-256 digest per chunk) and sources
6,279,137 (-0.2%), both single runs on 2026-11-25 that extract identical to
their inputs. The encoders compared directly on the same LZMA2 settings
(dictionary 32 MiB):

| Input (BCJ on binaries only) | liblzma preset 9 | LZMA SDK, fb 273, mc 512 | Difference |
|---|---:|---:|---:|
| binaries, 25,822,208 bytes | 4,032,990 (10.7 s) | 4,014,796 (13.1 s) | -0.45% |
| sources, 31,815,233 bytes | 6,349,983 (12.9 s) | 6,315,478 (12.9 s) | -0.54% |
| logs, first 32 MiB | 5,901,722 (27.7 s) | 5,934,201 (46.2 s) | +0.55% | Balanced chooses zstd level 9 for text by its
objective (32 MiB of text: 6,834,269 bytes in 2.8 s, against 5,698,116 in
27.0 s with `xz -6`).

## Phase 10 changes measured

5742f1c is the last commit before the Phase 10 throughput work (D-0046);
7cfb3cd includes it and D-0047. Both builds ran in the same rounds as the
tables above (`--packer-baseline`), and each pair of rows produced the same
archive bytes and restored bit-exactly.

| Corpus | Profile | Archive bytes (both builds) | Compress s, 5742f1c | Compress s, 7cfb3cd | Change | CPU s, 5742f1c | CPU s, 7cfb3cd | Extract s, 5742f1c | Extract s, 7cfb3cd | Change | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| binaries | Balanced | 7,632,715 | 1.51 (0.12) | 0.99 (0.21) | -34% | 1.40 | 0.91 | 0.11 (0.02) | 0.11 (0.01) | -6% | yes |
| binaries | Fast Extraction | 11,789,945 | 2.64 (0.44) | 1.86 (0.35) | -29% | 4.56 | 6.19 | 0.07 (0.01) | 0.07 (0.01) | -2% | yes |
| binaries | Maximum | 4,036,361 | 22.29 (3.04) | 20.72 (3.00) | -7% | 21.93 | 20.52 | 0.31 (0.05) | 0.33 (0.07) | +5% | yes |
| binaries | Quick | 15,476,448 | 0.49 (0.04) | 0.45 (0.08) | -8% | 0.46 | 0.42 | 0.09 (0.03) | 0.06 (0.00) | -34% | yes |
| logs | Balanced | 7,004,126 | 2.03 (0.14) | 1.62 (0.12) | -20% | 2.06 | 1.69 | 0.10 (0.01) | 0.12 (0.02) | +22% | yes |
| logs | Fast Extraction | 9,998,091 | 4.54 (0.12) | 2.73 (0.56) | -40% | 6.11 | 9.48 | 0.09 (0.02) | 0.08 (0.02) | -10% | yes |
| logs | Maximum | 4,718,456 | 9.67 (0.26) | 10.12 (0.81) | +5% | 9.54 | 10.04 | 1.28 (0.15) | 1.28 (0.16) | -0% | yes |
| logs | Quick | 13,183,053 | 0.49 (0.03) | 0.56 (0.06) | +15% | 0.48 | 0.52 | 0.09 (0.01) | 0.07 (0.01) | -16% | yes |
| mixed | Balanced | 4,926,717 | 2.96 (0.04) | 2.16 (0.45) | -27% | 3.99 | 3.59 | 0.56 (0.06) | 0.54 (0.12) | -4% | yes |
| mixed | Fast Extraction | 5,993,249 | 0.53 (0.12) | 0.47 (0.03) | -12% | 1.11 | 1.02 | 0.06 (0.02) | 0.04 (0.00) | -31% | yes |
| mixed | Maximum | 4,173,256 | 14.89 (2.84) | 12.75 (1.33) | -14% | 31.49 | 29.96 | 1.52 (0.35) | 1.15 (0.04) | -24% | yes |
| mixed | Quick | 6,650,037 | 0.22 (0.03) | 0.27 (0.05) | +22% | 0.19 | 0.23 | 0.06 (0.00) | 0.05 (0.01) | -15% | yes |
| public-text | Balanced | 820,175 | 0.82 (0.26) | 0.24 (0.03) | -71% | 0.77 | 0.24 | 0.06 (0.02) | 0.06 (0.01) | +3% | yes |
| public-text | Fast Extraction | 1,102,556 | 0.28 (0.05) | 0.27 (0.07) | -0% | 0.29 | 0.30 | 0.04 (0.00) | 0.03 (0.00) | -20% | yes |
| public-text | Maximum | 706,889 | 4.07 (1.09) | 4.12 (1.13) | +1% | 5.26 | 5.39 | 0.38 (0.12) | 0.31 (0.07) | -18% | yes |
| public-text | Quick | 1,467,664 | 0.09 (0.03) | 0.32 (0.42) | +253% | 0.05 | 0.07 | 0.04 (0.01) | 0.03 (0.01) | -13% | yes |
| sources | Balanced | 7,496,835 | 8.83 (2.11) | 4.87 (0.27) | -45% | 9.97 | 10.49 | 3.79 (0.92) | 2.64 (0.20) | -30% | yes |
| sources | Fast Extraction | 10,256,024 | 3.63 (0.21) | 2.34 (0.28) | -36% | 5.46 | 7.29 | 4.57 (1.45) | 2.44 (0.18) | -47% | yes |
| sources | Maximum | 6,506,398 | 27.35 (1.23) | 27.77 (6.46) | +2% | 47.24 | 54.44 | 8.16 (6.23) | 4.48 (0.52) | -45% | yes |
| sources | Quick | 13,853,909 | 0.84 (0.05) | 1.05 (0.35) | +26% | 0.87 | 0.91 | 3.76 (0.40) | 2.68 (0.71) | -29% | yes |

- **Creation.** Balanced is 20-71% faster on every corpus. Fast
  Extraction is 29-40% faster on binaries, logs, and sources and 12% on
  mixed; public-text is unchanged. This comes from running the zlib
  settings search and the candidate trials concurrently (D-0046). Fast
  Extraction's CPU time rose (binaries 4.56 to 6.19 s, logs 6.11 to
  9.48 s) because more of its work runs at once. Maximum changed by -14% to
  +5%, within the spread of its runs.
- **Quick.** Quick shows no measurable change. Public-text and sources
  each had one slow run in the new build (0.80 s against 0.08-0.09 s, and
  1.46 s against 0.82-0.88 s); the other runs overlap the old build's. On
  logs the new build's runs (0.51-0.62 s) are slightly above the old
  build's (0.46-0.52 s).
- **Extraction.** Sources extracts 29-47% faster with every profile,
  because blocks are now decoded ahead on worker threads (D-0046), and
  mixed Maximum 24% faster. The other extraction times are 0.03-0.33 s,
  where process start-up is a large part of the time and the differences
  are within the spread of the runs.

## Extracting many small files

L-008 records why sources extracts slower than the baselines. The
breakdown comes from a build of a58b148 with temporary stage timers around
the creation and commit of each output file (removed afterwards). It
extracted the sources corpus's Balanced archive twice on this host:

| Stage | Run 1 s | Run 2 s |
|---|---:|---:|
| Create temporary files (`CreateFileW`, `CREATE_NEW`) | 3.163 | 2.530 |
| Write, close, and rename into place | 1.451 | 2.552 |
| of which close and rename (`MoveFileExW`) | 1.151 | 1.595 |
| Restore metadata | 0.346 | 0.534 |
| Decode and check | 0.127 | 0.107 |
| Extraction, wall time | 5.61 | 6.26 |

The same 2,239 files written by a Python program through the same Win32
calls, without Packer:

| Mode | Create s | Write s | Close s | Rename s | Total s |
|---|---:|---:|---:|---:|---:|
| Final names directly | 2.21 | 0.65 | 0.34 | 0.00 | 3.21 |
| Temporary names, then `MoveFileExW` | 2.51 | 0.55 | 0.38 | 1.80 | 5.23 |
| Final names directly (second pair) | 3.71 | 0.85 | 0.49 | 0.00 | 5.05 |
| Temporary names, then `MoveFileExW` (second pair) | 5.96 | 1.39 | 0.96 | 3.31 | 11.63 |

Renaming through the open handle (`SetFileInformationByHandle` with
`FileRenameInfo`) took 10.70 and 11.17 s in total against 9.28 and 11.30 s
for `MoveFileExW` in the same runs, so it was not adopted. Creating the
files costs about as much from Python as from Packer; the rename into place
is the cost of never leaving an incomplete file under its final name
(D-0018).

## Temporary storage, overhead, and ablation

`packer bench <corpus>/data --ablate all --repeat 3 --deterministic --json`
with the `623f781` Clang 22.1.3 ThinLTO build, base profile Balanced. `packer
bench` archives the corpus's `data` directory as one input, so its paths carry
one more level and its archives are up to 0.11% larger than the rows above.
"Change" is relative to the reference row.

- **Temporary bytes (peak):** the largest size the archive's temporary
  file reached while blocks were written. This is the figure the storage
  limit (`resources.max_temp_storage_mib`) checks; the index and trailer,
  written after the last block, are not counted in it.
- **Overhead bytes:** the archive minus the block payloads: header, index,
  the secondary index copy, and trailer.

#### public-text (11 files, 2,928,371 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced (reference) | 820,295 | +0.00% | 2,708 | 817,795 | 0.24 (0.01) | 0.03 (0.00) | 23 | yes |
| Balanced without shared dictionaries | 820,295 | +0.00% | 2,708 | 817,795 | 0.43 (0.31) | 0.03 (0.01) | 21 | yes |
| Balanced without block filters | 820,295 | +0.00% | 2,708 | 817,795 | 0.21 (0.00) | 0.03 (0.00) | 21 | yes |
| Balanced without deduplication | 820,455 | +0.02% | 2,376 | 818,287 | 0.22 (0.00) | 0.03 (0.00) | 21 | yes |
| Balanced without solid blocks (1 MiB blocks) | 826,779 | +0.79% | 2,960 | 824,075 | 0.23 (0.03) | 0.03 (0.00) | 28 | yes |
| Balanced without stream transforms | 843,329 | +2.81% | 2,606 | 840,931 | 0.18 (0.01) | 0.02 (0.00) | 21 | yes |

delta coding: already off in Balanced

#### sources (2,319 files, 33,283,838 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced without deduplication | 7,469,955 | -0.54% | 244,348 | 7,225,911 | 12.27 (0.24) | 3.31 (0.51) | 146 | yes |
| Balanced (reference) | 7,510,584 | +0.00% | 248,278 | 7,262,610 | 12.38 (0.11) | 3.11 (0.43) | 148 | yes |
| Balanced without shared dictionaries | 7,510,586 | +0.00% | 248,280 | 7,262,610 | 12.29 (0.17) | 3.11 (0.40) | 147 | yes |
| Balanced without block filters | 7,570,091 | +0.79% | 248,302 | 7,322,093 | 11.96 (0.09) | 2.79 (0.03) | 144 | yes |
| Balanced without stream transforms | 7,791,229 | +3.74% | 244,080 | 7,547,453 | 2.60 (0.36) | 2.55 (0.21) | 94 | yes |
| Balanced without solid blocks (1 MiB blocks) | 8,279,564 | +10.24% | 259,300 | 8,022,776 | 12.43 (0.08) | 2.92 (0.10) | 86 | yes |

delta coding: already off in Balanced

#### binaries (4 files, 49,984,512 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced (reference) | 12,806,260 | +0.00% | 11,284 | 12,795,136 | 1.98 (0.37) | 0.19 (0.04) | 172 | yes |
| Balanced without shared dictionaries | 12,806,260 | +0.00% | 11,284 | 12,795,136 | 1.91 (0.27) | 0.15 (0.00) | 163 | yes |
| Balanced without stream transforms | 12,806,260 | +0.00% | 11,284 | 12,795,136 | 1.66 (0.00) | 0.16 (0.01) | 170 | yes |
| Balanced without block filters | 12,939,175 | +1.04% | 11,260 | 12,928,075 | 1.86 (0.37) | 0.12 (0.01) | 139 | yes |
| Balanced without deduplication | 15,579,146 | +21.65% | 1,522 | 15,577,784 | 1.73 (0.09) | 0.13 (0.02) | 161 | yes |
| Balanced without solid blocks (1 MiB blocks) | 16,030,335 | +25.18% | 17,722 | 16,014,885 | 2.30 (0.19) | 0.07 (0.00) | 132 | yes |

delta coding: already off in Balanced

#### logs (4 files, 33,554,674 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced without solid blocks (1 MiB blocks) | 6,931,576 | -2.79% | 6,240 | 6,926,984 | 0.92 (0.02) | 0.05 (0.01) | 101 | yes |
| Balanced (reference) | 7,130,177 | +0.00% | 1,468 | 7,128,869 | 1.64 (0.04) | 0.11 (0.00) | 100 | yes |
| Balanced without deduplication | 7,130,177 | +0.00% | 1,468 | 7,128,869 | 1.60 (0.07) | 0.11 (0.01) | 97 | yes |
| Balanced without shared dictionaries | 7,130,177 | +0.00% | 1,468 | 7,128,869 | 1.63 (0.04) | 0.09 (0.01) | 98 | yes |
| Balanced without block filters | 7,130,177 | +0.00% | 1,468 | 7,128,869 | 1.71 (0.05) | 0.11 (0.01) | 98 | yes |
| Balanced without stream transforms | 7,130,177 | +0.00% | 1,468 | 7,128,869 | 1.70 (0.08) | 0.11 (0.01) | 97 | yes |

delta coding: already off in Balanced

#### mixed (16 files, 13,256,929 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced without deduplication | 6,336,298 | -0.02% | 7,152 | 6,329,402 | 2.29 (0.03) | 0.48 (0.02) | 86 | yes |
| Balanced (reference) | 6,337,496 | +0.00% | 8,478 | 6,329,274 | 2.28 (0.03) | 0.46 (0.02) | 89 | yes |
| Balanced without shared dictionaries | 6,337,498 | +0.00% | 8,480 | 6,329,274 | 2.31 (0.04) | 0.47 (0.01) | 86 | yes |
| Balanced without block filters | 6,474,419 | +2.16% | 8,454 | 6,466,221 | 2.44 (0.30) | 0.48 (0.00) | 74 | yes |
| Balanced without solid blocks (1 MiB blocks) | 6,534,919 | +3.12% | 11,496 | 6,524,591 | 2.94 (0.01) | 0.46 (0.02) | 67 | yes |
| Balanced without stream transforms | 6,898,784 | +8.86% | 2,990 | 6,896,050 | 0.64 (0.01) | 0.04 (0.00) | 43 | yes |

delta coding: already off in Balanced

- **Deduplication** saves 21.7% on `binaries`, whose four executables share
  library code. On `sources` the archive is 0.54% smaller without it (and
  0.02% on `mixed`). This is the case L-022 records: a repeat beyond the
  shortest history among the enabled codecs becomes a chunk reference
  even where the codec that wins the block would have matched it.
- **Solid blocks** save 25.2% on `binaries` (aided by `codecs.zstd.window_log=27`,
  D-0076) and 10.2% on `sources`. On `logs`, 1 MiB blocks are 2.79% smaller
  and create in 0.92 s against 1.64 s.
- **Block filters** (x86 BCJ on executable data) save 1.0% on `binaries`,
  2.2% on `mixed`, and 0.8% on `sources`.
- **Stream transforms** save 8.9% on `mixed`, 3.7% on `sources`, and 2.8% on
  `public-text`. They cost time: on `mixed` 2.28 s against 0.64 s to create
  and 0.46 s against 0.04 s to extract; on `sources` 12.38 s against 2.60 s
  to create.
- **Shared dictionaries** made no difference larger than 2 bytes on these
  corpora, and **delta coding** is already off in Balanced.
- **Overhead on sources.** Format 1.1's compact index (D-0063) cuts the
  overhead on `sources` (2,319 files) to 248,278 bytes (3.3% of the archive,
  two copies of ~124 KB each, down from 410,358 bytes / 5.5% in format 1.0),
  storing a 32-byte BLAKE3 digest once per distinct single-chunk or derived
  file stream.

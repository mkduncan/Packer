# Benchmarks

Two facilities measure Packer (see also [docs/cli.md](cli.md)):

- `packer bench` (D-0042), inside the application and the GUI Benchmark
  panel: codecs with parameters, complete profiles, and ablation of
  deduplication, dictionaries, delta coding, block filters, stream
  transforms, and solid blocks, each through real creation and extraction
  with byte-for-byte comparison and repeated-run statistics.
- `scripts/bench-baselines.py`, a development workflow: Packer's profiles
  against external archivers and compressors on scripted corpora (plus an
  optional public corpus such as Silesia). The external programs are
  separately installed or built benchmark tools; Packer never runs them and
  does not need them.

## Reproducing

All 9 CI benchmark corpora (5 scripted + 4 external) are pinned by SHA-256 in
[scripts/bench-corpora.json](../scripts/bench-corpora.json); `binaries` and
`mixed` use immutable `v0.2.4` release executables rather than the commit's own
build output.

```powershell
# Materialize all pinned corpora (reuses .deps/dl/ when SHA-256 matches, downloads the rest)
python scripts/bench-corpus.py --out <corpora> --external-manifest scripts/bench-corpora.json --cache <cache> --deps-cache .deps/dl
# Or materialize a subset:
python scripts/bench-corpus.py --out <corpora> --only public-text sources binaries logs mixed
# zstd's command-line program from the pinned zstd source (benchmark only)
scripts\msvc-env.cmd cmake --build --preset win-release --target packer_baseline_zstd
# 3 rounds of every row; JSON results, then the tables below
python scripts/bench-baselines.py --corpora <corpora> --work <scratch> --out results.json `
    [--packer-baseline <another packer.exe>]
python scripts/bench-baselines.py --report results.json
# Verify README CI tables match committed docs/reports/bench-ci.json
python scripts/bench-baselines.py --emit-readme docs/reports/bench-ci.json --check-readme README.md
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

All CI corpora below are verified against their `expected_tree_sha256` in
[scripts/bench-corpora.json](../scripts/bench-corpora.json). (The historical
`0.2.0` laptop tables in `## Results` below used that commit's own `binaries`
and `mixed` build output.)

| Corpus | Contents | Source |
|---|---|---|
| silesia | Standard public Silesia Compression Corpus (12 files: English literature, Mozilla binaries, medical imaging, chemical database, OpenOffice DLL, MySQL database, Polish text, Samba sources, star catalog, Webster dictionary, XML, X-ray) | Sebastian Deorowicz's `silesia.zip` (`https://sun.aei.polsl.pl/~sdeor/corpus/silesia.zip`, SHA-256 `0626e25f45c0ffb5dc801f13b7c82a3b75743ba07e3a71835a41e3d9f63c77af`, 211,938,580 bytes unpacked) |
| enwik8 | First 100,000,000 bytes of the 2006-03-03 English Wikipedia XML dump | M. Mahoney Hutter Prize corpus (`enwik8.zip`, SHA-256 `547994d9980ebed1288380d652999f38a14fe291a6247c157c3d33d4932534bc`) |
| wav-cc0 | 11 distinct CC0 lossless audio tracks decoded losslessly to canonical WAV (~32.5 MB PCM) | `ietf-wg-cellar/flac-test-files` subset (commit `aa7b0c6cf32994c106ae517a08134c28a96ff5b2`) |
| docs-office | 14 public CC0 scanned/image-bearing PDFs (5) and legacy OLE Office `.doc`/`.xls`/`.ppt` documents (9) | `openpreserve/format-corpus` (commit `be8d9e968cf857859ef2da032baaaa37252bd977`) |
| public-text | Canterbury large-corpus texts (alice29, asyoulik, lcet10, plrabn12) and Snappy's benchmark files (HTML, URL list, protocol buffer, PDF, JPEG, binary table) | Pinned `snappy-1.3.1` archive (`scripts/bench-corpora.json`) |
| sources | C sources, headers, documentation, build and test files | Pinned `zstd-1.6.0`, `xz-5.8.4`, `lzmasdk-25.01`, and `zlib-1.3.1` archives (regular files only) |
| binaries | 4 immutable statically linked Packer `v0.2.4` release executables (`packer`, `packer-gui`, `packer.exe`, `packer-gui.exe`) | `v0.2.4` release assets (`scripts/bench-corpora.json`) |
| logs | 4 synthetic server logs of 8 MiB | Deterministic generator in `scripts/bench-corpus.py` (seeds `1000..1003`) |
| mixed | Deterministic ZIP (`zstd-1.6.0/lib`) and `tar.gz` (`zlib-1.3.1`, Unix gzip OS byte), gzip-compressed log, 8 pinned JPEG test fixtures, 4 `snappy-1.3.1` files, and pinned `v0.2.4` Linux `packer` binary | Pinned archives + repo JPEG fixtures with recorded SHA-256 (`scripts/bench-corpora.json`) |
| gif-docs | 115 GIF images and animations (23 MiB) from the documentation of open-source projects. Runs only when named | GitHub repositories, each file pinned by commit and SHA-256 |
| base64-text | 19 texts with Base64 (46 MiB): notebooks with pictures, HTML reports with pictures and fonts, e-mails with attachments. Runs only when named | GitHub repositories, each file pinned by commit and SHA-256 |
| tables | 7 files (66 MiB): 6 CSV files with 8 to 66 columns, and JSON lines. Runs only when named | GitHub repositories, each file pinned by commit and SHA-256 |
| office (since `0.10.0`) | 501 documents (60 MiB): `.docx`, `.xlsx`, `.pptx`, `.xlsm`, `.vsdx`, `.doc`, `.xls`, `.ppt`. Runs only when named | `test-data` of the source release of Apache POI 5.2.5, taken in the order of a hash of their names up to 60 MiB; no file above 20 MiB, and no ZIP file that is damaged or inflates to more than 30 MiB |
| pdf (since `0.10.0`) | 572 PDF documents (60 MiB) of many programs. Runs only when named | `test/pdfs` of pdf.js 4.10.38, taken in the same way |
| jar (since `0.10.0`) | 7 Java libraries (24 MiB). Runs only when named | Maven Central, each file pinned by SHA-256 |
| game-data (since `0.10.0`) | 464 files (60 MiB) of SuperTuxKart: textures, models, tracks, sounds. Runs only when named | Debian's `supertuxkart-data` 1.4+dfsg-5, taken in the same way |
| tar-xz (since `0.10.0`) | 3 source releases as `.tar.xz` (33 MiB): git 2.45.0, coreutils 9.5, Python 3.12.3. Runs only when named | kernel.org, gnu.org, python.org, each file pinned by SHA-256 |
| sqlite (since `0.10.0`) | 2 SQLite databases (25 MiB): Northwind and Chinook. Runs only when named | GitHub repositories, each file pinned by commit and SHA-256 |
| mail (since `0.10.0`) | 6 months of the mailing list R-help (38 MiB) as mailboxes. Runs only when named | stat.ethz.ch, each file pinned by SHA-256 |
| iso (since `0.10.0`) | The installation image of Alpine Linux 3.20.3 for virtual machines (61 MiB). Runs only when named | dl-cdn.alpinelinux.org, pinned by SHA-256 |
| two-releases-large | Two Go source releases side by side, 1.23.0 and 1.25.0 (27,698 files, 244 MiB; larger than two solid blocks at Maximum). Runs only when named | `go1.23.0.src.tar.gz` and `go1.25.0.src.tar.gz` from go.dev, pinned by SHA-256 |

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

Re-measured on 2026-12-05 (Packer 0.2.0, commit `89e86c7`, Clang 22.1.3 +
`lld-link` ThinLTO, format 1.1 compact index, 3 interleaved rounds per corpus,
90 of 90 rows bit-exact across 6 corpora including Silesia).
Where an executable lives matters on this host: one byte-identical build
extracted the sources corpus in 5.52-5.98 s when run from the repository's
build folder and in 3.17-4.57 s when run from a copy in the scratch folder (4
alternating runs each, Phase 11), so compared builds must run from the same
folder.

Measured 2026-12-05T15:39:50-0500 (standard corpora) and 2026-12-05T17:44:55-0500 (Silesia) on 11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz (8 logical processors, 16 GiB), Windows-10-10.0.19045-SP0; 3 runs per row.

Programs: packer: Packer 0.2.0 (Clang 22.1.3 release, C++23, permissive distribution, Windows-AMD64); 7z: 7-Zip 26.06 (x64) : Copyright (c) 1999-2026 Igor Pavlov : 2026-11-06; tar: tar (GNU tar) 1.35; xz: xz (XZ Utils) 5.8.4; brotli: brotli 1.2.1; bzip2: bzip2, a block-sorting file compressor.  Version 1.0.8, 13-Jul-2019.; zstd: *** Zstandard CLI (64-bit) v1.6.0, by Yann Collet ***.

Packer's libraries: brotli (Google) 1.2.1, Brunsli c18b962 (2026-09-10), CharLS 2.4.5, Kanzi (kanzi-cpp) 2.6.0, libbsc 3.4.1, libbzip2 1.0.8, libdeflate 1.24, libFLAC 1.5.0, libjxl 0.13.0, liblzma (XZ Utils) 5.8.4, libwebp 1.6.0, libzpaq (Matt Mahoney) 7.15, lz4 (reference implementation) 1.10.0, lzfse (Apple) 1.0, LZMA SDK (Igor Pavlov) 25.01, snappy 1.3.1, TAK-X 2.18.0, zlib 1.3.1, Zopfli 1.0.3, zstd (reference implementation) 1.6.0.

#### silesia (12 files, 211,938,580 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 44,930,162 | 21.20% | 119.42 (6.24) | 1.7 | 324.15 | 1840 | 18.56 (0.79) | 10.9 | 439 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 48,688,183 | 22.97% | 126.54 (39.76) | 1.6 | 150.87 | 2088 | 4.31 (1.33) | 46.9 | 255 | yes |
| xz | tar \| xz -9 -T0 | 48,778,408 | 23.02% | 231.68 (66.06) | 0.9 | 181.92 | 1090 | 4.78 (1.48) | 42.3 | 331 | yes |
| xz | tar \| xz -6 -T0 | 49,503,956 | 23.36% | 39.25 (5.84) | 5.1 | 164.17 | 996 | 2.20 (0.61) | 92.0 | 302 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 49,597,354 | 23.40% | 61.76 (3.95) | 3.3 | 134.04 | 908 | 2.71 (0.60) | 74.5 | 256 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 49,766,944 | 23.48% | 937.87 (123.36) | 0.2 | 782.09 | 230 | 2.18 (0.84) | 92.6 | 29 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 52,600,489 | 24.82% | 109.60 (27.99) | 1.8 | 225.43 | 661 | 1.80 (0.70) | 112.1 | 141 | yes |
| bzip2 | tar \| bzip2 -9 | 54,594,198 | 25.76% | 34.61 (8.32) | 5.8 | 30.99 | 18 | 18.05 (2.18) | 11.2 | 14 | yes |
| packer | Balanced | 57,255,988 | 27.02% | 17.53 (1.33) | 11.5 | 32.67 | 361 | 2.12 (0.18) | 95.1 | 314 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 60,931,933 | 28.75% | 13.31 (2.52) | 15.2 | 11.34 | 98 | 2.06 (0.18) | 98.4 | 29 | yes |
| 7-Zip | zip Deflate -mx=9 | 64,726,889 | 30.54% | 92.08 (11.37) | 2.2 | 283.21 | 99 | 2.47 (0.71) | 81.8 | 7 | yes |
| 7-Zip | zip Deflate -mx=5 | 65,636,076 | 30.97% | 15.47 (4.45) | 13.1 | 41.22 | 92 | 2.14 (0.42) | 94.4 | 7 | yes |
| zstd | tar \| zstd -3 -T0 | 66,216,928 | 31.24% | 3.70 (2.10) | 54.6 | 4.05 | 91 | 3.32 (4.12) | 60.8 | 15 | yes |
| packer | Fast Extraction | 74,337,038 | 35.07% | 16.95 (3.17) | 11.9 | 41.43 | 221 | 0.45 (0.02) | 445.5 | 223 | yes |
| packer | Quick | 100,896,338 | 47.61% | 5.37 (1.30) | 37.6 | 4.55 | 248 | 0.37 (0.05) | 548.6 | 248 | yes |

#### binaries (4 files, 65,566,720 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 8,201,119 | 12.51% | 61.95 (11.61) | 1.0 | 98.77 | 1174 | 1.19 (0.59) | 52.4 | 144 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 8,240,630 | 12.57% | 21.06 (0.79) | 3.0 | 28.43 | 634 | 1.07 (0.51) | 58.3 | 77 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 8,886,854 | 13.55% | 23.72 (4.16) | 2.6 | 26.43 | 384 | 1.49 (1.54) | 42.0 | 78 | yes |
| xz | tar \| xz -9 -T0 | 9,027,196 | 13.77% | 39.93 (10.42) | 1.6 | 36.47 | 711 | 0.71 (0.12) | 88.7 | 145 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 9,960,309 | 15.19% | 46.16 (19.69) | 1.4 | 35.07 | 231 | 0.46 (0.44) | 135.9 | 75 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 12,672,421 | 19.33% | 356.29 (97.67) | 0.2 | 282.13 | 229 | 0.67 (0.22) | 93.4 | 29 | yes |
| xz | tar \| xz -6 -T0 | 19,002,016 | 28.98% | 18.29 (3.44) | 3.4 | 39.41 | 372 | 1.12 (0.37) | 55.9 | 109 | yes |
| packer | Balanced | 21,122,397 | 32.22% | 4.31 (0.71) | 14.5 | 6.68 | 233 | 0.26 (0.10) | 236.3 | 146 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 22,897,806 | 34.92% | 3.49 (1.29) | 17.9 | 3.10 | 83 | 0.79 (0.45) | 79.6 | 29 | yes |
| 7-Zip | zip Deflate -mx=9 | 24,530,787 | 37.41% | 25.42 (3.56) | 2.5 | 68.56 | 52 | 0.70 (0.13) | 89.3 | 7 | yes |
| bzip2 | tar \| bzip2 -9 | 24,549,665 | 37.44% | 12.99 (5.27) | 4.8 | 10.46 | 18 | 5.36 (0.13) | 11.7 | 14 | yes |
| 7-Zip | zip Deflate -mx=5 | 24,772,808 | 37.78% | 3.86 (0.87) | 16.2 | 9.80 | 49 | 0.81 (0.28) | 77.5 | 7 | yes |
| zstd | tar \| zstd -3 -T0 | 25,312,565 | 38.61% | 0.45 (0.08) | 138.6 | 1.25 | 89 | 0.23 (0.05) | 269.8 | 15 | yes |
| packer | Fast Extraction | 29,238,049 | 44.59% | 4.81 (1.06) | 13.0 | 13.92 | 206 | 0.28 (0.14) | 221.8 | 75 | yes |
| packer | Quick | 35,673,500 | 54.41% | 1.88 (0.72) | 33.2 | 1.69 | 152 | 0.15 (0.03) | 403.7 | 101 | yes |

#### logs (4 files, 33,554,674 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 4,599,259 | 13.71% | 26.18 (3.80) | 1.2 | 20.15 | 299 | 9.40 (0.66) | 3.4 | 106 | yes |
| bzip2 | tar \| bzip2 -9 | 5,486,016 | 16.35% | 11.03 (2.27) | 2.9 | 6.84 | 17 | 6.09 (2.79) | 5.3 | 14 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 5,779,605 | 17.22% | 212.87 (21.32) | 0.2 | 126.50 | 203 | 1.04 (0.26) | 30.8 | 28 | yes |
| xz | tar \| xz -9 -T0 | 5,902,276 | 17.59% | 75.55 (10.02) | 0.4 | 43.30 | 348 | 1.06 (0.24) | 30.2 | 81 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 5,934,429 | 17.69% | 36.37 (3.54) | 0.9 | 37.20 | 365 | 0.87 (0.17) | 36.6 | 44 | yes |
| xz | tar \| xz -6 -T0 | 5,957,628 | 17.75% | 42.40 (0.57) | 0.8 | 36.90 | 215 | 0.84 (0.27) | 38.0 | 64 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 5,959,099 | 17.76% | 73.75 (8.03) | 0.4 | 44.54 | 195 | 3.84 (6.15) | 8.3 | 45 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 6,018,340 | 17.94% | 36.75 (5.61) | 0.9 | 30.44 | 365 | 1.34 (0.36) | 23.8 | 44 | yes |
| 7-Zip | zip Deflate -mx=9 | 6,596,525 | 19.66% | 26.02 (4.57) | 1.2 | 52.56 | 41 | 0.53 (0.13) | 60.4 | 7 | yes |
| 7-Zip | zip Deflate -mx=5 | 6,658,911 | 19.84% | 3.43 (0.46) | 9.3 | 7.62 | 38 | 0.41 (0.05) | 78.5 | 7 | yes |
| packer | Balanced | 7,129,909 | 21.25% | 3.98 (1.45) | 8.0 | 2.39 | 105 | 0.36 (0.20) | 89.3 | 46 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 7,343,627 | 21.89% | 3.66 (1.05) | 8.7 | 2.47 | 63 | 1.96 (1.59) | 16.4 | 27 | yes |
| zstd | tar \| zstd -3 -T0 | 8,078,534 | 24.08% | 0.51 (0.15) | 63.3 | 0.61 | 54 | 1.44 (1.70) | 22.3 | 15 | yes |
| packer | Fast Extraction | 9,998,023 | 29.80% | 4.47 (0.65) | 7.2 | 9.88 | 158 | 0.14 (0.06) | 232.3 | 50 | yes |
| packer | Quick | 13,182,983 | 39.29% | 1.74 (0.72) | 18.4 | 0.77 | 89 | 0.36 (0.21) | 89.0 | 52 | yes |

#### mixed (16 files, 17,041,121 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 6,358,532 | 37.31% | 50.34 (20.80) | 0.3 | 75.83 | 388 | 2.17 (1.07) | 7.5 | 71 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 7,332,635 | 43.03% | 4.91 (2.82) | 3.3 | 6.64 | 164 | 0.51 (0.34) | 31.8 | 24 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 7,460,033 | 43.78% | 4.36 (2.03) | 3.7 | 6.19 | 159 | 0.57 (0.48) | 28.4 | 23 | yes |
| xz | tar \| xz -6 -T0 | 7,608,720 | 44.65% | 11.28 (5.73) | 1.4 | 9.09 | 129 | 0.45 (0.25) | 36.0 | 43 | yes |
| xz | tar \| xz -9 -T0 | 7,618,676 | 44.71% | 11.51 (6.54) | 1.4 | 9.10 | 247 | 1.30 (1.77) | 12.5 | 52 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 7,685,852 | 45.10% | 101.62 (31.28) | 0.2 | 86.60 | 201 | 0.22 (0.04) | 73.7 | 28 | yes |
| packer | Balanced | 7,739,285 | 45.42% | 5.01 (2.79) | 3.2 | 5.64 | 105 | 0.72 (0.30) | 22.5 | 54 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 7,963,119 | 46.73% | 10.98 (7.31) | 1.5 | 7.92 | 180 | 0.78 (1.20) | 20.9 | 29 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 8,405,653 | 49.33% | 1.06 (0.58) | 15.3 | 0.88 | 50 | 0.40 (0.45) | 40.8 | 28 | yes |
| 7-Zip | zip Deflate -mx=9 | 8,737,253 | 51.27% | 13.45 (6.34) | 1.2 | 14.12 | 61 | 0.45 (0.48) | 35.8 | 7 | yes |
| 7-Zip | zip Deflate -mx=5 | 8,790,430 | 51.58% | 2.21 (1.03) | 7.3 | 2.03 | 56 | 0.23 (0.08) | 71.3 | 7 | yes |
| bzip2 | tar \| bzip2 -9 | 8,791,146 | 51.59% | 3.08 (0.67) | 5.3 | 3.01 | 18 | 1.74 (0.49) | 9.3 | 14 | yes |
| zstd | tar \| zstd -3 -T0 | 8,921,880 | 52.36% | 0.87 (1.19) | 18.7 | 0.30 | 38 | 0.77 (1.16) | 21.2 | 15 | yes |
| packer | Fast Extraction | 9,748,603 | 57.21% | 1.82 (0.89) | 8.9 | 3.88 | 148 | 0.16 (0.16) | 99.7 | 31 | yes |
| packer | Quick | 11,125,530 | 65.29% | 0.76 (0.60) | 21.4 | 0.46 | 48 | 0.16 (0.17) | 103.3 | 35 | yes |

#### public-text (11 files, 2,928,371 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 706,381 | 24.12% | 9.62 (1.55) | 0.3 | 9.33 | 48 | 1.03 (0.22) | 2.7 | 18 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 769,539 | 26.28% | 10.28 (0.29) | 0.3 | 8.85 | 48 | 0.06 (0.01) | 43.3 | 15 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 777,021 | 26.53% | 1.23 (0.15) | 2.3 | 1.29 | 46 | 0.15 (0.05) | 18.4 | 10 | yes |
| xz | tar \| xz -6 -T0 | 777,372 | 26.55% | 2.35 (0.25) | 1.2 | 1.83 | 57 | 0.15 (0.03) | 19.0 | 18 | yes |
| xz | tar \| xz -9 -T0 | 777,372 | 26.55% | 2.30 (0.14) | 1.2 | 1.81 | 106 | 0.16 (0.08) | 17.4 | 18 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 784,039 | 26.77% | 0.84 (0.01) | 3.3 | 1.27 | 46 | 0.11 (0.01) | 25.7 | 10 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 797,538 | 27.23% | 2.22 (0.28) | 1.3 | 1.92 | 159 | 0.19 (0.24) | 14.5 | 15 | yes |
| packer | Balanced | 820,011 | 28.00% | 0.58 (0.29) | 4.8 | 0.38 | 29 | 0.14 (0.09) | 19.9 | 13 | yes |
| bzip2 | tar \| bzip2 -9 | 840,617 | 28.71% | 0.57 (0.05) | 4.9 | 0.57 | 17 | 0.35 (0.01) | 8.1 | 14 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 862,433 | 29.45% | 0.24 (0.05) | 11.6 | 0.23 | 22 | 0.09 (0.06) | 31.5 | 14 | yes |
| zstd | tar \| zstd -3 -T0 | 897,766 | 30.66% | 0.10 (0.01) | 28.6 | 0.10 | 15 | 0.07 (0.01) | 41.9 | 15 | yes |
| 7-Zip | zip Deflate -mx=9 | 954,043 | 32.58% | 1.52 (0.03) | 1.8 | 3.80 | 53 | 0.10 (0.00) | 28.1 | 6 | yes |
| 7-Zip | zip Deflate -mx=5 | 961,998 | 32.85% | 0.40 (0.13) | 7.1 | 0.67 | 46 | 0.14 (0.07) | 20.6 | 6 | yes |
| packer | Fast Extraction | 1,102,374 | 37.64% | 0.79 (0.14) | 3.5 | 0.51 | 28 | 0.24 (0.16) | 11.8 | 10 | yes |
| packer | Quick | 1,467,482 | 50.11% | 0.27 (0.11) | 10.5 | 0.15 | 15 | 0.18 (0.11) | 15.9 | 10 | yes |

#### sources (2,319 files, 33,283,838 bytes)

| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | Extract s (sd) | MiB/s | Peak MiB | Bit-exact |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| packer | Maximum | 6,319,738 | 18.99% | 181.46 (12.22) | 0.2 | 196.49 | 512 | 9.14 (2.76) | 3.5 | 112 | yes |
| 7-Zip | 7z LZMA2 -mx=9 | 6,493,651 | 19.51% | 14.02 (1.98) | 2.3 | 17.22 | 335 | 8.47 (6.76) | 3.7 | 40 | yes |
| 7-Zip | 7z LZMA2 -mx=5 | 6,600,406 | 19.83% | 12.02 (1.58) | 2.6 | 14.96 | 335 | 4.37 (0.66) | 7.3 | 40 | yes |
| xz | tar \| xz -9 -T0 | 6,611,704 | 19.86% | 22.69 (7.83) | 1.4 | 21.18 | 419 | 2.58 (0.51) | 12.3 | 85 | yes |
| brotli | tar \| brotli -q 11 -w 24 | 6,616,025 | 19.88% | 175.29 (57.42) | 0.2 | 138.92 | 218 | 4.29 (0.45) | 7.4 | 28 | yes |
| xz | tar \| xz -6 -T0 | 6,683,992 | 20.08% | 17.19 (2.93) | 1.8 | 21.12 | 236 | 3.26 (1.09) | 9.7 | 66 | yes |
| zstd | tar \| zstd -19 --long=27 -T0 | 6,824,559 | 20.50% | 29.95 (1.53) | 1.1 | 25.01 | 198 | 3.24 (0.81) | 9.8 | 46 | yes |
| packer | Balanced | 7,506,601 | 22.55% | 36.62 (11.41) | 0.9 | 37.71 | 154 | 9.52 (0.19) | 3.3 | 66 | yes |
| brotli | tar \| brotli -q 5 -w 24 | 7,943,338 | 23.87% | 4.49 (1.81) | 7.1 | 3.34 | 67 | 4.10 (1.40) | 7.7 | 28 | yes |
| bzip2 | tar \| bzip2 -9 | 8,116,192 | 24.38% | 8.10 (2.80) | 3.9 | 7.19 | 18 | 6.76 (2.27) | 4.7 | 14 | yes |
| zstd | tar \| zstd -3 -T0 | 8,732,244 | 26.24% | 1.35 (0.11) | 23.6 | 1.68 | 50 | 3.13 (0.49) | 10.1 | 15 | yes |
| packer | Fast Extraction | 10,531,018 | 31.64% | 5.41 (0.35) | 5.9 | 9.88 | 160 | 6.78 (0.19) | 4.7 | 45 | yes |
| 7-Zip | zip Deflate -mx=9 | 10,648,523 | 31.99% | 9.48 (1.15) | 3.3 | 40.71 | 67 | 5.25 (1.86) | 6.0 | 8 | yes |
| 7-Zip | zip Deflate -mx=5 | 10,791,675 | 32.42% | 1.91 (0.42) | 16.6 | 6.12 | 59 | 4.68 (0.50) | 6.8 | 8 | yes |
| packer | Quick | 14,274,079 | 42.89% | 11.76 (15.15) | 2.7 | 2.49 | 68 | 9.80 (3.47) | 3.2 | 52 | yes |

## Where the baselines win

Archive sizes are exact (every run of a row gave the same size); times are
means of 3 interleaved runs, so differences of less than about two standard
deviations are not meaningful. **Packer Maximum produces the smallest archive
on all six corpora** (`silesia` -7.72% vs `7z -mx=9`, `binaries` -0.48% vs
`7z -mx=9`, `logs` -16.16% vs `bzip2 -9` and -22.50% vs `7z -mx=9`, `mixed`
-13.28% vs `7z -mx=9`, `public-text` -8.21% vs `brotli -q 11` and -9.09% vs
`7z -mx=9`, `sources` -2.68% vs `7z -mx=9`), combining format 1.1's compact
index (D-0063), `bcj2-x86` (D-0056), the LZMA SDK encoder (D-0066), raw LZMA1
and expanded block filters (D-0086), PNG/raster/JPEG repacking (D-0058/D-0068/D-0087),
and bit-exact stream rebuilders. The baselines win in speed on most corpora,
small-file extraction time, and extraction memory:

- **Creation speed at maximum compression.** `7z LZMA2 -mx=9` creates
  `binaries` 2.9 times faster than Packer Maximum (21.06 s against 61.95 s for
  0.48% more bytes), `mixed` 10.3 times faster (4.91 s against 50.34 s for
  15.3% more bytes), and `sources` 12.9 times faster (14.02 s against 181.46 s
  for 2.75% more bytes, because Packer evaluates multiple codec contenders,
  stream rebuilders, and per-item transform guards). On `silesia`, creation
  times for Packer Maximum (`119.42 ± 6.24 s`) and `7z -mx=9`
  (`126.54 ± 39.76 s`) are within one standard deviation of each other and
  therefore not meaningfully separated in 3 rounds. On `logs`, Packer Maximum had
  a lower 3-run mean than `7z -mx=9` (`26.18 ± 3.80 s` vs
  `36.37 ± 3.54 s`, ~1.96 SD, borderline in 3 rounds) while `bzip2 -9` is faster (`11.03 ± 2.27 s`) for 19.3%
  more bytes. On `public-text`, Packer Maximum (`9.62 ± 1.55 s`) and
  `brotli -q 11` (`10.28 ± 0.29 s`) have comparable creation times within
  spread, while `7z -mx=9` is 7.8 times faster (`1.23 s`) for 10.0% more bytes.
- **Extraction speed at maximum compression.** On `silesia`, `7z -mx=9`
  extracts 4.3 times faster than Packer Maximum (4.31 s vs 18.56 s), and
  `zstd -19 --long=27` extracts in 1.80 s, because Packer Maximum picks `bsc`
  and `ppmd` on text/structured blocks where they beat LZMA2 in size at higher
  decode cost; the same shows up on `logs` (9.40 s vs 0.87 s for `7z -mx=9`).
  Packer's `Balanced` (2.12 s), `Fast Extraction` (0.45 s), and `Quick`
  (0.37 s) profiles trade ratio for much faster extraction on `silesia`.
- **Packer Balanced against slower settings of the baselines.** Balanced
  favours speed (`zstd` level 9 with `window_log=27` — up to 128 MiB, spanning
  the 32 MiB solid block, D-0076): on `silesia`
  it compresses 3.5 times faster than `7z -mx=5` (17.53 s vs 61.76 s) with
  comparable extraction time (2.12 ± 0.18 s vs 2.71 ± 0.60 s, within spread) while producing a 15.4% larger archive;
  on `binaries` it runs 4.2 times faster than `xz -6` (4.31 s vs 18.29 s) for
  11.2% more bytes; on `logs` ZIP Deflate `-mx=5` is 6.6% smaller in similar
  time (6,658,911 bytes in 3.43 s against 7,129,909 in 3.98 s); on `mixed`
  `7z -mx=9` is 5.3% smaller in similar time (7,332,635 in 4.91 s against
  7,739,285 in 5.01 s).
- **Quick against `zstd -3`.** (Since 0.10.0 Quick packs with zstd at level 3 and
  long matches itself, D-0115; these figures are of 0.2.0.) On every corpus
  `zstd -3 -T0` makes a smaller archive than Packer Quick (which chose `lz4`
  level 1 under `maximize_speed`), with lower 3-run mean creation times on five of six
  corpora (within ~2 SD of run-to-run spread; `mixed` means overlap at
  `0.87 ± 1.19 s` vs `0.76 ± 0.60 s`). On extraction, Quick and Fast Extraction
  had lower 3-run mean times than `zstd -3` on `silesia` (0.37 and 0.45 s vs
  3.32 ± 4.12 s), `logs` (0.36 and 0.14 s vs 1.44 ± 1.70 s), and `mixed` (0.16
  and 0.16 s vs 0.77 ± 1.16 s), and Quick on `binaries` (0.15 s vs 0.23 ± 0.05 s;
  Fast Extraction was 0.28 ± 0.14 s), though `zstd -3`'s high 3-run variance
  places each difference below 2 SD.
- **Extracting many small files.** The `sources` corpus (2,319 files) extracts
  in 6.78-9.80 s across Packer's four profiles (ordered by block via D-0084);
  `xz -9` takes 2.58 s, `zstd -3` 3.13 s, `zstd -19` 3.24 s, and `7z -mx=5`
  4.37 s. Packer writes each file to a temporary name and renames it into
  place after its digest is verified (D-0018), and `0.2.0`, measured here, wrote
  files on one thread; the per-file create and rename cost dominates on this
  host. `0.3.0` writes small files on up to four threads (L-008, D-0093):
  `sources` extracts 2.04 times as fast as with `0.2.5` on Windows and 1.63
  times on Linux (hosted runners, commit `2143724`, run `51320362919`).
- **Documents with pictures.** Since `0.4.0` Packer repacks the pictures and sound
  inside PDF and old Office files (D-0094). Against `0.3.0`, the `docs-office`
  archive is 15.4% smaller at Balanced and 17.0% at Maximum. It is created at
  0.61 and 0.87 times the speed and extracts in 0.44 and 0.52 s instead of 0.04
  and 0.15 s, with 79 and 104 MiB of memory instead of 42 and 61 MiB. The other
  eight corpora keep their size within 0.001% and their speed within 2% or
  better (hosted runners, commit `1853e0b`; [every row](reports/release-0.4.0-against-0.3.0.md)).
- **Memory.** On `silesia`, Packer Maximum peaks at 1,840 MiB during creation
  (less than `7z -mx=9` at 2,088 MiB, more than `xz -9` at 1,090 MiB) and
  439 MiB during extraction (against 255 MiB for `7z -mx=9` and 331 MiB for
  `xz -9`). On `binaries` (62.5 MiB), Packer Maximum peaks at 1,174 MiB
  (BCJ2 + parallel Stage 7 contenders, D-0083) against 634 MiB for `7z -mx=9`.

Packer is smallest where it chooses a method per block, splits executables
with `bcj2-x86`, or rebuilds embedded streams. On `silesia` (211.9 MB across
12 heterogeneous files), per-lane routing and adaptive selection over `bsc`,
`ppmd`, `lzma`/`lzma2`, and `bcj2-x86` beat `7z -mx=9` by 3,758,021 bytes
(-7.72%). On `binaries` (65.6 MB across four statically linked executables),
`bcj2-x86` plus LZMA2 (`encoder=1`) and cross-file chunk deduplication beat
`7z LZMA2 -mx=9` by 39,511 bytes. On `logs`, Maximum is 16.16% smaller than
`bzip2 -9` and 22.50% smaller than `7z -mx=9`. On `mixed` it is 13.28% smaller
than `7z -mx=9` by rebuilding DEFLATE/gzip/XZ/zstd streams, splitting TAR/ZIP
containers, and repacking JPEGs and PNGs. On `public-text` it is 8.21% smaller
than `brotli -q 11`, and on `sources` it is 2.68% smaller than `7z -mx=9`.

Fairness notes: Packer flushes the finished archive to the device before
renaming it into place (D-0018), which its creation times include; the
baselines do not flush. Packer's extraction verifies a BLAKE3 digest of
every file and renames each into place; 7-Zip checks CRC-32 values, and the
tar pipelines check the stream checksums of their formats.

## Against 7-Zip ultra (historical, 2026-11-25, pre-0.1.0, D-0063)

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
| logs, first 32 MiB | 5,901,722 (27.7 s) | 5,934,201 (46.2 s) | +0.55% |

Balanced chooses zstd level 9 for text by its
objective (32 MiB of text: 6,834,269 bytes in 2.8 s, against 5,698,116 in
27.0 s with `xz -6`).

## Phase 10 changes measured (historical, 2026-11-22, pre-0.1.0 before/after D-0046)

The `before` build is the last pre-0.1.0 revision before the Phase 10 throughput work (D-0046);
the `after` build includes D-0046 and D-0047. Both pre-0.1.0 builds ran together in the
same interleaved rounds (`--packer-baseline`, separate from the 0.2.0 Results
tables above), and each pair of rows produced the same archive bytes and
restored bit-exactly.

| Corpus | Profile | Archive bytes (both builds) | Compress s, before | Compress s, after | Change | CPU s, before | CPU s, after | Extract s, before | Extract s, after | Change | Bit-exact |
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

## Extracting many small files (historical pre-0.1.0 breakdown, 2026-11-22)

L-008 records why `sources` extracts slower than the baselines. The per-stage
breakdown below comes from an instrumented pre-0.1.0 build (2026-11-22, when the
`sources` corpus held 2,239 files; in 0.2.0 it holds 2,319 files and extracts
in 6.78-9.80 s in the Results table above) with temporary stage timers around
the creation and commit of each output file (removed afterwards). It extracted
the `sources` corpus's Balanced archive twice on this host:

| Stage | Run 1 s | Run 2 s |
|---|---:|---:|
| Create temporary files (`CreateFileW`, `CREATE_NEW`) | 3.163 | 2.530 |
| Write, close, and rename into place | 1.451 | 2.552 |
| of which close and rename (`MoveFileExW`) | 1.151 | 1.595 |
| Restore metadata | 0.346 | 0.534 |
| Decode and check | 0.127 | 0.107 |
| Extraction, wall time | 5.61 | 6.26 |

The same 2,239 files (from that 2026-11-22 snapshot) written by a Python program through the same
Win32 calls, without Packer:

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
with the 0.2.0 (`89e86c7`) Clang 22.1.3 ThinLTO build, base profile Balanced.
`packer bench` archives the corpus's `data` directory as one input, so its
paths carry one more level and its archives are up to 0.11% larger than the
rows above. "Change" is relative to the reference row.

- **Temporary bytes (peak):** the largest size the archive's temporary
  file reached while blocks were written. This is the figure the storage
  limit (`resources.max_temp_storage_mib`) checks; the index and trailer,
  written after the last block, are not counted in it.
- **Overhead bytes:** the archive minus the block payloads: header, index,
  the secondary index copy, and trailer.

#### public-text (11 files, 2,928,371 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced (reference) | 820,441 | +0.00% | 2,854 | 817,795 | 0.49 (0.29) | 0.05 (0.01) | 24 | yes |
| Balanced without shared dictionaries | 820,441 | +0.00% | 2,854 | 817,795 | 0.44 (0.11) | 0.06 (0.02) | 21 | yes |
| Balanced without block filters | 820,441 | +0.00% | 2,854 | 817,795 | 0.57 (0.37) | 0.06 (0.01) | 16 | yes |
| Balanced without deduplication | 820,593 | +0.02% | 2,514 | 818,287 | 0.42 (0.10) | 0.08 (0.03) | 21 | yes |
| Balanced without solid blocks (1 MiB blocks) | 826,923 | +0.79% | 3,104 | 824,075 | 0.83 (0.04) | 0.07 (0.02) | 30 | yes |
| Balanced without stream transforms | 843,475 | +2.81% | 2,752 | 840,931 | 0.33 (0.03) | 0.05 (0.05) | 21 | yes |

delta coding: already off in Balanced

#### sources (2,319 files, 33,283,838 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced without deduplication | 7,478,782 | -0.54% | 252,936 | 7,226,150 | 26.67 (2.93) | 6.04 (0.60) | 149 | yes |
| Balanced (reference) | 7,519,187 | +0.00% | 256,760 | 7,262,731 | 37.39 (25.66) | 6.85 (2.05) | 151 | yes |
| Balanced without shared dictionaries | 7,519,237 | +0.00% | 256,810 | 7,262,731 | 25.08 (2.30) | 5.68 (0.16) | 149 | yes |
| Balanced without block filters | 7,578,694 | +0.79% | 256,784 | 7,322,214 | 24.80 (0.55) | 5.74 (0.48) | 145 | yes |
| Balanced without stream transforms | 7,800,005 | +3.73% | 252,856 | 7,547,453 | 2.97 (0.15) | 5.49 (0.42) | 96 | yes |
| Balanced without solid blocks (1 MiB blocks) | 8,287,346 | +10.22% | 267,424 | 8,022,434 | 26.91 (1.09) | 5.02 (0.07) | 60 | yes |

delta coding: already off in Balanced

#### binaries (4 files, 65,566,720 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced (reference) | 21,122,817 | +0.00% | 12,536 | 21,110,441 | 3.79 (0.63) | 0.25 (0.03) | 228 | yes |
| Balanced without shared dictionaries | 21,122,817 | +0.00% | 12,536 | 21,110,441 | 2.88 (0.27) | 0.23 (0.02) | 224 | yes |
| Balanced without stream transforms | 21,122,817 | +0.00% | 12,536 | 21,110,441 | 3.55 (0.09) | 0.23 (0.03) | 225 | yes |
| Balanced without block filters | 22,193,363 | +5.07% | 12,508 | 22,181,015 | 3.54 (0.05) | 0.20 (0.01) | 165 | yes |
| Balanced without solid blocks (1 MiB blocks) | 22,298,896 | +5.57% | 21,434 | 22,280,406 | 6.55 (0.07) | 0.14 (0.03) | 135 | yes |
| Balanced without deduplication | 22,434,878 | +6.21% | 1,662 | 22,433,376 | 3.60 (0.10) | 0.29 (0.02) | 202 | yes |

delta coding: already off in Balanced

#### logs (4 files, 33,554,674 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced without solid blocks (1 MiB blocks) | 6,931,710 | -2.79% | 6,374 | 6,926,984 | 5.21 (0.30) | 0.07 (0.00) | 99 | yes |
| Balanced (reference) | 7,130,317 | +0.00% | 1,608 | 7,128,869 | 2.03 (0.21) | 0.12 (0.00) | 100 | yes |
| Balanced without deduplication | 7,130,317 | +0.00% | 1,608 | 7,128,869 | 2.00 (0.14) | 0.15 (0.01) | 97 | yes |
| Balanced without shared dictionaries | 7,130,317 | +0.00% | 1,608 | 7,128,869 | 2.14 (0.21) | 0.15 (0.03) | 98 | yes |
| Balanced without block filters | 7,130,317 | +0.00% | 1,608 | 7,128,869 | 1.97 (0.19) | 0.15 (0.00) | 98 | yes |
| Balanced without stream transforms | 7,130,317 | +0.00% | 1,608 | 7,128,869 | 1.88 (0.09) | 0.14 (0.02) | 98 | yes |

delta coding: already off in Balanced

#### mixed (16 files, 17,041,121 bytes; base profile Balanced)

| Candidate | Archive bytes | Change | Overhead bytes | Temporary bytes (peak) | Compress s (sd) | Extract s (sd) | Compress peak MiB | Round trip |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Balanced without deduplication | 7,738,531 | -0.02% | 7,340 | 7,731,447 | 3.54 (0.12) | 0.58 (0.03) | 96 | yes |
| Balanced (reference) | 7,739,725 | +0.00% | 8,662 | 7,731,319 | 3.35 (0.09) | 0.55 (0.01) | 100 | yes |
| Balanced without shared dictionaries | 7,739,725 | +0.00% | 8,662 | 7,731,319 | 3.39 (0.12) | 0.60 (0.05) | 99 | yes |
| Balanced without block filters | 7,926,785 | +2.42% | 8,646 | 7,918,395 | 10.01 (4.48) | 1.53 (0.55) | 85 | yes |
| Balanced without solid blocks (1 MiB blocks) | 8,042,279 | +3.91% | 12,332 | 8,031,307 | 12.33 (1.62) | 0.59 (0.01) | 82 | yes |
| Balanced without stream transforms | 8,301,025 | +7.25% | 3,186 | 8,298,095 | 1.87 (0.49) | 0.16 (0.09) | 56 | yes |

delta coding: already off in Balanced

- **Deduplication** saves 6.21% on `binaries` (where the four larger 0.2.0
  executables share library code). On `sources` the archive is 0.54% smaller
  without it (and 0.02% on `mixed`). This is the case L-022 records: a repeat
  beyond the shortest history among the enabled codecs becomes a chunk
  reference even where the codec that wins the block would have matched it.
- **Solid blocks** save 5.57% on `binaries` (aided by `codecs.zstd.window_log=27`,
  D-0076), 10.22% on `sources`, and 3.91% on `mixed`. On `logs`, 1 MiB blocks
  are 2.79% smaller.
- **Block filters** (x86 BCJ on executable data) save 5.07% on `binaries`,
  2.42% on `mixed`, and 0.79% on `sources`.
- **Stream transforms** save 7.25% on `mixed`, 3.73% on `sources`, and 2.81%
  on `public-text`. They cost time: on `mixed` `3.35 ± 0.09 s` against
  `1.87 ± 0.49 s` to create and `0.55 ± 0.01 s` against `0.16 ± 0.09 s` to
  extract; on `sources` the 3-run mean rose from `2.97 ± 0.15 s` to
  `37.39 ± 25.66 s` (high run-to-run variance, 1.34 SD).
- **Shared dictionaries** made no difference larger than 50 bytes on these
  corpora, and **delta coding** is already off in Balanced.
- **Overhead on sources.** Format 1.1's compact index (D-0063) keeps overhead
  on `sources` (2,319 files) at 256,760 bytes (3.4% of the archive, two copies
  of ~128 KB each, down from 410,358 bytes / 5.5% in format 1.0), storing a
  32-byte BLAKE3 digest once per distinct single-chunk or derived file stream.

# Changelog

All notable changes are recorded here. The project uses semantic versioning;
the archive format is versioned independently (docs/format/).

## [Unreleased]

## [0.9.0] - 2026-12-31

An archive you can work with: updates are quick, files can be deleted so that their content is gone, `list` and `extract` find files by pattern, and the command line says how long a job will still take.

### Changed behaviour
- **Archives with WAVE or AIFF audio that are made at Maximum or Extreme need `0.9.0` or later to extract these files.** They are stored with the new method `wav-takx`; `0.8.0` still extracts the rest of such an archive. *What you must do:* nothing if you extract with `0.9.0`. For archives that `0.8.0` must read whole, create with `--set transforms.wav-takx=false`, or at Balanced, where nothing changes ([D-0110](docs/decision-log.md#d-0110)).
- **`packer list` prints a table with a heading.** Besides type, size, date and name, it now shows each file's share of the packed bytes and its methods, and ends with the totals. *What you must do:* nothing, unless a script reads this output; `--json` is meant for that, and its new fields are `packed_bytes` and `method`.
- **`*` and `?` in a name for `extract` and `list` are now patterns.** *What you must do:* add `--literal` for an entry whose name really holds one of them ([cli.md](docs/cli.md#names-and-patterns)).
- **An update keeps old versions of changed files as long as the new ones refer to them.** They can be read out of the archive with special tools, as deleted files can. *What you must do:* nothing, or give `--purge-deleted` when no byte of them may stay.

### Added
- **`packer delete <archive> <pattern>...` removes entries, and their content is really gone from the archive.** Every block that holds a byte of them is packed anew without it, also when a kept file shares a part of the block, and the archive replaces the old one in one step after it was verified. `--dry-run` lists what would go. `packer update --purge-deleted` does the same for files that are gone from the folder. What no program can erase for certain are the bytes of the old archive file on the disk ([cli.md](docs/cli.md#delete), [D-0106](docs/decision-log.md#d-0106)).
- **`packer extract a.pkra "*.txt"`, `packer list a.pkra "docs/**" --exclude "*.tmp"`:** `list`, `extract` and `delete` take patterns ([D-0107](docs/decision-log.md#d-0107)).
- **WAVE and AIFF audio is 3% smaller at Maximum:** the 11 files of `wav-cc0` (32,482,096 bytes) take 16,228,926 bytes instead of 16,738,068. It takes about twice as long, as shown below.
- **On a terminal, `create`, `update`, `extract`, `verify` and `repair` show how long they will still take.** The display moves every second in every part of a job; in the CI runs it stood still for 1.04 seconds at most. In a job of a minute or more, the time that it shows at half of it was at most 24% off for `sources` and `silesia` at Maximum; at other times it can be further off. What `--progress` writes into a file has not changed ([D-0109](docs/decision-log.md#d-0109)).

### Changed
- **Updates are quick, also when the largest block has to be made anew.** With ten changed files of `sources`, the slowest of ten updates took 0.30 times as long as `create` at Balanced (ten series; `0.8.0`: 1.03) and 0.11 times at Maximum (`0.8.0`: 1.01), and ten updates made the archive at most 0.19% larger than a new one (`0.8.0`: 5.77%). Where a changed file is most of its block, as in `silesia`, an update still takes 0.66 times as long as `create` (`0.8.0`: 1.10). A changed file now refers to what it still holds of its old version, and a block that is packed anew gets the method that won last time. `0.8.0` reads the archives ([D-0105](docs/decision-log.md#d-0105)).
- **The cells of CSV and JSON-lines files get blocks of their own.** At Maximum the 7 files of `tables` take 8,819,685 bytes instead of 9,043,729, in 47 instead of 78 seconds, and are extracted twice as fast; at Balanced they take 0.2% more. The rows of numbers in C headers are no longer taken for tables, and `silesia` takes 43,131,419 bytes at Maximum instead of 43,157,947 ([D-0108](docs/decision-log.md#d-0108)).

### Slower than before, and more memory
- **WAVE and AIFF audio takes twice as long at Maximum and Extreme,** to create and to extract, because TAK-X does more to make it smaller. **Tables need more memory to create at Maximum,** because their cells have blocks of their own now, and more is packed at once. Medians with four threads, `0.8.0` first; the memory is the highest of all runs:

  | Files | Profile | Create, s | Extract, s | Memory to create, MiB | Memory to extract, MiB |
  | :--- | :--- | ---: | ---: | ---: | ---: |
  | `wav-cc0`, 32 MB | Maximum | 1.68 to 3.20 | 0.16 to 0.32 | 88 to 142 | 58 to 59 |
  | `tables`, 69 MB | Balanced | 1.52 to 1.49 | 0.23 to 0.24 | 237 to 283 | 113 to 107 |
  | | Maximum | 78.32 to 46.91 | 1.07 to 0.53 | 419 to 678 | 172 to 194 |

### Performance
- The other data sets keep their size and their speed ([every data set](docs/reports/release-0.9.0-against-0.8.0.md)).

### Known limits
- **At Balanced, some kinds of files take minutes to pack.** Measured with `0.8.0`, whose code for this has not changed, on a GitHub runner with four threads and up to two runs: 475 Office files (62.9 MB) took 309 and 506 seconds, for which 7-Zip at `-mx=9` needs 4; three `.tar.xz` files (34.1 MB) 117 and 123, and they did not get smaller; 466 files of game data, mostly PNG images (62.9 MB), 103; and an ISO image of Linux (64 MB) 46 and 51. Packer unpacks what is packed inside these files and looks for the settings that make the same bytes again, for small DEFLATE streams also with the slow encoder Zopfli. `--set transforms.xz-rebuild=false` leaves this out for xz data: the `.tar.xz` files then took 0.3 seconds and the ISO image 3.4, at the same size; at Maximum it would cost the 5% that such files get smaller there ([L-041](docs/known-limitations.md#l-041)).

## [0.8.0] - 2026-12-30

CSV and JSON-lines files get smaller, GIF images are packed three and a half times as fast at Maximum, and e-mails with attachments are extracted twice as fast.

### Changed behaviour
- **Archives with CSV, TSV, or JSON-lines files of 32 KiB or more need `0.8.0` or later to extract these files, in every profile that transforms files.** Balanced is one of them. The files are stored with the new method `column-split`; `0.7.0` still extracts the rest of such an archive. *What you must do:* nothing if you extract with `0.8.0`. For archives that `0.7.0` must read whole, create with `--set transforms.column-split=false` ([D-0103](docs/decision-log.md#d-0103)).

### Added
- **CSV files, and JSON with a record in each line, are stored by columns.** That makes the 7 files of `tables` (69,377,345 bytes) 6.5% smaller at Balanced (11,848,299 bytes instead of 12,673,956) and 7.4% at Maximum (9,043,729 instead of 9,768,551). They come back byte for byte, with every space and quotation mark.
- **TIFF and DICOM pictures that are not compressed get compressed.** Such a file can hold compressed or plain pixels, and until now it was stored as it is in either case. With this, `base64-text`, where some e-mails have such pictures attached, is 10.5% smaller at Maximum (15,881,249 bytes instead of 17,744,077) and 3.1% at Balanced (18,939,827 instead of 19,537,972).

### Changed
- **GIF images are packed three and a half times as fast at Maximum, and are smaller:** the 115 files of `gif-docs` in 61 instead of 220 seconds, to 16,488,687 bytes instead of 16,746,270; at Balanced in 6.1 instead of 7.2 seconds, to 19,193,873 instead of 19,844,481. `silesia`, where two files hold 795 of them, takes 157 instead of 207 seconds at Maximum. **E-mails with attachments** are extracted twice as fast: `base64-text` in 2.4 instead of 5.1 seconds at Balanced, and in 9.8 instead of 19.6 at Maximum ([D-0102](docs/decision-log.md#d-0102)).

### Slower than before, and more memory
- **Tables take longer, except to extract at Maximum,** because their columns are put together and taken apart again. **`base64-text` takes 30% longer to create at Maximum,** because pictures that were stored are now compressed. **GIF images need more memory,** because several are rebuilt at once. Medians with four threads, `0.7.0` first; the memory is the highest of all runs ([every data set](docs/reports/release-0.8.0-against-0.7.0.md)):

  | Files | Profile | Create, s | Extract, s | Memory to create, MiB | Memory to extract, MiB |
  | :--- | :--- | ---: | ---: | ---: | ---: |
  | `tables`, 69 MB | Balanced | 1.49 to 1.71 | 0.12 to 0.24 | 315 to 236 | 100 to 106 |
  | | Maximum | 54.82 to 74.30 | 1.65 to 1.07 | 497 to 418 | 225 to 169 |
  | `gif-docs`, 24 MB | Balanced | 7.17 to 6.08 | 0.91 to 0.88 | 197 to 330 | 159 to 236 |
  | | Maximum | 219.98 to 61.39 | 3.43 to 3.57 | 944 to 941 | 326 to 418 |
  | `base64-text`, 48 MB | Balanced | 21.66 to 21.34 | 5.07 to 2.44 | 396 to 447 | 361 to 399 |
  | | Maximum | 132.78 to 172.72 | 19.60 to 9.77 | 1,143 to 1,093 | 452 to 516 |

  The other data sets keep their speed, and their memory within a tenth, with three exceptions: `silesia` needs 499 instead of 438 MiB to extract at Maximum, and at Balanced `two-releases` needs 270 instead of 225 MiB to create and `two-releases-large` 265 instead of 235 MiB to extract.

## [0.7.0] - 2026-12-29

### Fixed
- **`packer update` no longer loses a file that was renamed and cannot be read at that moment.** 0.6.0 counted it as new, failed to read it, removed the old name, and replaced the archive: the file was in neither place, with only a warning about the new name. Now every archived file that is gone from the folder, has the size of the unreadable one, and was not found elsewhere stays under its old name. When a folder cannot be listed, every archived file that is gone stays, unless that folder was empty at the last update. The warning names what was kept, `--dry-run` reports it too, and `--on-unreadable abort` refuses. When the old place is taken, or the file can no longer be read after planning, the update stops and leaves the archive as it was. A file that was renamed, changed in size, and is unreadable, all at once, still cannot be recognized ([cli.md](docs/cli.md#update)).

### Changed behaviour
- **Archives with GIF images, or with longer Base64 in texts, need `0.7.0` or later to extract these files, in every profile that transforms files.** Balanced is one of them. The files are stored with the new methods `gif-rebuild` and `base64-split`; `0.6.0` still extracts the rest of such an archive. *What you must do:* nothing if you extract with `0.7.0`. For archives that `0.6.0` or earlier must read whole, create with `--set transforms.gif-rebuild=false --set transforms.base64-split=false` ([D-0100](docs/decision-log.md#d-0100), [D-0101](docs/decision-log.md#d-0101)).
- **`packer update` keeps the archive's profile.** An archive made at Maximum and updated without options got Balanced blocks until now, and turned into a larger Balanced archive when an update made it anew. Archives now name the built-in profile they were made with, and `update` uses it; the desktop program does too, unless you clear the box in its update window. *What you must do:* nothing for new archives. Archives from `0.6.0` or earlier name no profile and are still updated at Balanced, with a note: give `--profile` once, and the archive remembers it. `--set` and `--codec` now change the archive's profile instead of Balanced ([cli.md](docs/cli.md#update)).

### Added
- **GIF images take 18% less space at Balanced and 31% less at Maximum.** Until now they were stored nearly as large as they are. Packer unpacks their pixels and writes the same file again on extraction, byte for byte. The 115 files of `gif-docs` (24,272,407 bytes) take 19,844,481 bytes at Balanced instead of 24,140,421, and 16,746,270 at Maximum instead of 24,140,567. All 115 can be rebuilt; a GIF whose encoder did not always take the longest string is stored as before. GIFs inside other archives are found too: `silesia`, where two of the files hold 795 of them, is 3.3% smaller at Maximum (43,156,466 bytes instead of 44,614,036).
- **Files that stand in a text as Base64 are compressed as what they are:** pictures in web pages and notebooks, attachments of e-mails. The 19 files of `base64-text` (48,095,273 bytes) take 19,537,972 bytes at Balanced instead of 25,687,995 (24% less), and 17,744,077 at Maximum instead of 25,092,587 (29% less). It needs at least 2,048 characters in one piece, and finds only what begins in the first 1 MiB of a text.

### Slower than before, and more memory
- **Files of these two kinds take longer to pack and to extract, some of them many times as long, and need more memory:** `0.6.0` only copied GIF images and packed Base64 as text. Medians of five runs with four threads, `0.6.0` first; the memory is the highest of all runs ([every data set](docs/reports/release-0.7.0-against-0.6.0.md)):

  | Files | Profile | Create, s | Extract, s | Memory to create, MiB | Memory to extract, MiB |
  | :--- | :--- | ---: | ---: | ---: | ---: |
  | `gif-docs`, 24 MB | Balanced | 0.14 to 8.56 | 0.06 to 1.05 | 86 to 199 | 56 to 157 |
  | | Maximum | 0.14 to 282.80 | 0.06 to 4.07 | 86 to 938 | 56 to 323 |
  | `base64-text`, 48 MB | Balanced | 1.08 to 27.48 | 0.15 to 6.71 | 233 to 396 | 70 to 358 |
  | | Maximum | 122.12 to 160.55 | 0.44 to 22.30 | 625 to 1,115 | 143 to 438 |
  | `silesia`, 212 MB, with 795 GIF images in two files | Balanced | 6.56 to 7.46 | 0.78 to 0.89 | 535 to 487 | 319 to 327 |
  | | Maximum | 151.76 to 252.18 | 3.27 to 3.90 | 1,098 to 1,193 | 409 to 436 |

  The other eight data sets keep their speed and memory. The two options under "Changed behaviour" give the old times and sizes.

## [0.6.0] - 2026-12-28

> **Corrected on 29 December 2026:** the text below says that 0.4.0 verifies and extracts each result of the 20 chains; it did so for the last state of 3 of them. In each of the two growth tests one of the ten updates made the archive anew; just before it, `sources` was 2.2% larger than a new archive. And `packer update` can lose a file that was renamed and cannot be read at that moment; this is repaired in 0.7.0.

### Changed behaviour
- **In the desktop program, File > Add files to archive... (and Add folder to archive...) are renamed to File > Add files to the list... (and Add folder to the list...)** so they are not confused with **File > Update archive...**, which updates an existing archive on disk.

### Added
- **Incremental archive updates (`packer update <archive> <input>...`, `D-0097`):** writes a new archive from an existing one by copying intact blocks without decoding them (verifying every old block checksum before writing under a new archive UUID) and encoding only added, changed, or overly dead blocks.
  - **Keeping archives compact across repeated updates:** re-encodes any kept block over 25% dead, drops the deadest kept blocks whenever whole-archive raw or estimated packed dead bytes exceed 3%, joins small solid blocks left by earlier updates within the same routing lane, and rebuilds from scratch if more than half of content bytes must be encoded.
  - **Measured speed and growth:** updating `silesia` at Maximum with a changed `xml` took `5.39 s` vs `145.11 s` for `create` (`0.0371x`, limit `0.10x`, 9 blocks copied / 1 encoded, run `52237411583`); updating `sources` at Maximum with a changed C source file took `0.69 s` vs `63.36 s` (`0.0109x`, run `52250724903`). After 10 sequential updates at Balanced, `sources` (10 changed files per update) was `+0.26%` vs a fresh `create` (`7,490,677 B` vs `7,471,321 B`) and `mixed` (1 changed file per update) was `+1.09%` (`10,001,595 B` vs `9,893,315 B`, limit `+5.0%`, run `52250724903`). CI also verifies 20 chains of 10 updates x 10 random changes (including encrypted archives and archives with a recovery record) with released `0.4.0` verifying and extracting each result, plus 50 random `SIGKILL`s before the final rename leaving the old archive byte-for-byte intact.
  - **Options and safety:** supports `--check-content` (BLAKE3 instead of size + mtime), `--keep-deleted`, `--dry-run`, inherited or overridden `--recovery`, and re-sealing encrypted archives under a fresh UUID, salt, and data key while preserving Argon2id cost parameters. Always verifies the new archive in full before replacing the old file; refuses `--deterministic` archives (use `create`) and damaged archives (use `repair`); keeps unreadable files from the old archive with a warning and exit code `1`.
  - **Limits to know:** bytes of deleted or replaced files can remain inside kept blocks within the dead-byte cap (create a fresh archive with `packer create` when deleted content must be removed for certain), and a changed large file is stored whole again.
  - **In the desktop program:** **File > Update archive...** lets you pick an archive and folders/files, previews what will be added, changed, moved, or deleted, asks for confirmation, and updates the archive (verified in the release smoke test on Windows and Linux; the packaged CLI update flow is verified on Windows, Linux, and macOS).
- **Archive format 1.1 / 1.2 is unchanged.** Released `0.4.0` verifies and extracts archives written or updated by `0.6.0`.

### Performance
- **All nine corpora keep their archive size, speed, and peak memory against `0.5.0`** at Balanced and Maximum ([every row](docs/reports/release-0.6.0-against-0.5.0.md)): built under `0.5.0`'s version number (`1e98cf5`), all 18 archives are byte-for-byte identical to `0.5.0`, all 36 peak memory readings are at most `1.11x` (limit `1.25x`), and 16 of 18 rows measured `0.98x-1.05x` speed across runs `52258127665`, `52258131153`, and `52258134705`. Re-measuring the two borderline 5-round rows confirmed noise: `enwik8` Balanced extracted in `0.211 s` vs `0.212 s` (`1.00x`, 25 rounds, run `52270336560`), and `binaries` Maximum created in `49.12 s` vs `48.92 s` (`1.00x`, 9 rounds, run `52270340082`; extraction `0.96x` on EPYC 9V45 vs `1.00x` in `52258134705` on Xeon 6975P-C).

## [0.5.0] - 2026-12-27

### Changed behaviour
- **`packer verify` exits with `1` when an archive is whole but its recovery record is damaged.** Its JSON report has the new key `recovery_warning`, the report of `create` has `recovery_bytes`, and that of `inspect` has `recovery_record` when there is one. `packer capabilities` names `1.2` as the archive format.

### Added
- **An archive can carry a recovery record, and `packer repair` restores a damaged archive from it.** `packer create photos.pkra D:\Photos --recovery 3%` adds parity. Later, `packer repair photos.pkra` writes the archive as it was created, byte for byte, to `photos.repaired.pkra`, as long as no more than 3% of its sectors (4096 bytes each) are damaged. The damage may lie anywhere, also in the record itself, but a third of the record's sectors with checksums must be left. The damaged file is only read, and an encrypted archive needs no password.
  - **What it costs:** the percentage you choose (1 to 50) and about 0.6% more for checksums, at least 16 KiB. An archive of 1 GiB with 3% became 3.62% larger, its creation took 8.29 instead of 7.83 s, and repairing it took 6.7 s (Linux runner, medians, run `52046291437`).
  - **What it does not repair:** damage to more sectors than that, or to more than two thirds of the sectors with checksums (they lie in two groups before and behind the parity, so no single run of damage within the limit reaches that many): `repair` then says so, writes nothing, and exits with `4`. Bytes that were inserted or cut out in the middle: `packer salvage` rescues files from such an archive. Above about 2 GiB (at 3%) an archive is divided into parts, and each part has its own 3%.
  - **In the desktop program:** "Recovery record" in the Create panel, and File > Repair archive...
- **Archive format 1.2 is 1.1 with this record.** An archive without one is still format 1.1, and only the version number that every archive stores differs from what `0.4.0` writes: built under the version number of `0.4.0`, this code writes the nine test corpora byte for byte as `0.4.0` does, at Balanced and Maximum (run `52062170116`). `0.2.5` and `0.4.0` verify and extract archives with a record; they ignore it. CI checks this with the released programs ([format-v1.md](docs/format/format-v1.md), Section 14).

### Changed
- **Extracting PDF and old Office files is faster and needs less memory than with `0.4.0`** (`D-0095`). On `docs-office` extraction takes 0.43 instead of 0.55 s at Balanced and 0.49 instead of 0.64 s at Maximum, with at most 55 and 77 MiB instead of 81 and 106 (Linux runner, 4 threads, 5 rounds, run `52053663638`). That is still slower than `0.3.0`, which does not repack these files. The aim was twice the speed of `0.4.0`; it is 1.28 and 1.30 times, and was 1.38 and 1.40 times on the processor of an earlier run (`52007824584`). The pictures inside a document are rebuilt at the same time, the largest documents use all threads, and on Linux `packer extract` gives memory back as soon as it is free. The extracted files are the same, byte for byte.
- **The other eight corpora keep their speed and memory** at Balanced and Maximum: created and extracted at 0.98 times the speed of `0.4.0` or faster, with at most 5% more memory ([every row](docs/reports/release-0.5.0-against-0.4.0.md)). Two looked slower in 5 rounds, extracting `mixed` at Balanced (0.95 times) and `sources` at Maximum (0.91 times), and were measured again with 25 rounds: 0.187 and 0.185 s, and 0.392 and 0.395 s.

### Fixed
- **Reading an archive of very many tiny blocks no longer takes time that grows with the square of their number.** For each part of a file the reader searched the rest of the file for another use of the same block, and for each block that left a full cache it could walk all the others. A crafted archive could keep a processor busy that way. Every release up to `0.4.0` has both searches. What is extracted, and which blocks are decoded again, has not changed.
- **Cancel, and the time limit per file, now also stop a search with Zopfli.** To store a ZIP, PNG or gzip file smaller, Packer looks for the settings that its writer used, and for streams of at most 64 KiB it also tries the slow Zopfli encoder. Until now such a try ran to its end. The fuzz run before this release found a file on which that takes 12 seconds in the instrumented Windows build; `0.4.0` has the fault too. An archive can differ only where such a try would have run past the time limit.

## [0.4.0] - 2026-12-26

**What got worse since `0.3.0`** (Linux runners, 4 threads, 5 rounds; every row is in [docs/reports/release-0.4.0-against-0.3.0.md](docs/reports/release-0.4.0-against-0.3.0.md)):
- **PDF and old Office files (`.doc`, `.xls`, `.ppt`) take longer to archive and much longer to extract, and need more memory,** because the pictures and sound inside them are now repacked. On `docs-office` (14 scanned PDFs and old Office files, 18 MB; median times, highest memory, run `51873430629`):

  | | Balanced, `0.3.0` | Balanced, `0.4.0` | Maximum, `0.3.0` | Maximum, `0.4.0` |
  |---|---:|---:|---:|---:|
  | Creation | 1.55 s | 2.54 s (0.61x the speed) | 54.6 s | 62.9 s (0.87x the speed) |
  | Extraction | 0.04 s | 0.44 s (0.08x the speed) | 0.15 s | 0.52 s (0.30x the speed) |
  | Memory for creation | 282 MiB | 250 MiB (0.89 times) | 371 MiB | 519 MiB (1.40 times) |
  | Memory for extraction | 42 MiB | 79 MiB (1.86 times) | 61 MiB | 104 MiB (1.71 times) |
  | Archive | 14.7 MB | 12.5 MB (15.4% smaller) | 13.7 MB | 11.4 MB (17.0% smaller) |

  - **It pays for documents that are kept or sent over a slow line and seldom extracted.** The archive is 2.3 MB smaller, and every extraction takes about 0.4 s longer. If you extract such documents often, or download them at more than about 45 Mbit/s (51 Mbit/s at Maximum), the smaller archive costs more time than it saves.
  - **To keep the old size and speed, switch the repacking off for these files:** `--set 'format_rules=[{"pattern":"type:pdf","action":"no_transforms"},{"pattern":"type:ole","action":"no_transforms"}]'` (written for Bash and PowerShell 7). Windows PowerShell 5.1 drops the inner quotes, and Packer refuses the command; use a [profile](docs/profiles.md) there: run `packer profiles export Balanced documents.json`, put the two rules between the brackets of `"format_rules": []` in that file, and create with `--profile documents.json`. What this gives is under "Measured".
- **The other eight corpora keep their speed and memory** at Balanced and Maximum: they are created and extracted at 0.98 times the speed of `0.3.0` or faster, with at most 1% more memory.

**What you get:**
- **Smaller archives of PDF and old Office files,** at the price above. Newer Office files and ZIP archives already had their pictures repacked.
- **A package for macOS on Apple Silicon:** `packer-<version>-macos-arm64.tar.gz` holds the command-line program for macOS 14 and later. It is not notarized; the [README](README.md#macos-apple-silicon) says how to start it. Every release checks that the Windows and Linux packages extract the archives it writes, with equal BLAKE3 digests. There is no desktop program for macOS.
- **`packer salvage` rescues what is left of a damaged archive.** Every file whose data is intact is extracted under its name, with its times and attributes, and every lost file is named with its missing blocks. Damaged copies of the index are combined, and blocks are found again after bytes were inserted or cut out. When no file list can be read, the intact blocks are written as they are. The source archive is never changed. Exit code `1` means that something was lost.
- **Extracting many small files needs a little less memory:** at most 64 decoded files or 4 MiB wait to be written, instead of 512 files or 32 MiB. On `sources` at Balanced the highest of five peaks is 90 MiB instead of the 104 MiB of `0.3.0`; `0.2.5` needed 68 MiB. A slow disk, where more files wait, was not measured.

**Archive format 1.1 is unchanged.** `0.2.5` lists, verifies, and extracts archives written by `0.4.0`; CI checks this with the released `0.2.5` program on every full run.

### Changed behaviour
- **Archives with PDF or old Office files are no longer byte-identical to those of `0.3.0`** (`D-0094`), because the pictures and sound inside them are repacked. Nothing needs to be done: both versions read both kinds.
- **Documents that inflate to many times their size are extracted last,** whatever their place in the archive, and Balanced and Maximum leave streams inside them alone that inflate too much (100 and 48 times).

### Measured
- **Without the repacking, PDF and old Office files keep the size and extraction speed of `0.3.0`:** with the two format rules under "What got worse", the archives of `docs-office` are at most 0.04% larger, extract as fast, and are created faster: in 0.14 s instead of 1.83 s at Balanced, and in 49 s instead of 65 s at Maximum. On the machine of that run, slower than the one above, creation with the default settings ran at 0.60x the speed of `0.3.0` at Balanced and 0.83x at Maximum (run `51846833012`, [report](docs/reports/item3-docs-office-options-51846833012-linux.txt)).
- **Ordering the files of parallel trees also pays at Maximum.** `0.3.0` introduced it without a measurement above two solid blocks. On two releases of Go (244 MiB) the archive is 23,917,850 bytes with it and 27,872,453 without, 14.2% smaller; creation takes 251 s instead of 284 s and extraction 3.2 s instead of 5.2 s ([report](docs/reports/item2-file-order-maximum-51812391903-linux.txt), run `51812391903`). It stays on.
- **Extreme creates archives at 0.98 times the speed of `0.3.0` or faster,** measured for the first time: 0.98x on `mixed` and 0.99x on `sources`, with identical archives ([report](docs/reports/item2-extreme-51815796052-51815799007-linux.txt)), and 1.16x on `docs-office`, whose archive is 16.9% smaller and extracts at 1.48x the speed, with 385 MiB of memory instead of 313 MiB ([report](docs/reports/item3-docs-office-extreme-51843048321-linux.txt)). Extracting `mixed` took 70.5 s instead of 65.5 s in the median; both versions switch between about 63 s and 70 s, so five rounds do not settle whether it became slower.

### Fixed
- **`extract --overwrite` and `--existing resume` can no longer replace the archive they read.** On Linux and macOS, an archive extracted into its own folder was overwritten when it contained a file with its own name. That file is now reported as not extracted, and the archive stays as it was.

## [0.3.0] - 2026-12-25

**What got worse since `0.2.5`** (Linux runners, 5 rounds; every row is in [docs/reports/release-0.3.0-against-0.2.5.md](docs/reports/release-0.3.0-against-0.2.5.md)):
- **Creating `silesia` at Maximum is slower:** 0.78 times the speed (0.80 in an earlier run). In return the archive is 0.70% smaller and extracts 2.33 times as fast. `enwik8` at Maximum is created at 0.97 times the speed; the other seven corpora are at least as fast as before.
- **Extracting many small files needs more memory:** on `sources` (2,317 files) the peak rises from 68 to 100 MiB at Balanced and from 117 to 145 MiB at Maximum, because four threads write files at once.
- **Creating archives in a container with little memory takes longer** (see "Changed behaviour"). `0.2.5` was killed there or wrote much larger archives.
- **Test coverage fell slightly:** lines 87.82% -> 87.67%, functions 94.79% -> 94.71%, regions 86.35% -> 86.12%, branches 74.90% -> 74.78%.

**What you get:**
- **Fast creation at Balanced**, the default profile: office documents 8.7 times as fast as `0.2.5`, source code 5.5 times, programs 1.7 times, a mixed folder 1.6 times, and `silesia` 1.4 times, with the same archive sizes.
- **Much faster extraction** of many small files and of archives that Maximum used to store in large, slowly decoded blocks: source code 1.8 times as fast at Balanced and 1.7 times at Maximum, `silesia` 2.3 times at Maximum.
- **Two versions of one project in one archive** are stored next to each other: 6.55% smaller at Balanced on two parallel release trees.
- **Archives stay small under a memory limit.** In a container or under `resources.max_memory_mib`, Packer now fits its methods to the limit. `0.2.5` wrote archives up to twice the size there, or was killed.
- **Create and extract from the menu** of the desktop program: `File -> Create archive` (`F6`) and `File -> Extract all` (`F7`).

**Archive format 1.1 is unchanged.** `0.2.5` lists, verifies, and extracts archives written by `0.3.0`; CI checks this with the released `0.2.5` program on every full run.

### Changed behaviour
- **Archives are no longer byte-identical to those of `0.2.5` at Maximum and Extreme**, and in any profile when parallel trees are ordered together (at Balanced from 64 MiB), because of the block splitting and file ordering under "Changed". Nothing needs to be done: both versions read both kinds.
- **Packer fits itself to a memory limit (`D-0092`).** When `resources.max_memory_mib`, a process limit (`JobObject`, `RLIMIT_AS`), or a container's limit is active, Packer first lowers the solid block size and each method's window, dictionary, or model memory, instead of trying the full settings and failing. Archives stay close to their unlimited size: median `1.000x` on Linux and `0.994x` on Windows over 50 runs at 200 MiB, where `0.2.5` wrote `1.740x` and `2.134x` (run `50999650400`). At 80 and 40 MiB, creation may now succeed with warnings and exit code `1` where `0.2.5` ended with `5`.
- **A Linux container's memory limit is now the default limit (`D-0092`).** Packer reads cgroup v2 `memory.max` or v1 `memory.limit_in_bytes` when `resources.max_memory_mib` is not set, and names it in warnings with `(cgroup)`. In a 256 MiB container creation now succeeds, where `0.2.5` was killed (`rc=137`). **It costs time:** creating `silesia` at Maximum takes 2.0 times as long in 1 GiB as without a limit, and 2.6 times as long in 512 MiB (run `50999650400`). To avoid that, give the container more memory.
- **Repeated warnings are merged (`D-0092`).** When many blocks skip the same method under a tight limit, stderr and `--explain` (above 20 entries) print one line per method (`({count} times, first on block N)`). `--json` still lists every skip in `skipped_candidates`.
- **A codec that fails for a reason other than memory is reported.** Packer names the codec and the error in a warning, uses another method for the block, and exits with `1`. `0.2.5` already did this; it was not documented.

### Added
- **Create and extract in the desktop program's menu:** `File -> Create archive` (`F6`) and `File -> Extract all` (`F7`). Both open their panel first, and the questions "Replace archive?" and "Overwrite files?" now appear even when the panel is collapsed or in an inactive tab.
- **The release check drives the packaged desktop program:** `scripts/smoke-package.py` creates and extracts an archive in it on Windows and Linux and compares every file.
- **A check that the last release can read new archives** (`scripts/check-prev-release-compat.py`, CI job `linux-prev-release-compat`): the released `0.2.5` program lists, verifies, and extracts archives written by the current build at Balanced and Maximum, among them one with a split block and one with reordered files. The check fails if the archive does not contain what it is meant to test.
- **Checks of the memory limit** in CI: at 200 MiB an archive may be at most 1.1 times its unlimited size, and creation and verification must succeed in a 256 MiB container.

### Changed
- **Faster creation.** Packer no longer tries to rebuild `deflate` and `xz` streams where that cannot help, does not train dictionaries on programs and object files, and runs large blocks at the same time at Maximum. This change alone leaves archives byte-identical.
- **Faster extraction of many small files (`D-0093`).** Up to four threads write files of at most 1 MiB when a job extracts at least 20 of them. On `sources` (2,317 files) this is 2.04 times as fast as `0.2.5` on Windows and 1.63 times on Linux (`2143724`, runs `51320362919` and `51320378837`).
- **Faster extraction at Maximum (`D-0093`).** A block of more than 12 MiB won by a slow decoder (`bsc`, `ppmd`, `zpaq` from level 3, `kanzi` from level 7) is stored in slices of at most 12 MiB if that costs at most 0.35% more. The attempt is skipped when one format fills at least 95% of the block, and ends as soon as the slices cost too much.
- **Files of parallel trees are ordered together (`D-0093`).** When an archive holds, for example, two releases of one project, files with the same path below each tree are placed in the same solid block. This applies when the lane is larger than two solid blocks: above 64 MiB at Balanced and above 128 MiB at Maximum. On `two-releases` (113 MiB) Balanced goes from 14,901,016 to 13,924,644 bytes; Maximum does not change, because the corpus is below its limit (`d88ff0e`, run `51251288486`). The gain at Maximum has not been measured.
- **CI costs less than half as much** for the same tests: compiled libraries and object files are cached, a draft runs only the quick checks, and a tree that has passed is not tested twice. Superseded caches are deleted after each run.

### Fixed
- **A crafted archive could keep Packer busy without end.** Packer limits how much work a small archive can ask for (`--chunk-ref-limit`), but it did not count empty streams, so an archive of a few kilobytes that nests streams over an empty one passed the limit. Such archives are now refused when they are opened, with exit code `5`. This affects `0.2.5` and earlier; it cannot expose or change files.
- The release workflow compares the changelog's date with the UTC day of the tag, not with the day the job happens to run.

## [0.2.5] - 2026-12-21

**What you get:**
- Out-of-memory handling restored to `D-0047`: optional steps and user-chosen codecs warn and exit `1` instead of failing silently or aborting the process (Zopfli now recovers cleanly); `--json` and `--explain` list skipped candidates.
- Required allocations (dictionary training, buffers, extraction, verification) exit cleanly with code `5` (`resource_error`), verified with 200× loops on the shipped test across four configurations.
- Release workflow now extracts each packaged archive and runs the shipped `packer` CLI and `packer-gui` (under `Xvfb` on Linux, native desktop on Windows) before publishing.
- Pinned, reproducible 9-corpus CI benchmarks and corrected public records (including a dated correction on `v0.2.4`).

**Archive format 1.1 is unchanged** (all 166 reference archives are unchanged and bit-exact).

### Changed behaviour
- **Out-of-memory warnings and Zopfli recovery (relative to `0.2.4`; restores `D-0047`):**
  - Optional candidates, estimates (compressibility/filter probes, dictionary/delta estimates, transform-guard estimates), and optional stream transforms that run out of memory now emit a one-line warning naming what was skipped and the active memory cap, list each entry in `--json` (`skipped_candidates`) and `--explain` (`skipped candidates:`), and exit `1` (in `0.2.4`, failed samples could fall back silently with exit `0`).
  - A codec chosen explicitly by the user (`--codec`, the GUI's single-codec selector, or a `codec:` format rule) that runs out of memory now stores that block uncompressed, emits a one-line warning naming the codec and the active memory cap, lists it in `--json` and `--explain`, and exits `1` (in `0.2.4`, a failed sample could fall back without a warning, and Zopfli 1.0.3 terminated the process with `exit(1)`).
  - Scripts checking for exit code `0` on tight-memory creation where a sample or optional step ran out of memory should now expect exit `1` (with the archive written and verified) or exit `5` (required allocation exhausted). Archives written under a tight memory cap can be roughly twice their uncapped size.

### Added
- **Packaged release smoke test (`scripts/smoke-package.py`, `.github/workflows/release.yml`, `.github/workflows/ci.yml`):** extracts each packaged release archive (`.zip` / `.tar.gz`) on its platform, verifies its `.sha256` sidecar and contents, runs `version`/`create`/`verify`/`extract` and byte-for-byte comparison with the packaged `packer` CLI (<= 60 s), and launches the packaged `packer-gui` without `--config-dir` (under `Xvfb` on Linux, native Win32 desktop on Windows, <= 60 s) checking the live OS window, portable diagnostic log (`config/logs/packer-gui.log`), clean exit `0` on close, and saved `config/gui-layout.ini`. Includes `--self-test` run in `ci.yml` (`format`) and `release.yml` (`verify-version`), plus dry-run `test_omit_gui` fault injection and a UTC publication-date check on `CHANGELOG.md`.
- **Reproducible CI benchmarks (`scripts/bench-corpora.json`, `scripts/bench-corpus.py`, `scripts/bench-baselines.py`, `.github/workflows/bench.yml`, `docs/reports/bench-ci.json`):** pinned all 9 benchmark corpora (5 scripted + 4 external) by SHA-256 (with `binaries` and `mixed` using immutable `v0.2.4` release executables and normalized ZIP/tar/gzip OS headers), added `is_7z_file()` magic detection and recursive manifest hash validation, committed byte-identical two-run `bench.yml` results on `main` commit `44f8f54` (`11,455,652 / 18,636,087` B = `61.47%` `deflate-rebuild` share), generated `README.md`'s CI benchmark tables from `docs/reports/bench-ci.json`, and enforced an unconditional drift check in CI (`format`).

### Changed
- **Gated `clang-tidy` `NOLINT` suppression count (`scripts/nolint-budget.txt`, `scripts/count-nolint.py`, `.github/workflows/ci.yml`):** added `--max` / `--max-file` budget enforcement (with passing and failing self-tests) and gated `format`, `clang-tidy`, and `clang-tidy-windows` against committed ceiling `46` so any rise (including bare `// NOLINT`) fails CI.
- **Evaluated diff-based DEFLATE reconstruction (`D-0091`):** measured `7,180,435` missed compressed DEFLATE input bytes (`38.53%`, upper bound on missed input — not net archive savings; `6,423,724` B = `89.46%` is in `docs-office`); declined to add Rust/`preflate-rs` (`D-0006` and `D-0030` stand) in favor of pure-C++ OLE/embedded-media splitting and expanded DEFLATE reach.

### Fixed
- **Restored `D-0047` out-of-memory policy, Zopfli recovery, and exact exit code `5` on required allocations:** added configure-time patch `cmake/deps/patches/zopfli-1.0.3-oom-recovery.patch` (listed in `THIRD_PARTY_NOTICES.txt`) and a thread-local tracked allocator with `setjmp`/`longjmp` unwinding (`src/codecs/zopfli_oom.{h,c}`, `src/codecs/zopfli_oom_wrap.h`) so Zopfli allocation failures free live allocations (and return glibc arenas with `malloc_trim(0)`) and return `ErrorCode::out_of_memory` instead of calling `exit(1)`; mapped `ZDICT_getDictHeaderSize` `ZSTD_error_memory_allocation` (`dictionary.cpp`), `LZMA_MEM_ERROR` / `LZMA_MEMLIMIT_ERROR` (`lzma2.cpp`, `lzma.cpp`), and `BZ_MEM_ERROR` (`bzip2.cpp`) to `ErrorCode::out_of_memory`; kept `train_dictionary()` (on by default), buffers, extraction, and verification returning exact exit `5` with no archive or temporary files; restored warn-and-exit-`1` for skipped optional candidates/estimates/transforms (`optimizer.cpp`, `dictionary.{hpp,cpp}`, `decompose.cpp`) and uncompressed fallback with warning for user-chosen codecs (fixing `0.2.4`'s silent failed-sample fallback and Zopfli `exit(1)`); added `skipped_candidates` to `create --json` and `skipped candidates:` to `--explain`, plus active memory-cap formatting (`sysinfo::format_memory_cap`); added injected-failure unit tests across all three paths (`tests/unit/test_oom_policy.cpp`); updated `tests/cli/memory_cap.cmake`, `tests/cli/memory_cap_nested.cmake`, and `tests/cli/memory_cap_oom_exact.cmake` (Zopfli fallback warns and exits `1`, dictionary training exits `5`); set `MALLOC_ARENA_MAX=1` in POSIX `packer_testtool memcap` so glibc per-thread virtual arenas do not trigger spurious `RLIMIT_AS` OOMs; and proved `200/200` fixed, `0/20` on all four reverts (`REVERT_A_DICT_20`, `REVERT_B_ZOPFLI_20`, `REVERT_C_OPT_D0047_20`, `REVERT_D_DICT_AND_ZOPFLI_20`), and `10/10` restored on the shipped `memory_cap_oom_exact.cmake` test (default caps, standard LTO) across all four configurations (`linux-static-core`, `linux-clang`, `linux-musl-static`, and `win-release`) in never-merged PR #35 run `50734694386` (archived at `docs/reports/item2-exit5-shipped-50734694386.txt`; earlier run `50613789920` tested only the pre-Item-1/Item-2 version of `memory_cap_oom_exact.cmake` on 2 configs). Prior PR #32 baseline and measurement runs (including the failed baseline run) are archived and logged in `docs/VERIFICATION.md`.

## [0.2.4] - 2026-12-19

**What you get:**
- Ctrl+C takes effect at once on Linux and macOS.
- Creating an archive under a tight memory cap no longer crashes.
- Running out of memory gives a clean exit code `5` (`resource_error`).
- `analyze` no longer over-estimates the archive size.

**Archive format 1.1 is unchanged** (all 166 reference archives are unchanged and bit-exact).

**Evidence scope:** Memory-cap tests are enforced on **Linux and Windows only** (on macOS, `setrlimit` rejects `RLIMIT_AS`, `RLIMIT_DATA`, and `RLIMIT_RSS` with `EINVAL`, so both memory-cap tests report `Skipped` on macOS rather than passing uncapped). Each PR #6 runtime fix and the `analyze` decomposition fix is guarded by a deterministic test verified to fail when reverted and pass `200/200` on Linux, macOS, and Windows (the Ctrl+C self-pipe test runs on Linux and macOS only); see `docs/VERIFICATION.md` for all individual runs and archived logs.

### Changed
- **Release workflow gate hardening (`.github/workflows/release.yml`, `scripts/check-release-gate.py`):** `verify-version` requires a dated `## [X.Y.Z] - YYYY-MM-DD` changelog section, an all-green `push` `ci.yml` run on the exact commit, an all-green `fuzz.yml` run on that commit, wall-clock timings, and a parseable `TOTAL` row from `win-coverage-report`; `scripts/check-release-gate.py` (with `--self-test` in the `format` job) rejects empty notes, control characters, mojibake, missing figures, placeholder tokens, and any cited run (URL or bare 10–11 digit ID) that did not succeed; `publish` re-checks the rendered notes before creating a release; and `dry_run` verifies the gate without building or publishing.
- **Gating `clang-tidy` on Linux and Windows across all of `src/` with suppression counting (`.clang-tidy`, `.github/workflows/ci.yml`, `scripts/count-nolint.py`):** enabled `WarningsAsErrors: '*'` in `.clang-tidy`, expanded Linux `clang-tidy-19` to all 84 `.cpp` files under `src/` including `src/gui`, and added a gating `clang-tidy-windows` job (`windows-2025`, LLVM `22.1.3`) covering `#ifdef _WIN32` paths across all 84 `.cpp` files (proven by a planted `std::strtok()` inside `#ifdef _WIN32` failing `clang-tidy-windows` `83/84` on `concurrency-mt-unsafe` while Linux remained `84/84` clean, then reverted; see `docs/VERIFICATION.md`). Removed all five PR #8 silencer statements, deleted the dead `if (cmd == "bench")` block in `src/cli/cli.cpp` (`fuzz_parse_args`, previously lines 1972–1981), changed `Model::~Model()` (`src/gui/model.cpp`) to report shutdown errors to `DiagnosticLog` with a `noexcept` `stderr` fallback, removed the project-wide `bugprone-exception-escape.IgnoredExceptions` entry (`std::bad_array_new_length`) from `.clang-tidy`, and re-enabled `clang-analyzer-optin.core.EnumCastOutOfRange` on Windows by replacing the four `std::filesystem::file_size` / `directory_entry::file_size` calls (`src/gui/diagnostic_log.cpp`, `src/engine/bench.cpp`, `src/gui/main.cpp`) with `std::ifstream` / `std::ofstream(..., std::ios::binary | std::ios::ate)` (Clang Static Analyzer attaches that diagnostic inside MSVC's system header `xfilesystem_abi.h:135` where `NOLINT` and `ExcludeHeaderFilterRegex` cannot suppress it). Re-enabled `bugprone-macro-parentheses` and `concurrency-mt-unsafe` project-wide, with zero CLI overrides. `.clang-tidy` retains three documented pre-existing project-wide disables: `-bugprone-easily-swappable-parameters` (codec/offset/size C++ APIs take adjacent same-typed integer parameters), `-bugprone-narrowing-conversions` (Linux `-Wconversion -Werror` already enforces narrowing), and `-performance-enum-size` (wire/ABI enums already specify explicit underlying types). Added `scripts/count-nolint.py` (with `--self-test`, run in `format`, `clang-tidy`, and `clang-tidy-windows`) so bare `// NOLINT`, `NOLINTNEXTLINE`, and `NOLINTBEGIN` directives are counted alongside parameterized ones (proven by a planted bare `// NOLINT` raising the count from `46` to `47`, then reverted). CI-derived counts: of the `143` unique non-GUI Linux baseline warnings on `main` commit `3e4edb8` (see `docs/VERIFICATION.md`), `135` were fixed (including `2` of the `4` `src/core/error.hpp` macro tokens parenthesized) and `8` were originally suppressed (`1` of those, `src/cli/cli.cpp`, was later removed with the dead block, leaving `7` baseline diagnostics suppressed); CI jobs report `46` `NOLINT` directives (`47` suppressed diagnostics counting both `tmp` and `lhs` in `src/core/error.hpp`'s `NOLINTBEGIN`/`NOLINTEND` block) across `src/` with one-line reasons (`38` `bugprone-exception-escape` for MSVC STL `_Throw_bad_array_new_length`, `4` `bugprone-empty-catch`, `2` `concurrency-mt-unsafe`, `1` `bugprone-macro-parentheses` block, `1` `clang-analyzer-cplusplus.Move`), and `0` silencing statements.

### Fixed
- **POSIX interrupt response (`src/cli/cli.cpp`):** replaced the 50 ms polling loop in POSIX `InterruptGuard` with a self-pipe and `poll()` so Ctrl+C / `SIGINT` / `SIGTERM` cancels active jobs immediately on Linux and macOS (addressing the `full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles` race seen on Apple Silicon during `v0.2.3` release CI).
- **Early cancellation check before extraction commit (`src/engine/extract.cpp`):** check `stop_.stop_requested()` right after BLAKE3 digest verification in `Job::do_file()` and discard the temporary output file before committing if cancellation arrived during the write.
- **Earlier changing-file detection (`src/engine/create.cpp`, `tests/unit/test_engine.cpp`):** moved the mid-read `stamp_unchanged()` check in `read_stream_into()` ahead of `begin()` and `b.append()`, and guarded `begin({})` and `b.end_stream()` when a file changes mid-read, so stale chunks are not buffered into `Builder` on a failed attempt. Also synchronized one concurrent writer flush per chunk-0 read in `Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently` so OS-scheduler / sanitizer preemption cannot starve the writer across read retries (no standalone CI revert loop was run for this test-synchronization fix).
- **Tight-memory dictionary OOM crash and propagation (`D-15`):** added configure-time patch [`cmake/deps/patches/zstd-1.6.0-fastcover-oom-null-check.patch`](cmake/deps/patches/zstd-1.6.0-fastcover-oom-null-check.patch) checking `calloc()` for `NULL` in upstream Zstandard 1.6.0's `ZDICT_trainFromBuffer_fastCover()` (`fastcover.c:604`), listed it in `THIRD_PARTY_NOTICES.txt`, mapped `ZSTD_error_memory_allocation` to `ErrorCode::out_of_memory` across `dictionary.cpp` and `zstd.cpp`, transitioned `L.dict_state` to `done` before returning from `Builder::dictionary_step()` / `Builder::finish()`, and made job-wide errors (`out_of_memory`, `limit_exceeded`, `internal`) fatal in `ingest_scan_entries()`.
- **Windows first-thread UCRT race & headless CLI dialogs (`src/core/async.hpp`, `src/archive/reader.cpp`, `src/transforms/batch_pool.hpp`, `src/cli/main.cpp`):** added `packer::start_thread` (used by `spawn_task`, `BlockPrefetcher`, and `BatchPool`) to serialize only the very first spawned OS thread on Windows until it enters its body, avoiding the unlocked UCRT `try_get_module` race (`winapi_thunks.cpp:250-266`) where concurrent `LoadLibraryExW` calls under a tight memory cap trip `_ASSERTE` in Debug builds (blocking headless callers on a modal `MessageBoxW` or raising `0x80000003`) and call `FreeLibrary` on the cached handle in Release builds. Also configured `SetErrorMode` (`SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX`) and a Debug CRT report hook in `wmain` so errors and assertions write UTF-8 to `stderr` and exit `3` instead of blocking on a modal dialog or continuing silently. *(Note: in isolated `windows-2025` CI repeat loops, fixed runs passed `1,950/1,950` and reverted runs returned `0/5,300` failures across `10–16 MiB`, so no standalone CI test currently reproduces the intermittent UCRT loader race.)*
- **Exact-lane `analyze` index modeling (`src/engine/analyze.cpp`, `tests/unit/test_decomposition.cpp`):** `fixed_overhead()` now populates `x.blocks` with the exact-lane `BlockDesc` entries (instead of counting them uncompressed via `block_overhead()` with a hardcoded 5-byte offset varint while leaving `x.blocks` empty and disabling compact-index `follows` delta encoding), sets `optional_feature::redundant_index`, and deduplicates shared intermediate derived stream descriptors when whole-stream deduplication is active. This removes the upward bias on `size_expected`/`size_low` that caused `analyze` to over-estimate archive sizes. Pinned timestamps and a multi-lane fixture (`24` distinct `solid:g0..g23` lanes) in `Decomposition.AnalyzeEstimatesTheDecomposedArchive` make the test discriminate reliably: using identical separate-process exit-code-counting loops on `linux-clang` and Windows, the fixed build passed `1,000/1,000` on both OSes while the reverted build failed `20/20` (`200/200`) on both OSes (superseding an earlier loop that did not discriminate; see `docs/VERIFICATION.md`).
- **Honest memory-cap skips & unified thread startup (`src/core/async.hpp`, `src/cli/cli.cpp`, `src/engine/bench.cpp`, `src/engine/create.cpp`, `src/gui/model.hpp`, `src/gui/model.cpp`, `tests/tools/testtool.cpp`, `tests/cli/memory_cap*.cmake`, `scripts/check-thread-starts.py`):** `packer_testtool memcap` now checks `setrlimit(RLIMIT_AS)` and exits `77` with the OS `errno` reason when it fails (e.g., `EINVAL` on macOS), and CTest marks both memory-cap tests as `Skipped` via `SKIP_REGULAR_EXPRESSION "PACKER_TEST_SKIP:"` instead of running uncapped and passing. Added `packer::StopThread` / `packer::start_stop_thread` (delegating to `packer::start_thread`) and routed all seven remaining `std::jthread` launch sites in `src/` (`cli.cpp`, `bench.cpp`, `create.cpp`, `model.cpp`) through it, enforced by a gating CI script (`scripts/check-thread-starts.py --self-test src`).
- **Test reliability and CI diagnostics:** added `full.Cli.MemoryCapNestedTasksDoNotHang` covering `160..24 MiB` process memory caps under nested task fan-out with per-cap exit-code and error logging (`tests/cli/memory_cap_nested.cmake`, rejecting any non-numeric or undocumented exit code; memory caps are enforced on Linux and Windows only — macOS `setrlimit` rejects `RLIMIT_AS`/`RLIMIT_DATA`/`RLIMIT_RSS` with `EINVAL`); split the changing-file test so standing CI exercises both outcomes on every push (`Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently` at `0 us` delay enforcing `reported`, and `Engine.AFileThatChangesSlowlyIsArchivedConsistently` at `30 s` delay enforcing `archived`, plus `PACKER_TEST_CHANGING_WRITER_DELAY_US` override); added deterministic regression tests via test-only hooks for each PR #6 fix (`Engine.MidReadFileChangeDoesNotBufferStaleChunk`, `Engine.StopRequestedAfterDigestDiscardsTempAndDoesNotCommit`, and `full.Cli.SigintCancelsImmediately` via `packer_cli_interrupt_probe`, each failing 20/20 runs when its change is reverted and passing 200/200 on Linux, macOS, and Windows); and passed `-print_final_stats=1` to Linux libFuzzer runs in `.github/workflows/fuzz.yml`.

## [0.2.3] - 2026-12-10

### Fixed
- **Bounded encoder memory & incremental disk persistence (multi-hundred-GiB folders):**
  - Added `BlockMethod::encode_memory()` across `zstd` (`ZSTD_estimateCCtxSize_usingCParams`),
    `lzma2` / `lzma` (`lzma_raw_encoder_memusage` / LZMA SDK match-finder model),
    `brotli`, `bsc`, `zpaq`, `kanzi`, and `ppmd`, plus `estimate_block_encode_memory()`
    so `Builder` and `optimize_block` enforce `resources.max_memory_mib` across
    both solid block buffers and codec encoder working sets without changing
    deterministic compression output across thread counts;
  - Stopped `create_archive` memory-budget oversubscription (`dedup`, `similar`,
    `open_budget` capped at `<= max(block_size * 2, 256 MiB)`, and `inflight_budget`
    summing within `max_memory_mib`);
  - Added opportunistic `Builder::drain_ready()` to write finished blocks promptly
    instead of holding completed blocks in memory until the queue saturates, plus
    `EncodedBlock::payload.shrink_to_fit()` after `compressBound` allocation;
  - Added periodic `OutputFile::flush_written()` every `64 MiB` (`FlushFileBuffers`
    on Windows; `fdatasync` + finite `POSIX_FADV_DONTNEED` on Linux; `fsync` on
    macOS) in `ArchiveWriter::add_block()` so multi-GiB `.packer-tmp` archives
    flush persistently to disk with live NTFS file-size updates rather than
    accumulating in OS dirty/page cache until `finish()`, alongside finite-range
    `posix_fadvise(POSIX_FADV_DONTNEED)` in `InputFile::close()` (`>= 16 MiB`)
    and early mid-read `stamp_unchanged()` checks in `read_stream_into()`.
- **POSIX password prompt signal handling (`D-08`):** reset `SIGINT`/`SIGTERM`/
  `SIGHUP` to `SIG_DFL` via `sigaction` before `raise(sig)` in
  `src/cli/password.cpp` so signals arrive cleanly after `termios` restoration
  even when `InterruptGuard` was installed by `cli.cpp` (verified via automated
  PTY tests on Linux and macOS and Rule 19 revert check).
- **Windows tight-memory crash under `JOB_OBJECT_LIMIT_PROCESS_MEMORY` (`src/core/async.hpp`):**
  replaced all `std::async(std::launch::async, ...)` calls in `create.cpp`,
  `optimizer.cpp`, `dictionary.cpp`, and `analyze.cpp` with a dedicated-thread
  `TaskHandle` / `spawn_task` helper (with inline fallback on resource
  exhaustion), and replaced throwing `.get()` calls in `~Builder()` with
  non-throwing `.wait()`. This removes a tight-memory crash (`0xC0000409`
  fast-fail); the ThreadPool starvation hang originally suspected in `be9a4ba`
  was **not** reproduced in a 50-run exact-revert check (`0/50` hangs, `43/50`
  failures, `7/50` passes in run `50208805369`; see [docs/VERIFICATION.md](docs/VERIFICATION.md)
  and the 2026-12-18 correction on the `v0.2.3` release notes).
- **CI/Conformance & Test Suite:**
  - Closed every remaining `implemented` and `open` conformance item in
    `docs/CONFORMANCE.md` (`169` verified, `15` closed-doc, `1` closed, `0` open /
    `implemented`), expanding the `win-release` suite from `710` to `731` tests
    (`631` `fast` + `101` `full`), `linux-gui`/`linux-clang` to `723`,
    `linux-asan-ubsan`/`linux-tsan` to `722`, `linux-static-core`/`linux-musl-static`
    to `678`, `macos` to `677`, and adding GUI test coverage (`fast.Gui.SoftwareRendererFallback`,
    `fast.Gui.InvalidOptionExits2`, `fast.GuiModel.SystemFontDiscoveryCandidatesForLinuxMacosAndWindows`,
    `fast.GuiModel.QueuedJobStateLifecyclePauseFailureAndHistoryRestoration`,
    `fast.GuiModel.TransformCategoriesAndInputWorkflowSweep`, and expanded
    `fast.Gui.OffscreenSmoke` stages 18–24). On the tagged `0.2.3` commit
    `090c3f1` (release workflow run `48620130144`), `win-coverage` reached
    `88.0%` lines across `40,737` lines (`94.8%` functions, `86.6%` regions,
    `75.1%` branches; the `metrics-win-release.json` release asset carries earlier
    `be9a4ba` figures), `ci / macos` passed on re-run after one test failure
    (`full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles`), and no fuzz campaign
    ran on `0.2.3`.
  - Updated `docs/VERIFICATION.md` with clean-tree `v0.2.2` release/digest/provenance
    audits (`48495430986`) and PR #2 / `main` CI verification (`48529419041`,
    `48544834043`).

## [0.2.2] - 2026-12-10

### Added
- `linux-musl-static` (`-static-pie`, Full RELRO, NX, 4 MiB thread stack, zero
  glibc runtime linkage), `linux-clang`, `linux-asan-ubsan`, `linux-tsan`, and
  `linux-fuzz` CMake presets along with `scripts/verify-hardening.sh` for ELF
  security verification — all verified in gating GitHub Actions CI (`ubuntu-24.04`
  GCC 14 & Clang 19, `alpine:3.21` musl GCC 14.2.0).
- Gating `macos` CI job (`macos-15` ARM64, Apple Clang, CLI/engine `macos-release`,
  660/660 tests + `scripts/verify-static.sh`) and `clang-tidy` CI job
  (`clang-tidy-19` over `src/` excluding `src/gui`, non-gating, reporting 146
  clang-tidy warnings plus 1 `clang-analyzer-optin.performance.Padding` warning,
  147 unique diagnostics).
- Three additional libFuzzer + ASan targets (`extract`, `cli`, `gui_files`,
  bringing the total to 9 targets), libFuzzer dictionaries, corpus persistence
  with `-merge=1` in `scripts/fuzz.ps1` and `.github/workflows/fuzz.yml`, and
  verified 9-target × 300 s campaigns on both Windows and Linux (`26,983,774`
  total executions in run `48216439132` on `3c099d8`, re-verified on `v0.2.2`
  `d7af329` in run `48486425265`, 0 crashes/hangs/timeouts).
- Permanent compatibility and method-coverage reference archives:
  - `tests/reference-archives/compat-regressions/` (6 archives written by
    a build of the `0.1.0` commit (`2e66478`) and released `0.2.0` and `0.2.1` binaries), and
  - `tests/reference-archives/format-1.1b/` (69 archives, 251 items, covering
    all 49/49 compiled methods plus `encrypted-multisegment.pkra` across 2
    XChaCha20-Poly1305 AEAD segments), bringing the permanent reference corpus to
    166 archives / 705 files and links.
- CLI reader-limit flags `--index-limit`, `--chunk-ref-limit`, and
  `--kdf-memory-limit` on `extract`, `list`, `verify`, and `inspect`, plus
  matching GUI Settings / Open / Verify controls (`max_index_raw`,
  `max_chunk_references`, `max_kdf_memory`).
- `container-split` support for RPM v3/v4 packages (splitting lead + signature
  header + main header + compressed payload) and multi-rebuilder ZIP chains
  (methods 8, 12, 14, 93, 95) alongside a 256 MiB ceiling on large uncompressed
  container parts.
- Linux extended attribute capture and restoration (`user.*` by default;
  `security.*` gated behind `--restore-security` / skipped by `--no-security`)
  with symlink-safe `lsetxattr` and `ERANGE` retry handling, plus POSIX sparse
  round-trip tests including macOS APFS `F_PUNCHHOLE` hole punching.
- `docs/CONFORMANCE.md` per-item conformance ledger and `docs/VERIFICATION.md`
  clean-tree CI and local verification log tracing audit findings across format,
  codecs, transforms, optimizer, CLI, GUI, docs, and CI.

### Changed
- `--deterministic` now also omits host identity (`uid`, `gid`, `owner`, `group`,
  Windows security descriptors) and disables wall-clock time budgets and
  candidate deadlines (`D-0090`), and `deflate-rebuild` evaluates Zopfli trials
  sequentially in index order across thread counts via an exception-safe
  `BatchPool` (also used by `zstd-rebuild`).
- Introduced `zstd-rebuild` method version 3 with bounded custom windows
  (`<= max(8 MiB, 4 * data_size)`) while preserving `v1`/`v2` inverse
  compatibility with archives written by `0.2.0`/`0.2.1`, preserved
  `xor-delta` v1 parameter `distance` (`1..64`) matching released `0.2.0`/`0.2.1`
  archives, and tightened reader validation across the container, index, and
  codec decoders:
  - Per-chunk `ChunkDesc::digest` verification before serving chunk data;
  - Strict pipeline shape validation (`filters* + 1 codec`), recomputed
    `block_decode_memory`, and `check_params` enforcement on decode;
  - Strict validation of header `format_major` / `reserved`, unknown mandatory
    metadata (`unsupported`), trailing Zstd index frames, bounded incremental
    index decoding, `O((B+C+R) log C)` segment-tree walk-depth accounting, and
    UTF-8/WTF-8 name validation;
  - Strict Zstd (known size, no skippable/checksum frames), BSC (`lzp_hash`
    validation), ZPAQ (program/model/SHA-1/bounds validation), Brotli (`2^30`
    span cap), and Kanzi (exact byte consumption and padding checks).
- Non-deterministic archive UUIDs now use `libsodium`'s `randombytes_buf`.
- Consolidated duplicate `TempDir` helpers across unit tests into
  `tests/unit/test_support.hpp`, regenerated `docs/formats.md` via
  `scripts/formats-doc.py`, and refreshed coverage on `v0.2.2` (`d7af329`,
  run `48486422724`: `87.5%` line, `94.6%` function, `86.2%` region, `74.5%`
  branch across `40,177` lines in `src/`),
  security assessment, format, method, optimizer, profile, CLI, threat-model,
  and known-limitations documentation (including permanent `L-NNN` tombstones
  and `L-036`/`L-037`/`L-038`).

### Fixed
- **Compatibility & data safety:**
  - Restored `bzip2-rebuild` v1 compatibility for `0.1.0`-style streams and
    aligned forward/inverse work budgets across `deflate-rebuild`,
    `zstd-rebuild`, `xz-rebuild`, `lz4-rebuild`, `brotli-rebuild`, and
    `lzma-rebuild`;
  - Fixed empty-file compact-index self-rejection (entries with zero streams)
    and enforced writer-side index count/size limits cleanly with
    `limit_exceeded`;
  - Enforced verify-before-rename on archive creation (`OutputFile` /
    `ArchiveWriter` / `create_archive`) while keeping the Windows exclusive
    write/delete handle (`FILE_SHARE_READ` + `SetFileInformationByHandle`) or
    POSIX `flock(LOCK_EX)` held across verification and atomic commit, so a
    failed post-write check or concurrent sweep never replaces, deletes, or
    exposes an unverified archive path;
  - Fixed `bzip2-rebuild` expired-deadline handling, Linux xattr restoration
    order before `chmod`, non-Linux thread-safe static umask caching,
    `block_decode_memory` fallback on uncompiled methods, `BatchPool` worker
    exception propagation, signal re-raising after POSIX `termios` restore,
    Windows `InputFile::open_source` `changed_during_read` classification on
    directories/junctions, and extraction ancestor symlink/junction guards
    before temp sweeps and `--existing resume` probes;
  - Fixed an out-of-bounds offset wrap in Godot `.pck` container parsing,
    `jpeg-brunsli`/`bcj2-x86` `limit_exceeded` reporting, `png-unfilter` v1
    rejection of predictor 2, empty-span UBSan `nullptr` calls in filters/codecs,
    and `deflate-rebuild` running `blocksplitting=1` on single-block `BFINAL=1`
    streams (eliminating Zopfli's O(N²) `<1024`-symbol `FindMinimum` timeout
    cliff on small streams).
- **Concurrency & ThreadSanitizer cleanliness (Linux `linux-tsan` 700/700, 0 races):**
  - Replaced non-thread-safe POSIX `getpwuid` / `getgrgid` and `std::strerror`
    calls in `src/filesystem/scan.cpp` and `src/filesystem/os.cpp` with
    reentrant `getpwuid_r` / `getgrgid_r` (plus per-scan UID/GID caching) and
    `strerror_r` (XSI/GNU overloads);
  - Made `Progress::started_ticks_` atomic to eliminate a worker/GUI data race
    between `reset()` and `elapsed_seconds()`;
  - Warmed `libdeflate`'s lazy CPU-dispatch globals (`decompress_impl`,
    `crc32_impl`, `adler32_impl`) once during thread-safe static initialization
    (`codecs::init_libdeflate_dispatch()`) before concurrent `BlockPrefetcher`
    workers spawn.
- **macOS (`L-002`):** implemented `mach_task_basic_info` process memory
  sampling, `_NSGetExecutablePath` binary lookup, `st_mtimespec` timestamps,
  `F_PUNCHHOLE` APFS sparse hole punching, `std::format` stack buffer safety in
  `content_map.cpp`/`diagnostic_log.cpp`, and `synthetic_x86_pe` test fixture
  support; verified 660/660 in gating `macos-15` ARM64 CI.
- **Optimizer, CLI, identification, and GUI:** fixed `max_decode_memory_mib`
  validation, delta solid-seal margin, resemblance tie-breaking, per-command
  CLI option scoping, stdout-only JSON separation, Unix `.Z` magic flag
  validation, `arrow`/`parquet` category classification (`scientific data`),
  legacy 8-bit text detection, GUI localization key lifetime and printf format
  validation, and `history.json` bounds checks.
- **Investigation note (2026-12-06, no code change):** a deterministic
  user-mode access violation in `libbsc` (`bsc_qlfc_static_decode`) under
  `win-coverage` Debug — accompanied by three OS crashes — reproduced only on
  the maintainer's i5-1135G7 laptop and passed cleanly on AMD EPYC 7763/9V45 CI
  runners and under Intel SDE `-tgl` (`D-0090`). No workaround was added;
  `win-coverage` in CI remains the regression guard.

## [0.2.1] - 2026-12-06

### Added
- `gui::about_info()` and unit test `fast.GuiModel.AboutInfoExposesProjectVersionAndNotices`
  verifying the GUI About view exposes the CMake project version and third-party notices.
- `fast.Engine.DeterministicArchiveBytesRepeatIdenticallyAcrossManyRuns` (60 runs
  across 1, 2, and 8 threads with touched file mtimes) and
  `fast.Bench.AblationDeterministicSizesRepeatAndDedupShrinksDuplicateInput`
  unit tests guarding repeated deterministic creation and ablation sizing.
- `scripts/check-format.ps1` (pinned to `clang-format 22.1.3`), a `clang-format`
  enforcement job (`format`) in `.github/workflows/ci.yml`, and
  `.git-blame-ignore-revs` excluding the bulk reformat commit (`25f2381`).
- `win-coverage` (clang-cl Debug + source-based coverage) job in
  `.github/workflows/ci.yml`, guarding Debug clang-cl codec execution
  (including `full.RoundTrip.Codec.bsc`) and uploading `build/coverage.txt`.
- Pinned all GitHub Actions in `.github/workflows/` to Node-24-native commit
  SHAs (`checkout` v7.0.1, `cache` v6.1.0, `upload-artifact` v7.0.2,
  `download-artifact` v8.0.2), removing the Node 20 deprecation workaround.
- Expanded `scripts/check-docs-counts.py` to guard version parity across docs,
  headline test counts, `packer selftest` results, code coverage figures,
  benchmark headline tables, full `packer --help` / `<command> --help` /
  `docs/cli.md` option parity, `D-NNNN` / `L-NNN` anchors, relative links,
  dangling internal spec references, and cited git commit hashes.
- Documented unsigned release binary status and SHA-256 verification commands
  (`Get-FileHash` and `sha256sum -c`) in `SECURITY.md`, `README.md`,
  `docs/user-manual.md`, and generated GitHub Release notes
  (`.github/workflows/release.yml`).

### Changed
- `--deterministic` now omits filesystem timestamps (`mtime`, `btime`, `atime`)
  and excludes `mtime` from `derive_uuid` (`D-0088`), guaranteeing byte-identical
  archives for identical input bytes, paths, non-timestamp metadata, and
  options regardless of file timestamps, checkout time, or thread count (no
  archive format change). Windows alternate streams and Linux extended
  attributes are also sorted by name during scanning.
- Refreshed `docs/reports/coverage.md`, `docs/reports/security-assessment.md`,
  `docs/feature-coverage-matrix.md`, and `README.md` with `0.2.1` CI coverage,
  sanitizer, fuzzing, and per-preset test counts.

### Fixed
- Eliminated the intermittent `full.Cli.BenchAblationJson` CI failure by
  passing `--sort none` when comparing zero-duplicate ablation candidates
  whose archives differ only by ±2–8 bytes of zstd-compressed index entropy
  from distinct profile-derived UUIDs (verified across 200 consecutive runs each
  on `win-release`, `win-clangcl-ubsan`, and `win-asan`).
- Fixed `packer_libraries()` in `scripts/bench-baselines.py` so compound
  method library descriptions no longer produce garbled version strings,
  dated historical benchmark sections, and audited `README.md` and
  `docs/benchmarks.md` so no speed claim is asserted below noise (~2 SD).
- Added `--no-security`, `--no-alt-streams`, and `--atime` to `packer analyze --help`
  to match `cmd_analyze` and `docs/cli.md`.
- Updated the stale `stream-recompress` status string in
  `src/analysis/identify.cpp` to reflect the ten available format-specific
  stream rebuilders rather than reporting `"not implemented"`, with expanded
  coverage in `fast.Identify.*`.
- Replaced `sleep_for` polling loops and wall-clock deadline tests in
  `tests/unit/` with condition-variable pause synchronization (`Progress::wait_paused`,
  `Model::wait_job_paused`), latches, and injectable fake clocks (`D-0089`).
- Indexed `match_signature` by leading byte (`for_byte0[256]`) with O(1)
  `textual_signature` lookup and bulk corpus reads in `fuzz/replay_main.cpp`,
  cutting `full.Fuzz.identify-signatures.Replay` execution time (`D-0089`).
- Bounded `lz4-rebuild` forward deadline polling, lazy block-buffer allocation,
  and cumulative inverse work budget matching `c242f16` (`D-0089`).
- Split gating CI fuzzing (`.github/workflows/ci.yml`) to deterministic
  libFuzzer corpus replay (`scripts/fuzz.ps1 -DeterministicReplay`, `-runs=0`)
  and moved open-ended randomized fuzzing (300 s/target) to a weekly /
  manual workflow (`.github/workflows/fuzz.yml`) that always uploads
  `fuzz-artifacts/` (`D-0089`).
- Handled `std::random_device` failures under tight Windows memory caps in
  temporary-file suffix generation (`src/filesystem/file.cpp`, falling back to
  monotonic time + splitmix64 counter with exclusive file creation) and
  non-deterministic archive UUID creation (`src/archive/writer.cpp`, returning
  `limit_exceeded` / exit 5 instead of exit 6), and fixed unsigned `size_t`
  subtraction underflow in `tests/unit/test_leaks.cpp`.
- Replaced pre-public commit hash references and dangling internal spec
  references across `docs/`, added stable HTML anchors for every `D-NNNN`
  entry in `docs/decision-log.md` and `L-NNN` entry in
  `docs/known-limitations.md`, and linked `D-NNNN` / `L-NNN` IDs directly to
  those anchors in generated GitHub Release notes.

## [0.2.0] - 2026-12-05

### Added
- Lossless **WebP** (`libwebp 1.6.0`) and **JPEG XL** (`libjxl 0.13.0`,
  `highway 1.4.0`, `skcms`) encoding, decoding, and stream reconstruction
  (`D-0087`):
  - `jpeg-jxl` (`0x0083`, `stable_public_format = true`): ISO/IEC 18181 lossless
    JPEG bitstream transcoding + `jBRD` exact reconstruction, resolving `L-016`
    for `Archive Preservation`.
  - `webp-rebuild` (`0x0092`) and `jxl-rebuild` (`0x0093`): bit-exact lossless
    `.webp` (`VP8L`, simple and `VP8X` + `ICCP`/`EXIF`/`XMP `) and `.jxl` (bare
    and ISOBMFF 8/16-bit 1–4 channel) stream reconstruction.
  - `image-filter` v2 (`0x0091`): adds lossless WebP `VP8L` and 8/16-bit JPEG XL
    Modular pixel coders, 16-bit binary PGM/PPM (`P5`/`P6`), and hinted raw
    rasters.
  - Opt-in `optimization.fidelity = "content"` re-encoders `webp_reencode`
    (kind 7) and `jxl_reencode` (kind 8).
- `lzma` (`0x0010`) raw LZMA1 block codec via `liblzma` and 7-Zip's `LzmaEnc`
  with configurable `(lc, lp, pb)` context/alignment bits and automatic
  `(lc=0, lp=2, pb=2)` exploration on word-aligned binary/RISC blocks (`D-0086`).
- Six reversible block filters (`0x004A..0x004F`): `xor-delta`, `int-delta`,
  `bcj-ppc`, `bcj-sparc`, `bcj-ia64`, and `endian-swap` (`D-0086`).
- Brotli raw dictionary support (`raw_dictionary = true`) and Large Window
  Brotli (`lgwin` `10..30`, up to 1 GiB), giving `Maximum` (64 MiB) and
  `Extreme` (256 MiB) full solid-block deduplication reach (`L-020`, `L-021`,
  `L-022`, `D-0086`).
- Upgraded v2 pinned stream rebuilders (`deflate-rebuild` v2 with `libdeflate
  1.24`, `Zopfli 1.0.3`, and all five zlib strategies; `zstd-rebuild` v2 with
  custom `windowLog` and `LDM`; `xz-rebuild` v2 with BCJ/Delta filter chains,
  custom `dict_size`, and buffered Block Headers) plus four new stream
  transforms: `brotli-rebuild` (`0x008E`), `snappy-rebuild` (`0x008F`),
  `lzma-rebuild` (`0x0090` for `.lz`, `.lzma`, and ZIP method 14), and
  `image-filter` (`0x0091` for BMP, TGA, and binary PGM/PPM via MED + green
  subtraction or lossless CharLS JPEG-LS) (`L-003`, `L-015`, `D-0086`).
- `wav-flac` v2 (`0x008A`) lossless AIFF and uncompressed AIFC (`NONE`, `twos`,
  `sowt`, `raw `) 8/16/24/32-bit PCM support (`D-0086`).
- Expanded `container-split` (`0x0086`) for **ZIP64**, **PAX/GNU TAR**, **SVR4
  CPIO** (`070701`/`070702`), **ISO 9660**, **Quake `.pak`**, **Doom `.wad`**,
  and **Godot `.pck`** v1/v2 (`L-018`, `D-0086`).
- Opt-in `optimization.fidelity = "content"` re-encoders for `.bz2` (kind 4),
  `.xz` (kind 5), and single-volume ZIP/JAR/OOXML/EPUB/ODF archives including
  streaming bit-3 data descriptors (kind 6) (`D-0086`).
- POSIX sparse file capture (`SEEK_DATA`/`SEEK_HOLE`) and restoration (`L-007`),
  `TransformContext::expired()` item-deadline polling (`L-017`), pause-excluded
  time budgets (`L-024`), net extra index descriptor cost accounting (`L-014`),
  sample dictionary modeling in `analyze` (`L-020`), and enforced Linux CI in
  `.github/workflows/ci.yml` (`L-001`, `D-0086`).
- Cross-platform release packaging (`scripts/package.cmake` deterministic
  `.tar.gz` support alongside Windows `.zip`), tag-triggered GitHub Release
  workflow (`.github/workflows/release.yml`) for Windows x64 and Linux x86-64,
  and automated documentation count and link drift guard
  (`scripts/check-docs-counts.py`, `fast.Docs.CountsAndLinksMatchCode`).
- Public Silesia corpus external-baseline benchmark results in
  `docs/benchmarks.md`, refreshed `0.2.0` code coverage report, and real
  `packer-gui` screenshots and CLI transcript in `README.md`.

### Fixed
- Synchronized `Progress::paused_ns_` and `Progress::paused_since_` under the
  progress mutex to prevent a concurrent double-counting race in
  `paused_duration()`/`elapsed_seconds()`.
- Made `full.Cli.BenchAblationJson` deterministic (`--deterministic`) so random
  archive UUIDs cannot flip equal-size ablation ties, derived CLI version test
  patterns from `${PROJECT_VERSION}`, and generated the Windows application
  manifest version from CMake (`resources/windows/packer.manifest.in`).
- Resolved `clang-tidy` diagnostics across `src/` (unchecked optional reads in
  `kanzi.cpp`, shift width guard in `dedup.cpp`, null checks in GUI model/views,
  dead stores in `container_split.cpp`, widened multiplication in `wav_flac.cpp`,
  and duplicate branches in `identify.cpp` and `zstd_rebuild.cpp`).

## [0.1.0] - 2026-12-03

Initial public commit (`2e66478`, MIT License): statically linked C++23 CLI
(`packer`), desktop GUI (`packer-gui`), and engine (`packer_engine`) for
lossless content-aware archival, precompression, container repacking,
deduplication, and adaptive per-block compression. (`0.1.0` was never tagged
publicly; `v0.2.0` is the first public Git tag.)

### Added
- Public release polish: MIT license (`LICENSE`), SPDX 2.3 SBOM package
  license/repository metadata, Windows PE version resources (`VS_VERSION_INFO`)
  for `packer.exe` and `packer-gui.exe`, CLI subcommand help
  (`<command> --help` / `help <command>`), `-V` version flag, `"license"` and
  `"repository"` fields in `packer version --json`, Linux LP64/GCC `-Werror`
  compatibility fixes, and GitHub CI/security/contributing templates.
- Phase 0: repository skeleton, CMake presets (Windows/Linux/macOS, C++23/26,
  sanitizers, fuzzing, coverage), pinned FetchContent dependency mechanism,
  GoogleTest/CTest tiers, static-link verifier with import allowlist, CI
  definition, build documentation, decision log, and project tracking notes.
- Phase 1: dependency audit and pinned manifest (zstd, LZ4, Brotli, liblzma,
  libdeflate, reference zlib, Snappy, libbsc, bzip2, PPMd, libzpaq, BLAKE3,
  xxHash, nlohmann/json, SDL3, Dear ImGui, ImPlot), static-link probe, and
  duplicate-symbol enforcement.
- Phase 2: archive format v1 (`.pkra`) with byte-level specification
  (docs/format/format-v1.md); serialization primitives; BLAKE3/XXH3
  integrity; Unicode/WTF-8 name handling; long-path-safe file I/O with atomic
  commit; capability registry with permanent method identifiers and parameter
  schemas; block pipeline (filters + codec) shared by extraction and
  verification; archive writer (redundant index, deterministic mode) and
  reader (validation, secondary-index fallback, bounded block cache, derived
  stream reconstruction with digest checks); versioned profile/settings
  system with 7 built-in profiles; CLI commands `inspect`, `codecs`,
  `transforms`, `capabilities`, `profiles`; fuzz targets for the index,
  archive reader, and profile parser.
- Phase 3: Zstandard codec (levels -7..22, window and long-distance
  parameters, decode-memory accounting); engine jobs for creation (scan with
  metadata capture: timestamps, attributes, security descriptors, alternate
  streams, sparse ranges, links, hard links), extraction (safety
  policies in `docs/threat-model.md`, verified atomic per-file writes, metadata restore, dry run,
  selective extraction), and verification; CLI `create`, `extract`, `list`,
  `verify` with progress output and JSON reports; desktop GUI `packer-gui`
  (SDL3 + Dear ImGui) with input selection and totals, profile/codec/parameter
  controls, progress with throughput and ETA, archive explorer with
  compatibility summary, selective extraction with policies, verification,
  result tables and report export, settings (theme, text size), and an
  offscreen smoke-test mode; test corpus generator and whole-tree comparison
  tool; round-trip, determinism, hostile-name, CLI-contract, and >4 GiB tests.
- Phase 4: block codecs LZ4/LZ4HC, DEFLATE (libdeflate), Snappy, Brotli,
  LZMA2 (liblzma), bzip2, BSC (libbsc), PPMd var.H (LZMA SDK), and ZPAQ
  (libzpaq), each with a parameter schema, parameter checks, decode-memory
  accounting, and stream checks before allocation (D-0021); per-method
  bitstream specification (docs/format/methods.md); GUI algorithm manager
  (search, tier/format groups, enable/disable shown, per-codec details and
  parameters) editing the profile's codec settings; codec conformance matrix
  (`fast.Codecs/EveryCodec.*`) and per-codec corpus round trips
  (`full.RoundTrip.Codec.*`).

- Phase 5: content identification of over 80 formats with structural
  validators, entropy, compressibility, risk, and recommended transforms
  (src/analysis); adaptive per-block optimizer in ten evaluation stages
  (`docs/optimizer.md`) with seven objectives, hard resource limits (decoder memory,
  dictionary, task and total memory, temporary storage, hard time limit,
  required size target, minimum savings), soft deadlines, content lanes, and
  format rules (D-0022, docs/optimizer.md); decision records
  (`create --explain`); profile schema version 2 (docs/profiles.md); `packer
  analyze` estimation of size, time, memory, and temporary storage with
  ranges and confidence for several profiles (D-0023); `packer selftest`
  with known-answer vectors (D-0024); `packer profiles diff|rename|delete`;
  GUI Resources panel, Strategy planner, Profiles manager, and Self-test
  window (D-0025).
- Phase 6: ten reversible block filters (delta, byte/bit shuffle, RLE, BCJ
  family; D-0026); `deflate-rebuild` stream transform reproducing DEFLATE
  bodies in gzip, ZIP, PNG, and zlib streams bit-exactly (D-0027); JPEG
  repacking with Brunsli (`jpeg-brunsli`, D-0028, D-0029); GUI
  Transformations panel with the transformation coverage table (D-0031);
  preflate and libjxl evaluated and not integrated (D-0030, L-016).
- Phase 7: typed transformation graph with cycle rejection and resource
  accounting (D-0032); `container-split` for TAR members and stored ZIP
  entries (D-0033); recursive decomposition under nesting-depth,
  expansion, size, and time limits (profile schema 3); `inspect --tree`.
- Phase 8: chunk-level deduplication with FastCDC and BLAKE3-256 content
  addresses (D-0034); shared dictionaries trained per lane and read as block
  dependencies (D-0035); similarity detection and delta coding against a
  similar earlier stream (D-0036); combined measurement in
  docs/optimizer.md.
- Phase 9a: GUI job queue with priorities, a concurrency limit, history
  with saved reports, retry, resume, and report export (D-0037); `extract
  --existing resume`; CLI and GUI share the JSON reports
  (src/engine/report_json.*), and the extract report gains `archive` and
  `resumed`.
- Phase 9b: engine live statistics and safe pause points; GUI Monitor
  panel with throughput, CPU, memory, output, and temporary-storage charts
  and per-stage, codec, deduplication, candidate, and per-format views;
  pause and resume for running jobs (D-0038); Messages viewer with severity
  filters and search; rotating diagnostic log files and a logging level in
  the settings (D-0039).
- Phase 9c: per-entry content map (attributed archive bytes, blocks,
  shared content, metadata) with `inspect --entry`; `verify --structure`
  names the entries of each damaged block; GUI archive explorer with a
  folder tree, listing, entry details, and damaged entries marked
  (D-0040).
- Phase 9c: format policy rules with priorities and four aspects
  (inclusion, method, nested processing, solid group); `path:`, `dir:`, and
  `mime:` patterns; `exclude`/`include`, `depth:<n>`, and `solid:<name>`
  actions; rule inheritance between profiles (`format_rules_from`);
  excluded items listed in creation and analysis reports; `packer rules`
  tester; GUI Format policies panel with rule tester (D-0041).
- Phase 9d: `packer bench`: codecs, parameter settings, profiles, and
  feature ablation run through real creation and extraction with a
  byte-for-byte round-trip check, repeated-run statistics, overhead,
  memory, CPU, and the environment recorded; text, JSON, and CSV
  (D-0042). GUI Benchmark panel: candidates, runs in the job queue,
  sortable and filterable results, charts, CSV/JSON export.
- Phase 9d: third-party notices generated from the fetched dependency
  sources (THIRD_PARTY_NOTICES.txt beside the executables, `packer
  notices`, GUI About view with format versions, build configuration, and
  capabilities) (D-0043).
- Phase 9d: GUI dashboard (inputs, types, estimated compressibility,
  profile, resource budgets, output, job status, overall progress, live
  size, ratio, and savings, memory, CPU) and completion/failure notices for
  long-running jobs (settings `gui.notifications`,
  `gui.notify_after_seconds`).
- Phase 9d: the settings' resource limits are now applied to every GUI job
  as ceilings (they were stored but unused); settings `temp_dir` for
  benchmark work files; the window layout is saved with a version line and
  a damaged or other-version layout is preserved and replaced by the
  default (D-0044).
- Phase 9d: per-item extraction outcomes (restored, restored with
  differences, skipped, failed, not reached) in the engine report, the CLI
  summary and `extract --items`, the JSON report (`outcomes`, `items`), and
  the GUI results table with outcome filters (D-0045).
- Phase 10: extraction and verification decode blocks ahead on worker
  threads (`extract --threads`, `verify --threads`; default one per logical
  processor), within 512 MiB of decode memory; create's post-write
  verification and the GUI use them too (D-0046, L-008).
- Phase 10: the optimizer no longer samples candidates whose modeled time
  alone scores above a sampled candidate, which could not be selected;
  archives are unchanged (D-0046).
- Phase 10: scripted benchmark corpora (`scripts/bench-corpus.py`) and
  external baselines (`scripts/bench-baselines.py`: 7-Zip ZIP and 7z, xz,
  zstd, Brotli, bzip2) with repeated runs, CPU time, peak working set, and
  bit-exact checks; docs/benchmarks.md.
- Phase 10: the dictionary test's encodings and DEFLATE reconstruction's
  settings tries run concurrently (create and analyze thread count); the
  chosen dictionary and settings, and so the archives, are unchanged
  (D-0046).
- Phase 10: `--background` (every CLI command) and the GUI's "Background
  priority" (`queue.background_priority`) run work below normal priority;
  processor features in `packer capabilities`, benchmark reports, and the
  About window; BLAKE3's SIMD files are compiled only for their
  architecture (D-0048).
- Phase 11: third-party code is compiled with Control Flow Guard and buffer
  security checks like first-party code (`-fstack-protector-strong` with
  GCC and Clang); `scripts/verify-hardening.ps1` and
  `full.Security.ReleaseArtifactsAreHardenedAndOffline` check the shipped
  executables for ASLR, high-entropy addresses, DEP, CFG, CET compatibility,
  and the absence of networking imports.
- Phase 11: `--no-names` prints JSON reports without file and folder names
  (`<name N>`, `'<name>'`, `<path>`), and the GUI's "Include file and
  folder names" setting (`reports.include_file_names`) applies the same to
  exported reports; docs/threat-model.md (D-0049).
- Phase 11 (crash recovery, `docs/threat-model.md`): `create` and `extract` remove the
  temporary files a killed earlier run left for their outputs and report
  them (CLI note, JSON `leftovers`, GUI message); one still in use is kept
  and reported. `packer_testtool kill` and `complete`, and
  `full.Cli.KilledRunsLeaveNoIncompleteOutput`.
- Phase 11 (`docs/format/compatibility.md`): reference archives tests/reference-archives/format-1.0
  (38 archives covering every method, structure variant, and built-in
  profile) restored bit-exactly by `fast.Compat.ReferenceArchivesRestoreBitExactly`;
  scripts/make-reference-archives.ps1; docs/format/compatibility.md (version
  mapping, decoders, compatibility matrix, library upgrade rule, extract-only
  evaluation, D-0050).
- Phase 11 (`D-0051`): fault-injection tests for a full volume,
  read errors, and denied permissions during creation, extraction, and
  verification (`fast.Fault.*`), using a test hook in the file layer; a
  multi-thread stress test of concurrent jobs on 1 to 64 threads
  (`full.Stress.ConcurrentJobsOnManyThreadsAgreeWithOneThread`); a
  corruption sweep that flips every bit position of an archive once.
- Phase 11 (`D-0051`, `D-0052`): leak detection with the debug CRT
  heap (`full.Leaks.RepeatedJobsLeaveNoAllocationBehind`); a processor-path
  and DEFLATE differential test (`full.SimdPaths.EveryProcessorPathGivesTheSameResults`:
  every BLAKE3 implementation against the upstream vectors, libdeflate's
  paths against each other and against zlib); scripts/cross-config.ps1
  (archives of two builds compared), scripts/coverage.ps1 (first-party
  coverage), the `win-analyze` preset (MSVC `/analyze`), and the UBSan
  ignorelist cmake/ubsan-ignorelist.txt (L-030).
- Phase 12 (`D-0053`): the release package contains an SPDX
  2.3 software bill of materials (`sbom.spdx.json`: every bundled library's
  version, pinned source archive, SHA-256, license, and package URL,
  generated from dependencies/manifest.cmake by cmake/PackerSbom.cmake) and
  the user manual (docs/user-manual.md); `full.Package.PortablePackageIsCompleteAndReproducible`
  packages a build twice and requires identical zips, the complete file
  list, and an SBOM that names every library of the notices.
- Phase 12 (`D-0054`): prepared, disabled code signing
  (scripts/sign.ps1, `scripts/build.ps1 -Sign`, CI steps gated on a
  repository variable); docs/release.md (release checklist,
  reproducibility, signing); scripts/compare-builds.py (two build trees
  compared object by object, L-031); docs/dependency-vulnerabilities.md
  (published advisories for every shipped library and the update
  procedure, L-032); docs/integration-guide.md with an engine example run
  as `fast.Integration.EngineExampleRoundTrips`;
  docs/reports/security-assessment.md and docs/reports/static-link.md; the
  C++26 preset verified (453/453).
- Stream transform `bcj2-x86` (`0x0087`, D-0056): the BCJ2 converter of the
  LZMA SDK splits x86 and x86-64 executables into opcode, call-target,
  jump-target, and range-coder streams, each compressed separately; on in
  Maximum and Extreme (1.4-2.8% smaller executables than the `bcj-x86`
  filter), off in Balanced. Transform known-answer vectors can now store
  more than one part.
- Codec `deflate64` (`0x000C`, D-0057): Deflate64 (ZIP method 9) with a
  native encoder and decoder, levels 1-9; its output is read by zlib's
  independent infback9 decoder in the tests. Selectable with
  `--codec deflate64` or in a profile; no built-in profile enables it.
- Stream transform `png-unfilter` (`0x0088`, D-0058): PNG image data that
  deflate-rebuild inflated is stored unfiltered, as raw samples or median
  predictor residuals, whichever a quick estimate favors (104 PNG files of installed applications: 1.4% smaller archives
  under Balanced, 1.7% under Maximum).
  Transforms can now pass hints to the transforms of their parts (here the
  PNG image header).
- Stream transform `bzip2-rebuild` (`0x0089`, D-0058): bzip2 streams that
  libbzip2 1.0.8 reproduces are stored decompressed and compressed again on
  extraction (19 bzip2 files: 8.9% smaller under Balanced, 45.1% under Maximum); identification recommends it for bzip2 data.
- Codecs `zopfli` (`0x000D`, D-0059), raw DEFLATE from Zopfli 1.0.3 that
  every inflater reads (0.04-0.24% smaller than libdeflate level 12 on text
  and logs, at 10-27 times its time; 1-15 iterations); `lzfse` (`0x000E`,
  D-0059), Apple's LZFSE format (lzfse 1.0, within 2.1% of zstd level 3);
  and `kanzi` (`0x000F`, D-0059), Kanzi 2.6.0's levels 0-9 (LZ, BWT, and
  context mixing). None is in a built-in profile.
- Stream transform `wav-flac` (`0x008A`, D-0060): WAVE files with integer
  PCM samples are stored as the file without its samples and a FLAC stream
  (libFLAC 1.5.0, level 8) that any FLAC decoder reads; libFLAC is built
  with portable `cosf` and `log`, so the stream is the same on every
  platform (70 WAVE files: 38.8% smaller archives under Balanced, 27.0%
  under Maximum). Identification recommends it for PCM WAVE files.
- Transform guard (D-0061, profile schema 5, `optimization.transform_guard`,
  on by default): a file whose transforms inflate it is stored as it is
  unless its parts, under the profile's deduplication and codecs, are
  estimated smaller than the file (104 real PNG files: 16,424,444 bytes
  under Balanced instead of 18,858,822, against 17,083,240 bytes of input).
- lzma2 encoder choice (D-0066): codec parameter `encoder` writes the LZMA2
  stream with liblzma or with 7-Zip's encoder from the LZMA SDK (public
  domain, already linked for PPMd and BCJ2); liblzma decodes both. Maximum
  and Extreme sample the other encoder (7-Zip's with the extreme preset's
  settings) wherever lzma2 leads and keep the smaller: binaries benchmark
  corpus 3,831,954 bytes under Maximum instead of 3,849,574 (7-Zip ultra
  3,824,179), sources 6,279,137 instead of 6,304,061 (7-Zip ultra
  6,290,387). Codecs can now offer such alternatives to the optimizer.
- JPEG-LS for photographic PNG images (D-0068): `png-unfilter` version 2
  stores the pixels of 8- and 16-bit non-palette, non-interlaced images as
  a lossless JPEG-LS stream (ISO/IEC 14495-1; CharLS 2.4.5, BSD-3-Clause)
  when it is smaller than 4/5 of an xz estimate of the other forms, which
  tells photographs from synthetic images; every stream is decoded again
  before it is used. Readers accept any lossless JPEG-LS stream of the
  recorded frame (line interleave for RGB and RGBA, none for gray).
  104 PNG files under Maximum: 15,316,099 bytes instead of 15,501,899.
- Archive encryption (D-0067): `create --encrypt` (and Encrypt on the GUI's
  Create panel) seals contents, names, metadata, and the index with
  XChaCha20-Poly1305 in 1 MiB authenticated segments under a random data
  key wrapped with an Argon2id key from the password (libsodium 1.0.22,
  ISC). Passwords are typed on the console without echo or given with
  `--password-stdin`, never as arguments; `extract`, `list`, `verify`, and
  `inspect` ask for them, and the GUI asks when it opens an encrypted
  archive. A wrong password exits 3. Reports give the encryption overhead
  (128-byte key record plus 16 bytes per started MiB of each block and
  index copy). Mandatory feature `encryption` (format 1.1, section 4.3).
- Archive format 1.1 (D-0063): mandatory feature `compact_index` leaves out
  what the index implies (chunk offsets, stored-stream and file sizes, file
  digests equal to their stream's) and stores references as distances; the
  index is compressed with zstd level 19 (15 above 16 MiB). The sources
  benchmark corpus (2,239 files) is 6,304,061 bytes under Maximum instead of
  6,486,805, and 6,186,808 with profile setting
  `verification.redundant_index=false` (profile schema 6), which leaves out
  the second index copy; 7-Zip ultra writes 6,290,387. Archives need a 1.1
  reader; every 1.0 archive still restores.
- Format identification covers 1,897 formats (D-0073): a signature
  database (1,577 byte signatures, 453 text formats by extension) extends
  the hand-written detectors and names formats inside containers and text
  (`docx`, `epub`, `kml`, `geojson`, `rust`, `msbuild-project`). Formats
  found in text keep the text content group and codec order. New command
  `packer formats [--json]`; docs/formats.md lists every format. VHDX
  images report `vhdx` instead of `vhd`.
- 75 formats found on real files (D-0080), 1,972 in all: Windows
  signing and key blobs (security catalogs, PKCS #7, X.509, CryptoAPI
  keys), resource and localization files (gettext `.mo`, Qt `.qm`,
  Chromium `.pak`, `.pri`, `.xbf`, `.resx`), app packaging manifests,
  Inno Setup logs, Visual Studio and .NET project and template files, and
  text formats such as `.mof`, `.rc`, `.idl`, `.aff`, and source maps.
  MUI files, type libraries, and Python and Node extension modules are
  named by their executable format.
- Opt-in content-fidelity PNG re-encoding (D-0069, profile schema 7,
  `optimization.fidelity = "content"`, `"bytes"` by default in every
  built-in profile): a well-formed PNG whose `IDAT` stream `deflate-rebuild`
  cannot reproduce is re-encoded into one pinned-zlib level-6 `IDAT` chunk
  with every other chunk unchanged and its decoded image data verified equal
  before decomposition (`png-unfilter` and JPEG-LS), kept only when smaller
  than the original and recorded in optional metadata record 14
  (`content_origin`). 104 PNG files under Maximum: 13,156,950 bytes instead
  of 15,316,099 (-14.1%).
- Zstandard, LZ4, and XZ stream reconstruction (`zstd-rebuild` `0x008B` on
  pinned zstd 1.6.0, `lz4-rebuild` `0x008C` on pinned lz4 1.10.0, `xz-rebuild`
  `0x008D` on pinned liblzma 5.8.4), Debian `.deb` decomposition in
  `container-split`, embedded compressed-frame detection in binary/game/package
  containers (`.pak`, ZIP methods 12/93/95, Parquet, Arrow, SquashFS, RPM),
  arbitrary-offset embedded gzip detection in `deflate-rebuild`, and opt-in
  `optimization.fidelity = "content"` canonical re-encoding for single-member
  gzip (`content_origin` kind 2) and single-frame Zstandard (`content_origin`
  kind 3) archives (D-0085).

### Changed
- Shipped Windows executables are built by clang-cl and lld-link with
  ThinLTO across first- and third-party code (D-0070; LLVM `-O3`, baseline
  x86-64, no floating-point contraction). Archives are identical to the
  MSVC build's. Creation takes up to 41% less time (FLAC audio) and
  extraction is faster on most corpora; LZMA2-bound creation is unchanged
  within its spread, and extraction of small binaries is 2-3% slower
  (0.10 s on both). The MSVC build (`win-msvc-release`) stays supported
  and tested in CI.
- Static libraries (ar archives) are split into their members, and COFF
  object files are recognized and grouped with them in a new `object`
  content group, so a library member identical to an object file is
  stored once (D-0072). On a 560 MB MSVC build tree: Maximum 34,513,209
  -> 32,212,152 bytes (7-Zip LZMA2 with a 256 MiB dictionary:
  32,428,221), Balanced 52,725,670 -> 46,643,096.
- The balanced objective (Balanced, Archive Preservation, Custom) ranks a
  candidate more than 1.10 times the size of the smallest candidate
  modeled at 20 MB/s or faster after every candidate within that bound
  (D-0074), so lz4 no longer wins at several times zstd's size on
  redundant blocks. The 560 MB build tree: 46,591,572 -> 44,914,404 bytes
  in the same time.
- Balanced (and Custom) use a zstd window as large as the block
  (`codecs.zstd.window_log=27`, D-0076) instead of the 4 MiB level 9
  picks: binaries corpus -30.2%, build tree -1.46%, sources -0.49%, logs
  +1.80%; -2.36% over the eight measured inputs, same creation and
  extraction time and extraction memory.
- Optimizer throughput, size, and lane-preference models now cover
  `deflate64`, `zopfli`, `lzfse`, and `kanzi` (levels 0-9), and `Extreme`
  sets 256 MiB match windows (`codecs.lzma2.dict_log=28`,
  `codecs.zstd.window_log=28`) to span its full solid block; `kanzi` stays
  opt-in after full-corpus measurement against `Extreme`'s `zpaq` level 5
  (D-0082).
- Archive creation schedules in-flight blocks by their actual byte footprint
  against the memory budget rather than assuming every block fills
  `solid.block_mib`, releases raw block buffers as soon as encoding finishes,
  and encodes Stage 7's full-block contenders concurrently within the thread
  and memory budgets while keeping deterministic archives byte-identical
  across thread counts (D-0083).
- Extraction and verification process entries in the order of the first block
  and offset their streams read (creating ancestor directories on demand), so
  multi-lane solid archives larger than the decoded-block cache decode each
  block once instead of re-decoding evicted blocks across lanes (D-0084).

### Security
- Index bombs (D-0064): chunk ranges are validated per range, not per
  chunk, and the reader refuses an index whose chunk references (counted
  through derived streams per use) exceed 2^28, so a few kilobytes of index
  cannot make opening, listing, or inspecting walk without end.
- Archive bombs (D-0062): extraction refuses, before writing anything, an
  archive whose declared output exceeds the destination's free space
  (`--no-space-check` turns this off) or `--max-output <MiB>`; `inspect`
  shows the content as a multiple of the archive size. Creation:
  deflate-rebuild and bzip2-rebuild count every byte they inflate against
  the decomposition budget, also for streams they do not reproduce, so a
  file of many such streams no longer makes them inflate up to the budget
  once per stream.
- Dependencies updated for published decoder defects (D-0055): Brotli
  1.2.0 -> 1.2.1 (CVE-2026-111497, out-of-bounds write in the decoder),
  Zstandard 1.5.7 -> 1.6.0, Snappy 1.2.2 -> 1.3.1, libbsc 3.3.12 -> 3.4.1.
  Archives written before decode unchanged (reference archives, and
  archives cross-verified between the old and new builds); libbsc no
  longer needs a UndefinedBehaviorSanitizer exclusion.
- XZ Utils 5.8.1 -> 5.8.4 (D-0078): fixes CVE-2026-34743 and
  GHSA-5qpq-xqfv-j9pg, neither reachable through the raw LZMA2 functions
  Packer uses; the LZMA2 decoder rejects corrupt chunks earlier. No
  encoder source changed: LZMA2 archives are byte-identical.

### Removed
- Settings `gui.show_advanced` and `gui.reduce_motion`: stored but never
  used; files that still contain them load as before.

### Fixed
- Text that is not UTF-8 in JSON reports (D-0081): `analyze --json` of a
  folder holding a ZIP file whose first member name was in a legacy code
  page ended, after the whole scan, with an internal error and no report.
  The same happened for names that are not Unicode (an unpaired surrogate
  on Windows, other bytes on POSIX) in `analyze` paths, duplicate groups,
  and `--exclude` reasons, for the archive path and writer in
  `inspect --json`, and for two `create` issue texts; these now show
  U+FFFD in place of the bytes. A `--set` value or a profile name that is
  not UTF-8 is rejected as a usage error.
- Directory trees nested about a thousand levels deep (D-0079): `create`,
  `analyze`, and the GUI's input scan walked one stack frame per level and
  ended with an access violation (found on a build tree with 992 nested
  directories). The walk keeps its pending directories on the heap; the
  order of entries, and so every archive, is unchanged.
- Identification on real files (D-0077): UTF-16 text is classified by the
  same text rules as 8-bit text (UTF-16 INF, INI, VBScript, XML), csv and
  tsv are refined like plain text, a file ending in one NUL byte can be
  text (RTF license files), markup without an XML declaration is XML, and
  HTML containing inline SVG is HTML. On 21,268 Windows system files,
  1,982 more files get their extension's format and none gets a less
  specific one. `packer formats` lists every extension of a format.
- scripts/compare-builds.py did not run (a Python syntax error in its LLVM
  bitcode magic numbers); the clang-cl build is reproducible from the same
  checkout path, and differs in RTTI names when built from another path
  (D-0075, L-031).
- Deterministic archives (D-0071): the derived archive identifier now
  covers `resources.max_memory_mib`, which decides when open blocks are
  sealed early and how large the deduplication index and delta-base pool
  are; archives that differ only by the memory limit no longer share an
  identifier.
- Running out of memory on Windows (D-0065): threads grew their stacks a
  page at a time, so a thread whose stack grew after the system or a job
  object refused more memory ended the process with a stack overflow
  (extraction under a 25 MiB cap, once in the full test tier); executables
  now commit every thread's 1 MiB stack when it starts. A decode-ahead
  thread that cannot start leaves its blocks to the extracting thread
  instead of ending the process, and a thread that cannot start elsewhere
  exits 5 ("cannot start a thread") instead of 6 (internal error).
- Phase 11 (D-0052): an empty Snappy block followed by stray data made
  Snappy compute offsets from a null pointer (undefined behavior reported by
  UBSan from a fuzz seed); such a block is refused before Snappy decodes it.
- Phase 11 (D-0052): libbsc is built in its portable mode, without the
  misaligned loads and stores UBSan reported; bsc output differs by a few
  bytes from earlier builds, and earlier archives restore as before.
- Phase 11 (D-0052): MSVC Debug executables did not link (incremental
  linking duplicated the application manifest, CVT1100); incremental
  linking is off in every configuration.
- Phase 11 (D-0052): `full.StaticLink.NoDuplicateSymbols` reported the UCRT
  header inline `gmtime_s` as a duplicate in unoptimized clang-cl builds.
- Phase 11 (D-0052): the clang-cl presets did not build (libdeflate's
  AVX-512 code with Clang 22, MSVC-only switches under `/WX`, a default
  argument Clang refuses, an STL vectorized search that rejects 16-byte
  elements).
- Phase 12 (D-0053): scripts/package.cmake could not create the zip (CMake
  rejects the ISO 8601 `--mtime` value it passed), and its zips would have
  carried each file's access and creation times and the local time zone;
  the staged files' times are fixed and the zip is written in UTC, so two
  packages of one build are identical.
- Phase 12: with relative paths, as `scripts/build.ps1 -Package` and
  docs/build.md pass them, scripts/package.cmake wrote an empty zip (its
  file list was empty and `cmake -E tar` still exited 0); it now resolves
  the paths first, and `full.Package.PortablePackageIsCompleteAndReproducible`
  packages once with absolute and once with relative paths.
- Phase 11 (D-0051): `verify` did not read the index copy, so a damaged copy
  went unreported until the index itself failed; both modes now compare the
  copy with the index and warn (exit 1) when they differ. Found by the new
  corruption sweep (`full.Corruption.EveryFlippedBitAndTruncationIsDetectedOrHarmless`).
- Phase 11: Ctrl+C, Ctrl+Break, closing the console, SIGINT, and SIGTERM
  ended the CLI immediately, which could leave a `.packer-tmp` file next to
  the output; the command is now cancelled, cleans up, and exits 5.
- Phase 10 (D-0048): closing the GUI with queued jobs wrote the job history
  once per job, each time flushed to the disk; it is written once. The GUI
  queue holds at most 1,000 jobs, and `extract`/`verify --threads` start at
  most 256 threads. The test corpus's sparse file is flushed before use, so
  its recorded layout no longer varies under load.
- Phase 10 (reliability, D-0047): when memory ran out, Brotli's encoder
  ended the process from a worker thread, which crashed (access violation)
  or hung creation; it now fails the candidate, which is reported. A block
  decoder thread that ran out of memory during extraction or verification
  terminated the process; decoding ahead now stops and the blocks are
  decoded on the extracting thread. Extraction and verification that run out
  of memory exit 5 ("out of memory") instead of reporting a failed item
  (exit 3) or a damaged archive (exit 4), and decoders refused memory by the
  system no longer call the stream corrupt.
- Phase 10 (reliability, D-0047): a directory listing that failed part way
  ended silently, leaving the rest of the directory out of the archive with
  exit 0; it is now reported ("listing incomplete", exit 1). Failed
  alternate-stream listings are reported the same way.
- Phase 10: `--codec store` kept the profile's stream transforms, so DEFLATE
  reconstruction stored inflated PNG and PDF data raw (a 31.8 MB source tree
  became a 48.9 MB archive); without a codec, stream transforms are now off.
- Phase 5: the optimizer could choose a codec for a small block whose payload
  was a few bytes smaller than the raw block while its larger descriptor made
  the archive grow. A codec must now beat the whole stored cost of storing
  raw (D-0022).
- Phase 4: `--codec` with a codec outside zstd/lzma2/brotli/lz4/deflate
  stored every block raw instead of using the codec.
- Phase 4 (security): a crafted ZPAQ block whose ZPAQL model or
  postprocessor program loops forever could hang extraction; the decoder now
  accepts only the programs the encoder writes (D-0021).
- Phase 4: `packer codecs` showed parameters as nonexistent `--codec.param`
  options; it now shows the `--set codecs.<codec>.<param>` keys.

[Unreleased]: https://github.com/mkduncan/Packer/compare/v0.2.3...HEAD
[0.2.3]: https://github.com/mkduncan/Packer/compare/v0.2.2...v0.2.3
[0.2.2]: https://github.com/mkduncan/Packer/compare/v0.2.1...v0.2.2
[0.2.1]: https://github.com/mkduncan/Packer/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/mkduncan/Packer/compare/2e66478...v0.2.0
[0.1.0]: https://github.com/mkduncan/Packer/commit/2e66478

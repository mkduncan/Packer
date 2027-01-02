# Reference archives

Permanent archives written by released versions of Packer
([docs/format/compatibility.md](../../docs/format/compatibility.md)).
Every later build must restore each of them bit-exactly:
`fast.Compat.ReferenceArchivesRestoreBitExactly` checks that each archive is
unchanged (SHA-256), passes `packer verify`, and extracts to exactly the
files (size and SHA-256) and symbolic links (target) its `MANIFEST.txt`
lists, with nothing missing and nothing extra.

| Set | Written by | Format | Archives | Contents |
|---|---|---|---|---|
| `format-1.0` | Packer 0.1.0 (MSVC 19.51, Windows x64) | 1.0 | 38 | one per codec (11), block filter (10), and stream transform (deflate-rebuild, jpeg-brunsli, container-split in a nested chain); dictionary blocks (zstd, lz4); delta coding; empty, single-file, shared-content and hard-link, and no-secondary-index structures; one deterministic archive per built-in profile (7) of a tree with text, a table, numeric samples, duplicates, JPEGs, an empty file, a deep path, and a non-ASCII name |
| `format-1.1` | Post-0.1.0 development build (Clang 22.1.3 / ThinLTO, Windows x64) | 1.1 | 53 | compact index (`compact_index`, D-0063); encrypted archives (`encryption`, D-0067); all 15 codecs including `deflate64`, `zopfli`, `lzfse`, and `kanzi`, all 10 block filters, and all 10 stream transforms (`deflate-rebuild`, `jpeg-brunsli`, `container-split`, `bcj2-x86`, `png-unfilter` JPEG-LS and median modes, `bzip2-rebuild`, `wav-flac`, `zstd-rebuild`, `lz4-rebuild`, `xz-rebuild`); `content-origin.pkra` (optional metadata record 14, D-0069); dictionary and delta blocks; structure variants; and all 7 built-in profiles (including `Balanced` 128 MiB zstd window and `Extreme` 256 MiB windows) |
| `compat-regressions` | Packer 0.1.0 (`2e66478`), Packer 0.2.0, and Packer 0.2.1 (Windows x64) | 1.0, 1.1 | 6 | compatibility regression guards written by historical binaries (a build of the untagged `0.1.0` commit `2e66478`, and released `0.2.0` and `0.2.1` binaries): 0.1.0 40 × 2 KiB level-9 multi-stream `bzip2-rebuild` v1 (`v010-bzip2-multistream.pkra`, P1-01); 0.2.0 and 0.2.1 empty-file-only compact-index archives (`v020-empty-compact.pkra`, `v021-empty-compact-20.pkra`, `v021-empty-compact-nodedup.pkra`, P1-03); 0.2.1 `xor-delta` v1 `distance=8` (`v021-xor-delta-dist8.pkra`, D-5/D-09); and 0.2.1 streamed 1 MiB `zstd --long=27` `zstd-rebuild` v2 (`v021-zstd-v2-long27.pkra`, D-01) |
| `format-1.1b` | Post-0.2.1 `win-release` CI (`6d8b0dd`, Clang 22.1.3 / ThinLTO, Windows x64) | 1.1 | 69 | complete 49/49 method coverage: all 16 codecs (adding raw `lzma`), all 16 block filters (adding `xor-delta`, `int-delta`, `bcj-ppc`, `bcj-sparc`, `bcj-ia64`, `endian-swap`), all 17 stream transforms (adding `jpeg-jxl`, `brotli-rebuild`, `snappy-rebuild`, `lzma-rebuild`, `image-filter` v2, `webp-rebuild`, `jxl-rebuild`, plus `deflate-rebuild` v2, `png-unfilter` v2, `wav-flac` v2, `xz-rebuild` v2, and `zstd-rebuild` v3); `dictionary-brotli`, `dictionary-lz4`, `dictionary-zstd`, `delta`, `content-origin`; `encrypted-multisegment.pkra` (>1 MiB stored payload spanning 2 XChaCha20-Poly1305 AEAD segments); structure variants; and all 7 built-in profiles (251 files and links) |
| `format-1.2` | Post-0.4.0 `win-release` build (Clang 22.1.3 / ThinLTO, Windows x64), before 0.5.0 | 1.2 | 4 | a recovery record (D-0096) of 1, 10, and 50 percent, and of 10 percent in an encrypted archive; the test also damages and repairs each of them |
| `format-1.1c` | Post-0.6.0 `win-release` CI build (Clang 22.1.3 / ThinLTO, Windows x64), before 0.7.0, 0.8.0, and 0.9.0 | 1.1 | 4 | the stream transforms `gif-rebuild` (D-0100) on a GIF file with two images, `base64-split` (D-0101) on a text with two runs of Base64, `column-split` (D-0103) on JSON lines of two kinds, and `wav-takx` (D-0110) on an AIFF file with 16-bit stereo samples |
| `format-1.1d` | CI build before 0.10.0 (GCC 14.2, Linux x64) | 1.1 | 27 | `kanzi` version 2 (D-0117): for each kind of content (`content` 2 to 6) a block at every level that has transforms of its own for it |

Rules:

- A set is never regenerated, and its files are never edited. A format,
  codec, or transform version that changes what is written gets a new set,
  made with `scripts/make-reference-archives.ps1 -Name <set>` (`-Recovery` for archives
  with a recovery record, `-Seeds <name>` for those of a single method) by the build
  that introduces it.
- A failing reference test is a compatibility defect in the build under
  test, never a reason to change the set. This includes a third-party
  library upgrade: an upgrade is accepted only when this test passes
  (docs/format/compatibility.md).
- Archives hold no security descriptors or owners (`--no-security`), so
  they contain no account identifiers.

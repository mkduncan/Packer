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
| `format-1.1` | Packer 0.1.0 post-release (Clang 22.1.3 / ThinLTO, Windows x64) | 1.1 | 53 | compact index (`compact_index`, D-0063); encrypted archives (`encryption`, D-0067); all 15 codecs including `deflate64`, `zopfli`, `lzfse`, and `kanzi`, all 10 block filters, and all 10 stream transforms (`deflate-rebuild`, `jpeg-brunsli`, `container-split`, `bcj2-x86`, `png-unfilter` JPEG-LS and median modes, `bzip2-rebuild`, `wav-flac`, `zstd-rebuild`, `lz4-rebuild`, `xz-rebuild`); `content-origin.pkra` (optional metadata record 14, D-0069); dictionary and delta blocks; structure variants; and all 7 built-in profiles (including `Balanced` 128 MiB zstd window and `Extreme` 256 MiB windows) |

Rules:

- A set is never regenerated, and its files are never edited. A format,
  codec, or transform version that changes what is written gets a new set,
  made with `scripts/make-reference-archives.ps1 -Name <set>` by the build
  that introduces it.
- A failing reference test is a compatibility defect in the build under
  test, never a reason to change the set. This includes a third-party
  library upgrade: an upgrade is accepted only when this test passes
  (docs/format/compatibility.md).
- Archives hold no security descriptors or owners (`--no-security`), so
  they contain no account identifiers.

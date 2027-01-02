# Packer user manual

Packer is a lossless archiver and repacker. It inspects what you
give it, undoes compression layers it can rebuild bit for bit (DEFLATE in ZIP,
PNG, and gzip across zlib, libdeflate, and Zopfli; Zstandard, LZ4, XZ, bzip2,
Brotli, Snappy framed, lzip, `.lzma`, lossless WebP, and lossless JPEG XL
streams and embedded asset containers; JPEG images via Brunsli and JPEG XL
`jBRD`; PNG and BMP/TGA/PGM/PPM rasters via MED, JPEG-LS, WebP, and JPEG XL;
PCM WAVE and AIFF/AIFC audio via FLAC; TAR, ZIP/ZIP64, CPIO, ISO 9660, `.deb`,
RPM, `.pak`, `.wad`, `.pck`, and `ar`/`.lib` packages), removes duplicated content across files and inside containers, and
picks the codec and filter pipeline that makes each solid block smallest
within your time and memory limits. Every archive it writes is read back and
checked before it is kept, and every file it extracts is checked against the
digest stored for it.

This manual covers Packer version 0.9.0 (MIT License).

## Contents

1. Getting started
2. Concepts
3. The desktop application
4. The command line
5. Profiles
6. Extracting safely
7. Limits, resources, and long jobs
8. When something goes wrong
9. Further reading

## 1. Getting started

Packer is portable: unpack the release zip anywhere and run it. Nothing is
installed, and nothing else is needed: every compression library is built
into the two executables, which load only libraries that are part of
Windows.

| File | What it is |
|---|---|
| `packer-gui.exe` | the desktop application |
| `packer.exe` | the command-line program |
| `USER-MANUAL.md` | this manual |
| `LICENSE` | MIT license for Packer |
| `THIRD_PARTY_NOTICES.txt` | licenses of the libraries Packer contains |
| `sbom.spdx.json` | software bill of materials (SPDX 2.3): each library's version, source archive, and checksum |
| `portable.txt` | keeps settings and profiles in a folder beside the executables |
| `README.md`, `CHANGELOG.md` | overview and release history |

Published release binaries are currently unsigned (no Authenticode or
notarization certificate is configured; see `docs/release.md` and
`SECURITY.md`). Check the download against the published checksum before use,
for example in PowerShell:
`Get-FileHash packer-0.9.0-windows-x64.zip -Algorithm SHA256`
(or `sha256sum packer-0.9.0-linux-x64.tar.gz` / `sha256sum -c SHA256SUMS.txt` on
Linux, `shasum -a 256 -c --ignore-missing SHA256SUMS.txt` on macOS), and compare
it with the `.sha256` file or `SHA256SUMS.txt` published next to the release
archive. macOS refuses to start a program that was downloaded with a browser and
is not notarized: after unpacking, run
`xattr -dr com.apple.quarantine <folder>` in Terminal once.

Requirements: Windows 10 or 11, 64-bit (x64, Tier 1 verified), Linux x86-64
(Tier 2, built and tested in CI on Ubuntu 24.04; `.tar.gz` bundles contain
`packer` and, in the GUI bundle, `packer-gui`), or macOS 14 or later on Apple
Silicon (Tier 3, `packer` only). Packer uses every logical
processor by default and as much memory as its profile allows.

**Where settings live.** With `portable.txt` beside the executables,
settings, profiles, the window layout, and the job history are kept in a
folder next to them. Delete `portable.txt` to keep them in your user
profile instead. `--config-dir <folder>` (both programs) chooses any folder.
Packer never opens network connections.

## 2. Concepts

- **Archive** (`.pkra`): one file holding your files, folders, links, and
  their metadata. It can be read by any later Packer version that knows its
  format version (docs/format/compatibility.md).
- **Profile**: every setting of a job in one named set (section 5). The
  built-in profiles cover the common cases; you can save your own.
- **Verification**: `verify` decodes everything and compares it with the
  stored digests (BLAKE3-256 for each file, XXH3 for each block). Creation
  verifies the new archive the same way unless you turn it off.
- **Integrity is not authenticity.** The digests catch damage such as a
  failing disk or a truncated download. They are not a signature: someone
  who changes an archive on purpose can recompute them. To trust an archive
  from someone else, compare its checksum with one you obtained from that
  person another way.
- **Encryption** (`--encrypt`, or Encrypt on the Create panel): contents,
  names, and metadata are sealed under a password, which is asked for
  again to open the archive. Choose a long password: it is the only thing
  protecting the archive, and a lost password cannot be recovered. An
  encrypted archive is never deterministic.
- **Deterministic mode** (`--deterministic`, or the Create panel option):
  identical input bytes, paths, non-timestamp/non-host-identity metadata,
  settings, and Packer version always give the exact same archive byte for
  byte, regardless of file timestamps (`mtime`, `btime`, `atime`), host
  identity (`uid`, `gid`, owner/group names, Windows security descriptors, and
  extended attributes are all omitted in deterministic mode), thread count, or
  timing (`D-0088`, `D-0090`). Without it, host metadata is stored and time
  limits may lead to different (equally correct) choices on different runs.
- **Exact restoration**: by default (`optimization.fidelity = "bytes"`),
  extraction gives back the exact same bytes, names, times, attributes,
  Windows file and directory alternate data streams, Linux user extended
  attributes, and sparse regions that were archived. Symbolic links, junctions,
  and hard links are skipped by default and restored when you pass
  `--links restore` (or enable link restoration in Settings); POSIX special
  files (FIFOs, device nodes, sockets) are archived as metadata records and
  are never created on extraction. Opt-in content fidelity
  (`--set optimization.fidelity=content`) allows non-standard PNG,
  single-member `.gz`, single-frame `.zst`, single-stream `.bz2`,
  single-stream `.xz`, single-volume ZIP/JAR/APK/OOXML/EPUB/ODF, lossless
  `.webp`, and lossless `.jxl` files to be re-encoded into smaller equivalent
  files with identical decoded content, recording the original size and digest
  on each re-encoded entry. Windows security descriptors, POSIX ownership, and
  Linux `security.`/`trusted.` extended attributes are restored only when you
  enable `--restore-security` (and POSIX setuid/setgid/sticky mode bits only
  with `--restore-special-bits`).

## 3. The desktop application

Start `packer-gui.exe`, or drop files, folders, or an archive onto it.
`packer-gui.exe archive.pkra` opens an archive; `packer-gui.exe <paths>`
starts a new archive with those paths.

The window is made of panels you can dock, tab, or float (View menu). The
layout is saved when you close the window.

| Panel | Use it to |
|---|---|
| Dashboard | see the current job, recent results, shortcuts, and quick profile estimate |
| Create archive | choose inputs, output, and profile, and optionally a password and a recovery record; start the job |
| Archive | browse an opened archive (mouse or keyboard): entries, metadata, methods, blocks, shared content; extract all or a selection; verify |
| Profiles | use, save, duplicate, rename, delete, import, export, and compare profiles |
| Algorithms | choose codecs and their parameters for the working profile |
| Transformations | switch reversible transformations (JPEG repacking, DEFLATE rebuilding, container splitting, filters) and see why one does not apply |
| Format policies | per-format rules (by extension, path, or detected type) that choose methods or exclude files; a tester shows which rule applies to a path |
| Resources | the optimizer's goal and analysis depth; time, processor, memory, and temporary-storage limits; deduplication, similarity, and nesting limits |
| Strategy planner | compare profiles and estimate the result (size range, time, confidence, candidate strategies per sample) before creating an archive |
| Monitor | live throughput, progress, and resource use of the running job |
| Jobs | the job queue and history; pause or resume the queue or a job, cancel a job; export reports; background priority |
| Benchmark | compare codecs, profiles, or features on your own files (section 4, `bench`) |
| Messages | warnings and errors of all jobs, with the affected files |
| Settings (File > Settings...) | theme, text size, default profile, extraction overwrite/link/metadata defaults, resource ceilings for every job, work folder, diagnostic log, notifications, whether exported reports include names |

Opening an encrypted archive asks for its password; the Create panel's
Encrypt option asks for the new archive's password twice and clears the
in-memory password as soon as the job finishes (retrying an encrypted creation
asks for the password again).

Keyboard shortcuts (also in the File menu): `Ctrl+O` opens an archive, `F6`
creates an archive when the Create panel is ready, and `F7` extracts all
entries from the opened archive when a destination is set. File > Add files to
the list... and File > Add folder to the list... add inputs to a new archive's
list. File > Update archive... opens a dialog where you pick an existing
archive and one or more folders or files, preview what will be added, changed,
moved, or deleted, and then confirm to update the archive in place (verifying
the new file before replacing the old one). New content is compressed with the
archive's own profile; clear that box to use the profile of the Create panel.
File > Repair archive... writes a
whole copy of a damaged archive that was created with a recovery record,
`<name>.repaired.pkra` beside it.

Help > Self-test runs the same known-answer checks as `packer selftest`;
Help > About shows the version, the build, and the license notices.

Jobs run in the background and the window stays responsive; you can drop new
files onto the window while jobs are running. Closing the window while jobs
are running or queued asks for confirmation first; confirming cancels running
jobs. Completed and cancelled jobs are kept as history records across sessions
(queued jobs from a closed session are kept as records rather than
automatically re-run on restart). A cancelled job leaves no partial archive
and no incomplete extracted file.

## 4. The command line

`packer <command> [options]`. `packer help` lists every command and option;
docs/cli.md describes them in full. Paths may contain any Unicode
characters. Results go to standard output, problems to standard error, and
`--json` prints a machine-readable report.

Common tasks:

| Task | Command |
|---|---|
| Archive a folder | `packer create photos.pkra D:\Photos` |
| Update an archive (encode only changes) | `packer update photos.pkra D:\Photos` |
| Preview an update without writing | `packer update photos.pkra D:\Photos --dry-run` |
| Smaller, slower | `packer create photos.pkra D:\Photos --profile Maximum` |
| Reproducible archive | `packer create out.pkra src --deterministic` |
| Encrypted archive | `packer create private.pkra D:\Private --encrypt` (asks for the password twice) |
| Delete files from an archive | `packer delete photos.pkra Photos/2019 "*.tmp"` |
| See what is inside | `packer list photos.pkra` |
| Find files in it | `packer list photos.pkra "*.jpg"` |
| Structure and methods | `packer inspect photos.pkra` |
| Check an archive | `packer verify photos.pkra` |
| Archive that can be repaired later | `packer create photos.pkra D:\Photos --recovery 3%` |
| Repair a damaged archive | `packer repair photos.pkra` (writes `photos.repaired.pkra`; needs a recovery record) |
| Rescue what is left without a record | `packer salvage photos.pkra --output D:\Rescued` |
| Extract everything | `packer extract photos.pkra --output D:\Restore` |
| Extract some entries | `packer extract photos.pkra Photos/2024 --output D:\Restore` |
| Extract files by pattern | `packer extract photos.pkra "*.jpg" --output D:\Restore` |
| Continue an interrupted extraction | `packer extract photos.pkra --output D:\Restore --existing resume` |
| Estimate before archiving | `packer analyze D:\Photos --profile Quick --profile Maximum` |
| Benchmark on your files | `packer bench D:\Sample --compare-profile Balanced --compare-profile Maximum` |
| Check this computer | `packer selftest` |

Exit codes are stable: 0 success, 1 success with warnings, 2 usage error,
3 input or archive error, 4 verification failure, 5 resource limit or
cancelled, 6 internal error. Ctrl+C cancels cleanly (exit 5).

`--background` runs any command at low priority. `--no-names` with `--json`
removes file and folder names from a report you want to share.

`packer update` writes a new archive from the old one without decoding
unchanged blocks, verifies the new archive in full, and only then replaces
the old file. To keep repeatedly updated archives compact, it re-encodes
blocks over 25% dead, drops the deadest blocks whenever whole-archive dead
bytes exceed 3%, and joins small solid blocks from earlier updates. A changed
file refers to what it still holds of its last version, so that a small change
costs few bytes. New content is compressed with the built-in profile that the archive was
made with; an archive that names none (from 0.6.0 or earlier, or made with
changed settings) gets Balanced, unless `--profile` is given.

After an update, bytes of a deleted file or of an old version can still sit in a
block that holds other files too. `packer delete` and `packer update
--purge-deleted` pack such blocks anew, so that the new archive holds none of
them. Two things stay all the same: what a file you keep has in common with a
deleted one, and the bytes of the old archive on the disk until something else
takes their place. No program can promise to erase those; an archive that may
have to lose content one day is best encrypted from the start.

`packer extract`, `list`, and `delete` take paths as `list` prints them and
patterns: `"*.txt"` is every text file in any folder, `"docs/**"` everything
below `docs`. Put patterns in quotation marks. `packer list` also shows what
each file takes in the archive; files that share a block share its bytes.

## 5. Profiles

| Profile | Choose it when |
|---|---|
| Quick | speed matters most: one fast codec (zstd), no search for a better one |
| Balanced (default) | everyday use: adaptive choices, deduplication, efficient codecs |
| Maximum | size matters more than time: transformations, dictionaries, high levels |
| Extreme | smallest size within generous time and memory budgets: every codec, also the slow ones |
| Archive Preservation | long-term storage: only stable, publicly specified formats with independent decoders |
| Fast Extraction | archives read often: fast decoding, short dependency chains |
| Custom | a starting point where every feature can be configured |

LZMA, Brotli, and Kanzi have settings for kinds of content, such as text,
programs, tables of numbers, and fonts. Packer sets them for each part of an
archive by what it holds, and `--explain` and `inspect` name what it set. A value
of your own is used for everything: `--set codecs.lzma2.pb=0`. Brotli has a mode for
text as well, which changes nothing in this version of it: it finds text by
itself.

Change any setting for one job with `--set key=value` (CLI) or in the
Algorithms, Transformations, Resources, and Strategy planner panels (GUI),
then save it as your own profile. `packer profiles show Balanced` prints a
profile; `packer profiles diff Balanced Maximum` shows how two differ.
docs/profiles.md lists every setting.

## 6. Extracting safely

Archives from other people are untrusted input. Packer:

- never writes outside the destination folder: absolute paths, `..`, and
  links that point elsewhere are refused;
- refuses names Windows cannot represent safely, or maps them with
  `--names map`; reports names that differ only in letter case
  (`--collisions rename` renames them);
- skips symbolic links, junctions, and hard links by default and creates them
  as recorded only with `--links restore`; special files (FIFOs, device nodes,
  sockets) are never created on extraction;
- never replaces an existing file unless you choose `--existing overwrite`
  (or `skip`, or `resume`);
- writes each file under a temporary name and renames it only when it is
  complete and its digest matches, so a final name never holds a damaged or
  partial file;
- checks declared sizes and memory needs before decoding, within
  `--memory-limit`;
- refuses, before writing anything, an archive that would write more than
  the destination has free (a small archive can declare any size by
  repeating references to the same data), or more than `--max-output`
  (GUI: "Check free space first").

`--dry-run` checks everything (decoders, memory, names, conflicts, free
space) without writing, and prints how many bytes the extraction would
write. Extract into a folder other users cannot write to.

## 7. Limits, resources, and long jobs

Profiles set time, memory, processor, and temporary-storage budgets
(Resources panel, or `--set` keys in docs/profiles.md); `--threads`
overrides the thread count. Dictionary training is **on by default** in all
built-in profiles (`--set dictionaries.enabled=false` turns it off). When
memory runs out:
- An optional candidate (an optimizer codec or filter trial, a
  dictionary/delta gain or cost estimate, a compressibility/filter probe, or
  an optional stream transform) is skipped; Packer writes the archive with
  another candidate, prints a one-line warning naming what was skipped and
  the active memory cap, lists it in `--json` (`skipped_candidates`) and
  `--explain` (`skipped candidates:`), and exits 1.
- A codec you chose explicitly (`--codec`, the GUI's single-codec selector,
  or a `codec:` format rule, including Zopfli) stores that block uncompressed,
  prints a one-line warning naming the codec and the active memory cap, lists
  it in `--json` and `--explain`, and exits 1.
- Required allocations (dictionary training, input/block buffers, extraction,
  and verification) stop cleanly with exit 5 without leaving an archive or
  temporary files.

If a candidate codec sample fails for a reason other than memory, Packer warns
with the codec error, records it in the block decision, falls back to another
candidate (or stores the block uncompressed), and exits 1.

Packer never stores data it has not verified. When a configured
`resources.max_memory_mib` limit, an OS process memory cap, or a Linux
container cgroup limit (`memory.max` / `memory.limit_in_bytes`) is active,
Packer automatically scales down solid block size and each codec's window,
dictionary, model memory, or block size to fit before running candidates, so
archives stay close to their uncapped size; in a container, the cgroup limit
becomes the default cap and any memory warning names it (`(cgroup)`). When many
blocks skip the same method, warnings and `--explain` (above 20 entries) print
one line per skipped method with a count and the first block, while `--json`
`skipped_candidates` lists every skip. If memory still runs out, the fallback
rules above apply. `packer analyze` estimates size and time before you commit
to a long job.

## 8. When something goes wrong

| Symptom | What it means and what to do |
|---|---|
| "primary index unusable ...; using the secondary copy" | the archive's index was damaged and its copy was used; extract or re-create the archive soon |
| "the index copy differs from the index" | one of the archive's two index copies is damaged (reported by `verify`); the archive still restores; make a new copy |
| "the recovery record is damaged" | the archive itself is whole (reported by `verify`), but less damage can be repaired later; `repair` writes a copy with a whole record |
| Exit 3 | a file could not be read or written, or the archive is damaged or not a Packer archive; the message names the file |
| Exit 4 | content does not match its digest: the archive is damaged; files that do match are still extracted with `--continue-on-error`. If it was created with `--recovery`, `packer repair` can restore the archive |
| Exit 5 | cancelled, out of memory, or a limit was reached; raise the limit or use a lighter profile |
| A `*.packer-tmp` file is left | a Packer process was killed; the next `create` or `update` of that archive or `extract` into that folder removes it |
| "... is not available in this build" | the archive was made by a build with more codecs (extended or experimental distribution); open it with such a build |

`packer selftest` (or Help > Self-test) checks that this copy of Packer
decodes known data correctly on this computer.

## 9. Further reading

- docs/cli.md: every command and option
- docs/profiles.md: every profile setting
- docs/threat-model.md: what Packer protects against, and what it does not
- docs/known-limitations.md: features not implemented or not verified
- docs/format/format-v1.md: the archive format
- docs/benchmarks.md: measured results against other archivers

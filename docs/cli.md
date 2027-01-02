# Command-line interface

The CLI (`packer`, `packer.exe`) uses the same engine library as the GUI.
Results go to standard output, diagnostics to standard error. The CLI prompts
only for a password when creating (`--encrypt`) or opening an encrypted archive
while standard input is an interactive console and `--password-stdin` is not
given (the prompt is written to the console / standard error with echo
disabled); it never prompts for confirmations or other input, and never emits
color or progress animation when its output is not a terminal. Options accept
`--name value` or `--name=value`, `-h` is an alias for `--help`, `--` ends
option parsing so positional paths starting with `-` can be passed, invoking
bare `packer` with no command prints usage and exits 2, and passing an option
that the chosen command does not accept exits 2. Arguments and paths are
handled as Unicode on every platform; on Windows the UTF-16 command line is
converted losslessly (names containing unpaired surrogates survive).

`--background`, accepted by every command, lowers the process's processor,
I/O, and memory priority before any work (Windows background processing
mode; elsewhere nice 10), so a long job leaves the machine usable; if the
system refuses, a warning is printed and the command runs at normal
priority. The GUI's equivalent is "Background priority" in the Jobs panel
(`queue.background_priority`), which lowers its jobs' threads while the
window keeps normal priority.

`--no-names` with `--json` (`create`, `update`, `analyze`, `extract`, `verify`,
`bench`) prints the report without the job's file and folder names, for
sharing it: each name becomes `<name 1>`, `<name 2>`, ... (the same name
keeps its number wherever it appears, messages included), each other
single-quoted name in a message becomes `'<name>'`, and each other absolute
path `<path>`. Sizes, counts, methods, and times are kept. The GUI's
equivalent is "Include file and folder names" under Settings > Exported
reports (`reports.include_file_names`), which applies to reports exported
from the Jobs, Extract, and Benchmark panels. Neither the CLI nor the GUI
opens network connections; reports and logs leave the computer only when
you copy them (docs/threat-model.md).

**Integrity is not authenticity.** The digests in an archive (BLAKE3-256
per file, XXH3 per block and structure) are not keyed: they detect
accidental damage, such as a bad disk or an incomplete copy, but anyone who
modifies an archive on purpose can recompute them. `verify` passing means
the archive is intact as written, not that it came from whom you think.
Check an archive received from someone else against a signature or a digest
obtained from that person through another channel. An encrypted archive
(`--encrypt`) is authenticated: without the password it can be neither
read nor changed undetected, though anyone who has the password can write
a different archive under it.

## Exit codes

These values are stable across releases.

| Code | Meaning |
|---:|---|
| 0 | success |
| 1 | success with warnings (for example a damaged primary index recovered from its copy, an archive that needs methods this build lacks, profile warnings, an optional candidate/estimate/transform skipped or a user-chosen codec stored uncompressed after running out of memory, or a codec sample that failed for a non-OOM reason and fell back to another candidate or uncompressed) |
| 2 | usage error: invalid command line, invalid/unknown/newer-versioned profile or configuration |
| 3 | input or archive error: missing file, I/O failure, corrupt or unsupported archive |
| 4 | verification failure: decoded data or digest mismatch |
| 5 | resource limit reached, or operation cancelled |
| 6 | internal error |

Ctrl+C, Ctrl+Break, closing the console window, and (on Linux and macOS)
SIGINT or SIGTERM cancel the running command: it stops at its next safe
point, removes its temporary files, and exits 5. An interrupted `create`
leaves no archive and keeps an existing archive at the output path; an
interrupted `extract` keeps the files it had finished and removes the one in
progress. When the console is closed, the system ends the process about 5 s
later whether or not the command has finished cleaning up.

A process that is killed (Task Manager, `taskkill /f`, SIGKILL, power loss)
runs no cleanup, but a final name still only ever holds a complete file. Its
temporary files (`<name>.<12 hex digits>.packer-tmp`) stay next to their
outputs until the next `create` or `update` of the same archive, or the next
`extract` into the same folders, removes them; each is reported (`note: removed
the temporary file ...`; JSON `leftovers` with `removed: true`). One that a
running Packer process is still writing is kept and reported as a warning
(exit 1).

## Commands

| Command | Status | Description |
|---|---|---|
| `inspect <archive> [--json] [--tree] [--entry PATH]` | available | structure, methods, how many blocks of a method were packed with which setting for their content (`settings` in `--json`, docs/optimizer.md), required capabilities, compatibility, and the deepest chain of derived streams; decodes no content. `--entry PATH` (an archive path as `list` prints it) reports one entry instead: its content's BLAKE3-256, its streams and transforms, each block it reads (stages, its bytes there, and the block's archive bytes attributed to it: a block's stored size divided among its chunks by length and a chunk's share divided among the references to it), shared chunks, entries stored as the same stream or sharing chunks (at most 20 listed), and its metadata; exit 3 when no entry has that path. `--tree` lists, for every file stored through stream transforms, its decomposition: each stream with its part path (`2/1` = first part of the second part), transform or `stored`, and size (`decompositions` in `--json`; at most 4,096 streams per file). A `Deduplication:` line counts references beyond the first to each chunk and stream with the bytes not stored again (`deduplication` in `--json`); a `Dependencies:` line counts the streams blocks depend on (shared dictionaries and delta bases), their bytes, and the blocks reading them (`dependencies` in `--json`: `blocks`, `streams`, `stream_bytes`); the `Content:` line gives the content as a multiple of the archive's size (`expansion` in `--json`; D-0062) |
| `codecs [--json]` | available | block codecs and filters with parameter names, ranges, defaults; the default "by content" leaves a value to what a block holds |
| `transforms [--json]` | available | stream transformations (precompression), including unavailable ones and why |
| `formats [--json]` | available | every file format identification can report (D-0073): key, category, how it is recognized (`detector`: hand-written detector with structural checks; `signature`: content signature from the signature database; `refinement`: a signature that names a container or text format found by a detector more exactly; `text by extension`: text, JSON, or XML content whose extension names the format), description, and extensions; the listing is docs/formats.md |
| `capabilities` | available | complete capability registry as JSON |
| `profiles [list] [--json]` | available | built-in and user profiles |
| `profiles show <name\|file>` | available | profile as JSON |
| `profiles validate <name\|file> [--json]` | available | validation against this build's registry |
| `profiles export <name\|file> <file> [--overwrite]` | available | write a profile file |
| `profiles import <file> [--overwrite]` | available | add to the user profile directory |
| `profiles diff <a> <b> [--json]` | available | settings that differ between two profiles, by key path (`absent` when a key exists on one side only) |
| `profiles rename <name> <new name>` | available | rename a user profile and its file; built-in names are refused |
| `profiles delete <name>` | available | delete a user profile's file; built-in profiles cannot be deleted |
| `version [--json]` | available | version and build information (also `--version`, `-V`) |
| `notices` | available | the license text of every library the executables link (D-0043): the same text as THIRD_PARTY_NOTICES.txt beside the executables and the GUI About view |
| `help [command]` | available | general usage, or help for one command (also `<command> --help`) |
| `create <archive> <input>...` | available | build an archive; options below |
| `update <archive> <input>...` | available | write a new archive from the old one, encoding only what changed; options below |
| `delete <archive> <entry>...` | available | write a new archive without the named entries, of which it holds no byte; options below |
| `extract <archive> [entry...]` | available | restore everything or the named entries (and their contents); [names and patterns](#names-and-patterns), options below |
| `list <archive> [entry...] [--exclude <glob>] [--literal] [--json]` | available | every entry or the named ones ([names and patterns](#names-and-patterns)) with type, size, packed share, method, and time, and a line with the totals. `packed share` (`packed_bytes` in `--json`) is what the file takes in the archive: a block is divided among the files in it by their bytes there, and what several files share among those files; so the shares of all entries, and the bytes that the last line names as read by no entry, add up to the bytes of the blocks. JSON adds BLAKE3 digests, link targets, alternate streams, sparse ranges |
| `verify <archive> [--structure] [--threads <n>] [--json]` | available | full: decode every block and check every digest (`--threads`: decoding ahead as for `extract`); `--structure`: index, block headers, and payload checksums without decoding, and for each damaged block the entries whose content it holds or that read it through a dependent block (one problem per entry, at most 1,000; `affected_entries` in `--json` counts all). Both modes also compare the index copy with the index, and a recovery record with its checksums, and warn (exit 1) when one is damaged (`recovery_warning` in `--json`) |
| `repair <archive> [--output <file>] [--overwrite] [--dry-run] [--threads <n>] [--json]` | available | write a whole copy of a damaged archive that was created with `--recovery`; the damaged file is only read, and an encrypted archive needs no password (D-0096); options below |
| `salvage <archive> [--output <dir>] [--overwrite] [--links <skip\|restore>] [--dry-run] [--no-space-check] [--memory-limit <MiB>] [--index-limit <MiB>] [--chunk-ref-limit <n>] [--kdf-memory-limit <MiB>] [--max-output <MiB>] [--password-stdin] [--json]` | available | best-effort recovery from a damaged `.pkra` archive: walks for `PKBL` block headers, verifies header and payload XXH3-64 checksums, recovers the index (primary copy, secondary copy, one merged from two copies with zeroed holes in different places, or one found by a `PKIX` scan), and extracts every file whose blocks and dependencies survive the way `extract --names map --collisions rename --continue-on-error` does: same digest checks, times and attributes, link policy, and output limits. A file that only loses an alternate data stream is restored without it, with a warning. Lists every lost file with its damaged block IDs. Only the first 100,000 damaged block headers are listed, and records whose checksum fails are read up to four times the size of the file in total; a warning says when one of these limits was reached. When no index can be recovered, writes verified intact block payloads, up to `--max-output` (decoding self-framing `store`, `zstd`, and `bzip2` payloads matching `raw_size`, otherwise writing `.pkbl-payload`) to `_salvaged_blocks/` (format 1.1 stores filenames, chunk offsets, codec parameters, and file BLAKE3 digests only in the index). Exit 0 if fully intact with primary index, 1 on partial recovery or warnings, 3 if unreadable or nothing recoverable, 5 on cancellation or when the restored files would exceed `--max-output` or the free space |
| `analyze <input>...` | available | classify inputs and estimate archives for one or more profiles without writing one; options below |
| `rules <path>... [--profile <p>] [--set ...] [--json]` | available | the format-rule tester (see [docs/profiles.md](profiles.md)): for each path, taken as its path in the archive (as typed when relative, else its file name), every matching rule in evaluation order with whether it applies or which rule overrides it, then the outcome: archived or excluded, the method, nested processing, the solid group, and the lane. Existing files are read (first 64 KiB) to detect their type for `type:` and `mime:` rules; directories and paths that do not exist are tested with name, path, and directory rules. Inherited rules (`format_rules_from`) name their profile. `--json`: `items[]` with `matches[]` (`rule`, `pattern`, `action`, `priority`, `aspect`, `applies`, `overridden_by`, `inherited_from`), `excluded`, `method`, `depth_limit`, `solid_group`, `lane`, `detected` |
| `bench <input>... [--profile <p>] [--set <k>=<v>]... [--threads <n>] [--codec <key[:param=value]...>]... [--compare-profile <p>]... [--ablate <features>\|all] [--repeat <n>] [--sort ...] [--csv <file>] [--work-dir <dir>] [--deterministic] [--json [--settings]]` | available | integrated benchmark (see [docs/benchmarks.md](benchmarks.md); D-0042): each candidate archives the same inputs through the complete creation pipeline (post-write verification off), the archive is extracted with every digest verified, and the first run's extraction is compared with the inputs byte for byte; `--repeat` runs (default 3, at most 20) give mean, minimum, maximum, and standard deviation of the times. Candidates: `--codec` (one codec alone on the base profile's block layout, with filters, stream transforms, deduplication, dictionaries, delta coding, and format rules choosing a method off; parameters by name, e.g. `zstd:level=19`; default: every available codec), `--compare-profile` (a complete profile), `--ablate` (the base profile as reference and once without each of deduplication, dictionaries, deltas, filters, transforms, solid; features the base has off are noted). Columns: archive size, ratio, overhead (archive minus block payloads), compression and extraction time and MiB/s, peak memory (process resident-set growth sampled every 2 ms), round trip. Records the processor, logical processors, memory, OS, build, and every library version; `--json` adds per-run values, CPU use, temporary storage, chosen methods (`--settings`: each candidate's complete profile). Exit 4 when a round trip fails, 1 when a candidate could not run or the profile had warnings |
| `selftest [--json]` | available | known-answer and round-trip checks on this machine: BLAKE3 and XXH3 published digests; every compiled codec decodes its embedded known-answer vector (src/engine/selftest_vectors.inc, never regenerated, so later builds prove they still decode old payloads); every available stream transform decodes its known-answer vectors (src/engine/selftest_transform_vectors.inc: stored parameters and parts rebuild the original exactly, older method versions included, and the forward transform derives the current version's vector again); every codec and filter round-trips six inputs at default parameters and the extremes of its first parameter; every available transformation is reversed; a small archive is created, verified, and extracted. Unavailable methods are listed as skipped with the reason. Exit 0 when every check passes, 4 otherwise |

### create

| Option | Meaning |
|---|---|
| `--profile <name\|file>` | profile (default `Balanced`) |
| `--codec <key> [--level <n>]` | use only this codec, without block filters, for general data (`store` for none, which also turns stream transforms off: their parts would be stored expanded; keys from `packer codecs`); `--level` sets its first parameter, the others keep the profile's values |
| `--set <key>=<value>` | override a profile key by its JSON path (repeatable), e.g. `--set codecs.zstd.window_log=27`, `--set codecs.ppmd.enabled=true`, `--set solid.block_mib=64`; a key the profile does not have is a usage error |
| `--threads <n>` | worker threads (default: profile, then all logical processors) |
| `--exclude <glob>` | skip items whose name matches (repeatable); each is listed with the profile's `exclude` rules under "excluded" in the report (`excluded` in `--json`: `path`, `rule`, `directory`); an excluded directory is listed once and nothing below it is read |
| `--deterministic` | byte-identical output for identical input bytes, paths, non-timestamp/non-host-identity metadata, settings, and effective memory limit, independent of filesystem timestamps, host identity (uid/gid/owner/group, Windows security descriptors, and extended attributes are omitted), thread count, and timing (`D-0088`, `D-0090`). When an active memory limit (`resources.max_memory_mib`, an OS process memory cap, or a Linux container cgroup limit) fits codec parameters or solid block sizes (`D-0092`), archive bytes differ from an uncapped run and remain byte-identical across runs under the same effective memory limit |
| `--encrypt` | encrypt contents, names, metadata, and index with Argon2id + XChaCha20-Poly1305; password typed twice on the console without echo, or read from stdin with `--password-stdin` |
| `--recovery <n>%` | add a recovery record, from which `repair` restores the archive while no more than n percent of it are damaged and a third of the record's checksums is left ([details](#recovery-record-and-repair); whole numbers from 1 to 50; default: none). It adds n percent to the size and about 0.6 percent for checksums, and at least 16 KiB. The report states its size (`recovery_bytes` in `--json`) |
| `--on-unreadable skip\|abort` | unreadable inputs are skipped and reported (default) or abort the job |
| `--no-security`, `--no-alt-streams`, `--atime` | metadata capture switches: by default Windows captures timestamps (`mtime`, `btime`), file attributes, file & directory alternate data streams, sparse ranges, and security descriptors; POSIX captures timestamps (`mtime`, `btime` where supported), mode, `uid`/`gid`/owner/group, sparse ranges, and (on Linux) extended attributes. `--no-security` disables Windows security descriptors, POSIX ownership, and Linux extended attributes; `--no-alt-streams` skips Windows ADS; `--atime` opts into access-time capture |
| `--no-verify` | skip the post-write verification pass (blocks are always verified before they are written) |
| `--explain` | print each block's decision record: content, entropy, every candidate with its stage, sample and stored sizes, the setting chosen for the content (`setting` in `--json`, such as `text: lc 4, pb 0`), and the reason for the choice, after one line per stream transform attempt (`transform <method> on <item>[ part <path>] (depth <n>): <note>`) and any `skipped candidates:` entries skipped on out-of-memory (always included in `--json` under `decisions`, `transforms`, and `skipped_candidates`) |
| `--overwrite` | replace an existing archive (otherwise refused before any work, exit 3) |
| `--progress`, `--quiet` | progress as a line per second also when the output is not a terminal / no progress |

**On a terminal** every command that reads or writes an archive shows one line that
moves: the step, the per cent, the megabytes read, the time gone, and about how long
the rest should take. The per cent are those of the time once that is known, and of
the bytes before. `create` and `update` estimate the time from the methods they try,
corrected by how long the first blocks took on this computer, and count the check of
the written archive. The estimate changes nothing in the archive (since 0.9.0, D-0109).

The summary includes `deduplication (<strategy>): N repeated chunks (B bytes),
M shared streams (B bytes)` when deduplication is on (`deduplication` in
`--json`: `strategy`, `duplicate_chunks`, `duplicate_chunk_bytes`,
`shared_streams`, `shared_stream_bytes`, `index_full`). The strategy names
the chunking, the average chunk size, the scope, and, when every enabled
codec matches far back, the distance within a block below which repeats
are left to the codec (docs/optimizer.md "Deduplication").

The summary includes `dictionaries: N trained, M stored (B bytes), read by K
blocks` when a lane trained a shared dictionary (`dictionaries` in `--json`:
`trained`, `stored`, `stored_bytes`, `blocks_using`, and `notes`, one per
lane: stored or not, with the estimated savings, the dictionary's cost, and
the training time; docs/optimizer.md "Shared dictionaries"). Turn them off
with `--set dictionaries.enabled=false`; `dictionaries.size_kib` and
`dictionaries.training_effort` tune them.

With `deduplication.similarity_detection` on, the summary includes `deltas:
N similar streams, M delta-coded (B bytes), K read their base` (`deltas` in
`--json`: `similar`, `stored`, `stored_bytes`, `blocks_using`, and `notes`:
the threshold and depth, the quick test's estimated savings, streams left to
the codec or stored as usual, blocks sealed early, bases dropped;
docs/optimizer.md "Similarity detection and delta coding"). Tune it with
`deduplication.similarity_threshold` and `deduplication.max_delta_depth`.

The summary includes `transforms: <method> applied to N of M streams` when a
stream transform was tried (docs/optimizer.md "Stream transforms"); `--json`
lists every attempt under `transforms` with `item`, `part`, `depth`,
`method`, `applied`, and `note` (D-0033: parts are decomposed again, so one
file can have attempts at several depths). Turn a transform off with
`--set transforms.<key>=false`; limit the descent with
`--set resources.max_nesting_depth=<n>`. When opt-in
`optimization.fidelity=content` re-encodes a PNG, single-member `.gz`,
single-frame `.zst`, single-stream `.bz2`, single-stream `.xz`, single-volume
ZIP/JAR/OOXML/EPUB/ODF archive, lossless `.webp`, or lossless `.jxl` file
(D-0069, D-0085, D-0086, D-0087), the summary prints `re-encoded:
N files (content fidelity)` (`reencoded_files` in `--json`), and `inspect
--entry` displays the `re-encoded` provenance record (original size and
BLAKE3-256 digest). `.xz` files are re-encoded only with
`transforms.xz-rebuild=true`, which only Extreme sets by itself (D-0111).

Each solid block's representation is chosen by the adaptive optimizer
(docs/optimizer.md) among the codecs the profile enables, under the
profile's objective and resource limits; `--codec` restricts the choice to
one codec. Blocks that do not shrink are stored raw. A missed best-effort
target ratio is a warning (exit 1); a required one fails the job before the
archive is written (exit 5).

### update

`update <archive> <input>...` writes a new archive from the old one, copying
blocks whose files did not change without decoding them, and encoding only
what was added, changed, left in a block with more than a quarter dead bytes,
needed to keep whole-archive dead bytes within 3%, or joined from small blocks
left by earlier updates. The new archive is written to a temporary file,
verified in full before renaming, and then moved onto `<archive>` (there is no
`--no-verify`).

A changed file refers to what it still holds of its last version, and the rest
is packed with that version as a dictionary, so that a line added to a large
file costs a few hundred bytes (since 0.9.0, D-0105). What the new version reads
counts as used. Quick and Fast Extraction do not cut files into pieces, and pack
a changed file whole.

| Option | Meaning |
|---|---|
| `--profile <name\|file>` | profile for newly encoded blocks (default: the archive's own, see below) |
| `--codec <key> [--level <n>]` | use one codec for newly encoded blocks (`store` for none) |
| `--set <key>=<value>` | override a key of that profile for newly encoded blocks (repeatable) |
| `--threads <n>` | worker threads (default: profile, then all logical processors) |
| `--exclude <glob>` | skip matching input names (repeatable) |
| `--check-content` | compare BLAKE3-256 digests instead of file size and modification time |
| `--keep-deleted` | keep archive entries whose paths are gone from the input folders |
| `--purge-deleted` | leave no byte of deleted files and of old versions in the archive (see below); not with `--keep-deleted` |
| `--dry-run` | report what would be added, changed, moved, deleted, or kept without writing |
| `--encrypt` | encrypt an unencrypted archive (an already-encrypted archive stays encrypted and is re-sealed under a fresh identifier, salt, and data key) |
| `--recovery <n>%` | override the recovery record percentage (`0` to remove, or whole numbers `1` to `50`; omitted keeps the old archive's percentage) |
| `--on-unreadable skip\|abort` | unreadable input files keep their old archived version with a warning and exit 1 (default), or abort before writing (`abort`) |
| `--no-security`, `--no-alt-streams`, `--atime` | metadata capture switches (as for `create`) |
| `--memory-limit <MiB>`, `--index-limit <MiB>`, `--chunk-ref-limit <n>`, `--kdf-memory-limit <MiB>` | reader limits when opening the old archive |
| `--explain` | print the optimizer's decision record for each newly encoded block |

Untouched top-level folders in the archive stay intact and are named in the
summary (`untouched_roots` in `--json`). Moves and renames are detected among
new and missing files of the same size and reuse their old blocks. When more
than half of the archive's bytes are new, `update` rebuilds the whole
archive fresh.

**The archive's profile.** Since 0.7.0 an archive names the built-in profile
that it was made with, and `update` compresses new content with it. The report
says `profile: Maximum, the archive's`, and `--json` has
`profile_from_archive`. An archive names no profile when 0.6.0 or an earlier
version wrote it, or when its settings are not those of a built-in profile
(`--set`, `--codec`, a changed profile from a file). `update` then uses
`Balanced`, says so in a note, and leaves the archive without a name.
`--profile` overrides all of this, and the archive names that profile from then
on. An update with `--set` or `--codec` takes the name away. Threads, memory
limits and verification settings do not count as changes.

**Files that cannot be read.** A file that is in the archive under the same
name keeps its archived version. A file that was renamed since the last update
and cannot be read now is not recognized, so `update` drops nothing that it
may be: every archived file that is gone from the folder, has the same size,
and was not found elsewhere stays in the archive under its old name. When a
folder that is new, or had files in it at the last update, cannot be listed,
every archived file that is gone stays. A warning names what could not be read
and what was kept, and the exit code is 1; `--dry-run` reports the same. When
something else has taken the old place, or the file can no longer be read
after planning, `update` stops with exit code 3 and leaves the archive as it
was. Not recognized is a file that was renamed, changed in size, and is
unreadable, all since the last update, and one that was moved into a folder
that was empty then and cannot be listed now: its archived version is deleted
unless `--keep-deleted` is given.

**Deleted files and kept blocks.** When a file is deleted or changed and its
solid block stays within the per-block (25%) and whole-archive (3%) dead-byte
limits, that block is copied as it is; the deleted file disappears from the
archive index, but its bytes can still sit inside the kept block. The old
version of a changed file can stay as well. `--purge-deleted` packs every such
block anew without them, and so takes longer; for single files there is
[`delete`](#delete).

**Refused inputs.** `update` refuses deterministic archives (created with
`create --deterministic`; exit 2, use `create`), damaged archives (exit 3,
use `repair` or `salvage` first), missing inputs (exit 3), and an empty input
folder when the archive is not empty (exit 2). Exit codes otherwise follow
`create` (`0` success, `1` warnings, `2` usage, `3` input/archive error, `4`
verification failure, `5` resource limit or cancelled, `6` internal error).

### delete

`delete <archive> <entry>...` writes a new archive without the named entries and
everything below them ([names and patterns](#names-and-patterns)), verifies it in
full, and moves it onto the old one. The input folders are not needed. A folder
stays as long as something in it does, as with `--exclude`.

| Option | Meaning |
|---|---|
| `--exclude <glob>`, `--literal` | as for `extract` |
| `--dry-run` | list what would go without writing |
| `--profile`, `--codec`, `--level`, `--set`, `--threads` | as for `update`, for the blocks that are packed anew |
| `--recovery <n>%` | as for `update` |
| `--memory-limit <MiB>`, `--index-limit <MiB>`, `--chunk-ref-limit <n>`, `--kdf-memory-limit <MiB>` | reader limits when opening the old archive |
| `--explain` | print the optimizer's decision record for each newly encoded block |

**What is gone.** No block, dictionary, delta base, part of a transformed file,
name, or metadata record of the new archive holds a byte that only deleted
entries had. A block that holds one is packed anew without it; every other block
is copied as it is. The index and the recovery record are written anew, and an
encrypted archive gets a fresh key.

**What stays:**

- Content that an entry you keep has too: a copy of the file, or a passage that
  both contain.
- The bytes of the old archive on the disk. The file is replaced, not
  overwritten: until the system uses the space again, they can be read with
  special tools, and longer on a solid-state disk, in a snapshot, or in a backup.
  No program can promise to erase them. If this matters, the old archive should
  have been encrypted.
- What the size of the new archive says about what is gone.

An archive made with `--deterministic` can lose entries. It then has an
identifier of its own and can no longer be made again byte for byte.

### Names and patterns

`extract`, `list`, and `delete` take the same names. One means an entry and
everything below it, and one that means nothing is an error (exit 3).

| Written | Means |
|---|---|
| `docs/readme.txt` | the entry with exactly this path, as `list` prints it |
| `*.txt` | without a slash: the entries of this name in any folder |
| `docs/*.txt` | with a slash: the path from the top, folder by folder |
| `docs/**` | everything in `docs`; `**` stands for any number of folders |
| `**/test/*.c` | the C files in every folder named `test` |

`*` stands for any characters of a name and `?` for one. Upper and lower case of
A to Z are the same in patterns, not in names. Put a pattern in quotation marks,
or a Unix shell replaces it with files of the current folder. `--exclude`
(repeatable) leaves out what matches it, with everything below; it is always a
pattern, as for `create`. `--literal` takes `*` and `?` as characters of the
names, for entries that are called so.

### analyze

`analyze <input>...` scans the inputs, classifies every file from bounded
reads (at most 128 KiB per file), and estimates the archive for each
`--profile` given, so that configurations can be compared before an
expensive job. It writes nothing.

| Option | Meaning |
|---|---|
| `--profile <name\|file>` | profile to estimate; repeat to compare several (default `Balanced`) |
| `--sample-mib <n>` | bytes the optimizer compresses per profile to measure (default 32; `0` uses format heuristics only) |
| `--files` | list every file's classification (format, category, confidence, entropy, evidence in `--json`) |
| `--explain` | print the optimizer's decision record for each sample block |
| `--codec`, `--level`, `--set`, `--threads`, `--exclude`, `--no-security`, `--no-alt-streams`, `--atime` | as for `create`, applied to every profile |
| `--json`, `--progress`, `--quiet` | common options |

The report lists formats by bytes (entropy, compressibility, recommended
transformations with their availability), the file-size distribution,
potential duplicate groups (identical content for files up to 128 KiB,
otherwise identical size, first and last 64 KiB), and per profile:

- archive size: expected value and range, with a confidence (`high`,
  `medium`, `low`) and the basis of the figure. Each content lane gets a
  share of the sample budget; a lane that fits is compressed block by block
  exactly as `create` would (the range is then exact apart from the
  compressed index, which is modeled from the same entries); otherwise
  evenly spaced sample blocks are compressed by the real optimizer and the
  range is the ratio +/- 2 standard errors (finite-population corrected, at
  least 2%), widened 10% downward when sample blocks are smaller than the
  profile's solid blocks. Lanes without samples use format heuristics
  (+/-50%, confidence `low`);
- compression time: measured on the samples on this machine, scaled to full
  blocks by the static throughput model of the optimizer's stages, run on as
  many blocks at once as `create` would, and at least the slowest block or
  the input reading time (per-file cost and read speed measured during the
  analysis), plus post-write verification when enabled;
- extraction time: modeled from the chosen methods' decode speed
  (single-threaded; storage write speed not included);
- peak memory (modeled as `create` allocates), temporary storage (the
  upper size estimate), the largest decoder memory per block;
- feasibility of `optimization.target_archive_ratio`: likely, uncertain, or
  unlikely by current evidence.

Estimates are never guarantees (`"guarantee": false` in JSON). Unreadable
inputs are reported as warnings (exit 1), as `create` would skip them.

### extract

| Option | Meaning |
|---|---|
| `--output <dir>` | destination (default: current directory) |
| `--exclude <glob>`, `--literal` | see [names and patterns](#names-and-patterns) |
| `--existing fail\|skip\|overwrite\|resume`, `--overwrite` | existing destination files (default `fail`: the item fails, exit 3; `skip` reports a warning, exit 1; `resume` continues an interrupted extraction: a regular file whose size and BLAKE3 digest match the entry is kept and still gets its metadata and alternate streams, anything else is replaced; the archive that is being read is never replaced; files are renamed into place only once complete, so a kept file is never a partial one) |
| `--names reject\|map` | names the destination cannot hold safely (`..`, device names, reserved characters, trailing dot/space); `map` renames and reports each change |
| `--collisions reject\|rename` | entries whose names are equal on this file system |
| `--links skip\|restore` | symbolic links, junctions, and hard links are skipped by default (`skip`) and created as recorded with `restore`; special files (FIFOs, device nodes, sockets) are recorded in the index on POSIX and are never created on extraction (always skipped and reported) |
| `--restore-security`, `--restore-special-bits` | opt-in privileged metadata: `--restore-security` restores Windows security descriptors, POSIX `lchown` ownership, and Linux `security.` / `trusted.` extended attributes (ordinary `user.` Linux xattrs are restored by default); `--restore-special-bits` preserves POSIX setuid/setgid/sticky mode bits (cleared by default) |
| `--no-timestamps`, `--no-attributes`, `--no-alt-streams` | metadata restore switches (`--no-alt-streams` skips both file and directory ADS on Windows) |
| `--continue-on-error` | continue past per-item failures (default: stop at the first) |
| `--dry-run` | check decoders, memory, names, conflicts, and the free space and output limit; write nothing; prints the bytes the extraction would write |
| `--sync` | flush each file to the device before renaming it into place (D-0018) |
| `--memory-limit <MiB>` | per-block decode memory limit; checked for every block before anything is written (exit 5) |
| `--index-limit <MiB>` | maximum decoded index body size in MiB (default 1024; also accepted by `verify`, `list`, `inspect`; exit 5 on limit exceeded) |
| `--chunk-ref-limit <n>` | maximum expanded chunk references validated when opening an index (default 268435456 / `2^28`; also accepted by `verify`, `list`, `inspect`; exit 5 on limit exceeded) |
| `--kdf-memory-limit <MiB>` | maximum Argon2id KDF memory in MiB permitted when opening an encrypted archive (default 1024; also accepted by `verify`, `list`, `inspect`; exit 5 on limit exceeded) |
| `--max-output <MiB>` | refuse, before anything is written (exit 5), an extraction that would write more than this: the declared sizes of the selected files and their alternate streams, and of hard links written as copies, without the files `--existing skip` or `resume` keeps (D-0062) |
| `--no-space-check` | do not refuse an extraction whose declared sizes exceed the destination volume's free space (checked by default, exit 5; D-0062), for example on a compressed or deduplicating volume |
| `--threads <n>` | threads decoding blocks ahead of the files being written (D-0046; default: one per logical processor, at most 256 are started; `1`: decode on the writing thread); with more than one, up to four threads also write files of at most 1 MiB when there are 20 or more (D-0093); blocks decoded ahead and not yet written hold at most 512 MiB of decode memory, one block at a time when a block needs more. Results, messages, and exit codes do not depend on it |
| `--items` | list every selected item with its outcome (D-0045): `restored`, `restored with differences` (written, with a reported difference: metadata or an alternate stream not restored, a renamed or escaped name, a hard link written as a copy, sparse layout not restored), `skipped` (left out by the existing-file, link, or special-file policy), `failed`, `not reached` (the extraction stopped first) |

The summary counts the selected items by outcome (and prints `re-encoded: N
files` when content-fidelity entries are restored). `--json` prints the
archive, destination, counts (`files`, of which `resumed` were kept by
`resume` and `reencoded` carry content-origin provenance; `directories`,
`links`, `hardlinks`, `alt_streams`, `bytes_written`, `planned_bytes` (what
the run declared it would write), `blocks_decoded`, `skipped`), `failures`
and `warnings` (path, message, skipped), `outcomes` (items per outcome: `restored`,
`restored_with_differences`, `skipped`, `failed`, `not_reached`), and
`items` (`entry`, `path`, `type`, `outcome`, and the `notes` from the
failures and warnings about it): the items not restored exactly as
recorded, or every selected item with `--items` (`items_complete`). The
GUI saves the same report for every job (as it does `create`, `verify`,
`analyze`, and `selftest` reports); its extraction report export lists
every item.

Exit codes for `extract`: 0 all restored; 1 restored with warnings (skips,
renamed names, metadata that could not be applied); 3 archive could not be
opened (missing file, corrupt header/index, wrong password, unsupported
feature/method) or at least one item failed; 4 a content/chunk/stream digest
mismatch or block payload corruption during decoding; 5 memory/index/KDF/output
limit reached, or cancelled. For `verify`: 3 when the archive cannot be opened
(missing file, corrupt header/index, wrong password, or missing required
method/feature), 4 for any block-payload, decoding, or content digest
integrity problem. Core contract cases are exercised by
`full.RoundTrip.CliContract`.

Common options: `--json`, `--no-names`, `--config-dir <dir>` (overrides the
per-user configuration directory or portable mode), `--overwrite`,
`--progress`, `--quiet`, `--background`, `--password-stdin`.

Profiles are resolved in this order: built-in profile name (case-insensitive,
spaces or hyphens), file path, user profile name in
`<config-dir>/profiles/`. The GUI stores profiles in the same directory, so
profiles created in the GUI are usable from the CLI.

Passwords are never accepted as command-line arguments or read from
configuration files.

### Recovery record and repair

```
packer create photos.pkra D:\Photos --recovery 3%
packer repair photos.pkra
```

`create --recovery` adds parity for the finished archive. `repair` compares
every sector (4096 bytes) with its checksum, computes the damaged ones, and
writes the archive as it was created, byte for byte, to a new file. It can do so
under two conditions. No more sectors of the archive and of its parity may be
damaged than the record has parity sectors: 3% of the archive with
`--recovery 3%`. And of the record's sectors with checksums, which lie in two
groups before and behind the parity, a third must be left. No single run of
damage within the first limit can break the second, and random damage hardly
ever does. `repair --dry-run` shows what is damaged. An archive with more than
64 MiB of parity (about 2 GiB at 3%) is divided into parts of equal size, and
both conditions hold for each part. Not repaired: bytes inserted or removed in
the middle of the file. For that, and for an archive without a record, there is
`salvage`, which restores the files that are intact.

What a record costs: with `--recovery 3%`, creating an archive of 1 GiB that
does not compress took 21% to 25% more processor time in ten runs of 0.6.0,
each on another machine of GitHub (run `52416316437`). The share is smaller
for data that compresses, because compression then takes longer and the archive
is smaller. The time that passed was between 8% longer and 12% shorter: there
the disk decides. The archive grew by 3.6%, which is the parity and the
checksums of the sectors.

| Option of `repair` | Meaning |
|---|---|
| `--output <file>` | the repaired archive (default: `<name>.repaired.pkra` beside the damaged one); never the damaged file itself |
| `--overwrite` | replace an existing output (otherwise refused before any work, exit 3) |
| `--dry-run` | report the damage and whether it can be repaired; write nothing |
| `--threads <n>` | threads that compare and compute (default: all logical processors) |

Exit codes: 0 repaired, or nothing to repair; 1 a dry run found damage that can
be repaired; 3 the archive has no readable recovery record, or a file could not
be read or written; 4 more is damaged than the record can repair (nothing is
written). `--json` gives `damaged`, `repairable`, `reason`, `output`,
`data_sectors`, `repairable_sectors`, and the damaged sectors by kind
(`damaged_data_sectors`, `damaged_parity_sectors`, `damaged_checksum_sectors`).

### Encrypted archives

`create --encrypt` seals the contents, names, metadata, and index of the
new archive with XChaCha20-Poly1305 under a key derived from a password
with Argon2id (3 passes, 256 MiB; format-v1.md section 4.3, D-0067). The
password is typed twice on the console without echo. Scripts give it on
the first line of standard input with `--password-stdin` (UTF-8, at most
1024 bytes, a trailing CR LF or LF removed), typed once:

```
packer create private.pkra D:\Private --encrypt
Get-Content key.txt | packer create private.pkra D:\Private --encrypt --password-stdin
```

`extract`, `list`, `verify`, `inspect`, `update`, and `delete` ask for the password when the
archive is encrypted, or read it from standard input with
`--password-stdin`. When `update` updates an encrypted archive, it opens each
copied block and re-seals it under a fresh archive identifier, salt, and data
key while keeping the original Argon2id cost parameters so no nonce is ever
reused. A wrong password exits 3 and writes nothing. A missing
password (standard input is not a console and `--password-stdin` is not
given), an empty one, two entries that differ, `--encrypt` with
`--deterministic` (an encrypted archive's key and salt are random), and
`--password-stdin` on `create` without `--encrypt` exit 2. The creation
report gives the bytes encryption adds (the 128-byte key record and 16
bytes per started MiB of each block and index copy), already part of the
archive size; `inspect` shows the same. There is no way to recover a lost
password.

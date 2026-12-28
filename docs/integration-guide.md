# Developer integration guide

How to use Packer from other programs and how to extend it. Three ways to
integrate, from loosest to tightest:

1. run the `packer` CLI and read its JSON reports (any language, separate
   process);
2. link the engine library `packer_engine` into a C++23 program;
3. read or write `.pkra` archives with an independent implementation of
   the published format (docs/format/format-v1.md, docs/format/methods.md).

## 1. The CLI as an interface

The CLI is a stable contract (docs/cli.md lists every command and option):

- **Exit codes:** 0 success, 1 success with warnings, 2 usage or
  configuration error, 3 input or archive error, 4 verification failure,
  5 resource limit or cancelled, 6 internal error.
- **Reports:** `--json` prints one JSON document on standard output for
  `create`, `update`, `extract`, `verify`, `list`, `inspect`, `analyze`, `bench`,
  `selftest`, `profiles show`/`diff`, `codecs`, `transforms`, and
  `version`; `capabilities` always prints JSON. Diagnostics go to standard
  error. `--no-names` replaces file and folder names in a report with
  `<name N>` placeholders.
- **Configuration:** `--profile <name|file.json>` selects a profile,
  `--set key=value` overrides one setting (keys in docs/profiles.md),
  `--config-dir <dir>` isolates user profiles and settings from the
  current user's. The CLI prompts only for a password when creating
  (`--encrypt`) or opening an encrypted archive while standard input is an
  interactive console and `--password-stdin` is absent (writing to the console
  / standard error without echo); it never prompts for confirmations.
- **Cancellation:** Ctrl+C, Ctrl+Break, and termination signals cancel the
  job cleanly (exit 5, no partial output). `--background` lowers priority.
- **Paths:** Unicode on every platform; archive paths in reports use `/`.

The tests `full.Cli.*` and `full.RoundTrip.CliContract` exercise this
contract on every full run.

## 2. The engine library

`packer_engine` (src/CMakeLists.txt) is a static library containing the
whole archival engine: format reader and writer, codecs, transforms,
analysis, optimizer, deduplication, profiles, and the jobs. The CLI and the
GUI are thin layers over it, and it never depends on the GUI framework. It
links the third-party libraries privately; a program using it links
`packer_engine` only.

Headers are included relative to src/ (`#include "engine/create.hpp"`).
Namespaces: `packer` (errors, registry), `packer::engine` (jobs and
reports), `packer::config` (profiles and settings), `packer::archive`
(format structures), `packer::fs` (file system).

### Errors

Every operation that can fail returns `packer::Result<T>`
(`std::expected<T, packer::Error>`) or `packer::Status`; nothing throws
across the library boundary for expected failures. `Error::code` is an
`ErrorCode` (src/core/error.hpp) and `Error::message` is a sentence for the
user. src/cli/cli.cpp, `exit_for`, shows how codes map to the CLI's exit
codes.

### Jobs

| Function (src/engine/) | Does |
|---|---|
| `create_archive(CreateOptions, Progress&, std::stop_token)` | scan, analyze, encode, verify each block, write, commit atomically, re-verify |
| `update_archive(UpdateOptions, Progress&, std::stop_token)` | open an existing archive, copy intact blocks without decoding, encode changed/new/re-encoded files, verify in full, and replace atomically |
| `verify_archive(path, VerifyOptions, Progress&, std::stop_token)` | decode every block and check every digest (or the structure only) |
| `extract_archive(ExtractOptions, Progress&, std::stop_token)` | restore all or selected entries with the safety policies of docs/threat-model.md |
| `repair_archive(RepairOptions, Progress&, std::stop_token)` | write a whole copy of a damaged archive that has a recovery record (`CreateOptions::recovery_percent`); damage beyond the record is reported in `RepairReport::unrepairable`, not as an error |
| `analyze_inputs(...)`, `run_benchmark(...)`, `run_selftest(...)`, `summarize(ArchiveReader)` | the `analyze`, `bench`, `selftest`, and `inspect` commands (see analyze.hpp, bench.hpp, selftest.hpp, inspect.hpp) |

A job runs on the calling thread and starts its own worker threads.
`CreateOptions::threads` bounds creation workers (0 = profile
`resources.max_threads`, then all logical processors, capped at 256).
`ExtractOptions::threads` and `VerifyOptions::threads` have no profile setting
and bound read-ahead block-decoding workers directly (0 = all logical
processors, capped at 256; 1 = decode on the calling thread). Give each job
its own `Progress`: its atomic counters, phase,
and current item can be read from any thread while the job runs (the GUI's
Monitor panel does this), and `pause_requested` pauses the job at its next
safe point. To cancel, pass a `std::stop_token` and request a stop from its
source; the job then returns `ErrorCode::cancelled` and leaves no partial
archive and no file under a final name. Reports (`CreateReport`,
`ExtractReport`, `VerifyReport`) carry every count, warning, and per-item
outcome; src/engine/report_json.hpp turns each into the same JSON the CLI
prints.

Profiles: `config::find_builtin("Balanced")` returns a built-in profile;
`config::parse_profile(json)` reads one from text (with issues listed per
key), `config::validate_profile` checks one, and the fields of
`config::Profile` can be changed directly before a job.

### Example

tests/tools/integration_example.cpp creates an archive of a folder, verifies
it, extracts it with the default safety policies, and compares the result.
It is built and run as `fast.Integration.EngineExampleRoundTrips`, so it
always matches the current API. The core of it:

```cpp
engine::CreateOptions create;
create.inputs = {work / "input"};
create.output = work / "example.pkra";
create.profile = *config::find_builtin("Balanced");
create.deterministic = true;
engine::Progress create_progress;
const Result<engine::CreateReport> created = engine::create_archive(create, create_progress);
if (!created) { /* created.error().code, created.error().message */ }

engine::Progress verify_progress;
const Result<engine::VerifyReport> verified =
    engine::verify_archive(create.output, engine::VerifyOptions{}, verify_progress);
if (!verified || !verified->ok()) { /* handle verification failure */ }

engine::ExtractOptions extract;
extract.archive = create.output;
extract.destination = work / "out";
engine::Progress extract_progress;
const Result<engine::ExtractReport> extracted = engine::extract_archive(extract, extract_progress);
bool ok = extracted && extracted->ok();
```

### Building against it

Add a target to this CMake project (as tests/CMakeLists.txt does for the
example) and link `packer_engine`; the presets then build it with the same
static runtime, hardening, and warning settings as Packer itself. Using
Packer as a subdirectory of another CMake project, or as an installed
package, is not provided: the project does not export targets, and its
dependency mechanism expects to be the top-level project.

## 3. Extending Packer

### A codec

1. Reserve a permanent identifier in src/registry/method_ids.hpp and the
   table in docs/format/format-v1.md. Identifiers are never reused; the
   ranges are listed at the top of method_ids.hpp (experimental methods use
   0x4000-0x7FFF).
2. Add the library: a `packer_dep(...)` entry in dependencies/manifest.cmake
   (version, URL, SHA-256, SPDX license, purpose) and a build recipe in
   cmake/deps/<name>.cmake that compiles the upstream sources unmodified
   into a static target. The notices and SBOM are generated from the
   manifest. Check the license against docs/dependency-audit.md and record
   the library there and in docs/dependency-vulnerabilities.md.
3. Implement `packer::BlockMethod` (src/registry/method.hpp) in
   src/codecs/<name>.cpp: `info()` describes the method, its parameters
   (`ParamSpec`), tier, license, and decoder properties; `encode` and
   `decode` work on whole blocks; `decode` must check every declared size
   against the exact output size it is given, and `decode_memory` must
   report what the decoder will allocate. Declare it in
   src/codecs/codecs.hpp and register it in src/registry/registry.cpp
   (`add_block`).
4. Add a known-answer vector for it to src/engine/selftest_vectors.inc:
   `selftest` fails for a codec without one, and the vector proves later
   builds still decode today's payloads.
5. Nothing else needs listing: the registry feeds the codec tests
   (`fast.Codecs/EveryCodec.*`: capabilities, boundary sizes, parameter
   extremes, determinism), the `codec` fuzz target, the optimizer, the
   profile keys `codecs.<key>.<param>`, `packer codecs`, and the GUI's
   Algorithms panel. Add tests for the codec's own edge cases in
   tests/unit/test_codecs.cpp, and add its key to the `foreach(codec ...)`
   list of corpus round trips (`full.RoundTrip.Codec.<key>`) in
   tests/CMakeLists.txt.
6. Document it in docs/format/methods.md (bitstream reference and
   parameter encoding), docs/profiles.md, CHANGELOG.md, and the decision
   log, and regenerate the reference archives only by adding new ones
   (scripts/make-reference-archives.ps1); existing ones never change.

### A stream transform (precompression or repacking)

Implement `packer::StreamTransform` (src/registry/method.hpp): `forward`
returns the parts to store and the reconstruction parameters, or nothing
when the input is not suitable; `inverse` must reproduce the original bytes
exactly, and the engine verifies that before it stores the transformed form
([docs/format/methods.md](format/methods.md)). A transform that depends on a particular encoder's exact
output is a pinned encoder ([docs/format/compatibility.md](format/compatibility.md), as zlib is for DEFLATE): its
library version is part of the method. Register it with `add_transform`,
add a known-answer vector to selftest_transform_vectors.inc, extend the
`transform` fuzz target's inputs (fuzz/transform_input.hpp), and add the
transform's switch to the profile schema and the GUI's Transformations
panel (src/gui/model.cpp).

### Format detection, profiles, and the GUI

- Format identification lives in src/analysis/identify.cpp (signatures plus
  structural validators); every new detector gets seeds in
  fuzz/identify_samples.hpp.
- A new profile setting is added to `config::Profile`, its JSON reading,
  writing, and validation in src/config/profile.cpp (with a schema-version
  migration when it changes meaning), docs/profiles.md, and the GUI panel
  that edits it. Every capability must be reachable from
  the GUI as well as the CLI ([docs/feature-coverage-matrix.md](feature-coverage-matrix.md)).
- The GUI's state lives in src/gui/model.cpp (tested without a window by
  `fast.GuiModel.*`); src/gui/views.cpp only draws it.

### Tests

Tests are CTest labels: `fast` on every change, `full` before a phase is
complete (docs/build.md). Unit tests are GoogleTest files in tests/unit/;
CLI and round-trip tests are CMake scripts in tests/cli/ and
tests/roundtrip/. A test is never disabled without a recorded reason.

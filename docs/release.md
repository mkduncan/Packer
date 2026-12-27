# Release procedure

How a Packer release is prepared, checked, packaged, and (once signing
credentials are supplied) signed. Packer is distributed under the MIT License
(`LICENSE`), and releases are published from the GitHub repository once the
checklist below passes.

## Versioning

Packer uses semantic versioning: `project(... VERSION x.y.z)` in
CMakeLists.txt is the single source, shown by `packer version` and the About
view and used in the package name. The archive format is versioned
separately (docs/format/compatibility.md): a format change never depends on
the application version. At a release, the `[Unreleased]` section of
CHANGELOG.md becomes `[x.y.z] - <date>`.

## Release checklist (Tier 1, Windows x64)

1. **Dependencies.** Review docs/dependency-vulnerabilities.md: no relevant
   advisory may be open against a shipped library.
2. **Clean checkout.** `pwsh -NoProfile -File scripts/clean-checkout-verify.ps1`
   clones the revision into a new directory and runs configure, build, the
   full tier, and static-link verification there.
3. **Sanitizers and fuzzing.** `ctest --preset win-asan-full`,
   `ctest --preset win-clangcl-ubsan-full`, and
   `pwsh -NoProfile -File scripts/fuzz.ps1 -SecondsPerTarget 300`
   (docs/build.md, "Other verification builds").
4. **Optional C++26 check.** `cmake --preset win-release-cxx26`, build, and
   `ctest --preset win-release-cxx26-full`.
5. **Package.** `pwsh scripts/build.ps1 -Preset win-release -Tier full -Verify -Package`
   (add `-Sign` once signing is enabled, below). The result is
   `dist/packer-<version>-windows-x64.zip` and its `.sha256` file; contents
   in docs/build.md, "Packaging", and D-0053.
6. **Record and tag.** Update `CHANGELOG.md`, `docs/decision-log.md` for any
   release-time decision, and `docs/reports/`; verify `scripts/check-docs-counts.py --check`;
   push an annotated tag (`vX.Y.Z`) matching `CMakeLists.txt` `VERSION`.

## Automated GitHub Release workflow

`.github/workflows/release.yml` runs on version tags (`v*`, or manual
`workflow_dispatch` for dry-run packaging):

1. **Tag validation & CI gate:** confirms the tag matches `project(Packer VERSION x.y.z)`
   in `CMakeLists.txt` and has a matching dated `## [x.y.z] - YYYY-MM-DD` section in
   `CHANGELOG.md` matching the UTC tag date, verifies that the latest completed push
   `.github/workflows/ci.yml` run on the exact commit succeeded with every expected job
   present and green (checked by `scripts/check-ci-jobs.py`; no missing, failed,
   skipped, or cancelled job), and requires passing `fuzz.yml` and `bench.yml` runs on
   that exact commit plus complete notes verified by `scripts/check-release-gate.py`.
   The release workflow does not re-run `ci.yml` via `workflow_call`.
2. **Windows x64 (Tier 1):** builds `win-release` (`clang-cl` + ThinLTO), runs
   the full test tier (`ctest --preset win-release-full`), runs static-link and
   hardening verification, and packages `packer-<version>-windows-x64.zip` +
   `.sha256` + SPDX 2.3 SBOM (`sbom-windows-x64.spdx.json`).
3. **Linux x86-64 (Tier 2):** builds `linux-gui` (`Ubuntu 24.04`, GCC 14) and
   `linux-musl-static` (musl `-static-pie`, avoiding static glibc linkage), runs
   both full test tiers (`linux-gui-full`, `linux-musl-static-full`) plus
   `scripts/verify-static.sh` and `scripts/verify-hardening.sh`, and packages
   `packer-<version>-linux-x64.tar.gz` and
   `packer-<version>-linux-x64-static.tar.gz` with `.sha256` files and
   SPDX 2.3 SBOMs (`sbom-linux-x64.spdx.json`, `sbom-linux-x64-static.spdx.json`).
4. **macOS on Apple Silicon (Tier 3, CLI only):** builds `macos-release` on
   `macos-15` for macOS 14 and later, runs the full test tier and
   `scripts/verify-static.sh`, packages `packer-<version>-macos-arm64.tar.gz` with
   its `.sha256` file and SBOM (`sbom-macos-arm64.spdx.json`), and installs the
   package with the README's own commands. The program carries the linker's ad-hoc
   signature and is not notarized.
5. **Archives across platforms:** the packaged macOS program writes archives at
   Balanced and Maximum; the packaged Windows, Linux and static Linux programs
   verify and extract them, and every file's BLAKE3 must be equal
   (`scripts/smoke-package.py --exchange-out` and `--exchange-in`).
6. **Damaged archives:** each packaged command-line program damages an archive
   and rescues its files with `salvage`, then damages as many sectors of an
   archive with a recovery record as it can repair, and `repair` must write it as
   it was. The packaged desktop programs repair a damaged archive as well.
7. **Release publication & provenance:** emits GitHub build-provenance
   attestations (`actions/attest-build-provenance`), creates the GitHub Release
   as a draft with notes extracted from `CHANGELOG.md`, uploads all release
   bundles, `.sha256` files, standalone `THIRD_PARTY_NOTICES.txt`, per-platform
   SPDX 2.3 SBOMs, and combined `SHA256SUMS.txt`, verifies the uploaded asset
   set, and then promotes the draft release to published.

## Reproducibility

Release builds avoid embedded absolute paths and timestamps:
`/pathmap` (MSVC) or `-ffile-prefix-map` (Clang) replaces the source and build
directories, `/Brepro` replaces time stamps with content hashes, and the
package's file times, time zone, SBOM revision, and SBOM creation time are
fixed (the creation time is the commit time). Two packages of one build are
identical (`full.Package.PortablePackageIsCompleteAndReproducible`).

Checking two builds of one revision:

```powershell
python scripts/compare-builds.py build/win-release <other-clone>/build/win-release
```

compares every object (code and data; debug records, which hold each
object's own path, are ignored; ThinLTO bitcode objects as whole files),
then the executables, and reports any build or source path found in them.
Build both trees from the same checkout path: the clang-cl build embeds a
hash of each source file's absolute path in the names of types in
anonymous namespaces (L-031). Results for a pre-0.1.0 build (2026-11-29, D-0075): two clean
`win-release` builds in one directory, 779 of 779 shipped objects and 68
of 68 test objects identical, and both executables identical; two clones
in different directories differ in every bitcode object and in 2,119
bytes of each executable, all in those type names, the debug directory,
and the checksum. The MSVC build (`win-msvc-release`) does not depend on
the path but differs in a few objects by a register move MSVC 19.51.36263
chooses at random (D-0054). Neither executable contains a build path.
These are the documented remaining reproducibility differences ([L-031](known-limitations.md#l-031)).

## Code signing (prepared, disabled)

`scripts/sign.ps1` signs `packer.exe` and `packer-gui.exe` with Authenticode
(SHA-256 digest, RFC 3161 time stamp) and verifies each signature with
`signtool verify /pa`. It runs only with `-Enable` and credentials from the
environment, never from the repository:

| Variable | Meaning |
|---|---|
| `PACKER_SIGN_CERT_SHA1` | thumbprint of a code-signing certificate in a Windows certificate store (for example on a hardware token), or |
| `PACKER_SIGN_PFX`, `PACKER_SIGN_PFX_PASSWORD` | a PFX file and its password |
| `PACKER_SIGN_TIMESTAMP_URL` | the time-stamping service the certificate's issuer specifies |

Without `-Enable` the script reports that signing is disabled and exits 0;
with `-Enable` and missing credentials it exits 1; `-DryRun` prints the
signtool commands with the password hidden. `scripts/build.ps1 -Sign` runs
it after the build and before packaging, so the package holds the signed
executables.

In CI (.github/workflows/ci.yml) the signing steps run only when the
repository variable `PACKER_SIGNING_ENABLED` is `true`; the PFX comes from the
secret `PACKER_SIGN_PFX_BASE64` (base64), its password from
`PACKER_SIGN_PFX_PASSWORD`, and the time-stamping service from the variable
`PACKER_SIGN_TIMESTAMP_URL`. None of these is set, so CI builds are unsigned.

A signature contains a time stamp, so signed executables of two builds always
differ; reproducibility is checked on the unsigned build outputs.

**macOS (Tier 3, CLI/engine verified in gating `macos-15` CI; GUI out of scope):** a signed macOS release would need a Developer ID
certificate, the hardened runtime (`codesign --options runtime`), and
notarization (`notarytool`), all with maintainer-supplied credentials. Until then the
macOS package is published without notarization (`L-002`), and the README says how to
start it.

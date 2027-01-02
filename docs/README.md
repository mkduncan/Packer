# Packer Documentation

Complete user, format, developer, security, and verification documentation for **Packer**.

## Getting Started & Usage

- [User Manual](user-manual.md) — Portable installation, concepts, GUI walkthrough, CLI workflows, profiles, safe extraction, and troubleshooting.
- [CLI Reference](cli.md) — Every command, option, JSON output schema, and exit code.
- [Profiles](profiles.md) — Built-in profiles (`Quick`, `Balanced`, `Maximum`, `Extreme`, `Archive Preservation`, `Fast Extraction`, `Custom`), JSON schema v7, and format policy rules.
- [Supported Formats](formats.md) — Full catalog of the 1,980 file formats recognized by content identification (about 94 select format-specific processing).

## Compression Engine & Benchmarks

- [Adaptive Optimizer](optimizer.md) — Ten-stage per-block selection pipeline, objectives, resource budgets, deduplication, shared dictionaries, and delta coding.
- [Benchmarks](benchmarks.md) — Three-round comparisons against 7-Zip, Zstandard, XZ, Brotli, and bzip2 across five scripted corpora plus the public Silesia corpus, alongside feature ablation tables.

## Archive Format Specification

- [Archive Format v1 (`format-1.0` to `format-1.2`)](format/format-v1.md) — Byte-level `.pkra` container layout, compact index, encryption envelope, metadata records, and recovery record.
- [Compression & Transform Methods](format/methods.md) — Permanent method IDs, bitstream specifications, parameter schemas, and decode-memory rules for all 16 codecs, 16 block filters, and 21 stream transforms.
- [Compatibility & Reference Archives](format/compatibility.md) — Forward/backward compatibility policy and the 201 permanent reference archives (`38` `format-1.0`, `53` `format-1.1`, `6` `compat-regressions`, `69` `format-1.1b`, `4` `format-1.1c`, `27` `format-1.1d`, `4` `format-1.2`).

## Building, Extending & Releasing

- [Build & Packaging Guide](build.md) — Toolchains, CMake presets, test tiers, sanitizers, fuzzing, coverage, offline builds, and deterministic zip/tar.gz packaging.
- [Developer Integration Guide](integration-guide.md) — Linking `packer_engine`, adding codecs or transforms, and extending the registry.
- [Release Procedure](release.md) — Versioning, release checklist, tag-triggered GitHub release workflow, reproducibility notes, and Authenticode signing.
- [Architecture Decision Log](decision-log.md) — Engineering decisions (`D-0001` onward), measured trade-offs, and rejected alternatives.
- [Known Limitations](known-limitations.md) — Documented limitations, platform support tiers, and fallbacks.
- [Feature Coverage Matrix](feature-coverage-matrix.md) — Traceability from acceptance criteria to code, tests, and evidence.
- [Conformance Ledger](CONFORMANCE.md) — Per-item audit conformance ledger (Part A and Appendices 1–7).
- [Verification Record](VERIFICATION.md) — Recorded clean-tree CI and local verification runs, revert checks, and owner decisions.
- [Experiments Log](EXPERIMENTS.md) — Negative experiment results with archived benchmark reports.

## Security & Verification Reports

- [Threat Model](threat-model.md) — Untrusted archive controls, extraction safety, archive-bomb protection, encryption, and offline guarantees.
- [Dependency Audit](dependency-audit.md) — License and static-link audit of all 30 pinned third-party libraries (29 shipped + 1 test-only).
- [Dependency Vulnerabilities](dependency-vulnerabilities.md) — Advisory tracking and pinned update workflow.
- [Security Assessment Report](reports/security-assessment.md) — Fuzzing, ASan, UBSan, leak checks, static analysis, and corruption-sweep evidence.
- [Static-Link & Hardening Report](reports/static-link.md) — PE DLL import allowlist and exploit mitigation verification.
- [Code Coverage Report](reports/coverage.md) — Clang source-based line, function, region, and branch coverage across `src/`.
- [CTest Suite Counts](reports/test-counts.md) — Generated headline `win-release` CTest counts.

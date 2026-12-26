# Contributing to Packer

Contributions are welcome. Packer prioritizes **bit-exact lossless restoration by default**, **static third-party linkage**, **zero compiler warnings**, and **fail-closed handling of untrusted archives**.

## Development Setup

See [docs/build.md](docs/build.md) for full toolchain prerequisites and CMake presets.

On Windows x64 (Visual Studio 2022 17.10+ or 2026 with C++ and LLVM/clang-cl tools, CMake 3.28+, Ninja):

```powershell
# Configure, build, run the fast test tier, and verify static linkage
pwsh scripts/build.ps1 -Preset win-release -Tier fast -Verify

# Run the full test tier and build the portable release zip
pwsh scripts/build.ps1 -Preset win-release -Tier full -Verify -Package
```

All 29 third-party dependencies (28 shipped plus test-only GoogleTest) are pinned by SHA-256 in [dependencies/manifest.cmake](dependencies/manifest.cmake) and cached under `.deps/dl/`.

## Engineering Standards

- **Zero warnings**: first-party code builds with `/W4 /WX` (MSVC / clang-cl) and `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` (GCC / Clang).
- **Formatting**: follow [.clang-format](.clang-format) and [.editorconfig](.editorconfig) using pinned **`clang-format` 22.1.3** (`pwsh -NoProfile -File scripts/check-format.ps1`, or `-Fix` to apply; install via Visual Studio LLVM 22.1.3 or `python -m pip install clang-format==22.1.3`). Bulk reformat commits are listed in [.git-blame-ignore-revs](.git-blame-ignore-revs); configure local blame with `git config blame.ignoreRevsFile .git-blame-ignore-revs`.
- **Static linkage**: do not add dynamic runtime dependencies or unpinned libraries. Run `scripts/verify-static.ps1` and `scripts/verify-hardening.ps1` after changing dependencies or build flags.
- **Bit-exact defaults**: any new codec, block filter, or stream transform must verify its inverse against the original bytes before committing to an archive, register permanent method IDs in [docs/format/methods.md](docs/format/methods.md), and add known-answer vectors to `packer selftest`.
- **Format compatibility**: never modify `tests/reference-archives/format-1.0` or `format-1.1` archives or existing known-answer vectors; every change must continue to pass `fast.Compat.ReferenceArchivesRestoreBitExactly`.

## Testing & Verification

On Windows, run bare `cmake`/`ctest` commands from a Visual Studio developer environment (`scripts\msvc-env.cmd`); `scripts/build.ps1`, `scripts/fuzz.ps1`, `scripts/cross-config.ps1`, and `scripts/clean-checkout-verify.ps1` load it automatically.

| Check | Command |
|---|---|
| Fast unit & smoke tests | `ctest --preset win-release-fast` |
| Full test suite (CLI, corpus, fuzz replay, static-link, packaging) | `ctest --preset win-release-full` |
| Built-in self-test | `build/win-release/src/packer.exe selftest` |
| Cross-compiler determinism (Clang vs MSVC) | `pwsh scripts/cross-config.ps1 -BuildA build/win-release -BuildB build/win-msvc-release -Inputs tests/data,docs,src` |
| AddressSanitizer / UBSan | `pwsh scripts/build.ps1 -Preset win-asan -Tier full` / `win-clangcl-ubsan` |
| Fuzzing (10 libFuzzer + ASan targets; `-DeterministicReplay` for fixed corpus) | `pwsh scripts/fuzz.ps1 -SecondsPerTarget 300` |
| Clean-checkout verification | `pwsh scripts/clean-checkout-verify.ps1 -Preset win-release` |
| Workspace cleanup | `python scripts/cleanup.py --dry-run` |

## Pull Requests

1. Keep changes focused and well-tested (add unit, CLI, or fuzz regression tests for new behavior or bug fixes).
2. Update relevant documentation under `docs/` and add a concise entry under `[Unreleased]` in [CHANGELOG.md](CHANGELOG.md).
3. Ensure `fast` and `full` test tiers, `packer selftest`, and static-link checks pass with zero warnings.
4. For architectural or format-level changes, record the rationale and alternatives in [docs/decision-log.md](docs/decision-log.md).

## License

By contributing, you agree that your contributions will be licensed under the [MIT License](LICENSE).

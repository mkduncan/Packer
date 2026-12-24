# Static-link validation report

Static-link and hardening verification report (see
[docs/feature-coverage-matrix.md](../feature-coverage-matrix.md), "static-link
verification passes against the platform allowlist for every release artifact").
Produced on 2026-12-06
(`0.2.1`, commit `5f6448a`, GitHub Actions `windows-2025` CI run `47713757076`)
from `win-release` (`clang-cl 22.1.3` with `lld-link` and `llvm-lib`,
ThinLTO with `-O3` code generation, C++23, permissive distribution; D-0070)
with:

```powershell
scripts\msvc-env.cmd pwsh -NoProfile -File scripts/verify-static.ps1 -BuildDir build/win-release
scripts\msvc-env.cmd pwsh -NoProfile -File scripts/verify-hardening.ps1 -Artifacts "build/win-release/src/packer.exe;build/win-release/src/packer-gui.exe"
```

The release package holds these same two executables byte for byte
(`full.Package.PortablePackageIsCompleteAndReproducible` compares them), so
the result covers the packaged artifacts too. The checks also run in every
full test tier: `full.StaticLink.ReleaseArtifactsPassAllowlist`,
`full.Security.ReleaseArtifactsAreHardenedAndOffline`, and, for the
verifiers themselves, `full.StaticLink.VerifierRejectsDynamicCrt`,
`full.Security.VerifierRejectsUnhardenedExecutable`, and
`full.Security.VerifierRejectsNetworkingImports`.

## Imported libraries (allowlist packaging/windows-dll-allowlist.txt)

| Artifact | Size (bytes) | Imports | Result |
|---|---|---|---|
| `packer.exe` | 13,248,512 | KERNEL32.dll, ADVAPI32.dll, api-ms-win-core-synch-l1-2-0.dll | all operating-system libraries: PASS |
| `packer-gui.exe` | 16,999,936 | KERNEL32.dll, USER32.dll, IMM32.dll, ADVAPI32.dll, WINMM.dll, ole32.dll, SETUPAPI.dll, GDI32.dll, SHELL32.dll, api-ms-win-core-synch-l1-2-0.dll | all operating-system libraries: PASS |

No C or C++ runtime DLL (`MSVCP*`, `VCRUNTIME*`, `ucrtbase`, `api-ms-win-crt-*`)
is imported: the CRT is linked statically (`/MT`). Every shipped third-party library
(all 28: 25 engine libraries — Zstandard, LZ4, Brotli, liblzma, libdeflate, zlib,
Snappy, libbsc, bzip2, LZMA SDK PPMd/filters/LZMA2/LZMA1 encoders, libzpaq,
Brunsli, Zopfli, LZFSE, Kanzi, libFLAC, CharLS, libwebp, Highway, skcms, libjxl,
libsodium, BLAKE3, xxHash, nlohmann/json — plus 3 GUI libraries — SDL3, Dear ImGui,
ImPlot; GoogleTest is pinned as a 29th test-only dependency) is compiled from pinned
sources into the executables; `full.Deps.StaticLinkProbe` links the engine libraries
and `full.StaticLink.NoDuplicateSymbols` checks all shipped libraries share no symbol.

## Exploit mitigations and network imports

| Check | `packer.exe` | `packer-gui.exe` |
|---|---|---|
| 64-bit ASLR (high entropy) | present | present |
| ASLR (dynamic base) | present | present |
| Data-execution prevention | present | present |
| Control Flow Guard | present | present |
| CET shadow-stack compatible | present | present |
| Thread stacks committed when a thread starts | present | present |
| Networking imports | none | none |

Result: PASS for both artifacts. The MSVC build of the same revision
(`win-msvc-release`) passes the same checks in its full test tier.

Other platforms: Linux (`scripts/verify-static.sh` and `scripts/verify-hardening.sh`) and macOS (`scripts/verify-static.sh`, using `otool -L` against `packaging/macos-dylib-allowlist.txt`) are verified in gating GitHub Actions CI (`090c3f1` in release run `48620130144` and push CI `48596280694`; earlier `1e80c45` in `48245298097` and `d7af329` in `48486422724`): `linux-static-core`, `linux-gui`, `linux-clang`, and `linux-musl-static` (Alpine 3.21 `-static-pie`) all pass static-linkage and ELF hardening checks (PIE `ET_DYN`, non-executable stack `NX`, Full RELRO + `BIND_NOW`), and gating `macos` (`macos-15` ARM64) passes `verify-static.sh` and 677/677 tests at `v0.2.3` (`682` tests: `679` passed, `3` skipped at `v0.2.4` `f2c26e1` run `50502385885`; on unreleased `main` `5ad0e08` run `50734615792`, `689` tests: `685` passed, `4` skipped — Windows-only security-descriptor test plus all three POSIX `RLIMIT_AS` memory-cap tests because macOS `setrlimit` rejects `RLIMIT_AS` with `EINVAL`) ([L-001](../known-limitations.md#l-001), [L-002](../known-limitations.md#l-002)).

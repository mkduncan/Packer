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

Other platforms: Linux (`scripts/verify-static.sh`) ran in Ubuntu 24.04 CI for
`linux-static-core` and `linux-gui` at `0.2.1` (`d144a93` / `3181f16`), and
`linux-static-core` was built and checked locally on Ubuntu 26.04 GCC 15.2.0
(see [VERIFICATION.md](../VERIFICATION.md)); `linux-musl-static` and
`scripts/verify-hardening.sh` are defined in the repository and await musl
toolchain / CI execution (L-001). The macOS (`otool -L`) verifier and allowlist
exist and CLI/engine portability fixes are implemented, awaiting macOS CI
verification (L-002).

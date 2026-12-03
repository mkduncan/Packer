# Static-link validation report

Section 4 and Section 34 ("static-link verification passes against the
platform allowlist for every release artifact"). Produced on 2026-12-03 (commit
`25ed63f`) from `win-release` (clang-cl 22.1.3 with lld-link and llvm-lib,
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
| `packer.exe` | 9,443,328 | KERNEL32.dll, ADVAPI32.dll, api-ms-win-core-synch-l1-2-0.dll | all operating-system libraries: PASS |
| `packer-gui.exe` | 13,240,320 | KERNEL32.dll, USER32.dll, IMM32.dll, ADVAPI32.dll, WINMM.dll, ole32.dll, SETUPAPI.dll, GDI32.dll, SHELL32.dll, api-ms-win-core-synch-l1-2-0.dll, VERSION.dll | all operating-system libraries: PASS |

No C or C++ runtime DLL (`MSVCP*`, `VCRUNTIME*`, `ucrtbase`, `api-ms-win-crt-*`)
is imported: the CRT is linked statically (`/MT`). Every third-party library
(Zstandard, LZ4, Brotli, liblzma, libdeflate, zlib, Snappy, libbsc, bzip2,
LZMA SDK PPMd, filters, and LZMA2 encoder, libzpaq, Brunsli, Zopfli, LZFSE, Kanzi, libFLAC,
CharLS, libsodium, BLAKE3, xxHash, nlohmann/json,
and, in the GUI, SDL3, Dear ImGui, ImPlot) is compiled from pinned sources
into the executables; `full.Deps.StaticLinkProbe` links the 21 engine libraries and
`full.StaticLink.NoDuplicateSymbols` checks they share no symbol.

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

Other platforms: Linux (`scripts/verify-static.sh`, `ldd`/`readelf`) and macOS
(`otool -L`) verifiers and allowlists exist but have not run, because those
builds are unverified (L-001, L-002).

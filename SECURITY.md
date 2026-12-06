# Security Policy

## Supported Versions

| Version | Supported |
|---|---|
| `0.2.x` | Yes |
| `0.1.x` | Replaced by `0.2.x` |

## Security Architecture

Packer is designed to process untrusted archives fail-closed and completely offline:

- **Zero networking imports**: both `packer` and `packer-gui` are verified to import no Windows networking libraries (`scripts/verify-hardening.ps1`).
- **Hardened static executables**: built with 64-bit high-entropy ASLR, DEP/NX, Control Flow Guard, CET shadow-stack compatibility, pre-committed 1 MiB thread stacks, and static CRT/dependencies (`/MT`).
- **Untrusted-input controls**: fail-closed header/index validation before allocation, declared-resource and memory-cap enforcement on every decoder, archive-bomb output and free-space budgets, path-traversal and symlink/junction extraction safety policies, and optional authenticated encryption (Argon2id + XChaCha20-Poly1305 via libsodium).
- **Continuous verification**: AddressSanitizer (`win-asan`), UndefinedBehaviorSanitizer (`win-clangcl-ubsan`), MSVC `/analyze`, debug CRT leak tests, byte-flip corruption sweeps, and six libFuzzer targets (`index`, `archive`, `profile`, `codec`, `identify`, `transform`).

See [docs/threat-model.md](docs/threat-model.md), [docs/reports/security-assessment.md](docs/reports/security-assessment.md), and [docs/dependency-vulnerabilities.md](docs/dependency-vulnerabilities.md) for full details.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for security vulnerabilities, memory-safety bugs, or crafted archive crashers.

Instead, report vulnerabilities privately through GitHub's **Security Advisories** ("Report a vulnerability" on the repository's **Security** tab). Include:

- Affected version and build preset (`packer version --json`)
- A minimal reproducer (for example, a minimized fuzz input or crafted `.pkra` archive)
- Observed behavior (exit code, sanitizer report, or stack trace)

Confirmed parser, decoder, or extraction-safety reproducers are minimized into `fuzz/regressions/` so they are replayed in every `full` test run.

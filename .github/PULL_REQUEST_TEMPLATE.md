## Summary

<!-- Briefly describe what this PR changes and why. -->

## Verification

- [ ] `win-release` builds with 0 warnings (`/W4 /WX`)
- [ ] `ctest --preset win-release-fast` passes
- [ ] `ctest --preset win-release-full` passes (if touching engine, codecs, transforms, format, CLI, GUI, or packaging)
- [ ] `packer selftest` passes
- [ ] `scripts/verify-static.ps1` and `scripts/verify-hardening.ps1` pass
- [ ] Relevant `docs/` and `CHANGELOG.md` updated

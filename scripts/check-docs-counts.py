#!/usr/bin/env python3
"""Derive authoritative project counts from source code and a built `packer` CLI,
and optionally verify that README.md and docs/ match those counts and have no
broken relative Markdown links.

Usage:
    python scripts/check-docs-counts.py [--packer build/win-release/src/packer.exe] [--json]
    python scripts/check-docs-counts.py --packer build/win-release/src/packer.exe --check
"""
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def parse_version(root: Path) -> str:
    txt = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\s*\(\s*Packer\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", txt)
    if not m:
        raise RuntimeError("Could not parse project VERSION from CMakeLists.txt")
    return m.group(1)


def parse_dependencies(root: Path) -> dict:
    txt = (root / "dependencies" / "manifest.cmake").read_text(encoding="utf-8")
    entries = re.findall(r"packer_dep\((.*?)\)", txt, re.S)
    pinned, shipped, test_only, gui = [], [], [], []
    gui_names = {"sdl3", "imgui", "implot"}
    for e in entries:
        nm = re.search(r"\bNAME\s+(\S+)", e)
        dist = re.search(r"\bDIST\s+(\S+)", e)
        if not nm or not dist:
            continue
        name, d = nm.group(1), dist.group(1)
        pinned.append(name)
        if d == "test-only":
            test_only.append(name)
        else:
            shipped.append(name)
            if name in gui_names:
                gui.append(name)
    return {
        "pinned": len(pinned),
        "shipped": len(shipped),
        "shipped_engine": len(shipped) - len(gui),
        "shipped_gui": len(gui),
        "test_only": len(test_only),
        "names_shipped": shipped,
        "names_test_only": test_only,
    }


def parse_method_ids(root: Path) -> dict:
    txt = (root / "src" / "registry" / "method_ids.hpp").read_text(encoding="utf-8")
    codecs, filters, transforms = [], [], []
    for m in re.finditer(r"inline constexpr std::uint16_t\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+);", txt):
        name, raw_hex = m.group(1), m.group(2)
        if name.endswith("_reserved") or name.endswith("_first"):
            continue
        val = int(raw_hex, 16)
        if 0x0000 <= val <= 0x003F:
            codecs.append(name)
        elif 0x0040 <= val <= 0x007F:
            filters.append(name)
        elif 0x0080 <= val <= 0x00FF:
            transforms.append(name)
    rebuilders = [t for t in transforms if t.endswith("_rebuild")]
    return {
        "codecs": len(codecs),
        "filters": len(filters),
        "transforms": len(transforms),
        "stream_rebuilders": len(rebuilders),
    }


def parse_content_reencoders(root: Path) -> int:
    txt = (root / "src" / "transforms" / "transforms.hpp").read_text(encoding="utf-8")
    return len(re.findall(r"std::optional<Bytes>\s+\w+_reencode\s*\(", txt))


def parse_fuzz_targets(root: Path) -> list[str]:
    txt = (root / "fuzz" / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"set\s*\(\s*PACKER_FUZZ_TARGETS\s+([^)]+)\)", txt)
    if not m:
        raise RuntimeError("Could not parse PACKER_FUZZ_TARGETS from fuzz/CMakeLists.txt")
    return m.group(1).split()


def count_reference_archives(root: Path) -> dict:
    f10 = len(list((root / "tests" / "reference-archives" / "format-1.0").glob("*.pkra")))
    f11 = len(list((root / "tests" / "reference-archives" / "format-1.1").glob("*.pkra")))
    return {"format_1_0": f10, "format_1_1": f11, "total": f10 + f11}


def query_packer(packer: Path, run_selftest: bool) -> dict:
    def run_json(*args):
        out = subprocess.check_output([str(packer), *args], encoding="utf-8")
        return json.loads(out)

    ver = run_json("version", "--json")
    caps = run_json("capabilities")
    fmts = run_json("formats", "--json")
    profs = run_json("profiles", "list", "--json")
    profile_specs = {}
    for p in profs:
        r = subprocess.run([str(packer), "profiles", "show", p["name"]],
                           capture_output=True, text=True, encoding="utf-8")
        if r.returncode not in (0, 1):
            raise RuntimeError(f"packer profiles show {p['name']} exited {r.returncode}: {r.stderr}")
        d = json.loads(r.stdout)
        profile_specs[p["name"]] = {
            "objective": d["optimization"]["objective"],
            "solid_mib": d["solid"]["block_mib"],
        }

    avail = {"codec": [], "filter": [], "transform": []}
    for m in caps.get("methods", []):
        if m.get("availability") == "available" and m.get("kind") in avail:
            avail[m["kind"]].append(m["key"])

    info = {
        "version": ver["version"],
        "formats": len(fmts),
        "codecs": len(avail["codec"]),
        "filters": len(avail["filter"]),
        "transforms": len(avail["transform"]),
        "stream_rebuilders": sum(1 for t in avail["transform"] if t.endswith("-rebuild")),
        "profiles": len(profs),
        "profile_specs": profile_specs,
    }
    if run_selftest:
        st = run_json("selftest", "--json")
        info["selftest"] = {
            "passed": st["passed"],
            "failed": st["failed"],
            "skipped": st["skipped"],
            "total": len(st["checks"]),
        }
    return info


def check_links(root: Path) -> list[str]:
    errors = []
    files = [
        root / "README.md",
        root / "CONTRIBUTING.md",
        root / "SECURITY.md",
        root / "CHANGELOG.md",
    ] + sorted((root / "docs").rglob("*.md"))
    link_re = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
    for f in files:
        if not f.exists():
            continue
        for idx, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            for m in link_re.finditer(line):
                target = m.group(1).strip()
                if target.startswith(("http://", "https://", "mailto:", "#")):
                    continue
                path_part = target.split("#", 1)[0]
                if not path_part:
                    continue
                resolved = (f.parent / path_part).resolve()
                if not resolved.exists():
                    errors.append(f"{f.relative_to(root)}:{idx}: broken relative link '{target}'")
    return errors


def check_docs(root: Path, derived: dict) -> list[str]:
    errors = []
    ver = derived["version"]
    deps = derived["dependencies"]
    mids = derived["method_ids"]
    reenc = derived["content_reencoders"]
    fuzz_n = len(derived["fuzz_targets"])
    refs = derived["reference_archives"]
    live = derived.get("live")

    if live:
        if live["version"] != ver:
            errors.append(f"CMakeLists.txt version {ver} != packer binary version {live['version']}")
        for k in ("codecs", "filters", "transforms", "stream_rebuilders"):
            if live[k] != mids[k]:
                errors.append(f"method_ids.hpp {k}={mids[k]} != live packer {k}={live[k]}")

    formats_n = live["formats"] if live else None
    profiles_n = live["profiles"] if live else 7

    # 1. docs/formats.md header and row count
    formats_md = root / "docs" / "formats.md"
    ftxt = formats_md.read_text(encoding="utf-8")
    fm = re.search(r"Identification \(Section 8\) reports (\d+) formats\.", ftxt)
    row_count = len(re.findall(r"^\| `[^`]+` \|", ftxt, re.M))
    if not fm:
        errors.append("docs/formats.md: missing 'Identification (Section 8) reports N formats.' header")
    else:
        hdr_n = int(fm.group(1))
        if hdr_n != row_count:
            errors.append(f"docs/formats.md: header reports {hdr_n} formats but table has {row_count} rows")
        if formats_n is not None and hdr_n != formats_n:
            errors.append(f"docs/formats.md: reports {hdr_n} formats but live packer reports {formats_n}")
        if formats_n is None:
            formats_n = hdr_n

    fmt_comma = f"{formats_n:,}"

    # Helper to require a regex in a file
    def require(rel: str, pattern: str, desc: str):
        txt = (root / rel).read_text(encoding="utf-8")
        if not re.search(pattern, txt):
            errors.append(f"{rel}: missing/mismatched {desc} (expected pattern: {pattern})")

    # Helper to forbid stale patterns in a file
    def forbid(rel: str, pattern: str, desc: str):
        txt = (root / rel).read_text(encoding="utf-8")
        for idx, line in enumerate(txt.splitlines(), 1):
            if re.search(pattern, line):
                errors.append(f"{rel}:{idx}: stale {desc}: {line.strip()}")

    # 2. README.md checks
    require("README.md", rf"\*\*{re.escape(fmt_comma)} recognized formats\*\*", f"{fmt_comma} recognized formats")
    require("README.md", rf"\*\*{mids['codecs']} codecs\*\*", f"{mids['codecs']} codecs")
    require("README.md", rf"\*\*{mids['filters']} reversible block filters\*\*", f"{mids['filters']} block filters")
    require("README.md", rf"{mids['transforms']} reversible stream transforms", f"{mids['transforms']} stream transforms")
    require("README.md", rf"{mids['stream_rebuilders']} bit-exact stream rebuilders", f"{mids['stream_rebuilders']} stream rebuilders")
    require("README.md", rf"{reenc} content-fidelity", f"{reenc} content-fidelity re-encoders")
    require("README.md", rf"{deps['shipped']} ", f"{deps['shipped']} shipped dependencies")
    require("README.md", rf"{deps['pinned']} ", f"{deps['pinned']} pinned dependencies")
    require("README.md", rf"{fuzz_n} libFuzzer", f"{fuzz_n} libFuzzer targets")
    require("README.md", rf"{refs['total']} (?:permanent )?reference archives", f"{refs['total']} reference archives")
    require("README.md", rf"packer-{re.escape(ver)}-windows-x64\.zip", f"version {ver} package name")
    require("README.md", rf"all {profiles_n} built-in profiles", f"all {profiles_n} built-in profiles")
    forbid("README.md", r"\b24 (?:third-party|permissive|libraries)", "24 dependencies count")
    forbid("README.md", r"\b14 reversible stream transforms", "14 stream transforms count")
    forbid("README.md", r"\b6 content-fidelity", "6 content-fidelity count")
    forbid("README.md", r"\ball 6 built-in profiles", "6 built-in profiles count")
    forbid("README.md", r"\b1,?972\b", "stale 1,972 format count")
    forbid("README.md", r"\b600 fast/full tests\b|\b100/100 checks\b", "stale test/selftest counts")
    forbid("README.md", r"macOS-lightgrey|Windows%20x64%20%7C%20Linux%20%7C%20macOS", "unverified macOS in platform badge")

    if live and "profile_specs" in live:
        readme_txt = (root / "README.md").read_text(encoding="utf-8")
        for pname, spec in live["profile_specs"].items():
            pat = rf"\|\s*\*\*`{re.escape(pname)}`\*\*[^|]*\|\s*`{re.escape(spec['objective'])}`[^|]*\|\s*{spec['solid_mib']} MiB\s*\|"
            if not re.search(pat, readme_txt):
                errors.append(
                    f"README.md: Built-in Profiles row for '{pname}' does not match live code "
                    f"(objective={spec['objective']}, solid_mib={spec['solid_mib']})"
                )

    # 3. CONTRIBUTING.md and SECURITY.md checks
    require("CONTRIBUTING.md", rf"{deps['pinned']} third-party dependencies", f"{deps['pinned']} pinned dependencies")
    forbid("CONTRIBUTING.md", r"\b24 third-party dependencies", "24 dependencies count")
    major_minor = ".".join(ver.split(".")[:2])
    require("SECURITY.md", rf"`{re.escape(major_minor)}\.x`", f"supported series {major_minor}.x")

    # 4. docs/README.md checks
    require("docs/README.md", rf"{re.escape(fmt_comma)} file formats", f"{fmt_comma} formats")
    require("docs/README.md", rf"{mids['codecs']} codecs, {mids['filters']} block filters, and {mids['transforms']} stream transforms", "method counts")
    require("docs/README.md", rf"{deps['pinned']} pinned", f"{deps['pinned']} pinned dependencies")
    require("docs/README.md", rf"{refs['total']} permanent", f"{refs['total']} reference archives")
    forbid("docs/README.md", r"\b15 codecs\b|\b10 block filters\b|\b10 stream transforms\b|\b24 pinned\b|\b1,972\b", "stale counts")

    # 5. docs/user-manual.md version check
    require("docs/user-manual.md", rf"Packer version {re.escape(ver)}\b", f"user manual version {ver}")
    require("docs/user-manual.md", rf"packer-{re.escape(ver)}-windows-x64\.zip", f"user manual zip version {ver}")

    # 6. docs/feature-coverage-matrix.md checks
    require("docs/feature-coverage-matrix.md", rf"{mids['codecs']} block codecs", f"{mids['codecs']} block codecs")
    require("docs/feature-coverage-matrix.md", rf"{mids['filters']} block filters", f"{mids['filters']} block filters")
    require("docs/feature-coverage-matrix.md", rf"{mids['transforms']} stream transforms", f"{mids['transforms']} stream transforms")
    require("docs/feature-coverage-matrix.md", rf"{re.escape(fmt_comma)} formats", f"{fmt_comma} formats")
    require("docs/feature-coverage-matrix.md", rf"{profiles_n} built-in profiles", f"{profiles_n} built-in profiles")

    # 7. All relative Markdown links
    errors.extend(check_links(root))
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source", type=Path, default=ROOT, help="repository root")
    ap.add_argument("--packer", type=Path, help="path to built packer executable")
    ap.add_argument("--run-selftest", action="store_true", help="also run `packer selftest --json`")
    ap.add_argument("--check", action="store_true", help="fail if documentation drifts or links break")
    ap.add_argument("--json", action="store_true", help="print derived counts as JSON")
    a = ap.parse_args()

    root = a.source.resolve()
    derived = {
        "version": parse_version(root),
        "dependencies": parse_dependencies(root),
        "method_ids": parse_method_ids(root),
        "content_reencoders": parse_content_reencoders(root),
        "fuzz_targets": parse_fuzz_targets(root),
        "reference_archives": count_reference_archives(root),
    }
    if a.packer:
        derived["live"] = query_packer(a.packer.resolve(), a.run_selftest)

    if a.json:
        print(json.dumps(derived, indent=2))
    elif not a.check:
        deps = derived["dependencies"]
        mids = derived["method_ids"]
        refs = derived["reference_archives"]
        print(f"version:            {derived['version']}")
        print(f"dependencies:       {deps['pinned']} pinned ({deps['shipped']} shipped: {deps['shipped_engine']} engine + {deps['shipped_gui']} GUI, {deps['test_only']} test-only)")
        print(f"codecs (compiled):  {mids['codecs']}")
        print(f"filters (compiled): {mids['filters']}")
        print(f"transforms:         {mids['transforms']} ({mids['stream_rebuilders']} stream rebuilders)")
        print(f"content reencoders: {derived['content_reencoders']}")
        print(f"fuzz targets:       {len(derived['fuzz_targets'])} ({', '.join(derived['fuzz_targets'])})")
        print(f"reference archives: {refs['total']} ({refs['format_1_0']} format-1.0 + {refs['format_1_1']} format-1.1)")
        if "live" in derived:
            lv = derived["live"]
            print(f"live formats:       {lv['formats']}")
            print(f"live profiles:      {lv['profiles']}")
            if "selftest" in lv:
                st = lv["selftest"]
                print(f"live selftest:      {st['passed']} passed, {st['failed']} failed, {st['skipped']} skipped ({st['total']} total)")

    if a.check:
        errs = check_docs(root, derived)
        if errs:
            print(f"Documentation drift check FAILED ({len(errs)} issues):", file=sys.stderr)
            for e in errs:
                print(f"  - {e}", file=sys.stderr)
            return 1
        print("Documentation counts and relative links match the code (PASS).")
    return 0


if __name__ == "__main__":
    sys.exit(main())

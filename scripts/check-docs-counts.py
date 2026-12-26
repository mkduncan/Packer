#!/usr/bin/env python3
"""Derive authoritative project counts, coverage figures, benchmark headline
numbers, and CLI help parity from source code, CTest, reports, and a built
`packer` binary, and optionally fail if README.md or docs/ drift.

Usage:
    python scripts/check-docs-counts.py [--packer build/win-release/src/packer.exe] [--build-dir build/win-release] [--run-selftest] [--json]
    python scripts/check-docs-counts.py --packer build/win-release/src/packer.exe --build-dir build/win-release --run-selftest --check
"""
import argparse
from decimal import Decimal, ROUND_HALF_UP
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
    id_map: dict[int, str] = {}
    for m in re.finditer(r"inline constexpr std::uint16_t\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+);", txt):
        name, raw_hex = m.group(1), m.group(2)
        if name.endswith("_reserved") or name.endswith("_first"):
            continue
        val = int(raw_hex, 16)
        id_map[val] = name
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
        "id_map": id_map,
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


def count_source_files(root: Path) -> int:
    return sum(1 for _ in (root / "src").rglob("*.cpp"))


NUMBER_WORDS = (
    "zero one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen "
    "sixteen seventeen eighteen nineteen twenty"
).split()
STATED_NUMBER = rf"\b(\d+|{'|'.join(NUMBER_WORDS)})"
# The documents that state how many .cpp files clang-tidy covers, and how many
# fuzz targets there are. Reports on single runs keep the numbers of their time.
SOURCE_COUNT_STATEMENTS = {
    "README.md": rf"{STATED_NUMBER} `\.cpp` files under `src/`",
    "docs/reports/security-assessment.md": rf"{STATED_NUMBER} `\.cpp` files under `src/`",
}
FUZZ_COUNT_STATEMENTS = {
    "README.md": rf"{STATED_NUMBER} libFuzzer",
    "SECURITY.md": rf"{STATED_NUMBER} libFuzzer",
    "CONTRIBUTING.md": rf"{STATED_NUMBER} libFuzzer",
    "docs/threat-model.md": rf"{STATED_NUMBER} fuzz targets under AddressSanitizer",
    "docs/reports/security-assessment.md": rf"\| {STATED_NUMBER} targets: index",
}
FUZZ_NAME_LISTS = ("README.md", "SECURITY.md")


def check_stated_counts(root: Path, statements: dict[str, str], actual: int, what: str) -> list[str]:
    errors = []
    for rel, pattern in statements.items():
        found = 0
        for idx, line in enumerate((root / rel).read_text(encoding="utf-8").splitlines(), 1):
            for m in re.finditer(pattern, line, re.I):
                found += 1
                word = m.group(1).lower()
                stated = int(word) if word.isdigit() else NUMBER_WORDS.index(word)
                if stated != actual:
                    errors.append(f"{rel}:{idx}: states {stated} {what}, but there are {actual}: '{m.group(0)}'")
        if not found:
            errors.append(f"{rel}: does not state the number of {what} (expected pattern: {pattern})")
    return errors


def check_fuzz_name_lists(root: Path, targets: list[str]) -> list[str]:
    errors = []
    for rel in FUZZ_NAME_LISTS:
        txt = (root / rel).read_text(encoding="utf-8")
        lists = [
            re.findall(r"`(\w+)`", m.group(1))
            for m in re.finditer(r"libFuzzer(?: \+ ASan)? targets \((`[^)]*)\)", txt)
        ]
        if not lists:
            errors.append(f"{rel}: does not list the fuzz targets by name")
        for names in lists:
            if sorted(names) != sorted(targets):
                errors.append(f"{rel}: lists the fuzz targets {names}, but there are {targets}")
    return errors


def count_reference_archives(root: Path) -> dict:
    ref_root = root / "tests" / "reference-archives"
    sets = {}
    for d in sorted(ref_root.iterdir()):
        if d.is_dir():
            sets[d.name] = len(list(d.glob("*.pkra")))
    return {
        "format_1_0": sets.get("format-1.0", 0),
        "format_1_1": sets.get("format-1.1", 0),
        "sets": sets,
        "total": sum(sets.values()),
    }


def parse_cli_parser_options(root: Path) -> set[str]:
    txt = (root / "src" / "cli" / "cli.cpp").read_text(encoding="utf-8")
    m = re.search(r"bool command_options\([^)]*\)\s*\{(.*?)\n\}", txt, re.S)
    if not m:
        raise RuntimeError("Could not locate command_options() in src/cli/cli.cpp")
    body = m.group(1)
    opts: set[str] = set()
    for block in re.finditer(r"(?:flags|values)(?:\s*=\s*\{|\s*\.insert\s*\(\s*\{?)([^});]+)", body, re.S):
        opts.update(re.findall(r'"([a-z][a-z0-9-]*)"', block.group(1)))
    if not opts:
        raise RuntimeError("Could not parse CLI options from command_options() in src/cli/cli.cpp")
    return opts


def parse_coverage_report(root: Path) -> dict:
    txt = (root / "docs" / "reports" / "coverage.md").read_text(encoding="utf-8")
    m = re.search(
        r"^TOTAL\s+\d+\s+\d+\s+([0-9.]+)%\s+\d+\s+\d+\s+([0-9.]+)%\s+(\d+)\s+\d+\s+([0-9.]+)%\s+\d+\s+\d+\s+([0-9.]+)%",
        txt,
        re.M,
    )
    if not m:
        raise RuntimeError("Could not parse TOTAL coverage row from docs/reports/coverage.md")
    tm = re.search(r"(\d+)\s+tests\s+passed", txt)
    return {
        "region_pct": m.group(1),
        "function_pct": m.group(2),
        "total_lines": int(m.group(3)),
        "line_pct": m.group(4),
        "branch_pct": m.group(5),
        "tests": int(tm.group(1)) if tm else None,
    }


def parse_benchmarks_doc(root: Path) -> dict:
    txt = (root / "docs" / "benchmarks.md").read_text(encoding="utf-8")
    res_pos = txt.find("## Results")
    end_pos = txt.find("## Where the baselines win", res_pos)
    if res_pos < 0 or end_pos < 0:
        raise RuntimeError("Could not locate Results section in docs/benchmarks.md")
    section = txt[res_pos:end_pos]
    corpora = {}
    hdr_re = re.compile(r"^####\s+(\S+)\s+\(([0-9,]+)\s+files,\s+([0-9,]+)\s+bytes\)", re.M)
    matches = list(hdr_re.finditer(section))
    for idx, hm in enumerate(matches):
        cname = hm.group(1)
        raw_bytes = int(hm.group(3).replace(",", ""))
        block = section[hm.end(): matches[idx + 1].start() if idx + 1 < len(matches) else len(section)]
        packer_max = None
        best_ext = None
        for line in block.splitlines():
            if not line.startswith("|"):
                continue
            cols = [c.strip() for c in re.split(r"(?<!\\)\|", line.strip().strip("|"))]
            if len(cols) < 5 or cols[0] in ("Tool", "---"):
                continue
            tool, setting = cols[0], cols[1]
            try:
                size = int(cols[2].replace(",", ""))
            except ValueError:
                continue
            ratio = cols[3]
            if tool == "packer" and setting == "Maximum":
                packer_max = {"size": size, "ratio": ratio}
            elif tool != "packer":
                if best_ext is None or size < best_ext["size"]:
                    best_ext = {"tool": tool, "setting": setting, "size": size, "ratio": ratio}
        if packer_max and best_ext:
            diff_pct = 100.0 * (packer_max["size"] - best_ext["size"]) / best_ext["size"]
            corpora[cname] = {
                "raw_bytes": raw_bytes,
                "packer_max": packer_max,
                "best_ext": best_ext,
                "diff_pct": f"{diff_pct:+.2f}%",
            }
    return corpora


def query_ctest(build_dir: Path, ctest_exe: str) -> dict:
    cache_path = build_dir / "CMakeCache.txt"
    cache = {}
    if cache_path.is_file():
        for line in cache_path.read_text(encoding="utf-8", errors="ignore").splitlines():
            if "=" in line and not line.startswith(("#", "//")):
                k, v = line.split("=", 1)
                cache[k.split(":", 1)[0]] = v

    def count_tests(*extra):
        out = subprocess.check_output([ctest_exe, "--test-dir", str(build_dir), "-N", *extra],
                                      encoding="utf-8", errors="replace")
        m = re.search(r"Total Tests:\s*(\d+)", out)
        return int(m.group(1)) if m else None

    is_win_release_headline = (
        sys.platform == "win32"
        and cache.get("PACKER_BUILD_GUI", "ON").upper() in ("ON", "TRUE", "1")
        and cache.get("PACKER_SANITIZER", "none").lower() == "none"
        and cache.get("CMAKE_BUILD_TYPE", "") == "Release"
    )
    return {
        "fast": count_tests("-L", "fast"),
        "full_tier": count_tests("-L", "fast|full"),
        "total": count_tests(),
        "is_win_release_headline": is_win_release_headline,
        "gui": cache.get("PACKER_BUILD_GUI", ""),
        "sanitizer": cache.get("PACKER_SANITIZER", ""),
        "build_type": cache.get("CMAKE_BUILD_TYPE", ""),
    }


def query_packer(packer: Path, run_selftest: bool) -> dict:
    def run_json(*args):
        out = subprocess.check_output([str(packer), *args], encoding="utf-8")
        return json.loads(out)

    ver = run_json("version", "--json")
    caps = run_json("capabilities")
    fmts = run_json("formats", "--json")
    codecs_json = run_json("codecs", "--json")
    transforms_json = run_json("transforms", "--json")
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

    help_text = subprocess.check_output([str(packer), "--help"], encoding="utf-8")

    info = {
        "version": ver["version"],
        "formats": len(fmts),
        "formats_rows": fmts,
        "codecs": len(avail["codec"]),
        "filters": len(avail["filter"]),
        "transforms": len(avail["transform"]),
        "stream_rebuilders": sum(1 for t in avail["transform"] if t.endswith("-rebuild")),
        "methods_detail": codecs_json + transforms_json,
        "profiles": len(profs),
        "profile_specs": profile_specs,
        "help_text": help_text,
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


def check_cli_help_parity(root: Path, packer: Path, help_text: str) -> list[str]:
    errors = []
    cli_md = (root / "docs" / "cli.md").read_text(encoding="utf-8")

    # 1. Extract every command & profiles subcommand from `packer --help`.
    cmds = []
    profile_subcmds = []
    in_commands = False
    for line in help_text.splitlines():
        if line.startswith("Commands:"):
            in_commands = True
            continue
        if line.startswith("Common options:"):
            in_commands = False
            continue
        if in_commands and re.match(r"^  [a-z]", line):
            tokens = line.strip().split()
            cmd = tokens[0]
            if cmd not in cmds:
                cmds.append(cmd)
            if cmd == "profiles" and len(tokens) >= 2 and not tokens[1].startswith("["):
                profile_subcmds.append(tokens[1])

    # 2. Verify every top-level command's `<cmd> --help` and `help <cmd>` succeed
    # and match each other.
    for cmd in cmds:
        if cmd == "help":
            continue
        r1 = subprocess.run([str(packer), cmd, "--help"], capture_output=True, text=True, encoding="utf-8")
        r2 = subprocess.run([str(packer), "help", cmd], capture_output=True, text=True, encoding="utf-8")
        if r1.returncode != 0:
            errors.append(f"packer {cmd} --help exited {r1.returncode}")
        if r2.returncode != 0:
            errors.append(f"packer help {cmd} exited {r2.returncode}")
        if r1.stdout != r2.stdout:
            errors.append(f"packer {cmd} --help differs from packer help {cmd}")
        if not r1.stdout.startswith(f"usage: packer {cmd} [options]\n"):
            errors.append(f"packer {cmd} --help missing command-specific usage header")
        if not re.search(rf"`{re.escape(cmd)}\b", cli_md):
            errors.append(f"docs/cli.md: missing command `{cmd}` from packer --help")

    for sub in profile_subcmds:
        if not re.search(rf"`profiles\s+{re.escape(sub)}\b", cli_md):
            errors.append(f"docs/cli.md: missing subcommand `profiles {sub}`")

    # 3. Verify every CLI option accepted in src/cli/cli.cpp appears in both
    # `packer --help` and `docs/cli.md`, and every `--opt` in `packer --help`
    # appears in `docs/cli.md`.
    parser_opts = parse_cli_parser_options(root)
    help_opts = set(re.findall(r"--([a-z][a-z0-9-]+)", help_text))
    for opt in sorted(parser_opts):
        if opt not in help_opts:
            errors.append(f"packer --help: missing parser option --{opt} from src/cli/cli.cpp")
        if f"--{opt}" not in cli_md:
            errors.append(f"docs/cli.md: missing parser option --{opt}")
    for opt in sorted(help_opts):
        if opt in ("help", "version"):
            continue
        if f"--{opt}" not in cli_md:
            errors.append(f"docs/cli.md: missing --{opt} listed in packer --help")

    return errors


def all_markdown_files(root: Path) -> list[Path]:
    return [
        f
        for f in [
            root / "README.md",
            root / "CONTRIBUTING.md",
            root / "SECURITY.md",
            root / "CHANGELOG.md",
        ]
        + sorted((root / "docs").rglob("*.md"))
        if f.exists()
    ]


def check_links(root: Path) -> list[str]:
    errors = []
    link_re = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
    # Collect explicit HTML anchors (<a id="..."></a>) per file for fragment verification.
    anchors_by_file: dict[Path, set[str]] = {}
    for f in all_markdown_files(root):
        txt = f.read_text(encoding="utf-8")
        anchors_by_file[f.resolve()] = set(re.findall(r'<a\s+id="([^"]+)"\s*>\s*</a>', txt))

    for f in all_markdown_files(root):
        for idx, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            for m in link_re.finditer(line):
                target = m.group(1).strip()
                if target.startswith(("http://", "https://", "mailto:", "#")):
                    continue
                if "#" in target:
                    path_part, frag = target.split("#", 1)
                else:
                    path_part, frag = target, ""
                if not path_part:
                    continue
                resolved = (f.parent / path_part).resolve()
                if not resolved.exists():
                    errors.append(f"{f.relative_to(root)}:{idx}: broken relative link '{target}'")
                elif frag and re.fullmatch(r"(?:d-\d{4}|l-\d{3})", frag):
                    if frag not in anchors_by_file.get(resolved, set()):
                        errors.append(f"{f.relative_to(root)}:{idx}: missing anchor '#{frag}' in '{path_part}'")
    return errors


def check_anchors(root: Path) -> list[str]:
    errors = []
    dlog = root / "docs" / "decision-log.md"
    if dlog.exists():
        lines = dlog.read_text(encoding="utf-8").splitlines()
        for idx, line in enumerate(lines):
            m = re.match(r"^## (D-\d{4})\b", line)
            if m:
                want = f'<a id="{m.group(1).lower()}"></a>'
                prev = lines[idx - 1].strip() if idx > 0 else ""
                if prev != want:
                    errors.append(f"docs/decision-log.md:{idx + 1}: missing anchor '{want}' above heading '{line}'")
    klim = root / "docs" / "known-limitations.md"
    if klim.exists():
        for idx, line in enumerate(klim.read_text(encoding="utf-8").splitlines(), 1):
            m = re.match(r"^\|\s*(?:<a id=\"([^\"]+)\"></a>)?(L-\d{3})\s*\|", line)
            if m:
                want_id = m.group(2).lower()
                if m.group(1) != want_id:
                    errors.append(f"docs/known-limitations.md:{idx}: missing anchor '<a id=\"{want_id}\"></a>' for {m.group(2)}")
    return errors


def check_dangling_spec_refs(root: Path) -> list[str]:
    errors = []
    pat = re.compile(r"\b(Sections?\s+\d+(?:\.\d+)?(?:\s*(?:,|and)\s*\d+(?:\.\d+)?)*|Q-2)\b", re.M)
    for f in all_markdown_files(root):
        if f.name == "format-v1.md":
            continue
        txt = f.read_text(encoding="utf-8")
        for m in pat.finditer(txt):
            before = txt[max(0, m.start() - 40):m.start()].lower()
            if any(k in before for k in ("format-v1.md", "rfc", "iso", "iec")):
                continue
            line_no = txt[:m.start()].count("\n") + 1
            tok = re.sub(r"\s+", " ", m.group(0))
            errors.append(f"{f.relative_to(root)}:{line_no}: dangling internal specification reference '{tok}'")

    # Also scan first-party source, tests, fuzz, cmake, and scripts (excluding this script).
    code_pat = re.compile(r"\bSections?\s+\d+(?:\.\d+)?")
    self_path = (root / "scripts" / "check-docs-counts.py").resolve()
    for top in ("src", "tests", "fuzz", "cmake", "scripts"):
        base = root / top
        if not base.exists():
            continue
        for f in sorted(base.rglob("*")):
            if not f.is_file() or f.resolve() == self_path:
                continue
            if f.suffix in (".pkra", ".bin", ".png", ".jpg", ".bmp", ".gz", ".zip", ".webp", ".jxl"):
                continue
            try:
                txt = f.read_text(encoding="utf-8")
            except (UnicodeDecodeError, OSError):
                continue
            for m in code_pat.finditer(txt):
                line_start = txt.rfind("\n", 0, m.start()) + 1
                line_end = txt.find("\n", m.end())
                line_text = txt[line_start: len(txt) if line_end < 0 else line_end].lower()
                if any(k in line_text for k in ("format-v1.md", "rfc ", "iso/", "iec ")):
                    continue
                line_no = txt[:m.start()].count("\n") + 1
                errors.append(
                    f"{f.relative_to(root)}:{line_no}: dangling internal specification reference '{m.group(0)}'"
                )
    return errors


def parse_methods_doc(root: Path) -> dict[str, dict]:
    """Parse docs/format/methods.md sections: id, version, and parameter table rows."""
    txt = (root / "docs" / "format" / "methods.md").read_text(encoding="utf-8")
    headings = list(re.finditer(r"^##\s+([^\n(]+?)\s*\(([^)]+)\)\s*$", txt, re.M))
    out: dict[str, dict] = {}
    for idx, hm in enumerate(headings):
        names_part = hm.group(1).strip()
        meta_part = hm.group(2).strip()
        block = txt[hm.end(): headings[idx + 1].start() if idx + 1 < len(headings) else len(txt)]
        vm = re.search(r"version\s+(\d+)", meta_part)
        version = int(vm.group(1)) if vm else None

        # Collect explicit hex IDs and inclusive hex ranges (e.g. `0x0043`–`0x0047`).
        ids: list[int] = []
        for rm in re.finditer(r"`?(0x[0-9A-Fa-f]+)`?\s*[–-]\s*`?(0x[0-9A-Fa-f]+)`?|`?(0x[0-9A-Fa-f]+)`?", meta_part):
            if rm.group(1) and rm.group(2):
                lo, hi = int(rm.group(1), 16), int(rm.group(2), 16)
                ids.extend(range(lo, hi + 1))
            elif rm.group(3):
                ids.append(int(rm.group(3), 16))

        # Parse parameter table (`| # | Key | Range | Default | Stored |`) if present.
        params: list[dict] = []
        in_table = False
        for line in block.splitlines():
            if re.match(r"^\|\s*#\s*\|\s*Key\s*\|\s*Range\s*\|\s*Default\s*\|\s*Stored\s*\|", line):
                in_table = True
                continue
            if in_table:
                if not line.startswith("|"):
                    in_table = False
                    continue
                cols = [c.strip() for c in line.strip().strip("|").split("|")]
                if len(cols) < 5 or cols[0].startswith("---"):
                    continue
                if not cols[0].isdigit():
                    continue
                key = cols[1].strip("` ")
                rng_m = re.match(r"(-?\d+)\.\.(-?\d+)", cols[2])
                if rng_m:
                    p_min, p_max = int(rng_m.group(1)), int(rng_m.group(2))
                else:
                    # Choice list such as "1, 2, 4, 8" or "2, 4, or 8".
                    head = cols[2].split("(", 1)[0]
                    nums = [int(n) for n in re.findall(r"-?\d+", head)]
                    p_min, p_max = (min(nums), max(nums)) if nums else (None, None)
                def_m = re.match(r"(-?\d+)", cols[3])
                stored = cols[4].lower().startswith("yes")
                params.append({
                    "index": int(cols[0]),
                    "key": key,
                    "min": p_min,
                    "max": p_max,
                    "default": int(def_m.group(1)) if def_m else None,
                    "stored": stored,
                })

        names = [n.strip("` ") for n in names_part.split(",")]
        for i, name in enumerate(names):
            mid = ids[i] if i < len(ids) else (ids[0] if len(ids) == 1 else None)
            out[name] = {"id": mid, "version": version, "params": params}
    return out


def check_methods_doc_parity(root: Path, derived: dict) -> list[str]:
    errors = []
    doc_methods = parse_methods_doc(root)
    doc_ids = {v["id"]: k for k, v in doc_methods.items() if v["id"] is not None}

    # Static check: every compiled method ID in method_ids.hpp appears in docs/format/methods.md.
    for mid, cname in sorted(derived["method_ids"]["id_map"].items()):
        if mid not in doc_ids:
            errors.append(
                f"docs/format/methods.md: missing heading for method_ids.hpp entry '{cname}' (0x{mid:04X})"
            )

    # Live check: when --packer is given, compare every available method's ID, version,
    # and codec/filter ParamSpec table against docs/format/methods.md.
    live = derived.get("live")
    if live and "methods_detail" in live:
        for m in live["methods_detail"]:
            if m.get("availability") != "available":
                continue
            key = m["key"]
            if key not in doc_methods:
                errors.append(f"docs/format/methods.md: missing section for available method '{key}'")
                continue
            dm = doc_methods[key]
            if dm["id"] != m["id"]:
                errors.append(
                    f"docs/format/methods.md: '{key}' id 0x{dm['id'] or 0:04X} != live 0x{m['id']:04X}"
                )
            if dm["version"] != m["version"]:
                errors.append(
                    f"docs/format/methods.md: '{key}' version {dm['version']} != live {m['version']}"
                )
            if m.get("kind") in ("codec", "filter"):
                live_params = m.get("parameters", [])
                doc_params = dm["params"]
                if len(live_params) != len(doc_params):
                    errors.append(
                        f"docs/format/methods.md: '{key}' documents {len(doc_params)} parameters "
                        f"but live code has {len(live_params)}"
                    )
                    continue
                for idx, (lp, dp) in enumerate(zip(live_params, doc_params)):
                    if dp["index"] != idx or dp["key"] != lp["key"]:
                        errors.append(
                            f"docs/format/methods.md: '{key}' param #{idx} is '{dp['key']}' "
                            f"(#{dp['index']}), live is '{lp['key']}'"
                        )
                    if dp["min"] != lp["min"] or dp["max"] != lp["max"]:
                        errors.append(
                            f"docs/format/methods.md: '{key}.{lp['key']}' range "
                            f"{dp['min']}..{dp['max']} != live {lp['min']}..{lp['max']}"
                        )
                    if dp["default"] != lp["default"]:
                        errors.append(
                            f"docs/format/methods.md: '{key}.{lp['key']}' default "
                            f"{dp['default']} != live {lp['default']}"
                        )
                    if dp["stored"] != bool(lp["stored"]):
                        errors.append(
                            f"docs/format/methods.md: '{key}.{lp['key']}' stored={dp['stored']} "
                            f"!= live stored={bool(lp['stored'])}"
                        )
    return errors


def check_formats_table_parity(root: Path, live: dict | None) -> list[str]:
    errors = []
    ftxt = (root / "docs" / "formats.md").read_text(encoding="utf-8")

    # Parse category summary table and full format rows.
    cat_summary: dict[str, int] = {}
    for m in re.finditer(r"^\|\s*([^|`][^|]*?)\s*\|\s*(\d+)\s*\|$", ftxt, re.M):
        cat = m.group(1).strip()
        if cat != "Category":
            cat_summary[cat] = int(m.group(2))

    doc_rows: dict[str, dict] = {}
    cat_actual: dict[str, int] = {}
    current_cat: str | None = None
    for line in ftxt.splitlines():
        hm = re.match(r"^##\s+(.+?)\s*$", line)
        if hm:
            current_cat = hm.group(1).strip()
            continue
        if not line.startswith("| `") or current_cat is None:
            continue
        cols = [c.strip() for c in re.split(r"(?<!\\)\|", line.strip().strip("|"))]
        if len(cols) < 4:
            continue
        key = cols[0].strip("` ")
        basis = cols[2]
        exts = cols[3].replace("\\|", "|")
        doc_rows[key] = {"category": current_cat, "basis": basis, "extensions": exts}
        cat_actual[current_cat] = cat_actual.get(current_cat, 0) + 1

    if cat_summary != cat_actual:
        errors.append(f"docs/formats.md: category summary counts {cat_summary} != actual rows {cat_actual}")

    if live and "formats_rows" in live:
        live_rows = {
            r["key"]: {
                "category": r["category"],
                "basis": r["basis"],
                "extensions": r.get("extensions", ""),
            }
            for r in live["formats_rows"]
        }
        missing = sorted(set(live_rows) - set(doc_rows))
        extra = sorted(set(doc_rows) - set(live_rows))
        if missing:
            errors.append(f"docs/formats.md: missing {len(missing)} keys from live `packer formats`: {missing[:10]}")
        if extra:
            errors.append(f"docs/formats.md: {len(extra)} keys absent from live `packer formats`: {extra[:10]}")
        mismatches = 0
        for k in sorted(set(live_rows) & set(doc_rows)):
            if live_rows[k] != doc_rows[k]:
                mismatches += 1
                if mismatches <= 10:
                    errors.append(
                        f"docs/formats.md: row '{k}' mismatch: doc={doc_rows[k]} != live={live_rows[k]}"
                    )
        if mismatches > 10:
            errors.append(f"docs/formats.md: ... and {mismatches - 10} more row mismatches")
    return errors


def check_commit_hashes(root: Path) -> list[str]:
    if not (root / ".git").exists():
        return []
    sh = subprocess.run(["git", "-C", str(root), "rev-parse", "--is-shallow-repository"],
                        capture_output=True, text=True)
    if sh.returncode != 0 or sh.stdout.strip() == "true":
        return []
    # Collect upstream dependency commit hashes pinned in dependencies/manifest.cmake.
    manifest_txt = (root / "dependencies" / "manifest.cmake").read_text(encoding="utf-8")
    upstream_hex = set()
    for m in re.finditer(r"\b([0-9a-f]{7,40})\b", manifest_txt):
        tok = m.group(1)
        upstream_hex.add(tok[:7])
        upstream_hex.add(tok)

    # Require cited commits to be reachable from `origin` when an `origin` remote exists.
    has_origin = (
        subprocess.run(
            ["git", "-C", str(root), "remote", "get-url", "origin"],
            capture_output=True,
            text=True,
        ).returncode
        == 0
    )
    origin_short7: set[str] = set()
    if has_origin:
        rv = subprocess.run(
            ["git", "-C", str(root), "rev-list", "--remotes=origin"],
            capture_output=True,
            text=True,
        )
        origin_commits = {line.strip() for line in rv.stdout.splitlines() if line.strip()} if rv.returncode == 0 else set()
        if not origin_commits:
            return ["git: remote 'origin' has no fetched remote-tracking refs under refs/remotes/origin"]
        origin_short7 = {s[:7] for s in origin_commits}

    errors = []
    # Match 7-char short git commit hashes (containing both digit and hex letter a-f).
    short_hash_re = re.compile(r"(?<![0-9a-fA-F/._-])([0-9a-f]{7})(?![0-9a-fA-F])")
    checked_cache: dict[str, tuple[bool, str]] = {}
    for f in all_markdown_files(root):
        for idx, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            for m in short_hash_re.finditer(line):
                h = m.group(1)
                if h == "ed25519" or h in upstream_hex:
                    continue
                if not (any(c.isdigit() for c in h) and any(c in "abcdef" for c in h)):
                    continue
                # Skip explicit SHA-256 prefixes (e.g. `1234567...`) or URLs.
                after = line[m.end():m.end() + 3]
                before = line[max(0, m.start() - 30):m.start()]
                if after == "..." or "http://" in before or "https://" in before:
                    continue
                if h not in checked_cache:
                    if has_origin:
                        if h in origin_short7:
                            checked_cache[h] = (True, "")
                        else:
                            rp = subprocess.run(
                                ["git", "-C", str(root), "rev-parse", "--verify", "--quiet", f"{h}^{{commit}}"],
                                capture_output=True,
                                text=True,
                            )
                            if rp.returncode == 0:
                                full = rp.stdout.strip()
                                checked_cache[h] = (
                                    False,
                                    f"exists locally ({full[:12]}) but is not reachable from origin",
                                )
                            else:
                                checked_cache[h] = (False, "not found in git history")
                    else:
                        r = subprocess.run(
                            ["git", "-C", str(root), "cat-file", "-e", f"{h}^{{commit}}"],
                            capture_output=True,
                        )
                        checked_cache[h] = (r.returncode == 0, "not found in git history")
                ok, reason = checked_cache[h]
                if not ok:
                    errors.append(f"{f.relative_to(root)}:{idx}: cited commit hash '{h}' {reason}")
    return errors


TEST_COUNTS_GENERATED_MARKER = (
    "<!-- Generated by scripts/check-docs-counts.py --write-test-counts; do not edit by hand. -->"
)


def parse_test_counts_report(root: Path) -> dict:
    p = root / "docs" / "reports" / "test-counts.md"
    if not p.is_file():
        raise RuntimeError("docs/reports/test-counts.md is missing")
    txt = p.read_text(encoding="utf-8")
    if TEST_COUNTS_GENERATED_MARKER not in txt:
        raise RuntimeError("docs/reports/test-counts.md is missing its generated marker")
    m_fast = re.search(r"^\|\s*`fast`\s*\|\s*(\d+)\s*\|", txt, re.M)
    m_full = re.search(r"^\|\s*`fast\\\|full`\s*\|\s*(\d+)\s*\|", txt, re.M)
    m_total = re.search(r"^\|\s*total\s*\|\s*(\d+)\s*\|", txt, re.M)
    if not (m_fast and m_full and m_total):
        raise RuntimeError("docs/reports/test-counts.md is missing fast/full_tier/total table rows")
    return {
        "fast": int(m_fast.group(1)),
        "full_tier": int(m_full.group(1)),
        "total": int(m_total.group(1)),
    }


def write_test_counts_report(path: Path, ctest_info: dict, version: str) -> None:
    fast_n = ctest_info["fast"]
    full_tier_n = ctest_info["full_tier"]
    total_n = ctest_info["total"]
    if fast_n is None or full_tier_n is None or total_n is None:
        raise RuntimeError("Cannot write test-counts.md without complete CTest counts")
    full_label_n = full_tier_n - fast_n + 1  # full.Fuzz.GenerateSeeds carries both fast and full
    lines = [
        TEST_COUNTS_GENERATED_MARKER,
        "",
        "# CTest Suite Counts",
        "",
        f"Headline `win-release` CTest counts for Packer `{version}` (generated from CTest, never hand-edited):",
        "",
        "| Label / Scope | Tests |",
        "|---|---:|",
        f"| `fast` | {fast_n} |",
        f"| `fast\\|full` | {full_tier_n} |",
        f"| total | {total_n} |",
        "",
        f"- `full` label count: `{full_label_n}` (`full.Fuzz.GenerateSeeds` carries both `fast` and `full` labels).",
        f"- `extended` tests beyond `fast|full`: `{total_n - full_tier_n}` (includes `extended.RoundTrip.Over4GiB`).",
        "- Regenerate with: `python scripts/check-docs-counts.py --build-dir build/win-release --write-test-counts docs/reports/test-counts.md`.",
        "",
    ]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines), encoding="utf-8")


def check_test_counts_against(
    recorded: dict, live_ctest: dict, *, strict: bool = False
) -> list[str]:
    errors: list[str] = []
    if live_ctest.get("full_tier") is None or live_ctest.get("fast") is None:
        return errors
    for key in ("full_tier", "fast"):
        got = live_ctest[key]
        want = recorded[key]
        if strict and got != want:
            errors.append(
                f"docs/reports/test-counts.md: {key}={want} != live win-release {key}={got} "
                f"(regenerate with --write-test-counts)"
            )
        elif not strict and got < want:
            errors.append(
                f"docs/reports/test-counts.md: live win-release {key}={got} dropped below recorded {key}={want}"
            )
    return errors


def self_test_stated_counts() -> int:
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        for i, rel in enumerate(("a.cpp", "gui/b.cpp", "gui/b.hpp")):
            (root / "src" / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / "src" / rel).write_text(f"// {i}\n", encoding="utf-8")
        targets = ["index", "gui_files"]

        def errors(files: str, fuzz: str, names: str) -> list[str]:
            for rel in {*SOURCE_COUNT_STATEMENTS, *FUZZ_COUNT_STATEMENTS}:
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / rel).write_text(
                    f"over all {files} `.cpp` files under `src/`, 9 targets then\n"
                    f"{fuzz} libFuzzer targets ({names})\n"
                    f"{fuzz} fuzz targets under AddressSanitizer\n"
                    f"| Fuzzing | {fuzz} targets: index and GUI files |\n",
                    encoding="utf-8",
                )
            return (
                check_stated_counts(root, SOURCE_COUNT_STATEMENTS, count_source_files(root), "source files")
                + check_stated_counts(root, FUZZ_COUNT_STATEMENTS, len(targets), "fuzz targets")
                + check_fuzz_name_lists(root, targets)
            )

        both = "`index`, `gui_files`"
        cases = [
            ("right numbers", ("2", "Two", both), 0),
            ("one source file too few", ("1", "2", both), len(SOURCE_COUNT_STATEMENTS)),
            ("one fuzz target too few", ("2", "one", both), len(FUZZ_COUNT_STATEMENTS)),
            ("a fuzz target missing from the list", ("2", "2", "`index`"), len(FUZZ_NAME_LISTS)),
            ("no source file number", ("the", "2", both), len(SOURCE_COUNT_STATEMENTS)),
            ("no list of names", ("2", "2", "see below"), len(FUZZ_NAME_LISTS)),
        ]
        for name, texts, want in cases:
            got = errors(*texts)
            if len(got) != want:
                print(f"SELF-TEST FAIL: {name}: {len(got)} errors instead of {want}: {got}", file=sys.stderr)
                return 1
    print(f"check-docs-counts self-test PASSED ({len(cases)} cases of source file and fuzz target counts).")
    return 0


def self_test_commit_hashes() -> int:
    import tempfile

    def make_commit_matching(repo: Path, filename: str, base_msg: str) -> str:
        # Ensure the 7-char short SHA contains both a digit and a hex letter a-f.
        for i in range(200):
            (repo / filename).write_text(f"{base_msg} {i}\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", filename], check=True, capture_output=True)
            if i == 0:
                subprocess.run(
                    ["git", "-C", str(repo), "commit", "-m", f"{base_msg} {i}"],
                    check=True,
                    capture_output=True,
                )
            else:
                subprocess.run(
                    ["git", "-C", str(repo), "commit", "--amend", "-m", f"{base_msg} {i}"],
                    check=True,
                    capture_output=True,
                )
            sha = subprocess.check_output(
                ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True
            ).strip()
            h7 = sha[:7]
            if any(c.isdigit() for c in h7) and any(c in "abcdef" for c in h7):
                return h7
        raise RuntimeError(f"Could not produce mixed-hex 7-char commit hash for {base_msg}")

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        origin = tmp / "origin.git"
        work = tmp / "work"
        subprocess.run(["git", "init", "--bare", str(origin)], check=True, capture_output=True)
        subprocess.run(["git", "clone", str(origin), str(work)], check=True, capture_output=True)
        subprocess.run(["git", "-C", str(work), "config", "user.name", "Self Test"], check=True, capture_output=True)
        subprocess.run(
            ["git", "-C", str(work), "config", "user.email", "selftest@example.invalid"],
            check=True,
            capture_output=True,
        )
        (work / "dependencies").mkdir(parents=True, exist_ok=True)
        (work / "dependencies" / "manifest.cmake").write_text("# empty\n", encoding="utf-8")
        (work / "docs").mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "-C", str(work), "add", "dependencies/manifest.cmake"], check=True, capture_output=True)
        pushed_h = make_commit_matching(work, "pushed.txt", "pushed commit")
        subprocess.run(
            ["git", "-C", str(work), "push", "origin", "HEAD:refs/heads/main"],
            check=True,
            capture_output=True,
        )
        local_h = make_commit_matching(work, "local.txt", "local only commit")
        if local_h == pushed_h:
            raise RuntimeError("Unexpected hash collision in self-test")

        # Case 1: pushed commit passes.
        (work / "docs" / "sample.md").write_text(f"Published commit `{pushed_h}`.\n", encoding="utf-8")
        e1 = check_commit_hashes(work)
        if e1:
            print(f"SELF-TEST FAIL: pushed commit '{pushed_h}' rejected: {e1}", file=sys.stderr)
            return 1

        # Case 2: planted local-only commit fails with origin-reachability error.
        (work / "docs" / "sample.md").write_text(f"Unpushed commit `{local_h}`.\n", encoding="utf-8")
        e2 = check_commit_hashes(work)
        if not any("not reachable from origin" in err for err in e2):
            print(f"SELF-TEST FAIL: local-only commit '{local_h}' was not rejected: {e2}", file=sys.stderr)
            return 1

        # Case 3: nonexistent commit fails with not found error.
        (work / "docs" / "sample.md").write_text("Missing commit `dead012`.\n", encoding="utf-8")
        e3 = check_commit_hashes(work)
        if not any("not found in git history" in err for err in e3):
            print(f"SELF-TEST FAIL: missing commit 'dead012' was not rejected: {e3}", file=sys.stderr)
            return 1

        # Case 4: generated test-counts report parsing and strict/non-strict gating.
        tc_dir = work / "docs" / "reports"
        tc_dir.mkdir(parents=True, exist_ok=True)
        tc_path = tc_dir / "test-counts.md"
        tc_path.write_text("# Unmarked\n| `fast` | 10 |\n| `fast|full` | 12 |\n| total | 13 |\n", encoding="utf-8")
        try:
            parse_test_counts_report(work)
        except RuntimeError as exc:
            if "marker" not in str(exc):
                print(f"SELF-TEST FAIL: unexpected marker error: {exc}", file=sys.stderr)
                return 1
        else:
            print("SELF-TEST FAIL: test-counts.md without generated marker was accepted", file=sys.stderr)
            return 1
        tc_path.write_text(
            f"{TEST_COUNTS_GENERATED_MARKER}\n| `fast` | 10 |\n| `fast|full` | 12 |\n| total | 13 |\n",
            encoding="utf-8",
        )
        try:
            parse_test_counts_report(work)
        except RuntimeError as exc:
            if "table rows" not in str(exc):
                print(f"SELF-TEST FAIL: unexpected unescaped-pipe error: {exc}", file=sys.stderr)
                return 1
        else:
            print("SELF-TEST FAIL: test-counts.md with unescaped fast|full pipe was accepted", file=sys.stderr)
            return 1
        write_test_counts_report(tc_path, {"fast": 10, "full_tier": 12, "total": 13}, "0.0.0")
        if "| `fast\\|full` | 12 |" not in tc_path.read_text(encoding="utf-8"):
            print("SELF-TEST FAIL: generated test-counts.md did not escape fast|full pipe", file=sys.stderr)
            return 1
        rec = parse_test_counts_report(work)
        if rec != {"fast": 10, "full_tier": 12, "total": 13}:
            print(f"SELF-TEST FAIL: unexpected parsed test counts: {rec}", file=sys.stderr)
            return 1
        if check_test_counts_against(rec, {"fast": 10, "full_tier": 12}, strict=True):
            print("SELF-TEST FAIL: exact test counts rejected in strict mode", file=sys.stderr)
            return 1
        if not check_test_counts_against(rec, {"fast": 9, "full_tier": 12}, strict=False):
            print("SELF-TEST FAIL: dropped fast test count was accepted", file=sys.stderr)
            return 1
        if check_test_counts_against(rec, {"fast": 11, "full_tier": 13}, strict=False):
            print("SELF-TEST FAIL: added test count rejected in non-strict mode", file=sys.stderr)
            return 1
        if not check_test_counts_against(rec, {"fast": 11, "full_tier": 13}, strict=True):
            print("SELF-TEST FAIL: mismatched test count accepted in strict mode", file=sys.stderr)
            return 1

        print(
            f"check-docs-counts self-test PASSED "
            f"(pushed {pushed_h} accepted; local-only {local_h} and missing dead012 rejected; "
            f"test-counts marker and strict/non-strict gating verified)."
        )
        return 0


def check_docs(root: Path, derived: dict, packer_path: Path | None) -> list[str]:
    errors = []
    ver = derived["version"]
    deps = derived["dependencies"]
    mids = derived["method_ids"]
    reenc = derived["content_reencoders"]
    fuzz_n = len(derived["fuzz_targets"])
    refs = derived["reference_archives"]
    cov = derived["coverage"]
    benches = derived["benchmarks"]
    live = derived.get("live")
    ctest_info = derived.get("ctest")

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
    fm = re.search(r"Content identification \(\[docs/optimizer\.md\]\(optimizer\.md\)\) reports (\d+) formats\.", ftxt)
    row_count = len(re.findall(r"^\| `[^`]+` \|", ftxt, re.M))
    if not fm:
        errors.append("docs/formats.md: missing 'Content identification ([docs/optimizer.md](optimizer.md)) reports N formats.' header")
    else:
        hdr_n = int(fm.group(1))
        if hdr_n != row_count:
            errors.append(f"docs/formats.md: header reports {hdr_n} formats but table has {row_count} rows")
        if formats_n is not None and hdr_n != formats_n:
            errors.append(f"docs/formats.md: reports {hdr_n} formats but live packer reports {formats_n}")
        if formats_n is None:
            formats_n = hdr_n

    fmt_comma = f"{formats_n:,}"

    def require(rel: str, pattern: str, desc: str):
        txt = (root / rel).read_text(encoding="utf-8")
        if not re.search(pattern, txt, re.M):
            errors.append(f"{rel}: missing/mismatched {desc} (expected pattern: {pattern})")

    def forbid(rel: str, pattern: str, desc: str):
        txt = (root / rel).read_text(encoding="utf-8")
        for idx, line in enumerate(txt.splitlines(), 1):
            if re.search(pattern, line):
                errors.append(f"{rel}:{idx}: stale {desc}: {line.strip()}")

    # 2. README.md core counts and contextual dependency phrasing
    require("README.md", rf"\*\*{re.escape(fmt_comma)} recognized formats\*\*", f"{fmt_comma} recognized formats")
    require("README.md", rf"\*\*{mids['codecs']} codecs\*\*", f"{mids['codecs']} codecs")
    require("README.md", rf"\*\*{mids['filters']} reversible block filters\*\*", f"{mids['filters']} block filters")
    require("README.md", rf"{mids['transforms']} reversible stream transforms", f"{mids['transforms']} stream transforms")
    require("README.md", rf"{mids['stream_rebuilders']} bit-exact stream rebuilders", f"{mids['stream_rebuilders']} stream rebuilders")
    require("README.md", rf"{reenc} content-fidelity", f"{reenc} content-fidelity re-encoders")
    require(
        "README.md",
        rf"all {deps['shipped']} shipped third-party libraries \({deps['shipped_engine']} engine \+ {deps['shipped_gui']} GUI; {deps['pinned']} pinned including test-only GoogleTest\)",
        "Security section dependency counts",
    )
    require(
        "README.md",
        rf"All {deps['pinned']} pinned third-party libraries \({deps['shipped']} shipped plus test-only GoogleTest\)",
        "Building section dependency counts",
    )
    require(
        "README.md",
        rf"\({deps['pinned']} pinned: {deps['shipped']} shipped, {deps['test_only']} test-only\)",
        "Repository structure dependency counts",
    )
    require(
        "README.md",
        rf"statically link {deps['shipped']} permissive third-party libraries \({deps['shipped_engine']} engine \+ {deps['shipped_gui']} GUI:[^)]+GoogleTest is pinned as a {deps['pinned']}th test-only dependency\)",
        "License section dependency counts",
    )
    errors.extend(check_stated_counts(root, FUZZ_COUNT_STATEMENTS, fuzz_n, "fuzz targets"))
    errors.extend(check_fuzz_name_lists(root, derived["fuzz_targets"]))
    errors.extend(check_stated_counts(root, SOURCE_COUNT_STATEMENTS, derived["source_files"], "source files"))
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
    forbid("README.md", r"beats `7-Zip -mx=9` on creation time.*silesia", "unsupported Silesia creation-time win claim")

    # 3. Built-in Profiles table vs live `packer profiles show`
    if live and "profile_specs" in live:
        readme_txt = (root / "README.md").read_text(encoding="utf-8")
        for pname, spec in live["profile_specs"].items():
            pat = rf"\|\s*\*\*`{re.escape(pname)}`\*\*[^|]*\|\s*`{re.escape(spec['objective'])}`[^|]*\|\s*{spec['solid_mib']} MiB\s*\|"
            if not re.search(pat, readme_txt):
                errors.append(
                    f"README.md: Built-in Profiles row for '{pname}' does not match live code "
                    f"(objective={spec['objective']}, solid_mib={spec['solid_mib']})"
                )

    # 4. Single generated CTest counts report (docs/reports/test-counts.md)
    tc_recorded: dict | None = None
    try:
        tc_recorded = parse_test_counts_report(root)
    except RuntimeError as exc:
        errors.append(str(exc))
    require(
        "README.md",
        r"\[docs/reports/test-counts\.md\]\(docs/reports/test-counts\.md\)",
        "link to generated docs/reports/test-counts.md",
    )
    require(
        "docs/feature-coverage-matrix.md",
        r"\[docs/reports/test-counts\.md\]\(reports/test-counts\.md\)",
        "link to generated reports/test-counts.md",
    )
    forbid(
        "README.md",
        r"\b\d+ fast/full tests on `win-release`",
        "duplicated live win-release test count (use docs/reports/test-counts.md)",
    )
    forbid(
        "docs/feature-coverage-matrix.md",
        r"`ctest --preset win-release-full` runs \d+ fast/full tests",
        "duplicated live win-release test count (use docs/reports/test-counts.md)",
    )
    if tc_recorded and ctest_info and ctest_info["is_win_release_headline"] and ctest_info["full_tier"] is not None:
        errors.extend(
            check_test_counts_against(
                tc_recorded,
                ctest_info,
                strict=bool(derived.get("strict_test_counts")),
            )
        )

    # 5. Live `packer selftest` counts
    if live and "selftest" in live:
        st = live["selftest"]
        st_phrase = rf"{st['passed']} passed, {st['failed']} failed, {st['skipped']} skipped"
        require("README.md", st_phrase, f"selftest result ({st_phrase})")
        require("docs/feature-coverage-matrix.md", st_phrase, f"selftest result ({st_phrase})")

    # 6. Coverage figures synced from docs/reports/coverage.md (quoted to one decimal place)
    def fmt1(pct: str) -> str:
        return str(Decimal(pct).quantize(Decimal("0.1"), rounding=ROUND_HALF_UP))

    line_1 = fmt1(cov["line_pct"])
    fn_1 = fmt1(cov["function_pct"])
    reg_1 = fmt1(cov["region_pct"])
    br_1 = fmt1(cov["branch_pct"])
    cov_lines = f"{cov['total_lines']:,}"
    require(
        "README.md",
        rf"{re.escape(line_1)}% line coverage, {re.escape(fn_1)}% function coverage, "
        rf"{re.escape(reg_1)}% region coverage, and {re.escape(br_1)}% branch coverage "
        rf"across `{re.escape(cov_lines)}` lines in `src/`"
        + (rf" \({cov['tests']} tests" if cov["tests"] is not None else ""),
        "README.md coverage figures matching docs/reports/coverage.md",
    )
    require(
        "docs/reports/security-assessment.md",
        rf"{re.escape(line_1)}% of lines, {re.escape(fn_1)}% of functions, "
        rf"{re.escape(reg_1)}% of regions, {re.escape(br_1)}% of branches",
        "security-assessment.md coverage figures matching docs/reports/coverage.md",
    )
    require(
        "docs/feature-coverage-matrix.md",
        rf"`{re.escape(line_1)}%` of lines, `{re.escape(fn_1)}%` of functions, "
        rf"`{re.escape(reg_1)}%` of regions, `{re.escape(br_1)}%` of branches",
        "feature-coverage-matrix.md coverage figures matching docs/reports/coverage.md",
    )

    # 7. Benchmark headline rows in README.md synced from docs/benchmarks.md
    readme_txt = (root / "README.md").read_text(encoding="utf-8")
    for cname, b in benches.items():
        raw_s = f"{b['raw_bytes']:,}"
        pm_s = f"{b['packer_max']['size']:,}"
        pm_r = re.escape(b["packer_max"]["ratio"])
        ext_s = f"{b['best_ext']['size']:,}"
        ext_r = re.escape(b["best_ext"]["ratio"])
        diff_s = re.escape(b["diff_pct"])
        row_pat = (
            rf"\|\s*\*\*`{re.escape(cname)}`\*\*[^|]*\|\s*{re.escape(raw_s)} B\s*\|"
            rf"\s*\*\*{re.escape(pm_s)} B\*\*\s*\({pm_r}\)[^|]*\|"
            rf"[^|]*{re.escape(ext_s)} B\s*\({ext_r}\)[^|]*\|"
            rf"\s*\*\*{diff_s}\*\*"
        )
        if not re.search(row_pat, readme_txt):
            errors.append(
                f"README.md: benchmark row for '{cname}' does not match docs/benchmarks.md "
                f"(raw={raw_s}, packer={pm_s} {b['packer_max']['ratio']}, best={ext_s} {b['best_ext']['ratio']}, diff={b['diff_pct']})"
            )

    # 8. CONTRIBUTING.md, SECURITY.md, CHANGELOG.md, docs/README.md, docs/user-manual.md, feature matrix
    require(
        "CONTRIBUTING.md",
        rf"{deps['pinned']} third-party dependencies \({deps['shipped']} shipped plus test-only GoogleTest\)",
        f"{deps['pinned']} pinned / {deps['shipped']} shipped dependencies",
    )
    forbid("CONTRIBUTING.md", r"\b24 third-party dependencies", "24 dependencies count")
    major_minor = ".".join(ver.split(".")[:2])
    require("SECURITY.md", rf"`{re.escape(major_minor)}\.x`", f"supported series {major_minor}.x")
    require("SECURITY.md", rf"packer-{re.escape(ver)}-windows-x64\.zip", f"SECURITY.md version {ver} package name")
    require("CHANGELOG.md", r"^## \[Unreleased\]", "[Unreleased] section referenced by CONTRIBUTING.md")
    require("CHANGELOG.md", rf"^## \[{re.escape(ver)}\]", f"CHANGELOG.md section [{ver}]")
    require("docs/README.md", rf"{re.escape(fmt_comma)} file formats", f"{fmt_comma} formats")
    require("docs/README.md", rf"{mids['codecs']} codecs, {mids['filters']} block filters, and {mids['transforms']} stream transforms", "method counts")
    require("docs/README.md", rf"{deps['pinned']} pinned third-party libraries \({deps['shipped']} shipped \+ {deps['test_only']} test-only\)", "dependency counts")
    require("docs/README.md", rf"{refs['total']} permanent", f"{refs['total']} reference archives")
    forbid("docs/README.md", r"\b15 codecs\b|\b10 block filters\b|\b10 stream transforms\b|\b24 pinned\b|\b1,972\b", "stale counts")
    require("docs/user-manual.md", rf"Packer version {re.escape(ver)}\b", f"user manual version {ver}")
    require("docs/user-manual.md", rf"packer-{re.escape(ver)}-windows-x64\.zip", f"user manual zip version {ver}")
    require("docs/user-manual.md", rf"packer-{re.escape(ver)}-linux-x64\.tar\.gz", f"user manual linux tarball version {ver}")
    require("docs/format/compatibility.md", rf"^\|\s*{re.escape(ver)}\s*\|", f"compatibility table row for {ver}")
    require("docs/feature-coverage-matrix.md", rf"{mids['codecs']} block codecs", f"{mids['codecs']} block codecs")
    require("docs/feature-coverage-matrix.md", rf"{mids['filters']} block filters", f"{mids['filters']} block filters")
    require("docs/feature-coverage-matrix.md", rf"{mids['transforms']} stream transforms", f"{mids['transforms']} stream transforms")
    require("docs/feature-coverage-matrix.md", rf"{re.escape(fmt_comma)} formats", f"{fmt_comma} formats")
    require("docs/feature-coverage-matrix.md", rf"{profiles_n} built-in profiles", f"{profiles_n} built-in profiles")

    # 9. CLI --help / <cmd> --help / docs/cli.md parity
    if live and packer_path is not None:
        errors.extend(check_cli_help_parity(root, packer_path, live["help_text"]))

    # 10. Methods doc parity (static IDs + live parameter tables) and formats.md row parity
    errors.extend(check_methods_doc_parity(root, derived))
    errors.extend(check_formats_table_parity(root, live))

    # 11. Optional CI-generated metrics JSON cross-check
    ci_metrics = derived.get("ci_metrics")
    if ci_metrics and tc_recorded:
        if "win_release_full" in ci_metrics and "win_release_fast" in ci_metrics:
            errors.extend(
                check_test_counts_against(
                    tc_recorded,
                    {
                        "full_tier": ci_metrics["win_release_full"],
                        "fast": ci_metrics["win_release_fast"],
                    },
                    strict=True,
                )
            )

    # 12. All relative Markdown links, D-/L- anchors, dangling spec refs, and cited commit hashes
    errors.extend(check_links(root))
    errors.extend(check_anchors(root))
    errors.extend(check_dangling_spec_refs(root))
    errors.extend(check_commit_hashes(root))
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source", type=Path, default=ROOT, help="repository root")
    ap.add_argument("--packer", type=Path, help="path to built packer executable")
    ap.add_argument("--build-dir", type=Path, help="path to CMake build directory for CTest count verification")
    ap.add_argument("--ctest", default="ctest", help="path to ctest executable")
    ap.add_argument("--run-selftest", action="store_true", help="also run `packer selftest --json`")
    ap.add_argument("--ci-metrics", type=Path, help="optional CI-generated test/coverage metrics JSON to cross-check")
    ap.add_argument("--write-metrics", type=Path, help="write derived CTest/coverage/live metrics JSON to this path")
    ap.add_argument("--write-test-counts", type=Path, help="write generated CTest suite counts markdown report")
    ap.add_argument(
        "--strict-test-counts",
        action="store_true",
        help="require exact equality between docs/reports/test-counts.md and live win-release CTest counts",
    )
    ap.add_argument("--self-test", action="store_true", help="self-test the stated-count, commit-hash origin reachability and test-counts gates")
    ap.add_argument("--check", action="store_true", help="fail if documentation drifts or links break")
    ap.add_argument("--json", action="store_true", help="print derived counts as JSON")
    a = ap.parse_args()

    if a.self_test:
        rc = self_test_stated_counts() or self_test_commit_hashes()
        if rc != 0 or (not a.check and not a.json and not a.write_metrics and not a.write_test_counts):
            return rc

    root = a.source.resolve()
    derived = {
        "version": parse_version(root),
        "dependencies": parse_dependencies(root),
        "method_ids": parse_method_ids(root),
        "content_reencoders": parse_content_reencoders(root),
        "fuzz_targets": parse_fuzz_targets(root),
        "source_files": count_source_files(root),
        "reference_archives": count_reference_archives(root),
        "coverage": parse_coverage_report(root),
        "benchmarks": parse_benchmarks_doc(root),
    }
    packer_resolved = a.packer.resolve() if a.packer else None
    if packer_resolved:
        derived["live"] = query_packer(packer_resolved, a.run_selftest)
    if a.build_dir:
        derived["ctest"] = query_ctest(a.build_dir.resolve(), a.ctest)
    if a.ci_metrics:
        derived["ci_metrics"] = json.loads(a.ci_metrics.resolve().read_text(encoding="utf-8"))
    if a.strict_test_counts:
        derived["strict_test_counts"] = True

    if a.write_test_counts:
        if "ctest" not in derived:
            raise RuntimeError("--write-test-counts requires --build-dir")
        write_test_counts_report(a.write_test_counts.resolve(), derived["ctest"], derived["version"])

    if a.write_metrics:
        metrics_out = {
            "version": derived["version"],
            "coverage": derived["coverage"],
        }
        if "ctest" in derived:
            metrics_out["ctest"] = derived["ctest"]
            if derived["ctest"].get("is_win_release_headline"):
                metrics_out["win_release_full"] = derived["ctest"]["full_tier"]
                metrics_out["win_release_fast"] = derived["ctest"]["fast"]
        if "live" in derived:
            metrics_out["formats"] = derived["live"]["formats"]
            metrics_out["profiles"] = derived["live"]["profiles"]
            if "selftest" in derived["live"]:
                metrics_out["selftest"] = derived["live"]["selftest"]
        a.write_metrics.parent.mkdir(parents=True, exist_ok=True)
        a.write_metrics.write_text(json.dumps(metrics_out, indent=2) + "\n", encoding="utf-8")

    if a.json:
        out = dict(derived)
        out["method_ids"] = {k: v for k, v in derived["method_ids"].items() if k != "id_map"}
        if "live" in out:
            out["live"] = {
                k: v for k, v in out["live"].items() if k not in ("help_text", "formats_rows", "methods_detail")
            }
        print(json.dumps(out, indent=2))
    elif not a.check:
        deps = derived["dependencies"]
        mids = derived["method_ids"]
        refs = derived["reference_archives"]
        cov = derived["coverage"]
        print(f"version:            {derived['version']}")
        print(f"dependencies:       {deps['pinned']} pinned ({deps['shipped']} shipped: {deps['shipped_engine']} engine + {deps['shipped_gui']} GUI, {deps['test_only']} test-only)")
        print(f"codecs (compiled):  {mids['codecs']}")
        print(f"filters (compiled): {mids['filters']}")
        print(f"transforms:         {mids['transforms']} ({mids['stream_rebuilders']} stream rebuilders)")
        print(f"content reencoders: {derived['content_reencoders']}")
        print(f"fuzz targets:       {len(derived['fuzz_targets'])} ({', '.join(derived['fuzz_targets'])})")
        print(f"source files:       {derived['source_files']} .cpp files under src/")
        set_desc = " + ".join(f"{n} {k}" for k, n in refs.get("sets", {}).items())
        print(f"reference archives: {refs['total']} ({set_desc})")
        print(f"coverage report:    {cov['line_pct']}% line, {cov['function_pct']}% fn, {cov['region_pct']}% region, {cov['branch_pct']}% branch ({cov['total_lines']:,} lines, {cov['tests']} tests)")
        print(f"benchmarks corpora: {len(derived['benchmarks'])} ({', '.join(derived['benchmarks'].keys())})")
        if "ctest" in derived:
            ct = derived["ctest"]
            print(f"ctest counts:       fast={ct['fast']}, full_tier={ct['full_tier']}, total={ct['total']} (headline={ct['is_win_release_headline']})")
        if "live" in derived:
            lv = derived["live"]
            print(f"live formats:       {lv['formats']}")
            print(f"live profiles:      {lv['profiles']}")
            if "selftest" in lv:
                st = lv["selftest"]
                print(f"live selftest:      {st['passed']} passed, {st['failed']} failed, {st['skipped']} skipped ({st['total']} total)")

    if a.check:
        errs = check_docs(root, derived, packer_resolved)
        if errs:
            print(f"Documentation drift check FAILED ({len(errs)} issues):", file=sys.stderr)
            for e in errs:
                print(f"  - {e}", file=sys.stderr)
            return 1
        print("Documentation counts, coverage, benchmarks, CLI help parity, and relative links match the code (PASS).")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Verify release notes before publishing a GitHub release.

Checks:
  1. Non-empty UTF-8 text with no ASCII control characters (except LF/TAB) and
     no common UTF-8-as-Windows-1252/Latin-1 mojibake sequences or U+FFFD.
  2. Required verification figures are present: full tagged commit SHA,
     Push CI run URL + pass count + timing, Fuzz campaign URL + pass count +
     timing, and all four coverage percentages (lines, functions, regions,
     branches), with no placeholder tokens in the Verification section.
  3. Every cited GitHub Actions run (both full run URLs and bare 10-11 digit
     run IDs, excluding the currently running workflow's --self-run-id) is
     completed with conclusion == "success".
  4. --check-readme: the figures of the README name their run and their version,
     which is this release or the one before it.

Usage:
    python3 scripts/check-release-gate.py --self-test
    python3 scripts/check-release-gate.py --check-readme README.md
    python3 scripts/check-release-gate.py --repo OWNER/REPO --sha SHA \\
        --notes-file release-notes.md --self-run-id ID
"""
import argparse
import datetime
import json
import pathlib
import re
import subprocess
import sys
import tempfile

MOJIBAKE_MARKERS = (
    "\u00e2\u20ac\u201d",  # â€” (em dash)
    "\u00e2\u20ac\u201c",  # â€“ (en dash)
    "\u00e2\u20ac\u2122",  # â€™ (right single quote)
    "\u00e2\u20ac\u02dc",  # â€˜ (left single quote)
    "\u00e2\u20ac\u0153",  # â€œ (left double quote)
    "\u00e2\u20ac\u009d",  # â€ (right double quote)
    "\u00c3\u00a9",        # Ã©
    "\u00c3\u00a8",        # Ã¨
    "\u00c3\u00a0",        # Ã 
    "\u00c3\u00a4",        # Ã¤
    "\u00c3\u00b6",        # Ã¶
    "\u00c3\u00bc",        # Ã¼
    "\u00c3\u009f",        # ÃŸ
    "\ufffd",              # replacement char
)

RUN_URL_RE = re.compile(r"https://github\.com/([^/\s]+)/([^/\s]+)/actions/runs/(\d+)")
# Strip 40-char hex SHAs, commit URLs, and 64-char SHA-256 hashes before scanning bare IDs.
HEX_LONG_RE = re.compile(r"\b[0-9a-fA-F]{16,64}\b")
BARE_RUN_ID_RE = re.compile(r"(?<![0-9A-Za-z_,])(?<!\d\.)(\d{10,11})(?![0-9A-Za-z_,])(?!\.\d)")


def extract_cited_runs(text: str, default_repo: str) -> list[tuple[str, str]]:
    """Return sorted unique (repo, run_id) pairs cited via URL or bare ID."""
    found: set[tuple[str, str]] = set()
    for m in RUN_URL_RE.finditer(text):
        found.add((f"{m.group(1)}/{m.group(2)}", m.group(3)))
    stripped = RUN_URL_RE.sub(" ", text)
    stripped = HEX_LONG_RE.sub(" ", stripped)
    for m in BARE_RUN_ID_RE.finditer(stripped):
        found.add((default_repo, m.group(1)))
    return sorted(found)


def query_run_gh(repo: str, run_id: str) -> tuple[str | None, str | None, str | None]:
    r = subprocess.run(
        ["gh", "api", f"repos/{repo}/actions/runs/{run_id}", "--jq", "{status,conclusion}"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if r.returncode != 0:
        return None, None, f"gh api failed (rc={r.returncode}): {r.stderr.strip()[:200]}"
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError as exc:
        return None, None, f"invalid JSON from gh api: {exc}"
    return data.get("status"), data.get("conclusion"), None


LINK_OR_ID_RE = re.compile(r"\[(?P<label>[^\[\]]*)\]\((?P<target>[^()\s]*)\)|`?\b(?P<id>D-\d{4}|L-\d{3})\b`?")
RELATIVE_LINK_RE = re.compile(r"\]\((?![a-z][a-z0-9+.-]*:)[^)]*\)", re.I)
NESTED_LINK_RE = re.compile(r"\[[^\[\]]*\[[^\[\]]*\]\([^()]*\)[^\[\]]*\]\(")


def link_notes(text: str, base: str) -> str:
    """A section of the changelog with full addresses under `base`, and with links for the identifiers that have none."""

    def full(m: re.Match[str]) -> str:
        if ident := m["id"]:
            doc = "docs/decision-log.md" if ident.startswith("D-") else "docs/known-limitations.md"
            return f"[`{ident}`]({base}/{doc}#{ident.lower()})"
        if not RELATIVE_LINK_RE.search(m[0]):
            return m[0]
        target = m["target"]
        return f"[{m['label']}]({base}/{'CHANGELOG.md' if target.startswith('#') else ''}{target})"

    return LINK_OR_ID_RE.sub(full, text)


def check_notes(
    text: str,
    repo: str,
    sha: str,
    self_run_id: str = "",
    run_lookup=None,
) -> list[str]:
    errors: list[str] = []
    if not text.strip():
        return ["release notes are empty"]

    # 1. Control characters and mojibake.
    for idx, ch in enumerate(text):
        code = ord(ch)
        if (code < 32 and ch not in ("\n", "\t")) or code == 0x7F:
            line_no = text.count("\n", 0, idx) + 1
            errors.append(f"control character 0x{code:02X} at line {line_no}")
            break
    for marker in MOJIBAKE_MARKERS:
        if marker in text:
            line_no = text.count("\n", 0, text.index(marker)) + 1
            errors.append(f"possible mis-encoded text {marker!r} at line {line_no}")

    for what, pattern in (("relative link", RELATIVE_LINK_RE), ("link inside a link", NESTED_LINK_RE)):
        if m := pattern.search(text):
            errors.append(f"{what} at line {text.count(chr(10), 0, m.start()) + 1}: {m[0]!r}")

    # 2. Required verification figures.
    if sha and f"`{sha}`" not in text:
        errors.append(f"missing full tagged commit SHA `{sha}`")
    if not re.search(
        rf"\*\*Push CI run on `[^`]+` \(\d+/\d+ passed,\s*[^)]+\):\*\*\s*https://github\.com/{re.escape(repo)}/actions/runs/\d+",
        text,
    ):
        errors.append("missing Push CI run citation with pass count, wall-clock timing, and run URL")
    if not re.search(
        rf"\*\*Fuzz campaign on `[^`]+` \(\d+/\d+ passed,\s*[^)]+\):\*\*\s*https://github\.com/{re.escape(repo)}/actions/runs/\d+",
        text,
    ):
        errors.append("missing Fuzz campaign citation with pass count, wall-clock timing, and run URL")
    if not re.search(
        r"\*\*Coverage \(`win-coverage` on `[^`]+`\):\*\*\s*"
        r"\d+\.\d+%\s+lines\s+\([^)]+\),\s*"
        r"\d+\.\d+%\s+functions\s+\([^)]+\),\s*"
        r"\d+\.\d+%\s+regions\s+\([^)]+\),\s*"
        r"\d+\.\d+%\s+branches\s+\([^)]+\)",
        text,
    ):
        errors.append("missing or incomplete Coverage line (requires lines, functions, regions, branches %)")

    # Require the full CI benchmark table in rendered release notes.
    bm = re.search(r"^### Reproducible CI Size & Deflate-Reconstruction Tables\b.*?(?=^### |\Z)", text, re.M | re.S)
    if not bm:
        errors.append("missing '### Reproducible CI Size & Deflate-Reconstruction Tables' section")
    else:
        bsec = bm.group(0)
        required_corpora = (
            "base64-text",
            "binaries",
            "docs-office",
            "enwik8",
            "gif-docs",
            "logs",
            "mixed",
            "public-text",
            "silesia",
            "sources",
            "tables",
            "wav-cc0",
        )
        missing_corpora = [c for c in required_corpora if f"**`{c}`**" not in bsec]
        if missing_corpora:
            errors.append(f"benchmark table missing corpus row(s): {', '.join(missing_corpora)}")

    # Reject placeholder words inside Verification & Signing.
    vm = re.search(r"^### Verification & Signing\b.*", text, re.M | re.S)
    if not vm:
        errors.append("missing '### Verification & Signing' section")
    else:
        vsec = vm.group(0)
        pm = re.search(r"(?<![A-Za-z0-9_-])(TBD|TODO|N/A|MISSING|PLACEHOLDER|UNKNOWN)(?![A-Za-z0-9_-])", vsec, re.I)
        if pm:
            errors.append(f"placeholder token {pm.group(0)!r} in Verification & Signing section")

    # 3. Every cited run succeeded.
    if run_lookup is not None:
        for run_repo, run_id in extract_cited_runs(text, repo):
            if run_repo == repo and self_run_id and run_id == self_run_id:
                continue
            status, conclusion, err = run_lookup(run_repo, run_id)
            if err:
                errors.append(f"cited run {run_repo}#{run_id} could not be verified: {err}")
            elif status != "completed" or conclusion != "success":
                errors.append(
                    f"cited run {run_repo}#{run_id} did not succeed (status={status!r}, conclusion={conclusion!r})"
                )
    return errors


def check_changelog_date(
    changelog_date: str,
    tag_epoch: int | None = None,
    now_utc: datetime.date | None = None,
) -> tuple[bool, str]:
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", changelog_date):
        return False, f"invalid changelog date format: {changelog_date!r}"
    if tag_epoch is not None:
        expected = datetime.datetime.fromtimestamp(
            tag_epoch, tz=datetime.timezone.utc
        ).strftime("%Y-%m-%d")
        basis = "tag UTC date"
    else:
        day = now_utc if now_utc is not None else datetime.datetime.now(datetime.timezone.utc).date()
        expected = day.strftime("%Y-%m-%d")
        basis = "UTC date"
    if changelog_date != expected:
        return (
            False,
            f"CHANGELOG.md date ({changelog_date}) does not match {basis} ({expected})",
        )
    return True, f"CHANGELOG.md date ({changelog_date}) matches {basis} ({expected})"


# The paragraphs of the README with measured figures, by the text that each begins with or contains.
README_FIGURES = ("- **Test suite**", "- **Sanitizers & fuzzing**", "- **Code coverage**", "pinned CI corpora below**")
VERSION_RE = re.compile(r"(?<![\d.])v?(\d+\.\d+\.\d+)(?![\d.])")


def last_two_releases(cmake: str, changelog: str) -> set[str]:
    """The version being built, and the newest release in the changelog that is another one."""
    current = re.search(r"^project\(\w+ VERSION (\d+\.\d+\.\d+)", cmake, re.M).group(1)
    dated = re.findall(r"^## \[(\d+\.\d+\.\d+)\] - ", changelog, re.M)
    return {current, *[v for v in dated if v != current][:1]}


def check_readme(text: str, releases: set[str], ledger: str) -> list[str]:
    """Each paragraph with figures names a run that is in the ledger, and first of all versions a recent one."""
    errors = []
    names = " or ".join(sorted(releases))
    for start in README_FIGURES:
        found = [line for line in text.splitlines() if start in line]
        if len(found) != 1:
            errors.append(f"README: {len(found)} paragraphs with {start!r}, want 1")
            continue
        figures = found[0][found[0].index(start):]
        runs = BARE_RUN_ID_RE.findall(figures)
        if not runs or not all(r in ledger for r in runs):
            errors.append(f"README: {start!r} names no run, or one that docs/VERIFICATION.md does not have")
        versions = [v for v in VERSION_RE.findall(figures) if v.startswith("0.") or v.startswith("1.")]
        if not versions or versions[0] not in releases:
            errors.append(f"README: {start!r} is about {versions[0] if versions else 'no version'}, want {names}")
    tool = re.search(r"^- \*\*packer:\*\* `Packer (\d+\.\d+\.\d+) ", text, re.M)
    if not tool or tool.group(1) not in releases:
        errors.append(f"README: the size tables were made by {tool.group(1) if tool else 'no version'}, want {names}")
    return errors


def self_test_readme() -> str:
    """Returns what is wrong, or an empty string."""
    releases = last_two_releases("project(Packer VERSION 0.7.0 LANGUAGES C", "## [0.7.0] - x\n## [0.6.0] - x\n## [0.5.0] - x\n")
    if releases != {"0.7.0", "0.6.0"} or last_two_releases("project(Packer VERSION 0.7.0 L", "## [0.6.0] - x\n") != releases:
        return f"releases: {releases}"
    good = (
        "**On the 12 pinned CI corpora below** (`0.6.0`, run `50000000001`), smaller. `0.4.0` took longer.\n"
        "- **packer:** `Packer 0.6.0 (GNU 14.2.0)`\n"
        "- **Test suite**: on `abcdef0`, whose files are those of `0.6.0` (run `50000000002`), all passed\n"
        "- **Sanitizers & fuzzing**: nothing (run `50000000002`); the campaign on `v0.7.0` (`50000000003`)\n"
        "- **Code coverage** of `0.6.0`: 87.5% (`50000000002`). `v0.5.0` had more.\n"
    )
    ledger = "50000000001 50000000002 50000000003"
    if errs := check_readme(good, releases, ledger):
        return f"good README refused: {errs}"
    bad = {
        "old coverage": good.replace("of `0.6.0`: 87.5%", "of `0.5.0`: 87.5%"),
        "no run": good.replace("(run `50000000002`), all passed", "all passed"),
        "unknown run": good.replace("50000000003", "50000000009"),
        "old tables": good.replace("Packer 0.6.0 (GNU", "Packer 0.5.0 (GNU"),
        "no version": good.replace(", whose files are those of `0.6.0`", ""),
        "paragraph gone": good.replace("- **Sanitizers & fuzzing**", "- **Fuzzing**"),
        "old sizes": good.replace("below** (`0.6.0`", "below** (`0.5.0`"),
    }
    return "".join(f"{name} passed; " for name, text in bad.items() if text == good or not check_readme(text, releases, ledger))


def self_test() -> int:
    repo = "mkduncan/Packer"
    sha = "a" * 40
    self_id = "50999999999"
    good = (
        "Summary of changes.\n"
        f"Also verified in bare run 50342571143.\n\n"
        "### Reproducible CI Size & Deflate-Reconstruction Tables\n\n"
        "| Corpus | Files | Raw Size | `packer Maximum` | Best External Baseline | Size vs. Best | `deflate-rebuild` Share |\n"
        "|---|---:|---:|---:|---:|---:|---:|\n"
        "| **`binaries`** | 4 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n"
        "| **`docs-office`** | 14 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | 37.5% |\n"
        "| **`enwik8`** | 1 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n"
        "| **`logs`** | 4 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n"
        "| **`mixed`** | 16 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | 99.4% |\n"
        "| **`public-text`** | 11 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | 0.0% |\n"
        "| **`silesia`** | 12 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | 92.2% |\n"
        "| **`sources`** | 2317 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | 69.6% |\n"
        "| **`base64-text`** | 11 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n"
        "| **`gif-docs`** | 11 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n"
        "| **`tables`** | 11 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n"
        "| **`wav-cc0`** | 11 | 100 B | **50 B** (50%) | `zpaq`: 50 B (50%) | **+0.00%** | n/a |\n\n"
        "### Verification & Signing\n\n"
        f"- **Tagged commit:** `{sha}`\n"
        f"- **Release workflow:** https://github.com/{repo}/actions/runs/{self_id}\n"
        f"- **Push CI run on `aaaaaaa` (18/18 passed, 50m41s):** https://github.com/{repo}/actions/runs/50342571143\n"
        f"- **Fuzz campaign on `aaaaaaa` (2/2 passed, 52m10s):** https://github.com/{repo}/actions/runs/50342571144\n"
        "- **Coverage (`win-coverage` on `aaaaaaa`):** 88.01% lines (41,031 lines), 94.77% functions (2,238), "
        "86.50% regions (34,183), 75.04% branches (25,062)\n\n"
        "Verify with `sha256sum -c --ignore-missing SHA256SUMS.txt`.\n"
    )
    mock = {
        (repo, "50342571143"): ("completed", "success", None),
        (repo, "50342571144"): ("completed", "success", None),
        (repo, "50352659631"): ("completed", "failure", None),
        (repo, "50367448482"): ("completed", "cancelled", None),
        (repo, "50370000000"): ("in_progress", None, None),
    }

    def lookup(r: str, rid: str):
        return mock.get((r, rid), (None, None, "404 Not Found"))

    errs = check_notes(good, repo, sha, self_id, lookup)
    if errs:
        print(f"SELF-TEST FAIL: good notes rejected: {errs}", file=sys.stderr)
        return 1

    bad_cases = [
        ("empty", ""),
        ("missing_benchmark_table", re.sub(r"### Reproducible CI Size.*?(?=### Verification)", "", good, flags=re.S)),
        ("partial_benchmark_table", good.replace("| **`silesia`** |", "| **`other`** |")),
        ("missing_sha", good.replace(f"`{sha}`", "`deadbeef`")),
        ("missing_coverage", "\n".join(l for l in good.splitlines() if "Coverage (" not in l)),
        ("partial_coverage", good.replace(", 75.04% branches (25,062)", "")),
        ("missing_ci_timing", good.replace("(18/18 passed, 50m41s)", "(18/18 passed)")),
        ("missing_fuzz_timing", good.replace("(2/2 passed, 52m10s)", "(2/2 passed)")),
        ("placeholder_tbd", good.replace("50m41s", "TBD")),
        ("placeholder_missing", good + "\nTiming: missing\n"),
        ("failed_run_url", good + f"\nSee https://github.com/{repo}/actions/runs/50352659631\n"),
        ("failed_run_bare_id", good + "\nSee run 50352659631.\n"),
        ("cancelled_run_bare_id", good + "\nSee run `50367448482`.\n"),
        ("in_progress_run", good + "\nSee run 50370000000.\n"),
        ("unknown_run_id", good + "\nSee run 50999999998.\n"),
        ("control_char", good + "\x0c"),
        ("mojibake_emdash", good + "\nHello \u00e2\u20ac\u201d world\n"),
        ("replacement_char", good + "\nBad \ufffd char\n"),
        ("relative_link", good + "\nSee [cli.md](docs/cli.md#update).\n"),
        ("nested_link", good + "\nSee [[`D-0100`](https://a.b/c)](https://a.b/d).\n"),
    ]
    for name, txt in bad_cases:
        e = check_notes(txt, repo, sha, self_id, lookup)
        if not e:
            print(f"SELF-TEST FAIL: {name} was expected to fail but passed", file=sys.stderr)
            return 1
    base = f"https://github.com/{repo}/blob/v1.0.0"
    changelog = pathlib.Path(__file__).resolve().parent.parent.joinpath("CHANGELOG.md").read_text(encoding="utf-8")
    section = re.search(r"^## \[0\.7\.0\][^\n]*\n(.*?)(?=^## \[)", changelog, re.M | re.S)[1]
    if not check_notes(section + good, repo, sha, self_id):
        print("SELF-TEST FAIL: the relative links of 0.7.0 passed", file=sys.stderr)
        return 1
    if e := check_notes(link_notes(section, base) + good, repo, sha, self_id):
        print(f"SELF-TEST FAIL: the section of 0.7.0 with full links: {e}", file=sys.stderr)
        return 1
    linked = link_notes("[cli](docs/cli.md#update), [D-0100](docs/decision-log.md#d-0100), `D-0101`, [top](#a), [web](https://a.b/c)", base)
    if linked != (f"[cli]({base}/docs/cli.md#update), [D-0100]({base}/docs/decision-log.md#d-0100), "
                  f"[`D-0101`]({base}/docs/decision-log.md#d-0101), [top]({base}/CHANGELOG.md#a), [web](https://a.b/c)"):
        print(f"SELF-TEST FAIL: {linked}", file=sys.stderr)
        return 1
    if wrong := self_test_readme():
        print(f"SELF-TEST FAIL: README check: {wrong}", file=sys.stderr)
        return 1
    # Tag UTC date checks (midnight-crossing tag must compare against tag date, not job run day).
    tag_ts = int(datetime.datetime(2026, 12, 23, 23, 59, 30, tzinfo=datetime.timezone.utc).timestamp())
    date_cases = [
        ("midnight_tag_match", "2026-12-23", tag_ts, datetime.date(2026, 12, 24), True),
        ("midnight_tag_mismatch", "2026-12-24", tag_ts, datetime.date(2026, 12, 24), False),
        ("non_tag_match", "2026-12-23", None, datetime.date(2026, 12, 23), True),
        ("non_tag_mismatch", "2026-12-23", None, datetime.date(2026, 12, 24), False),
    ]
    for label, cdate, tep, now_d, want_ok in date_cases:
        got_ok, msg = check_changelog_date(cdate, tep, now_d)
        if got_ok != want_ok:
            print(f"SELF-TEST FAIL: {label} got ok={got_ok} ({msg}), want {want_ok}", file=sys.stderr)
            return 1

    print(
        f"check-release-gate self-test PASSED (1 passing + {len(bad_cases)} failing note cases, "
        f"{len(date_cases)} changelog-date cases)."
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--check-changelog-date", action="store_true")
    ap.add_argument("--changelog-date", default="")
    ap.add_argument("--tag-epoch", type=int, default=None)
    ap.add_argument("--check-readme", type=pathlib.Path)
    ap.add_argument("--repo", default="")
    ap.add_argument("--sha", default="")
    ap.add_argument("--notes-file", type=pathlib.Path)
    ap.add_argument("--self-run-id", default="")
    ap.add_argument("--skip-api", action="store_true", help="skip live gh api run-status queries")
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or (not args.notes_file and not args.check_changelog_date and not args.check_readme):
            return rc

    if args.check_readme:
        root = args.check_readme.resolve().parent
        cmake, changelog, ledger = ((root / name).read_text(encoding="utf-8")
                                    for name in ("CMakeLists.txt", "CHANGELOG.md", "docs/VERIFICATION.md"))
        releases = last_two_releases(cmake, changelog)
        errors = check_readme(args.check_readme.read_text(encoding="utf-8"), releases, ledger)
        for e in errors:
            print(e, file=sys.stderr)
        if not errors:
            print(f"The figures of the README are of {' or '.join(sorted(releases))} and name their runs.")
        return 1 if errors else 0

    if args.check_changelog_date:
        ok, msg = check_changelog_date(args.changelog_date, args.tag_epoch)
        print(msg, file=sys.stdout if ok else sys.stderr)
        return 0 if ok else 1

    if not args.notes_file or not args.repo or not args.sha:
        ap.error("--repo, --sha, and --notes-file are required")
    text = args.notes_file.read_text(encoding="utf-8")
    lookup = None if args.skip_api else query_run_gh
    errors = check_notes(text, args.repo, args.sha, args.self_run_id, lookup)
    if errors:
        print(f"Release gate FAILED ({len(errors)} issue(s)):", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1
    cited = extract_cited_runs(text, args.repo)
    print(f"Release gate PASSED ({len(cited)} cited run reference(s) verified, 0 control/encoding issues).")
    return 0


if __name__ == "__main__":
    sys.exit(main())

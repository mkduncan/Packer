#!/usr/bin/env python3
"""Count every clang-tidy NOLINT suppression directive inside comments.

Matches bare `// NOLINT`, `// NOLINTNEXTLINE`, `// NOLINTBEGIN`, `/* NOLINT */`,
`// NOLINT()`, and parameterized `NOLINT(check)`, `NOLINTNEXTLINE(check)`,
`NOLINTBEGIN(check)` directives while ignoring string/character literals and
`NOLINTEND`.

Usage:
    python scripts/count-nolint.py [--self-test] [--max N | --max-file PATH] [dir ...]
"""
import argparse
import collections
import pathlib
import re
import sys
import tempfile

_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}

# Match string/char literals and comments so we only scan comment bodies.
_TOKEN_RE = re.compile(
    r'(?P<comment>//[^\n]*|/\*.*?\*/)|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
    re.S,
)
_NOLINT_RE = re.compile(r"\bNOLINT(?:NEXTLINE|BEGIN)?\b(?:\s*\(([^)]*)\))?")


def scan_text(text: str) -> collections.Counter[str]:
    counts: collections.Counter[str] = collections.Counter()
    for tm in _TOKEN_RE.finditer(text):
        comment = tm.group("comment")
        if not comment:
            continue
        for nm in _NOLINT_RE.finditer(comment):
            arg = nm.group(1)
            key = "<bare>" if arg is None or not arg.strip() else arg.strip()
            counts[key] += 1
    return counts


def scan_paths(paths: list[pathlib.Path]) -> collections.Counter[str]:
    total: collections.Counter[str] = collections.Counter()
    for root in paths:
        if root.is_file():
            total.update(scan_text(root.read_text(encoding="utf-8", errors="replace")))
            continue
        for p in sorted(root.rglob("*")):
            if p.is_file() and p.suffix.lower() in _EXTS:
                total.update(scan_text(p.read_text(encoding="utf-8", errors="replace")))
    return total


def load_max_file(path: pathlib.Path) -> int:
    values: list[str] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if line:
            values.append(line)
    if len(values) != 1 or not values[0].isdigit():
        raise ValueError(f"Expected exactly one non-negative integer in {path}, got {values!r}")
    return int(values[0])


def check_budget(counts: collections.Counter[str], limit: int, label: str) -> tuple[bool, str]:
    total = sum(counts.values())
    detail = dict(sorted(counts.items()))
    if total > limit:
        return (
            False,
            f"NOLINT gate FAILED in {label}: {total} > committed max {limit} (rise of +{total - limit}) ({detail})",
        )
    return (True, f"NOLINT gate PASSED in {label}: {total} <= {limit} ({detail})")


def self_test() -> int:
    cases = [
        ("bare_line", "int x = 0; // NOLINT\n", {"<bare>": 1}),
        ("bare_nextline", "// NOLINTNEXTLINE\nint x = 0;\n", {"<bare>": 1}),
        ("bare_begin", "// NOLINTBEGIN\nint x = 0;\n// NOLINTEND\n", {"<bare>": 1}),
        ("empty_parens", "int x = 0; // NOLINT()\n", {"<bare>": 1}),
        ("empty_parens_space", "int x = 0; // NOLINT(  )\n", {"<bare>": 1}),
        ("bare_block", "/* NOLINT */\nint x = 0;\n", {"<bare>": 1}),
        ("named_reason", "catch (...) { // NOLINT(bugprone-empty-catch): reason\n}\n", {"bugprone-empty-catch": 1}),
        ("named_multi", "// NOLINTNEXTLINE(a, b)\nint x = 0;\n", {"a, b": 1}),
        ("nolintend_ignored", "// NOLINTEND(bugprone-macro-parentheses)\n", {}),
        ("string_ignored", 'const char* s = "// NOLINT /* NOLINT(foo) */";\n', {}),
        ("two_on_one_line", "int x = 0; // NOLINT\n/* NOLINT(foo) */ int y = 0;\n", {"<bare>": 1, "foo": 1}),
        ("same_comment_two", "int x = 0; /* NOLINT */ /* NOLINT(foo) */\n", {"<bare>": 1, "foo": 1}),
        ("line_comment_two", "int x = 0; // NOLINT /* NOLINT(foo) */\n", {"<bare>": 1, "foo": 1}),
    ]
    with tempfile.TemporaryDirectory() as td:
        base = pathlib.Path(td)
        for name, code, expected in cases:
            p = base / f"{name}.cpp"
            p.write_text(code, encoding="utf-8", newline="\n")
            got = dict(scan_paths([p]))
            if got != expected:
                print(f"SELF-TEST FAIL: {name}: expected {expected}, got {got}", file=sys.stderr)
                return 1
        budget_cases = [
            ("budget_equal", collections.Counter({"a": 2}), 2, True),
            ("budget_below", collections.Counter({"a": 1}), 2, True),
            ("budget_above_named", collections.Counter({"a": 3}), 2, False),
            ("budget_above_bare", collections.Counter({"<bare>": 1, "a": 1}), 1, False),
        ]
        for name, counts, limit, expect_ok in budget_cases:
            ok, msg = check_budget(counts, limit, "test/")
            if ok != expect_ok:
                print(f"SELF-TEST FAIL: {name}: expected ok={expect_ok}, got ok={ok} ({msg})", file=sys.stderr)
                return 1
        good_file = base / "good.txt"
        good_file.write_text("# comment\n\n46  # ceiling\n", encoding="utf-8", newline="\n")
        if load_max_file(good_file) != 46:
            print("SELF-TEST FAIL: load_max_file(good.txt) != 46", file=sys.stderr)
            return 1
        bad_files = [
            ("bad_non_int.txt", "abc\n"),
            ("bad_negative.txt", "-1\n"),
            ("bad_empty.txt", "# only comments\n\n"),
            ("bad_multi.txt", "10\n20\n"),
        ]
        for fname, text in bad_files:
            bp = base / fname
            bp.write_text(text, encoding="utf-8", newline="\n")
            try:
                load_max_file(bp)
            except ValueError:
                continue
            print(f"SELF-TEST FAIL: load_max_file({fname}) did not raise ValueError", file=sys.stderr)
            return 1
    total_cases = len(cases) + len(budget_cases) + 1 + len(bad_files)
    print(f"count-nolint self-test PASSED ({total_cases} cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true", help="run built-in unit tests")
    limit_grp = ap.add_mutually_exclusive_group()
    limit_grp.add_argument("--max", type=int, default=None, help="fail if total directives exceed this ceiling")
    limit_grp.add_argument(
        "--max-file", type=pathlib.Path, default=None, help="file containing the committed directive ceiling"
    )
    ap.add_argument("paths", nargs="*", type=pathlib.Path, help="directories or files to scan (default: src)")
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0:
            return rc

    limit: int | None = None
    if args.max is not None:
        if args.max < 0:
            print(f"ERROR: --max must be non-negative, got {args.max}", file=sys.stderr)
            return 2
        limit = args.max
    elif args.max_file is not None:
        try:
            limit = load_max_file(args.max_file)
        except (OSError, ValueError) as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 2

    targets = args.paths if args.paths else [pathlib.Path("src")]
    counts = scan_paths(targets)
    if len(targets) == 1:
        p = targets[0]
        label = p.as_posix().rstrip("/") + ("/" if p.is_dir() else "")
    else:
        label = ", ".join(p.as_posix() for p in targets)
    if limit is not None:
        ok, msg = check_budget(counts, limit, label)
        print(msg, file=sys.stdout if ok else sys.stderr)
        return 0 if ok else 1
    print(f"NOLINT directives in {label}: {sum(counts.values())} ({dict(sorted(counts.items()))})")
    return 0


if __name__ == "__main__":
    sys.exit(main())

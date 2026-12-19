#!/usr/bin/env python3
"""Count every clang-tidy NOLINT suppression directive inside comments.

Matches bare `// NOLINT`, `// NOLINTNEXTLINE`, `// NOLINTBEGIN`, `/* NOLINT */`,
`// NOLINT()`, and parameterized `NOLINT(check)`, `NOLINTNEXTLINE(check)`,
`NOLINTBEGIN(check)` directives while ignoring string/character literals and
`NOLINTEND`.

Usage:
    python scripts/count-nolint.py [--self-test] [dir ...]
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
    print(f"count-nolint self-test PASSED ({len(cases)} cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true", help="run built-in unit tests")
    ap.add_argument("paths", nargs="*", type=pathlib.Path, help="directories or files to scan (default: src)")
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0:
            return rc

    targets = args.paths if args.paths else [pathlib.Path("src")]
    counts = scan_paths(targets)
    if len(targets) == 1:
        p = targets[0]
        label = p.as_posix().rstrip("/") + ("/" if p.is_dir() else "")
    else:
        label = ", ".join(p.as_posix() for p in targets)
    print(f"NOLINT directives in {label}: {sum(counts.values())} ({dict(sorted(counts.items()))})")
    return 0


if __name__ == "__main__":
    sys.exit(main())

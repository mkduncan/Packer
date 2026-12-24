#!/usr/bin/env python3
"""Fail if any source file under `src/` directly creates a thread outside
`src/core/async.hpp` (`packer::start_thread` / `packer::start_stop_thread`).

Usage:
    python scripts/check-thread-starts.py [--self-test] [dir ...]
"""
import argparse
import pathlib
import re
import sys
import tempfile

# Strip C/C++ comments and string/character literals while preserving newlines.
_TOKEN_RE = re.compile(
    r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'",
    re.S,
)

# Forbidden thread creation patterns outside src/core/async.hpp.
_FORBIDDEN = [
    ("std::jthread", re.compile(r"\bstd\s*::\s*jthread\b")),
    ("std::thread construction", re.compile(r"\bstd\s*::\s*thread\s*[\(\{]")),
    ("std::thread variable", re.compile(r"\bstd\s*::\s*thread\s+(?!::)[A-Za-z_]\w*")),
    ("std::thread emplace", re.compile(r"\b(?:threads|workers)_?\s*\.\s*emplace(?:_back)?\s*\(")),
    ("std::async", re.compile(r"\bstd\s*::\s*async\b")),
    ("using std::thread/jthread", re.compile(r"\busing\s+std\s*::\s*j?thread\b")),
    ("CreateThread", re.compile(r"\bCreateThread\s*\(")),
    ("_beginthread", re.compile(r"\b_beginthread(?:ex)?\s*\(")),
    ("pthread_create", re.compile(r"\bpthread_create\s*\(")),
    ("thrd_create", re.compile(r"\bthrd_create\s*\(")),
    ("QueueUserWorkItem", re.compile(r"\bQueueUserWorkItem\s*\(")),
    ("CreateThreadpoolWork", re.compile(r"\bCreateThreadpoolWork\s*\(")),
    ("TrySubmitThreadpoolCallback", re.compile(r"\bTrySubmitThreadpoolCallback\s*\(")),
]

_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}


def strip_comments_and_strings(src: str) -> str:
    def repl(m: re.Match[str]) -> str:
        return "\n" * m.group(0).count("\n")

    return _TOKEN_RE.sub(repl, src)


def scan_file(path: pathlib.Path, rel: str) -> list[str]:
    norm = rel.replace("\\", "/")
    if norm == "src/core/async.hpp" or norm.endswith("/core/async.hpp"):
        return []
    text = path.read_text(encoding="utf-8", errors="replace")
    cleaned = strip_comments_and_strings(text)
    hits: list[str] = []
    for lineno, line in enumerate(cleaned.splitlines(), 1):
        for label, pat in _FORBIDDEN:
            if pat.search(line):
                hits.append(f"{norm}:{lineno}: forbidden {label} (route through packer::start_thread in src/core/async.hpp)")
    return hits


def scan_roots(roots: list[pathlib.Path], base: pathlib.Path) -> list[str]:
    hits: list[str] = []
    for root in roots:
        if root.is_file():
            rel = str(root.relative_to(base)) if root.is_relative_to(base) else root.name
            hits.extend(scan_file(root, rel))
            continue
        for p in sorted(root.rglob("*")):
            if p.is_file() and p.suffix.lower() in _EXTS:
                rel = str(p.relative_to(base)) if p.is_relative_to(base) else str(p)
                hits.extend(scan_file(p, rel))
    return hits


def self_test() -> int:
    failing_cases = [
        ("direct_thread.cpp", "void f() { auto t = std::thread([]{}); }\n"),
        ("brace_thread.cpp", "void f() { std::thread t{[]{}}; }\n"),
        ("jthread_var.cpp", "void f() { std::jthread t; }\n"),
        ("jthread_ctor.cpp", "void f() { auto t = std::jthread([]{}); }\n"),
        ("async_call.cpp", "void f() { auto a = std::async([]{}); }\n"),
        ("using_thread.cpp", "using std::thread;\n"),
        ("create_thread.cpp", "void f() { CreateThread(0,0,0,0,0,0); }\n"),
        ("beginthreadex.cpp", "void f() { _beginthreadex(0,0,0,0,0,0); }\n"),
        ("pthread.cpp", "void f() { pthread_create(0,0,0,0); }\n"),
        ("thrd.cpp", "void f() { thrd_create(0,0,0); }\n"),
        ("emplace.cpp", "void f() { workers_.emplace_back([]{}); }\n"),
    ]
    passing_cases = [
        ("ok.cpp", "// std::thread([]{})\n/* std::jthread */\nconst char* s = \"std::async CreateThread\";\n"
                   "unsigned n = std::thread::hardware_concurrency();\n"
                   "std::vector<std::thread> workers_;\n"
                   "void f() { workers_.push_back(packer::start_thread([]{})); }\n"),
        ("src/core/async.hpp", "std::thread start_thread(auto fn) { return std::thread(fn); }\n"),
    ]
    with tempfile.TemporaryDirectory() as td:
        base = pathlib.Path(td)
        for name, code in failing_cases:
            p = base / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(code, encoding="utf-8")
            hits = scan_file(p, name)
            if not hits:
                print(f"SELF-TEST FAIL: {name} was expected to fail but passed", file=sys.stderr)
                return 1
        for name, code in passing_cases:
            p = base / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(code, encoding="utf-8")
            hits = scan_file(p, name)
            if hits:
                print(f"SELF-TEST FAIL: {name} was expected to pass but failed: {hits}", file=sys.stderr)
                return 1
    print(f"check-thread-starts self-test PASSED ({len(failing_cases)} failing + {len(passing_cases)} passing cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true", help="run built-in positive and negative test cases")
    ap.add_argument("paths", nargs="*", help="directories or files to scan (default: src)")
    args = ap.parse_args()
    if args.self_test:
        rc = self_test()
        if rc != 0:
            return rc
        if not args.paths:
            return 0
    base = pathlib.Path.cwd()
    roots = [pathlib.Path(p) for p in (args.paths or ["src"])]
    hits = scan_roots(roots, base)
    if hits:
        print(f"check-thread-starts FAILED ({len(hits)} violation(s)):", file=sys.stderr)
        for h in hits:
            print(f"  {h}", file=sys.stderr)
        return 1
    print(f"check-thread-starts PASSED (0 direct thread starts outside src/core/async.hpp).")
    return 0


if __name__ == "__main__":
    sys.exit(main())

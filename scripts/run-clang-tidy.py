#!/usr/bin/env python3
"""Parallel clang-tidy runner with exact per-TU dependency hash caching.

Never caches failing translation units. Computes a SHA-256 over:
  - clang-tidy --version output
  - .clang-tidy contents
  - normalized compile_commands.json command for the TU
  - exact bytes of the TU and every project/system header reported by the
    compiler's dependency scan (-M / /clang:-M)

Usage:
    python3 scripts/run-clang-tidy.py --build-dir build/linux-clang --tidy clang-tidy-19 --cache-dir .tidy-cache
    python3 scripts/run-clang-tidy.py --self-test
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import pathlib
import re
import shlex
import subprocess
import sys
import tempfile


def find_clang_tidy(hint: str) -> str:
    if hint and (pathlib.Path(hint).is_file()):
        return hint
    import shutil

    found = shutil.which(hint or "clang-tidy")
    if found:
        return found
    if os.name == "nt":
        for cand in sorted(
            pathlib.Path(r"C:\Program Files\Microsoft Visual Studio").glob(
                "*/**/VC/Tools/Llvm/x64/bin/clang-tidy.exe"
            ),
            reverse=True,
        ):
            return str(cand)
    raise FileNotFoundError(f"clang-tidy executable not found (hint={hint!r})")


def parse_makefile_deps(dep_text: str) -> list[str]:
    """Parse GCC/Clang `-M` output into a deduplicated list of file paths."""
    # Join line continuations.
    joined = re.sub(r"\\\r?\n", " ", dep_text)
    if ":" not in joined:
        return []
    # Find the target separator `:` followed by whitespace (Windows drive letters
    # are always followed by `\` or `/`, never whitespace).
    m = re.search(r":\s+", joined)
    if not m:
        return []
    rhs = joined[m.end() :]
    # Split on unescaped whitespace.
    deps: list[str] = []
    cur: list[str] = []
    i = 0
    while i < len(rhs):
        ch = rhs[i]
        if ch == "\\" and i + 1 < len(rhs) and rhs[i + 1] in (" ", "\t", "#", "$"):
            cur.append(rhs[i + 1])
            i += 2
            continue
        if ch.isspace():
            if cur:
                deps.append("".join(cur))
                cur = []
            i += 1
            continue
        cur.append(ch)
        i += 1
    if cur:
        deps.append("".join(cur))
    seen: set[str] = set()
    out: list[str] = []
    for d in deps:
        if d not in seen:
            seen.add(d)
            out.append(d)
    return out


def compute_tu_hash(
    tidy_version: str,
    config_bytes: bytes,
    command_str: str,
    repo_root: pathlib.Path,
    src_file: pathlib.Path,
    dep_files: list[str] | None,
) -> str | None:
    """Return SHA-256 hex digest, or None if dep scan failed."""
    if dep_files is None:
        return None
    h = hashlib.sha256()
    h.update(tidy_version.encode("utf-8"))
    h.update(b"\0")
    h.update(config_bytes)
    h.update(b"\0")
    h.update(command_str.replace(str(repo_root), "<ROOT>").encode("utf-8"))
    h.update(b"\0")
    # Include the TU itself and every header in sorted order.
    paths = sorted(set([str(src_file.resolve())] + dep_files))
    for p_str in paths:
        p = pathlib.Path(p_str)
        if not p.is_file():
            return None
        h.update(str(p).replace(str(repo_root), "<ROOT>").encode("utf-8"))
        h.update(b"\0")
        h.update(p.read_bytes())
        h.update(b"\0")
    return h.hexdigest()


def split_command_line(cmd: str) -> list[str]:
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes

        argc = ctypes.c_int()
        fn = ctypes.windll.shell32.CommandLineToArgvW
        fn.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
        fn.restype = ctypes.POINTER(wintypes.LPWSTR)
        argv_ptr = fn(cmd, ctypes.byref(argc))
        if not argv_ptr:
            return []
        try:
            return [argv_ptr[i] for i in range(argc.value)]
        finally:
            ctypes.windll.kernel32.LocalFree(argv_ptr)
    return shlex.split(cmd)


def scan_deps_for_entry(entry: dict) -> list[str] | None:
    """Invoke the entry's compiler with -M to get exact transitive header deps."""
    directory = entry.get("directory") or "."
    if "arguments" in entry:
        argv = list(entry["arguments"])
    else:
        argv = split_command_line(entry.get("command", ""))
    if not argv:
        return None
    compiler = argv[0]
    filtered: list[str] = [compiler]
    skip_next = False
    sep_idx: int | None = None
    is_clang_cl = pathlib.Path(compiler).name.lower().startswith("clang-cl")
    for tok in argv[1:]:
        if sep_idx is not None:
            filtered.append(tok)
            continue
        if tok == "--":
            sep_idx = len(filtered)
            filtered.append(tok)
            continue
        if skip_next:
            skip_next = False
            continue
        if tok in ("-o", "-MF", "-MT", "-MQ", "/Fo", "/Fd"):
            skip_next = True
            continue
        if tok in ("-c", "/c", "-flto", "-flto=thin") or tok.startswith(("/Fo", "/Fd", "-o")):
            continue
        if tok in ("-MD", "-MMD", "-MP", "/showIncludes", "/showIncludes:user"):
            continue
        filtered.append(tok)
    if is_clang_cl:
        extra = ["/clang:-M", "/clang:-MT", "/clang:tu"]
    else:
        extra = ["-M", "-MT", "tu"]
    ins = sep_idx if sep_idx is not None else len(filtered)
    filtered = filtered[:ins] + extra + filtered[ins:]
    r = subprocess.run(
        filtered,
        cwd=directory,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if r.returncode != 0:
        return None
    return parse_makefile_deps(r.stdout)


def load_compile_db(build_dir: pathlib.Path) -> dict[str, dict]:
    db_path = build_dir / "compile_commands.json"
    if not db_path.is_file():
        raise FileNotFoundError(f"Missing {db_path}")
    raw = json.loads(db_path.read_text(encoding="utf-8"))
    by_file: dict[str, dict] = {}
    for entry in raw:
        f = pathlib.Path(entry["file"])
        if not f.is_absolute():
            f = (pathlib.Path(entry["directory"]) / f).resolve()
        else:
            f = f.resolve()
        by_file[str(f).lower()] = entry
    return by_file


def run_all(
    repo_root: pathlib.Path,
    build_dir: pathlib.Path,
    tidy_bin: str,
    cache_dir: pathlib.Path | None,
    jobs: int,
    src_subdir: str = "src",
    config_file: pathlib.Path | None = None,
) -> int:
    tidy_exe = find_clang_tidy(tidy_bin)
    tidy_ver = subprocess.check_output(
        [tidy_exe, "--version"], text=True, encoding="utf-8", errors="replace"
    ).strip()
    print(f"Using: {tidy_exe}", flush=True)
    print(tidy_ver, flush=True)

    cfg_path = config_file if config_file else (repo_root / ".clang-tidy")
    cfg_bytes = cfg_path.read_bytes() if cfg_path.is_file() else b""

    db = load_compile_db(build_dir) if cache_dir else {}

    src_root = repo_root / src_subdir
    files = sorted(
        (p.resolve() for p in src_root.rglob("*.cpp")),
        key=lambda p: p.stat().st_size,
        reverse=True,
    )
    if not files:
        print(f"No .cpp files found under {src_root}", file=sys.stderr)
        return 1
    print(f"Checking {len(files)} translation units under {src_subdir}/ (jobs={jobs})", flush=True)

    cache_file = (cache_dir / "clean.json") if cache_dir else None
    old_cache: dict[str, str] = {}
    if cache_file and cache_file.is_file():
        try:
            old_cache = json.loads(cache_file.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            old_cache = {}
    new_cache: dict[str, str] = {}

    def check_one(src_path: pathlib.Path):
        rel = src_path.relative_to(repo_root).as_posix()
        tu_hash: str | None = None
        if cache_dir:
            entry = db.get(str(src_path).lower())
            if entry:
                cmd_str = entry.get("command") or " ".join(entry.get("arguments", []))
                deps = scan_deps_for_entry(entry)
                tu_hash = compute_tu_hash(tidy_ver, cfg_bytes, cmd_str, repo_root, src_path, deps)
                if tu_hash and old_cache.get(rel) == tu_hash:
                    return rel, True, 0, "", "", tu_hash
        r = subprocess.run(
            [tidy_exe, "-p", str(build_dir), "--quiet", str(src_path)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        return rel, False, r.returncode, r.stdout, r.stderr, tu_hash

    cached_hits = 0
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as ex:
        for rel, was_cached, rc, out, err, tu_hash in ex.map(check_one, files):
            if was_cached:
                cached_hits += 1
                if tu_hash:
                    new_cache[rel] = tu_hash
                continue
            if rc != 0 or out.strip():
                print(f"=== {rel} (rc={rc}) ===", flush=True)
                if out.strip():
                    print(out.strip(), flush=True)
                if err.strip():
                    print(err.strip(), flush=True)
            if rc != 0:
                failed += 1
            elif tu_hash:
                new_cache[rel] = tu_hash

    if cache_file:
        cache_dir.mkdir(parents=True, exist_ok=True)
        cache_file.write_text(
            json.dumps(new_cache, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
    print(
        f"run-clang-tidy: {len(files) - failed}/{len(files)} clean "
        f"({cached_hits} cached, {len(files) - cached_hits} checked), {failed} failed",
        flush=True,
    )
    return 1 if failed else 0


def self_test() -> int:
    # 1. Makefile dep parsing (POSIX + Windows drive letters + escaped space).
    dep_posix = "tu.o: /src/a.cpp /src/a.hpp \\\n /usr/include/x\\ y.h /src/a.hpp\n"
    got_p = parse_makefile_deps(dep_posix)
    want_p = ["/src/a.cpp", "/src/a.hpp", "/usr/include/x y.h"]
    if got_p != want_p:
        print(f"SELF-TEST FAIL: parse_makefile_deps posix got {got_p}, want {want_p}", file=sys.stderr)
        return 1
    dep_win = "tu.obj: C:\\src\\a.cpp C:\\src\\a.hpp\n"
    got_w = parse_makefile_deps(dep_win)
    want_w = ["C:\\src\\a.cpp", "C:\\src\\a.hpp"]
    if got_w != want_w:
        print(f"SELF-TEST FAIL: parse_makefile_deps win got {got_w}, want {want_w}", file=sys.stderr)
        return 1

    # 2. Hash hit and invalidation on .cpp, .hpp, .clang-tidy edits.
    with tempfile.TemporaryDirectory(prefix="tidy-st-") as td:
        root = pathlib.Path(td)
        cpp = root / "a.cpp"
        hpp = root / "a.hpp"
        cpp.write_text('#include "a.hpp"\nint f() { return X; }\n', encoding="utf-8")
        hpp.write_text("#define X 1\n", encoding="utf-8")
        cfg = b"Checks: -*,bugprone-*\n"
        h0 = compute_tu_hash("clang-tidy 19", cfg, "cc -c a.cpp", root, cpp, [str(hpp)])
        assert h0 is not None
        h_same = compute_tu_hash("clang-tidy 19", cfg, "cc -c a.cpp", root, cpp, [str(hpp)])
        assert h_same == h0
        h_cfg = compute_tu_hash("clang-tidy 19", cfg + b"# change\n", "cc -c a.cpp", root, cpp, [str(hpp)])
        assert h_cfg != h0
        hpp.write_text("#define X 2\n", encoding="utf-8")
        h_hpp = compute_tu_hash("clang-tidy 19", cfg, "cc -c a.cpp", root, cpp, [str(hpp)])
        assert h_hpp != h0
        hpp.write_text("#define X 1\n", encoding="utf-8")
        cpp.write_text('#include "a.hpp"\nint f() { return X + 1; }\n', encoding="utf-8")
        h_cpp = compute_tu_hash("clang-tidy 19", cfg, "cc -c a.cpp", root, cpp, [str(hpp)])
        assert h_cpp != h0
        assert compute_tu_hash("clang-tidy 19", cfg, "cc -c a.cpp", root, cpp, None) is None

    print("run-clang-tidy self-test PASSED (POSIX/Win dep parsing, hit + 3 invalidation cases + failed-scan).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--repo-root", type=pathlib.Path, default=pathlib.Path("."))
    ap.add_argument("--build-dir", type=pathlib.Path)
    ap.add_argument("--tidy", default="clang-tidy")
    ap.add_argument("--cache-dir", type=pathlib.Path, default=None)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--src", default="src")
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or not args.build_dir:
            return rc
    if not args.build_dir:
        ap.error("--build-dir is required unless --self-test is used")
    return run_all(
        args.repo_root.resolve(),
        args.build_dir.resolve(),
        args.tidy,
        args.cache_dir.resolve() if args.cache_dir else None,
        args.jobs,
        args.src,
    )


if __name__ == "__main__":
    sys.exit(main())

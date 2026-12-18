"""Temporary CI repeat-loop verifying the Windows UCRT first-thread race fix."""

from __future__ import annotations

import collections
import pathlib
import subprocess
import sys
import tempfile
import time


def run(cmd: list[str], cwd: pathlib.Path) -> subprocess.CompletedProcess[str]:
    r = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if r.returncode != 0:
        print(f"COMMAND FAILED ({r.returncode}): {cmd}", file=sys.stderr)
        print(r.stdout, file=sys.stderr)
        print(r.stderr, file=sys.stderr)
        sys.exit(r.returncode)
    return r


def build_target(root: pathlib.Path, target: str) -> None:
    cmd = ["cmd", "/c", rf"scripts\msvc-env.cmd cmake --build --preset win-debug --target {target}"]
    run(cmd, root)


def fmt_rc(rc: int) -> str:
    if rc < 0 or rc > 255:
        return f"0x{rc & 0xFFFFFFFF:08X}"
    return str(rc)


def sweep(
    label: str,
    tool: pathlib.Path,
    packer: pathlib.Path,
    archive: pathlib.Path,
    cap_mib: int,
    timeout_s: int,
    n: int,
    extra_args: list[str],
    lines: list[str],
    stop_after_bad: int = 0,
) -> tuple[collections.Counter[str], list[str]]:
    t0 = time.monotonic()
    counts: collections.Counter[str] = collections.Counter()
    samples: list[str] = []
    ran = 0
    bad = 0
    for i in range(1, n + 1):
        ran = i
        r = subprocess.run(
            [str(tool), "memcap", "--timeout", str(timeout_s), str(cap_mib),
             str(packer), "verify", str(archive), "--quiet", *extra_args],
            text=True,
            capture_output=True,
        )
        k = fmt_rc(r.returncode)
        counts[k] += 1
        if r.returncode not in (0, 5):
            bad += 1
            if len(samples) < 10:
                snippet = ((r.stdout or "") + "\n" + (r.stderr or "")).strip().replace("\r\n", "\n")
                snippet = " | ".join(ln.strip() for ln in snippet.splitlines() if ln.strip())[:400]
                samples.append(f"  iter {i}: rc={k} out={snippet}")
            if stop_after_bad and bad >= stop_after_bad:
                break
    dt = time.monotonic() - t0
    msg = f"{label}: ran={ran}/{n} cap={cap_mib}MiB timeout={timeout_s}s elapsed={dt:.1f}s counts={dict(sorted(counts.items()))}"
    print(msg, flush=True)
    lines.append(msg)
    for s in samples:
        print(s, flush=True)
        lines.append(s)
    return counts, samples


def main() -> int:
    root = pathlib.Path.cwd()
    out_path = pathlib.Path(sys.argv[1])
    lines: list[str] = []

    head = run(["git", "rev-parse", "HEAD"], root).stdout.strip()
    lines.append(f"HEAD: {head}")
    print(f"HEAD: {head}", flush=True)

    run(["cmd", "/c", r"scripts\msvc-env.cmd cmake --preset win-debug -DPACKER_BUILD_GUI=OFF -DPACKER_BUILD_TESTS=ON"], root)
    build_target(root, "packer_cli packer_testtool")

    packer = root / "build" / "win-debug" / "src" / "packer.exe"
    tool = root / "build" / "win-debug" / "tests" / "packer_testtool.exe"

    with tempfile.TemporaryDirectory(prefix="packer-ucrt-verify-") as td:
        tdp = pathlib.Path(td)
        corpus = tdp / "corpus"
        archive = tdp / "m.pkra"
        run([str(tool), "corpus", str(corpus), "--tier", "fast"], root)
        run([str(packer), "create", str(archive), str(corpus), "--profile", "Maximum", "--quiet"], root)
        lines.append(f"archive: {archive.stat().st_size} bytes")
        print(lines[-1], flush=True)

        # 1. Fixed: sweep caps 10..16 MiB (200x each) + 12 MiB 1000x default
        fixed_results: list[tuple[str, collections.Counter[str]]] = []
        c_fix, _ = sweep("FIXED-12-def", tool, packer, archive, 12, 10, 500, [], lines)
        fixed_results.append(("FIXED-12-def", c_fix))
        for cap in (10, 11, 13, 14, 16):
            c, _ = sweep(f"FIXED-{cap}-def", tool, packer, archive, cap, 10, 200, [], lines)
            fixed_results.append((f"FIXED-{cap}-def", c))

        # 2. Revert start_thread only (keep main.cpp Debug CRT hook so _ASSERTE logs & exits 3 fast)
        base = "db3c7f6"
        thread_files = ["src/core/async.hpp", "src/archive/reader.cpp", "src/transforms/batch_pool.hpp"]
        run(["git", "checkout", base, "--", *thread_files], root)
        build_target(root, "packer_cli")
        rev_bad = 0
        for cap in (10, 11, 12, 13, 14, 16):
            c, _ = sweep(f"REVERT-hook-{cap}-def", tool, packer, archive, cap, 5, 500, [], lines, stop_after_bad=10)
            rev_bad += sum(v for k, v in c.items() if k not in ("0", "5"))

        # 3. Exact full revert (including main.cpp) at 12 MiB (500x) and any cap that fired above
        run(["git", "checkout", base, "--", "src/cli/main.cpp"], root)
        build_target(root, "packer_cli")
        c_full, _ = sweep("REVERT-full-12-def", tool, packer, archive, 12, 3, 500, [], lines, stop_after_bad=5)
        rev_bad += sum(v for k, v in c_full.items() if k not in ("0", "5"))
        for cap in (10, 11, 13, 14):
            c, _ = sweep(f"REVERT-full-{cap}-def", tool, packer, archive, cap, 3, 300, [], lines, stop_after_bad=5)
            rev_bad += sum(v for k, v in c.items() if k not in ("0", "5"))

        # 4. Also exercise extract (12 MiB) fixed vs revert (200x each)
        run(["git", "checkout", "HEAD", "--", *thread_files, "src/cli/main.cpp"], root)
        build_target(root, "packer_cli")
        c_rest, _ = sweep("RESTORED-12-def", tool, packer, archive, 12, 10, 100, [], lines)
        fixed_results.append(("RESTORED-12-def", c_rest))

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    ok = True
    for name, cnt in fixed_results:
        bad = {k: v for k, v in cnt.items() if k not in ("0", "5")}
        if bad:
            print(f"FAIL: {name} had unexpected codes: {bad}", file=sys.stderr)
            ok = False
    if rev_bad == 0:
        print("WARN: no revert loop triggered a failure", file=sys.stderr)
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())

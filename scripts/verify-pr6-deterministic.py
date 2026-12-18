#!/usr/bin/env python3
"""Temporary Item 2 evidence harness (deleted before PR merge).

Subcommands:
  races <linux|macos|windows> <build_dir> <log_dir>
  win-hang <build_dir> <log_dir>
"""
from __future__ import annotations

import pathlib
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from collections import Counter

ROOT = pathlib.Path(__file__).resolve().parent.parent


def run_cmd(cmd: list[str], timeout: int = 300) -> subprocess.CompletedProcess[str]:
    try:
        return subprocess.run(
            cmd, cwd=ROOT, capture_output=True, text=True, errors="replace", timeout=timeout
        )
    except subprocess.TimeoutExpired as e:
        out = e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        err = e.stderr.decode("utf-8", "replace") if isinstance(e.stderr, bytes) else (e.stderr or "")
        return subprocess.CompletedProcess(cmd, -999, out, err + f"\n[TIMEOUT after {timeout}s]")


def replace_exact(path: pathlib.Path, old: str, new: str) -> None:
    txt = path.read_text(encoding="utf-8")
    if old not in txt:
        raise RuntimeError(f"Expected snippet not found in {path}:\n{old[:300]}")
    if txt.count(old) != 1:
        raise RuntimeError(f"Snippet matched {txt.count(old)} times in {path}")
    path.write_text(txt.replace(old, new, 1), encoding="utf-8", newline="\n")


def git_restore_src() -> None:
    subprocess.check_call(["git", "checkout", "--", "src/"], cwd=ROOT)


def build_targets(platform: str, build_dir: pathlib.Path, targets: list[str]) -> None:
    if platform == "windows":
        cmd = [
            "cmd", "/c",
            f"scripts\\msvc-env.cmd cmake --build {build_dir} --target {' '.join(targets)}",
        ]
    else:
        cmd = ["cmake", "--build", str(build_dir), "--target", *targets]
    subprocess.check_call(cmd, cwd=ROOT)


def exe_path(platform: str, build_dir: pathlib.Path, rel: str) -> pathlib.Path:
    suffix = ".exe" if platform == "windows" else ""
    return build_dir / (rel + suffix)


def run_gtest_loop(unit_exe: pathlib.Path, filt: str, n: int, label: str, emit) -> tuple[int, int]:
    passed = 0
    failed = 0
    t0 = time.monotonic()
    for i in range(1, n + 1):
        p = run_cmd([str(unit_exe), f"--gtest_filter={filt}", "--gtest_brief=1"], timeout=120)
        if p.returncode == 0:
            passed += 1
        else:
            failed += 1
            if failed <= 3:
                emit(f"[{label} #{i}] FAIL rc={p.returncode}\n{(p.stdout + p.stderr)[-600:]}")
        if n >= 100 and i % 50 == 0:
            emit(f"[{label}] progress {i}/{n}: passed={passed} failed={failed}")
    dt = time.monotonic() - t0
    emit(f"RESULT_{label}: passed={passed}/{n} failed={failed}/{n} elapsed={dt:.1f}s")
    return passed, failed


def run_cli_probe_loop(probe_exe: pathlib.Path, n: int, label: str, emit) -> tuple[int, int, list[float]]:
    passed = 0
    failed = 0
    medians: list[float] = []
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="pkr_sig_") as td:
        for i in range(1, n + 1):
            w = pathlib.Path(td) / f"r{i}"
            p = run_cmd([str(probe_exe), "measure", str(w)], timeout=120)
            out = p.stdout + "\n" + p.stderr
            m = re.search(r"median_ms=([0-9.]+)", out)
            if m:
                medians.append(float(m.group(1)))
            if p.returncode == 0:
                passed += 1
            else:
                failed += 1
                if failed <= 5:
                    emit(f"[{label} #{i}] FAIL rc={p.returncode}: {out.strip()[-400:]}")
            if n >= 100 and i % 50 == 0:
                emit(f"[{label}] progress {i}/{n}: passed={passed} failed={failed}")
    dt = time.monotonic() - t0
    med_s = (
        f"median_of_medians={statistics.median(medians):.2f}ms "
        f"min={min(medians):.2f}ms max={max(medians):.2f}ms"
        if medians else "no_samples"
    )
    emit(f"RESULT_{label}: passed={passed}/{n} failed={failed}/{n} {med_s} elapsed={dt:.1f}s")
    return passed, failed, medians


def revert_create_pr6() -> None:
    p = ROOT / "src/engine/create.cpp"
    replace_exact(
        p,
        "            invoke_after_chunk_read(path, off, got, attempt);\n"
        "            if (off + got < before.size) {\n"
        "                PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());\n"
        "                if (!ok) {\n"
        "                    changed = true;\n"
        "                    break;\n"
        "                }\n"
        "            }\n"
        "            if (!begun)\n"
        "                begin(part);\n"
        "            h.update(part);\n"
        "            if (tf || sim)\n"
        "                whole.insert(whole.end(), part.begin(), part.end());\n"
        "            else\n"
        "                PACKER_TRY_STATUS(b.append(part));\n"
        "            off += got;\n"
        "            pr.done_bytes += got;\n"
        "        }\n"
        "        if (!begun && !changed)\n"
        "            begin({});\n"
        "        std::vector<ChunkRange> ranges;\n"
        "        if (begun && !tf && !sim) {",
        "            invoke_after_chunk_read(path, off, got, attempt);\n"
        "            if (!begun)\n"
        "                begin(part);\n"
        "            h.update(part);\n"
        "            if (tf || sim)\n"
        "                whole.insert(whole.end(), part.begin(), part.end());\n"
        "            else\n"
        "                PACKER_TRY_STATUS(b.append(part));\n"
        "            off += got;\n"
        "            pr.done_bytes += got;\n"
        "            if (off < before.size) {\n"
        "                PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());\n"
        "                if (!ok) {\n"
        "                    changed = true;\n"
        "                    break;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        if (!begun)\n"
        "            begin({});\n"
        "        std::vector<ChunkRange> ranges;\n"
        "        if (!tf && !sim) {",
    )


def revert_extract_pr6() -> None:
    p = ROOT / "src/engine/extract.cpp"
    replace_exact(
        p,
        "    invoke_before_commit(it.dest, stop_);\n"
        "    if (stop_.stop_requested()) {\n"
        "        out->discard();\n"
        "        return false;\n"
        "    }\n",
        "    invoke_before_commit(it.dest, stop_);\n",
    )


def revert_cli_pr6() -> None:
    p = ROOT / "src/cli/cli.cpp"
    txt = p.read_text(encoding="utf-8")
    start_marker = "std::atomic<bool> g_signalled{false};\nvolatile sig_atomic_t g_sig_pipe_write = -1;"
    end_marker = "    bool use_pipes_ = false;\n    std::jthread watch_;\n};\n#endif"
    i = txt.find(start_marker)
    j = txt.find(end_marker)
    if i < 0 or j < 0 or j <= i:
        raise RuntimeError("Could not locate POSIX InterruptGuard block in src/cli/cli.cpp")
    old_block = (
        "std::atomic<bool> g_signalled{false};\n"
        "extern \"C\" void on_signal(int) {\n"
        "    g_signalled.store(true);\n"
        "}\n"
        "class InterruptGuard {\n"
        "public:\n"
        "    InterruptGuard() {\n"
        "        std::signal(SIGINT, on_signal);\n"
        "        std::signal(SIGTERM, on_signal);\n"
        "        watch_ = std::jthread([](const std::stop_token& st) {\n"
        "            while (!st.stop_requested()) {\n"
        "                if (g_signalled.load()) {\n"
        "                    interrupt_source().request_stop();\n"
        "                    return;\n"
        "                }\n"
        "                std::this_thread::sleep_for(std::chrono::milliseconds(50));\n"
        "            }\n"
        "        });\n"
        "    }\n"
        "    ~InterruptGuard() {\n"
        "        watch_.request_stop();\n"
        "        watch_.join();\n"
        "        std::signal(SIGINT, SIG_DFL);\n"
        "        std::signal(SIGTERM, SIG_DFL);\n"
        "    }\n"
        "    InterruptGuard(const InterruptGuard&) = delete;\n"
        "    InterruptGuard& operator=(const InterruptGuard&) = delete;\n"
        "private:\n"
        "    std::jthread watch_;\n"
        "};\n"
        "#endif"
    )
    txt = txt[:i] + old_block + txt[j + len(end_marker):]
    p.write_text(txt, encoding="utf-8", newline="\n")


def probe_macos_memcap(emit) -> None:
    src = r"""
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
static void try_limit(const char* name, int res, rlim_t cap) {
    struct rlimit r = {cap, cap};
    int rc = setrlimit(res, &r);
    int e = errno;
    struct rlimit got = {0, 0};
    getrlimit(res, &got);
    size_t sz = 64u << 20;
    void* p = malloc(sz);
    int touched_m = 0;
    if (p) { memset(p, 0x5A, sz); touched_m = 1; free(p); }
    void* q = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    int touched_mm = 0;
    if (q != MAP_FAILED) { memset(q, 0xA5, sz); touched_mm = 1; munmap(q, sz); }
    printf("MACOS_PROBE %s cap=%llu setrlimit_rc=%d errno=%d cur=%llu max=%llu malloc64=%d mmap64=%d\n",
           name, (unsigned long long)cap, rc, e, (unsigned long long)got.rlim_cur,
           (unsigned long long)got.rlim_max, touched_m, touched_mm);
}
int main(void) {
    try_limit("RLIMIT_AS", RLIMIT_AS, 16ull << 20);
    try_limit("RLIMIT_DATA", RLIMIT_DATA, 16ull << 20);
    try_limit("RLIMIT_RSS", RLIMIT_RSS, 16ull << 20);
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as td:
        cfile = pathlib.Path(td) / "probe.c"
        exe = pathlib.Path(td) / "probe"
        cfile.write_text(src, encoding="utf-8")
        subprocess.check_call(["cc", "-O2", str(cfile), "-o", str(exe)])
        p = run_cmd([str(exe)], timeout=60)
        for ln in (p.stdout + p.stderr).splitlines():
            emit(ln)


def revert_f5bacba_exact() -> None:
    for rel in (
        "src/engine/create.cpp",
        "src/engine/optimizer.cpp",
        "src/engine/dictionary.cpp",
        "src/engine/analyze.cpp",
    ):
        p = ROOT / rel
        txt = p.read_text(encoding="utf-8")
        if '#include "core/async.hpp"' not in txt:
            raise RuntimeError(f"Missing async.hpp include in {rel}")
        txt = txt.replace('#include "core/async.hpp"', "#include <future>")
        txt = txt.replace("TaskHandle<", "std::future<")
        txt = txt.replace("spawn_task(", "std::async(std::launch::async, ")
        p.write_text(txt, encoding="utf-8", newline="\n")
    create_p = ROOT / "src/engine/create.cpp"
    replace_exact(create_p, "lane.training.wait();", "(void)lane.training.get();")
    replace_exact(create_p, "p.result.wait();", "(void)p.result.get();")
    replace_exact(
        create_p,
        "inflight_.front().result.ready()",
        "inflight_.front().result.wait_for(std::chrono::seconds(0)) == std::future_status::ready",
    )
    replace_exact(
        ROOT / "src/engine/optimizer.cpp",
        "                std::vector<std::future<void>> fs;\n"
        "                fs.reserve(n - 1);\n"
        "                for (std::size_t k = 1; k < n; ++k)\n"
        "                    fs.push_back(std::async(std::launch::async, [&fn, &t = trials[todo[i + k]]] { fn(t); }));\n"
        "                fn(trials[todo[i]]);\n"
        "                for (auto& f : fs)\n"
        "                    f.get();",
        "                std::vector<std::future<void>> fs;\n"
        "                for (std::size_t k = 0; k < n; ++k)\n"
        "                    fs.push_back(std::async(std::launch::async, [&fn, &t = trials[todo[i + k]]] { fn(t); }));\n"
        "                for (auto& f : fs)\n"
        "                    f.get();",
    )


def main_races(platform: str, build_dir: pathlib.Path, log_dir: pathlib.Path) -> int:
    log_dir.mkdir(parents=True, exist_ok=True)
    lines: list[str] = []

    def emit(s: str) -> None:
        print(s, flush=True)
        lines.append(s)

    unit = exe_path(platform, build_dir, "tests/packer_unit_tests")
    probe = exe_path(platform, build_dir, "tests/packer_cli_interrupt_probe")
    ok = True
    try:
        emit(f"=== Item 2 Fixed 200x deterministic loops ({platform}) ===")
        _, f1 = run_gtest_loop(unit, "Engine.MidReadFileChangeDoesNotBufferStaleChunk", 200, "CREATE_FIXED_200", emit)
        _, f2 = run_gtest_loop(unit, "Engine.StopRequestedAfterDigestDiscardsTempAndDoesNotCommit", 200, "EXTRACT_FIXED_200", emit)
        _, f3, _ = run_cli_probe_loop(probe, 200, "CLI_FIXED_200", emit)
        _, f4 = run_gtest_loop(unit, "Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently", 5, "CHANGING_FAST_5", emit)
        _, f5 = run_gtest_loop(unit, "Engine.AFileThatChangesSlowlyIsArchivedConsistently", 5, "CHANGING_SLOW_5", emit)
        if f1 or f2 or f3 or f4 or f5:
            ok = False

        emit(f"\n=== Item 2 Revert 20x loops ({platform}) ===")
        revert_create_pr6()
        build_targets(platform, build_dir, ["packer_unit_tests"])
        _, rf1 = run_gtest_loop(unit, "Engine.MidReadFileChangeDoesNotBufferStaleChunk", 20, "CREATE_REVERT_20", emit)
        git_restore_src()
        if rf1 < 19:
            ok = False

        revert_extract_pr6()
        build_targets(platform, build_dir, ["packer_unit_tests"])
        _, rf2 = run_gtest_loop(unit, "Engine.StopRequestedAfterDigestDiscardsTempAndDoesNotCommit", 20, "EXTRACT_REVERT_20", emit)
        git_restore_src()
        if rf2 < 19:
            ok = False

        if platform != "windows":
            revert_cli_pr6()
            build_targets(platform, build_dir, ["packer_cli_interrupt_probe"])
            _, rf3, _ = run_cli_probe_loop(probe, 20, "CLI_REVERT_20", emit)
            git_restore_src()
            if rf3 < 19:
                ok = False
        else:
            emit("RESULT_CLI_REVERT_20: skipped (PR #6 self-pipe change in src/cli/cli.cpp is POSIX-only)")

        if platform == "macos":
            emit("\n=== macOS memory-cap probe ===")
            probe_macos_memcap(emit)

        emit(f"\n=== Restored check ({platform}) ===")
        build_targets(platform, build_dir, ["packer_unit_tests", "packer_cli_interrupt_probe"])
        _, r1 = run_gtest_loop(unit, "Engine.MidReadFileChangeDoesNotBufferStaleChunk", 1, "CREATE_RESTORED", emit)
        _, r2 = run_gtest_loop(unit, "Engine.StopRequestedAfterDigestDiscardsTempAndDoesNotCommit", 1, "EXTRACT_RESTORED", emit)
        _, r3, _ = run_cli_probe_loop(probe, 1, "CLI_RESTORED", emit)
        if r1 or r2 or r3:
            ok = False
    finally:
        git_restore_src()
        (log_dir / f"{platform}-item2-evidence.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return 0 if ok else 1


def main_win_hang(build_dir: pathlib.Path, log_dir: pathlib.Path) -> int:
    log_dir.mkdir(parents=True, exist_ok=True)
    lines: list[str] = []

    def emit(s: str) -> None:
        print(s, flush=True)
        lines.append(s)

    try:
        emit("=== Item 2 Exact f5bacba revert (50 runs, EVERY exit code logged) ===")
        revert_f5bacba_exact()
        build_targets("windows", build_dir, ["packer_cli", "packer_testtool"])
        passed = 0
        hangs = 0
        failures = 0
        by_cap_exit: Counter[str] = Counter()
        by_cap: Counter[int] = Counter()
        by_exit: Counter[str] = Counter()
        t0 = time.monotonic()
        for i in range(1, 51):
            p = run_cmd(
                ["ctest", "--test-dir", str(build_dir), "-R", r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", "-V"],
                timeout=360,
            )
            out = p.stdout + "\n" + p.stderr
            caps = re.findall(r"MEMCAP cap_mib=(\d+) exit=(.+?) status=(\S+) detail=(.*)$", out, re.M)
            cap_summary = ", ".join(f"{c}:{ex.strip()}" for c, ex, _, _ in caps)
            if p.returncode == 0:
                passed += 1
                emit(f"RUN {i:02d}/50 PASS [{cap_summary}]")
                continue
            low = out.lower()
            is_hang = (
                p.returncode == -999
                or "the program did not end within" in low
                or "***timeout" in low
                or "test time exceeded" in low
            )
            m_crash = re.search(r"crash or undocumented exit code (.+?) at (\d+) MiB", out)
            if is_hang:
                hangs += 1
                cap_i = int(m_crash.group(2)) if m_crash else (int(caps[-1][0]) if caps else -1)
                ex_s = "TIMEOUT"
            elif m_crash:
                failures += 1
                ex_s = m_crash.group(1).strip()
                cap_i = int(m_crash.group(2))
            else:
                failures += 1
                cap_i = int(caps[-1][0]) if caps else -1
                ex_s = f"unparsed(ctest_rc={p.returncode})"
            by_cap[cap_i] += 1
            by_exit[ex_s] += 1
            by_cap_exit[f"{cap_i} MiB: {ex_s}"] += 1
            emit(f"RUN {i:02d}/50 {'HANG' if is_hang else 'FAIL'} cap={cap_i} MiB exit={ex_s!r} [{cap_summary}]")
            if ex_s.startswith("unparsed"):
                emit(f"  RAW_TAIL: {out[-500:]!r}")
        dt = time.monotonic() - t0
        emit(f"\nRESULT_WIN_HANG_REVERT_50: passed={passed}/50 hangs={hangs}/50 failures={failures}/50 elapsed={dt:.1f}s")
        emit(f"BY_CAP: {dict(sorted(by_cap.items(), reverse=True))}")
        emit(f"BY_EXIT: {dict(by_exit.most_common())}")
        emit(f"BY_CAP_EXIT: {dict(sorted(by_cap_exit.items()))}")

        git_restore_src()
        build_targets("windows", build_dir, ["packer_cli", "packer_testtool"])
        pr = run_cmd(
            ["ctest", "--test-dir", str(build_dir), "-R", r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", "-V"],
            timeout=360,
        )
        rcaps = re.findall(r"MEMCAP cap_mib=(\d+) exit=(.+?) status=(\S+)", pr.stdout + pr.stderr)
        emit(f"RESTORED_CHECK rc={pr.returncode} caps={[(int(c), ex.strip(), st) for c, ex, st in rcaps]}")
        ok = pr.returncode == 0
    finally:
        git_restore_src()
        (log_dir / "windows-hang-50-evidence.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return 0 if ok else 1


def main() -> int:
    if len(sys.argv) == 5 and sys.argv[1] == "races":
        return main_races(sys.argv[2], pathlib.Path(sys.argv[3]), pathlib.Path(sys.argv[4]))
    if len(sys.argv) == 4 and sys.argv[1] == "win-hang":
        return main_win_hang(pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3]))
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())

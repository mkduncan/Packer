#!/usr/bin/env python3
"""Temporary PR #6 evidence runner:
- windows:
  1) 50 runs of full.Cli.MemoryCapNestedTasksDoNotHang with the zstd fastcover.c patch applied
  2) 50 runs with the fastcover.c patch reverted in build/win-release/_deps/zstd-src
  3) f5bacba Windows hang revert checks under a 60s timeout (both .wait()-kept and exact revert)
- posix <build_dir>:
  1) 200 runs of Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently
  2) 200 runs of full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from collections import Counter

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_WIN = ROOT / "build" / "win-release"

FC_PATCHED = (
    "      U16* segmentFreqs = (U16 *)calloc(((U64)1 << parameters.f), sizeof(U16));\n"
    "      if (!segmentFreqs) {\n"
    "        FASTCOVER_ctx_destroy(&ctx);\n"
    "        return ERROR(memory_allocation);\n"
    "      }\n"
    "      const size_t tail = FASTCOVER_buildDictionary(&ctx, ctx.freqs, dictBuffer,"
)
FC_UNPATCHED = (
    "      U16* segmentFreqs = (U16 *)calloc(((U64)1 << parameters.f), sizeof(U16));\n"
    "      const size_t tail = FASTCOVER_buildDictionary(&ctx, ctx.freqs, dictBuffer,"
)


def run_cmd(cmd: list[str], capture: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=ROOT,
        capture_output=capture,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def replace_exact(path: pathlib.Path, old: str, new: str) -> None:
    txt = path.read_text(encoding="utf-8")
    if old not in txt:
        raise RuntimeError(f"Snippet not found in {path}:\n{old}")
    path.write_text(txt.replace(old, new, 1), encoding="utf-8", newline="\n")


def revert_f5bacba(keep_wait_dtor: bool) -> None:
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
    if not keep_wait_dtor:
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


def restore_src() -> None:
    subprocess.check_call(["git", "checkout", "--", "src/"], cwd=ROOT)


def build_win(*targets: str) -> None:
    p = run_cmd(
        ["cmd", "/c", "scripts\\msvc-env.cmd", "cmake", "--build", "--preset", "win-release", "--target", *targets]
    )
    if p.returncode != 0:
        raise RuntimeError(f"Build failed ({p.returncode}):\n{p.stdout}\n{p.stderr}")


def parse_memcap_failure(output: str) -> str:
    caps = re.findall(r"memcap --timeout \d+ (\d+).*?exit ([^\n]+)", output, re.S)
    m = re.search(r"exit code ([^\n]+?) at (\d+ MiB)", output)
    if m:
        return f"{m.group(2)}: {m.group(1).strip()}"
    m2 = re.search(r"memcap (\d+) [^\n]+\nexit ([^\n]+)", output)
    if m2:
        return f"{m2.group(1)} MiB: {m2.group(2).strip()}"
    if "timed out" in output.lower() or "timeout" in output.lower():
        return "timeout"
    if caps:
        last_cap, last_exit = caps[-1]
        return f"{last_cap} MiB: {last_exit.strip()}"
    return "nonzero"


def run_win_loop(test_regex: str, n: int, label: str) -> tuple[int, int, Counter[str]]:
    passed = 0
    failed = 0
    reasons: Counter[str] = Counter()
    t0 = time.monotonic()
    for i in range(1, n + 1):
        p = run_cmd(["ctest", "--test-dir", str(BUILD_WIN), "-R", test_regex, "--output-on-failure"])
        if p.returncode == 0:
            passed += 1
        else:
            failed += 1
            reason = parse_memcap_failure(p.stdout + "\n" + p.stderr)
            reasons[reason] += 1
            if failed <= 5:
                print(f"[{label} #{i}] FAIL ({reason})", flush=True)
        if i % 10 == 0 or i == n:
            print(f"[{label}] progress {i}/{n}: passed={passed} failed={failed}", flush=True)
    dt = time.monotonic() - t0
    print(f"{label}: passed={passed}/{n} failed={failed}/{n} elapsed={dt:.1f}s reasons={dict(reasons)}", flush=True)
    return passed, failed, reasons


def main_windows(log_dir: pathlib.Path) -> int:
    fc_path = BUILD_WIN / "_deps" / "zstd-src" / "lib" / "dictBuilder" / "fastcover.c"
    lines: list[str] = []

    def emit(s: str) -> None:
        print(s, flush=True)
        lines.append(s)

    try:
        emit("=== Part 1: zstd fastcover.c patch applied (50 runs, 160..24 MiB) ===")
        assert FC_PATCHED in fc_path.read_text(encoding="utf-8"), "fastcover.c should be patched"
        p1, f1, r1 = run_win_loop(r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", 50, "ZSTD_PATCHED")
        emit(f"RESULT_ZSTD_PATCHED: {p1}/50 passed, {f1}/50 failed, reasons={dict(r1)}")
        if f1 != 0:
            emit("FAIL: Patched zstd failed in 50-run loop")
            return 1

        emit("\n=== Part 2: zstd fastcover.c patch reverted (50 runs, 160..24 MiB) ===")
        replace_exact(fc_path, FC_PATCHED, FC_UNPATCHED)
        build_win("packer_cli")
        p2, f2, r2 = run_win_loop(r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", 50, "ZSTD_REVERTED")
        emit(f"RESULT_ZSTD_REVERTED: {p2}/50 passed, {f2}/50 failed, reasons={dict(r2)}")

        emit("\n=== Restore zstd fastcover.c via configure and verify ===")
        replace_exact(fc_path, FC_UNPATCHED, FC_PATCHED)
        build_win("packer_cli")
        if f2 == 0:
            emit("FAIL: Unpatched zstd did not fail in 50 runs")
            return 1

        emit("\n=== Part 3: f5bacba Windows hang revert checks under timeout ===")
        # 3a: std::async reverted everywhere, keep .wait() in ~Builder() so dtor does not abort early
        revert_f5bacba(keep_wait_dtor=True)
        build_win("packer_cli")
        for test_re, tag in [
            (r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", "HANG_REVERT_WAITDTOR_NESTED"),
            (r"^full\.Cli\.MemoryCapEndsWithADocumentedExitCode$", "HANG_REVERT_WAITDTOR_MEMCAP"),
        ]:
            _, nf, nr = run_win_loop(test_re, 3, tag)
            emit(f"RESULT_{tag}: failed={nf}/3 reasons={dict(nr)}")
        restore_src()

        # 3b: exact f5bacba revert (.get() in ~Builder() as well)
        revert_f5bacba(keep_wait_dtor=False)
        build_win("packer_cli")
        _, nf_exact, nr_exact = run_win_loop(r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", 3, "HANG_REVERT_EXACT")
        emit(f"RESULT_HANG_REVERT_EXACT: failed={nf_exact}/3 reasons={dict(nr_exact)}")
        restore_src()

        emit("\n=== Part 4: Restore and verify clean state ===")
        build_win("packer_cli", "packer_unit_tests")
        chk = run_cmd(["ctest", "--test-dir", str(BUILD_WIN), "-R", r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", "--output-on-failure"])
        emit(f"RESTORED_CHECK_EXIT={chk.returncode}")
        return 0 if chk.returncode == 0 else 1
    finally:
        try:
            restore_src()
        except Exception:
            pass
        if fc_path.is_file():
            txt = fc_path.read_text(encoding="utf-8")
            if FC_UNPATCHED in txt and FC_PATCHED not in txt:
                fc_path.write_text(txt.replace(FC_UNPATCHED, FC_PATCHED, 1), encoding="utf-8", newline="\n")
        (log_dir / "windows-evidence.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def main_posix(build_rel: str, log_dir: pathlib.Path) -> int:
    build_dir = ROOT / build_rel
    unit_exe = build_dir / "tests" / "packer_unit_tests"
    lines: list[str] = []

    def emit(s: str) -> None:
        print(s, flush=True)
        lines.append(s)

    with tempfile.TemporaryDirectory() as tmp:
        xml_path = pathlib.Path(tmp) / "changing.xml"
        t0 = time.monotonic()
        passed = 0
        failed = 0
        outcomes: Counter[str] = Counter()
        for i in range(1, 201):
            p = run_cmd(
                [
                    str(unit_exe),
                    "--gtest_filter=Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently",
                    f"--gtest_output=xml:{xml_path}",
                ]
            )
            if p.returncode == 0:
                passed += 1
                if xml_path.is_file():
                    root = ET.fromstring(xml_path.read_text(encoding="utf-8"))
                    for prop in root.findall(".//property[@name='outcome']"):
                        outcomes[prop.attrib.get("value", "?")] += 1
            else:
                failed += 1
                emit(f"[CHANGING #{i}] FAIL exit={p.returncode}\n{p.stdout[-800:]}\n{p.stderr[-400:]}")
            if i % 50 == 0:
                emit(f"[CHANGING] progress {i}/200: passed={passed} failed={failed} outcomes={dict(outcomes)}")
        dt = time.monotonic() - t0
        emit(f"RESULT_CHANGING_200: passed={passed}/200 failed={failed}/200 outcomes={dict(outcomes)} elapsed={dt:.1f}s")

        t1 = time.monotonic()
        ipass = 0
        ifail = 0
        for i in range(1, 201):
            p = run_cmd(
                [
                    "ctest",
                    "--test-dir",
                    str(build_dir),
                    "-R",
                    r"^full\.Cli\.InterruptCancelsAndLeavesNoTemporaryFiles$",
                    "--output-on-failure",
                ]
            )
            if p.returncode == 0:
                ipass += 1
            else:
                ifail += 1
                emit(f"[INTERRUPT #{i}] FAIL exit={p.returncode}\n{p.stdout[-800:]}\n{p.stderr[-400:]}")
            if i % 50 == 0:
                emit(f"[INTERRUPT] progress {i}/200: passed={ipass} failed={ifail}")
        dt2 = time.monotonic() - t1
        emit(f"RESULT_INTERRUPT_200: passed={ipass}/200 failed={ifail}/200 elapsed={dt2:.1f}s")

    (log_dir / "posix-evidence.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return 0 if (failed == 0 and ifail == 0) else 1


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: verify-pr6-evidence.py windows | posix <build_dir>", file=sys.stderr)
        return 2
    log_dir = ROOT / "build" / "pr6-evidence"
    log_dir.mkdir(parents=True, exist_ok=True)
    mode = sys.argv[1]
    if mode == "windows":
        return main_windows(log_dir)
    if mode == "posix" and len(sys.argv) >= 3:
        return main_posix(sys.argv[2], log_dir)
    print("invalid arguments", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())

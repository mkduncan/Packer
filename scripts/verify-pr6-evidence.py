#!/usr/bin/env python3
"""Temporary PR #6 follow-up evidence runner.

Modes:
  races <platform> <build_dir>
    platform: linux | macos | windows
    1) Run full.Cli.MemoryCapNestedTasksDoNotHang 5 times and log per-cap exit codes and details.
    2) Run Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently 200 times across the delay
       schedule (0..200000 us) and log reported vs archived outcomes (and per-delay breakdown).
    3) Run full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles 200 times.
    4) Revert the PR #6 changing-file fix in src/engine/create.cpp, rebuild, run 200 times.
    5) Revert the PR #6 interrupt fix (src/cli/cli.cpp + src/engine/extract.cpp on POSIX;
       src/engine/extract.cpp on Windows), rebuild, run 200 times.
    6) Restore src/, rebuild, and run one sanity check of both tests.

  windows-hang <build_dir>
    1) Apply the exact revert of f5bacba (TaskHandle -> std::async, .wait() -> .get() in ~Builder())
       while keeping the zstd 1.6.0 fastcover.c OOM NULL-check patch intact.
    2) Run full.Cli.MemoryCapNestedTasksDoNotHang 50 times (each cap has a 60 s timeout).
    3) Classify every run as pass, hang/timeout, or crash/other (with cap and exit code).
    4) Restore src/, rebuild, and run one sanity check.
"""
from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from collections import Counter, defaultdict

ROOT = pathlib.Path(__file__).resolve().parent.parent

DELAY_SCHEDULE_US = [0, 500, 1000, 2000, 5000, 10000, 20000, 50000, 100000, 200000]

CREATE_FIXED = """\
            if (off + got < before.size) {
                PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());
                if (!ok) {
                    changed = true;
                    break;
                }
            }
            if (!begun)
                begin(part);
            h.update(part);
            if (tf || sim)
                whole.insert(whole.end(), part.begin(), part.end());
            else
                PACKER_TRY_STATUS(b.append(part));
            off += got;
            pr.done_bytes += got;
        }
        if (!begun && !changed)
            begin({});
        std::vector<ChunkRange> ranges;
        if (begun && !tf && !sim) {
            PACKER_TRY_ASSIGN(ranges, b.end_stream());
        }"""

CREATE_REVERTED = """\
            if (!begun)
                begin(part);
            h.update(part);
            if (tf || sim)
                whole.insert(whole.end(), part.begin(), part.end());
            else
                PACKER_TRY_STATUS(b.append(part));
            off += got;
            pr.done_bytes += got;
            if (off < before.size) {
                PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());
                if (!ok) {
                    changed = true;
                    break;
                }
            }
        }
        if (!begun)
            begin({});
        std::vector<ChunkRange> ranges;
        if (!tf && !sim) {
            PACKER_TRY_ASSIGN(ranges, b.end_stream());
        }"""


def run_cmd(cmd: list[str], env: dict[str, str] | None = None, timeout: int | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def replace_exact(path: pathlib.Path, old: str, new: str) -> None:
    txt = path.read_text(encoding="utf-8")
    if old not in txt:
        raise RuntimeError(f"Snippet not found in {path}:\n{old[:300]}")
    path.write_text(txt.replace(old, new, 1), encoding="utf-8", newline="\n")


def restore_src() -> None:
    subprocess.check_call(["git", "checkout", "--", "src/"], cwd=ROOT)


def build_targets(platform: str, build_dir: pathlib.Path, *targets: str) -> None:
    if platform == "windows":
        cmd = ["cmd", "/c", "scripts\\msvc-env.cmd", "cmake", "--build", str(build_dir), "--target", *targets]
    else:
        cmd = ["cmake", "--build", str(build_dir), "--target", *targets]
    p = run_cmd(cmd)
    if p.returncode != 0:
        raise RuntimeError(f"Build failed ({p.returncode}):\n{p.stdout[-4000:]}\n{p.stderr[-2000:]}")


def unit_exe_path(platform: str, build_dir: pathlib.Path) -> pathlib.Path:
    name = "packer_unit_tests.exe" if platform == "windows" else "packer_unit_tests"
    return build_dir / "tests" / name


def parse_memcap_lines(output: str) -> list[tuple[int, str, str, str]]:
    out = []
    for m in re.finditer(r"MEMCAP cap_mib=(\d+) exit=(\S+) status=(\S+) detail=(.*)", output):
        out.append((int(m.group(1)), m.group(2), m.group(3), m.group(4).strip()))
    return out


def run_memcap_once(build_dir: pathlib.Path, timeout: int = 360) -> tuple[int, str, list[tuple[int, str, str, str]]]:
    try:
        p = run_cmd(
            [
                "ctest",
                "--test-dir",
                str(build_dir),
                "-R",
                r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$",
                "-V",
            ],
            timeout=timeout,
        )
        combined = p.stdout + "\n" + p.stderr
        return p.returncode, combined, parse_memcap_lines(combined)
    except subprocess.TimeoutExpired as exc:
        combined = (exc.stdout or "") + "\n" + (exc.stderr or "")
        return -999, combined, parse_memcap_lines(combined)


def run_changing_loop(platform: str, build_dir: pathlib.Path, n: int, label: str, emit) -> tuple[int, int, Counter[str]]:
    exe = unit_exe_path(platform, build_dir)
    passed = 0
    failed = 0
    outcomes: Counter[str] = Counter()
    by_delay: dict[int, Counter[str]] = defaultdict(Counter)
    grew_archived = 0
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp:
        xml_path = pathlib.Path(tmp) / "changing.xml"
        for i in range(n):
            delay_us = DELAY_SCHEDULE_US[i % len(DELAY_SCHEDULE_US)]
            env = os.environ.copy()
            env["PACKER_TEST_CHANGING_WRITER_DELAY_US"] = str(delay_us)
            if xml_path.exists():
                xml_path.unlink()
            p = run_cmd(
                [
                    str(exe),
                    "--gtest_filter=Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently",
                    f"--gtest_output=xml:{xml_path}",
                ],
                env=env,
                timeout=120,
            )
            if p.returncode == 0:
                passed += 1
                props: dict[str, str] = {}
                if xml_path.is_file():
                    root = ET.fromstring(xml_path.read_text(encoding="utf-8"))
                    for prop in root.findall(".//property"):
                        props[prop.attrib.get("name", "")] = prop.attrib.get("value", "")
                oc = props.get("outcome", "?")
                outcomes[oc] += 1
                by_delay[delay_us][oc] += 1
                if oc == "archived" and int(props.get("grew_bytes", "0")) > 0:
                    grew_archived += 1
            else:
                failed += 1
                if failed <= 5:
                    emit(f"[{label} #{i + 1} delay_us={delay_us}] FAIL exit={p.returncode}\n{p.stdout[-800:]}\n{p.stderr[-400:]}")
            if (i + 1) % 50 == 0:
                emit(f"[{label}] progress {i + 1}/{n}: passed={passed} failed={failed} outcomes={dict(outcomes)}")
    dt = time.monotonic() - t0
    emit(
        f"RESULT_{label}: passed={passed}/{n} failed={failed}/{n} outcomes={dict(outcomes)} "
        f"archived_with_growth={grew_archived} elapsed={dt:.1f}s"
    )
    for d in DELAY_SCHEDULE_US:
        emit(f"  {label}_DELAY delay_us={d}: {dict(by_delay[d])}")
    return passed, failed, outcomes


def run_interrupt_loop(build_dir: pathlib.Path, n: int, label: str, emit) -> tuple[int, int, Counter[str]]:
    passed = 0
    failed = 0
    reasons: Counter[str] = Counter()
    t0 = time.monotonic()
    for i in range(1, n + 1):
        p = run_cmd(
            [
                "ctest",
                "--test-dir",
                str(build_dir),
                "-R",
                r"^full\.Cli\.InterruptCancelsAndLeavesNoTemporaryFiles$",
                "--output-on-failure",
            ],
            timeout=180,
        )
        if p.returncode == 0:
            passed += 1
        else:
            failed += 1
            out = p.stdout + "\n" + p.stderr
            m = re.search(r"interrupted; exit (\S+), (\d+) temporary files left", out)
            m2 = re.search(r"the program ended \(exit (\S+)\) before a temporary file appeared", out)
            if m:
                reasons[f"exit={m.group(1)},tmp={m.group(2)}"] += 1
            elif m2:
                reasons[f"ended_early_exit={m2.group(1)}"] += 1
            else:
                reasons[f"ctest_rc={p.returncode}"] += 1
            if failed <= 5:
                emit(f"[{label} #{i}] FAIL exit={p.returncode}\n{p.stdout[-800:]}\n{p.stderr[-400:]}")
        if i % 50 == 0:
            emit(f"[{label}] progress {i}/{n}: passed={passed} failed={failed} reasons={dict(reasons)}")
    dt = time.monotonic() - t0
    emit(f"RESULT_{label}: passed={passed}/{n} failed={failed}/{n} reasons={dict(reasons)} elapsed={dt:.1f}s")
    return passed, failed, reasons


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
    lines: list[str] = []

    def emit(s: str) -> None:
        print(s, flush=True)
        lines.append(s)

    overall_ok = True
    try:
        emit(f"=== Part 1: MemoryCapNestedTasksDoNotHang per-cap logging ({platform}, 5 runs) ===")
        per_cap: dict[int, Counter[str]] = defaultdict(Counter)
        mc_pass = 0
        for i in range(1, 6):
            rc, out, rows = run_memcap_once(build_dir)
            if rc == 0:
                mc_pass += 1
            else:
                overall_ok = False
                emit(f"[MEMCAP #{i}] FAIL rc={rc}\n{out[-1200:]}")
            for cap, ex, st, det in rows:
                per_cap[cap][f"exit={ex} ({st}: {det})"] += 1
        emit(f"RESULT_MEMCAP_5: passed={mc_pass}/5")
        for cap in sorted(per_cap.keys(), reverse=True):
            emit(f"  MEMCAP_SUMMARY cap_mib={cap}: {dict(per_cap[cap])}")

        emit(f"\n=== Part 2: Fixed race tests ({platform}, 200 runs each) ===")
        _, cf_fail, cf_out = run_changing_loop(platform, build_dir, 200, "CHANGING_FIXED_200", emit)
        if cf_fail != 0:
            overall_ok = False
        if cf_out.get("reported", 0) == 0 or cf_out.get("archived", 0) == 0:
            emit(f"WARNING: CHANGING_FIXED_200 did not hit both outcomes: {dict(cf_out)}")
            overall_ok = False

        _, int_fail, _ = run_interrupt_loop(build_dir, 200, "INTERRUPT_FIXED_200", emit)
        if int_fail != 0:
            overall_ok = False

        emit(f"\n=== Part 3: Reverted changing-file fix (src/engine/create.cpp, {platform}, 200 runs) ===")
        replace_exact(ROOT / "src/engine/create.cpp", CREATE_FIXED, CREATE_REVERTED)
        build_targets(platform, build_dir, "packer_unit_tests")
        run_changing_loop(platform, build_dir, 200, "CHANGING_REVERTED_200", emit)
        restore_src()

        emit(f"\n=== Part 4: Reverted interrupt fix ({platform}, 200 runs) ===")
        subprocess.check_call(["git", "checkout", "faa463c", "--", "src/engine/extract.cpp"], cwd=ROOT)
        if platform != "windows":
            subprocess.check_call(["git", "checkout", "faa463c", "--", "src/cli/cli.cpp"], cwd=ROOT)
            emit("Reverted src/cli/cli.cpp (POSIX self-pipe -> 50 ms poll) and src/engine/extract.cpp")
        else:
            emit("Reverted src/engine/extract.cpp (src/cli/cli.cpp change is POSIX-only)")
        build_targets(platform, build_dir, "packer_cli")
        run_interrupt_loop(build_dir, 200, "INTERRUPT_REVERTED_200", emit)
        restore_src()

        emit(f"\n=== Part 5: Restore and verify clean state ({platform}) ===")
        build_targets(platform, build_dir, "packer_cli", "packer_unit_tests")
        chk1 = run_cmd([str(unit_exe_path(platform, build_dir)), "--gtest_filter=Engine.AFileThatKeepsChangingIsReportedOrArchivedConsistently"])
        chk2 = run_cmd(["ctest", "--test-dir", str(build_dir), "-R", r"^full\.Cli\.InterruptCancelsAndLeavesNoTemporaryFiles$", "--output-on-failure"])
        emit(f"RESTORED_CHECK changing_rc={chk1.returncode} interrupt_rc={chk2.returncode}")
        if chk1.returncode != 0 or chk2.returncode != 0:
            overall_ok = False
    finally:
        try:
            restore_src()
        except Exception:
            pass
        (log_dir / f"{platform}-races-evidence.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return 0 if overall_ok else 1


def main_windows_hang(build_dir: pathlib.Path, log_dir: pathlib.Path) -> int:
    lines: list[str] = []

    def emit(s: str) -> None:
        print(s, flush=True)
        lines.append(s)

    ok = True
    try:
        emit("=== Exact f5bacba revert (50 runs of MemoryCapNestedTasksDoNotHang, 60 s per-cap timeout) ===")
        revert_f5bacba_exact()
        build_targets("windows", build_dir, "packer_cli")
        passed = 0
        hangs = 0
        crashes = 0
        other = 0
        reasons: Counter[str] = Counter()
        t0 = time.monotonic()
        for i in range(1, 51):
            rc, out, rows = run_memcap_once(build_dir, timeout=400)
            if rc == 0:
                passed += 1
            else:
                low = out.lower()
                last_row = rows[-1] if rows else None
                cap_str = f"{last_row[0]} MiB" if last_row else "unknown_cap"
                if rc == -999 or "did not end within" in low or "***timeout" in low or "test time exceeded" in low:
                    hangs += 1
                    reasons[f"HANG@{cap_str}"] += 1
                    emit(f"[HANG_REVERT #{i}] HANG at {cap_str}\n{out[-1200:]}")
                elif last_row is not None and last_row[1] not in ("0", "1", "5"):
                    crashes += 1
                    reasons[f"CRASH@{cap_str}:{last_row[1]}"] += 1
                    if crashes <= 10:
                        emit(f"[HANG_REVERT #{i}] CRASH at {cap_str}: exit={last_row[1]} detail={last_row[3]}")
                else:
                    other += 1
                    reasons[f"OTHER@{cap_str}:ctest_rc={rc}"] += 1
                    if other <= 10:
                        emit(f"[HANG_REVERT #{i}] OTHER rc={rc} at {cap_str}\n{out[-800:]}")
            if i % 10 == 0:
                emit(f"[HANG_REVERT] progress {i}/50: passed={passed} hangs={hangs} crashes={crashes} other={other} reasons={dict(reasons)}")
        dt = time.monotonic() - t0
        emit(
            f"RESULT_WINDOWS_HANG_REVERT_50: passed={passed}/50 hangs={hangs}/50 crashes={crashes}/50 "
            f"other={other}/50 reasons={dict(reasons)} elapsed={dt:.1f}s"
        )
        restore_src()
        build_targets("windows", build_dir, "packer_cli")
        chk_rc, _, chk_rows = run_memcap_once(build_dir)
        emit(f"RESTORED_CHECK rc={chk_rc} caps={[(c, e, s) for c, e, s, _ in chk_rows]}")
        if chk_rc != 0:
            ok = False
    finally:
        try:
            restore_src()
        except Exception:
            pass
        (log_dir / "windows-hang-evidence.txt").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return 0 if ok else 1


def main() -> int:
    log_dir = ROOT / "build" / "pr6-evidence"
    log_dir.mkdir(parents=True, exist_ok=True)
    if len(sys.argv) == 4 and sys.argv[1] == "races":
        return main_races(sys.argv[2], ROOT / sys.argv[3], log_dir)
    if len(sys.argv) == 3 and sys.argv[1] == "windows-hang":
        return main_windows_hang(ROOT / sys.argv[2], log_dir)
    print("usage: verify-pr6-evidence.py races <linux|macos|windows> <build_dir> | windows-hang <build_dir>", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Temporary Item 1 / Item 4 CI measurement harness (do not merge).

Verifies PR #45 acceptance criteria on the exact head commit:
  - --check-fallback-revert: proves MemoryFit.OverBudgetFallbackReservesActualMemory
    passes with the fix, fails with the reservation reverted, and passes restored.
  - --memcap-cmake-runs N: runs tests/cli/memory_cap.cmake N times and records
    exact exit-code histograms and sample warnings at 80 and 40 MiB.
  - --run-50932190025: repeats the uncapped byte-identity, 50 interleaved memcap 200,
    and 10 deterministic memcap 200 checks against v0.2.5.
  - --docker-container: live 256 MiB container test on the fast corpus (Linux).
  - --docker-corpora-dir DIR: silesia and mixed in 512 MiB and 1 GiB containers (Linux).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time


REVERT_OLD = "    if (!any_admitted && has_fallback)\n        worst = std::max(worst, lightest_fallback);\n"
REVERT_NEW = (
    "    // REVERTED_FOR_PROOF: omit over-budget fallback reservation.\n"
    "    if (false && !any_admitted && has_fallback)\n"
    "        worst = std::max(worst, lightest_fallback);\n"
)


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_exe(build_dir: pathlib.Path, rel_no_ext: str) -> pathlib.Path:
    for suffix in (".exe", ""):
        p = build_dir / (rel_no_ext + suffix)
        if p.is_file():
            return p
    raise FileNotFoundError(f"Executable not found: {build_dir / rel_no_ext}")


def remove_tree(tool: pathlib.Path, path: pathlib.Path) -> None:
    if not path.exists():
        return
    r = subprocess.run([str(tool), "remove", str(path)], capture_output=True, text=True)
    if r.returncode != 0 and path.exists():
        shutil.rmtree(path, ignore_errors=True)


def run_cmd(cmd: list[str], timeout: int = 900, cwd: pathlib.Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def summarize_exit_hist(codes: list[int]) -> dict[str, int]:
    hist = {"0": 0, "1": 0, "5": 0, "other": 0}
    for c in codes:
        if c in (0, 1, 5):
            hist[str(c)] += 1
        else:
            hist["other"] += 1
    return hist


def evaluate_50_runs(
    head_codes: list[int],
    head_sizes: list[int],
    v025_codes: list[int],
    v025_sizes: list[int],
    uncapped_size: int,
    head_tmp_left: int,
    head_arch_on_fail: int,
    head_verify_fail: int,
) -> tuple[bool, list[str], dict[str, object]]:
    hh = summarize_exit_hist(head_codes)
    vh = summarize_exit_hist(v025_codes)
    head_fin = hh["0"] + hh["1"]
    v025_fin = vh["0"] + vh["1"]
    head_med = int(statistics.median(head_sizes)) if head_sizes else 0
    v025_med = int(statistics.median(v025_sizes)) if v025_sizes else 0
    head_ratio = (head_med / uncapped_size) if (head_sizes and uncapped_size > 0) else 0.0
    v025_ratio = (v025_med / uncapped_size) if (v025_sizes and uncapped_size > 0) else 0.0

    fails: list[str] = []
    if hh["other"] != 0:
        fails.append(f"head had {hh['other']} unexpected exit codes")
    if head_tmp_left != 0:
        fails.append(f"head left {head_tmp_left} temporary files")
    if head_arch_on_fail != 0:
        fails.append(f"head left {head_arch_on_fail} archives on exit 5")
    if head_verify_fail != 0:
        fails.append(f"head had {head_verify_fail} verify/extract failures")
    if head_fin <= 0:
        fails.append("head finished 0/50 runs at memcap 200")
    if head_fin < v025_fin:
        fails.append(f"head finished fewer runs ({head_fin}) than v0.2.5 ({v025_fin})")
    if uncapped_size <= 0 or head_med > int(uncapped_size * 1.10):
        fails.append(
            f"head median {head_med} B exceeds 1.10x uncapped ({int(uncapped_size * 1.10)} B)"
        )

    stats = {
        "head_hist": hh,
        "v025_hist": vh,
        "head_finished": head_fin,
        "v025_finished": v025_fin,
        "head_median": head_med,
        "v025_median": v025_med,
        "head_ratio": head_ratio,
        "v025_ratio": v025_ratio,
    }
    return (len(fails) == 0, fails, stats)


def parse_memcap_cmake_output(text: str) -> tuple[dict[str, int], dict[str, list[str]]]:
    """Extracts per-phase/cap exit codes and warning lines from memory_cap.cmake output."""
    exits: dict[str, int] = {}
    warnings: dict[str, list[str]] = {}
    cur_key: str | None = None
    in_exit = False
    for line in text.splitlines():
        m = re.match(r"^\$ memcap (\d+) [^;]+;(create|extract|verify);", line)
        if m:
            cur_key = f"{m.group(2)}_{m.group(1)}"
            in_exit = False
            continue
        if cur_key is not None and not in_exit:
            me = re.match(r"^exit (\d+)$", line.strip())
            if me:
                exits[cur_key] = int(me.group(1))
                in_exit = True
                continue
        if cur_key is not None and in_exit and "warning:" in line:
            warnings.setdefault(cur_key, []).append(line.strip()[:240])
    return exits, warnings


def evaluate_memcap_cmake_50(run_rcs: list[int], expected_runs: int) -> tuple[bool, list[str]]:
    fails: list[str] = []
    if len(run_rcs) != expected_runs:
        fails.append(f"expected {expected_runs} memory_cap.cmake runs, got {len(run_rcs)}")
    passed = sum(1 for r in run_rcs if r == 0)
    if passed != expected_runs:
        fails.append(f"memory_cap.cmake passed {passed}/{expected_runs}")
    return (len(fails) == 0, fails)


def evaluate_container_corpus(
    corpus: str,
    cap_label: str,
    cgroup_val: str,
    expected_cgroup: str,
    rc: int,
    archive_exists: bool,
    archive_size: int,
    uncapped_size: int,
    verify_rc: int,
) -> tuple[bool, list[str]]:
    fails: list[str] = []
    if cgroup_val != expected_cgroup:
        fails.append(f"{corpus} {cap_label}: expected cgroup {expected_cgroup}, got {cgroup_val!r}")
    if rc != 0:
        fails.append(f"{corpus} {cap_label}: create exited {rc}")
    elif not archive_exists:
        fails.append(f"{corpus} {cap_label}: archive missing after exit 0")
    else:
        if uncapped_size <= 0 or archive_size > int(uncapped_size * 1.10):
            fails.append(
                f"{corpus} {cap_label}: size {archive_size} B > 1.10x uncapped ({int(uncapped_size * 1.10)} B)"
            )
        if verify_rc != 0:
            fails.append(f"{corpus} {cap_label}: host verify exited {verify_rc}")
    return (len(fails) == 0, fails)


def self_test() -> int:
    ok, fails, st = evaluate_50_runs(
        head_codes=[0] * 50,
        head_sizes=[12_052_257] * 50,
        v025_codes=[1] * 26 + [5] * 24,
        v025_sizes=[25_870_173] * 26,
        uncapped_size=12_128_236,
        head_tmp_left=0,
        head_arch_on_fail=0,
        head_verify_fail=0,
    )
    assert ok and not fails and st["head_finished"] == 50, (ok, fails, st)

    ok_bad, fails_bad, _ = evaluate_50_runs(
        head_codes=[0] * 20 + [5] * 30,
        head_sizes=[15_000_000] * 20,
        v025_codes=[1] * 26 + [5] * 24,
        v025_sizes=[25_000_000] * 26,
        uncapped_size=12_000_000,
        head_tmp_left=1,
        head_arch_on_fail=0,
        head_verify_fail=0,
    )
    assert not ok_bad and len(fails_bad) >= 3, (ok_bad, fails_bad)

    ok_cm, fails_cm = evaluate_memcap_cmake_50([0] * 50, 50)
    assert ok_cm and not fails_cm, (ok_cm, fails_cm)
    ok_cm_bad, fails_cm_bad = evaluate_memcap_cmake_50([0] * 49 + [1], 50)
    assert not ok_cm_bad and fails_cm_bad, (ok_cm_bad, fails_cm_bad)

    sample_out = (
        "$ memcap 80 /bin/packer;create;/tmp/c80.pkra;/tmp/corpus;--profile;Maximum;--quiet\n"
        "exit 1\n"
        "warning: /tmp/c80.pkra: skipped brotli(quality=9) (out of memory)\n"
        "$ memcap 40 /bin/packer;create;/tmp/c40.pkra;/tmp/corpus;--profile;Maximum;--quiet\n"
        "exit 1\n"
        "warning: x\n"
    )
    ex, ws = parse_memcap_cmake_output(sample_out)
    assert ex == {"create_80": 1, "create_40": 1}, ex
    assert "create_80" in ws and len(ws["create_80"]) == 1, ws

    ok_cc, fails_cc = evaluate_container_corpus(
        "silesia", "512m", "536870912", "536870912", 0, True, 45_000_000, 44_000_000, 0
    )
    assert ok_cc and not fails_cc, (ok_cc, fails_cc)
    for bad_args in (
        ("silesia", "512m", "536870912", "536870912", 0, True, 50_000_000, 44_000_000, 0),
        ("silesia", "512m", "536870912", "536870912", 137, False, 0, 44_000_000, 0),
        ("silesia", "512m", "536870912", "536870912", 0, True, 44_000_000, 44_000_000, 3),
        ("mixed", "1g", "999", "1073741824", 0, True, 10_000_000, 10_000_000, 0),
    ):
        ok_b, f_b = evaluate_container_corpus(*bad_args)
        assert not ok_b and f_b, (bad_args, ok_b, f_b)

    print("measure-item4-memcap self-test PASSED (positive + negative cases for all evaluators).")
    return 0


def parse_args() -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--preset", default="linux-clang")
    ap.add_argument("--v025-packer", type=pathlib.Path)
    ap.add_argument("--out", type=pathlib.Path)
    ap.add_argument("--check-fallback-revert", action="store_true")
    ap.add_argument("--memcap-cmake-runs", type=int, default=0)
    ap.add_argument("--run-50932190025", action="store_true")
    ap.add_argument("--docker-container", action="store_true")
    ap.add_argument("--docker-corpora-dir", type=pathlib.Path)
    return ap.parse_args()


def main() -> int:
    args = parse_args()
    if args.self_test:
        return self_test()
    if not args.out:
        print("--out is required", file=sys.stderr)
        return 2
    if (args.run_50932190025 or args.docker_container) and not args.v025_packer:
        print("--v025-packer is required for --run-50932190025 / --docker-container", file=sys.stderr)
        return 2

    root = pathlib.Path(__file__).resolve().parent.parent
    build_dir = root / "build" / args.preset
    head_packer = find_exe(build_dir, "src/packer")
    tool = find_exe(build_dir, "tests/packer_testtool")
    unit_tests = find_exe(build_dir, "tests/packer_unit_tests")
    v025_packer = args.v025_packer.resolve() if args.v025_packer else None
    if v025_packer and not v025_packer.is_file():
        print(f"v0.2.5 packer not found: {v025_packer}", file=sys.stderr)
        return 2

    lines: list[str] = []
    reasons: list[str] = []

    def log(msg: str) -> None:
        print(msg, flush=True)
        lines.append(msg)

    log(f"=== ITEM 1 / ITEM 4 MEASUREMENT ({args.preset}) ===")
    log(f"head_packer={head_packer}")
    if v025_packer:
        log(f"v025_packer={v025_packer}")
    log(f"testtool={tool}")

    # STEP 0: Surgical revert proof for fallback reservation.
    if args.check_fallback_revert:
        log("\n=== STEP 0: Surgical revert proof (MemoryFit.OverBudgetFallbackReservesActualMemory) ===")
        opt_cpp = root / "src" / "engine" / "optimizer.cpp"
        ut_before = run_cmd([str(unit_tests), "--gtest_filter=MemoryFit.OverBudgetFallbackReservesActualMemory"], timeout=300)
        log(f"with_fix rc={ut_before.returncode}")
        if ut_before.returncode != 0:
            log(ut_before.stdout.strip())
            log(ut_before.stderr.strip())
            reasons.append(f"OverBudgetFallbackReservesActualMemory failed with fix (rc={ut_before.returncode})")
        else:
            orig_txt = opt_cpp.read_text(encoding="utf-8")
            norm_old = REVERT_OLD
            norm_new = REVERT_NEW
            if orig_txt.count(norm_old) != 1:
                reasons.append(f"expected exactly 1 occurrence of fallback snippet in optimizer.cpp, got {orig_txt.count(norm_old)}")
            else:
                try:
                    opt_cpp.write_text(orig_txt.replace(norm_old, norm_new, 1), encoding="utf-8")
                    bld_rev = run_cmd(
                        ["cmake", "--build", "--preset", args.preset, "--target", "packer_unit_tests", "-j", "4"],
                        cwd=root, timeout=900,
                    )
                    if bld_rev.returncode != 0:
                        log(bld_rev.stdout[-1500:] + "\n" + bld_rev.stderr[-1500:])
                        reasons.append(f"reverted build failed (rc={bld_rev.returncode})")
                    else:
                        ut_rev = run_cmd(
                            [str(unit_tests), "--gtest_filter=MemoryFit.OverBudgetFallbackReservesActualMemory"],
                            timeout=300,
                        )
                        log(f"reverted rc={ut_rev.returncode}")
                        for ln in ut_rev.stdout.splitlines():
                            if "FAILED" in ln or "Failure" in ln or "Expected equality" in ln or "Actual:" in ln:
                                log("  " + ln)
                        if ut_rev.returncode == 0:
                            reasons.append("OverBudgetFallbackReservesActualMemory unexpectedly PASSED with fallback reverted")
                finally:
                    run_cmd(["git", "checkout", "--", "src/engine/optimizer.cpp"], cwd=root, timeout=60)
                    bld_rest = run_cmd(
                        ["cmake", "--build", "--preset", args.preset, "--target", "packer_unit_tests", "-j", "4"],
                        cwd=root, timeout=900,
                    )
                    if bld_rest.returncode != 0:
                        reasons.append(f"restored build failed (rc={bld_rest.returncode})")
                ut_rest = run_cmd([str(unit_tests), "--gtest_filter=MemoryFit.*"], timeout=300)
                log(f"restored MemoryFit.* rc={ut_rest.returncode}")
                for ln in ut_rest.stdout.splitlines():
                    if "PASSED" in ln or "tests from" in ln:
                        log("  " + ln)
                if ut_rest.returncode != 0:
                    log(ut_rest.stdout[-1500:] + "\n" + ut_rest.stderr[-1500:])
                    reasons.append(f"restored MemoryFit.* failed (rc={ut_rest.returncode})")
    else:
        log("\n=== STEP 1a: MemoryFit.* unit tests ===")
        ut = run_cmd([str(unit_tests), "--gtest_filter=MemoryFit.*"], timeout=300)
        log(f"MemoryFit.* rc={ut.returncode}")
        for ln in ut.stdout.splitlines():
            if "PASSED" in ln or "FAILED" in ln or "tests from" in ln:
                log("  " + ln)
        if ut.returncode != 0:
            log(ut.stderr.strip()[:1000])
            reasons.append(f"MemoryFit.* failed with rc={ut.returncode}")

    work = pathlib.Path(tempfile.mkdtemp(prefix="item4-memcap-"))
    try:
        # STEP 1: memory_cap.cmake N times.
        if args.memcap_cmake_runs > 0:
            n_runs = args.memcap_cmake_runs
            log(f"\n=== STEP 1: memory_cap.cmake ({n_runs} runs) ===")
            cmake_script = root / "tests" / "cli" / "memory_cap.cmake"
            run_rcs: list[int] = []
            hists: dict[str, dict[str, int]] = {}
            sample_warnings: dict[str, str] = {}
            t0 = time.monotonic()
            for i in range(n_runs):
                wdir = work / f"mc-{i:02d}"
                r = run_cmd(
                    ["cmake", f"-DPACKER={head_packer}", f"-DTOOL={tool}", f"-DWORK={wdir}", "-P", str(cmake_script)],
                    timeout=600,
                )
                run_rcs.append(r.returncode)
                combined = r.stdout + "\n" + r.stderr
                ex, ws = parse_memcap_cmake_output(combined)
                for k, v in ex.items():
                    h = hists.setdefault(k, {"0": 0, "1": 0, "5": 0, "other": 0})
                    h[str(v) if v in (0, 1, 5) else "other"] += 1
                for k, wlist in ws.items():
                    if k not in sample_warnings and wlist:
                        sample_warnings[k] = wlist[0]
                if r.returncode != 0:
                    log(f"  memory_cap.cmake run {i} FAILED rc={r.returncode}:\n{combined[-1500:]}")
                remove_tree(tool, wdir)
                if (i + 1) % 10 == 0:
                    log(f"  progress {i + 1}/{n_runs} ({time.monotonic() - t0:.1f}s)")
            ok_cm, fails_cm = evaluate_memcap_cmake_50(run_rcs, n_runs)
            log(f"memory_cap.cmake passed={sum(1 for x in run_rcs if x == 0)}/{n_runs}")
            for k in sorted(hists):
                log(f"  {k}: {hists[k]}")
            for k in ("create_80", "create_40"):
                if k in sample_warnings:
                    log(f"  sample_warning[{k}]: {sample_warnings[k]}")
            if not ok_cm:
                reasons.extend(fails_cm)

        corpus = work / "corpus"
        uncapped_size = 0
        if args.run_50932190025 or args.docker_container:
            cr = run_cmd([str(tool), "corpus", str(corpus), "--tier", "fast"], timeout=300)
            if cr.returncode != 0:
                log(cr.stdout + cr.stderr)
                reasons.append(f"testtool corpus failed with rc={cr.returncode}")
                raise RuntimeError("corpus generation failed")

            # STEP 2: Uncapped determinism check vs v0.2.5.
            log("\n=== STEP 2: Uncapped Maximum --deterministic --threads 4 vs v0.2.5 ===")
            v_unc = work / "v025-uncapped.pkra"
            h_unc = work / "head-uncapped.pkra"
            rv = run_cmd(
                [str(v025_packer), "create", str(v_unc), str(corpus), "--profile", "Maximum",
                 "--deterministic", "--threads", "4", "--overwrite", "--quiet"],
                timeout=600,
            )
            rh = run_cmd(
                [str(head_packer), "create", str(h_unc), str(corpus), "--profile", "Maximum",
                 "--deterministic", "--threads", "4", "--overwrite", "--quiet"],
                timeout=600,
            )
            if rv.returncode != 0 or rh.returncode != 0:
                log(f"v0.2.5 uncapped rc={rv.returncode}: {rv.stderr.strip()}")
                log(f"head uncapped rc={rh.returncode}: {rh.stderr.strip()}")
                reasons.append("uncapped create failed")
            else:
                vs, hs = v_unc.stat().st_size, h_unc.stat().st_size
                vh, hh = sha256_file(v_unc), sha256_file(h_unc)
                uncapped_size = vs
                log(f"v0.2.5 uncapped: size={vs} sha256={vh}")
                log(f"HEAD   uncapped: size={hs} sha256={hh}")
                identical = (vs == hs and vh == hh)
                log(f"uncapped_byte_identical={identical}")
                if not identical:
                    reasons.append(f"uncapped archive differs from v0.2.5 ({hs} vs {vs})")

        if args.run_50932190025:
            # STEP 3: 50 interleaved runs at memcap 200.
            log("\n=== STEP 3: 50 interleaved memcap 200 runs (v0.2.5 vs HEAD) ===")
            runs_dir = work / "runs50"
            runs_dir.mkdir(parents=True, exist_ok=True)
            head_codes: list[int] = []
            head_sizes: list[int] = []
            v025_codes: list[int] = []
            v025_sizes: list[int] = []
            head_tmp_left = 0
            head_arch_on_fail = 0
            head_verify_fail = 0
            verified_count = 0
            extracted_once = False
            t0 = time.monotonic()

            for i in range(50):
                order = ("v025", "head") if (i % 2 == 0) else ("head", "v025")
                for who in order:
                    bin_path = v025_packer if who == "v025" else head_packer
                    arc = runs_dir / f"{who}-{i:02d}.pkra"
                    if arc.exists():
                        arc.unlink()
                    r = run_cmd(
                        [str(tool), "memcap", "200", str(bin_path), "create", str(arc), str(corpus),
                         "--profile", "Maximum", "--quiet"],
                        timeout=600,
                    )
                    rc = r.returncode
                    if who == "v025":
                        v025_codes.append(rc)
                        if rc in (0, 1) and arc.is_file():
                            v025_sizes.append(arc.stat().st_size)
                    else:
                        head_codes.append(rc)
                        tmps = list(runs_dir.glob("*.packer-tmp*"))
                        if tmps:
                            head_tmp_left += len(tmps)
                        if rc == 5 and arc.exists():
                            head_arch_on_fail += 1
                        if rc in (0, 1) and arc.is_file():
                            head_sizes.append(arc.stat().st_size)
                            if verified_count < 3:
                                vr = run_cmd([str(head_packer), "verify", str(arc), "--quiet"], timeout=300)
                                if vr.returncode != 0:
                                    head_verify_fail += 1
                                    log(f"  HEAD verify FAILED on run {i}: rc={vr.returncode} {vr.stderr.strip()}")
                                verified_count += 1
                            if not extracted_once:
                                ex_dir = work / "ex-sample"
                                remove_tree(tool, ex_dir)
                                xr = run_cmd(
                                    [str(head_packer), "extract", str(arc), "--output", str(ex_dir),
                                     "--links", "restore", "--quiet"],
                                    timeout=300,
                                )
                                if xr.returncode != 0:
                                    head_verify_fail += 1
                                    log(f"  HEAD extract FAILED on run {i}: rc={xr.returncode} {xr.stderr.strip()}")
                                else:
                                    cmpr = run_cmd([str(tool), "compare", str(corpus), str(ex_dir / "corpus")], timeout=300)
                                    if cmpr.returncode != 0:
                                        head_verify_fail += 1
                                        log(f"  HEAD compare FAILED on run {i}: rc={cmpr.returncode}")
                                remove_tree(tool, ex_dir)
                                extracted_once = True
                    if arc.exists():
                        arc.unlink()
                if (i + 1) % 10 == 0:
                    log(f"  progress {i + 1}/50 ({time.monotonic() - t0:.1f}s)")

            ok50, fails50, st50 = evaluate_50_runs(
                head_codes, head_sizes, v025_codes, v025_sizes,
                uncapped_size, head_tmp_left, head_arch_on_fail, head_verify_fail,
            )
            log(f"v0.2.5 hist={st50['v025_hist']} finished={st50['v025_finished']}/50 median={st50['v025_median']} B ratio={st50['v025_ratio']:.3f}x")
            log(f"HEAD   hist={st50['head_hist']} finished={st50['head_finished']}/50 median={st50['head_median']} B ratio={st50['head_ratio']:.3f}x")
            log(f"head_tmp_left={head_tmp_left} head_arch_on_fail={head_arch_on_fail} head_verify_fail={head_verify_fail}")
            log(f"head_min={min(head_sizes) if head_sizes else 0} head_max={max(head_sizes) if head_sizes else 0}")
            if not ok50:
                reasons.extend(fails50)

            # STEP 4: 10 deterministic runs under memcap 200.
            log("\n=== STEP 4: 10 deterministic memcap 200 runs (HEAD) ===")
            det_hashes: list[str] = []
            det_sizes: list[int] = []
            for i in range(10):
                arc = work / f"det-{i:02d}.pkra"
                r = run_cmd(
                    [str(tool), "memcap", "200", str(head_packer), "create", str(arc), str(corpus),
                     "--profile", "Maximum", "--deterministic", "--threads", "4", "--overwrite", "--quiet"],
                    timeout=600,
                )
                if r.returncode != 0 or not arc.is_file():
                    reasons.append(f"det run {i} failed rc={r.returncode}: {r.stderr.strip()}")
                    log(f"  det[{i}] FAIL rc={r.returncode}")
                    break
                det_sizes.append(arc.stat().st_size)
                det_hashes.append(sha256_file(arc))
                arc.unlink()
            if len(det_hashes) == 10:
                uniq = set(det_hashes)
                log(f"det_runs=10/10 unique_hashes={len(uniq)} size={det_sizes[0]} sha256={det_hashes[0]}")
                if len(uniq) != 1:
                    reasons.append(f"deterministic memcap 200 produced {len(uniq)} distinct hashes")

        # STEP 5: Live 256 MiB Docker container check (Linux).
        if args.docker_container:
            log("\n=== STEP 5: Live 256 MiB Docker container test ===")
            dvol = work / "docker-vol"
            dvol.mkdir(parents=True, exist_ok=True)
            dc_head = dvol / "head-packer"
            dc_v025 = dvol / "v025-packer"
            shutil.copy2(head_packer, dc_head)
            shutil.copy2(v025_packer, dc_v025)
            os.chmod(dc_head, 0o755)
            os.chmod(dc_v025, 0o755)
            shutil.copytree(corpus, dvol / "corpus", symlinks=True)

            cg_check = run_cmd(
                ["docker", "run", "--rm", "--memory=256m", "--memory-swap=256m",
                 "ubuntu:24.04", "sh", "-c",
                 "cat /sys/fs/cgroup/memory.max 2>/dev/null || cat /sys/fs/cgroup/memory/memory.limit_in_bytes 2>/dev/null || echo unknown"],
                timeout=300,
            )
            cg_val = cg_check.stdout.strip()
            log(f"container_cgroup_limit={cg_val} (rc={cg_check.returncode})")
            if cg_check.returncode != 0 or cg_val != "268435456":
                reasons.append(f"expected container cgroup limit 268435456, got {cg_val!r} (rc={cg_check.returncode})")

            dh = run_cmd(
                ["docker", "run", "--rm", "--memory=256m", "--memory-swap=256m",
                 "--user", f"{os.getuid()}:{os.getgid()}",
                 "-v", f"{dvol}:/work", "ubuntu:24.04",
                 "/work/head-packer", "create", "/work/head-256m.pkra", "/work/corpus",
                 "--profile", "Maximum", "--threads", "4", "--explain", "--overwrite", "--quiet"],
                timeout=600,
            )
            dh_arc = dvol / "head-256m.pkra"
            fitted_seen = "fitted to" in dh.stdout or "fitted to" in dh.stderr
            log(f"HEAD 256m container rc={dh.returncode} arc_exists={dh_arc.is_file()} fitted_seen={fitted_seen}")
            if dh.stderr.strip():
                log("HEAD container stderr (head 1000): " + dh.stderr.strip()[:1000])
            if dh.returncode != 0:
                reasons.append(f"HEAD failed in 256 MiB container (rc={dh.returncode})")
            elif not dh_arc.is_file():
                reasons.append("HEAD did not write archive in 256 MiB container")
            else:
                dh_sz = dh_arc.stat().st_size
                dh_ratio = (dh_sz / uncapped_size) if uncapped_size else 0.0
                log(f"HEAD 256m archive size={dh_sz} ratio={dh_ratio:.3f}x")
                if uncapped_size and dh_sz > int(uncapped_size * 1.10):
                    reasons.append(f"HEAD 256m archive {dh_sz} > 1.10x uncapped ({int(uncapped_size * 1.10)})")
                if not fitted_seen:
                    reasons.append("HEAD --explain in 256 MiB container did not show 'fitted to' (cgroup cap may not have engaged)")
                dvr = run_cmd([str(head_packer), "verify", str(dh_arc), "--quiet"], timeout=300)
                log(f"HEAD 256m archive verify rc={dvr.returncode}")
                if dvr.returncode != 0:
                    reasons.append(f"HEAD 256m archive verify failed rc={dvr.returncode}")

            dv = run_cmd(
                ["docker", "run", "--rm", "--memory=256m", "--memory-swap=256m",
                 "--user", f"{os.getuid()}:{os.getgid()}",
                 "-v", f"{dvol}:/work", "ubuntu:24.04",
                 "/work/v025-packer", "create", "/work/v025-256m.pkra", "/work/corpus",
                 "--profile", "Maximum", "--threads", "4", "--overwrite", "--quiet"],
                timeout=600,
            )
            dv_arc = dvol / "v025-256m.pkra"
            dv_sz = dv_arc.stat().st_size if dv_arc.is_file() else 0
            log(f"v0.2.5 256m container (info) rc={dv.returncode} arc_exists={dv_arc.is_file()} size={dv_sz}")
            if dv.stderr.strip():
                log("v0.2.5 container stderr (head 500): " + dv.stderr.strip()[:500])

        # STEP 6: silesia and mixed in 512 MiB and 1 GiB Docker containers (Linux).
        if args.docker_corpora_dir:
            log("\n=== STEP 6: silesia & mixed in 512 MiB and 1 GiB Docker containers ===")
            cvol = work / "docker-corpora"
            cvol.mkdir(parents=True, exist_ok=True)
            dc_head = cvol / "head-packer"
            shutil.copy2(head_packer, dc_head)
            os.chmod(dc_head, 0o755)
            corp_root = args.docker_corpora_dir.resolve()
            shutil.copytree(corp_root, cvol / "corpora", symlinks=True)

            caps = [("512m", "536870912"), ("1024m", "1073741824")]
            cg_vals: dict[str, str] = {}
            for cap_lbl, expected_cg in caps:
                cgr = run_cmd(
                    ["docker", "run", "--rm", f"--memory={cap_lbl}", f"--memory-swap={cap_lbl}",
                     "ubuntu:24.04", "sh", "-c",
                     "cat /sys/fs/cgroup/memory.max 2>/dev/null || cat /sys/fs/cgroup/memory/memory.limit_in_bytes 2>/dev/null || echo unknown"],
                    timeout=300,
                )
                cg_vals[cap_lbl] = cgr.stdout.strip()
                log(f"container_cgroup_limit[{cap_lbl}]={cg_vals[cap_lbl]} (rc={cgr.returncode})")

            for corp_name in ("mixed", "silesia"):
                data_dir = cvol / "corpora" / corp_name / "data"
                if not data_dir.is_dir():
                    reasons.append(f"corpus data directory missing: {data_dir}")
                    continue
                unc_arc = cvol / f"{corp_name}-uncapped.pkra"
                t0 = time.monotonic()
                rh = run_cmd(
                    [str(head_packer), "create", str(unc_arc), str(data_dir),
                     "--profile", "Maximum", "--deterministic", "--threads", "4", "--overwrite", "--quiet"],
                    timeout=1800,
                )
                el_unc = time.monotonic() - t0
                if rh.returncode != 0 or not unc_arc.is_file():
                    reasons.append(f"{corp_name} uncapped HEAD create failed rc={rh.returncode}: {rh.stderr.strip()[:500]}")
                    log(f"{corp_name} uncapped HEAD FAIL rc={rh.returncode}")
                    continue
                corp_unc_sz = unc_arc.stat().st_size
                corp_unc_sha = sha256_file(unc_arc)
                log(f"{corp_name} uncapped HEAD: size={corp_unc_sz} sha256={corp_unc_sha} elapsed={el_unc:.1f}s")
                if v025_packer:
                    v_arc = cvol / f"{corp_name}-v025-uncapped.pkra"
                    rv = run_cmd(
                        [str(v025_packer), "create", str(v_arc), str(data_dir),
                         "--profile", "Maximum", "--deterministic", "--threads", "4", "--overwrite", "--quiet"],
                        timeout=1800,
                    )
                    if rv.returncode == 0 and v_arc.is_file():
                        v_sz = v_arc.stat().st_size
                        v_sha = sha256_file(v_arc)
                        log(f"{corp_name} uncapped v0.2.5: size={v_sz} sha256={v_sha} identical={v_sz == corp_unc_sz and v_sha == corp_unc_sha}")
                        v_arc.unlink()
                    else:
                        log(f"{corp_name} uncapped v0.2.5 (info) rc={rv.returncode}")
                unc_arc.unlink()

                for cap_lbl, expected_cg in caps:
                    out_name = f"{corp_name}-{cap_lbl}.pkra"
                    t0 = time.monotonic()
                    dc = run_cmd(
                        ["docker", "run", "--rm", f"--memory={cap_lbl}", f"--memory-swap={cap_lbl}",
                         "--user", f"{os.getuid()}:{os.getgid()}",
                         "-v", f"{cvol}:/work", "ubuntu:24.04",
                         "/work/head-packer", "create", f"/work/{out_name}",
                         f"/work/corpora/{corp_name}/data",
                         "--profile", "Maximum", "--threads", "4", "--explain", "--overwrite", "--quiet"],
                        timeout=2400,
                    )
                    el_c = time.monotonic() - t0
                    arc_p = cvol / out_name
                    arc_ex = arc_p.is_file()
                    arc_sz = arc_p.stat().st_size if arc_ex else 0
                    fitted = ("fitted to" in dc.stdout) or ("fitted to" in dc.stderr)
                    v_rc = -1
                    if dc.returncode == 0 and arc_ex:
                        vr = run_cmd([str(head_packer), "verify", str(arc_p), "--quiet"], timeout=900)
                        v_rc = vr.returncode
                    ratio = (arc_sz / corp_unc_sz) if (arc_ex and corp_unc_sz) else 0.0
                    log(
                        f"{corp_name} {cap_lbl}: rc={dc.returncode} size={arc_sz} ratio={ratio:.3f}x "
                        f"fitted_seen={fitted} verify_rc={v_rc} elapsed={el_c:.1f}s"
                    )
                    if dc.stderr.strip():
                        log(f"  {corp_name} {cap_lbl} stderr (head 800): " + dc.stderr.strip()[:800])
                    ok_cc, fails_cc = evaluate_container_corpus(
                        corp_name, cap_lbl, cg_vals[cap_lbl], expected_cg,
                        dc.returncode, arc_ex, arc_sz, corp_unc_sz, v_rc,
                    )
                    if not ok_cc:
                        reasons.extend(fails_cc)
                    if arc_ex:
                        arc_p.unlink()
    finally:
        remove_tree(tool, work)

    if reasons:
        log("\nFAIL REASONS:")
        for r in reasons:
            log(f"  - {r}")
        log("OVERALL=FAIL")
        args.out.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return 1

    log("\nOVERALL=PASS")
    args.out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())

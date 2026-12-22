#!/usr/bin/env python3
"""Temporary Item 4 CI measurement harness (do not merge).

Compares HEAD (`build/<preset>`) against the published v0.2.5 binary:
  1. `MemoryFit.*` unit tests (includes cgroup default cap and 100+ skip dedup).
  2. Uncapped `Maximum --deterministic --threads 4` byte-identity check vs v0.2.5.
  3. 50 interleaved `memcap 200` `create --profile Maximum --quiet` runs.
  4. 10 deterministic `memcap 200` runs verifying byte-identity.
  5. Optional live 256 MiB Docker container test (`--docker-container`, Linux).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import tempfile
import time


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


def run_cmd(cmd: list[str], timeout: int = 600) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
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
    print("measure-item4-memcap self-test PASSED (1 positive + 1 negative case).")
    return 0


def parse_args() -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--preset", default="linux-clang")
    ap.add_argument("--v025-packer", type=pathlib.Path)
    ap.add_argument("--out", type=pathlib.Path)
    ap.add_argument("--docker-container", action="store_true")
    return ap.parse_args()


def main() -> int:
    args = parse_args()
    if args.self_test:
        return self_test()
    if not args.v025_packer or not args.out:
        print("--v025-packer and --out are required", file=sys.stderr)
        return 2

    root = pathlib.Path(__file__).resolve().parent.parent
    build_dir = root / "build" / args.preset
    head_packer = find_exe(build_dir, "src/packer")
    tool = find_exe(build_dir, "tests/packer_testtool")
    unit_tests = find_exe(build_dir, "tests/packer_unit_tests")
    v025_packer = args.v025_packer.resolve()
    if not v025_packer.is_file():
        print(f"v0.2.5 packer not found: {v025_packer}", file=sys.stderr)
        return 2

    lines: list[str] = []
    reasons: list[str] = []

    def log(msg: str) -> None:
        print(msg, flush=True)
        lines.append(msg)

    log(f"=== ITEM 4 MEASUREMENT ({args.preset}) ===")
    log(f"head_packer={head_packer}")
    log(f"v025_packer={v025_packer}")
    log(f"testtool={tool}")

    # 1. MemoryFit.* unit tests.
    log("\n=== STEP 1: MemoryFit.* unit tests ===")
    ut = run_cmd([str(unit_tests), "--gtest_filter=MemoryFit.*"], timeout=300)
    log(ut.stdout.strip())
    if ut.stderr.strip():
        log("stderr:\n" + ut.stderr.strip())
    if ut.returncode != 0:
        reasons.append(f"MemoryFit.* failed with rc={ut.returncode}")

    work = pathlib.Path(tempfile.mkdtemp(prefix="item4-memcap-"))
    try:
        corpus = work / "corpus"
        cr = run_cmd([str(tool), "corpus", str(corpus), "--tier", "fast"], timeout=300)
        if cr.returncode != 0:
            log(cr.stdout + cr.stderr)
            reasons.append(f"testtool corpus failed with rc={cr.returncode}")
            raise RuntimeError("corpus generation failed")

        # 2. Uncapped determinism check vs v0.2.5.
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
            uncapped_size = 0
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

        # 3. 50 interleaved runs at memcap 200.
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
                        sz = arc.stat().st_size
                        head_sizes.append(sz)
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

        # 4. 10 deterministic runs under memcap 200.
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

        # 5. Live 256 MiB Docker container check (Linux).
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
            if cg_check.returncode != 0 or cg_val not in ("268435456",):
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

            # Informational v0.2.5 comparison in same 256 MiB container.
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

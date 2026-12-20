#!/usr/bin/env python3
"""Temporary CI measurement script for Work Item 2 (OOM policy: v0.2.4 vs main).

Compares exit-code distributions under identical OS memory caps (Job Object on
Windows, RLIMIT_AS on Linux) across interleaved iterations, counting strictly
from subprocess return codes. Verifies extract+compare on every exit-0 archive
and verifies no archive or *.packer-tmp* file is left behind on non-0 exits.
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import time
from typing import Any


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_temp_files(directory: pathlib.Path) -> list[str]:
    if not directory.exists():
        return []
    return [str(p) for p in directory.rglob("*.packer-tmp*") if p.is_file()]


def extract_diagnostic(stdout: str, stderr: str) -> str:
    combined = f"{stdout}\n{stderr}"
    for line in combined.splitlines():
        s = line.strip()
        low = s.lower()
        if any(k in low for k in ("error:", "error ", "warning:", "warning ", "out_of_memory", "did not end", "skip:")):
            return s[:200]
    for line in combined.splitlines():
        s = line.strip()
        if s:
            return s[:200]
    return ""


def run_cmd(cmd: list[str], timeout_s: int = 300) -> tuple[int, str, str, float]:
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
            check=False,
        )
        return proc.returncode, proc.stdout, proc.stderr, time.monotonic() - t0
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return -999, out, err + "\n[python timeout expired]", time.monotonic() - t0


def remove_tree(path: pathlib.Path, tool_bin: str | None = None) -> None:
    if not path.exists():
        return
    if tool_bin is not None:
        rc, _, _, _ = run_cmd([tool_bin, "remove", str(path)], timeout_s=60)
        if rc == 0 and not path.exists():
            return
    shutil.rmtree(path, ignore_errors=False)


def make_stats() -> dict[str, Any]:
    return {
        "counts": collections.Counter(),
        "diagnostics": collections.Counter(),
        "sizes": collections.Counter(),
        "sha256s": collections.Counter(),
        "leftover_archive": 0,
        "leftover_tmp": 0,
        "verify_failures": 0,
        "elapsed_s": 0.0,
    }


def serialize_stats(st: dict[str, Any]) -> dict[str, Any]:
    return {
        "counts": dict(sorted(st["counts"].items(), key=lambda kv: str(kv[0]))),
        "total": sum(st["counts"].values()),
        "leftover_archive": st["leftover_archive"],
        "leftover_tmp": st["leftover_tmp"],
        "verify_failures": st["verify_failures"],
        "elapsed_s": round(st["elapsed_s"], 3),
        "sizes": dict(sorted(st["sizes"].items(), key=lambda kv: kv[0])),
        "sha256s_unique": len(st["sha256s"]),
        "top_diagnostics": st["diagnostics"].most_common(5),
    }


def run_create_suite(
    name: str,
    caps: list[int],
    iters: int,
    arms: list[tuple[str, str, str]],
    input_dir: pathlib.Path,
    input_name: str,
    work_root: pathlib.Path,
    main_tool: str,
    extra_args: list[str],
    memcap_timeout_s: int | None,
) -> tuple[dict[str, Any], int]:
    suite_results: dict[str, dict[str, Any]] = {}
    hard_violations = 0
    for cap in caps:
        cap_key = str(cap)
        suite_results[cap_key] = {}
        arm_stats = {arm_name: make_stats() for arm_name, _, _ in arms}
        for i in range(iters):
            for arm_name, tool_bin, packer_bin in arms:
                st = arm_stats[arm_name]
                iter_dir = work_root / f"{name}_{cap}_{i}_{arm_name}"
                remove_tree(iter_dir, main_tool)
                iter_dir.mkdir(parents=True, exist_ok=True)
                pkra = iter_dir / "out.pkra"
                cmd = [tool_bin, "memcap"]
                if memcap_timeout_s is not None:
                    cmd += ["--timeout", str(memcap_timeout_s)]
                cmd += [str(cap), packer_bin, "create", str(pkra), str(input_dir)] + extra_args
                rc, out, err, dt = run_cmd(cmd, timeout_s=300)
                st["elapsed_s"] += dt
                st["counts"][str(rc)] += 1
                diag = extract_diagnostic(out, err)
                if rc != 0:
                    st["diagnostics"][f"rc={rc}: {diag}"] += 1
                if rc in (0, 1):
                    if not pkra.exists():
                        st["verify_failures"] += 1
                        hard_violations += 1
                    else:
                        st["sizes"][pkra.stat().st_size] += 1
                        st["sha256s"][sha256_file(pkra)] += 1
                        xdir = iter_dir / "x"
                        xrc, xout, xerr, _ = run_cmd(
                            [packer_bin, "extract", str(pkra), "--output", str(xdir), "--links", "restore", "--quiet"],
                            timeout_s=180,
                        )
                        if xrc != 0:
                            st["verify_failures"] += 1
                            st["diagnostics"][f"extract_fail={xrc}: {extract_diagnostic(xout, xerr)}"] += 1
                            hard_violations += 1
                        else:
                            crc, cout, cerr, _ = run_cmd(
                                [main_tool, "compare", str(input_dir), str(xdir / input_name)],
                                timeout_s=180,
                            )
                            if crc != 0:
                                st["verify_failures"] += 1
                                st["diagnostics"][f"compare_fail={crc}: {extract_diagnostic(cout, cerr)}"] += 1
                                hard_violations += 1
                else:
                    if pkra.exists():
                        st["leftover_archive"] += 1
                        hard_violations += 1
                tmps = find_temp_files(iter_dir)
                if tmps:
                    st["leftover_tmp"] += len(tmps)
                    hard_violations += 1
                remove_tree(iter_dir, main_tool)
        for arm_name, _, _ in arms:
            suite_results[cap_key][arm_name] = serialize_stats(arm_stats[arm_name])
        print(f"[{name}] cap={cap} MiB done ({iters} iters x {len(arms)} arms)", flush=True)
    return suite_results, hard_violations


def run_extract_verify_suite(
    caps: list[int],
    iters: int,
    arms: list[tuple[str, str, str]],
    m_pkra: pathlib.Path,
    corpus_dir: pathlib.Path,
    work_root: pathlib.Path,
    main_tool: str,
) -> tuple[dict[str, Any], dict[str, Any], int]:
    extract_res: dict[str, dict[str, Any]] = {}
    verify_res: dict[str, dict[str, Any]] = {}
    hard_violations = 0
    for cap in caps:
        cap_key = str(cap)
        ex_stats = {arm_name: make_stats() for arm_name, _, _ in arms}
        vf_stats = {arm_name: make_stats() for arm_name, _, _ in arms}
        for i in range(iters):
            for arm_name, tool_bin, packer_bin in arms:
                # extract
                st = ex_stats[arm_name]
                iter_dir = work_root / f"extract_{cap}_{i}_{arm_name}"
                remove_tree(iter_dir, main_tool)
                iter_dir.mkdir(parents=True, exist_ok=True)
                xdir = iter_dir / "x"
                rc, out, err, dt = run_cmd(
                    [tool_bin, "memcap", str(cap), packer_bin, "extract", str(m_pkra),
                     "--output", str(xdir), "--links", "restore", "--quiet"],
                    timeout_s=180,
                )
                st["elapsed_s"] += dt
                st["counts"][str(rc)] += 1
                if rc != 0:
                    st["diagnostics"][f"rc={rc}: {extract_diagnostic(out, err)}"] += 1
                else:
                    crc, cout, cerr, _ = run_cmd(
                        [main_tool, "compare", str(corpus_dir), str(xdir / corpus_dir.name)],
                        timeout_s=180,
                    )
                    if crc != 0:
                        st["verify_failures"] += 1
                        st["diagnostics"][f"compare_fail={crc}: {extract_diagnostic(cout, cerr)}"] += 1
                        hard_violations += 1
                tmps = find_temp_files(xdir)
                if tmps:
                    st["leftover_tmp"] += len(tmps)
                    hard_violations += 1
                remove_tree(iter_dir, main_tool)

                # verify
                vst = vf_stats[arm_name]
                rc, out, err, dt = run_cmd(
                    [tool_bin, "memcap", str(cap), packer_bin, "verify", str(m_pkra), "--quiet"],
                    timeout_s=180,
                )
                vst["elapsed_s"] += dt
                vst["counts"][str(rc)] += 1
                if rc != 0:
                    vst["diagnostics"][f"rc={rc}: {extract_diagnostic(out, err)}"] += 1
        extract_res[cap_key] = {a: serialize_stats(ex_stats[a]) for a, _, _ in arms}
        verify_res[cap_key] = {a: serialize_stats(vf_stats[a]) for a, _, _ in arms}
        print(f"[extract/verify] cap={cap} MiB done ({iters} iters x {len(arms)} arms)", flush=True)
    return extract_res, verify_res, hard_violations


def fmt_counts(counts: dict[str, int]) -> str:
    return " ".join(f"exit{k}={v}" for k, v in sorted(counts.items(), key=lambda kv: int(kv[0]) if kv[0].lstrip("-").isdigit() else 9999))


def format_report(data: dict[str, Any]) -> str:
    lines: list[str] = []
    lines.append(f"Item 2 OOM Measurement Report ({data['platform']})")
    lines.append(f"commit_main={data['main_sha']}  iters={data['iters']}  aux_iters={data['aux_iters']}")
    det = data["deterministic_check"]
    lines.append(
        f"m_pkra_bytes={data['m_pkra_bytes']}  hard_violations={data['hard_violations']}  "
        f"det_identical={det['identical']}  v024_det_bytes={det['v024_bytes']}  main_det_bytes={det['main_bytes']}"
    )
    lines.append(f"det_v024_sha256={det['v024_sha256']}")
    lines.append(f"det_main_sha256={det['main_sha256']}")
    lines.append("")

    for section_title, section_key in [
        ("PRIMARY: memory_cap.cmake create --profile Maximum (200 & 80 MiB)", "primary_create_max"),
        ("SECONDARY: memory_cap.cmake create --profile Maximum (40 MiB)", "aux_create_max_40"),
        ("SECONDARY: memory_cap.cmake extract (60, 25, 12 MiB)", "aux_extract"),
        ("SECONDARY: memory_cap.cmake verify (60, 25, 12 MiB)", "aux_verify"),
        ("SECONDARY: memory_cap_nested.cmake create --profile Balanced --threads 16", "aux_nested_create"),
    ]:
        lines.append(f"=== {section_title} ===")
        lines.append(f"{'Cap MiB':>7}  {'Arm':<22}  {'Counts':<28}  {'ArchV':>5}  {'TmpV':>4}  {'VerF':>4}  {'Sizes':<20}  {'Top diag'}")
        sec = data[section_key]
        for cap_key, arm_map in sec.items():
            for arm_name, st in arm_map.items():
                sizes_str = ",".join(f"{sz}({cnt})" for sz, cnt in st["sizes"].items()) if st["sizes"] else "-"
                top_diag = f"{st['top_diagnostics'][0][0]} (x{st['top_diagnostics'][0][1]})" if st["top_diagnostics"] else "-"
                lines.append(
                    f"{cap_key:>7}  {arm_name:<22}  {fmt_counts(st['counts']):<28}  "
                    f"{st['leftover_archive']:>5}  {st['leftover_tmp']:>4}  {st['verify_failures']:>4}  "
                    f"{sizes_str:<20}  {top_diag}"
                )
        lines.append("")
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--main-packer", required=True)
    ap.add_argument("--main-tool", required=True)
    ap.add_argument("--v024-packer", required=True)
    ap.add_argument("--v024-tool", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--out-txt", required=True)
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--include-v024-own-tool", action="store_true")
    ap.add_argument("--iters", type=int, default=50)
    ap.add_argument("--aux-iters", type=int, default=10)
    args = ap.parse_args()

    work = pathlib.Path(args.work)
    remove_tree(work, args.main_tool)
    work.mkdir(parents=True, exist_ok=True)

    corpus_dir = work / "corpus"
    rc, out, err, _ = run_cmd([args.main_tool, "corpus", str(corpus_dir), "--tier", "fast"], timeout_s=180)
    if rc != 0:
        print(f"FATAL: corpus generation failed (rc={rc}):\n{out}\n{err}", file=sys.stderr)
        return 1

    # Uncapped reference archive for extract/verify measurements.
    m_pkra = work / "m.pkra"
    rc, out, err, _ = run_cmd(
        [args.main_packer, "create", str(m_pkra), str(corpus_dir), "--profile", "Maximum", "--quiet"],
        timeout_s=180,
    )
    if rc != 0:
        print(f"FATAL: reference m.pkra creation failed (rc={rc}):\n{out}\n{err}", file=sys.stderr)
        return 1

    # Generate exact nested workload (12 x 1 MiB files).
    nested_in = work / "nested" / "in"
    nested_in.mkdir(parents=True, exist_ok=True)
    for idx in range(12):
        line = f"file_{idx}_0123456789abcdef_packer_nested_task_memory_cap_guard_block_line\n"
        body = (line * 1024) * 14
        (nested_in / f"part_{idx}.txt").write_text(body, encoding="utf-8", newline="")

    primary_arms: list[tuple[str, str, str]] = [
        ("v024_with_main_tool", args.main_tool, args.v024_packer),
        ("main_with_main_tool", args.main_tool, args.main_packer),
    ]
    if args.include_v024_own_tool:
        primary_arms.append(("v024_with_own_tool", args.v024_tool, args.v024_packer))

    aux_arms: list[tuple[str, str, str]] = [
        ("v024_with_main_tool", args.main_tool, args.v024_packer),
        ("main_with_main_tool", args.main_tool, args.main_packer),
    ]

    total_violations = 0

    # Uncapped deterministic archive byte-identity check: v0.2.4 vs main.
    det_v024 = work / "det_v024.pkra"
    det_main = work / "det_main.pkra"
    rc_v, out_v, err_v, _ = run_cmd(
        [args.v024_packer, "create", str(det_v024), str(corpus_dir), "--profile", "Maximum", "--deterministic", "--quiet"],
        timeout_s=180,
    )
    rc_m, out_m, err_m, _ = run_cmd(
        [args.main_packer, "create", str(det_main), str(corpus_dir), "--profile", "Maximum", "--deterministic", "--quiet"],
        timeout_s=180,
    )
    if rc_v != 0 or rc_m != 0:
        print(f"FATAL: deterministic Maximum archive creation failed (v024={rc_v}, main={rc_m}):\n{out_v}{err_v}\n{out_m}{err_m}", file=sys.stderr)
        return 1
    det_v024_bytes = det_v024.stat().st_size
    det_main_bytes = det_main.stat().st_size
    det_v024_sha = sha256_file(det_v024)
    det_main_sha = sha256_file(det_main)
    det_identical = (det_v024_bytes == det_main_bytes) and (det_v024_sha == det_main_sha)
    if not det_identical:
        total_violations += 1
    print(f"[det] v024={det_v024_bytes} ({det_v024_sha[:12]}) main={det_main_bytes} ({det_main_sha[:12]}) identical={det_identical}", flush=True)
    det_check = {
        "v024_bytes": det_v024_bytes,
        "main_bytes": det_main_bytes,
        "v024_sha256": det_v024_sha,
        "main_sha256": det_main_sha,
        "identical": det_identical,
    }
    primary_create, v = run_create_suite(
        name="prim_create",
        caps=[200, 80],
        iters=args.iters,
        arms=primary_arms,
        input_dir=corpus_dir,
        input_name="corpus",
        work_root=work / "runs",
        main_tool=args.main_tool,
        extra_args=["--profile", "Maximum", "--quiet"],
        memcap_timeout_s=None,
    )
    total_violations += v

    aux_create_40, v = run_create_suite(
        name="aux_create40",
        caps=[40],
        iters=args.aux_iters,
        arms=aux_arms,
        input_dir=corpus_dir,
        input_name="corpus",
        work_root=work / "runs",
        main_tool=args.main_tool,
        extra_args=["--profile", "Maximum", "--quiet"],
        memcap_timeout_s=None,
    )
    total_violations += v

    aux_extract, aux_verify, v = run_extract_verify_suite(
        caps=[60, 25, 12],
        iters=args.aux_iters,
        arms=aux_arms,
        m_pkra=m_pkra,
        corpus_dir=corpus_dir,
        work_root=work / "runs",
        main_tool=args.main_tool,
    )
    total_violations += v

    aux_nested, v = run_create_suite(
        name="aux_nested",
        caps=[160, 128, 96, 64, 48, 40, 36, 24],
        iters=args.aux_iters,
        arms=aux_arms,
        input_dir=nested_in,
        input_name="in",
        work_root=work / "runs",
        main_tool=args.main_tool,
        extra_args=[
            "--profile", "Balanced", "--threads", "16",
            "--set", "solid.block_mib=1",
            "--set", "deduplication.enabled=false",
            "--set", "optimization.max_concurrent_candidates=4",
            "--set", "resources.max_memory_mib=2048",
            "--quiet",
        ],
        memcap_timeout_s=60,
    )
    total_violations += v

    data: dict[str, Any] = {
        "platform": f"{platform.system()}-{platform.machine()}",
        "main_sha": os.environ.get("GITHUB_SHA", "unknown"),
        "iters": args.iters,
        "aux_iters": args.aux_iters,
        "m_pkra_bytes": m_pkra.stat().st_size,
        "deterministic_check": det_check,
        "hard_violations": total_violations,
        "primary_create_max": primary_create,
        "aux_create_max_40": aux_create_40,
        "aux_extract": aux_extract,
        "aux_verify": aux_verify,
        "aux_nested_create": aux_nested,
    }

    report = format_report(data)
    out_txt = pathlib.Path(args.out_txt)
    out_json = pathlib.Path(args.out_json)
    out_txt.parent.mkdir(parents=True, exist_ok=True)
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_txt.write_text(report, encoding="utf-8", newline="\n")
    out_json.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(report, end="", flush=True)

    remove_tree(work, args.main_tool)
    if total_violations > 0:
        print(f"FAIL: {total_violations} hard violation(s) detected", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

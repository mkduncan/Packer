#!/usr/bin/env python3
"""Temporary 2-OS proof script for Work Item 1 (never-merged PR).

Runs each of the 5 OomPolicy.* unit tests in separate subprocesses
(`packer_unit_tests --gtest_filter=OomPolicy.<Test>`), counting strictly from
subprocess.run().returncode:
  - FIXED_200: 200/200 PASS on all 5 tests (unmodified HEAD)
  - REVERT_PATH1_20: 0/20 PASS on OptionalCandidateStage7, OptionalCandidateStage4,
                     and OptionalEstimateAndTransform (main silent-skip exit-0)
  - REVERT_PATH2_20: 0/20 PASS on UserChosenCodec (main required_single_codec exit-5)
  - REVERT_PATH2_FAULT1_20: 0/20 PASS on OptionalCandidateStage4 and UserChosenCodec
                            (0.2.4 silent failed-sample fallback)
  - REVERT_PATH3_20: 0/20 PASS on RequiredAllocationsExit5WithNoArchive
                     (required allocations no longer exit 5)
  - RESTORED_10: 10/10 PASS on all 5 tests after restoring HEAD
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys
import time
from typing import TextIO

ALL_TESTS = [
    "OomPolicy.OptionalCandidateStage7SkipsWarnsAndExits1",
    "OomPolicy.OptionalCandidateStage4SampleSkipsWarnsAndExits1",
    "OomPolicy.OptionalEstimateAndTransformOomSkipWarnAndExit1",
    "OomPolicy.UserChosenCodecOomStoresUncompressedWarnsAndExits1",
    "OomPolicy.RequiredAllocationsExit5WithNoArchive",
]

PRESET_CFG: dict[str, tuple[list[str], list[str], bool]] = {
    "linux-clang": (
        [
            "cmake",
            "--preset",
            "linux-clang",
            "-DCMAKE_C_COMPILER=clang-19",
            "-DCMAKE_CXX_COMPILER=clang++-19",
            "-DPACKER_BUILD_GUI=OFF",
        ],
        ["cmake", "--build", "--preset", "linux-clang", "--target", "packer_unit_tests"],
        False,
    ),
    "win-release": (
        ["cmd", "/c", r"scripts\msvc-env.cmd cmake --preset win-release -DPACKER_LTO=OFF -DPACKER_BUILD_GUI=OFF"],
        ["cmd", "/c", r"scripts\msvc-env.cmd cmake --build --preset win-release --target packer_unit_tests"],
        True,
    ),
}

REVERT_PATCHES: dict[str, list[tuple[str, str, str]]] = {
    "path1": [
        (
            "src/engine/optimizer.cpp",
            (
                "                } else {\n"
                "                    out.skipped_candidates.push_back(\n"
                '                        {"candidate",\n'
                "                         t.r.method,\n"
                "                         cap,\n"
                '                         std::format("skipped {} (out of memory, memory cap {}): {}", t.r.method, cap,\n'
                "                                     t.oom_message),\n"
                "                         std::nullopt,\n"
                "                         {}});\n"
                "                }"
            ),
            "                }",
        ),
        (
            "src/engine/dictionary.cpp",
            (
                "void record_estimate_skip(std::vector<SkippedCandidate>* skipped, const OptimizerConfig& cfg,\n"
                "                          std::string_view kind, std::string_view key, const std::string& msg) {\n"
                "    if (!skipped)\n"
                "        return;"
            ),
            (
                "void record_estimate_skip(std::vector<SkippedCandidate>* skipped, const OptimizerConfig& cfg,\n"
                "                          std::string_view kind, std::string_view key, const std::string& msg) {\n"
                "    (void)skipped;\n"
                "    (void)cfg;\n"
                "    (void)kind;\n"
                "    (void)key;\n"
                "    (void)msg;\n"
                "    return;"
            ),
        ),
        (
            "src/engine/decompose.cpp",
            (
                "        if (skipped_)\n"
                '            skipped_->push_back({"transform", std::string(tf.info().key), cap,\n'
                '                                 std::format("skipped transform {} (out of memory, memory cap {}): {}",\n'
                "                                             tf.info().key, cap, r.error().message),\n"
                "                                 std::nullopt, std::string(name_)});"
            ),
            "        (void)skipped_;",
        ),
    ],
    "path2": [
        (
            "src/engine/optimizer.cpp",
            (
                "        out.stored_raw = true;\n"
                "        record();\n"
                "        d.chosen = describe_stages(eb.stages);"
            ),
            (
                "        out.stored_raw = true;\n"
                "        if (user_chosen_codec) {\n"
                "            for (const auto& t : trials) {\n"
                "                if (t.oom_failed)\n"
                "                    return make_error(ErrorCode::out_of_memory, t.oom_message);\n"
                "            }\n"
                "        }\n"
                "        record();\n"
                "        d.chosen = describe_stages(eb.stages);"
            ),
        ),
    ],
    "path2_fault1": [
        (
            "src/engine/optimizer.cpp",
            (
                "        for (auto& t : trials) {\n"
                "            if (t.oom_failed) {"
            ),
            (
                "        for (auto& t : trials) {\n"
                "            if (t.oom_failed && t.r.sample_in != 0) {"
            ),
        ),
    ],
    "path3": [
        (
            "src/engine/create.cpp",
            (
                "                if (!r && r.error().code == ErrorCode::out_of_memory)\n"
                "                    return std::unexpected(r.error());\n"
            ),
            "",
        ),
        (
            "src/engine/create.cpp",
            (
                "            if (!r && r.error().code == ErrorCode::out_of_memory)\n"
                "                return std::unexpected(r.error());\n"
            ),
            "",
        ),
        (
            "src/engine/extract.cpp",
            "                    s.error().code == ErrorCode::out_of_memory);",
            "                    false);",
        ),
        (
            "src/engine/verify.cpp",
            "            if (s.error().code == ErrorCode::cancelled || s.error().code == ErrorCode::out_of_memory)",
            "            if (s.error().code == ErrorCode::cancelled)",
        ),
        (
            "src/cli/cli.cpp",
            (
                "    } catch (const std::bad_alloc&) {\n"
                '        err("error: out of memory\\n");\n'
                "        return exit_resource;\n"
            ),
            (
                "    } catch (const std::bad_alloc&) {\n"
                '        err("error: out of memory\\n");\n'
                "        return exit_internal;\n"
            ),
        ),
    ],
}

ALL_TOUCHED = sorted({rel for items in REVERT_PATCHES.values() for rel, _, _ in items})


def log(fp: TextIO, msg: str) -> None:
    print(msg, flush=True)
    fp.write(msg + "\n")
    fp.flush()


def check_patches() -> int:
    ok = True
    for group, items in REVERT_PATCHES.items():
        for rel, old, _ in items:
            txt = pathlib.Path(rel).read_text(encoding="utf-8")
            cnt = txt.count(old)
            status = "OK" if cnt == 1 else "FAIL"
            print(f"[check-patches] {group}: {rel} match_count={cnt} -> {status}")
            if cnt != 1:
                ok = False
    if not ok:
        print("check-patches FAILED", file=sys.stderr)
        return 1
    print("check-patches PASSED (all revert targets match exactly once).")
    return 0


def apply_group(group: str) -> None:
    for rel, old, new in REVERT_PATCHES[group]:
        p = pathlib.Path(rel)
        txt = p.read_text(encoding="utf-8")
        cnt = txt.count(old)
        if cnt != 1:
            raise RuntimeError(f"patch {group} in {rel} matched {cnt} times (expected 1)")
        p.write_text(txt.replace(old, new, 1), encoding="utf-8", newline="\n")


def git_restore(paths: list[str]) -> None:
    r = subprocess.run(["git", "checkout", "HEAD", "--"] + paths, capture_output=True, text=True, check=False)
    if r.returncode != 0:
        raise RuntimeError(f"git checkout HEAD -- {paths} failed:\n{r.stdout}\n{r.stderr}")


def run_cmd(fp: TextIO, cmd: list[str], timeout_s: int = 900) -> None:
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout_s, check=False)
    if r.returncode != 0:
        log(fp, f"CMD FAILED ({r.returncode}): {cmd}\nSTDOUT:\n{r.stdout[-2000:]}\nSTDERR:\n{r.stderr[-2000:]}")
        raise SystemExit(1)


def run_loop(fp: TextIO, label: str, exe: pathlib.Path, test_name: str, n: int, expect_pass: bool) -> None:
    cmd = [str(exe), f"--gtest_filter={test_name}"]
    passed = 0
    failed = 0
    first_fail = ""
    t0 = time.monotonic()
    for _ in range(n):
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120, check=False)
        if r.returncode == 0:
            passed += 1
        else:
            failed += 1
            if not first_fail:
                first_fail = (r.stdout + "\n" + r.stderr).strip()[-1200:]
    dt = time.monotonic() - t0
    log(fp, f"{label} [{test_name}]: passed={passed}/{n} failed={failed}/{n} elapsed={dt:.1f}s")
    if first_fail:
        log(fp, f"{label}_FIRST_FAIL [{test_name}]:\n{first_fail}")
    if expect_pass and failed != 0:
        log(fp, f"ERROR: {label} expected {n}/{n} pass for {test_name}, got {passed}/{n}")
        raise SystemExit(1)
    if not expect_pass and passed != 0:
        log(fp, f"ERROR: {label} expected 0/{n} pass for {test_name}, got {passed}/{n}")
        raise SystemExit(1)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--preset", choices=sorted(PRESET_CFG))
    ap.add_argument("--out")
    ap.add_argument("--check-patches", action="store_true")
    args = ap.parse_args()

    if args.check_patches:
        return check_patches()
    if not args.preset or not args.out:
        ap.error("--preset and --out are required unless --check-patches is given")

    cfg_cmd, bld_cmd, is_win = PRESET_CFG[args.preset]
    exe = (pathlib.Path("build") / args.preset / "tests" / f"packer_unit_tests{'.exe' if is_win else ''}").resolve()
    out_path = pathlib.Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)

    with out_path.open("w", encoding="utf-8", newline="\n") as fp:
        sha = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
        log(fp, f"ITEM1_OOM_PROOF preset={args.preset} sha={sha}")

        run_cmd(fp, cfg_cmd)
        run_cmd(fp, bld_cmd)

        for t in ALL_TESTS:
            run_loop(fp, f"{args.preset}:FIXED_200", exe, t, 200, True)

        apply_group("path1")
        run_cmd(fp, bld_cmd)
        for t in ALL_TESTS[:3]:
            run_loop(fp, f"{args.preset}:REVERT_PATH1_20", exe, t, 20, False)

        git_restore(ALL_TOUCHED)
        apply_group("path2")
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_PATH2_20", exe, ALL_TESTS[3], 20, False)

        git_restore(ALL_TOUCHED)
        apply_group("path2_fault1")
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_PATH2_FAULT1_20", exe, ALL_TESTS[1], 20, False)
        run_loop(fp, f"{args.preset}:REVERT_PATH2_FAULT1_20", exe, ALL_TESTS[3], 20, False)

        git_restore(ALL_TOUCHED)
        apply_group("path3")
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_PATH3_20", exe, ALL_TESTS[4], 20, False)

        git_restore(ALL_TOUCHED)
        run_cmd(fp, bld_cmd)
        for t in ALL_TESTS:
            run_loop(fp, f"{args.preset}:RESTORED_10", exe, t, 10, True)

        log(fp, f"{args.preset}:OVERALL=PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

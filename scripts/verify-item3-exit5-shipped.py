#!/usr/bin/env python3
"""Temporary 4-config proof script for Work Item 2 (never-merged PR).

Runs the shipped tests/cli/memory_cap_oom_exact.cmake command (zero cap
overrides, standard preset LTO) in separate subprocesses, counting strictly
from subprocess.run().returncode:
  - Sanity: memory_cap.cmake, memory_cap_nested.cmake, memory_cap_oom_exact.cmake (1/1 each)
  - FIXED_200: 200/200 PASS on unmodified HEAD
  - REVERT_A_DICT_20: 0/20 (20/20 FAIL) with dictionary OOM mapping & propagation reverted
  - REVERT_B_ZOPFLI_20: 0/20 (20/20 FAIL) with Zopfli OOM recovery reverted to v0.2.4
  - REVERT_C_OPT_D0047_20: 0/20 (20/20 FAIL) with user_chosen_codec restored to exit-5 abort instead of D-0047 fallback/warning
  - REVERT_D_DICT_AND_ZOPFLI_20: 0/20 (20/20 FAIL) with Revert A + Revert B together
  - RESTORED_10: 10/10 PASS after restoring HEAD
"""

from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import subprocess
import sys
import time
from typing import TextIO

PRESET_CFG: dict[str, tuple[list[str], list[str], bool]] = {
    "linux-static-core": (
        ["cmake", "--preset", "linux-static-core", "-DCMAKE_C_COMPILER=gcc-14", "-DCMAKE_CXX_COMPILER=g++-14"],
        ["cmake", "--build", "--preset", "linux-static-core", "--target", "packer_cli", "packer_testtool"],
        False,
    ),
    "linux-clang": (
        ["cmake", "--preset", "linux-clang", "-DCMAKE_C_COMPILER=clang-19", "-DCMAKE_CXX_COMPILER=clang++-19",
         "-DPACKER_BUILD_GUI=OFF"],
        ["cmake", "--build", "--preset", "linux-clang", "--target", "packer_cli", "packer_testtool"],
        False,
    ),
    "linux-musl-static": (
        ["cmake", "--preset", "linux-musl-static", "-DCMAKE_C_COMPILER=gcc", "-DCMAKE_CXX_COMPILER=g++"],
        ["cmake", "--build", "--preset", "linux-musl-static", "--target", "packer_cli", "packer_testtool"],
        False,
    ),
    "win-release": (
        ["cmd", "/c", r"scripts\msvc-env.cmd cmake --preset win-release -DPACKER_BUILD_GUI=OFF"],
        ["cmd", "/c", r"scripts\msvc-env.cmd cmake --build --preset win-release --target packer_cli packer_testtool"],
        True,
    ),
}

REVERT_PATCHES: dict[str, list[tuple[str, str, str]]] = {
    "dict": [
        (
            "src/engine/dictionary.cpp",
            (
                "    if (ZDICT_isError(r)) {\n"
                "        const ErrorCode code = ZSTD_getErrorCode(r) == ZSTD_error_memory_allocation\n"
                "                                   ? ErrorCode::out_of_memory\n"
                "                                   : ErrorCode::invalid_argument;\n"
                '        return make_error(code, std::string("dictionary training: ") + ZDICT_getErrorName(r));\n'
                "    }"
            ),
            (
                "    if (ZDICT_isError(r))\n"
                "        return make_error(ErrorCode::invalid_argument,\n"
                '                          std::string("dictionary training: ") + ZDICT_getErrorName(r));'
            ),
        ),
        (
            "src/engine/dictionary.cpp",
            (
                "    if (ZDICT_isError(header) || header >= dict.size()) {\n"
                "        if (ZDICT_isError(header) && ZSTD_getErrorCode(header) == ZSTD_error_memory_allocation)\n"
                "            return make_error(ErrorCode::out_of_memory,\n"
                '                              std::string("dictionary training: ") + ZDICT_getErrorName(header));\n'
                '        return make_error(ErrorCode::internal, "dictionary training produced no content");\n'
                "    }"
            ),
            (
                "    if (ZDICT_isError(header) || header >= dict.size())\n"
                '        return make_error(ErrorCode::internal, "dictionary training produced no content");'
            ),
        ),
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
    ],
    "deflate_rebuild_zopfli": [
        (
            "src/transforms/deflate_rebuild.cpp",
            '#include "codecs/zopfli_oom.h"\n',
            "",
        ),
        (
            "src/transforms/deflate_rebuild.cpp",
            (
                "        if (!packer_zopfli_deflate(&zo, 2, 1, data.data(), data.size(), &bp, &out, &size)) {\n"
                "            if (oom)\n"
                "                *oom = true;\n"
                "            return false;\n"
                "        }"
            ),
            "        ZopfliDeflate(&zo, 2, 1, data.data(), data.size(), &bp, &out, &size);",
        ),
    ],
    "optimizer_d0047": [
        (
            "src/engine/optimizer.cpp",
            (
                "                if (enc.error().code == ErrorCode::out_of_memory) {\n"
                "                    const std::string& cap = cap_text();"
            ),
            (
                "                if (enc.error().code == ErrorCode::out_of_memory) {\n"
                "                    if (user_chosen_codec)\n"
                "                        return std::unexpected(enc.error());\n"
                "                    const std::string& cap = cap_text();"
            ),
        ),
    ],
}


def log(fp: TextIO, msg: str) -> None:
    print(msg, flush=True)
    fp.write(msg + "\n")
    fp.flush()


def check_patches() -> int:
    ok = True
    for group, items in REVERT_PATCHES.items():
        for rel, old, _ in items:
            p = pathlib.Path(rel)
            txt = p.read_text(encoding="utf-8")
            cnt = txt.count(old)
            status = "OK" if cnt == 1 else "FAIL"
            print(f"[check-patches] {group}: {rel} match_count={cnt} -> {status}")
            if cnt != 1:
                ok = False
    for rel in ("cmake/deps/zopfli.cmake", "src/codecs/zopfli.cpp"):
        rc = subprocess.run(["git", "cat-file", "-e", f"v0.2.4:{rel}"], check=False).returncode
        status = "OK" if rc == 0 else "FAIL"
        print(f"[check-patches] v0.2.4:{rel} -> {status}")
        if rc != 0:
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


def git_restore(paths: list[str], rev: str = "HEAD") -> None:
    r = subprocess.run(["git", "checkout", rev, "--"] + paths, capture_output=True, text=True, check=False)
    if r.returncode != 0:
        raise RuntimeError(f"git checkout {rev} -- {paths} failed:\n{r.stdout}\n{r.stderr}")


def reset_zopfli_deps(build_dir: pathlib.Path) -> None:
    for sub in ("zopfli-src", "zopfli-subbuild"):
        p = build_dir / "_deps" / sub
        if p.exists():
            shutil.rmtree(p)


def run_cmd(fp: TextIO, cmd: list[str], timeout_s: int = 900) -> None:
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout_s, check=False)
    if r.returncode != 0:
        log(fp, f"CMD FAILED ({r.returncode}): {cmd}\nSTDOUT:\n{r.stdout[-2000:]}\nSTDERR:\n{r.stderr[-2000:]}")
        raise SystemExit(1)


def run_loop(
    fp: TextIO,
    label: str,
    script: str,
    packer: pathlib.Path,
    tool: pathlib.Path,
    work: pathlib.Path,
    extra_defs: list[str],
    n: int,
    expect_pass: bool,
) -> None:
    cmd = ["cmake", f"-DPACKER={packer}", f"-DTOOL={tool}", f"-DWORK={work}"] + extra_defs + ["-P", script]
    passed = 0
    failed = 0
    first_fail = ""
    t0 = time.monotonic()
    for i in range(1, n + 1):
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=180, check=False)
        if r.returncode == 0:
            passed += 1
        else:
            failed += 1
            if not first_fail:
                first_fail = (r.stdout + "\n" + r.stderr).strip()[-1800:]
        if i in (20, 50, 100, 150, 200) and n >= 20:
            log(fp, f"  [{label}] checkpoint {i}/{n}: passed={passed} failed={failed}")
    dt = time.monotonic() - t0
    log(fp, f"{label}: passed={passed}/{n} failed={failed}/{n} elapsed={dt:.1f}s")
    if first_fail:
        log(fp, f"{label}_FIRST_FAIL:\n{first_fail}")
    if expect_pass and failed != 0:
        log(fp, f"ERROR: {label} expected {n}/{n} pass, got {passed}/{n}")
        raise SystemExit(1)
    if not expect_pass and passed != 0:
        log(fp, f"ERROR: {label} expected 0/{n} pass ({n}/{n} fail), got {passed}/{n} pass")
        raise SystemExit(1)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--preset", required=True, choices=sorted(PRESET_CFG))
    ap.add_argument("--out", required=True)
    ap.add_argument("--check-patches", action="store_true")
    args = ap.parse_args()

    if args.check_patches:
        return check_patches()

    cfg_cmd, bld_cmd, is_win = PRESET_CFG[args.preset]
    build_dir = pathlib.Path("build") / args.preset
    exe = ".exe" if is_win else ""
    packer = (build_dir / "src" / f"packer{exe}").resolve()
    tool = (build_dir / "tests" / f"packer_testtool{exe}").resolve()
    work = (build_dir / "tests" / "verify-item3-work").resolve()
    exact_script = "tests/cli/memory_cap_oom_exact.cmake"

    out_path = pathlib.Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    all_touched = [
        "cmake/deps/zopfli.cmake",
        "src/codecs/zopfli.cpp",
        "src/transforms/deflate_rebuild.cpp",
        "src/engine/dictionary.cpp",
        "src/engine/create.cpp",
        "src/engine/optimizer.cpp",
    ]
    with out_path.open("w", encoding="utf-8", newline="\n") as fp:
        sha = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
        log(fp, f"ITEM3_SHIPPED_LOOP preset={args.preset} sha={sha}")
        log(fp, f"TEST_CMD: cmake -DPACKER={packer} -DTOOL={tool} -DWORK={work} -P {exact_script}")

        run_cmd(fp, cfg_cmd)
        run_cmd(fp, bld_cmd)

        # 1. Sanity checks (1 run each)
        run_loop(fp, f"{args.preset}:SANITY_memory_cap", "tests/cli/memory_cap.cmake", packer, tool, work, ["-DMIN_CAP_MIB=12"], 1, True)
        run_loop(fp, f"{args.preset}:SANITY_memory_cap_nested", "tests/cli/memory_cap_nested.cmake", packer, tool, work, [], 1, True)
        run_loop(fp, f"{args.preset}:SANITY_memory_cap_oom_exact", exact_script, packer, tool, work, [], 1, True)

        # 2. Fixed 200/200
        run_loop(fp, f"{args.preset}:FIXED_200", exact_script, packer, tool, work, [], 200, True)

        # 3. Revert A: dictionary OOM mapping & propagation
        apply_group("dict")
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_A_DICT_20", exact_script, packer, tool, work, [], 20, False)

        # 4. Revert B: Zopfli OOM recovery reverted to v0.2.4
        git_restore(["src/engine/dictionary.cpp", "src/engine/create.cpp"], "HEAD")
        git_restore(["cmake/deps/zopfli.cmake", "src/codecs/zopfli.cpp"], "v0.2.4")
        apply_group("deflate_rebuild_zopfli")
        reset_zopfli_deps(build_dir)
        run_cmd(fp, cfg_cmd)
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_B_ZOPFLI_20", exact_script, packer, tool, work, [], 20, False)

        # 5. Revert C: user_chosen_codec restored to exit-5 abort instead of D-0047 fallback/warning
        git_restore(["cmake/deps/zopfli.cmake", "src/codecs/zopfli.cpp", "src/transforms/deflate_rebuild.cpp"], "HEAD")
        reset_zopfli_deps(build_dir)
        run_cmd(fp, cfg_cmd)
        apply_group("optimizer_d0047")
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_C_OPT_D0047_20", exact_script, packer, tool, work, [], 20, False)

        # 6. Revert D: Revert A (dict) + Revert B (Zopfli) together
        git_restore(["src/engine/optimizer.cpp"], "HEAD")
        apply_group("dict")
        git_restore(["cmake/deps/zopfli.cmake", "src/codecs/zopfli.cpp"], "v0.2.4")
        apply_group("deflate_rebuild_zopfli")
        reset_zopfli_deps(build_dir)
        run_cmd(fp, cfg_cmd)
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:REVERT_D_DICT_AND_ZOPFLI_20", exact_script, packer, tool, work, [], 20, False)

        # 7. Restore HEAD and verify 10/10
        git_restore(all_touched, "HEAD")
        reset_zopfli_deps(build_dir)
        run_cmd(fp, cfg_cmd)
        run_cmd(fp, bld_cmd)
        run_loop(fp, f"{args.preset}:RESTORED_10", exact_script, packer, tool, work, [], 10, True)

        log(fp, f"{args.preset}:OVERALL=PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

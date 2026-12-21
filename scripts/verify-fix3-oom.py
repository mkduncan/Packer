#!/usr/bin/env python3
"""Prove every standalone OomPolicy.* test (17 cases) passes 200/200 fixed,
fails 20/20 (0/20 passed) when its own production branch is reverted, and passes
10/10 restored. Each iteration runs in a separate subprocess and counts exit codes.

Usage:
    python3 scripts/verify-fix3-oom.py --check-patches
    python3 scripts/verify-fix3-oom.py --preset linux-clang --exe build/linux-clang/tests/packer_unit_tests \
        --report fix3-oom-proof-linux.txt --fixed-runs 200 --revert-runs 20 --restored-runs 10 --workers 4
"""
from __future__ import annotations

import argparse
import concurrent.futures
import pathlib
import subprocess
import sys
import time
from dataclasses import dataclass


@dataclass(frozen=True)
class Case:
    test: str
    # List of (relative_file, old_snippet, new_snippet) — each old_snippet must occur exactly once.
    edits: tuple[tuple[str, str, str], ...]
    note: str


CASES: tuple[Case, ...] = (
    Case(
        test="OomPolicy.OptionalCandidateStage7SkipsWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "                if (enc.error().code == ErrorCode::out_of_memory) {\n"
            "                    const std::string& cap = cap_text();\n"
            "                    t.oom_failed = true;",
            "                if (enc.error().code == ErrorCode::out_of_memory) {\n"
            "                    return std::unexpected(enc.error());\n"
            "                    const std::string& cap = cap_text();\n"
            "                    t.oom_failed = true;",
        ),),
        note="Stage 7 candidate OOM exits 5 instead of skipping with warning and exit 1",
    ),
    Case(
        test="OomPolicy.OptionalCandidateStage4SampleSkipsWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "        if (!enc) {\n"
            "            if (enc.error().code == ErrorCode::out_of_memory) {\n"
            "                t.oom_failed = true;\n"
            "                t.oom_message = enc.error().message;\n"
            "            } else {",
            "        if (!enc) {\n"
            "            if (enc.error().code == ErrorCode::out_of_memory) {\n"
            "                t.oom_failed = false;\n"
            "            } else {",
        ),),
        note="Stage 4 sample OOM silently drops candidate with exit 0 instead of warning and exit 1",
    ),
    Case(
        test="OomPolicy.OptionalDictionaryEstimateOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/dictionary.cpp",
            '        if (es.oom_message)\n'
            '            record_estimate_skip(skipped, cfg, kind, es.codec, *es.oom_message);',
            '        if (false && es.oom_message)\n'
            '            record_estimate_skip(skipped, cfg, kind, es.codec, *es.oom_message);',
        ), (
            "src/engine/dictionary.cpp",
            '        for (auto& f : p.without) {\n'
            '            const EncodedSize es = f.get();\n'
            '            if (es.oom_message)\n'
            '                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);\n'
            '            without = std::min(without, es.size);\n'
            '        }\n'
            '        for (auto& f : p.with) {\n'
            '            const EncodedSize es = f.get();\n'
            '            if (es.oom_message)\n'
            '                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);\n'
            '            with = std::min(with, es.size);\n'
            '        }',
            '        for (auto& f : p.without) {\n'
            '            const EncodedSize es = f.get();\n'
            '            if (false && es.oom_message)\n'
            '                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);\n'
            '            without = std::min(without, es.size);\n'
            '        }\n'
            '        for (auto& f : p.with) {\n'
            '            const EncodedSize es = f.get();\n'
            '            if (false && es.oom_message)\n'
            '                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);\n'
            '            with = std::min(with, es.size);\n'
            '        }',
        )),
        note="Dictionary cost/gain estimate OOM skipped silently instead of warning and exit 1",
    ),
    Case(
        test="OomPolicy.OptionalFilterProbeOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "                if (!enc) {\n"
            "                    if (enc.error().code == ErrorCode::out_of_memory)\n"
            "                        record_probe_oom(key, enc.error().message);\n"
            "                    continue;\n"
            "                }",
            "                if (!enc) {\n"
            "                    if (false && enc.error().code == ErrorCode::out_of_memory)\n"
            "                        record_probe_oom(key, enc.error().message);\n"
            "                    continue;\n"
            "                }",
        ),),
        note="Filter probe OOM skipped silently instead of warning and exit 1",
    ),
    Case(
        test="OomPolicy.OptionalLz4ProbeOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "            if (!pr && pr.error().code == ErrorCode::out_of_memory) {\n"
            "                const std::string& cap = cap_text();",
            "            if (false && !pr && pr.error().code == ErrorCode::out_of_memory) {\n"
            "                const std::string& cap = cap_text();",
        ),),
        note="Stage 2 LZ4 probe OOM skipped silently instead of warning and exit 1",
    ),
    Case(
        test="OomPolicy.OptionalDeltaEstimateOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/dictionary.cpp",
            '                if (r.error().code == ErrorCode::out_of_memory)\n'
            '                    record_estimate_skip(skipped, cfg, "delta estimate", e->info.key, r.error().message);',
            '                if (false && r.error().code == ErrorCode::out_of_memory)\n'
            '                    record_estimate_skip(skipped, cfg, "delta estimate", e->info.key, r.error().message);',
        ),),
        note="Delta estimate OOM skipped silently instead of warning and exit 1",
    ),
    Case(
        test="OomPolicy.OptionalTransformForwardOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/decompose.cpp",
            '    if (!r && r.error().code == ErrorCode::out_of_memory) {\n'
            '        const std::string cap = memory_cap_text();\n'
            '        rec.note = std::format("not applied: out of memory (memory cap {}): {}", cap, r.error().message);\n'
            '        if (skipped_)',
            '    if (!r && r.error().code == ErrorCode::out_of_memory) {\n'
            '        const std::string cap = memory_cap_text();\n'
            '        rec.note = std::format("not applied: out of memory (memory cap {}): {}", cap, r.error().message);\n'
            '        if (false && skipped_)',
        ),),
        note="Transform forward OOM omitted from skipped_candidates / warnings",
    ),
    Case(
        test="OomPolicy.OptionalTransformInverseOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/decompose.cpp",
            '    if (!back && back.error().code == ErrorCode::out_of_memory) {\n'
            '        const std::string cap = memory_cap_text();\n'
            '        rec.note = std::format("not applied: out of memory (memory cap {}): {}", cap, back.error().message);\n'
            '        if (skipped_)',
            '    if (!back && back.error().code == ErrorCode::out_of_memory) {\n'
            '        const std::string cap = memory_cap_text();\n'
            '        rec.note = std::format("not applied: out of memory (memory cap {}): {}", cap, back.error().message);\n'
            '        if (false && skipped_)',
        ),),
        note="Transform inverse OOM omitted from skipped_candidates / warnings",
    ),
    Case(
        test="OomPolicy.OptionalTransformGuardOomSkipsWarnsAndExits1",
        edits=((
            "src/engine/decompose.cpp",
            "        if (orig_res.error().code == ErrorCode::out_of_memory) {\n"
            "            const std::string cap = memory_cap_text();",
            "        if (false && orig_res.error().code == ErrorCode::out_of_memory) {\n"
            "            const std::string cap = memory_cap_text();",
        ),),
        note="Transform guard OOM propagates out_of_memory (exit 5) instead of warning and exit 1",
    ),
    Case(
        test="OomPolicy.UserChosenCodecStage7OomStoresUncompressedWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "                if (user_chosen_codec && out.stored_raw) {",
            "                if (false && user_chosen_codec && out.stored_raw) {",
        ),),
        note="User-chosen codec Stage 7 OOM no longer reports kind='codec'",
    ),
    Case(
        test="OomPolicy.UserChosenCodecStage4SampleOomStoresUncompressedWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "        if (!enc) {\n"
            "            if (enc.error().code == ErrorCode::out_of_memory) {\n"
            "                t.oom_failed = true;\n"
            "                t.oom_message = enc.error().message;\n"
            "            } else {",
            "        if (!enc) {\n"
            "            if (enc.error().code == ErrorCode::out_of_memory) {\n"
            "                t.oom_failed = false;\n"
            "            } else {",
        ),),
        note="User-chosen codec Stage 4 sample OOM silently stores raw with exit 0",
    ),
    Case(
        test="OomPolicy.UserChosenCodecFormatRuleOomStoresUncompressedWarnsAndExits1",
        edits=((
            "src/engine/optimizer.cpp",
            "    user_chosen_codec = !hint.force_codec.empty() || base.size() == 1;",
            "    user_chosen_codec = hint.force_codec.empty() && base.size() == 1;",
        ),),
        note="Format rule codec: OOM no longer treated as user-chosen codec",
    ),
    Case(
        test="OomPolicy.UserChosenZopfliOomStoresUncompressedWarnsAndExits1",
        edits=((
            "src/codecs/zopfli.cpp",
            '        if (!packer_zopfli_deflate(&o, 2, 1, in.empty() ? &kEmpty : in.data(), in.size(), &bp, &out, &size))\n'
            '            return make_error(ErrorCode::out_of_memory, "zopfli: out of memory");',
            '        if (!packer_zopfli_deflate(&o, 2, 1, in.empty() ? &kEmpty : in.data(), in.size(), &bp, &out, &size))\n'
            '            return make_error(ErrorCode::internal, "zopfli: failed");',
        ),),
        note="Zopfli OOM misclassified as internal error instead of out_of_memory",
    ),
    Case(
        test="OomPolicy.RequiredDictionaryTrainingOomExits5WithNoArchive",
        edits=((
            "src/engine/create.cpp",
            "                if (!r && r.error().code == ErrorCode::out_of_memory)\n"
            "                    return std::unexpected(r.error());",
            "                if (false && !r && r.error().code == ErrorCode::out_of_memory)\n"
            "                    return std::unexpected(r.error());",
        ), (
            "src/engine/create.cpp",
            "            if (!r && r.error().code == ErrorCode::out_of_memory)\n"
            "                return std::unexpected(r.error());",
            "            if (false && !r && r.error().code == ErrorCode::out_of_memory)\n"
            "                return std::unexpected(r.error());",
        )),
        note="Required dictionary training OOM swallowed instead of exit 5",
    ),
    Case(
        test="OomPolicy.RequiredCreateBufferOomExits5WithNoArchive",
        edits=((
            "src/cli/cli.cpp",
            '    } catch (const std::bad_alloc&) {\n'
            '        err("error: out of memory\\n");\n'
            '        return exit_resource;',
            '    } catch (const std::bad_alloc&) {\n'
            '        err("internal error: std::bad_alloc\\n");\n'
            '        return exit_internal;',
        ),),
        note="Required create buffer std::bad_alloc returns exit 6 (internal error) instead of exit 5 (out of memory)",
    ),
    Case(
        test="OomPolicy.RequiredExtractDecodeOomExits5WithNoOutput",
        edits=((
            "src/engine/extract.cpp",
            "                    s.error().code == ErrorCode::out_of_memory);",
            "                    false);",
        ), (
            "src/engine/extract.cpp",
            "            rep_.resource_failure = rep_.resource_failure || s.error().code == ErrorCode::out_of_memory;",
            "            rep_.resource_failure = rep_.resource_failure || false;",
        )),
        note="Extraction decode OOM no longer sets resource_failure (exit 5)",
    ),
    Case(
        test="OomPolicy.RequiredVerifyDecodeOomExits5",
        edits=((
            "src/engine/verify.cpp",
            "            if (s.error().code == ErrorCode::cancelled || s.error().code == ErrorCode::out_of_memory)",
            "            if (s.error().code == ErrorCode::cancelled)",
        ),),
        note="Verification decode OOM reported as digest problem (exit 4) instead of exit 5",
    ),
)


def check_patches(root: pathlib.Path) -> int:
    ok = True
    for case in CASES:
        for rel, old, _new in case.edits:
            p = root / rel
            txt = p.read_text(encoding="utf-8")
            n = txt.count(old)
            if n != 1:
                print(f"PATCH CHECK FAIL: {case.test} -> {rel}: expected 1 match, found {n}", file=sys.stderr)
                ok = False
    if ok:
        print(f"Patch check PASSED ({len(CASES)}/{len(CASES)} unique surgical reverts verified).")
        return 0
    return 1


def run_test_loop(exe: pathlib.Path, test: str, n: int) -> tuple[str, int, int, float, str]:
    t0 = time.monotonic()
    passed = 0
    sample_err = ""
    for _ in range(n):
        r = subprocess.run(
            [str(exe), f"--gtest_filter={test}", "--gtest_brief=1"],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if r.returncode == 0:
            passed += 1
        elif not sample_err:
            lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
            sample_err = " | ".join(lines[-3:])[:220]
    return test, passed, n, time.monotonic() - t0, sample_err


def rebuild_unit_tests(preset: str, jobs: int) -> None:
    cmd = ["cmake", "--build", "--preset", preset, "--target", "packer_unit_tests", "-j", str(jobs)]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        sys.stderr.write(r.stdout[-4000:])
        raise RuntimeError(f"Build failed (rc={r.returncode}): {' '.join(cmd)}")


def apply_edits(root: pathlib.Path, edits: tuple[tuple[str, str, str], ...]) -> list[str]:
    touched: list[str] = []
    for rel, old, new in edits:
        p = root / rel
        txt = p.read_text(encoding="utf-8")
        if txt.count(old) != 1:
            raise RuntimeError(f"{rel}: expected 1 match, found {txt.count(old)}")
        p.write_text(txt.replace(old, new, 1), encoding="utf-8", newline="\n")
        if rel not in touched:
            touched.append(rel)
    return touched


def restore_files(root: pathlib.Path, files: list[str]) -> None:
    if files:
        subprocess.check_call(["git", "-C", str(root), "checkout", "--", *files])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check-patches", action="store_true")
    ap.add_argument("--preset", default="")
    ap.add_argument("--exe", type=pathlib.Path)
    ap.add_argument("--report", type=pathlib.Path)
    ap.add_argument("--fixed-runs", type=int, default=200)
    ap.add_argument("--revert-runs", type=int, default=20)
    ap.add_argument("--restored-runs", type=int, default=10)
    ap.add_argument("--workers", type=int, default=4)
    args = ap.parse_args()

    root = pathlib.Path(__file__).resolve().parent.parent
    if args.check_patches:
        return check_patches(root)
    if not args.preset or not args.exe or not args.report:
        ap.error("--preset, --exe, and --report are required")
    if check_patches(root) != 0:
        return 1

    lines: list[str] = []
    def log(msg: str) -> None:
        print(msg, flush=True)
        lines.append(msg)

    overall_ok = True
    log(f"Fix 3 OOM 17-case proof: preset={args.preset} fixed={args.fixed_runs} revert={args.revert_runs} restored={args.restored_runs}")
    log("")

    # 1. Fixed N runs across all 17 tests (parallel across distinct tests).
    log(f"=== FIXED ({args.fixed_runs}x each, {len(CASES)} tests) ===")
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_test_loop, args.exe, c.test, args.fixed_runs) for c in CASES]
        for f in futs:
            test, passed, total, dt, sample_err = f.result()
            status = "PASS" if passed == total else "FAIL"
            if passed != total:
                overall_ok = False
            log(f"  FIXED {status} {test}: {passed}/{total} ({dt:.1f}s)" + (f"  err={sample_err}" if sample_err else ""))
    log("")

    # 2. Individual surgical revert runs (0/R expected for every single case).
    log(f"=== INDIVIDUAL REVERTS ({args.revert_runs}x each, {len(CASES)} cases) ===")
    for idx, case in enumerate(CASES, 1):
        touched: list[str] = []
        try:
            touched = apply_edits(root, case.edits)
            rebuild_unit_tests(args.preset, args.workers)
            test, passed, total, dt, sample_err = run_test_loop(args.exe, case.test, args.revert_runs)
            status = "PASS" if passed == 0 else "FAIL"
            if passed != 0:
                overall_ok = False
            log(f"  REVERT[{idx:02d}/17] {status} {test}: {passed}/{total} passed ({dt:.1f}s) — {case.note}" + (f"  sample={sample_err}" if sample_err else ""))
        finally:
            restore_files(root, touched)
    log("")

    # 3. Rebuild clean tree and confirm all 17 tests pass 10/10 restored.
    log(f"=== RESTORED ({args.restored_runs}x each, {len(CASES)} tests) ===")
    rebuild_unit_tests(args.preset, args.workers)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_test_loop, args.exe, c.test, args.restored_runs) for c in CASES]
        for f in futs:
            test, passed, total, dt, sample_err = f.result()
            status = "PASS" if passed == total else "FAIL"
            if passed != total:
                overall_ok = False
            log(f"  RESTORED {status} {test}: {passed}/{total} ({dt:.1f}s)" + (f"  err={sample_err}" if sample_err else ""))
    log("")
    log(f"OVERALL={'PASS' if overall_ok else 'FAIL'}")
    args.report.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return 0 if overall_ok else 1


if __name__ == "__main__":
    sys.exit(main())

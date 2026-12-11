#!/usr/bin/env python3
"""Run 0.2.3 defect-fix revert checks in CI and record build/revert-check-023.txt."""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "win-release"
LOG_PATH = ROOT / "build" / "revert-check-023.txt"
log_lines: list[str] = []


def log(msg: str) -> None:
    print(msg, flush=True)
    log_lines.append(msg)


def run_cmd(cmd: list[str], expect_ok: bool | None = True) -> subprocess.CompletedProcess[str]:
    log(f"$ {' '.join(cmd)}")
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.stdout:
        log(p.stdout.rstrip())
    if p.stderr:
        log(p.stderr.rstrip())
    log(f"-> exit {p.returncode}")
    if expect_ok is True and p.returncode != 0:
        raise RuntimeError(f"Expected exit 0, got {p.returncode}: {' '.join(cmd)}")
    if expect_ok is False and p.returncode == 0:
        raise RuntimeError(f"Expected non-zero exit (revert check must fail!), got 0: {' '.join(cmd)}")
    return p


def build_targets(*targets: str) -> None:
    run_cmd(["cmd", "/c", "scripts\\msvc-env.cmd", "cmake", "--build", "--preset", "win-release", "--target", *targets])


def replace_exact(rel: str, old: str, new: str) -> None:
    p = ROOT / rel
    txt = p.read_text(encoding="utf-8")
    if old not in txt:
        raise RuntimeError(f"Target snippet not found in {rel}:\n{old}")
    p.write_text(txt.replace(old, new, 1), encoding="utf-8", newline="\n")


def restore_src() -> None:
    run_cmd(["git", "checkout", "--", "src/"])


def run_unit(flt: str, expect_ok: bool) -> None:
    exe = str(BUILD_DIR / "tests" / "packer_unit_tests.exe")
    run_cmd([exe, f"--gtest_filter={flt}"], expect_ok=expect_ok)


def run_ctest(regex: str, expect_ok: bool) -> None:
    run_cmd(["ctest", "--test-dir", str(BUILD_DIR), "-R", regex, "--output-on-failure"], expect_ok=expect_ok)


def main() -> int:
    try:
        log("=== 0. Baseline (all 0.2.3 fixes intact) ===")
        run_unit(
            "ConformanceEngine.EncoderMemoryBudgetAccountsCodecWorkingSetsAndCapsConcurrency:"
            "ConformanceEngine.OutputFilePeriodicFlushPersistsBlocksIncrementally",
            expect_ok=True,
        )
        run_ctest(r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", expect_ok=True)

        log("\n=== 1. Revert memory-limit fix (encode_memory / estimate_block_encode_memory / block_need) ===")
        replace_exact(
            "src/registry/method.cpp",
            "return decode_memory(p, raw_size) + raw_size * 2;",
            "(void)p;\n    return raw_size * 2;",
        )
        replace_exact(
            "src/engine/optimizer.cpp",
            "if (hint.force_store || raw_size == 0)\n        return raw_size * 2;",
            "if (hint.force_store || raw_size == 0 || true)\n        return raw_size * 2;",
        )
        replace_exact(
            "src/engine/create.cpp",
            "return std::max(raw_bytes * 3, estimate_block_encode_memory(cfg_, hint, raw_bytes));",
            "(void)hint;\n        return raw_bytes * 3;",
        )
        build_targets("packer_unit_tests")
        run_unit("ConformanceEngine.EncoderMemoryBudgetAccountsCodecWorkingSetsAndCapsConcurrency", expect_ok=False)
        restore_src()

        log("\n=== 2. Revert periodic disk flush fix (writer periodic flush + OS FlushFileBuffers) ===")
        replace_exact(
            "src/archive/writer.cpp",
            "    if (options_.flush_interval_bytes && out_.position() >= flushed_pos_ &&\n"
            "        out_.position() - flushed_pos_ >= options_.flush_interval_bytes) {\n"
            "        PACKER_TRY_STATUS(out_.flush_written(flushed_pos_, out_.position()));\n"
            "        flushed_pos_ = out_.position();\n"
            "        ++flush_count_;\n"
            "    }\n",
            "    (void)flushed_pos_;\n",
        )
        replace_exact(
            "src/filesystem/file.cpp",
            "    if (!FlushFileBuffers(reinterpret_cast<HANDLE>(handle_)))\n"
            "        return os::last_error(\"flush failed\", temp_);",
            "    (void)handle_;",
        )
        build_targets("packer_unit_tests")
        run_unit("ConformanceEngine.OutputFilePeriodicFlushPersistsBlocksIncrementally", expect_ok=False)
        restore_src()

        log("\n=== 3. Revert Windows-hang fix (f5bacba: TaskHandle/spawn_task -> std::async) ===")
        for rel in ("src/engine/create.cpp", "src/engine/optimizer.cpp", "src/engine/dictionary.cpp", "src/engine/analyze.cpp"):
            p = ROOT / rel
            txt = p.read_text(encoding="utf-8")
            assert '#include "core/async.hpp"' in txt, rel
            txt = txt.replace('#include "core/async.hpp"', "#include <future>")
            txt = txt.replace("TaskHandle<", "std::future<")
            txt = txt.replace("spawn_task(", "std::async(std::launch::async, ")
            p.write_text(txt, encoding="utf-8", newline="\n")
        replace_exact("src/engine/create.cpp", "lane.training.wait();", "(void)lane.training.get();")
        replace_exact("src/engine/create.cpp", "p.result.wait();", "(void)p.result.get();")
        replace_exact(
            "src/engine/create.cpp",
            "inflight_.front().result.ready()",
            "inflight_.front().result.wait_for(std::chrono::seconds(0)) == std::future_status::ready",
        )
        replace_exact(
            "src/engine/optimizer.cpp",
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
        build_targets("packer_cli")
        run_ctest(r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", expect_ok=False)
        restore_src()

        log("\n=== 4. Restored (rebuild and verify all 3 guarding tests PASS) ===")
        build_targets("packer_cli", "packer_unit_tests")
        run_unit(
            "ConformanceEngine.EncoderMemoryBudgetAccountsCodecWorkingSetsAndCapsConcurrency:"
            "ConformanceEngine.OutputFilePeriodicFlushPersistsBlocksIncrementally",
            expect_ok=True,
        )
        run_ctest(r"^full\.Cli\.MemoryCapNestedTasksDoNotHang$", expect_ok=True)
        log("\nALL REVERT CHECKS PASSED.")
        return 0
    finally:
        try:
            restore_src()
        except Exception:
            pass
        LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
        LOG_PATH.write_text("\n".join(log_lines) + "\n", encoding="utf-8", newline="\n")


if __name__ == "__main__":
    sys.exit(main())

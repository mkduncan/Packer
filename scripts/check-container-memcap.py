#!/usr/bin/env python3
"""Run the packaged Packer CLI inside a memory-capped container (create + verify).

Modes:
  1. Real check:
       python3 scripts/check-container-memcap.py \\
           (--package dist/packer-X.Y.Z-linux-x64.tar.gz | --packer path/to/packer) \\
           --testtool path/to/packer_testtool \\
           [--image alpine:3.21] [--memory-mib 256] [--repeats 1]

  2. Self-test (no Docker required):
       python3 scripts/check-container-memcap.py --self-test
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from typing import Callable


Runner = Callable[[list[str]], subprocess.CompletedProcess[str]]


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_sidecar_sha256(archive: pathlib.Path) -> None:
    sidecar = archive.with_name(archive.name + ".sha256")
    if not sidecar.is_file():
        return
    text = sidecar.read_text(encoding="utf-8").strip()
    parts = text.split()
    if not parts or not re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
        raise RuntimeError(f"invalid SHA-256 sidecar {sidecar}: {text!r}")
    expected = parts[0].lower()
    actual = sha256_file(archive)
    if actual != expected:
        raise RuntimeError(
            f"SHA-256 mismatch for {archive.name}: expected {expected}, got {actual}"
        )


def unpack_packer_from_tarball(archive: pathlib.Path, dest: pathlib.Path) -> pathlib.Path:
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:gz") as tf:
        if hasattr(tarfile, "data_filter"):
            tf.extractall(dest, filter="data")
        else:
            tf.extractall(dest)
    matches = sorted(
        p for p in dest.rglob("packer") if p.is_file() and os.access(p, os.X_OK)
    )
    if not matches:
        matches = sorted(p for p in dest.rglob("packer") if p.is_file())
    if not matches:
        raise RuntimeError(f"no 'packer' executable found inside {archive}")
    bin_path = matches[0]
    try:
        bin_path.chmod(bin_path.stat().st_mode | 0o755)
    except OSError:
        pass
    return bin_path


def find_leftover_tmp(directory: pathlib.Path) -> list[pathlib.Path]:
    return sorted(p for p in directory.rglob("*.packer-tmp*") if p.is_file())


def default_runner(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")


def run_once(
    packer_bin: pathlib.Path,
    corpus_dir: pathlib.Path,
    out_dir: pathlib.Path,
    image: str,
    memory_mib: int,
    run_cmd: Runner,
) -> tuple[bool, str]:
    pkg_dir = packer_bin.parent.resolve()
    arc_path = out_dir / "out.pkra"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    mem_flag = f"--memory={memory_mib}m"
    swap_flag = f"--memory-swap={memory_mib}m"
    user_flags: list[str] = []
    if hasattr(os, "getuid") and hasattr(os, "getgid"):
        user_flags = ["--user", f"{os.getuid()}:{os.getgid()}"]
    create_cmd = [
        "docker", "run", "--rm",
        *user_flags,
        mem_flag, swap_flag, "--network=none",
        "-v", f"{pkg_dir}:/pkg:ro",
        "-v", f"{corpus_dir.resolve()}:/corpus:ro",
        "-v", f"{out_dir.resolve()}:/out",
        image,
        f"/pkg/{packer_bin.name}", "create", "/out/out.pkra", "/corpus",
        "--profile", "Maximum", "--quiet",
    ]
    cr = run_cmd(create_cmd)
    if cr.returncode != 0:
        detail = ((cr.stdout or "") + "\n" + (cr.stderr or "")).strip()[-500:]
        return False, f"create exited {cr.returncode}: {detail}"

    leftovers = find_leftover_tmp(out_dir)
    if leftovers:
        names = ", ".join(p.name for p in leftovers)
        return False, f"temporary file(s) left after create: {names}"

    if not arc_path.is_file() or arc_path.stat().st_size == 0:
        return False, "create exited 0 but out.pkra is missing or empty"

    verify_cmd = [
        "docker", "run", "--rm",
        *user_flags,
        mem_flag, swap_flag, "--network=none",
        "-v", f"{pkg_dir}:/pkg:ro",
        "-v", f"{out_dir.resolve()}:/out:ro",
        image,
        f"/pkg/{packer_bin.name}", "verify", "/out/out.pkra", "--quiet",
    ]
    vr = run_cmd(verify_cmd)
    if vr.returncode != 0:
        detail = ((vr.stdout or "") + "\n" + (vr.stderr or "")).strip()[-500:]
        return False, f"verify exited {vr.returncode}: {detail}"

    return True, f"create rc=0, size={arc_path.stat().st_size}, verify rc=0"


def run_check(
    packer_bin: pathlib.Path,
    corpus_dir: pathlib.Path,
    work_dir: pathlib.Path,
    image: str,
    memory_mib: int,
    repeats: int,
    run_cmd: Runner = default_runner,
) -> tuple[int, int]:
    passed = 0
    for idx in range(1, repeats + 1):
        out_dir = work_dir / f"run-{idx}"
        ok, msg = run_once(packer_bin, corpus_dir, out_dir, image, memory_mib, run_cmd)
        status = "PASS" if ok else "FAIL"
        print(f"[container-memcap] run {idx}/{repeats} ({memory_mib} MiB): {status} - {msg}", flush=True)
        if ok:
            passed += 1
        shutil.rmtree(out_dir, ignore_errors=True)
    return passed, repeats


def self_test() -> int:
    def make_cp(rc: int, out: str = "", err: str = "") -> subprocess.CompletedProcess[str]:
        return subprocess.CompletedProcess(args=[], returncode=rc, stdout=out, stderr=err)

    with tempfile.TemporaryDirectory(prefix="packer-ct-selftest-") as td:
        root = pathlib.Path(td)
        pkg = root / "pkg"
        pkg.mkdir()
        packer = pkg / "packer"
        packer.write_bytes(b"#!/bin/sh\n")
        corpus = root / "corpus"
        corpus.mkdir()
        (corpus / "a.txt").write_text("hello", encoding="utf-8")

        def run_case(
            name: str,
            expect_ok: bool,
            expect_substr: str,
            handler: Callable[[list[str], pathlib.Path], subprocess.CompletedProcess[str]],
        ) -> None:
            out_dir = root / f"out-{name}"

            def wrapped(cmd: list[str]) -> subprocess.CompletedProcess[str]:
                return handler(cmd, out_dir)

            ok, msg = run_once(packer, corpus, out_dir, "alpine:3.21", 256, wrapped)
            if ok != expect_ok or (expect_substr and expect_substr not in msg):
                raise AssertionError(
                    f"self-test case {name!r} failed: ok={ok} (want {expect_ok}), msg={msg!r}"
                )

        # 1. Passing create + verify.
        def case_pass(cmd: list[str], out_dir: pathlib.Path) -> subprocess.CompletedProcess[str]:
            if "create" in cmd:
                (out_dir / "out.pkra").write_bytes(b"PKRA-TEST-DATA")
            return make_cp(0)

        run_case("pass", True, "verify rc=0", case_pass)

        # 2. OOM kill (rc=137).
        run_case("oom137", False, "create exited 137", lambda cmd, d: make_cp(137, err="Killed"))

        # 3. Create exited 1 (warning under cap).
        run_case("create_rc1", False, "create exited 1", lambda cmd, d: make_cp(1, err="warning: skipped"))

        # 4. Create exited 5 (resource error).
        run_case("create_rc5", False, "create exited 5", lambda cmd, d: make_cp(5, err="out_of_memory"))

        # 5. Verify failure (rc=4).
        def case_verify_fail(cmd: list[str], out_dir: pathlib.Path) -> subprocess.CompletedProcess[str]:
            if "create" in cmd:
                (out_dir / "out.pkra").write_bytes(b"PKRA-TEST-DATA")
                return make_cp(0)
            return make_cp(4, err="verification_failed")

        run_case("verify_rc4", False, "verify exited 4", case_verify_fail)

        # 6. Leftover temporary file.
        def case_leftover(cmd: list[str], out_dir: pathlib.Path) -> subprocess.CompletedProcess[str]:
            if "create" in cmd:
                (out_dir / "out.pkra").write_bytes(b"PKRA-TEST-DATA")
                (out_dir / "out.pkra.packer-tmp-123").write_bytes(b"junk")
            return make_cp(0)

        run_case("leftover_tmp", False, "temporary file(s) left", case_leftover)

        # 7. Missing archive despite rc=0.
        run_case("missing_arc", False, "missing or empty", lambda cmd, d: make_cp(0))

        # 8. Bad SHA-256 sidecar.
        tar_file = root / "packer-test.tar.gz"
        tar_file.write_bytes(b"not-real-tar")
        sidecar = root / "packer-test.tar.gz.sha256"
        sidecar.write_text(("0" * 64) + "  packer-test.tar.gz\n", encoding="utf-8")
        try:
            verify_sidecar_sha256(tar_file)
        except RuntimeError as exc:
            if "SHA-256 mismatch" not in str(exc):
                raise AssertionError(f"unexpected sidecar error: {exc}") from exc
        else:
            raise AssertionError("expected SHA-256 mismatch error")

        # 9. Valid SHA-256 sidecar passes.
        good_sha = sha256_file(tar_file)
        sidecar.write_text(f"{good_sha}  packer-test.tar.gz\n", encoding="utf-8")
        verify_sidecar_sha256(tar_file)

    print("check-container-memcap self-test PASSED (9 cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--package", type=pathlib.Path, help="Packaged linux tarball (.tar.gz)")
    ap.add_argument("--packer", type=pathlib.Path, help="Path to packer executable")
    ap.add_argument("--testtool", type=pathlib.Path, help="Path to packer_testtool")
    ap.add_argument("--corpus", type=pathlib.Path, help="Existing corpus directory (optional)")
    ap.add_argument("--image", default="alpine:3.21")
    ap.add_argument("--memory-mib", type=int, default=256)
    ap.add_argument("--repeats", type=int, default=1)
    ap.add_argument("--work", type=pathlib.Path, help="Scratch directory outside checkout")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    if bool(args.package) == bool(args.packer):
        ap.error("provide exactly one of --package or --packer")
    if args.repeats < 1:
        ap.error("--repeats must be >= 1")
    if args.memory_mib < 16:
        ap.error("--memory-mib must be >= 16")
    if not args.corpus and not args.testtool:
        ap.error("provide either --corpus or --testtool")

    tmp_obj: tempfile.TemporaryDirectory[str] | None = None
    if args.work:
        work_dir = args.work.resolve()
        work_dir.mkdir(parents=True, exist_ok=True)
    else:
        tmp_obj = tempfile.TemporaryDirectory(prefix="packer-container-memcap-")
        work_dir = pathlib.Path(tmp_obj.name)

    try:
        if args.package:
            pkg = args.package.resolve()
            verify_sidecar_sha256(pkg)
            packer_bin = unpack_packer_from_tarball(pkg, work_dir / "pkg")
        else:
            packer_bin = args.packer.resolve()
            if not packer_bin.is_file():
                raise RuntimeError(f"packer binary not found: {packer_bin}")

        if args.corpus:
            corpus_dir = args.corpus.resolve()
        else:
            corpus_dir = work_dir / "corpus"
            rc = subprocess.run(
                [str(args.testtool.resolve()), "corpus", str(corpus_dir), "--tier", "fast"],
                check=False,
            ).returncode
            if rc != 0:
                raise RuntimeError(f"packer_testtool corpus failed with exit {rc}")

        passed, total = run_check(
            packer_bin, corpus_dir, work_dir / "runs", args.image, args.memory_mib, args.repeats
        )
        print(f"[container-memcap] SUMMARY: {passed}/{total} passed at {args.memory_mib} MiB")
        return 0 if passed == total else 1
    finally:
        if tmp_obj is not None:
            tmp_obj.cleanup()


if __name__ == "__main__":
    sys.exit(main())

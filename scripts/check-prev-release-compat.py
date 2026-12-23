#!/usr/bin/env python3
"""Verify that the previous released Packer binary (v0.2.5) extracts archives
created by the current Packer build bit-exactly.

Modes:
  1. Real check:
       python3 scripts/check-prev-release-compat.py \\
           (--package dist/packer-X.Y.Z-linux-x64-static.tar.gz | --packer path/to/packer) \\
           [--prev-package path/to/prev.tar.gz | --prev-cache path/to/cached.tar.gz]

  2. Self-test (offline, no network required):
       python3 scripts/check-prev-release-compat.py --self-test
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
from typing import Callable


PREV_VERSION = "0.2.5"
PREV_URL = (
    "https://github.com/mkduncan/Packer/releases/download/v0.2.5/"
    "packer-0.2.5-linux-x64-static.tar.gz"
)
PREV_SHA256 = "5d0710da97f33a8297c3d517d207d2558cc463e7e390048dd7c7b8f218921b08"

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


def download_prev_tarball(dest: pathlib.Path, url: str = PREV_URL, expected_sha256: str = PREV_SHA256) -> pathlib.Path:
    if dest.is_file() and sha256_file(dest) == expected_sha256.lower():
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    last_err: Exception | None = None
    for attempt in range(1, 4):
        try:
            tmp = dest.with_name(dest.name + ".tmp")
            with urllib.request.urlopen(url, timeout=60) as resp, tmp.open("wb") as out:
                shutil.copyfileobj(resp, out)
            actual = sha256_file(tmp)
            if actual != expected_sha256.lower():
                tmp.unlink(missing_ok=True)
                raise RuntimeError(
                    f"SHA-256 mismatch for {url}: expected {expected_sha256.lower()}, got {actual}"
                )
            tmp.replace(dest)
            return dest
        except Exception as exc:
            last_err = exc
            if attempt < 3:
                time.sleep(2 * attempt)
    raise RuntimeError(f"failed to download {url} after 3 attempts: {last_err}")


def build_corpus(root: pathlib.Path) -> pathlib.Path:
    corpus = root / "compat-corpus"
    if corpus.exists():
        shutil.rmtree(corpus)
    corpus.mkdir(parents=True)

    rng = random.Random(20261223)

    # Two parallel release trees sharing files with small edits (solid blocks,
    # lane ordering, deduplication, and dictionaries).
    for rel_name, patch in (("rel-1.0", "v1"), ("rel-2.0", "v2")):
        for idx in range(6):
            p = corpus / rel_name / "src" / f"mod_{idx:02d}.cpp"
            p.parent.mkdir(parents=True, exist_ok=True)
            lines = [
                f"// module {idx} shared header line {k:04d} abcdefghijklmnopqrstuvwxyz\n"
                for k in range(1200)
            ]
            lines[10 + idx] = f"// release tag: {patch} module {idx}\n"
            p.write_text("".join(lines), encoding="utf-8", newline="\n")

    # Valid gzip file exercising deflate-rebuild.
    gz_src = "".join(
        f"gzip payload line {i:05d} 0123456789 repeating text block\n" for i in range(4000)
    ).encode("utf-8")
    (corpus / "data.log.gz").write_bytes(gzip.compress(gz_src, compresslevel=6, mtime=0))

    # Structured log text.
    logs = "".join(
        f"2026-12-23T12:{i % 60:02d}:{i % 60:02d}Z INFO worker={i % 8} status=ok req={i:06d}\n"
        for i in range(5000)
    )
    (corpus / "events.log").write_text(logs, encoding="utf-8", newline="\n")

    # Repetitive binary, pseudo-random bytes, and empty file.
    (corpus / "pattern.bin").write_bytes(bytes((i * 17 + (i >> 8)) & 0xFF for i in range(256 * 1024)))
    (corpus / "noise.bin").write_bytes(rng.randbytes(192 * 1024))
    (corpus / "empty.bin").write_bytes(b"")

    # 25 small files across subdirectories (exercises SmallFilePool paths too).
    for i in range(25):
        p = corpus / "small" / f"d{i // 5:02d}" / f"f{i:02d}.txt"
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(f"small-file-{i:02d}-" + ("x" * (64 + i * 7)) + "\n", encoding="utf-8", newline="\n")

    return corpus


def collect_tree(root: pathlib.Path) -> dict[str, tuple[int, str]]:
    out: dict[str, tuple[int, str]] = {}
    if not root.is_dir():
        return out
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            out[rel] = (p.stat().st_size, sha256_file(p))
    return out


def compare_trees(src: pathlib.Path, dst: pathlib.Path) -> tuple[bool, str]:
    leftovers = sorted(p.name for p in dst.rglob("*.packer-tmp*") if p.is_file())
    if leftovers:
        return False, f"leftover temporary file(s): {', '.join(leftovers)}"
    src_map = collect_tree(src)
    dst_map = collect_tree(dst)
    if src_map == dst_map:
        return True, f"{len(src_map)} files match byte-for-byte"
    missing = sorted(set(src_map) - set(dst_map))
    extra = sorted(set(dst_map) - set(src_map))
    mismatched = sorted(k for k in (set(src_map) & set(dst_map)) if src_map[k] != dst_map[k])
    parts = []
    if missing:
        parts.append(f"missing={missing[:5]}")
    if extra:
        parts.append(f"extra={extra[:5]}")
    if mismatched:
        parts.append(f"mismatched={mismatched[:5]}")
    return False, "; ".join(parts)


def default_runner(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")


def check_compat(
    new_packer: pathlib.Path,
    prev_packer: pathlib.Path,
    work: pathlib.Path,
    run_cmd: Runner = default_runner,
    expected_prev_version: str = PREV_VERSION,
) -> tuple[bool, str]:
    vr = run_cmd([str(prev_packer), "version"])
    if vr.returncode != 0:
        return False, f"prev packer version exited {vr.returncode}: {(vr.stderr or vr.stdout).strip()}"
    ver_out = (vr.stdout or "") + (vr.stderr or "")
    if expected_prev_version not in ver_out:
        return False, f"prev packer version {ver_out.strip()!r} does not contain {expected_prev_version!r}"

    corpus = build_corpus(work)
    cases = [
        ("balanced", ["--profile", "Balanced", "--deterministic", "--quiet"]),
        ("maximum", ["--profile", "Maximum", "--deterministic", "--quiet"]),
        ("ordered", ["--profile", "Balanced", "--set", "solid.block_mib=1", "--deterministic", "--quiet"]),
    ]
    summaries: list[str] = []
    for name, create_args in cases:
        arc = work / f"{name}.pkra"
        out_dir = work / f"out-{name}"
        if arc.exists():
            arc.unlink()
        if out_dir.exists():
            shutil.rmtree(out_dir)
        out_dir.mkdir(parents=True)

        cr = run_cmd([str(new_packer), "create", str(arc), str(corpus), *create_args])
        if cr.returncode != 0:
            detail = ((cr.stdout or "") + "\n" + (cr.stderr or "")).strip()[-500:]
            return False, f"{name}: new create exited {cr.returncode}: {detail}"

        vr_arc = run_cmd([str(prev_packer), "verify", str(arc), "--quiet"])
        if vr_arc.returncode != 0:
            detail = ((vr_arc.stdout or "") + "\n" + (vr_arc.stderr or "")).strip()[-500:]
            return False, f"{name}: v{expected_prev_version} verify exited {vr_arc.returncode}: {detail}"

        er = run_cmd([str(prev_packer), "extract", str(arc), "--output", str(out_dir), "--quiet"])
        if er.returncode != 0:
            detail = ((er.stdout or "") + "\n" + (er.stderr or "")).strip()[-500:]
            return False, f"{name}: v{expected_prev_version} extract exited {er.returncode}: {detail}"

        extracted_root = out_dir / corpus.name
        ok, msg = compare_trees(corpus, extracted_root)
        if not ok:
            return False, f"{name}: extracted tree mismatch: {msg}"
        summaries.append(f"{name}=PASS ({msg})")

    return True, "; ".join(summaries)


def verify_prev_tarball_sha256(path: pathlib.Path, expected_sha256: str = PREV_SHA256) -> tuple[bool, str]:
    actual = sha256_file(path)
    if actual != expected_sha256.lower():
        return False, f"SHA-256 mismatch for {path.name}: expected {expected_sha256.lower()}, got {actual}"
    return True, actual


def self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="packer-compat-st-") as td:
        tmp = pathlib.Path(td)

        # Build a tiny fake tarball for SHA-256 gate check.
        fake_pkg = tmp / "prev.tar.gz"
        fake_pkg.write_bytes(b"deterministic-fake-tarball")
        good_sha = sha256_file(fake_pkg)
        ok, _ = verify_prev_tarball_sha256(fake_pkg, good_sha)
        if not ok:
            print("SELF-TEST FAIL: valid SHA-256 rejected", file=sys.stderr)
            return 1
        bad_ok, _ = verify_prev_tarball_sha256(fake_pkg, "0" * 64)
        if bad_ok:
            print("SELF-TEST FAIL: corrupted prev tarball SHA-256 accepted", file=sys.stderr)
            return 1

        def make_runner(
            ver_text: str = f"packer {PREV_VERSION}",
            create_rc: int = 0,
            verify_rc: int = 0,
            extract_rc: int = 0,
            mutate: Callable[[pathlib.Path], None] | None = None,
        ) -> Runner:
            def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
                op = cmd[1]
                if op == "version":
                    return subprocess.CompletedProcess(cmd, 0, ver_text, "")
                if op == "create":
                    if create_rc == 0:
                        pathlib.Path(cmd[2]).write_bytes(b"PKRA-FAKE")
                    return subprocess.CompletedProcess(cmd, create_rc, "", "create fail" if create_rc else "")
                if op == "verify":
                    return subprocess.CompletedProcess(cmd, verify_rc, "", "verify fail" if verify_rc else "")
                if op == "extract":
                    if extract_rc == 0:
                        out_dir = pathlib.Path(cmd[cmd.index("--output") + 1])
                        src_corpus = tmp / "work" / "compat-corpus"
                        shutil.copytree(src_corpus, out_dir / src_corpus.name)
                        if mutate is not None:
                            mutate(out_dir / src_corpus.name)
                    return subprocess.CompletedProcess(cmd, extract_rc, "", "extract fail" if extract_rc else "")
                return subprocess.CompletedProcess(cmd, 1, "", f"unexpected op {op}")
            return run

        def reset_work() -> pathlib.Path:
            w = tmp / "work"
            if w.exists():
                shutil.rmtree(w)
            w.mkdir()
            return w

        ok, msg = check_compat(tmp / "new", tmp / "prev", reset_work(), make_runner())
        if not ok:
            print(f"SELF-TEST FAIL: good case rejected: {msg}", file=sys.stderr)
            return 1

        def flip_byte(root: pathlib.Path) -> None:
            p = root / "pattern.bin"
            b = bytearray(p.read_bytes())
            b[0] ^= 0xFF
            p.write_bytes(bytes(b))

        def drop_file(root: pathlib.Path) -> None:
            (root / "empty.bin").unlink()

        def add_extra(root: pathlib.Path) -> None:
            (root / "unexpected.txt").write_text("oops", encoding="utf-8")

        neg_cases = [
            ("wrong_prev_version", make_runner(ver_text="packer 0.2.4")),
            ("create_nonzero", make_runner(create_rc=2)),
            ("verify_nonzero", make_runner(verify_rc=4)),
            ("extract_nonzero", make_runner(extract_rc=4)),
            ("corrupted_extracted_byte", make_runner(mutate=flip_byte)),
            ("missing_extracted_file", make_runner(mutate=drop_file)),
            ("extra_extracted_file", make_runner(mutate=add_extra)),
        ]
        for label, runner in neg_cases:
            got_ok, _ = check_compat(tmp / "new", tmp / "prev", reset_work(), runner)
            if got_ok:
                print(f"SELF-TEST FAIL: negative case {label} unexpectedly passed", file=sys.stderr)
                return 1

    print("check-prev-release-compat self-test PASSED (1 passing + 8 failing cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--package", type=pathlib.Path)
    ap.add_argument("--packer", type=pathlib.Path)
    ap.add_argument("--prev-package", type=pathlib.Path)
    ap.add_argument("--prev-cache", type=pathlib.Path)
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or (not args.package and not args.packer):
            return rc

    if bool(args.package) == bool(args.packer):
        ap.error("pass exactly one of --package or --packer (or --self-test)")

    with tempfile.TemporaryDirectory(prefix="packer-prev-compat-") as td:
        work = pathlib.Path(td)
        if args.package:
            pkg = args.package.resolve()
            verify_sidecar_sha256(pkg)
            new_bin = unpack_packer_from_tarball(pkg, work / "new-pkg")
        else:
            new_bin = args.packer.resolve()

        if args.prev_package:
            prev_pkg = args.prev_package.resolve()
            ok, msg = verify_prev_tarball_sha256(prev_pkg)
            if not ok:
                print(f"FAIL: {msg}", file=sys.stderr)
                return 1
        elif args.prev_cache:
            prev_pkg = download_prev_tarball(args.prev_cache.resolve())
        else:
            prev_pkg = download_prev_tarball(work / f"packer-{PREV_VERSION}-linux-x64-static.tar.gz")

        prev_bin = unpack_packer_from_tarball(prev_pkg, work / "prev-pkg")
        ok, msg = check_compat(new_bin, prev_bin, work / "run")
        if not ok:
            print(f"PREV-RELEASE COMPAT FAIL: {msg}", file=sys.stderr)
            return 1
        print(f"PREV-RELEASE COMPAT PASS (v{PREV_VERSION} extracts current): {msg}")
        return 0


if __name__ == "__main__":
    sys.exit(main())

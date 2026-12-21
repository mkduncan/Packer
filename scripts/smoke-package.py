#!/usr/bin/env python3
"""Smoke-test a packaged Packer release archive the way a user runs it.

Steps:
  1. Verify sidecar <archive>.sha256 (when present) and extract the archive into
     a clean directory, checking the expected package files.
  2. Run the packaged `packer` CLI from an unrelated working directory:
     version, create, verify, extract, and byte-for-byte compare of a 6-file
     deterministic fixture within `--timeout` seconds.
  3. With `--expect-gui`, launch the packaged `packer-gui` with ZERO CLI
     arguments (no --config-dir, no --smoke-test), wait up to `--timeout`
     seconds for BOTH a visible OS window ("Packer") AND the portable diagnostic
     log (`config/logs/packer-gui.log`) showing a non-offscreen video driver,
     close it cleanly (WM_CLOSE on Windows, SIGTERM on Linux), expect exit 0,
     and assert `config/gui-layout.ini` contains `[Window]`.
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import pathlib
import random
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile

EXPECTED_COMMON_FILES = (
    "portable.txt",
    "LICENSE",
    "THIRD_PARTY_NOTICES.txt",
    "sbom.spdx.json",
    "USER-MANUAL.md",
    "README.md",
    "CHANGELOG.md",
)

EXPECTED_FIXTURE_COUNT = 6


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
    if len(parts) < 1 or not re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
        raise RuntimeError(f"invalid SHA-256 sidecar {sidecar}: {text!r}")
    expected = parts[0].lower()
    actual = sha256_file(archive)
    if actual != expected:
        raise RuntimeError(f"archive SHA-256 mismatch for {archive.name}: expected {expected}, got {actual}")
    print(f"[smoke] verified sidecar {sidecar.name}: {actual}", flush=True)


def extract_archive(archive: pathlib.Path, dest: pathlib.Path) -> pathlib.Path:
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    name_low = archive.name.lower()
    if name_low.endswith(".zip"):
        with zipfile.ZipFile(archive, "r") as zf:
            for info in zf.infolist():
                target = dest / info.filename
                zf.extract(info, dest)
                if os.name != "nt":
                    mode = (info.external_attr >> 16) & 0o7777
                    if mode and target.exists() and not target.is_symlink():
                        os.chmod(target, mode)
    elif name_low.endswith(".tar.gz") or name_low.endswith(".tgz"):
        with tarfile.open(archive, "r:gz") as tf:
            if hasattr(tarfile, "data_filter"):
                tf.extractall(dest, filter="data")
            else:
                tf.extractall(dest)
    else:
        raise RuntimeError(f"unsupported archive format: {archive}")
    entries = [p for p in dest.iterdir() if p.is_dir()]
    if len(entries) != 1:
        raise RuntimeError(f"expected exactly 1 top-level directory in {archive.name}, got {[e.name for e in entries]}")
    return entries[0]


def write_fixture(root: pathlib.Path) -> dict[str, bytes]:
    rng = random.Random(0x5041434B)
    files: dict[str, bytes] = {
        "hello.txt": "Packer packaged release smoke test.\nUTF-8 line: café — résumé.\n".encode("utf-8"),
        "empty.bin": b"",
        "nested/data.json": json.dumps({"tool": "packer", "items": list(range(50))}, indent=2).encode("utf-8"),
        "nested/deep/repeat.txt": (b"0123456789abcdef_packer_smoke_line\n" * 2048),
        "nested/deep/mixed.bin": (b"PKSM" * 16384) + bytes(rng.getrandbits(8) for _ in range(65536)),
        "small.cfg": b"mode=smoke\nverify=true\n",
    }
    assert len(files) == EXPECTED_FIXTURE_COUNT
    for rel, content in files.items():
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(content)
    return files


def list_tree_files(root: pathlib.Path) -> list[str]:
    if not root.is_dir():
        raise RuntimeError(f"directory does not exist: {root}")
    out: list[str] = []
    for p in root.rglob("*"):
        if p.is_file():
            out.append(p.relative_to(root).as_posix())
    out.sort()
    return out


def compare_trees(src: pathlib.Path, dst: pathlib.Path, expected_count: int) -> None:
    src_files = list_tree_files(src)
    dst_files = list_tree_files(dst)
    if len(src_files) != expected_count:
        raise RuntimeError(f"expected {expected_count} source files, found {len(src_files)}: {src_files}")
    if src_files != dst_files:
        raise RuntimeError(f"extracted file list differs:\n  src={src_files}\n  dst={dst_files}")
    for rel in src_files:
        a = (src / rel).read_bytes()
        b = (dst / rel).read_bytes()
        if a != b:
            raise RuntimeError(f"byte mismatch in {rel}: src={len(a)} B, dst={len(b)} B")


def run_cli_smoke(pkg_dir: pathlib.Path, version: str, timeout_s: float, work: pathlib.Path) -> None:
    exe = "packer.exe" if sys.platform == "win32" else "packer"
    cli_bin = pkg_dir / exe
    if not cli_bin.is_file():
        raise RuntimeError(f"packaged CLI binary missing: {cli_bin}")
    if os.name != "nt" and not os.access(cli_bin, os.X_OK):
        raise RuntimeError(f"packaged CLI binary is not executable: {cli_bin}")

    cwd = work / "cwd"
    in_dir = work / "in"
    out_dir = work / "out"
    arc = work / "smoke.pkra"
    cwd.mkdir(parents=True, exist_ok=True)
    write_fixture(in_dir)

    t0 = time.monotonic()
    deadline = t0 + timeout_s

    def run_step(args: list[str]) -> subprocess.CompletedProcess[str]:
        rem = deadline - time.monotonic()
        if rem <= 0:
            raise RuntimeError(f"packaged CLI smoke exceeded {timeout_s:.1f}s timeout before {args}")
        res = subprocess.run(
            args,
            cwd=str(cwd),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=rem,
            check=False,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"command failed (exit {res.returncode}): {args}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
            )
        return res

    vr = run_step([str(cli_bin), "version"])
    if version not in vr.stdout:
        raise RuntimeError(f"packaged CLI version output {vr.stdout!r} does not contain {version!r}")

    run_step([str(cli_bin), "create", str(arc), str(in_dir), "--profile", "Balanced", "--quiet"])
    if not arc.is_file() or arc.stat().st_size == 0:
        raise RuntimeError(f"packaged CLI did not create a non-empty archive at {arc}")

    run_step([str(cli_bin), "verify", str(arc), "--quiet"])
    run_step([str(cli_bin), "extract", str(arc), "--output", str(out_dir), "--quiet"])
    compare_trees(in_dir, out_dir / in_dir.name, EXPECTED_FIXTURE_COUNT)

    elapsed = time.monotonic() - t0
    if elapsed > timeout_s:
        raise RuntimeError(f"packaged CLI smoke took {elapsed:.2f}s (> {timeout_s:.1f}s limit)")
    print(
        f"[smoke] CLI PASS: {EXPECTED_FIXTURE_COUNT}/{EXPECTED_FIXTURE_COUNT} files byte-identical, "
        f"archive={arc.stat().st_size} B, elapsed={elapsed:.2f}s (limit {timeout_s:.0f}s)",
        flush=True,
    )


def find_windows_gui_window(pid: int) -> tuple[int, str, int, int] | None:
    user32 = ctypes.windll.user32
    WNDENUMPROC = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
    found: list[tuple[int, str, int, int]] = []

    class RECT(ctypes.Structure):
        _fields_ = [("left", ctypes.c_long), ("top", ctypes.c_long), ("right", ctypes.c_long), ("bottom", ctypes.c_long)]

    def cb(hwnd: int, _lparam: int) -> bool:
        owner = ctypes.c_ulong(0)
        user32.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(owner))
        if owner.value != pid:
            return True
        if not user32.IsWindowVisible(ctypes.c_void_p(hwnd)):
            return True
        length = user32.GetWindowTextLengthW(ctypes.c_void_p(hwnd))
        if length <= 0:
            return True
        buf = ctypes.create_unicode_buffer(length + 1)
        user32.GetWindowTextW(ctypes.c_void_p(hwnd), buf, length + 1)
        title = buf.value
        if "Packer" not in title:
            return True
        rect = RECT()
        if user32.GetClientRect(ctypes.c_void_p(hwnd), ctypes.byref(rect)):
            w = rect.right - rect.left
            h = rect.bottom - rect.top
            if w > 0 and h > 0:
                found.append((hwnd, title, w, h))
                return False
        return True

    user32.EnumWindows(WNDENUMPROC(cb), 0)
    return found[0] if found else None


def find_x11_gui_window() -> tuple[str, str, int, int] | None:
    res = subprocess.run(
        ["xwininfo", "-root", "-tree"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=5,
        check=False,
    )
    if res.returncode != 0:
        return None
    for line in res.stdout.splitlines():
        m = re.search(r'(0x[0-9a-fA-F]+)\s+"([^"]*Packer[^"]*)":.*?(\d+)x(\d+)', line)
        if not m:
            continue
        wid, title, ws, hs = m.group(1), m.group(2), int(m.group(3)), int(m.group(4))
        if ws <= 0 or hs <= 0:
            continue
        info = subprocess.run(
            ["xwininfo", "-id", wid],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=5,
            check=False,
        )
        if info.returncode == 0 and "Map State: IsViewable" in info.stdout:
            return (wid, title, ws, hs)
    return None


def check_gui_log(log_path: pathlib.Path, version: str) -> str | None:
    if not log_path.is_file():
        return None
    text = log_path.read_text(encoding="utf-8", errors="replace")
    started_needle = f"Packer {version} started; configuration in "
    if started_needle not in text:
        return None
    driver_prefix = f"Packer {version} - "
    for line in text.splitlines():
        if driver_prefix in line and "renderer " in line:
            if " - offscreen," in line:
                raise RuntimeError(f"packaged GUI unexpectedly used offscreen video driver: {line}")
            return line.strip()
    return None


def run_gui_smoke(pkg_dir: pathlib.Path, version: str, timeout_s: float, work: pathlib.Path) -> None:
    exe = "packer-gui.exe" if sys.platform == "win32" else "packer-gui"
    gui_bin = pkg_dir / exe
    if not gui_bin.is_file():
        raise RuntimeError(f"packaged GUI binary missing: {gui_bin}")
    if os.name != "nt" and not os.access(gui_bin, os.X_OK):
        raise RuntimeError(f"packaged GUI binary is not executable: {gui_bin}")

    if sys.platform != "win32" and not os.environ.get("DISPLAY"):
        raise RuntimeError("DISPLAY is not set; Linux GUI smoke test must run under Xvfb")

    cfg_dir = pkg_dir / "config"
    if cfg_dir.exists():
        shutil.rmtree(cfg_dir)

    cwd = work / "cwd"
    cwd.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.pop("SDL_VIDEO_DRIVER", None)
    if sys.platform != "win32":
        env.pop("WAYLAND_DISPLAY", None)

    log_path = cfg_dir / "logs" / "packer-gui.log"
    layout_path = cfg_dir / "gui-layout.ini"

    t0 = time.monotonic()
    deadline = t0 + timeout_s
    # Launch with ZERO CLI arguments (no --config-dir, no --smoke-test).
    proc = subprocess.Popen(
        [str(gui_bin)],
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    driver_line: str | None = None
    win_info: tuple[object, str, int, int] | None = None
    try:
        while time.monotonic() < deadline:
            rc = proc.poll()
            if rc is not None:
                out, err = proc.communicate(timeout=2)
                log_tail = log_path.read_text(encoding="utf-8", errors="replace")[-1000:] if log_path.is_file() else "(none)"
                raise RuntimeError(
                    f"packaged GUI exited prematurely with code {rc}\nSTDOUT:\n{out}\nSTDERR:\n{err}\nLOG:\n{log_tail}"
                )
            if driver_line is None:
                driver_line = check_gui_log(log_path, version)
            if win_info is None:
                if sys.platform == "win32":
                    win_info = find_windows_gui_window(proc.pid)
                else:
                    win_info = find_x11_gui_window()
            if driver_line is not None and win_info is not None:
                break
            time.sleep(0.25)

        if driver_line is None or win_info is None:
            log_tail = log_path.read_text(encoding="utf-8", errors="replace")[-1000:] if log_path.is_file() else "(none)"
            raise RuntimeError(
                f"packaged GUI did not reach usable state within {timeout_s:.1f}s "
                f"(driver_line={driver_line!r}, window={win_info!r})\nLOG:\n{log_tail}"
            )

        # Let at least one frame render cleanly, then request graceful close.
        time.sleep(0.5)
        if sys.platform == "win32":
            hwnd = int(win_info[0])  # type: ignore[arg-type]
            ctypes.windll.user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0010, 0, 0)  # WM_CLOSE
        else:
            proc.terminate()  # SIGTERM -> SDL_EVENT_QUIT -> save_layout() -> exit 0

        rem = max(1.0, deadline - time.monotonic())
        rc = proc.wait(timeout=rem)
        out, err = proc.communicate(timeout=2)
        if rc != 0:
            raise RuntimeError(f"packaged GUI exited {rc} after close request\nSTDOUT:\n{out}\nSTDERR:\n{err}")
    finally:
        if proc.poll() is None:
            proc.kill()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass

    if not layout_path.is_file():
        raise RuntimeError(f"packaged GUI did not save portable layout file: {layout_path}")
    layout_text = layout_path.read_text(encoding="utf-8", errors="replace")
    if "[Window]" not in layout_text:
        raise RuntimeError(f"portable layout file {layout_path} has no [Window] section")

    elapsed = time.monotonic() - t0
    if elapsed > timeout_s:
        raise RuntimeError(f"packaged GUI smoke took {elapsed:.2f}s (> {timeout_s:.1f}s limit)")
    print(
        f"[smoke] GUI PASS: window={win_info[1]!r} {win_info[2]}x{win_info[3]} "
        f"({win_info[0]}), driver={driver_line!r}, layout={layout_path.stat().st_size} B, "
        f"elapsed={elapsed:.2f}s (limit {timeout_s:.0f}s)",
        flush=True,
    )


def smoke_package(archive: pathlib.Path, version: str, expect_gui: bool, timeout_s: float, work: pathlib.Path) -> None:
    if not archive.is_file():
        raise RuntimeError(f"package archive not found: {archive}")
    verify_sidecar_sha256(archive)
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)
    pkg_dir = extract_archive(archive, work / "unpacked")
    for rel in EXPECTED_COMMON_FILES:
        if not (pkg_dir / rel).is_file():
            raise RuntimeError(f"package {archive.name} is missing {rel}")
    run_cli_smoke(pkg_dir, version, timeout_s, work)
    if expect_gui:
        run_gui_smoke(pkg_dir, version, timeout_s, work)


def _make_mock_archive(dst_dir: pathlib.Path, fmt: str, include_cli: bool, include_gui: bool) -> pathlib.Path:
    stage = dst_dir / "packer-0.0.0-test-x64"
    stage.mkdir(parents=True, exist_ok=True)
    for rel in EXPECTED_COMMON_FILES:
        (stage / rel).write_text(f"mock {rel}\n", encoding="utf-8")
    cli_name = "packer.exe" if sys.platform == "win32" else "packer"
    gui_name = "packer-gui.exe" if sys.platform == "win32" else "packer-gui"
    if include_cli:
        p = stage / cli_name
        p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        if os.name != "nt":
            os.chmod(p, stat.S_IRWXU | stat.S_IRGRP | stat.S_IXGRP)
    if include_gui:
        p = stage / gui_name
        p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        if os.name != "nt":
            os.chmod(p, stat.S_IRWXU | stat.S_IRGRP | stat.S_IXGRP)

    if fmt == "zip":
        arc = dst_dir / "packer-0.0.0-test-x64.zip"
        with zipfile.ZipFile(arc, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for item in sorted(stage.rglob("*")):
                if item.is_file():
                    zf.write(item, item.relative_to(dst_dir).as_posix())
    else:
        arc = dst_dir / "packer-0.0.0-test-x64.tar.gz"
        with tarfile.open(arc, "w:gz") as tf:
            for item in sorted(stage.rglob("*")):
                if item.is_file():
                    tf.add(item, arcname=item.relative_to(dst_dir).as_posix())
    sidecar = arc.with_name(arc.name + ".sha256")
    sidecar.write_text(f"{sha256_file(arc)}  {arc.name}\n", encoding="utf-8")
    return arc


def run_self_test() -> int:
    def expect_fail(label: str, fn) -> None:
        try:
            fn()
        except Exception as exc:
            print(f"[self-test] PASS (rejected as expected) {label}: {exc}", flush=True)
            return
        raise RuntimeError(f"[self-test] FAIL: {label} unexpectedly passed")

    with tempfile.TemporaryDirectory(prefix="packer-smoke-selftest-") as td:
        root = pathlib.Path(td)

        # 1. Valid fixture compare passes; 1-byte flip fails; missing file fails.
        fa = root / "a"
        fb = root / "b"
        write_fixture(fa)
        shutil.copytree(fa, fb)
        compare_trees(fa, fb, EXPECTED_FIXTURE_COUNT)
        expect_fail("wrong_count", lambda: compare_trees(fa, fb, EXPECTED_FIXTURE_COUNT + 1))
        (fb / "hello.txt").write_bytes((fb / "hello.txt").read_bytes() + b"x")
        expect_fail("byte_mismatch", lambda: compare_trees(fa, fb, EXPECTED_FIXTURE_COUNT))
        (fb / "small.cfg").unlink()
        expect_fail("missing_file", lambda: compare_trees(fa, fb, EXPECTED_FIXTURE_COUNT))

        # 2. Mismatched SHA-256 sidecar fails (zip).
        z_bad_sha = _make_mock_archive(root / "bad-sha", "zip", True, True)
        (z_bad_sha.with_name(z_bad_sha.name + ".sha256")).write_text("0" * 64 + f"  {z_bad_sha.name}\n", encoding="utf-8")
        expect_fail("bad_sidecar_sha256", lambda: verify_sidecar_sha256(z_bad_sha))

        # 3. Missing CLI binary fails (zip & tar.gz).
        z_no_cli = _make_mock_archive(root / "zip-no-cli", "zip", False, True)
        pkg_no_cli = extract_archive(z_no_cli, root / "u-zip-no-cli")
        expect_fail("zip_missing_cli", lambda: run_cli_smoke(pkg_no_cli, "0.0.0", 5.0, root / "w1"))

        t_no_cli = _make_mock_archive(root / "tar-no-cli", "tar.gz", False, True)
        pkg_t_no_cli = extract_archive(t_no_cli, root / "u-tar-no-cli")
        expect_fail("tar_missing_cli", lambda: run_cli_smoke(pkg_t_no_cli, "0.0.0", 5.0, root / "w2"))

        # 4. Missing GUI binary fails (zip & tar.gz).
        z_no_gui = _make_mock_archive(root / "zip-no-gui", "zip", True, False)
        pkg_no_gui = extract_archive(z_no_gui, root / "u-zip-no-gui")
        expect_fail("zip_missing_gui", lambda: run_gui_smoke(pkg_no_gui, "0.0.0", 5.0, root / "w3"))

        t_no_gui = _make_mock_archive(root / "tar-no-gui", "tar.gz", True, False)
        pkg_t_no_gui = extract_archive(t_no_gui, root / "u-tar-no-gui")
        expect_fail("tar_missing_gui", lambda: run_gui_smoke(pkg_t_no_gui, "0.0.0", 5.0, root / "w4"))

        # 5. Offscreen video driver in diagnostic log is rejected.
        bad_log = root / "bad-gui.log"
        bad_log.write_text(
            "2026-12-21T00:00:00.000Z INFO    Packer 0.0.0 started; configuration in /tmp/cfg\n"
            "2026-12-21T00:00:00.010Z INFO    Packer 0.0.0 - offscreen, renderer software\n",
            encoding="utf-8",
        )
        expect_fail("offscreen_driver_rejected", lambda: check_gui_log(bad_log, "0.0.0"))

        good_log = root / "good-gui.log"
        good_log.write_text(
            "2026-12-21T00:00:00.000Z INFO    Packer 0.0.0 started; configuration in /tmp/cfg\n"
            "2026-12-21T00:00:00.010Z INFO    Packer 0.0.0 - x11, renderer software\n",
            encoding="utf-8",
        )
        got = check_gui_log(good_log, "0.0.0")
        assert got and "x11" in got, f"expected driver line, got {got!r}"

    print("smoke-package self-test PASSED (1 passing + 9 failing cases).", flush=True)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Smoke-test a packaged Packer release archive")
    ap.add_argument("--archive", type=pathlib.Path)
    ap.add_argument("--version", default="")
    ap.add_argument("--expect-gui", action="store_true")
    ap.add_argument("--timeout", type=float, default=60.0)
    ap.add_argument("--work", type=pathlib.Path)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.archive or not args.version or not args.work:
        ap.error("--archive, --version, and --work are required unless --self-test is passed")
    if args.timeout <= 0:
        ap.error("--timeout must be > 0")

    smoke_package(args.archive.resolve(), args.version, args.expect_gui, args.timeout, args.work.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

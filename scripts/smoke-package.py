#!/usr/bin/env python3
"""Smoke-test a packaged Packer release archive the way a user runs it.

Steps:
  1. Verify sidecar <archive>.sha256 (when present) and extract the archive into
     a clean directory, checking the expected package files.
  2. Run the packaged `packer` CLI from an unrelated working directory:
     version, create, verify, extract, and byte-for-byte compare of a 6-file
     deterministic fixture within `--timeout` seconds. Then damage one block of
     an archive of several blocks: `verify` must refuse it, and `salvage` must
     restore every other file and name the lost ones. Then damage as many sectors
     of an archive with a recovery record as it can repair: `verify` must refuse
     it, and `repair` must write the archive as it was.
  3. With `--expect-gui`, drive the packaged `packer-gui` with real input
     (no `--config-dir`, no `--smoke-test`, no `SDL_VIDEO_DRIVER`):
       a. Launch `packer-gui <fixture-dir>`, wait for a visible OS window
          ("Packer") and non-offscreen driver log line, press `F6` to create
          `<fixture-dir>.pkra`, wait for the create job to succeed in
          `config/jobs/history.json`, capture `gui-create-finished.png`,
          close cleanly (`WM_CLOSE` on Windows, `SIGTERM` on Linux), expect
          exit 0, and assert `config/gui-layout.ini` contains `[Window]`.
       b. Stage a copy of the created archive, launch `packer-gui <staged-arc>`,
          wait for the window and opened log line, press `F7` to extract all
          files, wait for the extract job to succeed in history, capture
          `gui-extract-finished.png`, close cleanly, and verify all 6 of 6
          extracted files match byte-for-byte.
     Then run the program's own `--smoke-test`, without a window: among other
     things it damages an archive with a recovery record and repairs it, and the
     result must be the archive byte for byte.
  4. On macOS, check that the CLI is an ARM64 program for the documented macOS
     version with a valid signature, and install the package with the commands
     of its own README, from an archive marked the way a browser marks it.
  5. With `--exchange-out DIR`, also archive the fixture and the folders of
     `--exchange-data` at Balanced and Maximum, and leave the archives with a
     list of every file's SHA-256 and BLAKE3 in DIR.

`--exchange-in DIR` replaces steps 2 to 5: the packaged CLI verifies and
extracts the archives another platform left in DIR, every file's SHA-256 and
BLAKE3 must be those of the list, and an archive created here from the
extracted files must record the same BLAKE3 for each of them.
"""
from __future__ import annotations

import argparse
import copy
import ctypes
import hashlib
import json
import os
import pathlib
import random
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
import zlib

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
EXCHANGE_PROFILES = ("Balanced", "Maximum")
EXCHANGE_LIST = "exchange.json"
MACOS_MIN_VERSION = "14.0"
BLOCK_HEADER_SIZE = 48  # docs/format/format-v1.md, "Block"
SECTOR_SIZE = 4096  # docs/format/format-v1.md, "Recovery record"
GUI_SMOKE_TEST_TIMEOUT_S = 300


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


def packaged_cli(pkg_dir: pathlib.Path) -> pathlib.Path:
    cli_bin = pkg_dir / ("packer.exe" if sys.platform == "win32" else "packer")
    if not cli_bin.is_file():
        raise RuntimeError(f"packaged CLI binary missing: {cli_bin}")
    if os.name != "nt" and not os.access(cli_bin, os.X_OK):
        raise RuntimeError(f"packaged CLI binary is not executable: {cli_bin}")
    return cli_bin


def step_runner(cwd: pathlib.Path, timeout_s: float):
    """Runs commands in `cwd`, all of them together within `timeout_s` seconds."""
    cwd.mkdir(parents=True, exist_ok=True)
    deadline = time.monotonic() + timeout_s

    def run_step(args: list[str], expect: int = 0) -> subprocess.CompletedProcess[str]:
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
        if res.returncode != expect:
            raise RuntimeError(
                f"command ended with {res.returncode} instead of {expect}: {args}\n"
                f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
            )
        return res

    return run_step


def listed_blake3(run_step, cli_bin: pathlib.Path, arc: pathlib.Path) -> dict[str, str]:
    """The BLAKE3 recorded for every file of the archive, below its top folder."""
    entries = json.loads(run_step([str(cli_bin), "list", str(arc), "--json"]).stdout)
    return {e["path"].split("/", 1)[1]: e["blake3"] for e in entries if e["type"] == "file"}


def damage_largest_block(run_step, cli_bin: pathlib.Path, arc: pathlib.Path, damaged: pathlib.Path) -> int:
    """Copies the archive with 16 bytes inverted inside its largest block; returns the block's number."""
    res = run_step([str(cli_bin), "salvage", str(arc), "--dry-run", "--json"])
    blocks = json.loads(res.stdout)["intact_blocks"]
    if len(blocks) < 2:
        raise RuntimeError(f"the salvage check needs an archive of at least 2 blocks, got {len(blocks)}")
    victim = max(blocks, key=lambda b: b["stored_size"])
    data = bytearray(arc.read_bytes())
    middle = victim["offset"] + BLOCK_HEADER_SIZE + victim["stored_size"] // 2
    for i in range(middle, middle + 16):
        data[i] ^= 0xFF
    damaged.write_bytes(data)
    return victim["block_id"]


def check_salvage(report: dict, block: int, in_dir: pathlib.Path, out_dir: pathlib.Path) -> tuple[int, int]:
    """Every fixture file is either restored byte for byte or named as lost with the damaged block."""
    names = list_tree_files(in_dir)
    restored = sorted(f["path"].split("/", 1)[1] for f in report["restored_files"])
    lost = {f["path"].split("/", 1)[1]: f["missing_blocks"] for f in report["lost_files"]}
    if not restored or not lost:
        raise RuntimeError(f"salvage must restore some files and lose some: restored={restored}, lost={lost}")
    if sorted(restored + list(lost)) != names:
        raise RuntimeError(f"salvage does not account for every file: restored={restored}, lost={lost}, all={names}")
    if any(block not in blocks for blocks in lost.values()):
        raise RuntimeError(f"a lost file does not name damaged block {block}: {lost}")
    if list_tree_files(out_dir) != restored:
        raise RuntimeError(f"files on disk differ from the report: {list_tree_files(out_dir)} != {restored}")
    for rel in restored:
        if (in_dir / rel).read_bytes() != (out_dir / rel).read_bytes():
            raise RuntimeError(f"salvage restored {rel} with other bytes")
    return len(restored), len(lost)


def damage_sectors(whole: bytes, count: int) -> bytes:
    """Inverts 16 bytes in each of `count` sectors, wherever they lie: the recovery record is part of the file."""
    data = bytearray(whole)
    for sector in random.Random(2).sample(range(len(data) // SECTOR_SIZE), count):
        at = sector * SECTOR_SIZE + 1000
        data[at:at + 16] = bytes(b ^ 0xFF for b in data[at:at + 16])
    return bytes(data)


def run_cli_smoke(pkg_dir: pathlib.Path, version: str, timeout_s: float, work: pathlib.Path) -> None:
    cli_bin = packaged_cli(pkg_dir)
    in_dir = work / "in"
    out_dir = work / "out"
    arc = work / "smoke.pkra"
    write_fixture(in_dir)
    t0 = time.monotonic()
    run_step = step_runner(work / "cwd", timeout_s)

    vr = run_step([str(cli_bin), "version"])
    if version not in vr.stdout:
        raise RuntimeError(f"packaged CLI version output {vr.stdout!r} does not contain {version!r}")

    run_step([str(cli_bin), "create", str(arc), str(in_dir), "--profile", "Balanced", "--quiet"])
    if not arc.is_file() or arc.stat().st_size == 0:
        raise RuntimeError(f"packaged CLI did not create a non-empty archive at {arc}")

    run_step([str(cli_bin), "verify", str(arc), "--quiet"])
    run_step([str(cli_bin), "extract", str(arc), "--output", str(out_dir), "--quiet"])
    compare_trees(in_dir, out_dir / in_dir.name, EXPECTED_FIXTURE_COUNT)

    # Incremental update via packaged CLI: modify, add, and delete in place, preview, update, and compare every file.
    upd_arc = work / "updated.pkra"
    shutil.copy2(arc, upd_arc)
    upd_before = upd_arc.read_bytes()
    (in_dir / "hello.txt").write_bytes((in_dir / "hello.txt").read_bytes() + b"updated by smoke\n")
    (in_dir / "nested" / "added.txt").write_bytes(b"added by cli smoke\n")
    (in_dir / "small.cfg").unlink()
    dry = json.loads(
        run_step([str(cli_bin), "update", str(upd_arc), str(in_dir), "--dry-run", "--json"]).stdout
    )
    if (dry.get("added"), dry.get("changed"), dry.get("deleted")) != (1, 1, 1):
        raise RuntimeError(f"unexpected packaged CLI update dry-run counts: {dry}")
    if upd_arc.read_bytes() != upd_before:
        raise RuntimeError("packaged CLI update --dry-run modified the archive")
    run_step([str(cli_bin), "update", str(upd_arc), str(in_dir), "--quiet"])
    if upd_arc.read_bytes() == upd_before:
        raise RuntimeError("packaged CLI update left the archive unchanged")
    upd_out = work / "out-updated"
    run_step([str(cli_bin), "verify", str(upd_arc), "--quiet"])
    run_step([str(cli_bin), "extract", str(upd_arc), "--output", str(upd_out), "--quiet"])
    compare_trees(in_dir, upd_out / in_dir.name, EXPECTED_FIXTURE_COUNT)

    # 3 MiB of noise beside the fixture in blocks of 1 MiB: one damaged block leaves files to rescue.
    salvage_dir = work / "salvage"
    write_fixture(salvage_dir)
    (salvage_dir / "noise.bin").write_bytes(random.Random(1).randbytes(3 << 20))
    split = work / "salvage.pkra"
    run_step([str(cli_bin), "create", str(split), str(salvage_dir), "--set", "solid.enabled=false", "--quiet"])
    damaged = work / "damaged.pkra"
    block = damage_largest_block(run_step, cli_bin, split, damaged)
    run_step([str(cli_bin), "verify", str(damaged), "--quiet"], expect=4)
    rescue_dir = work / "rescued"
    report = json.loads(
        run_step([str(cli_bin), "salvage", str(damaged), "--output", str(rescue_dir), "--json"], expect=1).stdout
    )
    restored, lost = check_salvage(report, block, salvage_dir, rescue_dir / salvage_dir.name)

    record = work / "record.pkra"
    run_step([str(cli_bin), "create", str(record), str(salvage_dir), "--recovery", "10%", "--quiet"])
    whole = record.read_bytes()
    budget = json.loads(run_step([str(cli_bin), "repair", str(record), "--dry-run", "--json"]).stdout)["repairable_sectors"]
    if budget < 2:
        raise RuntimeError(f"a record of 10% for {len(whole)} bytes can repair only {budget} sectors")
    record.write_bytes(damage_sectors(whole, budget))
    run_step([str(cli_bin), "verify", str(record), "--quiet"], expect=4)
    repaired = work / "repaired.pkra"
    run_step([str(cli_bin), "repair", str(record), "--output", str(repaired), "--quiet"])
    if repaired.read_bytes() != whole:
        raise RuntimeError(f"the archive with {budget} damaged sectors was not repaired to what it was")

    elapsed = time.monotonic() - t0
    if elapsed > timeout_s:
        raise RuntimeError(f"packaged CLI smoke took {elapsed:.2f}s (> {timeout_s:.1f}s limit)")
    print(
        f"[smoke] CLI PASS: {EXPECTED_FIXTURE_COUNT}/{EXPECTED_FIXTURE_COUNT} files byte-identical, "
        f"archive={arc.stat().st_size} B, elapsed={elapsed:.2f}s (limit {timeout_s:.0f}s)",
        flush=True,
    )
    print(f"[smoke] salvage PASS: with block {block} damaged, {restored} files restored, {lost} named as lost", flush=True)
    print(f"[smoke] repair PASS: {budget} damaged sectors of {len(whole) // SECTOR_SIZE} repaired, archive byte-identical",
          flush=True)
    print(f"[smoke] update PASS: {EXPECTED_FIXTURE_COUNT}/{EXPECTED_FIXTURE_COUNT} files byte-identical, "
          f"archive={upd_arc.stat().st_size} B", flush=True)


def write_exchange(pkg_dir: pathlib.Path, out: pathlib.Path, data_dirs: list[pathlib.Path], timeout_s: float,
                   work: pathlib.Path) -> None:
    cli_bin = packaged_cli(pkg_dir)
    run_step = step_runner(work / "cwd", timeout_s)
    src = work / "exchange"
    write_fixture(src)
    (src / "nested" / "\u00dcbersicht \u65e5\u672c.txt").write_bytes(b"A name outside ASCII.\n")
    for d in data_dirs:
        shutil.copytree(d, src / d.name)
    files = list_tree_files(src)
    out.mkdir(parents=True, exist_ok=True)
    archives = []
    for profile in EXCHANGE_PROFILES:
        arc = out / f"exchange-{profile.lower()}.pkra"
        run_step([str(cli_bin), "create", str(arc), str(src), "--profile", profile, "--quiet"])
        run_step([str(cli_bin), "verify", str(arc), "--quiet"])
        back = work / f"exchange-out-{profile.lower()}"
        run_step([str(cli_bin), "extract", str(arc), "--output", str(back), "--quiet"])
        compare_trees(src, back / src.name, len(files))
        blake3 = listed_blake3(run_step, cli_bin, arc)
        if sorted(blake3) != files:
            raise RuntimeError(f"{arc.name} lists {sorted(blake3)} instead of {files}")
        archives.append({
            "name": arc.name,
            "sha256": sha256_file(arc),
            "files": {rel: {"sha256": sha256_file(src / rel), "blake3": blake3[rel]} for rel in files},
        })
    made_by = run_step([str(cli_bin), "version"]).stdout.strip()
    doc = {"made_by": made_by, "archives": archives}
    (out / EXCHANGE_LIST).write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")
    print(f"[smoke] exchange: {len(archives)} archives of {len(files)} files written by {made_by}", flush=True)


def compare_exchange(want: dict[str, dict[str, str]], got: dict[str, dict[str, str]], what: str) -> None:
    if not want:
        raise RuntimeError("the exchange list names no file")
    if sorted(want) != sorted(got):
        raise RuntimeError(f"{what}: file list differs: {sorted(want)} != {sorted(got)}")
    bad = [f"{rel} {k}" for rel in sorted(want) for k in ("sha256", "blake3") if want[rel][k] != got[rel][k]]
    if bad:
        raise RuntimeError(f"{what}: digests differ: {', '.join(bad)}")


def check_exchange(pkg_dir: pathlib.Path, exchange: pathlib.Path, timeout_s: float, work: pathlib.Path) -> None:
    cli_bin = packaged_cli(pkg_dir)
    run_step = step_runner(work / "cwd", timeout_s)
    doc = json.loads((exchange / EXCHANGE_LIST).read_text(encoding="utf-8"))
    if len(doc["archives"]) != len(EXCHANGE_PROFILES):
        raise RuntimeError(f"expected {len(EXCHANGE_PROFILES)} archives in the exchange, got {len(doc['archives'])}")
    here = run_step([str(cli_bin), "version"]).stdout.strip()
    for n, entry in enumerate(doc["archives"]):
        arc = exchange / entry["name"]
        if sha256_file(arc) != entry["sha256"]:
            raise RuntimeError(f"{arc.name} is not the archive the list describes")
        run_step([str(cli_bin), "verify", str(arc), "--quiet"])
        out = work / f"from-exchange-{n}"
        run_step([str(cli_bin), "extract", str(arc), "--output", str(out), "--quiet"])
        tree = out / "exchange"
        again = work / f"again-{n}.pkra"
        run_step([str(cli_bin), "create", str(again), str(tree), "--quiet"])
        blake3 = listed_blake3(run_step, cli_bin, again)
        got = {rel: {"sha256": sha256_file(tree / rel), "blake3": blake3.get(rel, "")} for rel in list_tree_files(tree)}
        compare_exchange(entry["files"], got, arc.name)
        print(f"[smoke] exchange PASS: {arc.name}: {len(got)}/{len(entry['files'])} files with equal SHA-256 and "
              f"BLAKE3; made by {doc['made_by']}, extracted by {here}", flush=True)


def readme_commands(readme: str, version: str) -> str:
    """The macOS installation commands of the README, for this package's version."""
    m = re.search(r"<!-- macos-install -->\s*```bash\n(.*?)```", readme, re.S)
    if not m:
        raise RuntimeError("the README has no macOS installation commands (<!-- macos-install -->)")
    script, n = re.subn(r"packer-\d+\.\d+\.\d+-macos-arm64", f"packer-{version}-macos-arm64", m.group(1))
    if n < 2:
        raise RuntimeError(f"the macOS installation commands do not name the package: {script!r}")
    return script


def check_macos_package(archive: pathlib.Path, pkg_dir: pathlib.Path, version: str, work: pathlib.Path) -> None:
    def run(args: list[str], cwd: pathlib.Path) -> str:
        res = subprocess.run(args, cwd=str(cwd), capture_output=True, text=True, timeout=120, check=False)
        if res.returncode != 0:
            raise RuntimeError(f"{args} ended with {res.returncode}:\n{res.stdout}\n{res.stderr}")
        return res.stdout + res.stderr

    cli = str(packaged_cli(pkg_dir))
    archs = run(["lipo", "-archs", cli], work).split()
    if archs != ["arm64"]:
        raise RuntimeError(f"the packaged CLI is built for {archs}, not for arm64 alone")
    minos = re.findall(r"^\s*minos (\S+)$", run(["otool", "-l", cli], work), re.M)
    if minos != [MACOS_MIN_VERSION]:
        raise RuntimeError(f"the packaged CLI needs macOS {minos}, documented is {MACOS_MIN_VERSION}")
    run(["codesign", "--verify", "--strict", cli], work)

    # What a browser download looks like: the archive carries the quarantine mark.
    home = work / "readme-install"
    home.mkdir()
    download = home / archive.name
    shutil.copyfile(archive, download)
    run(["xattr", "-w", "com.apple.quarantine", "0081;00000000;Safari;", str(download)], home)
    script = readme_commands((pkg_dir / "README.md").read_text(encoding="utf-8"), version)
    print("[smoke] README commands for macOS:\n" + script, flush=True)
    res = run(["bash", "-euo", "pipefail", "-c", script], home)
    installed = home / f"packer-{version}-macos-arm64" / "packer"
    if version not in res:
        raise RuntimeError(f"the README's commands did not end with the version of the program: {res!r}")
    if "com.apple.quarantine" in run(["xattr", str(installed)], home):
        raise RuntimeError("the program is still marked as quarantined after the README's commands")
    print(f"[smoke] macOS PASS: arm64, macOS {MACOS_MIN_VERSION} or later, signature valid, README commands work",
          flush=True)


def _setup_win32_gui_api():
    from ctypes import wintypes

    user32 = ctypes.windll.user32
    gdi32 = ctypes.windll.gdi32
    hwnd_t = ctypes.c_void_p
    hdc_t = ctypes.c_void_p
    hgdiobj_t = ctypes.c_void_p
    wparam_t = ctypes.c_size_t
    lparam_t = ctypes.c_ssize_t

    user32.GetWindowThreadProcessId.argtypes = [hwnd_t, ctypes.POINTER(wintypes.DWORD)]
    user32.GetWindowThreadProcessId.restype = wintypes.DWORD
    user32.IsWindowVisible.argtypes = [hwnd_t]
    user32.IsWindowVisible.restype = wintypes.BOOL
    user32.GetWindowTextLengthW.argtypes = [hwnd_t]
    user32.GetWindowTextLengthW.restype = ctypes.c_int
    user32.GetWindowTextW.argtypes = [hwnd_t, wintypes.LPWSTR, ctypes.c_int]
    user32.GetWindowTextW.restype = ctypes.c_int
    user32.GetClientRect.argtypes = [hwnd_t, ctypes.c_void_p]
    user32.GetClientRect.restype = wintypes.BOOL
    user32.GetWindowRect.argtypes = [hwnd_t, ctypes.c_void_p]
    user32.GetWindowRect.restype = wintypes.BOOL
    user32.ShowWindow.argtypes = [hwnd_t, ctypes.c_int]
    user32.ShowWindow.restype = wintypes.BOOL
    user32.SetForegroundWindow.argtypes = [hwnd_t]
    user32.SetForegroundWindow.restype = wintypes.BOOL
    user32.PostMessageW.argtypes = [hwnd_t, wintypes.UINT, wparam_t, lparam_t]
    user32.PostMessageW.restype = wintypes.BOOL
    user32.MapVirtualKeyW.argtypes = [wintypes.UINT, wintypes.UINT]
    user32.MapVirtualKeyW.restype = wintypes.UINT
    user32.GetWindowDC.argtypes = [hwnd_t]
    user32.GetWindowDC.restype = hdc_t
    user32.ReleaseDC.argtypes = [hwnd_t, hdc_t]
    user32.ReleaseDC.restype = ctypes.c_int
    user32.PrintWindow.argtypes = [hwnd_t, hdc_t, wintypes.UINT]
    user32.PrintWindow.restype = wintypes.BOOL

    gdi32.CreateCompatibleDC.argtypes = [hdc_t]
    gdi32.CreateCompatibleDC.restype = hdc_t
    gdi32.CreateCompatibleBitmap.argtypes = [hdc_t, ctypes.c_int, ctypes.c_int]
    gdi32.CreateCompatibleBitmap.restype = hgdiobj_t
    gdi32.SelectObject.argtypes = [hdc_t, hgdiobj_t]
    gdi32.SelectObject.restype = hgdiobj_t
    gdi32.BitBlt.argtypes = [hdc_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, hdc_t, ctypes.c_int, ctypes.c_int, wintypes.DWORD]
    gdi32.BitBlt.restype = wintypes.BOOL
    gdi32.GetDIBits.argtypes = [hdc_t, hgdiobj_t, wintypes.UINT, wintypes.UINT, ctypes.c_void_p, ctypes.c_void_p, wintypes.UINT]
    gdi32.GetDIBits.restype = ctypes.c_int
    gdi32.DeleteObject.argtypes = [hgdiobj_t]
    gdi32.DeleteObject.restype = wintypes.BOOL
    gdi32.DeleteDC.argtypes = [hdc_t]
    gdi32.DeleteDC.restype = wintypes.BOOL
    return user32, gdi32


def write_png(path: pathlib.Path, width: int, height: int, rgb_bytes: bytes) -> None:
    if width <= 0 or height <= 0:
        raise RuntimeError(f"invalid PNG dimensions: {width}x{height}")
    stride = width * 3
    if len(rgb_bytes) != stride * height:
        raise RuntimeError(f"RGB buffer size mismatch: got {len(rgb_bytes)}, expected {stride * height}")

    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    for y in range(height):
        raw.append(0)
        start = y * stride
        raw.extend(rgb_bytes[start : start + stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png)


def parse_ppm(raw: bytes) -> tuple[int, int, bytes]:
    n = len(raw)
    i = 0

    def next_token() -> bytes:
        nonlocal i
        while i < n:
            b = raw[i : i + 1]
            if b.isspace():
                i += 1
            elif b == b"#":
                nl = raw.find(b"\n", i)
                i = n if nl < 0 else nl + 1
            else:
                break
        start = i
        while i < n and not raw[i : i + 1].isspace() and raw[i : i + 1] != b"#":
            i += 1
        if start == i:
            raise RuntimeError("truncated PPM header")
        return raw[start:i]

    magic = next_token()
    if magic != b"P6":
        raise RuntimeError(f"unsupported PPM format: {magic!r}")
    w = int(next_token())
    h = int(next_token())
    maxval = int(next_token())
    if w <= 0 or h <= 0 or maxval not in (255, 65535):
        raise RuntimeError(f"invalid PPM header: width={w}, height={h}, maxval={maxval}")
    if i >= n or not raw[i : i + 1].isspace():
        raise RuntimeError("missing whitespace after PPM maxval")
    i += 1
    if maxval == 255:
        expected = w * h * 3
        rgb = raw[i : i + expected]
        if len(rgb) != expected:
            raise RuntimeError(f"truncated PPM pixel data: got {len(rgb)} B, expected {expected} B")
        return w, h, rgb
    expected = w * h * 6
    samples = raw[i : i + expected]
    if len(samples) != expected:
        raise RuntimeError(f"truncated 16-bit PPM pixel data: got {len(samples)} B, expected {expected} B")
    # Big-endian 16-bit samples: the high byte maps 0..65535 cleanly to 0..255.
    return w, h, samples[0::2]


def validate_screenshot_rgb(w: int, h: int, rgb: bytes) -> None:
    if w < 640 or h < 400:
        raise RuntimeError(f"screenshot too small: {w}x{h} (need >= 640x400)")
    if len(rgb) != w * h * 3:
        raise RuntimeError(f"screenshot RGB size mismatch: got {len(rgb)}, expected {w * h * 3}")
    colors: set[bytes] = set()
    total_px = w * h
    step = max(1, total_px // 4000)
    for px in range(0, total_px, step):
        off = px * 3
        colors.add(rgb[off : off + 3])
        if len(colors) >= 16:
            return
    raise RuntimeError(f"screenshot appears blank or solid ({len(colors)} distinct RGB colors sampled)")


def send_gui_key(win_info: tuple[object, str, int, int], key_name: str) -> None:
    if key_name not in ("F6", "F7"):
        raise RuntimeError(f"unsupported GUI key: {key_name!r}")
    if sys.platform == "win32":
        user32, _ = _setup_win32_gui_api()
        hwnd = int(win_info[0])  # type: ignore[arg-type]
        vk = 0x75 if key_name == "F6" else 0x76
        user32.ShowWindow(ctypes.c_void_p(hwnd), 5)  # SW_SHOW
        user32.SetForegroundWindow(ctypes.c_void_p(hwnd))
        user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0006, 1, 0)  # WM_ACTIVATE, WA_ACTIVE
        user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0007, 0, 0)  # WM_SETFOCUS
        time.sleep(0.08)
        scan = int(user32.MapVirtualKeyW(vk, 0))
        lparam_down = 1 | (scan << 16)
        lparam_up = 1 | (scan << 16) | (1 << 30) | (1 << 31)
        if not user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0100, vk, lparam_down):
            raise RuntimeError(f"PostMessageW(WM_KEYDOWN, {key_name}) failed")
        time.sleep(0.08)
        if not user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0101, vk, lparam_up):
            raise RuntimeError(f"PostMessageW(WM_KEYUP, {key_name}) failed")
    else:
        wid = str(win_info[0])
        subprocess.run(
            ["xdotool", "windowfocus", "--sync", wid],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
        time.sleep(0.08)
        res = subprocess.run(
            ["xdotool", "key", "--clearmodifiers", key_name],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
            check=False,
        )
        if res.returncode != 0:
            raise RuntimeError(f"xdotool key {key_name} failed ({res.returncode}): {res.stderr.strip()}")


def _capture_windows_hwnd_rgb(hwnd: int) -> tuple[int, int, bytes]:
    class RECT(ctypes.Structure):
        _fields_ = [("left", ctypes.c_long), ("top", ctypes.c_long), ("right", ctypes.c_long), ("bottom", ctypes.c_long)]

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", ctypes.c_uint32),
            ("biWidth", ctypes.c_int32),
            ("biHeight", ctypes.c_int32),
            ("biPlanes", ctypes.c_uint16),
            ("biBitCount", ctypes.c_uint16),
            ("biCompression", ctypes.c_uint32),
            ("biSizeImage", ctypes.c_uint32),
            ("biXPelsPerMeter", ctypes.c_int32),
            ("biYPelsPerMeter", ctypes.c_int32),
            ("biClrUsed", ctypes.c_uint32),
            ("biClrImportant", ctypes.c_uint32),
        ]

    class BITMAPINFO(ctypes.Structure):
        _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", ctypes.c_uint32 * 3)]

    user32, gdi32 = _setup_win32_gui_api()
    rect = RECT()
    if not user32.GetWindowRect(ctypes.c_void_p(hwnd), ctypes.byref(rect)):
        raise RuntimeError("GetWindowRect failed")
    w = rect.right - rect.left
    h = rect.bottom - rect.top
    if w <= 0 or h <= 0:
        raise RuntimeError(f"invalid window rect size: {w}x{h}")

    def bgra_to_rgb(buf: ctypes.Array[ctypes.c_char]) -> bytes:
        raw = memoryview(buf)
        rgb = bytearray(w * h * 3)
        rgb[0::3] = raw[2::4]
        rgb[1::3] = raw[1::4]
        rgb[2::3] = raw[0::4]
        return bytes(rgb)

    hwnd_dc = user32.GetWindowDC(ctypes.c_void_p(hwnd))
    if not hwnd_dc:
        raise RuntimeError("GetWindowDC failed")
    mem_dc = None
    bmp = None
    old_obj = None
    try:
        mem_dc = gdi32.CreateCompatibleDC(hwnd_dc)
        if not mem_dc:
            raise RuntimeError("CreateCompatibleDC failed")
        bmp = gdi32.CreateCompatibleBitmap(hwnd_dc, w, h)
        if not bmp:
            raise RuntimeError("CreateCompatibleBitmap failed")
        old_obj = gdi32.SelectObject(mem_dc, bmp)
        bmi = BITMAPINFO()
        bmi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
        bmi.bmiHeader.biWidth = w
        bmi.bmiHeader.biHeight = -h  # top-down
        bmi.bmiHeader.biPlanes = 1
        bmi.bmiHeader.biBitCount = 32
        bmi.bmiHeader.biCompression = 0  # BI_RGB
        buf = ctypes.create_string_buffer(w * h * 4)

        attempts = (
            ("PrintWindow(PW_RENDERFULLCONTENT)", lambda: bool(user32.PrintWindow(ctypes.c_void_p(hwnd), mem_dc, 2))),
            ("PrintWindow(0)", lambda: bool(user32.PrintWindow(ctypes.c_void_p(hwnd), mem_dc, 0))),
            ("BitBlt(SRCCOPY)", lambda: bool(gdi32.BitBlt(mem_dc, 0, 0, w, h, hwnd_dc, 0, 0, 0x00CC0020))),
        )
        last_err: Exception | None = None
        for label, fn in attempts:
            if not fn():
                last_err = RuntimeError(f"{label} returned false")
                continue
            rows = gdi32.GetDIBits(mem_dc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
            if rows != h:
                last_err = RuntimeError(f"{label} GetDIBits returned {rows} rows (expected {h})")
                continue
            rgb = bgra_to_rgb(buf)
            try:
                validate_screenshot_rgb(w, h, rgb)
                return w, h, rgb
            except Exception as exc:
                last_err = exc
        raise RuntimeError(f"failed to capture non-blank Windows GUI screenshot: {last_err}")
    finally:
        if old_obj and mem_dc:
            gdi32.SelectObject(mem_dc, old_obj)
        if bmp:
            gdi32.DeleteObject(bmp)
        if mem_dc:
            gdi32.DeleteDC(mem_dc)
        user32.ReleaseDC(ctypes.c_void_p(hwnd), hwnd_dc)


def capture_gui_screenshot(win_info: tuple[object, str, int, int], out_png: pathlib.Path) -> tuple[int, int]:
    if sys.platform == "win32":
        w, h, rgb = _capture_windows_hwnd_rgb(int(win_info[0]))  # type: ignore[arg-type]
    else:
        wid = str(win_info[0])
        res = subprocess.run(["import", "-window", wid, "-depth", "8", "ppm:-"], capture_output=True, timeout=15, check=False)
        if res.returncode != 0 or not res.stdout:
            res = subprocess.run(["import", "-window", "root", "-depth", "8", "ppm:-"], capture_output=True, timeout=15, check=False)
        if res.returncode != 0 or not res.stdout:
            err = res.stderr.decode("utf-8", errors="replace").strip()
            raise RuntimeError(f"import screenshot failed ({res.returncode}): {err}")
        w, h, rgb = parse_ppm(res.stdout)
        validate_screenshot_rgb(w, h, rgb)
    write_png(out_png, w, h, rgb)
    return w, h


def read_job_history(history_path: pathlib.Path) -> list[dict]:
    if not history_path.is_file():
        return []
    text = history_path.read_text(encoding="utf-8", errors="replace")
    data = json.loads(text)
    jobs = data.get("jobs")
    return jobs if isinstance(jobs, list) else []


def find_completed_job(jobs: list[dict], kind: str, prev_count: int) -> dict | None:
    for job in jobs[prev_count:]:
        if job.get("kind") != kind:
            continue
        state = job.get("state")
        if state == "done":
            return job
        if state in ("failed", "cancelled"):
            raise RuntimeError(f"GUI {kind} job ended with state {state!r}: {job.get('summary', '')}")
    return None


def find_windows_gui_window(pid: int) -> tuple[int, str, int, int] | None:
    user32, _ = _setup_win32_gui_api()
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


def _read_log_since(log_path: pathlib.Path, offset: int) -> str:
    if not log_path.is_file():
        return ""
    data = log_path.read_bytes()
    return data[offset:].decode("utf-8", errors="replace")


def _launch_and_wait_gui(
    gui_bin: pathlib.Path,
    args: list[str],
    cwd: pathlib.Path,
    env: dict[str, str],
    log_path: pathlib.Path,
    log_offset: int,
    version: str,
    deadline: float,
    require_log_substrings: tuple[str, ...] = (),
) -> tuple[subprocess.Popen[str], tuple[object, str, int, int], str]:
    proc = subprocess.Popen(
        [str(gui_bin), *args],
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
    need_ok = not require_log_substrings
    try:
        while time.monotonic() < deadline:
            rc = proc.poll()
            if rc is not None:
                out, err = proc.communicate(timeout=2)
                log_tail = _read_log_since(log_path, log_offset)[-1500:]
                raise RuntimeError(
                    f"packaged GUI exited prematurely with code {rc}\nSTDOUT:\n{out}\nSTDERR:\n{err}\nLOG:\n{log_tail}"
                )
            recent = _read_log_since(log_path, log_offset)
            if driver_line is None:
                driver_line = check_gui_log(log_path, version)
            if not need_ok and all(s in recent for s in require_log_substrings):
                need_ok = True
            if win_info is None:
                win_info = find_windows_gui_window(proc.pid) if sys.platform == "win32" else find_x11_gui_window()
            if driver_line is not None and win_info is not None and need_ok:
                return proc, win_info, driver_line
            time.sleep(0.25)
        log_tail = _read_log_since(log_path, log_offset)[-1500:]
        raise RuntimeError(
            f"packaged GUI did not reach ready state before timeout "
            f"(driver_line={driver_line!r}, window={win_info!r}, log_ready={need_ok})\nLOG:\n{log_tail}"
        )
    except Exception:
        if proc.poll() is None:
            proc.kill()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        raise


def _close_gui_cleanly(proc: subprocess.Popen[str], win_info: tuple[object, str, int, int], deadline: float) -> None:
    try:
        if sys.platform == "win32":
            user32, _ = _setup_win32_gui_api()
            hwnd = int(win_info[0])  # type: ignore[arg-type]
            user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0010, 0, 0)  # WM_CLOSE
        else:
            proc.terminate()  # SIGTERM -> SDL_EVENT_QUIT -> save_layout() -> exit 0
        rem = max(5.0, deadline - time.monotonic())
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


def run_gui_smoke(
    pkg_dir: pathlib.Path,
    version: str,
    timeout_s: float,
    work: pathlib.Path,
    screenshot_dir: pathlib.Path,
) -> None:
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
    screenshot_dir.mkdir(parents=True, exist_ok=True)
    gui_src = work / "gui-src" / "fixture"
    gui_arc = work / "gui-src" / "fixture.pkra"
    extract_stage = work / "gui-extract-stage"
    staged_arc = extract_stage / "fixture.pkra"
    extract_dest = extract_stage / "fixture"
    if gui_src.parent.exists():
        shutil.rmtree(gui_src.parent)
    if extract_stage.exists():
        shutil.rmtree(extract_stage)
    write_fixture(gui_src)
    extract_stage.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env.pop("SDL_VIDEO_DRIVER", None)
    if sys.platform != "win32":
        env.pop("WAYLAND_DISPLAY", None)

    log_path = cfg_dir / "logs" / "packer-gui.log"
    layout_path = cfg_dir / "gui-layout.ini"
    history_path = cfg_dir / "jobs" / "history.json"
    create_png = screenshot_dir / "gui-create-finished.png"
    extract_png = screenshot_dir / "gui-extract-finished.png"

    t0 = time.monotonic()
    deadline = t0 + timeout_s

    # Phase 1: create archive via packaged GUI using F6.
    proc, win_info, driver_line = _launch_and_wait_gui(
        gui_bin, [str(gui_src)], cwd, env, log_path, 0, version, deadline
    )
    try:
        time.sleep(0.6)
        send_gui_key(win_info, "F6")
        create_job: dict | None = None
        while time.monotonic() < deadline:
            rc = proc.poll()
            if rc is not None:
                raise RuntimeError(f"packaged GUI exited {rc} during create job\nLOG:\n{_read_log_since(log_path, 0)[-1500:]}")
            create_job = find_completed_job(read_job_history(history_path), "create", 0)
            log_text = _read_log_since(log_path, 0)
            if create_job is not None and gui_arc.is_file() and gui_arc.stat().st_size > 0 and "Created " in log_text:
                break
            create_job = None
            time.sleep(0.25)
        if create_job is None:
            raise RuntimeError(
                f"packaged GUI did not finish create job within {timeout_s:.1f}s\nLOG:\n{_read_log_since(log_path, 0)[-1500:]}"
            )
        time.sleep(0.5)
        cw, ch = capture_gui_screenshot(win_info, create_png)
        _close_gui_cleanly(proc, win_info, deadline)
    except Exception:
        if proc.poll() is None:
            proc.kill()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        raise

    if not layout_path.is_file():
        raise RuntimeError(f"packaged GUI did not save portable layout file: {layout_path}")
    layout_text = layout_path.read_text(encoding="utf-8", errors="replace")
    if "[Window]" not in layout_text:
        raise RuntimeError(f"portable layout file {layout_path} has no [Window] section")

    # Phase 2: open staged copy and extract all files via packaged GUI using F7.
    shutil.copy2(gui_arc, staged_arc)
    log_offset = log_path.stat().st_size if log_path.is_file() else 0
    prev_jobs = len(read_job_history(history_path))
    proc, win_info, _ = _launch_and_wait_gui(
        gui_bin,
        [str(staged_arc)],
        cwd,
        env,
        log_path,
        log_offset,
        version,
        deadline,
        require_log_substrings=("Opened '", "fixture.pkra"),
    )
    try:
        time.sleep(0.6)
        send_gui_key(win_info, "F7")
        extract_job: dict | None = None
        while time.monotonic() < deadline:
            rc = proc.poll()
            if rc is not None:
                raise RuntimeError(
                    f"packaged GUI exited {rc} during extract job\nLOG:\n{_read_log_since(log_path, log_offset)[-1500:]}"
                )
            extract_job = find_completed_job(read_job_history(history_path), "extract", prev_jobs)
            recent = _read_log_since(log_path, log_offset)
            if extract_job is not None and "Extraction finished:" in recent:
                break
            extract_job = None
            time.sleep(0.25)
        if extract_job is None:
            raise RuntimeError(
                f"packaged GUI did not finish extract job within {timeout_s:.1f}s\nLOG:\n{_read_log_since(log_path, log_offset)[-1500:]}"
            )
        time.sleep(0.5)
        ew, eh = capture_gui_screenshot(win_info, extract_png)
        _close_gui_cleanly(proc, win_info, deadline)
    except Exception:
        if proc.poll() is None:
            proc.kill()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        raise

    # Phase 3: verify all 6 extracted files match the source byte-for-byte.
    compare_trees(gui_src, extract_dest / gui_src.name, EXPECTED_FIXTURE_COUNT)

    elapsed = time.monotonic() - t0
    if elapsed > timeout_s:
        raise RuntimeError(f"packaged GUI smoke took {elapsed:.2f}s (> {timeout_s:.1f}s limit)")
    print(
        f"[smoke] GUI PASS: {EXPECTED_FIXTURE_COUNT}/{EXPECTED_FIXTURE_COUNT} files byte-identical, "
        f"archive={gui_arc.stat().st_size} B, window={win_info[1]!r} {win_info[2]}x{win_info[3]} "
        f"({win_info[0]}), driver={driver_line!r}, layout={layout_path.stat().st_size} B, "
        f"screenshots={create_png.name} ({cw}x{ch}, {create_png.stat().st_size} B), "
        f"{extract_png.name} ({ew}x{eh}, {extract_png.stat().st_size} B), "
        f"elapsed={elapsed:.2f}s (limit {timeout_s:.0f}s)",
        flush=True,
    )


def run_gui_repair(pkg_dir: pathlib.Path, work: pathlib.Path) -> None:
    gui_bin = pkg_dir / ("packer-gui.exe" if sys.platform == "win32" else "packer-gui")
    out = work / "gui-smoke-test"
    env = {k: v for k, v in os.environ.items() if k != "SDL_VIDEO_DRIVER"}
    t0 = time.monotonic()
    res = subprocess.run(
        [str(gui_bin), "--config-dir", str(work / "gui-smoke-config"), "--smoke-test", str(out)],
        cwd=str(work), env=env, capture_output=True, text=True, encoding="utf-8", errors="replace",
        timeout=GUI_SMOKE_TEST_TIMEOUT_S, check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(f"the packaged GUI's smoke test ended with {res.returncode}:\n{res.stdout}\n{res.stderr}")
    whole = (out / "smoke.pkra").read_bytes()
    if (out / "smoke-damaged.pkra").read_bytes() == whole or (out / "smoke-damaged.repaired.pkra").read_bytes() != whole:
        raise RuntimeError("the packaged GUI did not repair a damaged archive to what it was")
    print(f"[smoke] GUI repair PASS: damaged archive repaired, {len(whole)} B byte-identical, "
          f"elapsed={time.monotonic() - t0:.2f}s", flush=True)


def run_gui_update(pkg_dir: pathlib.Path, work: pathlib.Path, timeout_s: float) -> None:
    """Verify the archive updated by the packaged GUI's smoke test by extracting and comparing every file."""
    cli_bin = packaged_cli(pkg_dir)
    out = work / "gui-smoke-test"
    orig = out / "smoke.pkra"
    updated = out / "smoke-updated.pkra"
    src_dir = out / "update-src" / "input"
    if not updated.is_file():
        raise RuntimeError(f"packaged GUI smoke test did not write {updated}")
    if updated.read_bytes() == orig.read_bytes():
        raise RuntimeError("packaged GUI smoke test left smoke-updated.pkra identical to smoke.pkra")
    t0 = time.monotonic()
    run_step = step_runner(work / "cwd-gui-update", timeout_s)
    extract_dir = work / "gui-update-extracted"
    run_step([str(cli_bin), "verify", str(updated), "--quiet"])
    run_step([str(cli_bin), "extract", str(updated), "--output", str(extract_dir), "--quiet"])
    compare_trees(src_dir, extract_dir / src_dir.name, 40)
    print(f"[smoke] GUI update PASS: 40/40 files byte-identical, archive={updated.stat().st_size} B, "
          f"elapsed={time.monotonic() - t0:.2f}s", flush=True)


def smoke_package(
    archive: pathlib.Path,
    version: str,
    expect_gui: bool,
    timeout_s: float,
    work: pathlib.Path,
    screenshot_dir: pathlib.Path | None = None,
    exchange_out: pathlib.Path | None = None,
    exchange_data: list[pathlib.Path] | None = None,
    exchange_in: pathlib.Path | None = None,
) -> None:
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
    if exchange_in:
        check_exchange(pkg_dir, exchange_in, timeout_s, work)
        return
    run_cli_smoke(pkg_dir, version, timeout_s, work)
    if sys.platform == "darwin":
        check_macos_package(archive, pkg_dir, version, work)
    if exchange_out:
        write_exchange(pkg_dir, exchange_out, exchange_data or [], timeout_s, work)
    if expect_gui:
        shots = screenshot_dir if screenshot_dir is not None else (work / "screenshots")
        run_gui_smoke(pkg_dir, version, timeout_s, work, shots)
        run_gui_repair(pkg_dir, work)
        run_gui_update(pkg_dir, work, timeout_s)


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
        expect_fail("zip_missing_gui", lambda: run_gui_smoke(pkg_no_gui, "0.0.0", 5.0, root / "w3", root / "s3"))

        t_no_gui = _make_mock_archive(root / "tar-no-gui", "tar.gz", True, False)
        pkg_t_no_gui = extract_archive(t_no_gui, root / "u-tar-no-gui")
        expect_fail("tar_missing_gui", lambda: run_gui_smoke(pkg_t_no_gui, "0.0.0", 5.0, root / "w4", root / "s4"))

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

        # 6. Screenshot writer and non-blank validator.
        w_ok, h_ok = 800, 600
        rgb_ok = bytearray(w_ok * h_ok * 3)
        for y in range(h_ok):
            for x in range(0, w_ok, 16):
                c = ((x // 16) * 5 + (y // 20) * 3) % 256
                off = (y * w_ok + x) * 3
                rgb_ok[off] = c
                rgb_ok[off + 1] = (c * 3) % 256
                rgb_ok[off + 2] = (255 - c)
        validate_screenshot_rgb(w_ok, h_ok, bytes(rgb_ok))
        png_out = root / "shot.png"
        write_png(png_out, w_ok, h_ok, bytes(rgb_ok))
        assert png_out.read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
        expect_fail("blank_screenshot", lambda: validate_screenshot_rgb(w_ok, h_ok, b"\x00" * (w_ok * h_ok * 3)))
        expect_fail("small_screenshot", lambda: validate_screenshot_rgb(100, 100, bytes(rgb_ok[: 100 * 100 * 3])))

        # 7. P6 PPM parser (8-bit with comments, 16-bit maxval=65535, malformed, truncated).
        pw, ph, prgb = parse_ppm(b"P6\n# comment\n2 2\n255\n" + bytes(range(12)))
        assert (pw, ph, len(prgb)) == (2, 2, 12)
        raw16 = bytes(b for v in range(12) for b in (v * 10, 0xAB))
        pw16, ph16, prgb16 = parse_ppm(b"P6\n2 2\n65535\n" + raw16)
        assert (pw16, ph16, prgb16) == (2, 2, bytes(v * 10 for v in range(12)))
        expect_fail("bad_ppm_magic", lambda: parse_ppm(b"P3\n1 1\n255\n0 0 0\n"))
        expect_fail("truncated_ppm", lambda: parse_ppm(b"P6\n2 2\n255\n\x01\x02\x03"))
        expect_fail("truncated_ppm16", lambda: parse_ppm(b"P6\n2 2\n65535\n\x01\x02\x03\x04"))

        # 8. Job history completion detector.
        assert find_completed_job([], "create", 0) is None
        jobs = [
            {"kind": "create", "state": "done", "summary": "ok"},
            {"kind": "extract", "state": "failed", "summary": "boom"},
        ]
        assert find_completed_job(jobs, "create", 0) == jobs[0]
        assert find_completed_job(jobs, "create", 1) is None
        expect_fail("failed_extract_job", lambda: find_completed_job(jobs, "extract", 1))

        # 9. Salvage report: every file restored or lost with the damaged block.
        rescued = root / "rescued"
        shutil.copytree(fa, rescued)
        (rescued / "nested/deep/mixed.bin").unlink()
        kept = [rel for rel in list_tree_files(fa) if rel != "nested/deep/mixed.bin"]
        report = {
            "restored_files": [{"path": f"in/{rel}"} for rel in kept],
            "lost_files": [{"path": "in/nested/deep/mixed.bin", "missing_blocks": [1]}],
        }
        assert check_salvage(report, 1, fa, rescued) == (5, 1)
        expect_fail("lost_file_names_another_block", lambda: check_salvage(report, 0, fa, rescued))
        unnamed = {"restored_files": report["restored_files"][1:], "lost_files": report["lost_files"]}
        expect_fail("file_missing_from_salvage_report", lambda: check_salvage(unnamed, 1, fa, rescued))
        nothing_lost = {"restored_files": report["restored_files"], "lost_files": []}
        expect_fail("salvage_without_a_loss", lambda: check_salvage(nothing_lost, 1, fa, rescued))
        (rescued / "small.cfg").write_bytes(b"other")
        expect_fail("salvage_restored_other_bytes", lambda: check_salvage(report, 1, fa, rescued))

        # 10. Damage to an archive with a recovery record: so many sectors, each once.
        plain = bytes(100 * SECTOR_SIZE + 7)
        hit = damage_sectors(plain, 10)
        assert len(hit) == len(plain)
        assert sum(any(hit[i:i + SECTOR_SIZE]) for i in range(0, len(hit), SECTOR_SIZE)) == 10
        expect_fail("more_sectors_than_the_file_has", lambda: damage_sectors(plain, 101))

        # 11. Exchange between platforms: a differing digest, a missing file, an empty list.
        want = {"a": {"sha256": "1", "blake3": "2"}, "b": {"sha256": "3", "blake3": "4"}}
        compare_exchange(want, copy.deepcopy(want), "equal")
        other = copy.deepcopy(want)
        other["b"]["blake3"] = "5"
        expect_fail("exchange_blake3_differs", lambda: compare_exchange(want, other, "blake3"))
        expect_fail("exchange_file_missing", lambda: compare_exchange(want, {"a": want["a"]}, "missing"))
        expect_fail("exchange_empty", lambda: compare_exchange({}, {}, "empty"))

        # 12. The README's installation commands for macOS name this package.
        readme = (pathlib.Path(__file__).resolve().parent.parent / "README.md").read_text(encoding="utf-8")
        assert "packer-9.8.7-macos-arm64.tar.gz" in readme_commands(readme, "9.8.7")
        expect_fail("readme_without_macos_commands", lambda: readme_commands("# Packer\n", "9.8.7"))

    print("smoke-package self-test PASSED (10 passing + 24 failing cases).", flush=True)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Smoke-test a packaged Packer release archive")
    ap.add_argument("--archive", type=pathlib.Path)
    ap.add_argument("--version", default="")
    ap.add_argument("--expect-gui", action="store_true")
    ap.add_argument("--timeout", type=float, default=60.0)
    ap.add_argument("--work", type=pathlib.Path)
    ap.add_argument("--screenshot-dir", type=pathlib.Path)
    ap.add_argument("--exchange-out", type=pathlib.Path)
    ap.add_argument("--exchange-data", type=pathlib.Path, nargs="*", default=[])
    ap.add_argument("--exchange-in", type=pathlib.Path)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.archive or not args.version or not args.work:
        ap.error("--archive, --version, and --work are required unless --self-test is passed")
    if args.timeout <= 0:
        ap.error("--timeout must be > 0")

    smoke_package(
        args.archive.resolve(),
        args.version,
        args.expect_gui,
        args.timeout,
        args.work.resolve(),
        args.screenshot_dir.resolve() if args.screenshot_dir else None,
        args.exchange_out.resolve() if args.exchange_out else None,
        [d.resolve() for d in args.exchange_data],
        args.exchange_in.resolve() if args.exchange_in else None,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

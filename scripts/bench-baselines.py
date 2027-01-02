#!/usr/bin/env python3
"""Cross-platform benchmark harness for Packer vs. pinned external compressors.

Supports Windows (GetProcessTimes/GetProcessMemoryInfo) and POSIX (os.wait4).
External tools are separate comparison programs; Packer never runs or ships them.

Modes:
  Run benchmark:
    python scripts/bench-baselines.py --corpora <dir> --work <dir> --out <json> [options]
  Merge per-corpus JSON files:
    python scripts/bench-baselines.py --merge <a.json> <b.json> ... --out <merged.json>
  Emit deterministic size table (for byte-identical two-run verification):
    python scripts/bench-baselines.py --emit-sizes <merged.json> [--out <sizes.md>]
  Emit full report or README CI tables (no absolute times in README tables):
    python scripts/bench-baselines.py --report <merged.json>
    python scripts/bench-baselines.py --emit-readme <merged.json> [--out <snippet.md>] [--update-readme README.md | --check-readme README.md]
  Self-test deterministic renderers and README drift gate:
    python scripts/bench-baselines.py --self-test
"""
from __future__ import annotations

import argparse
import collections
import difflib
import hashlib
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

if os.name == "nt":
    import ctypes
    from ctypes import wintypes

    class FILETIME(ctypes.Structure):
        _fields_ = [("lo", wintypes.DWORD), ("hi", wintypes.DWORD)]

    class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    class MEMORYSTATUSEX(ctypes.Structure):
        _fields_ = [
            ("dwLength", wintypes.DWORD), ("dwMemoryLoad", wintypes.DWORD),
            ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
            ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
            ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
            ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    def _win_stats(proc: subprocess.Popen) -> tuple[float, int]:
        h = wintypes.HANDLE(int(proc._handle))
        c, e, k, u = FILETIME(), FILETIME(), FILETIME(), FILETIME()
        if not kernel32.GetProcessTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k), ctypes.byref(u)):
            raise OSError(ctypes.get_last_error(), "GetProcessTimes")
        pmc = PROCESS_MEMORY_COUNTERS()
        pmc.cb = ctypes.sizeof(pmc)
        if not kernel32.K32GetProcessMemoryInfo(h, ctypes.byref(pmc), pmc.cb):
            raise OSError(ctypes.get_last_error(), "GetProcessMemoryInfo")
        cpu = ((k.hi << 32 | k.lo) + (u.hi << 32 | u.lo)) / 1e7
        return cpu, int(pmc.PeakWorkingSetSize)


def run_pipeline(cmds: list[list[str]], cwd: Path, stdin_path: Path | None = None,
                 stdout_path: Path | None = None, ok_codes: tuple[int, ...] = (0,)) -> tuple[float, float, int, int]:
    """Run one command or a pipeline; returns (wall_s, cpu_s, peak_bytes, last_rc)."""
    procs: list[subprocess.Popen] = []
    errs = []
    fin = open(stdin_path, "rb") if stdin_path else subprocess.DEVNULL
    fout = open(stdout_path, "wb") if stdout_path else subprocess.DEVNULL
    cpu = 0.0
    peak = 0
    rcs: list[int] = []
    try:
        t0 = time.perf_counter()
        for i, cmd in enumerate(cmds):
            stdin = fin if i == 0 else procs[-1].stdout
            stdout = fout if i == len(cmds) - 1 else subprocess.PIPE
            errs.append(tempfile.TemporaryFile())
            p = subprocess.Popen(cmd, cwd=cwd, stdin=stdin, stdout=stdout, stderr=errs[-1])
            if i > 0 and procs[-1].stdout is not None:
                procs[-1].stdout.close()
            procs.append(p)
        for i, p in enumerate(procs):
            if os.name == "nt":
                p.wait()
                c, m = _win_stats(p)
                rc = p.returncode
            else:
                _, status, ru = os.wait4(p.pid, 0)
                rc = os.waitstatus_to_exitcode(status)
                p.returncode = rc
                c = ru.ru_utime + ru.ru_stime
                m = int(ru.ru_maxrss) * (1 if sys.platform == "darwin" else 1024)
            cpu += c
            peak += m
            rcs.append(rc)
        wall = time.perf_counter() - t0
        for i, (cmd, rc, e) in enumerate(zip(cmds, rcs, errs)):
            allowed = ok_codes if i == len(cmds) - 1 else (0,)
            if rc not in allowed:
                e.seek(0)
                text = e.read().decode(errors="replace")[-2000:]
                raise RuntimeError(f"{' '.join(map(str, cmd))} exited {rc}: {text}")
    finally:
        if stdin_path:
            fin.close()
        if stdout_path:
            fout.close()
        for e in errs:
            e.close()
    return wall, cpu, peak, rcs[-1]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def tree_matches(root: Path, files: list[dict]) -> bool:
    expect = {f["path"]: f for f in files}
    seen = 0
    for f in root.rglob("*"):
        if not f.is_file():
            continue
        rel = f.relative_to(root).as_posix()
        m = expect.get(rel)
        if m is None or f.stat().st_size != m["size"] or sha256_file(f) != m["sha256"]:
            return False
        seen += 1
    return seen == len(expect)


def summary(values: list[float]) -> dict[str, float]:
    return {
        "mean": statistics.fmean(values),
        "median": statistics.median(values),
        "min": min(values),
        "max": max(values),
        "sd": statistics.stdev(values) if len(values) > 1 else 0.0,
    }


def tool_version(cmd: list[str]) -> str:
    try:
        out = subprocess.run(cmd, capture_output=True, timeout=30)
        text = (out.stdout + b"\n" + out.stderr).decode(errors="replace").splitlines()
        for line in text:
            s = line.strip()
            if s:
                # Strip build-date suffixes (e.g. zpaq's ", compiled Dec 19 2026") so
                # version metadata stays deterministic across cold-cache midnight rebuilds.
                s = re.sub(r",\s*compiled\s+[A-Z][a-z]{2}\s+\d+\s+\d{4}.*$", "", s)
                return s[:160]
        return ""
    except (OSError, subprocess.TimeoutExpired):
        return ""


def get_host_info() -> tuple[str, int]:
    if os.name == "nt":
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
                cpu = winreg.QueryValueEx(k, "ProcessorNameString")[0].strip()
        except OSError:
            cpu = platform.processor()
        ms = MEMORYSTATUSEX()
        ms.dwLength = ctypes.sizeof(ms)
        kernel32.GlobalMemoryStatusEx(ctypes.byref(ms))
        return cpu, int(ms.ullTotalPhys)
    cpu = platform.processor() or platform.machine()
    mem = 0
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        for ln in cpuinfo.read_text(errors="replace").splitlines():
            if ln.startswith("model name"):
                cpu = ln.split(":", 1)[1].strip()
                break
    meminfo = Path("/proc/meminfo")
    if meminfo.is_file():
        for ln in meminfo.read_text(errors="replace").splitlines():
            if ln.startswith("MemTotal:"):
                mem = int(ln.split()[1]) * 1024
                break
    return cpu, mem


def packer_libraries(packer: str) -> list[str]:
    try:
        caps = json.loads(subprocess.run([packer, "capabilities"], capture_output=True, timeout=60).stdout.decode("utf-8"))
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return []
    libs: dict[str, str] = {}
    for m in caps.get("methods", []):
        if m.get("availability") != "available":
            continue
        raw_lib = (m.get("library") or "").strip()
        raw_ver = (m.get("library_version") or "").strip()
        if not raw_lib or raw_lib.lower() == "built-in":
            continue
        primary = raw_lib.split(";", 1)[0].strip()
        if primary.lower() == "built-in":
            continue
        key = primary.lower()
        entry = f"{primary} {raw_ver}".strip() if raw_ver and raw_ver not in primary else primary
        if key not in libs or len(entry) < len(libs[key]):
            libs[key] = entry
    return sorted(libs.values(), key=str.lower)


def git_head_sha() -> str:
    if not (ROOT / ".git").exists():
        return ""
    try:
        r = subprocess.run(
            ["git", "-C", str(ROOT), "rev-parse", "HEAD"],
            capture_output=True, text=True, timeout=15,
        )
        return r.stdout.strip() if r.returncode == 0 else ""
    except (OSError, subprocess.TimeoutExpired):
        return ""


def environment(tools: dict[str, str | None], commit: str | None = None) -> dict:
    cpu, mem = get_host_info()
    vcmds = {
        "packer": [tools["packer"], "version"] if tools["packer"] else None,
        "packer-baseline": [tools["packer_baseline"], "version"] if tools["packer_baseline"] else None,
        "7z": [tools["7z"]] if tools["7z"] else None,
        "tar": [tools["tar"], "--version"] if tools["tar"] else None,
        "xz": [tools["xz"], "--version"] if tools["xz"] else None,
        "brotli": [tools["brotli"], "--version"] if tools["brotli"] else None,
        "bzip2": [tools["bzip2"], "--help"] if tools["bzip2"] else None,
        "zstd": [tools["zstd"], "--version"] if tools["zstd"] else None,
        "bsc": [tools["bsc"]] if tools["bsc"] else None,
        "zpaq": [tools["zpaq"]] if tools["zpaq"] else None,
        "kanzi": [tools["kanzi"], "-h"] if tools["kanzi"] else None,
        "precomp": [tools["precomp"], "-h"] if tools["precomp"] else None,
    }
    versions = {k: tool_version(c) for k, c in vcmds.items() if c}
    return {
        "commit": commit or os.environ.get("GITHUB_SHA") or git_head_sha(),
        "cpu": cpu,
        "logical_processors": os.cpu_count(),
        "memory_bytes": mem,
        "os": platform.platform(),
        "python": platform.python_version(),
        "versions": versions,
        "packer_libraries": packer_libraries(tools["packer"]) if tools["packer"] else [],
        "date": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }


def find_tools(a) -> dict[str, str | None]:
    def pick(given, *candidates):
        for c in ([given] if given else []) + list(candidates):
            if not c:
                continue
            p = Path(c)
            if p.is_file():
                return str(p.resolve())
            w = shutil.which(str(c))
            if w:
                return str(Path(w).resolve())
        return None

    if os.name == "nt":
        git = Path(r"C:\Program Files\Git")
        return {
            "packer": pick(a.packer, ROOT / "build/win-release/src/packer.exe"),
            "packer_baseline": pick(a.packer_baseline),
            "7z": pick(a.sevenzip, r"C:\Program Files\7-Zip\7z.exe", "7z"),
            "tar": pick(a.tar, git / "usr/bin/tar.exe", "tar"),
            "xz": pick(a.xz, git / "ucrt64/bin/xz.exe", "xz"),
            "brotli": pick(a.brotli, git / "ucrt64/bin/brotli.exe", "brotli"),
            "bzip2": pick(a.bzip2, git / "ucrt64/bin/bzip2.exe", "bzip2"),
            "zstd": pick(a.zstd, ROOT / "build/win-release/baselines/zstd.exe", "zstd"),
            "bsc": pick(a.bsc, "bsc"),
            "zpaq": pick(a.zpaq, "zpaq"),
            "kanzi": pick(a.kanzi, "kanzi"),
            "precomp": pick(a.precomp, "precomp"),
        }
    base = ROOT / "build/baselines"
    return {
        "packer": pick(a.packer, ROOT / "build/linux-static-core/src/packer", ROOT / "build/linux-gui/src/packer"),
        "packer_baseline": pick(a.packer_baseline),
        "7z": pick(a.sevenzip, base / "7zz", "7zz", "7z"),
        "tar": pick(a.tar, "tar"),
        "xz": pick(a.xz, base / "xz", "xz"),
        "brotli": pick(a.brotli, base / "brotli", "brotli"),
        "bzip2": pick(a.bzip2, base / "bzip2", "bzip2"),
        "zstd": pick(a.zstd, base / "zstd", "zstd"),
        "bsc": pick(a.bsc, base / "bsc", "bsc"),
        "zpaq": pick(a.zpaq, base / "zpaq", "zpaq"),
        "kanzi": pick(a.kanzi, base / "kanzi", "kanzi"),
        "precomp": pick(a.precomp, base / "precomp", "precomp"),
    }


def make_tar(tar_exe: str, data: Path, out_tar: Path) -> tuple[float, float, int]:
    cmd = [
        tar_exe, "--sort=name", "--format=gnu", "--owner=0", "--group=0",
        "--numeric-owner", "--mtime=@1577836800", "-cf", str(out_tar), ".",
    ]
    if os.name == "nt":
        cmd.insert(1, "--force-local")
    w, c, m, _ = run_pipeline([cmd], data)
    os.utime(out_tar, (1577836800, 1577836800))
    if os.name != "nt":
        os.chmod(out_tar, 0o644)
    return w, c, m


def untar(tar_exe: str, in_tar: Path, dest: Path) -> tuple[float, float, int]:
    cmd = [tar_exe, "-xf", str(in_tar)]
    if os.name == "nt":
        cmd.insert(1, "--force-local")
    w, c, m, _ = run_pipeline([cmd], dest)
    return w, c, m


def build_candidates(t: dict[str, str | None], packer_profiles: list[str], threads: int) -> list[dict]:
    """Return candidate descriptors with callable compress/extract returning (wall, cpu, peak, size, note)."""
    out = []

    def add(tool: str, setting: str, needs: list[str], compat: str, comp_fn, extr_fn, ext: str):
        out.append({
            "tool": tool, "setting": setting, "needs": needs, "compatibility": compat,
            "compress": comp_fn, "extract": extr_fn, "ext": ext,
        })

    for tool, key in (("packer-baseline", "packer_baseline"), ("packer", "packer")):
        if tool == "packer-baseline" and not t[key]:
            continue
        for p in packer_profiles:
            base_profile, extra_args = p, []
            if p.endswith(":no-tf"):
                base_profile = p[:-6]
                extra_args = ["--set", "resources.max_nesting_depth=0"]
            elif "@" in p:
                # e.g. Maximum@solid.block_mib=16 -> --profile Maximum --set solid.block_mib=16
                base_profile, kv = p.split("@", 1)
                for item in kv.split(","):
                    extra_args += ["--set", item]

            def _pc(data, arc, work, names, bp=base_profile, ea=extra_args, key=key):
                cmd = [
                    t[key], "create", str(arc), *names, "--profile", bp, *ea,
                    "--deterministic", "--no-verify", "--no-security", "--threads", str(threads),
                ]
                # 1 is success with warnings, which Extreme always has; files that were
                # not archived show when the extracted tree is compared.
                w, c, m, _ = run_pipeline([cmd], data, ok_codes=(0, 1))
                return w, c, m, arc.stat().st_size, ""

            def _px(arc, dest, work, key=key):
                cmd = [t[key], "extract", str(arc), "--output", str(dest), "--threads", str(threads)]
                w, c, m, _ = run_pipeline([cmd], dest)
                return w, c, m

            add(tool, p, [key], "Packer 1.x reader", _pc, _px, ".pkra")

    # 7-Zip LZMA2 and PPMd
    for label, method in (("7z LZMA2 -mx=9", "lzma2"), ("7z PPMd -mx=9", "ppmd")):
        def _7c(data, arc, work, names, method=method):
            cmd = [
                t["7z"], "a", "-t7z", f"-m0={method}", "-mx=9", f"-mmt={threads}",
                "-mtm=off", "-mtc=off", "-mta=off", "-bso0", "-bsp0", str(arc), *names,
            ]
            w, c, m, _ = run_pipeline([cmd], data)
            return w, c, m, arc.stat().st_size, ""

        def _7x(arc, dest, work):
            cmd = [t["7z"], "x", str(arc), f"-o{dest}", "-y", "-bso0", "-bsp0"]
            w, c, m, _ = run_pipeline([cmd], dest)
            return w, c, m

        add("7-Zip", label, ["7z"], "7-Zip, p7zip, libarchive", _7c, _7x, ".7z")

    # Single-stream tar pipelines: xz, zstd, brotli, bzip2
    def add_pipe(tool: str, setting: str, comp_cmd: list[str], dec_cmd: list[str], compat: str, ext: str):
        def _c(data, arc, work, names):
            tc = [t["tar"], "--sort=name", "--format=gnu", "--owner=0", "--group=0",
                  "--numeric-owner", "--mtime=@1577836800", "-cf", "-", "."]
            if os.name == "nt":
                tc.insert(1, "--force-local")
            w, c, m, _ = run_pipeline([tc, comp_cmd], data, stdout_path=arc)
            return w, c, m, arc.stat().st_size, ""

        def _x(arc, dest, work):
            tx = [t["tar"], "-xf", "-"]
            if os.name == "nt":
                tx.insert(1, "--force-local")
            w, c, m, _ = run_pipeline([dec_cmd, tx], dest, stdin_path=arc)
            return w, c, m

        add(tool, setting, ["tar", tool], compat, _c, _x, ext)

    add_pipe("xz", f"tar | xz -9 -T{threads}",
             [t["xz"] or "xz", "-9", f"-T{threads}", "-c"], [t["xz"] or "xz", "-d", "-c"],
             "xz-utils, 7-Zip, libarchive", ".tar.xz")

    # zstd (file-to-file over deterministic tar so --long=31 caps window to exact source size)
    def _zst_c(data, arc, work, names):
        tf = work / "in.tar"
        w1, c1, m1 = make_tar(t["tar"], data, tf)
        w2, c2, m2, _ = run_pipeline(
            [[t["zstd"], "--ultra", "-22", "--long=31", f"-T{threads}", "-q", "-f", str(tf), "-o", str(arc)]],
            work,
        )
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2), arc.stat().st_size, ""

    def _zst_x(arc, dest, work):
        tf = work / "out.tar"
        w1, c1, m1, _ = run_pipeline(
            [[t["zstd"], "-d", "--long=31", "-q", "-f", str(arc), "-o", str(tf)]],
            work,
        )
        w2, c2, m2 = untar(t["tar"], tf, dest)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2)

    add("zstd", "tar | zstd --ultra -22 --long=31", ["tar", "zstd"],
        "zstd 1.x (--long=31 to decode)", _zst_c, _zst_x, ".tar.zst")
    add_pipe("brotli", "tar | brotli -q 11 -w 24",
             [t["brotli"] or "brotli", "-q", "11", "-w", "24", "-c"], [t["brotli"] or "brotli", "-d", "-c"],
             "brotli", ".tar.br")
    add_pipe("bzip2", "tar | bzip2 -9",
             [t["bzip2"] or "bzip2", "-9", "-c"], [t["bzip2"] or "bzip2", "-d", "-c"],
             "bzip2, 7-Zip, libarchive", ".tar.bz2")

    # bsc (file-to-file over deterministic tar)
    def _bsc_c(data, arc, work, names):
        tf = work / "in.tar"
        w1, c1, m1 = make_tar(t["tar"], data, tf)
        w2, c2, m2, _ = run_pipeline([[t["bsc"], "e", str(tf), str(arc), "-b64p"]], work)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2), arc.stat().st_size, ""

    def _bsc_x(arc, dest, work):
        tf = work / "out.tar"
        w1, c1, m1, _ = run_pipeline([[t["bsc"], "d", str(arc), str(tf)]], work)
        w2, c2, m2 = untar(t["tar"], tf, dest)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2)

    add("bsc", "tar | bsc -b64p", ["tar", "bsc"], "libbsc", _bsc_c, _bsc_x, ".tar.bsc")

    # zpaq -m5 (over deterministic tar with fixed mtime)
    def _zpaq_c(data, arc, work, names):
        tf = work / "in.tar"
        w1, c1, m1 = make_tar(t["tar"], data, tf)
        os.utime(tf, (1577836800, 1577836800))
        if os.name != "nt":
            os.chmod(tf, 0o644)
        w2, c2, m2, _ = run_pipeline([[t["zpaq"], "a", str(arc), "in.tar", "-m5", "-noattributes", f"-t{threads}"]], work)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2), arc.stat().st_size, ""

    def _zpaq_x(arc, dest, work):
        tf = work / "out.tar"
        tf.unlink(missing_ok=True)
        w1, c1, m1, _ = run_pipeline([[t["zpaq"], "x", str(arc), "in.tar", "-to", "out.tar", "-f"]], work)
        w2, c2, m2 = untar(t["tar"], tf, dest)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2)

    add("zpaq", "tar | zpaq -m5", ["tar", "zpaq"], "zpaq", _zpaq_c, _zpaq_x, ".tar.zpaq")

    # kanzi -l 9 (over deterministic tar)
    def _knz_c(data, arc, work, names):
        tf = work / "in.tar"
        w1, c1, m1 = make_tar(t["tar"], data, tf)
        w2, c2, m2, _ = run_pipeline([[t["kanzi"], "-c", "-i", str(tf), "-o", str(arc), "-l", "9", "-j", str(threads), "-f"]], work)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2), arc.stat().st_size, ""

    def _knz_x(arc, dest, work):
        tf = work / "out.tar"
        w1, c1, m1, _ = run_pipeline([[t["kanzi"], "-d", "-i", str(arc), "-o", str(tf), "-j", str(threads), "-f"]], work)
        w2, c2, m2 = untar(t["tar"], tf, dest)
        tf.unlink(missing_ok=True)
        return w1 + w2, c1 + c2, max(m1, m2)

    add("kanzi", "tar | kanzi -l 9", ["tar", "kanzi"], "kanzi", _knz_c, _knz_x, ".tar.knz")

    # precomp -cn followed by 7-Zip LZMA2 -mx=9
    def _pre_c(data, arc, work, names):
        tf = work / "in.tar"
        pcf = work / "in.pcf"
        pcf.unlink(missing_ok=True)
        w1, c1, m1 = make_tar(t["tar"], data, tf)
        w2, c2, m2, rc = run_pipeline([[t["precomp"], "-cn", f"-o{pcf}", str(tf)]], work, ok_codes=(0, 2))
        if rc == 0 and pcf.is_file():
            payload = pcf
            note = "precompressed"
        else:
            payload = tf
            note = "no streams precompressed"
        os.utime(payload, (1577836800, 1577836800))
        if os.name != "nt":
            os.chmod(payload, 0o644)
        w3, c3, m3, _ = run_pipeline(
            [[t["7z"], "a", "-t7z", "-m0=lzma2", "-mx=9", f"-mmt={threads}",
              "-mtm=off", "-mtc=off", "-mta=off", "-bso0", "-bsp0", str(arc), payload.name]],
            work,
        )
        tf.unlink(missing_ok=True)
        pcf.unlink(missing_ok=True)
        return w1 + w2 + w3, c1 + c2 + c3, max(m1, m2, m3), arc.stat().st_size, note

    def _pre_x(arc, dest, work):
        stage = work / "pre_stage"
        shutil.rmtree(stage, ignore_errors=True)
        stage.mkdir()
        w1, c1, m1, _ = run_pipeline([[t["7z"], "x", str(arc), f"-o{stage}", "-y", "-bso0", "-bsp0"]], work)
        pcf = stage / "in.pcf"
        tf = stage / "out.tar"
        if pcf.is_file():
            w2, c2, m2, _ = run_pipeline([[t["precomp"], "-r", f"-o{tf}", str(pcf)]], work)
        else:
            tf = stage / "in.tar"
            w2, c2, m2 = 0.0, 0.0, 0
        w3, c3, m3 = untar(t["tar"], tf, dest)
        shutil.rmtree(stage, ignore_errors=True)
        return w1 + w2 + w3, c1 + c2 + c3, max(m1, m2, m3)

    add("precomp+7z", "tar | precomp -cn | 7z -mx=9", ["tar", "precomp", "7z"], "precomp + 7-Zip", _pre_c, _pre_x, ".pcf.7z")

    return out


def render_sizes_md(res: dict) -> str:
    """Deterministic size-only markdown table (zero timestamps, zero wall times)."""
    lines = ["# Deterministic CI Benchmark Size Tables", ""]
    for cname in sorted(res["corpora"].keys()):
        c = res["corpora"][cname]
        lines.append(f"## {cname} ({c['files']:,} files, {c['bytes']:,} bytes)")
        lines.append("")
        lines.append("| Tool | Setting | Archive bytes | Ratio | Bit-exact | Note |")
        lines.append("|---|---|---:|---:|---|---|")
        rows = [r for r in res["results"] if r["corpus"] == cname and r["tool"] != "packer-baseline"]
        rows.sort(key=lambda r: (r.get("size", 1 << 62), r["tool"], r["setting"]))
        for r in rows:
            setting = r["setting"].replace("|", "\\|")
            if "size" not in r:
                why = r.get("not_measured") or ("failed: " + r.get("error", "").splitlines()[0][:60])
                lines.append(f"| {r['tool']} | {setting} | — | — | no | {why} |")
            else:
                ratio = 100.0 * r["size"] / c["bytes"] if c["bytes"] else 0.0
                lines.append(
                    f"| {r['tool']} | {setting} | {r['size']:,} | {ratio:.2f}% | "
                    f"{'yes' if r['bit_exact'] else 'NO'} | {r.get('note', '')} |"
                )
        ds = c.get("deflate_share")
        if ds:
            tot = ds.get("deflate_bytes_total", 0)
            reb = ds.get("deflate_bytes_rebuilt", 0)
            pct = f"{100.0 * reb / tot:.2f}%" if tot else "n/a"
            lines.append("")
            lines.append(
                f"Deflate reconstruction (`deflate-rebuild`): {reb:,} / {tot:,} bytes ({pct}), "
                f"{ds.get('deflate_streams_rebuilt', 0):,} / {ds.get('deflate_streams_total', 0):,} streams."
            )
        lines.append("")
    return "\n".join(lines) + "\n"


def render_readme_md(res: dict) -> str:
    """README CI benchmark summary (size tables + deflate share; no absolute hosted-runner times)."""
    commit = (res.get("environment", {}).get("commit") or "").strip()
    commit_clause = f", commit `{commit[:7]}`" if commit else ""
    lines = [
        "### Reproducible CI Size & Deflate-Reconstruction Tables",
        "",
        f"Generated from committed CI benchmark results (`docs/reports/bench-ci.json`{commit_clause}, produced by `.github/workflows/bench.yml` on `ubuntu-24.04`, `--deterministic --no-verify --no-security`; every extracted file verified by SHA-256). No absolute wall-clock times from hosted runners are quoted here.",
        "",
        "| Corpus | Files | Raw Size | `packer Maximum` | Best External Baseline | Size vs. Best | `deflate-rebuild` Share |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for cname in sorted(res["corpora"].keys()):
        c = res["corpora"][cname]
        rows = [r for r in res["results"] if r["corpus"] == cname and "size" in r and r.get("bit_exact")]
        pm = next((r for r in rows if r["tool"] == "packer" and r["setting"] == "Maximum"), None)
        ext = [r for r in rows if r["tool"] not in ("packer", "packer-baseline")]
        best = min(ext, key=lambda r: (r["size"], r["tool"], r["setting"])) if ext else None
        raw = c["bytes"]
        pm_s = f"**{pm['size']:,} B** ({100*pm['size']/raw:.2f}%)" if pm else "—"
        if best:
            b_lbl = f"`{best['tool']}` ({best['setting'].replace('tar | ', '').replace('|', '\\|')})"
            b_s = f"{b_lbl}: {best['size']:,} B ({100*best['size']/raw:.2f}%)"
        else:
            b_s = "—"
        diff_s = f"**{100*(pm['size']-best['size'])/best['size']:+.2f}%**" if (pm and best) else "—"
        ds = c.get("deflate_share")
        if ds and ds.get("deflate_bytes_total", 0) > 0:
            ds_s = f"{100.0 * ds['deflate_bytes_rebuilt'] / ds['deflate_bytes_total']:.1f}%"
        else:
            ds_s = "n/a"
        new = f" (new in {c['since']})" if c.get("since") else ""
        lines.append(f"| **`{cname}`**{new} | {c['files']:,} | {raw:,} B | {pm_s} | {b_s} | {diff_s} | {ds_s} |")
    lines.append("")
    # Full per-tool comparison table (every pinned tool row)
    lines.append("<details><summary>Full per-tool deterministic size table</summary>")
    lines.append("")
    lines.append(render_sizes_md(res).strip())
    lines.append("")
    lines.append("</details>")
    lines.append("")
    # Pinned tools summary
    vers = res.get("environment", {}).get("versions", {})
    if vers:
        lines.append("<details><summary>Pinned tool versions & corpora licences</summary>")
        lines.append("")
        for k in sorted(vers):
            lines.append(f"- **{k}:** `{vers[k]}`")
        lines.append("")
        for cname in sorted(res["corpora"].keys()):
            c = res["corpora"][cname]
            lines.append(f"- **{cname}** (`{c.get('license', '')}`, SHA-256 `{c.get('pinned_sha256', '')[:16]}...`)")
        lines.append("")
        lines.append("</details>")
    return "\n".join(lines) + "\n"


def merge_files(paths: list[str], commit: str | None = None) -> dict:
    merged: dict = {"environment": {}, "repeat": 1, "corpora": {}, "results": []}
    for p in sorted(paths):
        doc = json.loads(Path(p).read_text(encoding="utf-8"))
        if not merged["environment"] and doc.get("environment"):
            merged["environment"] = dict(doc["environment"])
        merged["repeat"] = max(merged["repeat"], doc.get("repeat", 1))
        merged["corpora"].update(doc.get("corpora", {}))
        merged["results"].extend(doc.get("results", []))
    if commit:
        merged["environment"]["commit"] = commit
    merged["results"].sort(key=lambda r: (r["corpus"], r.get("size", 1 << 62), r["tool"], r["setting"]))
    return merged


def check_readme_drift(json_path: Path, readme_path: Path) -> list[str]:
    if not json_path.is_file():
        return [f"benchmark JSON not found: {json_path}"]
    if not readme_path.is_file():
        return [f"README file not found: {readme_path}"]
    res = json.loads(json_path.read_text(encoding="utf-8"))
    expected = render_readme_md(res)
    txt = readme_path.read_text(encoding="utf-8")
    start, end = "<!-- BENCH-CI-START -->", "<!-- BENCH-CI-END -->"
    if start not in txt or end not in txt:
        return [f"missing {start}/{end} markers in {readme_path}"]
    i = txt.index(start) + len(start)
    j = txt.index(end)
    if j < i:
        return [f"misordered {start}/{end} markers in {readme_path}"]
    actual = txt[i + 1 : j] if txt[i : i + 1] == "\n" else txt[i:j]
    if actual != expected:
        diff = list(
            difflib.unified_diff(
                expected.splitlines(keepends=True),
                actual.splitlines(keepends=True),
                fromfile=f"{json_path} (generated)",
                tofile=f"{readme_path} (actual)",
            )
        )
        return [f"README CI benchmark tables drifted from {json_path}:\n" + "".join(diff)]
    return []


def self_test() -> int:
    def make_doc(date: str, cpu: str, cs: float, xs: float) -> dict:
        return {
            "environment": {
                "commit": "0123456789abcdef0123456789abcdef01234567",
                "cpu": cpu,
                "date": date,
                "versions": {"packer": "Packer 0.2.4", "xz": "xz 5.8.4"},
            },
            "repeat": 1,
            "corpora": {
                "tiny": {
                    "files": 2,
                    "bytes": 1000,
                    "license": "MIT",
                    "pinned_sha256": "a" * 64,
                    "deflate_share": {
                        "deflate_bytes_total": 100,
                        "deflate_bytes_rebuilt": 75,
                        "deflate_streams_total": 4,
                        "deflate_streams_rebuilt": 3,
                    },
                }
            },
            "results": [
                {
                    "corpus": "tiny",
                    "tool": "packer",
                    "setting": "Maximum",
                    "size": 400,
                    "bit_exact": True,
                    "compress_s": {"median": cs},
                    "extract_s": {"median": xs},
                },
                {
                    "corpus": "tiny",
                    "tool": "xz",
                    "setting": "tar | xz -9 -T4",
                    "size": 450,
                    "bit_exact": True,
                    "compress_s": {"median": cs * 2},
                    "extract_s": {"median": xs * 2},
                },
            ],
        }

    d1 = make_doc("2026-12-19T00:00:00Z", "CPU-A", 1.23, 0.45)
    d2 = make_doc("2026-12-20T12:34:56Z", "CPU-B", 9.87, 3.21)
    if render_sizes_md(d1) != render_sizes_md(d2):
        print("SELF-TEST FAIL: render_sizes_md depends on date/cpu/timing", file=sys.stderr)
        return 1
    if render_readme_md(d1) != render_readme_md(d2):
        print("SELF-TEST FAIL: render_readme_md depends on date/cpu/timing", file=sys.stderr)
        return 1
    if "commit `0123456`" not in render_readme_md(d1):
        print("SELF-TEST FAIL: render_readme_md missing commit label", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="packer-bench-selftest-") as td:
        base = Path(td)
        # A packer that ends with 1 (success with warnings) was measured, one that ends with 3 failed.
        for rc, measured in ((0, True), (1, True), (3, False)):
            stub = base / ("packer.bat" if os.name == "nt" else "packer")
            stub.write_text(f"@echo off\necho x> %2\nexit /b {rc}\n" if os.name == "nt"
                            else f"#!/bin/sh\necho x > $2\nexit {rc}\n", encoding="utf-8")
            stub.chmod(0o755)
            cand = build_candidates(collections.defaultdict(lambda: None, packer=str(stub)), ["Extreme"], 1)[0]
            try:
                cand["compress"](base, base / "a.pkra", base, ["f"])
                ok = True
            except RuntimeError:
                ok = False
            if ok != measured:
                print(f"SELF-TEST FAIL: packer exit code {rc}: measured={ok}, expected {measured}", file=sys.stderr)
                return 1
        jp = base / "bench-ci.json"
        rp = base / "README.md"
        jp.write_text(json.dumps(d1, indent=1) + "\n", encoding="utf-8", newline="\n")
        md = render_readme_md(d1)
        rp.write_text(
            "# Header\n\n<!-- BENCH-CI-START -->\n" + md + "<!-- BENCH-CI-END -->\n",
            encoding="utf-8", newline="\n",
        )
        # 1. Exact match passes.
        errs = check_readme_drift(jp, rp)
        if errs:
            print(f"SELF-TEST FAIL: matching README rejected: {errs}", file=sys.stderr)
            return 1
        # 2. Byte count edit fails.
        rp_num = base / "README-num.md"
        rp_num.write_text(rp.read_text(encoding="utf-8").replace("400 B", "401 B"), encoding="utf-8", newline="\n")
        if not check_readme_drift(jp, rp_num):
            print("SELF-TEST FAIL: perturbed byte count was not detected", file=sys.stderr)
            return 1
        # 3. Prose edit inside block fails.
        rp_prose = base / "README-prose.md"
        rp_prose.write_text(
            rp.read_text(encoding="utf-8").replace("No absolute wall-clock times", "Some absolute wall-clock times"),
            encoding="utf-8", newline="\n",
        )
        if not check_readme_drift(jp, rp_prose):
            print("SELF-TEST FAIL: perturbed prose was not detected", file=sys.stderr)
            return 1
        # 4. Missing end marker fails.
        rp_nomark = base / "README-nomark.md"
        rp_nomark.write_text(rp.read_text(encoding="utf-8").replace("<!-- BENCH-CI-END -->", ""), encoding="utf-8", newline="\n")
        if not check_readme_drift(jp, rp_nomark):
            print("SELF-TEST FAIL: missing end marker was not detected", file=sys.stderr)
            return 1
        # 5. Missing JSON file fails.
        if not check_readme_drift(base / "does-not-exist.json", rp):
            print("SELF-TEST FAIL: missing JSON file was not detected", file=sys.stderr)
            return 1

    print("bench-baselines self-test PASSED (9 cases).")
    return 0


def print_compare_ratios(res: dict) -> None:
    cur = {(r["corpus"], r["setting"]): r for r in res["results"] if r["tool"] == "packer" and "size" in r}
    base = {(r["corpus"], r["setting"]): r for r in res["results"] if r["tool"] == "packer-baseline" and "size" in r}
    if not base:
        return
    print("\n#### Interleaved speed ratios (baseline / current, median wall time; >1.0x = faster)\n")
    print("| Corpus | Profile | Baseline bytes | Current bytes | Size delta | Identical | Create speedup | Extract speedup | Bit-exact |")
    print("|---|---|---:|---:|---:|---|---:|---:|---|")
    for key in sorted(base.keys() & cur.keys()):
        b, c = base[key], cur[key]
        ds = 100.0 * (c["size"] - b["size"]) / b["size"] if b["size"] else 0.0
        ident = "yes" if b.get("archive_sha256") and b.get("archive_sha256") == c.get("archive_sha256") else "NO"
        bm_c, cm_c = b["compress_s"]["median"], c["compress_s"]["median"]
        bm_x, cm_x = b["extract_s"]["median"], c["extract_s"]["median"]
        cr = f"{bm_c / cm_c:.2f}x" if cm_c > 0 else "n/a"
        xr = f"{bm_x / cm_x:.2f}x" if cm_x > 0 else "n/a"
        print(f"| {key[0]} | {key[1]} | {b['size']:,} | {c['size']:,} | {ds:+.3f}% | {ident} | {cr} | {xr} | {'yes' if b['bit_exact'] and c['bit_exact'] else 'NO'} |")
    # Derived transform-time speedup when both P and P:no-tf were measured.
    tf_rows = []
    for (corpus, setting) in sorted(base.keys() & cur.keys()):
        if setting.endswith(":no-tf"):
            continue
        nk = (corpus, f"{setting}:no-tf")
        if nk in base and nk in cur:
            bt = max(0.0, base[(corpus, setting)]["compress_s"]["median"] - base[nk]["compress_s"]["median"])
            ct = max(0.0, cur[(corpus, setting)]["compress_s"]["median"] - cur[nk]["compress_s"]["median"])
            ratio = f"{bt / ct:.2f}x" if ct > 0 else "n/a"
            tf_rows.append((corpus, setting, bt, ct, ratio))
    if tf_rows:
        print("\n#### Derived transform-time speedup ((profile - profile:no-tf), median wall time)\n")
        print("| Corpus | Profile | Baseline delta (s) | Current delta (s) | Transform speedup |")
        print("|---|---|---:|---:|---:|")
        for corpus, setting, bt, ct, ratio in tf_rows:
            print(f"| {corpus} | {setting} | {bt:.3f} | {ct:.3f} | {ratio} |")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--merge", nargs="+", help="merge per-corpus JSON files into --out")
    ap.add_argument("--commit", help="explicit git commit SHA recorded in merged/run environment")
    ap.add_argument("--emit-sizes", help="emit deterministic size table from merged JSON")
    ap.add_argument("--emit-readme", help="emit README summary snippet from merged JSON")
    ap.add_argument("--update-readme", help="replace <!-- BENCH-CI-START/END --> block in this file")
    ap.add_argument("--check-readme", help="fail with unified diff if <!-- BENCH-CI-START/END --> block drifted from --emit-readme JSON")
    ap.add_argument("--self-test", action="store_true", help="verify deterministic renderers and README drift gate")
    ap.add_argument("--report", help="print full markdown report (including baseline ratios) from JSON")
    ap.add_argument("--corpora", help="directory written by bench-corpus.py")
    ap.add_argument("--work", help="scratch directory for archives and extractions")
    ap.add_argument("--out", help="output file path")
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--threads", type=int, default=min(4, os.cpu_count() or 1))
    ap.add_argument("--only", nargs="*", help="corpora to measure (default: all)")
    ap.add_argument("--tools", nargs="*", help="tools to measure (default: all found)")
    ap.add_argument("--profiles", nargs="*", default=["Quick", "Balanced", "Maximum", "Fast Extraction"])
    ap.add_argument("--deflate-tool", help="path to packer_testtool for deflate-share reporting")
    ap.add_argument("--strict", action="store_true", help="exit non-zero on any error, missing tool, mismatch, varying size, or deflate-share failure")
    for name in ("packer", "packer-baseline", "sevenzip", "tar", "xz", "brotli", "bzip2", "zstd", "bsc", "zpaq", "kanzi", "precomp"):
        ap.add_argument(f"--{name}")
    a = ap.parse_args()

    if a.self_test:
        rc = self_test()
        if rc != 0 or not (a.merge or a.emit_sizes or a.emit_readme or a.report or a.corpora):
            sys.exit(rc)

    if a.merge:
        merged = merge_files(a.merge, commit=a.commit)
        txt = json.dumps(merged, indent=1) + "\n"
        if a.out:
            Path(a.out).write_text(txt, encoding="utf-8", newline="\n")
        else:
            sys.stdout.write(txt)
        return
    if a.emit_sizes:
        md = render_sizes_md(json.loads(Path(a.emit_sizes).read_text(encoding="utf-8")))
        if a.out:
            Path(a.out).write_text(md, encoding="utf-8", newline="\n")
        else:
            sys.stdout.write(md)
        return
    if a.emit_readme:
        if a.check_readme:
            errs = check_readme_drift(Path(a.emit_readme), Path(a.check_readme))
            if errs:
                for e in errs:
                    print(e, file=sys.stderr)
                sys.exit(1)
            print(f"README CI benchmark tables match {a.emit_readme} (PASS).")
            return
        md = render_readme_md(json.loads(Path(a.emit_readme).read_text(encoding="utf-8")))
        if a.update_readme:
            rp = Path(a.update_readme)
            txt = rp.read_text(encoding="utf-8")
            start, end = "<!-- BENCH-CI-START -->", "<!-- BENCH-CI-END -->"
            if start not in txt or end not in txt:
                sys.exit(f"missing {start}/{end} markers in {rp}")
            i, j = txt.index(start) + len(start), txt.index(end)
            rp.write_text(txt[:i] + "\n" + md + txt[j:], encoding="utf-8", newline="\n")
        elif a.out:
            Path(a.out).write_text(md, encoding="utf-8", newline="\n")
        else:
            sys.stdout.write(md)
        return
    if a.report:
        doc = json.loads(Path(a.report).read_text(encoding="utf-8"))
        sys.stdout.write(render_sizes_md(doc))
        print_compare_ratios(doc)
        return

    if not a.corpora or not a.work or not a.out:
        sys.exit("--corpora, --work, and --out are required when running benchmarks")
    tools = find_tools(a)
    if not tools["packer"]:
        sys.exit("packer binary not found; pass --packer")
    corpora = Path(a.corpora)
    work = Path(a.work)
    work.mkdir(parents=True, exist_ok=True)
    results = {"environment": environment(tools, commit=a.commit), "repeat": a.repeat, "corpora": {}, "results": []}
    names = a.only or sorted(p.name for p in corpora.iterdir() if (p / "manifest.json").is_file())
    cands = build_candidates(tools, a.profiles, a.threads)

    strict_failures: list[str] = []
    for cname in names:
        mf = json.loads((corpora / cname / "manifest.json").read_text(encoding="utf-8"))
        files = mf["files"]
        total = sum(f["size"] for f in files)
        data = (corpora / cname / "data").resolve()
        top = sorted(p.name for p in data.iterdir())
        cmeta = {
            "files": len(files),
            "bytes": total,
            "description": mf.get("description", ""),
            "license": mf.get("license", ""),
            "source": mf.get("source", ""),
            "since": mf.get("since", ""),
            "pinned_sha256": mf.get("pinned_sha256", ""),
            "tree_sha256": mf.get("tree_sha256", ""),
        }
        if a.deflate_tool and Path(a.deflate_tool).is_file():
            try:
                ds_out = subprocess.check_output([a.deflate_tool, "deflate-share", str(data)], text=True, timeout=1800)
                cmeta["deflate_share"] = json.loads(ds_out)
                print(f"== {cname} deflate-share: {cmeta['deflate_share']}", flush=True)
            except Exception as e:
                print(f"== {cname} deflate-share FAILED: {e}", flush=True)
                strict_failures.append(f"{cname}: deflate-share failed: {e}")
        results["corpora"][cname] = cmeta
        print(f"== {cname}: {len(files)} files, {total:,} bytes", flush=True)

        active = []
        for c in cands:
            if a.tools and c["tool"] not in a.tools:
                continue
            row = {"corpus": cname, "tool": c["tool"], "setting": c["setting"], "compatibility": c["compatibility"]}
            missing = [n for n in c["needs"] if not tools.get(n)]
            if missing:
                row["not_measured"] = "not found: " + ", ".join(missing)
                results["results"].append(row)
                print(f"   {c['tool']:<15} {c['setting']:<34} not measured ({row['not_measured']})", flush=True)
                continue
            active.append((row, c, []))

        for rd in range(a.repeat):
            print(f"   round {rd + 1} of {a.repeat}", flush=True)
            for row, c, runs in active:
                if "error" in row:
                    continue
                try:
                    arc = (work / f"archive{c['ext']}").resolve()
                    dest = (work / "restored").resolve()
                    arc.unlink(missing_ok=True)
                    shutil.rmtree(dest, ignore_errors=True)
                    dest.mkdir()
                    cw, cc, cm, size, note = c["compress"](data, arc, work, top)
                    arc_sha = sha256_file(arc)
                    xw, xc, xm = c["extract"](arc, dest, work)
                    exact = tree_matches(dest, files)
                    if note:
                        row["note"] = note
                    runs.append({
                        "size": size, "archive_sha256": arc_sha, "compress_s": cw, "compress_cpu_s": cc, "compress_peak": cm,
                        "extract_s": xw, "extract_cpu_s": xc, "extract_peak": xm, "bit_exact": exact,
                    })
                    arc.unlink(missing_ok=True)
                    shutil.rmtree(dest, ignore_errors=True)
                except (RuntimeError, OSError) as e:
                    row["error"] = str(e)
                    print(f"   {row['tool']:<15} {row['setting']:<34} FAILED: {e}", flush=True)

        for row, c, runs in active:
            if "error" in row:
                results["results"].append(row)
                continue
            sizes = sorted({r["size"] for r in runs})
            hashes = sorted({r["archive_sha256"] for r in runs})
            row.update({
                "size": sizes[0],
                "sizes_vary": len(sizes) > 1,
                "archive_sha256": hashes[0],
                "hashes_vary": len(hashes) > 1,
                "ratio": sizes[0] / total if total else 0.0,
                "bit_exact": all(r["bit_exact"] for r in runs),
                "compress_s": summary([r["compress_s"] for r in runs]),
                "compress_cpu_s": summary([r["compress_cpu_s"] for r in runs]),
                "compress_peak_bytes": max(r["compress_peak"] for r in runs),
                "extract_s": summary([r["extract_s"] for r in runs]),
                "extract_cpu_s": summary([r["extract_cpu_s"] for r in runs]),
                "extract_peak_bytes": max(r["extract_peak"] for r in runs),
                "runs": runs,
            })
            results["results"].append(row)
            print(
                f"   {row['tool']:<15} {row['setting']:<34} {row['size']:>13,} {100*row['ratio']:6.2f}%  "
                f"c {row['compress_s']['median']:7.2f}s  x {row['extract_s']['median']:6.2f}s  "
                f"{'bit-exact' if row['bit_exact'] else 'MISMATCH'}  "
                f"peak {row['compress_peak_bytes'] >> 20} / {row['extract_peak_bytes'] >> 20} MiB",
                flush=True,
            )
            Path(a.out).write_text(json.dumps(results, indent=1) + "\n", encoding="utf-8", newline="\n")
    Path(a.out).write_text(json.dumps(results, indent=1) + "\n", encoding="utf-8", newline="\n")
    print_compare_ratios(results)
    if a.strict:
        for row in results["results"]:
            label = f"{row['corpus']} {row['tool']} ({row['setting']})"
            if "error" in row:
                strict_failures.append(f"{label}: error={row['error']}")
            elif "not_measured" in row:
                strict_failures.append(f"{label}: not_measured={row['not_measured']}")
            else:
                if not row.get("bit_exact", False):
                    strict_failures.append(f"{label}: bit_exact=False")
                if row.get("sizes_vary", False):
                    strict_failures.append(f"{label}: sizes_vary=True")
        if strict_failures:
            print("STRICT FAILURES:", file=sys.stderr)
            for msg in strict_failures:
                print(f"  - {msg}", file=sys.stderr)
            sys.exit(1)


if __name__ == "__main__":
    main()

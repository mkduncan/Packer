# Measures Packer's profiles against external archivers and compressors on
# the corpora of scripts/bench-corpus.py (Section 23, docs/benchmarks.md).
# A development workflow only: the external programs are separately
# installed or built benchmark tools that Packer itself never runs.
#
#   python scripts/bench-baselines.py --corpora <dir> --work <dir> --out results.json
#
# Every program runs as its own process. Per run: wall time, CPU time (user
# plus kernel, from GetProcessTimes), and peak working set (from
# GetProcessMemoryInfo) of compression and of extraction; for a tar pipeline
# both processes run at once and their CPU times and peak working sets are
# added. After each extraction every file is compared by SHA-256 with the
# corpus manifest, and the restored tree must hold exactly the manifest's
# files. Runs are repeated (--repeat) in rounds, each round running every row
# of a corpus once, so that a change in the machine's speed during the
# measurement falls on all rows alike; they are reported as mean, minimum,
# maximum, and sample standard deviation. Programs that are not found are
# reported as not measured. --packer-baseline <exe> adds the rows of another
# Packer build ("packer-baseline"), measured in the same rounds.
import argparse
import ctypes
import hashlib
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class FILETIME(ctypes.Structure):
    _fields_ = [("lo", wintypes.DWORD), ("hi", wintypes.DWORD)]


class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t)]


class MEMORYSTATUSEX(ctypes.Structure):
    _fields_ = [("dwLength", wintypes.DWORD), ("dwMemoryLoad", wintypes.DWORD),
                ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]


kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)


def process_stats(proc):
    h = wintypes.HANDLE(int(proc._handle))
    c, e, k, u = FILETIME(), FILETIME(), FILETIME(), FILETIME()
    if not kernel32.GetProcessTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k), ctypes.byref(u)):
        raise OSError(ctypes.get_last_error(), "GetProcessTimes")
    pmc = PROCESS_MEMORY_COUNTERS()
    pmc.cb = ctypes.sizeof(pmc)
    if not kernel32.K32GetProcessMemoryInfo(h, ctypes.byref(pmc), pmc.cb):
        raise OSError(ctypes.get_last_error(), "GetProcessMemoryInfo")
    cpu = ((k.hi << 32 | k.lo) + (u.hi << 32 | u.lo)) / 1e7
    return cpu, pmc.PeakWorkingSetSize


def run(cmds, cwd, stdin_path=None, stdout_path=None):
    """Runs one command or a pipeline; returns (wall s, cpu s, peak bytes)."""
    procs, errs = [], []
    fin = open(stdin_path, "rb") if stdin_path else subprocess.DEVNULL
    fout = open(stdout_path, "wb") if stdout_path else subprocess.DEVNULL
    try:
        t0 = time.perf_counter()
        for i, cmd in enumerate(cmds):
            stdin = fin if i == 0 else procs[-1].stdout
            stdout = fout if i == len(cmds) - 1 else subprocess.PIPE
            errs.append(tempfile.TemporaryFile())
            p = subprocess.Popen(cmd, cwd=cwd, stdin=stdin, stdout=stdout, stderr=errs[-1])
            if i > 0:
                procs[-1].stdout.close()
            procs.append(p)
        for p in procs:
            p.wait()
        wall = time.perf_counter() - t0
        for cmd, p, e in zip(cmds, procs, errs):
            if p.returncode != 0:
                e.seek(0)
                text = e.read().decode(errors="replace")[-2000:]
                raise RuntimeError(f"{' '.join(map(str, cmd))} exited {p.returncode}: {text}")
    finally:
        if stdin_path:
            fin.close()
        if stdout_path:
            fout.close()
        for e in errs:
            e.close()
    cpu = peak = 0
    for p in procs:
        c, m = process_stats(p)
        cpu += c
        peak += m
    return wall, cpu, peak


def tree_matches(root: Path, files):
    expect = {f["path"]: f for f in files}
    seen = 0
    for f in root.rglob("*"):
        if not f.is_file():
            continue
        rel = f.relative_to(root).as_posix()
        m = expect.get(rel)
        if m is None or f.stat().st_size != m["size"] or hashlib.sha256(f.read_bytes()).hexdigest() != m["sha256"]:
            return False
        seen += 1
    return seen == len(expect)


def summary(values):
    return {"mean": statistics.fmean(values), "min": min(values), "max": max(values),
            "sd": statistics.stdev(values) if len(values) > 1 else 0.0}


def version(cmd):
    try:
        out = subprocess.run(cmd, capture_output=True, timeout=30)
        text = (out.stdout or out.stderr).decode(errors="replace").strip().splitlines()
        return next((line.strip() for line in text if line.strip()), "")
    except OSError:
        return ""


def environment(tools):
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
            cpu = winreg.QueryValueEx(k, "ProcessorNameString")[0].strip()
    except OSError:
        cpu = platform.processor()
    ms = MEMORYSTATUSEX()
    ms.dwLength = ctypes.sizeof(ms)
    kernel32.GlobalMemoryStatusEx(ctypes.byref(ms))
    versions = {
        "packer": version([tools["packer"], "version"]),
        "7z": version([tools["7z"]]) if tools["7z"] else "",
        "tar": version([tools["tar"], "--version"]) if tools["tar"] else "",
        "xz": version([tools["xz"], "--version"]) if tools["xz"] else "",
        "brotli": version([tools["brotli"], "--version"]) if tools["brotli"] else "",
        "bzip2": version([tools["bzip2"], "--help"]) if tools["bzip2"] else "",
        "zstd": version([tools["zstd"], "--version"]) if tools["zstd"] else "",
    }
    if tools["packer_baseline"]:
        versions["packer-baseline"] = version([tools["packer_baseline"], "version"])
    return {"cpu": cpu, "logical_processors": os.cpu_count(), "memory_bytes": ms.ullTotalPhys,
            "os": platform.platform(), "python": platform.python_version(), "versions": versions,
            "packer_libraries": packer_libraries(tools["packer"]),
            "packer_baseline_libraries": packer_libraries(tools["packer_baseline"]) if tools["packer_baseline"] else [],
            "date":time.strftime("%Y-%m-%dT%H:%M:%S%z")}


def packer_libraries(packer):
    """Return a clean, deduplicated list of third-party libraries and versions
    used by the methods this Packer build provides."""
    import re
    try:
        caps = json.loads(subprocess.run([packer, "capabilities"], capture_output=True, timeout=60).stdout.decode("utf-8"))
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return []
    libs = {}

    def add(name, ver):
        name = re.sub(r"\s+", " ", name).strip(" ,;")
        ver = re.sub(r"\s+", " ", ver).strip(" ,;")
        if not name or name.lower() == "built-in":
            return
        # Strip parenthetical notes, trailing comma notes, and trailing version
        # numbers when deduplicating so brotli/snappy/libdeflate/Zopfli aren't
        # listed twice.
        clean_name = name.split(",", 1)[0].strip()
        key = re.sub(r"\s*\([^)]*\)", "", clean_name)
        key = re.sub(r"\s+\d[\d.]*$", "", key).strip().lower()
        entry = f"{clean_name} {ver}".strip() if ver and ver not in clean_name else clean_name
        # Prefer the shorter canonical label if the same library appears under
        # both "snappy" and "snappy (Google)".
        if key not in libs or len(entry) < len(libs[key]):
            libs[key] = entry

    for m in caps.get("methods", []):
        if m.get("availability") != "available":
            continue
        raw_lib = (m.get("library") or "").strip()
        raw_ver = (m.get("library_version") or "").strip()
        if not raw_lib or raw_lib.lower() == "built-in":
            continue
        if raw_lib.lower().startswith("built-in;"):
            rest = raw_lib.split(";", 1)[1].strip()
            names = [n.strip() for n in re.split(r",\s*(?:and\s+)?|\s+and\s+", rest) if n.strip()]
            vers = [v.strip() for v in raw_ver.split("/") if v.strip()]
            if len(names) == len(vers):
                for n, v in zip(names, vers):
                    add(re.sub(r"\s+for\s+.*$", "", n), v)
            elif names:
                add(re.sub(r"\s+for\s+.*$", "", names[0]), raw_ver)
            continue
        primary = raw_lib.split(";", 1)[0].strip()
        # Handle comma-separated pre-versioned lists like "zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3".
        parts = [p.strip() for p in primary.split(",") if p.strip()]
        if len(parts) > 1 and all(re.search(r"\b\d+\.\d+", p) for p in parts):
            for p in parts:
                add(p, "")
        else:
            add(primary, raw_ver)

    return sorted(libs.values(), key=str.lower)


def find_tools(a):
    git = Path(r"C:\Program Files\Git")

    def pick(given, *candidates):
        for c in ([given] if given else []) + list(candidates):
            if c and Path(c).is_file():
                return str(Path(c))
        return None

    return {
        "packer": pick(a.packer, ROOT / "build/win-release/src/packer.exe"),
        "7z": pick(a.sevenzip, r"C:\Program Files\7-Zip\7z.exe"),
        "tar": pick(a.tar, git / "usr/bin/tar.exe"),
        "xz": pick(a.xz, git / "ucrt64/bin/xz.exe", git / "mingw64/bin/xz.exe"),
        "brotli": pick(a.brotli, git / "ucrt64/bin/brotli.exe", git / "mingw64/bin/brotli.exe"),
        "bzip2": pick(a.bzip2, git / "ucrt64/bin/bzip2.exe", git / "mingw64/bin/bzip2.exe"),
        "zstd": pick(a.zstd, ROOT / "build/win-release/baselines/zstd.exe"),
        "packer_baseline": pick(a.packer_baseline),
    }


# Each candidate: (tool, setting, needs, compatibility, compress(data, out, names) -> (cmds, stdout),
# extract(out, dest) -> (cmds, stdin)).
def candidates(t, packer_profiles):
    tar_c = [t["tar"], "--force-local", "--sort=name", "--format=gnu", "--owner=0", "--group=0",
             "--numeric-owner", "--mtime=@1577836800", "-cf", "-", "."] if t["tar"] else None
    tar_x = [t["tar"], "--force-local", "-xf", "-"] if t["tar"] else None
    out = []
    for tool, exe in (("packer", "packer"), ("packer-baseline", "packer_baseline")):
        if tool == "packer-baseline" and not t[exe]:
            continue
        for p in packer_profiles:
            out.append((tool, p, [exe], "Packer 1.x reader",
                        lambda d, o, names, p=p, exe=exe: ([[t[exe], "create", str(o), *names, "--profile", p,
                                                            "--deterministic", "--no-verify", "--no-security"]], None),
                        lambda o, x, exe=exe: ([[t[exe], "extract", str(o), "--output", str(x)]], None), ".pkra"))
    for mx in ("5", "9"):
        out.append(("7-Zip", f"zip Deflate -mx={mx}", ["7z"], "any ZIP reader",
                    lambda d, o, names, mx=mx: ([[t["7z"], "a", "-tzip", f"-mx={mx}", "-bso0", "-bsp0", str(o), *names]], None),
                    lambda o, x: ([[t["7z"], "x", str(o), f"-o{x}", "-y", "-bso0", "-bsp0"]], None), ".zip"))
        out.append(("7-Zip", f"7z LZMA2 -mx={mx}", ["7z"], "7-Zip, p7zip, libarchive",
                    lambda d, o, names, mx=mx: ([[t["7z"], "a", "-t7z", "-m0=lzma2", f"-mx={mx}", "-bso0", "-bsp0", str(o), *names]], None),
                    lambda o, x: ([[t["7z"], "x", str(o), f"-o{x}", "-y", "-bso0", "-bsp0"]], None), ".7z"))
    streams = [
        ("xz", "tar | xz -6 -T0", [t["xz"], "-6", "-T0", "-c"], [t["xz"], "-d", "-c"], "xz-utils, 7-Zip, libarchive", ".tar.xz"),
        ("xz", "tar | xz -9 -T0", [t["xz"], "-9", "-T0", "-c"], [t["xz"], "-d", "-c"], "xz-utils, 7-Zip, libarchive", ".tar.xz"),
        ("zstd", "tar | zstd -3 -T0", [t["zstd"], "-3", "-T0", "-q", "-c"], [t["zstd"], "-d", "-q", "-c"], "zstd 1.x, libarchive", ".tar.zst"),
        ("zstd", "tar | zstd -19 --long=27 -T0", [t["zstd"], "-19", "--long=27", "-T0", "-q", "-c"],
         [t["zstd"], "-d", "--long=27", "-q", "-c"], "zstd 1.x (--long=27 to decode)", ".tar.zst"),
        ("brotli", "tar | brotli -q 5 -w 24", [t["brotli"], "-q", "5", "-w", "24", "-c"], [t["brotli"], "-d", "-c"], "brotli", ".tar.br"),
        ("brotli", "tar | brotli -q 11 -w 24", [t["brotli"], "-q", "11", "-w", "24", "-c"], [t["brotli"], "-d", "-c"], "brotli", ".tar.br"),
        ("bzip2", "tar | bzip2 -9", [t["bzip2"], "-9", "-c"], [t["bzip2"], "-d", "-c"], "bzip2, 7-Zip, libarchive", ".tar.bz2"),
    ]
    for tool, setting, comp, dec, compat, ext in streams:
        out.append((tool, setting, ["tar", tool], compat,
                    lambda d, o, names, comp=comp: ([tar_c, comp], o),
                    lambda o, x, dec=dec: ([dec, tar_x], o), ext))
    return out


def report(path):
    """Prints a results file as markdown tables (docs/benchmarks.md)."""
    res = json.loads(Path(path).read_text(encoding="utf-8"))
    env = res["environment"]
    print(f"Measured {env['date']} on {env['cpu']} ({env['logical_processors']} logical processors, "
          f"{env['memory_bytes'] / 2**30:.0f} GiB), {env['os']}; {res['repeat']} runs per row.")
    print("\nPrograms: " + "; ".join(f"{k}: {v}" for k, v in env["versions"].items() if v) + ".")
    if env.get("packer_libraries"):
        print("\nPacker's libraries: " + ", ".join(env["packer_libraries"]) + ".")
    if env.get("packer_baseline_libraries") and env["packer_baseline_libraries"] != env.get("packer_libraries"):
        print("\nBaseline build's libraries: " + ", ".join(env["packer_baseline_libraries"]) + ".")
    for name, c in res["corpora"].items():
        rows = [r for r in res["results"] if r["corpus"] == name and r["tool"] != "packer-baseline"]
        mib = c["bytes"] / 2**20
        print(f"\n#### {name} ({c['files']:,} files, {c['bytes']:,} bytes)\n")
        print("| Tool | Setting | Archive bytes | Ratio | Compress s (sd) | MiB/s | CPU s | Peak MiB | "
              "Extract s (sd) | MiB/s | Peak MiB | Bit-exact |")
        print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        for r in sorted(rows, key=lambda r: r.get("size", 1 << 62)):
            r = dict(r, setting=r["setting"].replace("|", chr(92) + "|"))
            if "size" not in r:
                print(f"| {r['tool']} | {r['setting']} | {r.get('not_measured') or 'failed: ' + r.get('error', '')[:80]} "
                      "| | | | | | | | | |")
                continue
            cs, xs = r["compress_s"], r["extract_s"]
            print(f"| {r['tool']} | {r['setting']} | {r['size']:,} | {100 * r['ratio']:.2f}% | "
                  f"{cs['mean']:.2f} ({cs['sd']:.2f}) | {mib / cs['mean']:.1f} | {r['compress_cpu_s']['mean']:.2f} | "
                  f"{r['compress_peak_bytes'] / 2**20:.0f} | {xs['mean']:.2f} ({xs['sd']:.2f}) | {mib / xs['mean']:.1f} | "
                  f"{r['extract_peak_bytes'] / 2**20:.0f} | {'yes' if r['bit_exact'] else 'NO'} |")
    measured = {(r["corpus"], r["setting"]): r for r in res["results"] if r["tool"] == "packer" and "size" in r}
    before = {(r["corpus"], r["setting"]): r for r in res["results"] if r["tool"] == "packer-baseline" and "size" in r}
    if not before:
        return
    print("\n#### Packer builds compared (--packer-baseline, then --packer)\n")
    print("| Corpus | Profile | Archive bytes | Compress s (sd), baseline | Compress s (sd) | Change | "
          "CPU s, baseline | CPU s | Extract s (sd), baseline | Extract s (sd) | Change | Bit-exact |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
    for key in sorted(before.keys() & measured.keys()):
        x, y = before[key], measured[key]
        size = f"{y['size']:,}" if x["size"] == y["size"] else f"{x['size']:,} / {y['size']:,}"
        cells = []
        for k in ("compress_s", "extract_s"):
            a, b = x[k], y[k]
            cells.append(f"{a['mean']:.2f} ({a['sd']:.2f}) | {b['mean']:.2f} ({b['sd']:.2f}) | "
                         f"{(b['mean'] - a['mean']) / a['mean'] * 100:+.0f}%")
        cpu = f"{x['compress_cpu_s']['mean']:.2f} | {y['compress_cpu_s']['mean']:.2f}"
        print(f"| {key[0]} | {key[1]} | {size} | {cells[0]} | {cpu} | {cells[1]} | "
              f"{'yes' if x['bit_exact'] and y['bit_exact'] else 'NO'} |")


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--report":
        return report(sys.argv[2])
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--corpora", required=True, help="directory written by bench-corpus.py")
    ap.add_argument("--work", required=True, help="scratch directory for archives and extractions")
    ap.add_argument("--out", required=True, help="JSON results file (--report <file> prints one as markdown)")
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--only", nargs="*", help="corpora to measure (default: all)")
    ap.add_argument("--tools", nargs="*", help="tools to measure (default: all found)")
    ap.add_argument("--profiles", nargs="*", default=["Quick", "Balanced", "Maximum", "Fast Extraction"])
    for name in ("packer", "packer-baseline", "sevenzip", "tar", "xz", "brotli", "bzip2", "zstd"):
        ap.add_argument(f"--{name}")
    a = ap.parse_args()
    tools = find_tools(a)
    if not tools["packer"]:
        sys.exit("packer.exe not found; build first or pass --packer")
    corpora = Path(a.corpora)
    work = Path(a.work)
    work.mkdir(parents=True, exist_ok=True)
    env = environment(tools)
    results = {"environment": env, "repeat": a.repeat, "corpora": {}, "results": []}
    names = a.only or sorted(p.name for p in corpora.iterdir() if (p / "manifest.json").is_file())
    for cname in names:
        files = json.loads((corpora / cname / "manifest.json").read_text(encoding="utf-8"))["files"]
        total = sum(f["size"] for f in files)
        data = (corpora / cname / "data").resolve()
        top = sorted(p.name for p in data.iterdir())
        results["corpora"][cname] = {"files": len(files), "bytes": total}
        print(f"== {cname}: {len(files)} files, {total:,} bytes", flush=True)
        rows = []
        for tool, setting, needs, compat, comp, extr, ext in candidates(tools, a.profiles):
            row = {"corpus": cname, "tool": tool, "setting": setting, "compatibility": compat}
            if a.tools and tool not in a.tools:
                continue
            missing = [n for n in needs if not tools.get(n)]
            if missing:
                row["not_measured"] = "not found: " + ", ".join(missing)
                results["results"].append(row)
                print(f"   {tool:<7} {setting:<32} not measured ({row['not_measured']})", flush=True)
                continue
            rows.append((row, comp, extr, ext, []))
        for round_ in range(a.repeat):
            print(f"   round {round_ + 1} of {a.repeat}", flush=True)
            for row, comp, extr, ext, runs in rows:
                if "error" in row:
                    continue
                try:
                    arc = (work / f"archive{ext}").resolve()
                    dest = (work / "restored").resolve()
                    if arc.exists():
                        arc.unlink()
                    shutil.rmtree(dest, ignore_errors=True)
                    dest.mkdir()
                    cmds, stdout = comp(data, arc, top)
                    cw, cc, cm = run(cmds, data, stdout_path=stdout)
                    size = arc.stat().st_size
                    cmds, stdin = extr(arc, dest)
                    xw, xc, xm = run(cmds, dest, stdin_path=stdin)
                    exact = tree_matches(dest, files)
                    runs.append({"size": size, "compress_s": cw, "compress_cpu_s": cc, "compress_peak": cm,
                                 "extract_s": xw, "extract_cpu_s": xc, "extract_peak": xm, "bit_exact": exact})
                except (RuntimeError, OSError) as e:
                    row["error"] = str(e)
                    print(f"   {row['tool']:<7} {row['setting']:<32} FAILED: {e}", flush=True)
        for row, comp, extr, ext, runs in rows:
            tool, setting = row["tool"], row["setting"]
            if "error" in row:
                results["results"].append(row)
                continue
            sizes = sorted({r["size"] for r in runs})
            row.update({
                "command": " | ".join(" ".join([Path(cmd[0]).stem, *map(str, cmd[1:])])
                                      for cmd in comp(data, Path("archive" + ext), ["<inputs>"])[0]),
                "size": sizes[0], "sizes_vary": len(sizes) > 1, "ratio": sizes[0] / total if total else 0,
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
            mib = total / 2**20
            print(f"   {tool:<7} {setting:<32} {row['size']:>13,} {100 * row['ratio']:6.2f}%  "
                  f"c {row['compress_s']['mean']:7.2f}s ({mib / row['compress_s']['mean']:7.1f} MiB/s)  "
                  f"x {row['extract_s']['mean']:6.2f}s ({mib / row['extract_s']['mean']:7.1f} MiB/s)  "
                  f"mem {row['compress_peak_bytes'] / 2**20:6.0f}/{row['extract_peak_bytes'] / 2**20:5.0f} MiB  "
                  f"{'bit-exact' if row['bit_exact'] else 'MISMATCH'}", flush=True)
            Path(a.out).write_text(json.dumps(results, indent=1) + "\n", encoding="utf-8")
    Path(a.out).write_text(json.dumps(results, indent=1) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()

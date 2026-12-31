"""bal.py <corpus>...: packer's quick profiles and their variants against 7-Zip and zstd; three rounds in turns, the median time."""
import os, pathlib, subprocess, sys, time
S = pathlib.Path("stage").resolve(); W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True)
P = [S / "packer-0.8.0", "create", W / "a", None, "--deterministic", "--no-security", "--no-verify", "--threads", "4"]
def pk(profile, sets=""): return lambda names: [P[0], "create", W / "a", *names, "--profile", profile, *P[4:], *[x for kv in sets.split(",") if kv for x in ("--set", kv)]]
def sz(a): return lambda names: [S / "baselines/7zz", "a", "-t7z", *a.split(), "-mmt4", W / "a", *names]
def zs(a): return lambda names: ["sh", "-c", f"tar --sort=name -cf - \"$@\" | {S}/baselines/zstd -q {a} -T4 -o {W}/a", "x", *names]
Z = "codecs.zstd.long=1"
TOOLS = {"packer Balanced": pk("Balanced"), "Bal long": pk("Balanced", Z), "Bal long 128M": pk("Balanced", Z + ",solid.block_mib=128"),
         "Bal long 12": pk("Balanced", Z + ",codecs.zstd.level=12"), "Bal long 12 128M": pk("Balanced", Z + ",codecs.zstd.level=12,solid.block_mib=128"),
         "Bal long 7 128M": pk("Balanced", Z + ",codecs.zstd.level=7,solid.block_mib=128"),
         "packer Quick": pk("Quick"), "Quick w27": pk("Quick", "codecs.zstd.window_log=27"), "Quick long": pk("Quick", Z + ",codecs.zstd.window_log=27"),
         "Quick zstd long 64M": pk("Quick", Z + ",codecs.zstd.window_log=27,codecs.lz4.enabled=false,solid.block_mib=64"),
         "packer FastExtr": pk("Fast Extraction"), "FE nolz4 32M long": pk("Fast Extraction", Z + ",codecs.zstd.window_log=27,codecs.lz4.enabled=false,solid.block_mib=32"),
         "FE nolz4 4M": pk("Fast Extraction", "codecs.lz4.enabled=false"),
         "7z mx1": sz("-mx1"), "7z mx3": sz("-mx3"),
         "zstd 3 long": zs("-3 --long=27"), "zstd 9 long": zs("-9 --long=27"), "zstd 12 long": zs("-12 --long=27")}
import shutil
OWN = ("packer", "Bal", "Quick", "FE")
X = pathlib.Path("/tmp/work/x")
def unpack(k):
    """best of three extractions, and whether the last one is equal"""
    best = 9e9
    for _ in range(3):
        shutil.rmtree(X, ignore_errors=True); X.mkdir()
        c = f"{S}/baselines/zstd -q -d --long=27 -c {W}/a | tar -xf - -C {X}" if k.startswith("zstd") else f"{S}/baselines/7zz x -mmt4 -o{X} {W}/a.7z >/dev/null" if k.startswith("7z") else f"{P[0]} extract {W}/a --output {X} --threads 4 >/dev/null"
        t0 = time.monotonic(); r = subprocess.run(["sh", "-c", c]).returncode; best = min(best, time.monotonic() - t0)
    return best, r
for c in sys.argv[1:]:
    d = pathlib.Path("/tmp/corpora") / c / "data"
    if not d.is_dir(): d = d.parent
    names = sorted(p.name for p in d.iterdir() if p.name != "manifest.json")
    t = {k: [] for k in TOOLS}; size = {}; ex = {}
    for rnd in range(3):
        for k, f in TOOLS.items():
            for a in (W / "a", W / "a.7z"): a.unlink(missing_ok=True)
            t0 = time.monotonic(); p = subprocess.run(list(map(str, f(names))), cwd=d, stdout=subprocess.PIPE, stderr=subprocess.STDOUT); t[k].append(time.monotonic() - t0)
            r = next((a for a in (W / "a", W / "a.7z") if a.exists()), None)
            if p.returncode > 1 or r is None: print("ROW", c, k, "FAILED", p.stdout[-300:]); break
            size[k] = r.stat().st_size
            if rnd == 0:
                x, rc = unpack(k); ex[k] = x
                bad = [l for l in subprocess.run(["diff", "-r", "-q", str(d), str(X)], stdout=subprocess.PIPE).stdout.decode().splitlines() if "manifest" not in l]
                if rc or bad: print("NOT EQUAL", c, k, rc, bad[:2])
    rows = [(k, size[k], sorted(v)[len(v) // 2], min(v), max(v)) for k, v in t.items() if k in size]
    for k, n, m, lo, hi in rows:
        better = [q[0] for q in rows if not q[0].startswith(OWN) and q[1] < n and q[2] < m] if k.startswith(OWN) else []
        print(f"ROW {c:12} {k:20} {n:>12,} B  {m:6.2f} s ({lo:.2f}-{hi:.2f})  out {ex.get(k, 0):5.2f} s" + (f"   smaller and faster: {', '.join(better)}" if better else ""), flush=True)

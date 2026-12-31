"""bal.py <corpus>...: packer's quick profiles and their variants against 7-Zip and zstd; three rounds in turns, the median time."""
import os, pathlib, subprocess, sys, time
S = pathlib.Path("stage").resolve(); W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True)
P = [S / "packer-0.8.0", "create", W / "a", None, "--deterministic", "--no-security", "--no-verify", "--threads", "4"]
def pk(profile, sets=""): return lambda names: [P[0], "create", W / "a", *names, "--profile", profile, *P[4:], *[x for kv in sets.split(",") if kv for x in ("--set", kv)]]
def sz(a): return lambda names: [S / "baselines/7zz", "a", "-t7z", *a.split(), "-mmt4", W / "a", *names]
def zs(a): return lambda names: ["sh", "-c", f"tar --sort=name -cf - \"$@\" | {S}/baselines/zstd -q {a} -T4 -o {W}/a", "x", *names]
TOOLS = {"packer Quick": pk("Quick"), "packer FastExtr": pk("Fast Extraction"), "packer Balanced": pk("Balanced"),
         "Bal sim": pk("Balanced", "deduplication.similarity_detection=true"), "Bal 128M": pk("Balanced", "solid.block_mib=128"),
         "Bal no-guard": pk("Balanced", "optimization.transform_guard=false"), "Bal zstd12": pk("Balanced", "codecs.zstd.level=12"), "Bal depth2": pk("Balanced", "optimization.analysis_depth=2"),
         "7z mx1": sz("-mx1"), "7z mx3": sz("-mx3"), "7z mx5": sz("-mx5"),
         "zstd 3 long": zs("-3 --long=27"), "zstd 6 long": zs("-6 --long=27"), "zstd 9 long": zs("-9 --long=27"), "zstd 12 long": zs("-12 --long=27"), "zstd 15 long": zs("-15 --long=27")}
for c in sys.argv[1:]:
    d = pathlib.Path("/tmp/corpora") / c / "data"
    if not d.is_dir(): d = d.parent
    names = sorted(p.name for p in d.iterdir() if p.name != "manifest.json")
    t = {k: [] for k in TOOLS}; size = {}
    for _ in range(3):
        for k, f in TOOLS.items():
            for a in (W / "a", W / "a.7z"): a.unlink(missing_ok=True)
            t0 = time.monotonic(); p = subprocess.run(list(map(str, f(names))), cwd=d, stdout=subprocess.PIPE, stderr=subprocess.STDOUT); t[k].append(time.monotonic() - t0)
            r = next((a for a in (W / "a", W / "a.7z") if a.exists()), None)
            if p.returncode > 1 or r is None: print("ROW", c, k, "FAILED", p.stdout[-300:]); break
            size[k] = r.stat().st_size
    rows = [(k, size[k], sorted(v)[len(v) // 2], min(v), max(v)) for k, v in t.items() if k in size]
    for k, n, m, lo, hi in rows:
        better = [q[0] for q in rows if not q[0].startswith(("packer", "Bal")) and q[1] < n and q[2] < m] if k.startswith(("packer", "Bal")) else []
        print(f"ROW {c:12} {k:16} {n:>12,} B  {m:6.2f} s ({lo:.2f}-{hi:.2f})" + (f"   smaller and faster: {', '.join(better)}" if better else ""), flush=True)

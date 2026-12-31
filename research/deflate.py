"""deflate.py <label> <folder with *-deflate dumps>: rebuilds every stream with corrections, and what the inflated data then costs."""
import collections, glob, os, pathlib, shutil, subprocess, sys, re
S = pathlib.Path("stage").resolve()
def kind(d):
    if d[:4] == b"%PDF": return "pdf"
    if d[:5] == b"<?xml": return "xml"
    if d[:4] in (b"\0\1\0\0", b"OTTO", b"true"): return "font"
    if d[:4] == b"\xca\xfe\xba\xbe": return "class"
    if d[:4] == b"\x7fELF" or d[:2] == b"MZ": return "exe"
    if all(32 <= x < 127 or x in (9, 10, 13) for x in d[:200]): return "text"
    return "other"
def pack(folder):
    a = "/tmp/work/t.pkra"; os.makedirs("/tmp/work", exist_ok=True)
    if os.path.exists(a): os.unlink(a)
    subprocess.run([S / "packer-0.8.0", "create", a, *sorted(os.listdir(folder)), "--profile", "Maximum", "--deterministic", "--no-security", "--no-verify", "--threads", "4"], cwd=folder, check=True, stdout=subprocess.DEVNULL)
    return os.path.getsize(a)
label, src = sys.argv[1:3]
fs = sorted(glob.glob(src + "/*-deflate"))
if not fs: print("ROW", label, "no unmatched streams"); raise SystemExit
out = pathlib.Path("/tmp/dfx") / label; shutil.rmtree(out, ignore_errors=True)
for s in ("data", "fix", "raw"): (out / s).mkdir(parents=True)
rows = []
for i in range(0, len(fs), 500):
    p = subprocess.run(["/tmp/dfx-bin", "t", *fs[i:i + 500]], env=dict(os.environ, DFX_OUT=str(out)), stdout=subprocess.PIPE)
    t = p.stdout.decode(); rows += t.splitlines()
    print(f"ROW {label} exit {p.returncode} {t.strip().splitlines()[-1] if t.strip() else 'nothing'}")
agg = collections.defaultdict(lambda: [0, 0, 0, 0]); mod = collections.Counter()
for r in rows:
    m = re.match(r"(\S+)\s+body\s+(\d+) data\s+(\d+) fix\s+(\d+) .*blocks\s+(\d+) model\s+(\d+) (.*)", r)
    if not m: 
        if not r.startswith("TOTAL"): print("  ", r)
        continue
    n = os.path.basename(m[1]); k = kind((out / "data" / n).read_bytes()[:300]); a = agg[k]; a[0] += 1; a[1] += int(m[2]); a[2] += int(m[3]); a[3] += int(m[4]); mod[int(m[6])] += int(m[2])
    if m[7] != "ok": print("  ", r)
for k, a in sorted(agg.items(), key=lambda t: -t[1][1]): print(f"ROW   {label} {k:6} {a[0]:5} streams, deflated {a[1]:>11,}, inflated {a[2]:>12,}, corrections {a[3]:>9,} ({a[3] / a[1] * 100:.2f}%)")
print("   bytes by model", dict(mod.most_common()))
worst = sorted((r for r in rows if " fix " in r), key=lambda r: -float(re.search(r"\(\s*([\d.]+)%", r)[1]))[:8]
print("\n".join("   worst " + w for w in worst))
for f in fs: shutil.copy(f, out / "raw")
a, b, c = pack(out / "raw"), pack(out / "data"), pack(out / "fix")
print(f"ROW {label} NET packed by 0.8.0 at Maximum: streams as they are {a:,}; inflated {b:,} + corrections {c:,} = {b + c:,}; saves {a - b - c:,}")

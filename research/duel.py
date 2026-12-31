"""duel.py <rounds> <corpus>[,<corpus>...] <label=program|profile|k=v,k=v[|ENV=VAL]>...: settings and builds against each other, in turns. Medians with ranges, peak memory, and a comparison of every byte."""
import os, pathlib, shutil, subprocess, sys, time
S = pathlib.Path("stage").resolve(); W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True); X = W / "x"
def run(cmd, cwd, env):
    t = W / "t.txt"; t0 = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-f", "%U %S %M", "-o", str(t), *map(str, cmd)], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    w = time.monotonic() - t0; u, s, m = t.read_text().split()[-3:]
    return p, w, float(u) + float(s), int(m) // 1024
n = int(sys.argv[1]); V = {}
for a in sys.argv[3:]:
    k, _, r = a.partition("="); f = r.split("|"); V[k] = (S / f[0], f[1], [x for kv in f[2].split(",") if kv for x in ("--set", kv)] if len(f) > 2 else [], {**os.environ, **dict([f[3].split("=", 1)])} if len(f) > 3 else dict(os.environ))
med = lambda v: sorted(v)[len(v) // 2]
for c in sys.argv[2].split(","):
    d = pathlib.Path("/tmp/corpora") / c / "data"
    if not d.is_dir(): d = d.parent
    names = sorted(p.name for p in d.iterdir() if p.name != "manifest.json")
    r = {k: {"c": [], "x": [], "cu": [], "xu": [], "m": 0, "xm": 0, "s": 0} for k in V}
    for i in range(n):
        for k, (prog, profile, sets, env) in V.items():
            (W / "a").unlink(missing_ok=True)
            p, w, u, m = run([prog, "create", W / "a", *names, "--profile", profile, "--deterministic", "--no-security", "--no-verify", "--threads", "4", *sets], d, env)
            if p.returncode > 1: print("ROW", c, k, "FAILED", p.stdout[-300:]); continue
            if i == 0:
                for l in p.stdout.decode(errors="replace").splitlines():
                    if l.startswith("GROW"): print(f"   {c} {k}: {l}")
            q = r[k]; q["c"].append(w); q["cu"].append(u); q["m"] = max(q["m"], m); q["s"] = (W / "a").stat().st_size
            shutil.rmtree(X, ignore_errors=True)
            p, w, u, m = run([prog, "extract", W / "a", "--output", X, "--threads", "4"], d, env); q["x"].append(w); q["xu"].append(u); q["xm"] = max(q["xm"], m)
            if i == 0:
                bad = [l for l in subprocess.run(["diff", "-r", "-q", str(d), str(X)], stdout=subprocess.PIPE).stdout.decode().splitlines() if "manifest" not in l]
                if p.returncode or bad: print("NOT EQUAL", c, k, p.returncode, bad[:2])
    base = next(iter(r.values()))
    for k, q in r.items():
        if not q["c"]: continue
        print(f"ROW {c:12} {k:18} {q['s']:>11,} B {100 * (q['s'] / base['s'] - 1):+6.1f}%  create {med(q['c']):6.2f} s ({min(q['c']):.2f}-{max(q['c']):.2f}) x{med(q['c']) / med(base['c']):.2f} cpu {med(q['cu']):.2f} {q['m']} MiB  extract {med(q['x']):5.2f} s ({min(q['x']):.2f}-{max(q['x']):.2f}) x{med(q['x']) / med(base['x']):.2f} cpu {med(q['xu']):.2f} {q['xm']} MiB", flush=True)

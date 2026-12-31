"""cells.py <spec>...: runs program settings on corpora. A spec is corpus|program|profile|key=value,key=value|label[|flags].
flags: c = counters, d = dump the blocks, n = no extraction, rN = N rounds."""
import json, os, pathlib, shutil, subprocess, sys, time

OUT = pathlib.Path("/tmp/out")
WORK = pathlib.Path("/tmp/work")

def run(cmd, cwd=None, env=None, limit=3000):
    t = WORK / "time.txt"
    t0 = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-f", "%e %U %S %M", "-o", str(t), *cmd], cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=limit)
    wall = time.monotonic() - t0
    e, u, s, m = t.read_text().split()[-4:]
    return p, wall, float(u) + float(s), int(m) / 1024

def main():
    WORK.mkdir(exist_ok=True)
    rows = []
    for spec in sys.argv[1:]:
        f = spec.split("|")
        corpus, prog, profile, sets, label = f[:5]
        flags = f[5] if len(f) > 5 else ""
        data = pathlib.Path("/tmp/corpora") / corpus / "data"
        if not data.is_dir():
            data = pathlib.Path("/tmp/corpora") / corpus
        names = sorted(p.name for p in data.iterdir() if p.name != "manifest.json")
        arc = WORK / "a.pkra"
        arc.unlink(missing_ok=True)
        cmd = [str(pathlib.Path("stage") .resolve() / prog), "create", str(arc), *names, "--profile", profile, "--deterministic", "--no-verify", "--no-security", "--threads", "4", "--json", "--explain"]
        for kv in filter(None, sets.split(",")):
            cmd += ["--set", kv]
        env = dict(os.environ)
        tag = f"{corpus}-{label}".replace(" ", "_")
        if "c" in flags:
            env["PACKER_COUNTERS"] = str(OUT / f"counters-{tag}.txt")
        if "d" in flags:
            d = OUT / f"blocks-{corpus}"; d.mkdir(exist_ok=True); env["PACKER_DUMP"] = str(d)
        rounds = int(flags.split("r")[1][0]) if "r" in flags else 1
        cw, xw, cpu, xc = [], [], 0, 0
        try:
            for _ in range(rounds):
                arc.unlink(missing_ok=True)
                p, w, cpu, mem = run(cmd, data, env)
                if p.returncode not in (0, 1):
                    print("FAILED", tag, p.returncode, p.stderr[-600:].decode(errors="replace")); break
                cw.append(w)
                size = arc.stat().st_size
                xmem = 0
                if "n" not in flags:
                    dst = WORK / "x"; shutil.rmtree(dst, ignore_errors=True)
                    q, w2, xc, xmem = run([cmd[0], "extract", str(arc), "--output", str(dst), "--threads", "4"], data)
                    xw.append(w2)
                    bad = subprocess.run(["diff", "-r", "-q", str(data), str(dst)], stdout=subprocess.PIPE).stdout.decode()
                    bad = [l for l in bad.splitlines() if "manifest" not in l]
                    if q.returncode or bad:
                        print("NOT EQUAL", tag, q.returncode, bad[:3])
            else:
                (OUT / f"report-{tag}.json").write_bytes(p.stdout)
                cw.sort(); xw.sort()
                med = lambda v: v[len(v) // 2] if v else 0
                print(f"CELL {corpus:12} {label:28} {size:>11,} B  create {med(cw):7.2f} s (cpu {cpu:7.1f}, {mem:5.0f} MiB)  extract {med(xw):6.2f} s (cpu {xc:6.1f}, {xmem:5.0f} MiB)", flush=True)
                if "c" in flags:
                    lines = [l.split("\t") for l in (OUT / f"counters-{tag}.txt").read_text().splitlines()]
                    lines.sort(key=lambda l: -float(l[0]))
                    for l in lines[:28]:
                        print(f"   {float(l[0]):8.2f} s {int(l[1]):6} calls {int(l[2])/1e6:9.1f} MB  {l[3]}")
                    sys.stdout.flush()
        except subprocess.TimeoutExpired:
            print("TIMEOUT", tag, flush=True)

main()

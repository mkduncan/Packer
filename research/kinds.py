"""kinds.py <kind>...: packer Maximum and Balanced against 7-Zip, zstd and zpaq on folders of public samples."""
import json, os, pathlib, shutil, subprocess, sys, time
S = pathlib.Path("stage").resolve(); W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True)
OUT = pathlib.Path("/tmp/out"); OUT.mkdir(exist_ok=True)
def run(cmd, cwd):
    t = W / "t.txt"; t0 = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-f", "%U %S %M", "-o", str(t), *map(str, cmd)], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=1500)
    u, s, m = t.read_text().split()[-3:]
    return p, time.monotonic() - t0, float(u) + float(s), int(m) // 1024
for k in sys.argv[1:]:
    d = pathlib.Path("/tmp/kinds") / k
    n = sum(p.stat().st_size for p in d.rglob("*") if p.is_file() and not p.is_symlink()); c = sum(1 for p in d.rglob("*") if p.is_file())
    if not n: print("CELL", k, "FAILED empty"); continue
    names = sorted(p.name for p in d.iterdir())
    subprocess.run(["tar", "--sort=name", "--mtime=2020-01-01", "--owner=0", "--group=0", "-cf", W / "in.tar", *names], cwd=d, check=True)
    res = {}
    tools = {"packer-max": ("a.pkra", [S / "packer-0.8.0", "create", W / "a.pkra", *names, "--profile", "Maximum", "--deterministic", "--no-security", "--no-verify", "--threads", "4", "--json", "--explain"]),
             "packer-bal": ("b.pkra", [S / "packer-0.8.0", "create", W / "b.pkra", *names, "--profile", "Balanced", "--deterministic", "--no-security", "--no-verify", "--threads", "4", "--json", "--explain"]),
             "7z-mx9": ("a.7z", [S / "baselines/7zz", "a", "-mx9", "-mmt4", W / "a.7z", *names]),
             "7z-mx5": ("b.7z", [S / "baselines/7zz", "a", "-mx5", "-mmt4", W / "b.7z", *names]),
             "zstd-9-long": ("a.zst", [S / "baselines/zstd", "-q", "-9", "--long=27", "-T4", W / "in.tar", "-o", W / "a.zst"]),
             "zstd-19-long": ("b.zst", [S / "baselines/zstd", "-q", "-19", "--long=27", "-T4", W / "in.tar", "-o", W / "b.zst"]),
             "zpaq-m5": ("a.zpaq", [S / "baselines/zpaq", "a", W / "a.zpaq", *names, "-m5", "-t4", "-noattributes"]),
             "precomp-7z": ("p.7z", ["sh", "-c", f"cd {W} && rm -f in.pcf && {S}/baselines/precomp -cn -ooutp.pcf in.tar >/dev/null; {S}/baselines/7zz a -mx9 -mmt4 p.7z outp.pcf; rm -f outp.pcf"])}
    line = f"CELL {k:8} {c} files {n:,} B"
    for t, (o, cmd) in tools.items():
        (W / o).unlink(missing_ok=True)
        if t == "precomp-7z" and not (S / "baselines/precomp").exists(): continue
        if t == "zpaq-m5" and n > 120 << 20: continue
        try: p, w, cpu, mem = run(cmd, d)
        except subprocess.TimeoutExpired: line += f" | {t} TIMEOUT"; continue
        size = (W / o).stat().st_size if (W / o).exists() else 0
        x = ""
        if t.startswith("packer"):
            (OUT / f"report-{k}-{t}.json").write_bytes(p.stdout)
            dst = W / "x"; shutil.rmtree(dst, ignore_errors=True)
            q, xw, _, xm = run([S / "packer-0.8.0", "extract", W / o, "--output", dst, "--threads", "4"], d)
            bad = subprocess.run(["diff", "-r", "-q", str(d), str(dst)], stdout=subprocess.PIPE).stdout.decode().splitlines()
            x = f" x {xw:.2f}" + (f" NOT EQUAL {q.returncode} {bad[:2]}" if bad or q.returncode else ""); shutil.rmtree(dst, ignore_errors=True)
        print(f"   {k:8} {t:14} {size:>12,}  {size / n * 100:6.2f}%  {w:7.2f} s cpu {cpu:7.1f} {mem} MiB{x}", flush=True)
        res[t] = size
    b = min((v, t) for t, v in res.items() if v and not t.startswith("packer"))
    print(f"{line} best other {b[1]} {b[0]:,}; packer-max {res['packer-max']:,} = {(res['packer-max'] / b[0] - 1) * 100:+.2f}%", flush=True)

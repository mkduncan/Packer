"""blocks.py <out-dir>[,<out-dir>] <name=glob[+glob]>... -- <codec>...: every codec on every raw block, with a round trip.
codecs: bsc:<flags>  7zz:<method string>  xz:<filter string>  zpaq:<level>  kanzi:<level>  brotli:<lgwin>  zstd:<level>  cm:<contexts>[;bits]"""
import concurrent.futures as cf, filecmp, glob, os, pathlib, shutil, subprocess, sys, tempfile, time
B = pathlib.Path("stage/baselines").resolve()
CM = pathlib.Path("/tmp/cm")
JOBS = int(os.environ.get("JOBS", "4"))
W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True)

def sh(cmd, cwd):
    t = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-f", "%U %S %M", "-o", "t.txt", *map(str, cmd)], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=3000)
    w = time.monotonic() - t
    u, s, m = (pathlib.Path(cwd) / "t.txt").read_text().split()[-3:]
    return p.returncode, w, float(u) + float(s), int(m) // 1024, p.stdout.decode(errors="replace")

def one(name, path, codec):
    kind, _, arg = codec.partition(":")
    d = tempfile.mkdtemp(dir=W)
    try:
        f = pathlib.Path(d) / "in"; shutil.copyfile(path, f) if kind == "zpaq" else os.symlink(path, f)
        o, x = pathlib.Path(d) / "o", pathlib.Path(d) / "x"
        if kind == "bsc": c, u = [B / "bsc", "e", "in", "o", "-b1000", *arg.split()], [B / "bsc", "d", "o", "x"]
        elif kind == "7zz": c, u = [B / "7zz", "a", "-t7z", "-mx9", "-ms=on", "-mmt1", f"-m0={arg}", "o.7z", str(path)], None
        elif kind == "xz": c, u = ["sh", "-c", f"{B}/xz -k -c -T1 --format=xz {arg} < in > o"], ["sh", "-c", f"{B}/xz -d -c < o > x"]
        elif kind == "zstd": c, u = [B / "zstd", "-q", *arg.split(), "in", "-o", "o", "-f"], [B / "zstd", "-q", "-d", "--long=31", "o", "-o", "x", "-f"]
        elif kind == "brotli": c, u = ["sh", "-c", f"{B}/brotli -q 11 --large_window={arg} -c in > o"], ["sh", "-c", f"{B}/brotli -d --large_window={arg} -c o > x"]
        elif kind == "zpaq": c, u = [B / "zpaq", "a", "o.zpaq", "in", f"-m{arg}", "-t1", "-noattributes"], [B / "zpaq", "x", "o.zpaq", "in", "-to", "x", "-f", "-t1"]
        elif kind == "kanzi": c, u = [B / "kanzi", "-c", "-i", str(path), "-o", "o", "-b", "256m", "-j", "1", "-f", "-l", arg], [B / "kanzi", "-d", "-i", "o", "-o", "x", "-j", "1", "-f"]
        elif kind in ("cm", "cme"):
            r, w, cpu, mem, out = sh([CM, "t" if kind == "cm" else "e", "in", *arg.split(";")], d)
            return f"ROW {name:22} {codec:44} {out.strip()} {mem} MiB" + ("" if r == 0 else f"  FAILED {r}")
        r, w, cpu, mem, out = sh(c, d)
        if r: return f"ROW {name:22} {codec:44} FAILED {r} {out[-300:]!r}"
        res = next(p for p in (o, pathlib.Path(d) / "o.7z", pathlib.Path(d) / "o.zpaq") if p.exists())
        size = res.stat().st_size
        if u is None: u = ["sh", "-c", f"{B}/7zz e -so -mmt1 o.7z > x"]
        r, w2, cpu2, mem2, out = sh(u, d)
        ok = r == 0 and filecmp.cmp(path, x, shallow=False)
        n = os.path.getsize(path)
        return f"ROW {name:22} {codec:44} {n:>11,} -> {size:>11,}  enc {cpu:7.1f} s  dec {cpu2:6.1f} s  {mem}/{mem2} MiB  {'equal' if ok else 'NOT EQUAL ' + out[-200:]}"
    except Exception as e:
        return f"ROW {name:22} {codec:44} FAILED {e!r}"
    finally:
        shutil.rmtree(d, ignore_errors=True)

args = sys.argv[1:]; k = args.index("--")
blocks, codecs = [], args[k + 1:]
for a in args[:k]:
    name, _, g = a.partition("=")
    g, _, cut = g.partition("@") # @n: the first n MiB
    files = [p for q in g.split("+") for p in sorted(glob.glob(q))]
    if not files: print("ROW", name, "FAILED no file", g); continue
    if len(files) > 1:
        j = W / (name + ".joined")
        with open(j, "wb") as o:
            for p in files: o.write(open(p, "rb").read())
        files = [str(j)]
    if cut:
        j = W / (name + ".cut"); j.write_bytes(open(files[0], "rb").read(int(cut) << 20)); files = [str(j)]
    blocks.append((name, os.path.abspath(files[0])))
with cf.ThreadPoolExecutor(JOBS) as ex:
    for line in ex.map(lambda t: one(*t), [(n, p, c) for n, p in blocks for c in codecs]):
        print(line, flush=True)

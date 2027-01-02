"""zopf.py <deps-dl>: how large Zopfli's streams are beside libdeflate's at level 12, for PNG files of zopflipng and gzip files of zopfli with few and many iterations."""
import concurrent.futures as cf, ctypes, glob, pathlib, shutil, subprocess, sys, zlib
dl = pathlib.Path(sys.argv[1]); B = pathlib.Path("/tmp/zb"); B.mkdir(exist_ok=True)
def src(stem):
    a = next(p for p in dl.iterdir() if p.name.startswith(stem)); o = B / stem; o.mkdir(exist_ok=True)
    subprocess.check_call(["tar", "-xzf", str(a), "-C", str(o), "--strip-components=1"]); return o
z, l = src("zopfli"), src("libdeflate")
for s, a in ((z, []), (l, ["-DLIBDEFLATE_BUILD_SHARED_LIB=ON"])):
    subprocess.check_call(["cmake", "-S", str(s), "-B", str(s / "b"), "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", *a], stdout=subprocess.DEVNULL)
    subprocess.check_call(["cmake", "--build", str(s / "b"), "-j4"], stdout=subprocess.DEVNULL)
find = lambda d, pat: next(p for p in (d / "b").rglob(pat) if p.is_file())
zpng, zop = find(z, "zopflipng"), find(z, "zopfli"); L = ctypes.CDLL(str(find(l, "libdeflate.so*")))
L.libdeflate_alloc_compressor.restype = ctypes.c_void_p; L.libdeflate_deflate_compress.restype = ctypes.c_size_t
L.libdeflate_deflate_compress.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
C = L.libdeflate_alloc_compressor(12)
def l12(raw):
    o = ctypes.create_string_buffer(len(raw) + 1000); return L.libdeflate_deflate_compress(C, raw, len(raw), o, len(o))
def idat(b):
    at, o = 8, b""
    while at < len(b):
        n = int.from_bytes(b[at:at + 4], "big")
        if b[at + 4:at + 8] == b"IDAT": o += b[at + 8:at + 8 + n]
        at += 12 + n
    return o[2:-4]
def report(name, pairs):
    over = [(s - r) for s, r, _ in pairs]; lost = [(s, r, n) for s, r, n in pairs if s > r + r // 100 + 4]
    worst = max(pairs, key=lambda p: (p[0] - p[1] - 4) / p[1])
    print(f"ROW {name:28} {len(pairs)} streams, Zopfli/libdeflate-12: mean {sum(p[0] for p in pairs) / sum(p[1] for p in pairs):.4f}, worst {worst[0]}/{worst[1]} of {worst[2]} inflated ({(worst[0] - 4) / worst[1]:.4f}), over the limit {len(lost)} {lost[:4]}", flush=True)
pngs = sorted((p for p in pathlib.Path("/tmp/corpora/game-data/data").rglob("*.png") if p.stat().st_size < 60000), key=lambda p: (zlib.crc32(p.name.encode()), str(p)))[:120]
texts = [p for c in ("sources", "public-text", "docs-office") for p in sorted(pathlib.Path(f"/tmp/corpora/{c}/data").rglob("*")) if p.is_file() and 200 < p.stat().st_size <= 65536]
texts = sorted(texts, key=lambda p: (zlib.crc32(p.name.encode()), str(p)))[:300]
W = B / "w"; W.mkdir(exist_ok=True)
for it in (1, 2, 3, 5, 10, 15, 50):
    def png(i):
        o = W / f"{it}-{i}.png"
        if subprocess.run([str(zpng), f"--iterations={it}", "-y", str(pngs[i]), str(o)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode: return None
        s = idat(o.read_bytes()); raw = zlib.decompress(s, -15); return len(s), l12(raw), len(raw)
    def gz(i):
        raw = texts[i].read_bytes(); s = subprocess.run([str(zop), f"--i{it}", "-c", str(texts[i])], stdout=subprocess.PIPE).stdout
        return len(s) - 18, l12(raw), len(raw)
    with cf.ThreadPoolExecutor(1) as ex: pass
    a = [r for r in map(png, range(len(pngs))) if r]; b = list(map(gz, range(len(texts))))
    report(f"zopflipng, {it} iterations", a)
    report(f"  of those up to 64 KiB", [r for r in a if r[2] <= 65536] or a[:1]); report(f"zopfli, {it} iterations", b)
# What the program finds, before and after, in PNG files that zopflipng made by default.
D = pathlib.Path("/tmp/corpora/zopfli"); D.mkdir(exist_ok=True)
for i, p in enumerate(pngs):
    if p.stat().st_size < 20000: subprocess.run([str(zpng), "-y", str(p), str(D / f"{i:03}.png")], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for i, p in enumerate(texts[:60]): (D / f"{i:03}.gz").write_bytes(subprocess.run([str(zop), "-c", str(p)], stdout=subprocess.PIPE).stdout)
print(len(list(D.iterdir())), "files for the program")

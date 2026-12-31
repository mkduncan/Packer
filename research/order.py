"""order.py <folder>: how much the order of the files is worth inside one solid block. The same files, joined in several orders, each packed by three programs."""
import hashlib, os, pathlib, subprocess, sys
import numpy as np
B = pathlib.Path("stage/baselines").resolve(); W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True)
root = pathlib.Path(sys.argv[1]); label = sys.argv[2]; cap = int(sys.argv[3]) << 20
seen = set(); fs = []
for p in sorted(root.rglob("*")):
    if not p.is_file() or p.is_symlink(): continue
    b = p.read_bytes(); h = hashlib.sha1(b).digest()
    if h in seen or not b or b"\0" in b[:4096]: continue   # text only, every content once, as the program does
    seen.add(h); fs.append((p.relative_to(root).as_posix(), b))
t = 0; keep = []
for f in fs:
    if t + len(f[1]) <= cap: keep.append(f); t += len(f[1])
fs = keep
ext = lambda n: os.path.splitext(n)[1].lower()
def sig(b):
    a = np.frombuffer(b[:262144], np.uint8).astype(np.uint64)
    if len(a) < 12: return np.zeros(64, np.uint64)
    h = np.zeros(len(a) - 7, np.uint64)
    for i in range(8): h = h * np.uint64(0x9E3779B97F4A7C15) + a[i:len(a) - 7 + i] + np.uint64(1)
    h ^= h >> np.uint64(29); h *= np.uint64(0xBF58476D1CE4E5B9); h ^= h >> np.uint64(32)
    out = np.full(64, np.iinfo(np.uint64).max, np.uint64); np.minimum.at(out, (h & np.uint64(63)).astype(np.int64), h); return out
S = np.array([sig(b) for _, b in fs])
def chain(ids):
    left = list(ids); cur = max(left, key=lambda i: len(fs[i][1])); order = [cur]; left.remove(cur)
    recent = [cur]
    while left:
        L = np.array(left); s = np.zeros(len(L))
        for k, r in enumerate(reversed(recent[-4:])): s = np.maximum(s, (S[L] == S[r]).mean(1) * (1 - k * 0.05))
        j = int(np.argmax(s)); cur = left.pop(j); order.append(cur); recent.append(cur)
    return order
n = range(len(fs))
orders = {"path": sorted(n, key=lambda i: fs[i][0]), "extension, path": sorted(n, key=lambda i: (ext(fs[i][0]), fs[i][0])),
          "extension, name": sorted(n, key=lambda i: (ext(fs[i][0]), os.path.basename(fs[i][0]).lower(), fs[i][0])), "extension, size": sorted(n, key=lambda i: (ext(fs[i][0]), len(fs[i][1]))),
          "similarity": chain(n), "random": sorted(n, key=lambda i: hashlib.sha1(fs[i][0].encode()).digest())}
exts = sorted({ext(f[0]) for f in fs}); orders["extension, similarity"] = [i for e in exts for i in chain([k for k in n if ext(fs[k][0]) == e])]
print(f"ROW order {label}: {len(fs)} text files, {t:,} B")
for name, o in orders.items():
    (W / "j").write_bytes(b"".join(fs[i][1] for i in o)); r = []
    for cmd, out in (([B / "7zz", "a", "-t7z", "-mx9", "-m0=LZMA2:d=128m:fb=273", W / "o.7z", W / "j"], "o.7z"), ([B / "7zz", "a", "-t7z", "-mx9", "-m0=PPMd:o=16:mem=256m", W / "o.7z", W / "j"], "o.7z"), ([B / "kanzi", "-c", "-f", "-i", W / "j", "-o", W / "o.knz", "-b", "256m", "-j", "1", "-l", "8"], "o.knz")):
        (W / out).unlink(missing_ok=True); subprocess.run(list(map(str, cmd)), stdout=subprocess.DEVNULL, check=True); r.append((W / out).stat().st_size)
    print(f"ROW order {label:8} {name:24} lzma2 {r[0]:>11,}  ppmd {r[1]:>11,}  kanzi 8 {r[2]:>11,}", flush=True)

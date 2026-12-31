"""pdfimg.py <folder>: raw pictures inside PDF files (FlateDecode, no other filter): what LZMA makes of the plain samples and of the residuals of a 2-D predictor."""
import lzma, pathlib, re, sys, zlib
import numpy as np
F = [{"id": lzma.FILTER_LZMA2, "preset": 9 | lzma.PRESET_EXTREME}]
xz = lambda b: len(lzma.compress(b, format=lzma.FORMAT_RAW, filters=F))
def med(a): # h x w x c, uint8: the residual of the median edge detector
    a = a.astype(np.int16); W = np.zeros_like(a); N = np.zeros_like(a); D = np.zeros_like(a)
    W[:, 1:] = a[:, :-1]; N[1:] = a[:-1]; D[1:, 1:] = a[:-1, :-1]
    lo, hi = np.minimum(W, N), np.maximum(W, N)
    p = np.where(D >= hi, lo, np.where(D <= lo, hi, W + N - D)); return ((a - p) & 255).astype(np.uint8)
t = dict(files=0, streams=0, stored=0, raw=0, xz=0, best=0, stored_all=0, eight=0)
for p in sorted(pathlib.Path(sys.argv[1]).rglob("*.pdf")):
    b = p.read_bytes(); hit = False
    for m in re.finditer(rb"stream\r?\n", b):
        if b[max(0, m.start() - 3):m.start()] == b"end": continue
        d = b[max(0, m.start() - 1200):m.start()]; i = d.rfind(b" obj"); d = d[i:] if i >= 0 else d
        if b"/FlateDecode" not in d and b"/Fl " not in d: continue
        z = zlib.decompressobj()
        try: raw = z.decompress(b[m.end():m.end() + (32 << 20)], 64 << 20)
        except zlib.error: continue
        n = min(len(b) - m.end(), 32 << 20) - len(z.unused_data) if z.eof else 0
        if not n: continue
        t["stored_all"] += n
        g = lambda k: (lambda x: int(x.group(1)) if x else 0)(re.search(k + rb"\s+(\d+)", d))
        w, h, bpc = g(rb"/Width"), g(rb"/Height"), g(rb"/BitsPerComponent")
        if b"/Image" not in d or not w or not h or b"DCTDecode" in d or b"JPXDecode" in d: continue
        hit = True; t["streams"] += 1; t["stored"] += n; t["raw"] += len(raw); a = xz(raw); c = a
        if bpc == 8 and len(raw) >= w * h and b"/Predictor" not in d and b"/Indexed" not in d:
            ch = len(raw) // (w * h)
            if ch in (1, 3, 4):
                x = np.frombuffer(raw, np.uint8, w * h * ch).reshape(h, w, ch); t["eight"] += n
                if ch == 3: x = np.stack([x[..., 0] - x[..., 1], x[..., 1], x[..., 2] - x[..., 1]], -1)
                c = min(a, xz(med(x).tobytes()))
        t["xz"] += a; t["best"] += c
    t["files"] += hit
print("ROW pdf pictures:", " ".join(f"{k} {v:,}" for k, v in t.items()))

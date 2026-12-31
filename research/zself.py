"""zself.py: zlib's own output at every level must need next to no corrections."""
import glob, os, pathlib, subprocess, zlib
d = pathlib.Path("/tmp/zs"); d.mkdir(exist_ok=True)
data = b"".join(open(f, "rb").read() for f in ("docs/decision-log.md", "src/engine/optimizer.cpp"))[:600000]
for l in range(1, 10):
    for m in (8, 9):
        c = zlib.compressobj(l, 8, -15, m); (d / f"z{l}m{m}").write_bytes(c.compress(data) + c.flush())
for n, a in (("fixed", (6, 8, -15, 8, zlib.Z_FIXED)), ("huff", (6, 8, -15, 8, zlib.Z_HUFFMAN_ONLY)), ("rle", (6, 8, -15, 8, zlib.Z_RLE)), ("stored", (0, 8, -15)), ("small-window", (9, 8, -12))):
    c = zlib.compressobj(*a); (d / n).write_bytes(c.compress(data) + c.flush())
c = zlib.compressobj(6, 8, -15); b = b""
for i in range(0, len(data), 50000): b += c.compress(data[i:i + 50000]) + c.flush(zlib.Z_SYNC_FLUSH)
(d / "sync").write_bytes(b + c.flush())
c = zlib.compressobj(6, 8, -15); (d / "empty").write_bytes(c.flush()); c = zlib.compressobj(6, 8, -15); (d / "one").write_bytes(c.compress(b"a") + c.flush())
subprocess.run(["/tmp/dfx-bin", "t", *sorted(map(str, d.iterdir()))])

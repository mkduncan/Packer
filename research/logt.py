"""logt.py <file>: what taking log lines apart is worth. Each line becomes a template (its words) and values (every token that holds a digit); values lie in one column for each place of each template.
Undone and compared. Then the parts go through the program's own kinds of codec."""
import collections, os, pathlib, re, subprocess, sys
B = pathlib.Path("stage/baselines").resolve(); W = pathlib.Path("/tmp/work"); W.mkdir(exist_ok=True)
raw = open(sys.argv[1], "rb").read(); lines = raw.split(b"\n")
tok = re.compile(rb"[A-Za-z0-9_.\-+]*[0-9][A-Za-z0-9_.\-+]*"); hexa = re.compile(rb"[0-9]+")
def forward(split_numbers):
    ids = {}; order = []; cols = collections.defaultdict(list); names = []
    rx = hexa if split_numbers else tok
    for l in lines:
        v = rx.findall(l); t = rx.sub(b"\x01", l)
        if b"\x01" in l: t, v = l.replace(b"\x01", b"\x02\x01"), []   # never seen in these files; kept apart all the same
        i = ids.get(t)
        if i is None: i = ids[t] = len(names); names.append(t)
        order.append(i)
        for k, x in enumerate(v): cols[i, k].append(x)
    return names, order, cols
def undo(names, order, cols):
    at = collections.Counter(); out = []
    for i in order:
        parts = names[i].split(b"\x01"); n = at[i]; at[i] += 1
        o = parts[0]
        for k, p in enumerate(parts[1:]): o += cols[i, k][n] + p
        out.append(o)
    return b"\n".join(out)
def vid(i): 
    r = bytearray()
    while i > 127: r.append(i & 127 | 128); i >>= 7
    r.append(i); return bytes(r)
def pack(data):
    (W / "j").write_bytes(data); r = {}
    for n, cmd, out in (("lzma2", [B / "7zz", "a", "-t7z", "-mx9", "-m0=LZMA2:d=128m:fb=273", W / "o.7z", W / "j"], "o.7z"), ("ppmd8", [B / "7zz", "a", "-t7z", "-mx9", "-m0=PPMd:o=8:mem=256m", W / "o.7z", W / "j"], "o.7z"),
                        ("bsc", [B / "bsc", "e", W / "j", W / "o.bsc", "-b1000", "-e1"], "o.bsc"), ("kanzi9", [B / "kanzi", "-c", "-f", "-i", W / "j", "-o", W / "o.knz", "-b", "256m", "-j", "1", "-l", "9"], "o.knz"),
                        ("cm", ["/tmp/cm", "e", W / "j", "1,2,3,4,5,6,8,w,ww,c,u,a,p,l,ord,lr40,mm8"], None)):
        if out: (W / out).unlink(missing_ok=True)
        p = subprocess.run(list(map(str, cmd)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        r[n] = (W / out).stat().st_size if out else int(p.stdout.split()[2])
    return r
base = pack(raw); print("ROW logs as they are", len(raw), base, flush=True)
for split in (False, True):
    names, order, cols = forward(split); assert undo(names, order, cols) == raw
    big = [i for i, n in collections.Counter(order).items() if n >= 8]
    t = b"\n".join(names); o = b"".join(vid(i) for i in order); c = b"\n".join(b"\n".join(cols[k]) for k in sorted(cols))
    a, b, d = pack(t), pack(o), pack(c)
    print(f"ROW templates ({'numbers' if split else 'tokens with a digit'}): {len(names)} templates of {len(lines)} lines, {len(big)} used 8 times or more; {len(cols)} columns; texts {len(t):,}, order {len(o):,}, values {len(c):,}; undone equal")
    print("    templates", a, "\n    order    ", b, "\n    values   ", d)
    s = {k: a[k] + b[k] + d[k] for k in a}; best = min(a.values()) + min(b.values()) + min(d.values())
    print(f"ROW   sums {s}; best of each {best:,}; best before {min(base.values()):,}", flush=True)

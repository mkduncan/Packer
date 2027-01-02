"""mk.py <corpora> <out>: one file for each kind of content. Exploration for item 7."""
import csv, io, pathlib, struct, sys, tarfile, urllib.request, zipfile, zlib, lzma, gzip, array, hashlib
C, O = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]); O.mkdir(parents=True, exist_ok=True)
CAP = 6 << 20
def get(u):
    r = urllib.request.urlopen(urllib.request.Request(u, headers={"User-Agent": "packer-experiment"}), timeout=120).read()
    print("FETCH", u, len(r), hashlib.sha256(r).hexdigest()); return r
def put(n, b, cap=CAP):
    b = bytes(b[:cap]); (O / n).write_bytes(b); print("KIND", n, len(b), hashlib.sha256(b).hexdigest()[:16])
def find(corpus, name):
    return next(p for p in (C / corpus).rglob(name))
def t(f):
    try: f()
    except Exception as e: print("FAILED", f.__name__, repr(e))
def texts():
    d = find("silesia", "dickens").read_bytes(); put("text-en", d)
    put("utf16-en", b"\xff\xfe" + d.decode("latin-1").encode("utf-16-le"))
    put("text-xml", find("silesia", "xml").read_bytes()); put("text-html", find("silesia", "webster").read_bytes()); put("text-pl", find("silesia", "reymont").read_bytes())
def source():
    b = b"".join(p.read_bytes() for p in sorted((C / "sources").rglob("*.[ch]")))
    put("source-c", b)
def programs():
    put("x86", find("silesia", "ooffice").read_bytes())
    z = tarfile.open(fileobj=io.BytesIO(get("https://github.com/mkduncan/Packer/releases/download/v0.9.0/packer-0.9.0-linux-x64.tar.gz")))
    put("x64", max((z.extractfile(m).read() for m in z if m.isfile()), key=len), 8 << 20)
    z = tarfile.open(fileobj=io.BytesIO(get("https://github.com/mkduncan/Packer/releases/download/v0.9.0/packer-0.9.0-macos-arm64.tar.gz")))
    put("arm64-macho", max((z.extractfile(m).read() for m in z if m.isfile()), key=len), 8 << 20)
def deb(u, n):
    b = get(u); pos = 8
    while pos < len(b):
        name = b[pos:pos+16].decode().strip().rstrip("/"); size = int(b[pos+48:pos+58]); body = b[pos+60:pos+60+size]; pos += 60 + size + (size & 1)
        if name.startswith("data.tar"):
            raw = lzma.decompress(body) if name.endswith("xz") else gzip.decompress(body) if name.endswith("gz") else body
            tf = tarfile.open(fileobj=io.BytesIO(raw)); put(n, max((tf.extractfile(m).read() for m in tf if m.isfile() and m.name.endswith("bin/bash")), key=len))
def debs():
    A = "https://archive.debian.org/debian/pool/main/b/bash/bash_4.2+dfsg-0.1+deb7u3_"
    for a, n in (("i386", "elf-i386"), ("armel", "elf-arm"), ("armhf", "elf-thumb"), ("powerpc", "elf-ppc"), ("sparc", "elf-sparc"), ("ia64", "elf-ia64")):
        try: deb(A + a + ".deb", n)
        except Exception as e: print("FAILED", a, repr(e))
    D = "https://deb.debian.org/debian/pool/main/b/bash/bash_5.2.37-2+b10_"
    for a in ("arm64", "riscv64", "ppc64el"):
        try: deb(D + a + ".deb", "elf-" + a)
        except Exception as e: print("FAILED", a, repr(e))
def npy(descr, shape, body, fortran=False):
    h = "{'descr': '%s', 'fortran_order': %s, 'shape': (%s), }" % (descr, fortran, ", ".join(map(str, shape)) + ("," if len(shape) == 1 else ""))
    h = h + " " * (63 - (10 + len(h)) % 64) + "\n"
    return b"\x93NUMPY\x01\x00" + struct.pack("<H", len(h)) + h.encode() + body
def tables():
    for f in ("nbaallelo.csv", "urbanization-census-tract.csv", "surnames.csv", "quasi_winshares.csv", "raw_polls.csv"):
        rows = list(csv.reader(io.StringIO(find("tables", f).read_text("utf-8", "replace")))); head, rows = rows[0], rows[1:]
        ints, flts = [], []
        for i in range(len(head)):
            col = [r[i] if i < len(r) else "" for r in rows]
            try: v = [int(x) for x in col]; assert max(v) < 2**31 and min(v) >= -2**31; ints.append(v); continue
            except Exception: pass
            try: flts.append([float(x) for x in col])
            except Exception: pass
        print("TABLE", f, len(rows), "rows", len(ints), "int", len(flts), "float"); s = f[:4]
        if len(ints) > 2:
            put(f"i32r-{s}", npy("<i4", (len(rows), len(ints)), array.array("i", [v for r in zip(*ints) for v in r]).tobytes()))
            put(f"i32c-{s}", npy("<i4", (len(rows), len(ints)), array.array("i", [v for c in ints for v in c]).tobytes(), True))
        if len(flts) > 1:
            put(f"f64r-{s}", npy("<f8", (len(rows), len(flts)), array.array("d", [v for r in zip(*flts) for v in r]).tobytes()))
            put(f"f64c-{s}", npy("<f8", (len(rows), len(flts)), array.array("d", [v for c in flts for v in c]).tobytes(), True))
            put(f"f32r-{s}", npy("<f4", (len(rows), len(flts)), array.array("f", [v for r in zip(*flts) for v in r]).tobytes()))
def silesia():
    for n in ("sao", "x-ray", "mr", "osdb", "nci"): put("sil-" + n, find("silesia", n).read_bytes())
def fonts():
    z = zipfile.ZipFile(io.BytesIO(get("https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-fonts-ttf-2.37.zip")))
    put("ttf-dejavu", b"".join(z.read(n) for n in sorted(z.namelist()) if n.endswith(".ttf")), 12 << 20)
    z = zipfile.ZipFile(io.BytesIO(get("https://github.com/adobe-fonts/source-serif/releases/download/4.005R/source-serif-4.005_Desktop.zip")))
    put("otf-serif", b"".join(z.read(n) for n in sorted(z.namelist()) if n.endswith(".otf")), 8 << 20)
    put("ttf-serif", b"".join(z.read(n) for n in sorted(z.namelist()) if n.endswith(".ttf")), 8 << 20)
def sound():
    fs = sorted((C / "wav-cc0").rglob("*.wav"))
    for p in fs: print("WAV", p.name, p.stat().st_size)
    put("wav16", next(p for p in fs if "02-44k1" in p.name).read_bytes()); put("wav24", next(p for p in fs if "24b" in p.name).read_bytes())
def unpng(b):
    pos, idat = 8, b""
    while pos < len(b):
        n = struct.unpack(">I", b[pos:pos+4])[0]; k = b[pos+4:pos+8]; d = b[pos+8:pos+8+n]; pos += 12 + n
        if k == b"IHDR": w, h, dep, ct, _, _, il = struct.unpack(">IIBBBBB", d)
        if k == b"IDAT": idat += d
    if dep != 8 or ct != 2 or il: return None
    r = zlib.decompress(idat); s = 3 * w; prev = bytearray(s); rows = []
    for y in range(h):
        f = r[y*(s+1)]; L = bytearray(r[y*(s+1)+1:(y+1)*(s+1)])
        for i in range(s):
            a = L[i-3] if i >= 3 else 0; u = prev[i]; c = prev[i-3] if i >= 3 else 0
            if f == 1: L[i] = (L[i] + a) & 255
            elif f == 2: L[i] = (L[i] + u) & 255
            elif f == 3: L[i] = (L[i] + (a + u) // 2) & 255
            elif f == 4:
                p = a + u - c; pa, pb, pc = abs(p - a), abs(p - u), abs(p - c)
                L[i] = (L[i] + (a if pa <= pb and pa <= pc else u if pb <= pc else c)) & 255
        rows.append(L); prev = L
    return w, h, rows
def bmp():
    best = []
    for p in sorted((C / "game-data").rglob("*.png"), key=lambda p: (-p.stat().st_size, str(p))):
        b = p.read_bytes()
        if b[24] == 8 and b[25] == 2: best.append(p)
    print("PNG rgb", len(best), [(p.name, p.stat().st_size) for p in best[:5]])
    for p in best[:3]:
        r = unpng(p.read_bytes())
        if not r: continue
        w, h, rows = r; pad = -3 * w % 4; body = b""
        for L in reversed(rows):
            q = bytearray(L); q[0::3], q[2::3] = L[2::3], L[0::3]; body += bytes(q) + b"\0" * pad
        put("bmp24-" + str(best.index(p)), b"BM" + struct.pack("<IHHI", 54 + len(body), 0, 0, 54) + struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(body), 2835, 2835, 0, 0) + body)
def dna():
    z = tarfile.open(fileobj=io.BytesIO(get("https://hgdownload.soe.ucsc.edu/goldenPath/sacCer3/bigZips/chromFa.tar.gz")))
    put("dna-fasta", b"".join(z.extractfile(m).read() for m in sorted((m for m in z if m.isfile()), key=lambda m: m.name)))
for f in (texts, source, programs, debs, tables, silesia, fonts, sound, bmp, dna): t(f)

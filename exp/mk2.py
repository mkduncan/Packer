"""mk2.py <in> <out> <corpora>: more files for the second grid, from those of mk.py"""
import pathlib, struct, sys, array
I, O, C = map(pathlib.Path, sys.argv[1:4]); O.mkdir(parents=True, exist_ok=True)
def put(n, b): (O / n).write_bytes(bytes(b)); print("KIND2", n, len(b))
put("elf-ia64", (I / "elf-ia64").read_bytes())
for k in range(3):
    b = (I / f"bmp24-{k}").read_bytes(); w, h = struct.unpack("<ii", b[18:26]); s = (3 * w + 3) // 4 * 4; out = bytearray(b[:54]); out[28] = 32
    for y in range(abs(h)):
        r = b[54 + y * s:54 + y * s + 3 * w]; q = bytearray(4 * (len(r) // 3)); q[0::4], q[1::4], q[2::4] = r[0::3], r[1::3], r[2::3]; q[3::4] = b"\xff" * (len(r) // 3); out += q
    put(f"bmp32-{k}", out)
def head(b): n = struct.unpack("<H", b[8:10])[0]; return b[:10 + n], b[10 + n:]
for n in ("i32r-nbaa", "i32c-nbaa", "i32r-quas", "i32c-quas", "i32r-raw_"):
    h, b = head((I / n).read_bytes()); a = array.array("i"); a.frombytes(b[:len(b) // 4 * 4]); put(n.replace("i32", "i64"), h.replace(b"<i4", b"<i8") + array.array("q", a).tobytes())
for n in ("f64r-nbaa", "f64c-urba", "f64r-quas", "i32r-nbaa", "i32c-quas", "f32r-nbaa", "wav16"):
    b = (I / n).read_bytes(); w = 2 if n == "wav16" else int(n[1:3]) // 8; b = b[:len(b) // w * w]; put(f"sh-{n}", b"".join(b[i::w] for i in range(w)))
for n in ("x86", "x64", "elf-i386"):
    b = (I / n).read_bytes(); call, jump, i = bytearray(), bytearray(), 0
    while i + 5 <= len(b):
        o = b[i]; j = o == 0x0F and (b[i + 1] & 0xF0) == 0x80
        if j: i += 1
        if o in (0xE8, 0xE9) or j:
            if b[i + 4] in (0, 255): d = (struct.unpack("<i", b[i + 1:i + 5])[0] + i + 5) & 0xFFFFFFFF; (call if o == 0xE8 else jump).extend(struct.pack(">I", d)); i += 5; continue
        i += 1
    put(f"call-{n}", call); put(f"jump-{n}", jump)
t = sorted((C / "tables").rglob("*.*"), key=lambda p: p.name)
for p in t:
    if p.name != "manifest.json": put("tab-" + p.name, p.read_bytes()[:6 << 20])

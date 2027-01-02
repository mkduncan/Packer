"""mk3.py <in> <out>: programs behind LZMA's own BCJ filters, and more programs, for Kanzi's chains."""
import io, lzma, pathlib, sys, tarfile, urllib.request, zipfile
I, O = map(pathlib.Path, sys.argv[1:3]); O.mkdir(parents=True, exist_ok=True)
def put(n, b): (O / n).write_bytes(bytes(b)); print("KIND3", n, len(b))
P = "https://github.com/mkduncan/Packer/releases/download/v0.9.0/packer-0.9.0-"
def get(u): return urllib.request.urlopen(urllib.request.Request(u, headers={"User-Agent": "packer-experiment"}), timeout=120).read()
def biggest(u):
    b = get(u)
    if u.endswith("zip"):
        z = zipfile.ZipFile(io.BytesIO(b)); return z.read(max(z.infolist(), key=lambda i: i.file_size))
    z = tarfile.open(fileobj=io.BytesIO(b)); return max((z.extractfile(m).read() for m in z if m.isfile()), key=len)
for n, u in (("win-x64", P + "windows-x64.zip"), ("mac-x64", P + "macos-x64.tar.gz"), ("linux-arm64", P + "linux-arm64.tar.gz")):
    try: put(n, biggest(u)[:8 << 20])
    except Exception as e: print("FAILED", n, repr(e))
F = {"x86": lzma.FILTER_X86, "x64": lzma.FILTER_X86, "elf-i386": lzma.FILTER_X86, "win-x64": lzma.FILTER_X86, "mac-x64": lzma.FILTER_X86, "elf-arm": lzma.FILTER_ARM, "elf-thumb": lzma.FILTER_ARMTHUMB, "elf-ppc": lzma.FILTER_POWERPC, "elf-sparc": lzma.FILTER_SPARC}
L = {"id": lzma.FILTER_LZMA2, "preset": 0}
for n, f in F.items():
    p = (O / n) if (O / n).exists() else (I / n)
    if not p.exists(): continue
    b = p.read_bytes(); put(n + "+bcj", lzma.decompress(lzma.compress(b, lzma.FORMAT_RAW, filters=[{"id": f}, L]), lzma.FORMAT_RAW, filters=[L]))
for n in ("x86", "x64", "elf-i386", "elf-arm64", "arm64-macho", "source-c", "ttf-dejavu", "otf-serif", "ttf-serif", "text-html", "wav16", "bmp24-0", "bmp24-1", "bmp24-2"): put(n, (I / n).read_bytes())

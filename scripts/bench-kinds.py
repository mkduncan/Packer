#!/usr/bin/env python3
"""Measure the settings that LZMA, Brotli, and Kanzi have for kinds of content (D-0117).

Files of each kind, made from the corpora of bench-corpus.py and from pinned downloads, are packed by
each method three times, without filters or transforms: with its general setting, with the special one
named here, and with what the content decides. The table (docs/benchmarks.md) shows all three, also where
nothing was gained. The script fails when a special setting that saves 0.1% is not used, unless EXCEPT
says why, or when what the content decides makes a kind more than 0.02% larger than the general setting.

usage: bench-kinds.py --packer PROGRAM --corpora DIR [--cache DIR] [--markdown FILE] [--only KIND...]
The corpora needed are silesia, sources, tables, wav-cc0, and game-data.
"""
from __future__ import annotations

import argparse
import array
import csv
import gzip
import hashlib
import importlib.util
import io
import json
import lzma
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

MIB = 1 << 20
DEBIAN_OLD = "https://archive.debian.org/debian/pool/main/b/bash/bash_4.2+dfsg-0.1+deb7u3_"
DEBIAN = "https://snapshot.debian.org/archive/debian/20261215T000000Z/pool/main/b/bash/bash_5.2.37-2+b10_"
PACKER = "https://github.com/mkduncan/Packer/releases/download/v0.9.0/packer-0.9.0-"
DOWNLOADS = {
    "x64": (PACKER + "linux-x64.tar.gz", "af74b9baf31acebb9e7c44d7afd6507a4f358a5e8b453c2c862095f374a4cf6d"),
    "x64-windows": (PACKER + "windows-x64.zip", "e37aa269ebd17ff34bb99bab10bd34f2fddf4125566d2f660780fb3d10576e4e"),
    "arm64": (PACKER + "macos-arm64.tar.gz", "c26db1ecbecfdb39a079c20aac4632675bc16d3148edfb969945445e35fde0df"),
    "arm": (DEBIAN_OLD + "armel.deb", "50d60485a41f2c27bd1af7e02fcbedcaeb9cd3b074a3f37dd7e234446925cff8"),
    "thumb": (DEBIAN_OLD + "armhf.deb", "d368d3ff7c0ffe10c359bc3787d5afa904ca6b8805b58216ca1a4b800f144c35"),
    "powerpc": (DEBIAN_OLD + "powerpc.deb", "b3998f2404d34df1b2b1b3c878d03cedcf9c33b6e75ed2da37103ec3e524b92c"),
    "sparc": (DEBIAN_OLD + "sparc.deb", "d8296ca90db503cb55812db972a25718fa351f4a340ed7d4d1cfd5d0bfe06596"),
    "ia64": (DEBIAN_OLD + "ia64.deb", "916a006380ba9cc721e0b68533c007ccef12613277cc884c89e43b118a9b77cc"),
    "riscv": (DEBIAN + "riscv64.deb", "78b98784fea9e30fa1310aab8aef3784ee5a5f283293abc42fed9c50458acf6f"),
    "dejavu": ("https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-fonts-ttf-2.37.zip",
               "7576310b219e04159d35ff61dd4a4ec4cdba4f35c00e002a136f00e96a908b0a"),
    "serif": ("https://github.com/adobe-fonts/source-serif/releases/download/4.005R/source-serif-4.005_Desktop.zip",
              "549fdb8f9a682bd06944298621404969f6de77c2e422ff3b8244a1dcd6a0c425"),
    "yeast": ("https://hgdownload.soe.ucsc.edu/goldenPath/sacCer3/bigZips/chromFa.tar.gz",
              "7538d736aa80168448819c75faf299abe6672061fa38a4606fec8ca4f575c35d"),
}


class Source:
    def __init__(self, corpora: Path, cache: Path) -> None:
        self.corpora, self.cache = corpora, cache
        spec = importlib.util.spec_from_file_location("bench_corpus", Path(__file__).with_name("bench-corpus.py"))
        self.corpus = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.corpus)

    def read(self, corpus: str, name: str) -> bytes:
        return next(p for p in sorted((self.corpora / corpus).rglob(name))).read_bytes()

    def fetch(self, key: str) -> bytes:
        url, digest = DOWNLOADS[key]
        return self.corpus.fetch_verified(url, digest, self.cache / "kinds" / key).read_bytes()

    def largest(self, key: str) -> bytes:
        """The largest program in an archive of a release, or Bash in a Debian package."""
        data = self.fetch(key)
        if data.startswith(b"PK"):
            with zipfile.ZipFile(io.BytesIO(data)) as z:
                return z.read(max(z.infolist(), key=lambda m: m.file_size))
        want = ""
        if data.startswith(b"!<arch>\n"):
            at, want = 8, "bin/bash"
            while data[at:at + 8] != b"data.tar":
                size = int(data[at + 48:at + 58])
                at += 60 + size + (size & 1)
            body = data[at + 60:at + 60 + int(data[at + 48:at + 58])]
            data = lzma.decompress(body) if body.startswith(b"\xfd7zXZ") else gzip.decompress(body)
        with tarfile.open(fileobj=io.BytesIO(data)) as t:
            files = [m for m in t if m.isfile() and m.name.endswith(want)]
            return t.extractfile(max(files, key=lambda m: m.size)).read()

    def fonts(self, key: str, suffix: str) -> bytes:
        with zipfile.ZipFile(io.BytesIO(self.fetch(key))) as z:
            return b"".join(z.read(n) for n in sorted(z.namelist()) if n.endswith(suffix))

    def code(self) -> bytes:
        return b"".join(p.read_bytes() for p in sorted((self.corpora / "sources").rglob("*.[ch]")))

    def xml(self) -> bytes:
        """The documents of a tar file of XML."""
        with tarfile.open(fileobj=io.BytesIO(self.read("silesia", "xml"))) as t:
            return b"".join(t.extractfile(m).read() for m in t if m.isfile() and m.name.endswith(".xml"))

    def dna(self) -> bytes:
        with tarfile.open(fileobj=io.BytesIO(self.fetch("yeast"))) as t:
            return b"".join(t.extractfile(m).read() for m in sorted((m for m in t if m.isfile()), key=lambda m: m.name))

    def table(self, name: str, type_code: str, by_column: bool) -> bytes:
        """The columns of a CSV table that hold numbers of this type, as a NumPy file; nothing if none do."""
        rows = list(csv.reader(io.StringIO(self.read("tables", name).decode("utf-8", "replace"))))
        columns = []
        for i in range(len(rows[0])):
            cells = [r[i] if i < len(r) else "" for r in rows[1:]]
            try:
                whole = [int(x) for x in cells]
                if type_code in "iq" and min(whole) >= -(2**31) and max(whole) < 2**31:
                    columns.append(whole)
                continue
            except ValueError:
                pass
            if type_code in "fd":
                try:
                    columns.append([float(x) for x in cells])
                except ValueError:
                    pass
        if not columns:
            return b""
        values = [v for c in columns for v in c] if by_column else [v for r in zip(*columns) for v in r]
        kind = {"i": "<i4", "q": "<i8", "f": "<f4", "d": "<f8"}[type_code]
        head = f"{{'descr': '{kind}', 'fortran_order': {by_column}, 'shape': ({len(columns[0])}, {len(columns)}), }}"
        head += " " * (63 - (10 + len(head)) % 64) + "\n"
        return b"\x93NUMPY\x01\x00" + struct.pack("<H", len(head)) + head.encode() + array.array(type_code, values).tobytes()

    def bitmap(self, name: str, bits: int) -> bytes:
        """An RGB picture of the game-data corpus as a BMP file with 24 or 32 bits for a pixel."""
        width, height, rows = unpng(self.read("game-data", name))
        body = b""
        for line in reversed(rows):
            n = bits // 8
            row = bytearray(b"\xff") * (n * width)
            row[0::n], row[1::n], row[2::n] = line[2::3], line[1::3], line[0::3]
            body += bytes(row) + b"\0" * (-n * width % 4)
        return (b"BM" + struct.pack("<IHHI", 54 + len(body), 0, 0, 54)
                + struct.pack("<IiiHHIIiiII", 40, width, height, 1, bits, 0, len(body), 2835, 2835, 0, 0) + body)


def unpng(data: bytes) -> tuple[int, int, list[bytearray]]:
    """The rows of an 8-bit RGB PNG file that is not interlaced."""
    at, packed, width, height = 8, b"", 0, 0
    while at < len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + size]
        at += 12 + size
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlaced = struct.unpack(">IIBBBBB", body)
            if (depth, colour, interlaced) != (8, 2, 0):
                sys.exit("not an 8-bit RGB picture")
        elif kind == b"IDAT":
            packed += body
    plain, stride = zlib.decompress(packed), 3 * width
    rows, above = [], bytearray(stride)
    for y in range(height):
        kind = plain[y * (stride + 1)]
        line = bytearray(plain[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a, b, c = (line[i - 3], above[i], above[i - 3]) if i >= 3 else (0, above[i], 0)
            if kind == 4:
                p = a + b - c
                near = min((abs(p - a), 0, a), (abs(p - b), 1, b), (abs(p - c), 2, c))[2]
            else:
                near = (0, a, b, (a + b) // 2)[kind]
            line[i] = (line[i] + near) & 255
        rows.append(line)
        above = line
    return width, height, rows


TABLES = ("nbaallelo.csv", "quasi_winshares.csv", "raw_polls.csv", "surnames.csv", "urbanization-census-tract.csv")
PICTURES = ("stk_generic_oldbricks_a.png", "stktex_generic_WoodB.png", "stktex_treeBark_a.png")
TEXT, TAGS, WORDS = "lc=4,lp=0,pb=0", "lc=3,lp=0,pb=0", "lc=2,lp=2,pb=2"
INTEGERS, REALS, ROWS = "lc=1,lp=2,pb=1", "lc=0,lp=4,pb=3", "npostfix=3,ndirect=120"


def numbers(type_code: str):
    return lambda s: [(f"{i}{t}.npy", data) for t in TABLES for i, by_column in enumerate((False, True))
                      if (data := s.table(t, type_code, by_column))]


def shorts(s: Source) -> list[tuple[str, bytes]]:
    """Two pictures of medicine with 16 bits for a pixel, as NumPy files."""
    files = []
    for name in ("mr", "x-ray"):
        data = s.read("silesia", name)
        head = f"{{'descr': '<i2', 'fortran_order': False, 'shape': ({len(data) // 2},), }}".ljust(117) + "\n"
        files.append((name + ".npy", b"\x93NUMPY\x01\x00" + struct.pack("<H", 118) + head.encode() + data[:len(data) & ~1]))
    return files


def one(name: str, make):
    return lambda s: [(name, make(s))]


# For each kind its files, of which the first 8 MiB are packed, and the special setting for LZMA, for Brotli
# up to quality 9, for Brotli from 10 on, and for Kanzi: the value of `content` for each of the levels 1 to 7.
# They are the best that a grid of settings found for these files and others of the kind.
KINDS = {
    "English text": (one("a.txt", lambda s: s.read("silesia", "dickens")), TEXT, "mode=1", "mode=1", "2222222"),
    "Dictionary, HTML": (one("a.html", lambda s: b"<html>" + s.read("silesia", "webster")), TAGS, "mode=1", "mode=1", "2222666"),
    "XML": (one("a.xml", lambda s: s.xml()), TAGS, "mode=1", "mode=1", "2222222"),
    "C source code": (one("a.c", lambda s: s.code()), TEXT, "mode=1", "mode=1", "2222666"),
    "CSV tables": (lambda s: [(t, s.read("tables", t)) for t in TABLES], "lc=4,lp=0,pb=1", "mode=1", "mode=1", "2222222"),
    "UTF-16 text": (one("a.txt", lambda s: b"\xff\xfe" + s.read("silesia", "dickens").decode("latin-1").encode("utf-16-le")),
                    "lc=3,lp=1,pb=1", "npostfix=1", "mode=1", "2222222"),
    "DNA, FASTA": (one("a.fa", lambda s: s.dna()), TEXT, "mode=1", "mode=1", "5556555"),
    "TrueType fonts": (lambda s: [("a.ttf", s.fonts("dejavu", ".ttf")), ("b.ttf", s.fonts("serif", ".ttf"))],
                       "lc=3,lp=0,pb=1", "mode=2", "mode=2", "6666666"),
    "OpenType fonts": (one("a.otf", lambda s: s.fonts("serif", ".otf")), "lc=3,lp=0,pb=1", "mode=2", "mode=2", "6666666"),
    "x86 code, 32 bits": (one("a.dll", lambda s: s.read("silesia", "ooffice")), "lc=4,lp=0,pb=2",
                          "npostfix=3,ndirect=16", "mode=2", "3333333"),
    "x86 code, 64 bits": (lambda s: [("a", s.largest("x64")), ("b.exe", s.largest("x64-windows"))], "lc=4,lp=0,pb=2",
                          "npostfix=3,ndirect=16", "mode=2", "3333333"),
    "ARM64 code": (one("a", lambda s: s.largest("arm64")), WORDS, "npostfix=3", "mode=2", "3333333"),
    "ARM code": (one("a", lambda s: s.largest("arm")), WORDS, "npostfix=2", "mode=2", "6666666"),
    "ARM Thumb code": (one("a", lambda s: s.largest("thumb")), "lc=3,lp=1,pb=1", "npostfix=2", "mode=2", "6666666"),
    "PowerPC code": (one("a", lambda s: s.largest("powerpc")), WORDS, "npostfix=2", "mode=2", "6666666"),
    "SPARC code": (one("a", lambda s: s.largest("sparc")), WORDS, "npostfix=2", "mode=2", "6666666"),
    "IA-64 code": (one("a", lambda s: s.largest("ia64")), "lc=0,lp=4,pb=4", "npostfix=3", "mode=2", "6666666"),
    "RISC-V code": (one("a", lambda s: s.largest("riscv")), "lc=3,lp=1,pb=1", "npostfix=3", "mode=2", "6666666"),
    "16-bit integers": (shorts, "lc=1,lp=1,pb=1", "npostfix=1", "mode=2", "4444446"),
    "32-bit integers": (numbers("i"), INTEGERS, ROWS, "mode=2", "4466666"),
    "64-bit integers": (numbers("q"), INTEGERS, ROWS, "mode=2", "4466666"),
    "32-bit floating-point": (numbers("f"), REALS, ROWS, "mode=2", "4444444"),
    "64-bit floating-point": (numbers("d"), REALS, ROWS, "mode=2", "6666666"),
    "Sound, 16 bits": (one("a.wav", lambda s: s.read("wav-cc0", "*02-44k1*.wav")), "lc=0,lp=1,pb=1", "npostfix=1",
                       "mode=2", "4444444"),
    "Sound, 24 bits": (one("a.wav", lambda s: s.read("wav-cc0", "*24b*.wav")), TEXT, "npostfix=1", "mode=2", "4444444"),
    "Bitmaps, 24 bits": (lambda s: [(f"{i}.bmp", s.bitmap(n, 24)) for i, n in enumerate(PICTURES)], TEXT, "npostfix=1",
                         "mode=2", "4444444"),
    "Bitmaps, 32 bits": (lambda s: [(f"{i}.bmp", s.bitmap(n, 32)) for i, n in enumerate(PICTURES)], "lc=4,lp=0,pb=2", ROWS,
                         "mode=2", "4444666"),
}
GENERAL = {"lzma2": "lc=3,lp=0,pb=2", "brotli": "mode=0,npostfix=0,ndirect=0", "kanzi": "content=1"}
METHODS = {
    "LZMA2, preset 6": ("lzma2", "preset=6", 1),
    "LZMA2, preset 9": ("lzma2", "preset=9", 1),
    "Brotli 5": ("brotli", "quality=5", 2),
    "Brotli 9": ("brotli", "quality=9", 2),
    "Brotli 10": ("brotli", "quality=10", 3),
    "Brotli 11": ("brotli", "quality=11", 3),
    **{f"Kanzi {n}": ("kanzi", f"level={n}", 4) for n in range(1, 8)},
}
CONTENTS = {"2": "text", "3": "programs", "4": "samples", "5": "DNA", "6": "binary"}
# Kinds and methods where a special setting saves more than 0.1% and is not used, and why.
EXCEPT = {("TrueType fonts", "Brotli 10"): "OpenType fonts get larger"}


def pack(packer: str, files: list[Path], codec: str, settings: str, work: Path) -> tuple[int, str]:
    """The bytes of the packed blocks, and the settings that the content decided."""
    out = work / "a.pkra"
    command = [packer, "create", str(out), *map(str, files), "--profile", "Balanced", "--codec", codec, "--json",
               "--deterministic", "--no-security", "--no-verify", "--threads", "1", "--set", "resources.max_nesting_depth=0"]
    for setting in filter(None, settings.split(",")):
        command += ["--set", f"codecs.{codec}.{setting}"]
    run = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
    if run.returncode:
        sys.exit(f"{' '.join(command)}: {run.stderr.strip()}")
    blocks = json.loads(run.stdout)["decisions"]
    out.unlink()
    return sum(b["stored_cost"] for b in blocks), "; ".join(sorted({b["setting"] for b in blocks if b.get("setting")}))


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--packer", required=True)
    p.add_argument("--corpora", type=Path, required=True)
    p.add_argument("--cache", type=Path, default=Path(".bench-cache"))
    p.add_argument("--markdown", type=Path)
    p.add_argument("--only", nargs="*")
    args = p.parse_args()
    source = Source(args.corpora, args.cache)
    jobs, rows = [], []
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor() as pool:
        for k, (kind, (make, *special)) in enumerate(KINDS.items()):
            if args.only and kind not in args.only:
                continue
            folder = Path(tmp) / str(k)
            folder.mkdir()
            files = []
            for name, data in make(source):
                files.append(folder / name)
                files[-1].write_bytes(data[:8 * MIB])
            for m, (method, (codec, level, column)) in enumerate(METHODS.items()):
                named = special[column - 1]
                if codec == "kanzi":
                    named = "content=" + named[int(level[-1]) - 1]
                runs = []
                for i, setting in enumerate((GENERAL[codec], named, "")):
                    work = folder / f"{m}-{i}"
                    work.mkdir()
                    runs.append(pool.submit(pack, args.packer, files, codec, f"{level},{setting}", work))
                jobs.append((kind, method, named, runs))
        for kind, method, named, runs in jobs:
            (general, _), (best, _), (chosen, used) = (r.result() for r in runs)
            rows.append((kind, method, named, general, best, chosen, used))
            print(f"{kind} | {method} | {named} | {general} {best} {chosen} | {used}", flush=True)
    bad = []
    lines = ["| Content | Method | General setting | Special setting | Size with it | | Used |",
             "|---|---|---:|---|---:|---:|---|"]
    for kind, method, named, general, best, chosen, used in rows:
        saved = (best - general) / general
        reason = EXCEPT.get((kind, method), "")
        setting = named.replace("=", " ").replace(",", ", ")
        setting = setting[:-1] + CONTENTS[setting[-1]] if method.startswith("Kanzi") else setting
        lines.append(f"| {kind} | {method} | {general:,} | {setting} | {best:,} | {100 * saved:+.2f}% | "
                     f"{'yes' if used and chosen == best else 'no' + (': ' + reason if reason else '')} |")
        if saved <= -0.001 and chosen > best and not reason:
            bad.append(f"{kind}, {method}: {named} saves {-100 * saved:.2f}% and is not used")
        if chosen > general * 1.0002:
            bad.append(f"{kind}, {method}: {100 * (chosen - general) / general:.2f}% larger with {used}")
    if args.markdown:
        args.markdown.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(bad) or "every kind has the setting that suits it")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

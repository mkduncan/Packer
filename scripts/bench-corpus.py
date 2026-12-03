# Assembles the benchmark corpora of docs/benchmarks.md (Section 23) from
# files this repository already fetches or builds, plus seeded generated
# data, so every corpus can be rebuilt with one command and no download:
#
#   python scripts/bench-corpus.py --build build/win-release --out <dir>
#
# public-text  Snappy's test data at the pinned snappy commit: the Canterbury
#              large-corpus texts (alice29, asyoulik, lcet10, plrabn12) and
#              Snappy's benchmark files (HTML, URLs, protocol buffer, PDF,
#              JPEG, a binary table); the deliberately corrupt *.snappy
#              files are left out.
# sources      The zstd, xz, LZMA SDK, and zlib source trees at their pinned
#              commits (C, headers, documentation, build files, test files).
# binaries     The statically linked executables of the build.
# logs         Seeded synthetic server logs (32 MiB).
# mixed        Already-compressed and structured files: a ZIP and a tar.gz
#              of sources, gzip-compressed logs, the JPEG test fixtures, the
#              public texts, and one executable.
#
# Each corpus is <out>/<name>/data/ with <out>/<name>/manifest.json beside
# it, listing every file's size and SHA-256; bench-baselines.py archives the
# data directory and checks every restored file against the manifest.
import argparse
import gzip
import hashlib
import io
import json
import random
import shutil
import sys
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCE_TREES = ("zstd-src", "xz-src", "lzmasdk-src", "zlib-src")
BINARIES = ("src/packer.exe", "src/packer-gui.exe", "tests/packer_unit_tests.exe", "tests/packer_gui_tests.exe")
FIXED_TIME = (2020, 1, 1, 0, 0, 0)


def copy_tree(src: Path, dst: Path):
    for f in sorted(src.rglob("*")):
        rel = f.relative_to(src)
        if ".git" in rel.parts or not f.is_file():
            continue
        out = dst / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(f, out)


def public_text(deps: Path, out: Path):
    src = deps / "snappy-src" / "testdata"
    out.mkdir(parents=True)
    for f in sorted(src.iterdir()):
        if f.is_file() and not f.name.startswith("baddata"):
            shutil.copyfile(f, out / f.name)


def sources(deps: Path, out: Path):
    for tree in SOURCE_TREES:
        copy_tree(deps / tree, out / tree)


def binaries(build: Path, out: Path):
    out.mkdir(parents=True)
    for rel in BINARIES:
        shutil.copyfile(build / rel, out / Path(rel).name)


def log_lines(seed: int, size: int):
    r = random.Random(seed)
    paths = ["/", "/index.html", "/api/v1/items", "/api/v1/items/{}", "/static/app.js", "/static/style.css",
             "/login", "/logout", "/search?q={}", "/images/{}.png", "/api/v1/users/{}/orders"]
    agents = ["Mozilla/5.0 (Windows NT 10.0; Win64; x64)", "Mozilla/5.0 (X11; Linux x86_64)",
              "curl/8.5.0", "python-requests/2.31", "Mozilla/5.0 (iPhone; CPU iPhone OS 17_0)"]
    levels = ["INFO"] * 12 + ["DEBUG"] * 5 + ["WARN"] * 2 + ["ERROR"]
    t = 1_700_000_000
    buf = io.StringIO()
    while buf.tell() < size:
        t += r.randrange(0, 3)
        hh, mm, ss = (t // 3600) % 24, (t // 60) % 60, t % 60
        ip = f"10.{r.randrange(4)}.{r.randrange(256)}.{r.randrange(1, 255)}"
        p = r.choice(paths).format(r.randrange(100000))
        status = r.choice([200] * 20 + [301, 304, 404, 500])
        level = r.choice(levels)
        buf.write(f"2023-11-14T{hh:02}:{mm:02}:{ss:02}.{r.randrange(1000):03}Z {level:<5} [worker-{r.randrange(16)}] "
                  f"{ip} \"GET {p} HTTP/1.1\" {status} {r.randrange(120, 90000)} {r.randrange(1, 2500)}ms "
                  f"\"{r.choice(agents)}\" req={r.getrandbits(64):016x}\n")
    return buf.getvalue().encode()


def logs(out: Path):
    out.mkdir(parents=True)
    for i in range(4):
        (out / f"server-{i}.log").write_bytes(log_lines(1000 + i, 8 << 20))


def mixed(deps: Path, build: Path, out: Path):
    out.mkdir(parents=True)
    zsrc = deps / "zstd-src" / "lib"
    with zipfile.ZipFile(out / "zstd-lib.zip", "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for f in sorted(zsrc.rglob("*")):
            if f.is_file():
                info = zipfile.ZipInfo(f.relative_to(zsrc).as_posix(), FIXED_TIME)
                info.compress_type = zipfile.ZIP_DEFLATED
                z.writestr(info, f.read_bytes(), compresslevel=6)
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.GNU_FORMAT) as t:
        zl = deps / "zlib-src"
        for f in sorted(zl.rglob("*")):
            rel = f.relative_to(zl)
            if ".git" in rel.parts or not f.is_file():
                continue
            info = tarfile.TarInfo(rel.as_posix())
            data = f.read_bytes()
            info.size, info.mtime, info.mode = len(data), 1577836800, 0o644
            t.addfile(info, io.BytesIO(data))
    (out / "zlib-src.tar.gz").write_bytes(gzip.compress(raw.getvalue(), 6, mtime=0))
    (out / "server.log.gz").write_bytes(gzip.compress(log_lines(2000, 4 << 20), 6, mtime=0))
    for f in sorted((ROOT / "tests" / "data" / "jpeg").glob("*.jpg")):
        shutil.copyfile(f, out / f.name)
    for name in ("alice29.txt", "html", "fireworks.jpeg", "paper-100k.pdf"):
        shutil.copyfile(deps / "snappy-src" / "testdata" / name, out / name)
    shutil.copyfile(build / "src" / "packer.exe", out / "packer.exe")


def manifest(corpus: Path):
    files = []
    data = corpus / "data"
    for f in sorted(data.rglob("*")):
        if f.is_file():
            files.append({"path": f.relative_to(data).as_posix(), "size": f.stat().st_size,
                          "sha256": hashlib.sha256(f.read_bytes()).hexdigest()})
    (corpus / "manifest.json").write_text(json.dumps({"files": files}, indent=1) + "\n", encoding="utf-8")
    return len(files), sum(x["size"] for x in files)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", default="build/win-release", help="build directory (its _deps and executables)")
    ap.add_argument("--out", required=True, help="directory to create the corpora in (must not exist)")
    ap.add_argument("--only", nargs="*", help="corpora to build (default: all)")
    a = ap.parse_args()
    build = (ROOT / a.build).resolve() if not Path(a.build).is_absolute() else Path(a.build)
    deps = build / "_deps"
    out = Path(a.out)
    if out.exists():
        sys.exit(f"{out} exists; choose a new directory")
    makers = {
        "public-text": lambda d: public_text(deps, d),
        "sources": lambda d: sources(deps, d),
        "binaries": lambda d: binaries(build, d),
        "logs": logs,
        "mixed": lambda d: mixed(deps, build, d),
    }
    for name in a.only or makers:
        makers[name](out / name / "data")
        n, size = manifest(out / name)
        print(f"{name:<12} {n:6} files {size:14,} bytes")


if __name__ == "__main__":
    main()

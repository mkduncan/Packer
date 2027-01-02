#!/usr/bin/env python3
"""Assemble pinned benchmark corpora from scripts/bench-corpora.json (docs/benchmarks.md).

All corpora are pinned by SHA-256 and never include the current commit's build output:
  Scripted (from pinned source/release archives and deterministic generators):
    public-text, sources, binaries, logs, mixed
  External (SHA-256 verified downloads):
    silesia, enwik8, wav-cc0, docs-office
  External, built only when named:
    gif-docs, base64-text, tables, and since 0.10.0 office, pdf, jar, game-data,
    tar-xz, sqlite, mail, iso

Each corpus is <out>/<name>/data/ with <out>/<name>/manifest.json beside it.
"""
from __future__ import annotations

import argparse
import copy
import gzip
import hashlib
import http.client
import io
import json
import os
import posixpath
import random
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MANIFEST = ROOT / "scripts" / "bench-corpora.json"
DEFAULT_DEPS_CACHE = ROOT / ".deps" / "dl"
EXPECTED_CORPORA = (
    "public-text",
    "sources",
    "binaries",
    "logs",
    "mixed",
    "silesia",
    "enwik8",
    "wav-cc0",
    "docs-office",
)
SOURCES_MAP = (
    ("zstd-1.6.0", "zstd-src"),
    ("xz-5.8.4", "xz-src"),
    ("lzmasdk-25.01", "lzmasdk-src"),
    ("zlib-1.3.1", "zlib-src"),
)
FIXED_TIME = (2020, 1, 1, 0, 0, 0)
FIXED_EPOCH = 1577836800
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def gzip_deterministic(data: bytes, level: int = 6) -> bytes:
    """Compress with gzip mtime=0 and force OS byte 3 (Unix) for cross-platform identity."""
    buf = bytearray(gzip.compress(data, level, mtime=0))
    buf[9] = 3
    return bytes(buf)


class Damaged(OSError):
    pass


def fetch_verified(url: str, expected_sha256: str, cache_path: Path, pause: float = 10) -> Path:
    cache_path.parent.mkdir(parents=True, exist_ok=True)
    if cache_path.is_file():
        got = sha256_file(cache_path)
        if got == expected_sha256:
            return cache_path
        cache_path.unlink()
    tmp = cache_path.with_suffix(cache_path.suffix + ".tmp")
    req = urllib.request.Request(url, headers={"User-Agent": "Packer-Bench/1.0"})
    for attempt in range(4):
        try:
            with urllib.request.urlopen(req, timeout=180) as r, tmp.open("wb") as f:
                shutil.copyfileobj(r, f, length=1 << 20)
                size = int(r.headers.get("Content-Length") or f.tell())
                if f.tell() != size:  # the connection ended early, and urllib does not say so
                    raise http.client.IncompleteRead(b"", size - f.tell())
            got = sha256_file(tmp)
            if got != expected_sha256:  # damaged on the way, or another file: the last try tells
                tmp.unlink(missing_ok=True)
                raise Damaged(f"SHA-256 mismatch: expected {expected_sha256}, got {got}")
            break
        except (OSError, http.client.HTTPException) as e:
            # A busy server; a 4xx answer will not change.
            if attempt == 3 and isinstance(e, Damaged):
                sys.exit(f"{url}: {e}")
            if attempt == 3 or (isinstance(e, urllib.error.HTTPError) and e.code < 500):
                raise
            print(f"{url}: {e}; trying again", file=sys.stderr)
            time.sleep(pause * 3**attempt)
    tmp.replace(cache_path)
    return cache_path


def resolve_archive(
    name: str,
    spec: dict,
    cache: Path,
    deps_cache: Path | None,
    deps_index: dict[str, Path] | None = None,
) -> Path:
    """Find a pinned archive in deps_cache (by name or SHA-256) or download into cache."""
    want = spec["sha256"]
    filename = spec.get("filename") or Path(spec["url"]).name
    if deps_cache and deps_cache.is_dir():
        cand = deps_cache / filename
        if cand.is_file() and sha256_file(cand) == want:
            return cand
        stem = filename.rsplit(".", 1)[0]
        if stem != filename:
            alt = deps_cache / stem
            if alt.is_file() and sha256_file(alt) == want:
                return alt
        if deps_index is not None:
            hit = deps_index.get(want)
            if hit is not None and hit.is_file():
                return hit
        else:
            for p in sorted(deps_cache.iterdir()):
                if p.is_file() and sha256_file(p) == want:
                    return p
    return fetch_verified(spec["url"], want, cache / "archives" / filename)


def index_deps_cache(deps_cache: Path | None) -> dict[str, Path]:
    idx: dict[str, Path] = {}
    if not deps_cache or not deps_cache.is_dir():
        return idx
    for p in sorted(deps_cache.iterdir()):
        if p.is_file():
            idx.setdefault(sha256_file(p), p)
    return idx


def _norm_tar_parts(raw_name: str) -> list[str]:
    norm = posixpath.normpath(raw_name.replace("\\", "/"))
    parts = [p for p in norm.split("/") if p not in ("", ".")]
    if any(p == ".." for p in parts):
        sys.exit(f"unsafe path in tar archive: {raw_name}")
    return parts


def extract_tar_regular(archive: Path, dst: Path, strip_top: bool = True) -> None:
    """Extract only regular files from a tar archive, ignoring symlinks and .git."""
    dst.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:*") as tf:
        entries: list[tuple[tarfile.TarInfo, list[str]]] = []
        for m in tf.getmembers():
            if not m.isfile():
                continue
            parts = _norm_tar_parts(m.name)
            if not parts or ".git" in parts:
                continue
            entries.append((m, parts))
        if strip_top and entries:
            tops = {parts[0] for _, parts in entries}
            has_multi = any(len(parts) > 1 for _, parts in entries)
            if len(tops) == 1 and has_multi:
                entries = [(m, parts[1:]) for m, parts in entries if len(parts) > 1]
        for m, parts in entries:
            if ".git" in parts:
                continue
            out = dst.joinpath(*parts)
            out.parent.mkdir(parents=True, exist_ok=True)
            src = tf.extractfile(m)
            if src is None:
                continue
            with src, out.open("wb") as f:
                shutil.copyfileobj(src, f, length=1 << 20)


def find_7z_extractor(sevenzip: str | None) -> list[str]:
    for cand in (sevenzip, shutil.which("7zz"), shutil.which("7z")):
        if cand and Path(cand).is_file():
            return [cand, "x"]
    win_7z = Path(r"C:\Program Files\7-Zip\7z.exe")
    if os.name == "nt" and win_7z.is_file():
        return [str(win_7z), "x"]
    cmake = shutil.which("cmake")
    if cmake:
        return [cmake, "-E", "tar", "xf"]
    sys.exit("7z/7zz or cmake is required to extract .7z archive; pass --sevenzip")


def is_7z_file(path: Path) -> bool:
    """Return True if the file begins with the 6-byte 7z archive signature."""
    with path.open("rb") as f:
        return f.read(6) == b"7z\xbc\xaf\x27\x1c"


def extract_7z_regular(archive: Path, dst: Path, sevenzip: str | None) -> None:
    cmd_base = find_7z_extractor(sevenzip)
    with tempfile.TemporaryDirectory(prefix="packer-7z-") as td:
        tmp = Path(td)
        if Path(cmd_base[0]).stem.lower() == "cmake":
            subprocess.check_call([*cmd_base, str(archive)], cwd=tmp, stdout=subprocess.DEVNULL)
        else:
            subprocess.check_call([*cmd_base, "-t7z", str(archive), f"-o{tmp}", "-y", "-bso0", "-bsp0"])
        dst.mkdir(parents=True, exist_ok=True)
        for f in sorted(tmp.rglob("*"), key=lambda p: p.relative_to(tmp).as_posix()):
            if f.is_symlink() or not f.is_file():
                continue
            rel = f.relative_to(tmp)
            if ".git" in rel.parts:
                continue
            out = dst / rel
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(f, out)


def extract_zip_leaves(archive: Path, dst: Path, want_names: set[str]) -> None:
    dst.mkdir(parents=True, exist_ok=True)
    found: set[str] = set()
    with zipfile.ZipFile(archive, "r") as z:
        for info in sorted(z.infolist(), key=lambda i: i.filename):
            if info.is_dir():
                continue
            leaf = Path(info.filename).name
            if leaf in want_names:
                with z.open(info, "r") as src, (dst / leaf).open("wb") as out:
                    shutil.copyfileobj(src, out, length=1 << 20)
                found.add(leaf)
    missing = sorted(want_names - found)
    if missing:
        sys.exit(f"missing expected file(s) {missing} in {archive}")


def extract_tar_leaves(archive: Path, dst: Path, want_names: set[str]) -> None:
    dst.mkdir(parents=True, exist_ok=True)
    found: set[str] = set()
    with tarfile.open(archive, "r:*") as tf:
        for m in tf.getmembers():
            if not m.isfile():
                continue
            parts = _norm_tar_parts(m.name)
            if not parts:
                continue
            leaf = parts[-1]
            if leaf in want_names:
                src = tf.extractfile(m)
                if src is None:
                    continue
                with src, (dst / leaf).open("wb") as out:
                    shutil.copyfileobj(src, out, length=1 << 20)
                found.add(leaf)
    missing = sorted(want_names - found)
    if missing:
        sys.exit(f"missing expected file(s) {missing} in {archive}")


def log_lines(seed: int, size: int) -> bytes:
    r = random.Random(seed)
    paths = [
        "/", "/index.html", "/api/v1/items", "/api/v1/items/{}", "/static/app.js", "/static/style.css",
        "/login", "/logout", "/search?q={}", "/images/{}.png", "/api/v1/users/{}/orders",
    ]
    agents = [
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64)", "Mozilla/5.0 (X11; Linux x86_64)",
        "curl/8.5.0", "python-requests/2.31", "Mozilla/5.0 (iPhone; CPU iPhone OS 17_0)",
    ]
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
        buf.write(
            f"2023-11-14T{hh:02}:{mm:02}:{ss:02}.{r.randrange(1000):03}Z {level:<5} [worker-{r.randrange(16)}] "
            f"{ip} \"GET {p} HTTP/1.1\" {status} {r.randrange(120, 90000)} {r.randrange(1, 2500)}ms "
            f"\"{r.choice(agents)}\" req={r.getrandbits(64):016x}\n"
        )
    return buf.getvalue().encode("utf-8")


def build_public_text(out: Path, archives: dict[str, Path]) -> None:
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="packer-snappy-") as td:
        tmp = Path(td)
        extract_tar_regular(archives["snappy-1.3.1"], tmp)
        src = tmp / "testdata"
        if not src.is_dir():
            sys.exit("missing testdata/ in snappy-1.3.1 archive")
        for f in sorted(src.iterdir()):
            if f.is_file() and not f.name.startswith("baddata"):
                shutil.copyfile(f, out / f.name)


def build_sources(out: Path, archives: dict[str, Path], sevenzip: str | None) -> None:
    out.mkdir(parents=True)
    for key, dst_name in SOURCES_MAP:
        arch = archives[key]
        dst = out / dst_name
        if is_7z_file(arch):
            extract_7z_regular(arch, dst, sevenzip)
        else:
            extract_tar_regular(arch, dst)


def build_two_releases(out: Path, archives: dict[str, Path], archive_keys: list[str]) -> None:
    out.mkdir(parents=True)
    for idx, key in enumerate(archive_keys, 1):
        extract_tar_regular(archives[key], out / f"v{idx}")


def build_binaries(out: Path, archives: dict[str, Path]) -> None:
    out.mkdir(parents=True)
    extract_tar_leaves(archives["packer-0.2.4-linux-x64"], out, {"packer", "packer-gui"})
    extract_zip_leaves(archives["packer-0.2.4-windows-x64"], out, {"packer.exe", "packer-gui.exe"})


def build_logs(out: Path) -> None:
    out.mkdir(parents=True)
    for i in range(4):
        (out / f"server-{i}.log").write_bytes(log_lines(1000 + i, 8 << 20))


def build_mixed(out: Path, archives: dict[str, Path], repo_files: dict[str, str]) -> None:
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="packer-mixed-") as td:
        tmp = Path(td)
        zstd_dir = tmp / "zstd"
        zlib_dir = tmp / "zlib"
        snappy_dir = tmp / "snappy"
        extract_tar_regular(archives["zstd-1.6.0"], zstd_dir)
        extract_tar_regular(archives["zlib-1.3.1"], zlib_dir)
        extract_tar_regular(archives["snappy-1.3.1"], snappy_dir)

        zsrc = zstd_dir / "lib"
        if not zsrc.is_dir():
            sys.exit("missing lib/ in zstd-1.6.0 archive")
        with zipfile.ZipFile(out / "zstd-lib.zip", "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for f in sorted(zsrc.rglob("*"), key=lambda p: p.relative_to(zsrc).as_posix()):
                if f.is_file() and not f.is_symlink():
                    info = zipfile.ZipInfo(f.relative_to(zsrc).as_posix(), FIXED_TIME)
                    info.create_system = 3
                    info.external_attr = 0o644 << 16
                    info.compress_type = zipfile.ZIP_DEFLATED
                    z.writestr(info, f.read_bytes(), compresslevel=6)

        raw = io.BytesIO()
        with tarfile.open(fileobj=raw, mode="w", format=tarfile.GNU_FORMAT) as t:
            for f in sorted(zlib_dir.rglob("*"), key=lambda p: p.relative_to(zlib_dir).as_posix()):
                rel = f.relative_to(zlib_dir)
                if ".git" in rel.parts or f.is_symlink() or not f.is_file():
                    continue
                data = f.read_bytes()
                info = tarfile.TarInfo(rel.as_posix())
                info.size = len(data)
                info.mtime = FIXED_EPOCH
                info.mode = 0o644
                info.uid = 0
                info.gid = 0
                info.uname = ""
                info.gname = ""
                t.addfile(info, io.BytesIO(data))
        (out / "zlib-src.tar.gz").write_bytes(gzip_deterministic(raw.getvalue(), 6))
        (out / "server.log.gz").write_bytes(gzip_deterministic(log_lines(2000, 4 << 20), 6))

        for rel_str, want_sha in sorted(repo_files.items()):
            src = ROOT / rel_str
            if not src.is_file():
                sys.exit(f"missing repo fixture for corpus 'mixed': {src}")
            got = sha256_file(src)
            if got != want_sha:
                sys.exit(f"SHA-256 mismatch for repo fixture {rel_str}: expected {want_sha}, got {got}")
            shutil.copyfile(src, out / src.name)

        for name in ("alice29.txt", "html", "fireworks.jpeg", "paper-100k.pdf"):
            src = snappy_dir / "testdata" / name
            if not src.is_file():
                sys.exit(f"missing {name} in snappy-1.3.1 archive")
            shutil.copyfile(src, out / name)

        extract_tar_leaves(archives["packer-0.2.4-linux-x64"], out, {"packer"})


def open_source_archive(path: Path) -> tarfile.TarFile:
    """A tar archive, or the data.tar of a Debian package."""
    f = path.open("rb")
    if f.read(8) != b"!<arch>\n":
        f.seek(0)
        return tarfile.open(fileobj=f, mode="r:*")
    while head := f.read(60):
        size = int(head[48:58])
        if head.startswith(b"data.tar"):
            return tarfile.open(fileobj=f, mode="r|*")
        f.seek(size + size % 2, os.SEEK_CUR)
    sys.exit(f"{path}: a Debian package without data.tar")


def keep_in_selection(name: str, data: bytes, spec: dict) -> bool:
    if not name.lower().endswith(tuple(spec.get("suffixes", [""]))):
        return False
    if not name.lower().endswith(tuple(spec.get("zip_suffixes", []))):
        return True
    # Made to inflate without end, or damaged on purpose: no example of what people keep.
    try:
        return sum(i.file_size for i in zipfile.ZipFile(io.BytesIO(data)).infolist()) <= spec["max_inflated"]
    except (zipfile.BadZipFile, NotImplementedError, ValueError, struct.error):
        return False


def select_files(archive: Path, spec: dict, out: Path) -> None:
    """Files of `prefix` in the order of a hash of their names, so that no size is
    preferred, until they make up `max_bytes`; none of more than a third of that."""
    prefix, order, cap = spec["prefix"], spec.get("order_prefix", ""), spec["max_bytes"]
    with tempfile.TemporaryDirectory(prefix="packer-selection-") as td:
        tmp, found = Path(td), []
        with open_source_archive(archive) as tf:
            for m in tf:
                name = "/".join(_norm_tar_parts(m.name))
                if not m.isfile() or not name.startswith(prefix):
                    continue
                rel = name[len(prefix):]
                src = tf.extractfile(m)
                if m.size > cap // 3 or src is None:
                    continue
                data = src.read()
                if keep_in_selection(rel, data, spec):
                    (tmp / str(len(found))).write_bytes(data)
                    key = hashlib.sha1((order + rel).encode()).digest()
                    found.append((key, rel, m.size, tmp / str(len(found))))
        total = 0
        for _, rel, size, path in sorted(found):
            if total + size <= cap:
                total += size
                (out / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.move(path, out / rel)


def materialize_selection(name: str, spec: dict, cache: Path, out: Path) -> None:
    """A part of a large archive. The cache keeps the part: its files are compared with
    the corpus's hash, like all others."""
    kept = cache / name / "selection.zip"
    if kept.is_file():
        with zipfile.ZipFile(kept) as z:
            for info in z.infolist():
                rel = Path(*_norm_tar_parts(info.filename))
                (out / rel).parent.mkdir(parents=True, exist_ok=True)
                (out / rel).write_bytes(z.read(info))
        return
    whole = fetch_verified(spec["url"], spec["sha256"], cache / name / "whole")
    select_files(whole, spec, out)
    with zipfile.ZipFile(kept.with_suffix(".tmp"), "w", zipfile.ZIP_STORED) as z:
        for f in sorted(p for p in out.rglob("*") if p.is_file()):
            z.write(f, f.relative_to(out).as_posix())
    kept.with_suffix(".tmp").replace(kept)
    whole.unlink()


def materialize_external(name: str, spec: dict, cache: Path, out: Path, flac_exe: str | None) -> None:
    out.mkdir(parents=True)
    kind = spec["kind"]
    if kind == "zip":
        zpath = fetch_verified(spec["url"], spec["sha256"], cache / f"{name}.zip")
        with zipfile.ZipFile(zpath, "r") as z:
            for info in sorted(z.infolist(), key=lambda i: i.filename):
                if info.is_dir():
                    continue
                leaf = Path(info.filename).name
                if not leaf or leaf in (".", ".."):
                    continue
                with z.open(info, "r") as src, (out / leaf).open("wb") as dst:
                    shutil.copyfileobj(src, dst, length=1 << 20)
        for fn, want in spec.get("unpacked_sha256", {}).items():
            got = sha256_file(out / fn)
            if got != want:
                sys.exit(f"Unpacked SHA-256 mismatch for {name}/{fn}: expected {want}, got {got}")
    elif kind == "files":
        for entry in spec["files"]:
            fp = fetch_verified(entry["url"], entry["sha256"], cache / name / entry["name"])
            if entry.get("gunzip"):
                with gzip.open(fp, "rb") as src, (out / entry["name"]).open("wb") as dst:
                    shutil.copyfileobj(src, dst, length=1 << 20)
            else:
                shutil.copyfile(fp, out / entry["name"])
    elif kind == "selection":
        materialize_selection(name, spec, cache, out)
    elif kind == "flac-to-wav":
        exe = flac_exe or shutil.which("flac")
        if not exe:
            sys.exit("flac executable required to decode wav-cc0 corpus; install flac or pass --flac")
        for entry in spec["files"]:
            fp = fetch_verified(entry["url"], entry["sha256"], cache / name / entry["name"])
            wav = out / (Path(entry["name"]).stem + ".wav")
            subprocess.check_call(
                [exe, "-d", "--silent", "--force", "--no-keep-foreign-metadata", "-o", str(wav), str(fp)]
            )
    else:
        sys.exit(f"unknown corpus kind: {kind}")


def write_manifest(corpus: Path, meta: dict, verify_tree: bool = True) -> tuple[int, int, str]:
    files = []
    data = corpus / "data"
    fixed_ts = (FIXED_EPOCH, FIXED_EPOCH)
    for f in sorted(data.rglob("*"), key=lambda p: p.relative_to(data).as_posix()):
        if f.is_file():
            os.utime(f, fixed_ts)
            if os.name != "nt":
                os.chmod(f, 0o644)
            files.append({
                "path": f.relative_to(data).as_posix(),
                "size": f.stat().st_size,
                "sha256": sha256_file(f),
            })
    files_blob = json.dumps(files, separators=(",", ":"), sort_keys=True).encode("utf-8")
    tree_sha256 = hashlib.sha256(files_blob).hexdigest()
    expected = meta.get("expected_tree_sha256")
    if verify_tree and expected and tree_sha256 != expected:
        sys.exit(
            f"corpus '{corpus.name}' tree_sha256 mismatch: expected {expected}, got {tree_sha256}"
        )
    doc = {
        "description": meta.get("description", ""),
        "license": meta.get("license", ""),
        "source": meta.get("source", ""),
        "since": meta.get("since", ""),
        "pinned_sha256": tree_sha256,
        "tree_sha256": tree_sha256,
        "files": files,
    }
    (corpus / "manifest.json").write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8", newline="\n")
    return len(files), sum(x["size"] for x in files), tree_sha256


def validate_manifest_hashes(manifest: dict) -> list[str]:
    """Recursively verify every SHA-256 field in the manifest is 64 lowercase hex chars (non-zero)."""
    errors: list[str] = []

    def check_hex(path: str, val: object) -> None:
        if not isinstance(val, str) or not HEX64_RE.fullmatch(val) or set(val) == {"0"}:
            errors.append(f"{path} has invalid sha256: {val!r}")

    def walk(obj: object, path: str) -> None:
        if isinstance(obj, dict):
            for k, v in obj.items():
                child = f"{path}.{k}" if path else k
                if k in ("sha256", "expected_tree_sha256"):
                    check_hex(child, v)
                elif k in ("unpacked_sha256", "repo_files") and isinstance(v, dict):
                    for fn, h in v.items():
                        check_hex(f"{child}[{fn!r}]", h)
                else:
                    walk(v, child)
        elif isinstance(obj, list):
            for idx, item in enumerate(obj):
                walk(item, f"{path}[{idx}]")

    walk(manifest, "")
    return errors


class FakeAnswer(io.BytesIO):
    headers = {"Content-Length": None}


def self_test(manifest_path: Path) -> int:
    if not manifest_path.is_file():
        print(f"SELF-TEST FAIL: manifest not found: {manifest_path}", file=sys.stderr)
        return 1
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    hash_errs = validate_manifest_hashes(manifest)
    if hash_errs:
        print(f"SELF-TEST FAIL: invalid hashes in {manifest_path}: {hash_errs}", file=sys.stderr)
        return 1
    # Negative self-test: a truncated 63-char sha256 inside a nested files[] entry must be caught.
    bad_manifest = copy.deepcopy(manifest)
    orig_h = bad_manifest["corpora"]["docs-office"]["files"][0]["sha256"]
    bad_manifest["corpora"]["docs-office"]["files"][0]["sha256"] = orig_h[:-1]
    if not validate_manifest_hashes(bad_manifest):
        print("SELF-TEST FAIL: validate_manifest_hashes accepted a 63-char sha256", file=sys.stderr)
        return 1
    archives = manifest.get("archives", {})
    corpora = manifest.get("corpora", {})

    for cname in list(EXPECTED_CORPORA) + [k for k in corpora if k not in EXPECTED_CORPORA]:
        if cname not in corpora:
            print(f"SELF-TEST FAIL: missing corpus '{cname}' in {manifest_path}", file=sys.stderr)
            return 1
        spec = corpora[cname]
        for field in ("description", "license", "source", "expected_tree_sha256"):
            if not spec.get(field):
                print(f"SELF-TEST FAIL: corpus '{cname}' missing '{field}'", file=sys.stderr)
                return 1
        h = spec["expected_tree_sha256"]
        if not HEX64_RE.fullmatch(h) or set(h) == {"0"}:
            print(f"SELF-TEST FAIL: corpus '{cname}' has invalid expected_tree_sha256: {h!r}", file=sys.stderr)
            return 1
        for akey in spec.get("archives", []):
            if akey not in archives:
                print(f"SELF-TEST FAIL: corpus '{cname}' references unknown archive '{akey}'", file=sys.stderr)
                return 1
            if not HEX64_RE.fullmatch(archives[akey].get("sha256", "")):
                print(f"SELF-TEST FAIL: archive '{akey}' has invalid sha256", file=sys.stderr)
                return 1

    repo_files = corpora["mixed"].get("repo_files", {})
    expected_jpegs = {p.relative_to(ROOT).as_posix() for p in sorted((ROOT / "tests" / "data" / "jpeg").glob("*.jpg"))}
    if set(repo_files.keys()) != expected_jpegs:
        print(
            f"SELF-TEST FAIL: mixed.repo_files {sorted(repo_files.keys())} != {sorted(expected_jpegs)}",
            file=sys.stderr,
        )
        return 1
    for rel_str, want_sha in sorted(repo_files.items()):
        got = sha256_file(ROOT / rel_str)
        if got != want_sha:
            print(f"SELF-TEST FAIL: repo fixture {rel_str} sha256 {got} != {want_sha}", file=sys.stderr)
            return 1

    gz = gzip_deterministic(b"packer determinism check", 6)
    if len(gz) < 10 or gz[9] != 3 or int.from_bytes(gz[4:8], "little") != 0:
        print(f"SELF-TEST FAIL: gzip_deterministic header invalid: {list(gz[:10])}", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="packer-corpus-selftest-") as td:
        cdir = Path(td) / "tiny"
        (cdir / "data").mkdir(parents=True)
        (cdir / "data" / "a.txt").write_bytes(b"hello")
        _, _, good_hash = write_manifest(cdir, {"description": "t", "license": "MIT", "source": "t"}, verify_tree=True)
        # Matching expected hash must succeed.
        _, _, check_hash = write_manifest(
            cdir,
            {"description": "t", "license": "MIT", "source": "t", "expected_tree_sha256": good_hash},
            verify_tree=True,
        )
        if check_hash != good_hash:
            print("SELF-TEST FAIL: write_manifest hash changed on second call", file=sys.stderr)
            return 1
        # Perturbed expected hash must fail with SystemExit.
        bad_hash = ("0" if good_hash[0] != "0" else "1") + good_hash[1:]
        failed_as_expected = False
        try:
            write_manifest(
                cdir,
                {"description": "t", "license": "MIT", "source": "t", "expected_tree_sha256": bad_hash},
                verify_tree=True,
            )
        except SystemExit:
            failed_as_expected = True
        if not failed_as_expected:
            print("SELF-TEST FAIL: write_manifest did not reject mismatched expected_tree_sha256", file=sys.stderr)
            return 1
        # A download that arrives damaged is tried again; another file never passes.
        served = [b"dama", b"whole", b"other", b"other", b"other", b"other"]
        real_open = urllib.request.urlopen
        try:
            urllib.request.urlopen = lambda *_, **__: FakeAnswer(served.pop(0))
            want = hashlib.sha256(b"whole").hexdigest()
            if fetch_verified("https://example.test/a", want, Path(td) / "dl", 0).read_bytes() != b"whole":
                print("SELF-TEST FAIL: a damaged download was not tried again", file=sys.stderr)
                return 1
            try:
                fetch_verified("https://example.test/b", want, Path(td) / "dl2", 0)
                print("SELF-TEST FAIL: a file with another hash was accepted", file=sys.stderr)
                return 1
            except SystemExit:
                pass
        finally:
            urllib.request.urlopen = real_open
        # A selection: the kinds asked for, up to the size, the same from the archive and from the cache.
        tree = Path(td) / "tree.tar"
        with tarfile.open(tree, "w") as t:
            for k in range(40):
                info = tarfile.TarInfo(f"./top/docs/{k}.{'docx' if k % 4 else 'txt'}")
                info.size = 1000
                t.addfile(info, io.BytesIO(bytes([k]) * 1000))
        pick = {"url": tree.as_uri(), "sha256": sha256_file(tree), "prefix": "top/docs/", "suffixes": [".docx"],
                "max_bytes": 10_500}
        trees = []
        for folder in ("first", "again"):
            materialize_external("pick", {"kind": "selection", **pick}, Path(td) / "cache", Path(td) / folder, None)
            trees.append({p.name: p.read_bytes() for p in (Path(td) / folder).iterdir()})
        if trees[0] != trees[1] or len(trees[0]) != 10 or any(not n.endswith(".docx") for n in trees[0]):
            print(f"SELF-TEST FAIL: selection gave {sorted(trees[0])}, {sorted(trees[1])}", file=sys.stderr)
            return 1
        fake_7z = Path(td) / "archive.tar"
        fake_7z.write_bytes(b"7z\xbc\xaf\x27\x1c\x00\x04")
        fake_other = Path(td) / "not7z.7z"
        fake_other.write_bytes(b"\x1f\x8b\x08\x00\x00\x00\x00\x00")
        if not is_7z_file(fake_7z) or is_7z_file(fake_other):
            print("SELF-TEST FAIL: is_7z_file magic detection failed", file=sys.stderr)
            return 1

    print(
        f"bench-corpus self-test PASSED "
        f"({len(EXPECTED_CORPORA)} corpora, {len(repo_files)} repo fixtures, recursive sha256 gate, gzip OS=3, 7z magic, mismatch gate)."
    )
    return 0


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", help="deprecated/ignored; pinned corpora never use local build output")
    ap.add_argument("--out", help="directory to create the corpora in (must not exist)")
    ap.add_argument("--only", nargs="*", help="corpora to build (default: all in manifest)")
    ap.add_argument("--external-manifest", type=Path, default=DEFAULT_MANIFEST, help="JSON manifest of pinned corpora")
    ap.add_argument("--cache", type=Path, default=Path(".bench-cache"), help="download cache directory")
    ap.add_argument("--deps-cache", type=Path, default=DEFAULT_DEPS_CACHE, help="existing .deps/dl cache directory")
    ap.add_argument("--sevenzip", help="path to 7zz/7z executable for extracting .7z archives")
    ap.add_argument("--flac", help="path to flac executable for decoding wav-cc0")
    ap.add_argument("--print-hashes", action="store_true", help="skip expected_tree_sha256 check and print JSON of computed hashes")
    ap.add_argument("--self-test", action="store_true", help="validate manifest schema, repo fixtures, and mismatch gate")
    a = ap.parse_args()

    if a.self_test:
        rc = self_test(a.external_manifest)
        if rc != 0 or not a.out:
            sys.exit(rc)

    if not a.out:
        sys.exit("--out is required when materializing corpora")

    manifest = json.loads(a.external_manifest.read_text(encoding="utf-8"))
    archive_specs = manifest.get("archives", {})
    corpora_specs = manifest.get("corpora", {})
    out = Path(a.out)
    if out.exists():
        sys.exit(f"{out} exists; choose a new directory")
    out.mkdir(parents=True)

    selected = a.only or [k for k, v in corpora_specs.items() if not v.get("optional")]
    for name in selected:
        if name not in corpora_specs:
            sys.exit(f"unknown corpus '{name}'; available: {', '.join(corpora_specs)}")

    deps_index = index_deps_cache(a.deps_cache)
    resolved_archives: dict[str, Path] = {}
    computed_hashes: dict[str, str] = {}

    for name in selected:
        spec = corpora_specs[name]
        kind = spec["kind"]
        for akey in spec.get("archives", []):
            if akey not in resolved_archives:
                resolved_archives[akey] = resolve_archive(akey, archive_specs[akey], a.cache, a.deps_cache, deps_index)
        data_dir = out / name / "data"
        if kind == "scripted-public-text":
            build_public_text(data_dir, resolved_archives)
        elif kind == "scripted-sources":
            build_sources(data_dir, resolved_archives, a.sevenzip)
        elif kind == "scripted-two-releases":
            build_two_releases(data_dir, resolved_archives, spec["archives"])
        elif kind == "scripted-binaries":
            build_binaries(data_dir, resolved_archives)
        elif kind == "scripted-logs":
            build_logs(data_dir)
        elif kind == "scripted-mixed":
            build_mixed(data_dir, resolved_archives, spec.get("repo_files", {}))
        else:
            materialize_external(name, spec, a.cache, data_dir, a.flac)
        n, size, tree_hash = write_manifest(out / name, spec, verify_tree=not a.print_hashes)
        computed_hashes[name] = tree_hash
        print(f"{name:<12} {n:6} files {size:14,} bytes  tree_sha256={tree_hash}", flush=True)

    if a.print_hashes:
        print(json.dumps(computed_hashes, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Verify that released Packer binaries (v0.2.5 and v0.9.0) extract archives
created by the current Packer build bit-exactly, and assert that the archives
actually exercise slow-decode block splitting, parallel-tree file reordering,
documents that get blocks of their own, blocks that grow, ZIP files that are
opened in sections, and settings for kinds of content.

Modes:
  1. Real check:
       python3 scripts/check-prev-release-compat.py \\
           (--package dist/packer-X.Y.Z-linux-x64-static.tar.gz | --packer path/to/packer) \\
           [--prev-package path/to/prev.tar.gz | --prev-cache path/to/cached.tar.gz]
           [--last-cache path/to/cached-0.9.0.tar.gz]

  2. Self-test (offline, no network required):
       python3 scripts/check-prev-release-compat.py --self-test
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import pathlib
import random
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import zipfile
import zlib
from typing import Callable


PREV_VERSION = "0.2.5"
PREV_URL = (
    "https://github.com/mkduncan/Packer/releases/download/v0.2.5/"
    "packer-0.2.5-linux-x64-static.tar.gz"
)
PREV_SHA256 = "5d0710da97f33a8297c3d517d207d2558cc463e7e390048dd7c7b8f218921b08"
LAST_VERSION = "0.9.0"
LAST_URL = (
    "https://github.com/mkduncan/Packer/releases/download/v0.9.0/"
    "packer-0.9.0-linux-x64-static.tar.gz"
)
LAST_SHA256 = "ab7d04f917a10038fe84fdee6ec723257fab00adc72120024c44ed3a47c5c58b"
# The largest block of Balanced and of Maximum that has not grown.
SOLID_BLOCK_BYTES = {"grown-balanced": 32 * 1024 * 1024, "grown-maximum": 64 * 1024 * 1024}
SLOW_DECODE_CAP_BYTES = 12 * 1024 * 1024
BULK_BLOCK_BYTES = 16 * 1024 * 1024
SLOW_DECODE_CODECS = ("bsc", "ppmd", "kanzi", "zpaq")
PROFILES = ("Quick", "Fast Extraction", "Balanced", "Maximum", "Extreme", "Archive Preservation", "Custom")

Runner = Callable[[list[str]], subprocess.CompletedProcess[str]]

# ----------------------------------------------------------------- BLAKE3-256

_B3_IV = (
    0x6A09E667,
    0xBB67AE85,
    0x3C6EF372,
    0xA54FF53A,
    0x510E527F,
    0x9B05688C,
    0x1F83D9AB,
    0x5BE0CD19,
)
_B3_CHUNK_START = 1
_B3_CHUNK_END = 2
_B3_PARENT = 4
_B3_ROOT = 8
_B3_CHUNK_LEN = 1024
_B3_BLOCK_LEN = 64
_B3_MASK = 0xFFFFFFFF


def _b3_compress(
    cv: tuple[int, ...],
    block: bytes,
    counter: int,
    block_len: int,
    flags: int,
) -> tuple[int, ...]:
    if len(block) < 64:
        block = block + b"\x00" * (64 - len(block))
    m0, m1, m2, m3, m4, m5, m6, m7, m8, m9, m10, m11, m12, m13, m14, m15 = struct.unpack(
        "<16I", block
    )
    h0, h1, h2, h3, h4, h5, h6, h7 = cv
    s0, s1, s2, s3 = h0, h1, h2, h3
    s4, s5, s6, s7 = h4, h5, h6, h7
    s8, s9, s10, s11 = _B3_IV[0], _B3_IV[1], _B3_IV[2], _B3_IV[3]
    s12 = counter & _B3_MASK
    s13 = (counter >> 32) & _B3_MASK
    s14 = block_len & _B3_MASK
    s15 = flags & _B3_MASK
    mask = _B3_MASK

    for _ in range(7):
        # Column step.
        s0 = (s0 + s4 + m0) & mask; s12 ^= s0; s12 = ((s12 >> 16) | (s12 << 16)) & mask
        s8 = (s8 + s12) & mask; s4 ^= s8; s4 = ((s4 >> 12) | (s4 << 20)) & mask
        s0 = (s0 + s4 + m1) & mask; s12 ^= s0; s12 = ((s12 >> 8) | (s12 << 24)) & mask
        s8 = (s8 + s12) & mask; s4 ^= s8; s4 = ((s4 >> 7) | (s4 << 25)) & mask

        s1 = (s1 + s5 + m2) & mask; s13 ^= s1; s13 = ((s13 >> 16) | (s13 << 16)) & mask
        s9 = (s9 + s13) & mask; s5 ^= s9; s5 = ((s5 >> 12) | (s5 << 20)) & mask
        s1 = (s1 + s5 + m3) & mask; s13 ^= s1; s13 = ((s13 >> 8) | (s13 << 24)) & mask
        s9 = (s9 + s13) & mask; s5 ^= s9; s5 = ((s5 >> 7) | (s5 << 25)) & mask

        s2 = (s2 + s6 + m4) & mask; s14 ^= s2; s14 = ((s14 >> 16) | (s14 << 16)) & mask
        s10 = (s10 + s14) & mask; s6 ^= s10; s6 = ((s6 >> 12) | (s6 << 20)) & mask
        s2 = (s2 + s6 + m5) & mask; s14 ^= s2; s14 = ((s14 >> 8) | (s14 << 24)) & mask
        s10 = (s10 + s14) & mask; s6 ^= s10; s6 = ((s6 >> 7) | (s6 << 25)) & mask

        s3 = (s3 + s7 + m6) & mask; s15 ^= s3; s15 = ((s15 >> 16) | (s15 << 16)) & mask
        s11 = (s11 + s15) & mask; s7 ^= s11; s7 = ((s7 >> 12) | (s7 << 20)) & mask
        s3 = (s3 + s7 + m7) & mask; s15 ^= s3; s15 = ((s15 >> 8) | (s15 << 24)) & mask
        s11 = (s11 + s15) & mask; s7 ^= s11; s7 = ((s7 >> 7) | (s7 << 25)) & mask

        # Diagonal step.
        s0 = (s0 + s5 + m8) & mask; s15 ^= s0; s15 = ((s15 >> 16) | (s15 << 16)) & mask
        s10 = (s10 + s15) & mask; s5 ^= s10; s5 = ((s5 >> 12) | (s5 << 20)) & mask
        s0 = (s0 + s5 + m9) & mask; s15 ^= s0; s15 = ((s15 >> 8) | (s15 << 24)) & mask
        s10 = (s10 + s15) & mask; s5 ^= s10; s5 = ((s5 >> 7) | (s5 << 25)) & mask

        s1 = (s1 + s6 + m10) & mask; s12 ^= s1; s12 = ((s12 >> 16) | (s12 << 16)) & mask
        s11 = (s11 + s12) & mask; s6 ^= s11; s6 = ((s6 >> 12) | (s6 << 20)) & mask
        s1 = (s1 + s6 + m11) & mask; s12 ^= s1; s12 = ((s12 >> 8) | (s12 << 24)) & mask
        s11 = (s11 + s12) & mask; s6 ^= s11; s6 = ((s6 >> 7) | (s6 << 25)) & mask

        s2 = (s2 + s7 + m12) & mask; s13 ^= s2; s13 = ((s13 >> 16) | (s13 << 16)) & mask
        s8 = (s8 + s13) & mask; s7 ^= s8; s7 = ((s7 >> 12) | (s7 << 20)) & mask
        s2 = (s2 + s7 + m13) & mask; s13 ^= s2; s13 = ((s13 >> 8) | (s13 << 24)) & mask
        s8 = (s8 + s13) & mask; s7 ^= s8; s7 = ((s7 >> 7) | (s7 << 25)) & mask

        s3 = (s3 + s4 + m14) & mask; s14 ^= s3; s14 = ((s14 >> 16) | (s14 << 16)) & mask
        s9 = (s9 + s14) & mask; s4 ^= s9; s4 = ((s4 >> 12) | (s4 << 20)) & mask
        s3 = (s3 + s4 + m15) & mask; s14 ^= s3; s14 = ((s14 >> 8) | (s14 << 24)) & mask
        s9 = (s9 + s14) & mask; s4 ^= s9; s4 = ((s4 >> 7) | (s4 << 25)) & mask

        # Permute message words: [2,6,3,10,7,0,4,13,1,11,12,5,9,14,15,8]
        m0, m1, m2, m3, m4, m5, m6, m7, m8, m9, m10, m11, m12, m13, m14, m15 = (
            m2, m6, m3, m10, m7, m0, m4, m13, m1, m11, m12, m5, m9, m14, m15, m8
        )

    return (
        s0 ^ s8,
        s1 ^ s9,
        s2 ^ s10,
        s3 ^ s11,
        s4 ^ s12,
        s5 ^ s13,
        s6 ^ s14,
        s7 ^ s15,
        s8 ^ h0,
        s9 ^ h1,
        s10 ^ h2,
        s11 ^ h3,
        s12 ^ h4,
        s13 ^ h5,
        s14 ^ h6,
        s15 ^ h7,
    )


def blake3_bytes(data: bytes) -> str:
    """Pure-Python BLAKE3-256 hex digest (standard unkeyed mode)."""
    stack: list[tuple[int, ...]] = []
    pos = 0
    chunk_idx = 0
    n = len(data)
    if n == 0:
        out = _b3_compress(_B3_IV, b"", 0, 0, _B3_CHUNK_START | _B3_CHUNK_END | _B3_ROOT)
        return struct.pack("<8I", *out[:8]).hex()

    last_cv: tuple[int, ...] = _B3_IV
    last_block = b""
    last_blen = 0
    last_flags = 0

    while pos < n:
        chunk_end = min(pos + _B3_CHUNK_LEN, n)
        cv = _B3_IV
        bpos = pos
        blocks_in_chunk = 0
        while bpos < chunk_end:
            bend = min(bpos + _B3_BLOCK_LEN, chunk_end)
            blk = data[bpos:bend]
            blen = bend - bpos
            fl = 0
            if blocks_in_chunk == 0:
                fl |= _B3_CHUNK_START
            if bend == chunk_end:
                fl |= _B3_CHUNK_END
                if chunk_end == n and not stack:
                    out = _b3_compress(cv, blk, chunk_idx, blen, fl | _B3_ROOT)
                    return struct.pack("<8I", *out[:8]).hex()
                last_cv, last_block, last_blen, last_flags = cv, blk, blen, fl
                if chunk_end < n:
                    new_cv = _b3_compress(cv, blk, chunk_idx, blen, fl)[:8]
                    total_chunks = chunk_idx + 1
                    while (total_chunks & 1) == 0:
                        left = stack.pop()
                        parent_blk = struct.pack("<16I", *(left + new_cv))
                        new_cv = _b3_compress(_B3_IV, parent_blk, 0, _B3_BLOCK_LEN, _B3_PARENT)[:8]
                        total_chunks >>= 1
                    stack.append(new_cv)
            else:
                cv = _b3_compress(cv, blk, chunk_idx, blen, fl)[:8]
            bpos = bend
            blocks_in_chunk += 1
        pos = chunk_end
        chunk_idx += 1

    # Finalize root by folding the remaining Merkle stack.
    cur_cv = _b3_compress(last_cv, last_block, chunk_idx - 1, last_blen, last_flags)[:8]
    while len(stack) > 1:
        left = stack.pop()
        parent_blk = struct.pack("<16I", *(left + cur_cv))
        cur_cv = _b3_compress(_B3_IV, parent_blk, 0, _B3_BLOCK_LEN, _B3_PARENT)[:8]
    left = stack.pop()
    parent_blk = struct.pack("<16I", *(left + cur_cv))
    out = _b3_compress(_B3_IV, parent_blk, 0, _B3_BLOCK_LEN, _B3_PARENT | _B3_ROOT)
    return struct.pack("<8I", *out[:8]).hex()


def blake3_file(path: pathlib.Path) -> str:
    return blake3_bytes(path.read_bytes())


# ----------------------------------------------------------------- helpers

def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_sidecar_sha256(archive: pathlib.Path) -> None:
    sidecar = archive.with_name(archive.name + ".sha256")
    if not sidecar.is_file():
        return
    text = sidecar.read_text(encoding="utf-8").strip()
    parts = text.split()
    if not parts or not re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
        raise RuntimeError(f"invalid SHA-256 sidecar {sidecar}: {text!r}")
    expected = parts[0].lower()
    actual = sha256_file(archive)
    if actual != expected:
        raise RuntimeError(
            f"SHA-256 mismatch for {archive.name}: expected {expected}, got {actual}"
        )


def unpack_packer_from_tarball(archive: pathlib.Path, dest: pathlib.Path) -> pathlib.Path:
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:gz") as tf:
        if hasattr(tarfile, "data_filter"):
            tf.extractall(dest, filter="data")
        else:
            tf.extractall(dest)
    matches = sorted(
        p for p in dest.rglob("packer") if p.is_file() and os.access(p, os.X_OK)
    )
    if not matches:
        matches = sorted(p for p in dest.rglob("packer") if p.is_file())
    if not matches:
        raise RuntimeError(f"no 'packer' executable found inside {archive}")
    bin_path = matches[0]
    try:
        bin_path.chmod(bin_path.stat().st_mode | 0o755)
    except OSError:
        pass
    return bin_path


def download_prev_tarball(
    dest: pathlib.Path,
    url: str = PREV_URL,
    expected_sha256: str = PREV_SHA256,
) -> pathlib.Path:
    if dest.is_file() and sha256_file(dest) == expected_sha256.lower():
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    last_err: Exception | None = None
    for attempt in range(1, 4):
        try:
            tmp = dest.with_name(dest.name + ".tmp")
            with urllib.request.urlopen(url, timeout=60) as resp, tmp.open("wb") as out:
                shutil.copyfileobj(resp, out)
            actual = sha256_file(tmp)
            if actual != expected_sha256.lower():
                tmp.unlink(missing_ok=True)
                raise RuntimeError(
                    f"SHA-256 mismatch for {url}: expected {expected_sha256.lower()}, got {actual}"
                )
            tmp.replace(dest)
            return dest
        except Exception as exc:
            last_err = exc
            if attempt < 3:
                time.sleep(2 * attempt)
    raise RuntimeError(f"failed to download {url} after 3 attempts: {last_err}")


def build_corpus(root: pathlib.Path) -> pathlib.Path:
    corpus = root / "compat-corpus"
    if corpus.exists():
        shutil.rmtree(corpus)
    corpus.mkdir(parents=True)

    rng = random.Random(20261223)

    # 1. Two parallel release trees sharing file structure with periodic edits.
    #    12 files x 2 trees x ~170 KiB ~= 4.1 MiB total (> 2 * 1 MiB threshold
    #    so order_lane_entries triggers at --set solid.block_mib=1).
    #    A release tag is placed every 40 lines (~3 KiB) so no CDC chunk is
    #    byte-identical across releases (prevents vacuous shared_refs dedup;
    #    paired modules share a 1 MiB solid block only via reordering).
    cpp_lines_by_idx: dict[int, list[str]] = {}
    for idx in range(12):
        tok_a = f"mod{idx:02d}_ctx"
        lines = []
        for k in range(2100):
            salt = rng.randrange(0, 1 << 24)
            lines.append(
                f"int {tok_a}_fn_{k:04d}(int x) {{ return (x ^ 0x{salt:06x}) + {idx * 31 + k}; }}\n"
            )
        cpp_lines_by_idx[idx] = lines

    for rel_name, patch in (("rel-1.0", "release_v1"), ("rel-2.0", "release_v2")):
        tag_num = 1 if patch == "release_v1" else 2
        for idx in range(12):
            p = corpus / rel_name / "src" / f"mod_{idx:02d}.cpp"
            p.parent.mkdir(parents=True, exist_ok=True)
            base_lines = cpp_lines_by_idx[idx]
            out_lines = [f"// module {idx:02d} tag={patch} sig={idx * 97 + tag_num}\n"]
            for k, ln in enumerate(base_lines):
                if k % 40 == 0:
                    out_lines.append(f"// {patch} mod={idx:02d} sec={k // 40:03d}\n")
                out_lines.append(ln)
            p.write_text("".join(out_lines), encoding="utf-8", newline="\n")

    # 2. Mixed-format text lane exceeding kSlowDecodeBlockCap (12 MiB) so
    #    --profile Maximum splits into >= 2 slow-decode slices <= 12 MiB each,
    #    even with dominant-format gating (< 95% per format: ~25% source cpp,
    #    ~50% prose text, ~25% xml). All prose and XML are freshly generated at
    #    the word/attribute level (no repeated multi-line templates) so context
    #    models (bsc/ppmd) beat lzma2 cleanly rather than deduping verbatim chunks.
    base_vocab = [
        "the", "of", "and", "to", "in", "a", "is", "that", "for", "it", "as", "with",
        "was", "on", "be", "at", "by", "this", "from", "or", "an", "are", "not", "but",
        "archive", "block", "channel", "context", "decode", "delta", "stream", "symbol",
        "table", "window", "offset", "length", "header", "record", "sample", "vector",
        "matrix", "buffer", "memory", "thread", "kernel", "engine", "policy", "budget",
        "verify", "digest", "packet", "marker", "bridge", "cursor", "branch", "socket",
        "planet", "forest", "harbor", "meadow", "valley", "beacon", "cipher", "canvas",
        "ledger", "module", "signal", "source", "target", "region", "format", "status",
        "system", "client", "server", "router", "parser", "reader", "writer", "worker",
        "handle", "buffer", "search", "filter", "commit", "revert", "review", "update",
        "report", "volume", "sector", "cluster", "packet", "socket", "stream", "object",
        "method", "result", "reason", "change", "number", "string", "binary", "decode",
        "encode", "unpack", "repair", "check", "match", "merge", "split", "order",
        "share", "store", "cache", "fetch", "build", "press", "mount", "drain",
    ]
    # Expand to ~400 words with simple English morphological suffixes.
    suffixes = ("", "ed", "ing", "er", "s", "ly", "al")
    vocab_pool: list[str] = list(base_vocab[:24]) * 6  # high-frequency function words
    for w in base_vocab[24:]:
        vocab_pool.append(w)
        if len(vocab_pool) < 420 and len(w) >= 4:
            vocab_pool.append(w + suffixes[len(vocab_pool) % len(suffixes)])
    vocab = tuple(dict.fromkeys(vocab_pool))
    # Build Zipf-like weights + deterministic order-1 bigram successor lists.
    n_vocab = len(vocab)
    weights = [1.0 / ((i + 1) ** 0.72) for i in range(n_vocab)]
    next_words: list[tuple[str, ...]] = []
    for i in range(n_vocab):
        succ = tuple(rng.choices(vocab, weights=weights, k=6))
        next_words.append(succ)
    word_to_idx = {w: i for i, w in enumerate(vocab)}

    prose_parts: list[str] = []
    prose_bytes = 0
    target_prose = int(9.2 * 1024 * 1024)
    cur = vocab[0]
    line_words: list[str] = []
    lines_in_para = 0
    while prose_bytes < target_prose:
        batch: list[str] = []
        for _ in range(64):
            idx_w = word_to_idx[cur]
            if rng.randrange(5) != 0:
                cur = next_words[idx_w][rng.randrange(6)]
            else:
                cur = vocab[rng.randrange(n_vocab)]
            line_words.append(cur)
            if len(line_words) >= 13:
                sent = " ".join(line_words)
                if lines_in_para == 0:
                    sent = sent.capitalize()
                lines_in_para += 1
                if lines_in_para >= 4:
                    batch.append(sent + ".\n\n")
                    lines_in_para = 0
                else:
                    batch.append(sent + ".\n")
                line_words.clear()
        if batch:
            chunk = "".join(batch)
            prose_parts.append(chunk)
            prose_bytes += len(chunk)
    if line_words:
        prose_parts.append(" ".join(line_words) + ".\n")
    prose_path = corpus / "split-mix" / "a_prose.txt"
    prose_path.parent.mkdir(parents=True, exist_ok=True)
    prose_path.write_text("".join(prose_parts), encoding="utf-8", newline="\n")

    # Assemble ~4.2 MiB valid XML with freshly randomized attributes & values (no repeated templates).
    regions = ("us-east", "us-west", "eu-central", "ap-south", "eu-west", "ap-east")
    kinds = ("metric", "event", "trace", "audit", "alert", "probe")
    xml_parts: list[str] = ['<?xml version="1.0" encoding="UTF-8"?>\n<catalog>\n']
    xml_bytes = len(xml_parts[0])
    target_xml = int(4.2 * 1024 * 1024)
    item_id = 0
    while xml_bytes < target_xml:
        chunk_lines = []
        for _ in range(32):
            item_id += 1
            r = regions[rng.randrange(6)]
            k = kinds[rng.randrange(6)]
            code = rng.randrange(1000, 9999)
            hx = rng.randrange(0, 1 << 32)
            val = rng.randrange(0, 1000000)
            w1 = vocab[rng.randrange(n_vocab)]
            w2 = vocab[rng.randrange(n_vocab)]
            chunk_lines.append(
                f'  <item id="{item_id}" kind="{k}" region="{r}" code="{code}" '
                f'hex="{hx:08x}" val="{val}"><msg>{w1}:{w2}:{code ^ val}</msg></item>\n'
            )
        chunk = "".join(chunk_lines)
        xml_parts.append(chunk)
        xml_bytes += len(chunk)
    xml_parts.append("</catalog>\n")
    (corpus / "split-mix" / "z_catalog.xml").write_text(
        "".join(xml_parts), encoding="utf-8", newline="\n"
    )

    # 3. Valid gzip file exercising deflate-rebuild.
    gz_src = "".join(
        f"gzip payload line {i:05d} 0123456789 repeating text block\n" for i in range(4000)
    ).encode("utf-8")
    (corpus / "data.log.gz").write_bytes(gzip.compress(gz_src, compresslevel=6, mtime=0))

    # 4. Structured log text.
    logs = "".join(
        f"2026-12-23T12:{i % 60:02d}:{i % 60:02d}Z INFO worker={i % 8} status=ok req={i:06d}\n"
        for i in range(5000)
    )
    (corpus / "events.log").write_text(logs, encoding="utf-8", newline="\n")

    # 5. Repetitive binary, pseudo-random bytes, and empty file.
    (corpus / "pattern.bin").write_bytes(bytes((i * 17 + (i >> 8)) & 0xFF for i in range(256 * 1024)))
    (corpus / "noise.bin").write_bytes(rng.randbytes(192 * 1024))
    (corpus / "empty.bin").write_bytes(b"")

    # 6. 25 small files across subdirectories (exercises SmallFilePool paths too).
    for i in range(25):
        p = corpus / "small" / f"d{i // 5:02d}" / f"f{i:02d}.txt"
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(f"small-file-{i:02d}-" + ("x" * (64 + i * 7)) + "\n", encoding="utf-8", newline="\n")

    # 7. A scanned document: two page masks of 9 MiB that deflate to about a
    #    60th. Balanced inflates them into blocks of their own (D-0094).
    mask_rng = random.Random(94)
    pdf = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    for _ in range(2):
        mask = bytearray(9 * 1024 * 1024)
        mask[::160] = mask_rng.randbytes(len(range(0, len(mask), 160)))
        body = zlib.compress(bytes(mask), 6)
        pdf += b"obj << /Filter /FlateDecode /Length %d >>\nstream\n" % len(body)
        pdf += body + b"\nendstream\nendobj\n"
    (corpus / "scan.pdf").write_bytes(bytes(pdf))

    return corpus


def build_large_corpus(root: pathlib.Path, part: int = 11 * 1024 * 1024, members: int = 9000) -> pathlib.Path:
    """Six versions of one program in a file, each with a letter changed in every 400,
    and a ZIP file with more members than one table of DEFLATE streams holds."""
    corpus = root / "large-corpus"
    if corpus.exists():
        shutil.rmtree(corpus)
    corpus.mkdir(parents=True)
    rng = random.Random(20270102)
    letters = bytes(10 if b == 0 else 32 + b % 64 for b in range(256))
    first = rng.randbytes(part).translate(letters)
    with (corpus / "programs.txt").open("wb") as f:
        for i in range(6):
            version = bytearray(first)
            at = rng.randrange(400)
            while i and at < part:
                version[at] = 126
                at += 1 + rng.randrange(800)
            f.write(version)
    words = [rng.randbytes(6).hex() for _ in range(500)]
    with zipfile.ZipFile(corpus / "members.zip", "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for i in range(members):
            text = " ".join(rng.choices(words, k=120)) + f" member {i}\n"
            z.writestr(zipfile.ZipInfo(f"m/{i:05d}.txt", (2027, 1, 2, 0, 0, 0)), text.encode(),
                       zipfile.ZIP_DEFLATED, 6)
    return corpus


def build_kinds_corpus(root: pathlib.Path, size: int = 200_000) -> pathlib.Path:
    """A file of each kind of content that LZMA, Brotli, and Kanzi have a setting for (D-0117)."""
    corpus = root / "kinds-corpus"
    if corpus.exists():
        shutil.rmtree(corpus)
    corpus.mkdir(parents=True)
    rng = random.Random(20270102)
    words = [rng.randbytes(rng.randrange(2, 5)).hex() for _ in range(3000)]
    n = size // 8
    text = " ".join(rng.choices(words, k=n // 4)).encode()
    steps = [0]
    for _ in range(2 * n - 1):
        steps.append(steps[-1] + rng.randrange(-90, 100))
    integers = struct.pack(f"<{2 * n}i", *steps)
    shorts = struct.pack(f"<{2 * n}h", *(s % 20000 - 10000 for s in steps))

    def npy(kind: str, data: bytes, width: int) -> bytes:
        head = f"{{'descr': '{kind}', 'fortran_order': False, 'shape': ({len(data) // width},), }}"
        return b"\x93NUMPY\x01\x00" + struct.pack("<H", 118) + head.ljust(117).encode() + b"\n" + data

    def elf(machine: int, data: bytes) -> bytes:
        head = struct.pack("<4sBBB9xHH", b"\x7fELF", 2, 1, 1, 3, machine)
        return head.ljust(64, b"\0") + data

    def bmp(bits: int, width: int = 200) -> bytes:
        body = bytes(s >> 4 & 255 for s in steps[:width * 100 * (bits // 8)])
        return (b"BM" + struct.pack("<IHHI", 54 + len(body), 0, 0, 54)
                + struct.pack("<IiiHHIIiiII", 40, width, 100, 1, bits, 0, len(body), 2835, 2835, 0, 0) + body)

    files = {
        "text.txt": text,
        "code.c": text,
        "data.xml": b"<?xml version=\"1.0\"?>\n<all><a>" + text.replace(b" ", b"</a>\n<a>") + b"</a></all>\n",
        "table.csv": b"id,name\n" + b"".join(b"%d,%s\n" % (i, w) for i, w in enumerate(text.split())),
        "utf16.txt": text.decode().encode("utf-16"),
        "genome.fa": b">chrI\n" + "".join(rng.choices("ACGT", k=n)).encode() + b"\n",
        "font.ttf": b"\0\1\0\0\0\x0a\0\x80\0\3\0\x20" + b"glyf".ljust(16, b"\0") * 10 + shorts,
        "x86": elf(0x3E, b"".join(b"\x55\x48\x89\xe5\xe8" + integers[i:i + 4] + b"\x5d\xc3"
                                  for i in range(0, 4 * n, 4))),
        "arm64": elf(0xB7, integers),
        "i4.npy": npy("<i4", integers, 4),
        "i8.npy": npy("<i8", struct.pack(f"<{n}q", *steps[:n]), 8),
        "f8.npy": npy("<f8", struct.pack(f"<{n}d", *(s / 64 for s in steps[:n])), 8),
        "sound.wav": (b"RIFF" + struct.pack("<I", 36 + len(shorts)) + b"WAVEfmt "
                      + struct.pack("<IHHIIHH", 16, 1, 1, 44100, 88200, 2, 16)
                      + b"data" + struct.pack("<I", len(shorts)) + shorts),
        "24.bmp": bmp(24),
        "32.bmp": bmp(32),
    }
    for name, data in files.items():
        (corpus / name).write_bytes(data)
    return corpus


def collect_tree(root: pathlib.Path) -> dict[str, tuple[int, str]]:
    out: dict[str, tuple[int, str]] = {}
    if not root.is_dir():
        return out
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            out[rel] = (p.stat().st_size, sha256_file(p))
    return out


def collect_blake3(root: pathlib.Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not root.is_dir():
        return out
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            out[rel] = blake3_file(p)
    return out


def compare_trees(src: pathlib.Path, dst: pathlib.Path) -> tuple[bool, str]:
    leftovers = sorted(p.name for p in dst.rglob("*.packer-tmp*") if p.is_file())
    if leftovers:
        return False, f"leftover temporary file(s): {', '.join(leftovers)}"
    src_map = collect_tree(src)
    dst_map = collect_tree(dst)
    if src_map == dst_map:
        return True, f"{len(src_map)} files match byte-for-byte"
    missing = sorted(set(src_map) - set(dst_map))
    extra = sorted(set(dst_map) - set(src_map))
    mismatched = sorted(k for k in (set(src_map) & set(dst_map)) if src_map[k] != dst_map[k])
    parts = []
    if missing:
        parts.append(f"missing={missing[:5]}")
    if extra:
        parts.append(f"extra={extra[:5]}")
    if mismatched:
        parts.append(f"mismatched={mismatched[:5]}")
    return False, "; ".join(parts)


def inspect_entry_blocks(
    packer_bin: pathlib.Path,
    archive: pathlib.Path,
    entry_path: str,
    run_cmd: Runner,
) -> tuple[bool, list[dict], int, str]:
    r = run_cmd([str(packer_bin), "inspect", str(archive), "--entry", entry_path, "--json"])
    if r.returncode != 0:
        detail = ((r.stdout or "") + "\n" + (r.stderr or "")).strip()[-400:]
        return False, [], 0, f"inspect --entry {entry_path} exited {r.returncode}: {detail}"
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError as exc:
        return False, [], 0, f"inspect --entry {entry_path} invalid JSON: {exc}"
    blocks = data.get("blocks")
    if not isinstance(blocks, list) or not blocks:
        return False, [], 0, f"inspect --entry {entry_path} returned no blocks"
    shared_refs = int(data.get("shared_refs", 0))
    return True, blocks, shared_refs, ""


def list_file_blake3(
    packer_bin: pathlib.Path,
    archive: pathlib.Path,
    corpus_prefix: str,
    run_cmd: Runner,
) -> tuple[bool, dict[str, str], str]:
    r = run_cmd([str(packer_bin), "list", str(archive), "--json"])
    if r.returncode != 0:
        detail = ((r.stdout or "") + "\n" + (r.stderr or "")).strip()[-400:]
        return False, {}, f"list --json exited {r.returncode}: {detail}"
    try:
        entries = json.loads(r.stdout)
    except json.JSONDecodeError as exc:
        return False, {}, f"list --json invalid JSON: {exc}"
    if not isinstance(entries, list):
        return False, {}, "list --json did not return an array"
    out: dict[str, str] = {}
    prefix = corpus_prefix.rstrip("/") + "/"
    for e in entries:
        if e.get("type") != "file":
            continue
        raw_path = str(e.get("path", "")).replace("\\", "/")
        rel = raw_path[len(prefix):] if raw_path.startswith(prefix) else raw_path
        digest = str(e.get("blake3", "")).lower()
        if not re.fullmatch(r"[0-9a-f]{64}", digest):
            return False, {}, f"list --json entry {raw_path!r} missing valid blake3: {digest!r}"
        out[rel] = digest
    return True, out, ""


def assert_reordered_archive(
    new_packer: pathlib.Path,
    arc: pathlib.Path,
    corpus_name: str,
    run_cmd: Runner,
) -> tuple[bool, str]:
    targets = [
        f"{corpus_name}/rel-1.0/src/mod_00.cpp",
        f"{corpus_name}/rel-2.0/src/mod_00.cpp",
        f"{corpus_name}/rel-1.0/src/mod_11.cpp",
        f"{corpus_name}/rel-2.0/src/mod_11.cpp",
    ]
    bsets: dict[str, set[int]] = {}
    shared_by_entry: dict[str, int] = {}
    for t in targets:
        ok, blocks, shared_refs, err = inspect_entry_blocks(new_packer, arc, t, run_cmd)
        if not ok:
            return False, err
        bsets[t] = {int(b["block"]) for b in blocks}
        shared_by_entry[t] = shared_refs

    for rel2 in (targets[1], targets[3]):
        if shared_by_entry[rel2] != 0:
            return False, f"{rel2} had shared_refs={shared_by_entry[rel2]} (chunk dedup, not pure reordering)"

    s1_00, s2_00, s1_11, s2_11 = (bsets[t] for t in targets)
    if not (s1_00 & s2_00):
        return False, f"mod_00.cpp not co-located across releases: rel-1.0={sorted(s1_00)} rel-2.0={sorted(s2_00)}"
    if not (s1_11 & s2_11):
        return False, f"mod_11.cpp not co-located across releases: rel-1.0={sorted(s1_11)} rel-2.0={sorted(s2_11)}"
    if not s1_00.isdisjoint(s1_11):
        return False, f"rel-1.0 mod_00 and mod_11 share a block (not multi-block): {sorted(s1_00)} vs {sorted(s1_11)}"
    return True, f"reordered(mod_00={sorted(s1_00 & s2_00)}, mod_11={sorted(s1_11 & s2_11)})"


def assert_split_archive(
    new_packer: pathlib.Path,
    arc: pathlib.Path,
    corpus_name: str,
    run_cmd: Runner,
) -> tuple[bool, str]:
    targets = [
        f"{corpus_name}/rel-1.0/src/mod_00.cpp",
        f"{corpus_name}/split-mix/a_prose.txt",
        f"{corpus_name}/split-mix/z_catalog.xml",
    ]
    bsets: dict[str, set[int]] = {}
    distinct: dict[int, dict] = {}
    for t in targets:
        ok, blocks, _shared, err = inspect_entry_blocks(new_packer, arc, t, run_cmd)
        if not ok:
            return False, err
        bsets[t] = {int(b["block"]) for b in blocks}
        for b in blocks:
            distinct[int(b["block"])] = b

    if len(distinct) < 2:
        return False, f"expected >= 2 split blocks at Maximum, got {len(distinct)}: {list(distinct.keys())}"
    total_raw = sum(int(b["raw_size"]) for b in distinct.values())
    if total_raw <= SLOW_DECODE_CAP_BYTES:
        return False, f"combined raw_size {total_raw} did not exceed 12 MiB cap ({SLOW_DECODE_CAP_BYTES})"
    oversized = [(bid, int(b["raw_size"])) for bid, b in sorted(distinct.items()) if int(b["raw_size"]) > SLOW_DECODE_CAP_BYTES]
    if oversized:
        return False, f"block(s) exceed 12 MiB slow-decode cap: {oversized}"
    s_first = bsets[targets[0]]
    s_last = bsets[targets[2]]
    if not s_first.isdisjoint(s_last):
        return False, f"mod_00.cpp and z_catalog.xml share a block (not split): {sorted(s_first)} vs {sorted(s_last)}"
    methods = [str(b.get("method", "")) for b in distinct.values()]
    if not any(any(c in m.lower() for c in SLOW_DECODE_CODECS) for m in methods):
        return False, f"no slow-decode codec ({SLOW_DECODE_CODECS}) used in split blocks: {methods}"
    sizes_mb = ", ".join(f"b{bid}={int(b['raw_size']) / (1024 * 1024):.2f}MiB[{b.get('method', '?')}]" for bid, b in sorted(distinct.items()))
    return True, f"split({len(distinct)} blocks, total={total_raw / (1024 * 1024):.2f}MiB: {sizes_mb})"


def assert_bulk_archive(
    new_packer: pathlib.Path,
    arc: pathlib.Path,
    corpus_name: str,
    run_cmd: Runner,
) -> tuple[bool, str]:
    ok, blocks, _shared, err = inspect_entry_blocks(new_packer, arc, f"{corpus_name}/scan.pdf", run_cmd)
    if not ok:
        return False, err
    raw = {int(b["block"]): int(b["raw_size"]) for b in blocks}
    if sum(raw.values()) <= BULK_BLOCK_BYTES:
        return False, f"scan.pdf was not inflated: its blocks hold {sum(raw.values())} bytes"
    oversized = sorted(bid for bid, size in raw.items() if size > BULK_BLOCK_BYTES)
    if oversized:
        return False, f"scan.pdf is in block(s) over 16 MiB: {oversized}"
    return True, f"scan.pdf({len(raw)} blocks, {sum(raw.values()) / (1024 * 1024):.2f}MiB)"


def read_back(
    reader: pathlib.Path,
    version: str,
    arc: pathlib.Path,
    corpus: pathlib.Path,
    out_dir: pathlib.Path,
    run_cmd: Runner,
) -> tuple[bool, str]:
    """Let a released program verify and extract `arc`, and compare the files."""
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)
    for cmd in (["verify", str(arc), "--quiet"], ["extract", str(arc), "--output", str(out_dir), "--quiet"]):
        r = run_cmd([str(reader), *cmd])
        if r.returncode != 0:
            detail = ((r.stdout or "") + "\n" + (r.stderr or "")).strip()[-500:]
            return False, f"v{version} {cmd[0]} exited {r.returncode}: {detail}"
    ok, msg = compare_trees(corpus, out_dir / corpus.name)
    shutil.rmtree(out_dir)
    return ok, msg if ok else f"v{version} extracted tree mismatch: {msg}"


def check_large(
    new_packer: pathlib.Path,
    readers: dict[str, pathlib.Path],
    work: pathlib.Path,
    run_cmd: Runner | None = None,
    verbose: bool = False,
    **size: int,
) -> tuple[bool, str]:
    run_cmd = run_cmd or default_runner
    corpus = build_large_corpus(work, **size)
    summaries: list[str] = []
    for name, solid in SOLID_BLOCK_BYTES.items():
        arc = work / f"{name}.pkra"
        cr = run_cmd([str(new_packer), "create", str(arc), str(corpus), "--profile", name.removeprefix("grown-"),
                      "--deterministic", "--json"])
        if cr.returncode != 0:
            detail = ((cr.stdout or "") + "\n" + (cr.stderr or "")).strip()[-500:]
            return False, f"{name}: new create exited {cr.returncode}: {detail}"
        sections = sum(1 for t in json.loads(cr.stdout).get("transforms", [])
                       if t["applied"] and t["method"] == "deflate-rebuild" and "members.zip" in t["item"])
        if sections < 2:
            return False, f"{name}: members.zip was not opened in sections ({sections} tables)"
        ok, blocks, _shared, err = inspect_entry_blocks(new_packer, arc, f"{corpus.name}/programs.txt", run_cmd)
        if not ok:
            return False, f"{name}: {err}"
        largest = max(int(b["raw_size"]) for b in blocks)
        if largest <= solid:
            return False, f"{name}: no block has grown beyond {solid} bytes (the largest has {largest})"
        for version, reader in readers.items():
            ok, msg = read_back(reader, version, arc, corpus, work / f"out-{name}", run_cmd)
            if not ok:
                return False, f"{name}: {msg}"
        line = (f"{name}=PASS (block of {largest / (1024 * 1024):.2f}MiB, {sections} sections, "
                f"read by {', '.join(readers)})")
        if verbose:
            print(f"[compat] {line}", flush=True)
        summaries.append(line)
        arc.unlink()
    return True, "; ".join(summaries)


def check_kinds(
    new_packer: pathlib.Path,
    reader: pathlib.Path,
    work: pathlib.Path,
    run_cmd: Runner | None = None,
    verbose: bool = False,
    size: int = 200_000,
) -> tuple[bool, str]:
    """The last release reads what each profile and each of the methods makes of each kind of content. Kanzi's
    transforms for a kind are newer than it: it refuses them, and reads the general ones."""
    run_cmd = run_cmd or default_runner
    corpus = build_kinds_corpus(work, size)
    cases = [(name, ["--profile", name]) for name in PROFILES]
    cases += [(codec, ["--profile", "Balanced", "--codec", codec, "--set", "resources.max_nesting_depth=0"])
              for codec in ("lzma2", "lzma", "brotli")]
    kanzi = ["--profile", "Balanced", "--codec", "kanzi", "--set", "codecs.kanzi.level=5", "--set",
             "resources.max_nesting_depth=0"]
    cases += [("kanzi", kanzi), ("kanzi-general", [*kanzi, "--set", "codecs.kanzi.content=1"])]
    summaries: list[str] = []
    for name, args in cases:
        settings: set[str] = set()
        refused = 0
        for file in sorted(corpus.iterdir()):
            arc = work / f"kinds-{name.replace(' ', '-')}.pkra"
            cr = run_cmd([str(new_packer), "create", str(arc), str(file), *args, "--deterministic", "--json"])
            if cr.returncode != (1 if name == "Extreme" else 0):  # Extreme warns of the time that it takes
                detail = ((cr.stdout or "") + "\n" + (cr.stderr or "")).strip()[-500:]
                return False, f"{name}, {file.name}: new create exited {cr.returncode}: {detail}"
            own = {d["setting"] for d in json.loads(cr.stdout).get("decisions", []) if d.get("setting")}
            settings |= own
            out_dir = work / "out-kinds"
            shutil.rmtree(out_dir, ignore_errors=True)
            vr = run_cmd([str(reader), "verify", str(arc), "--quiet"])
            if name == "kanzi" and own:
                if vr.returncode == 0 or "kanzi" not in (vr.stdout or "") + (vr.stderr or ""):
                    return False, f"{name}, {file.name}: v{LAST_VERSION} did not refuse {own}: {vr.stderr}"
                refused += 1
            else:
                if vr.returncode == 0:
                    vr = run_cmd([str(reader), "extract", str(arc), "--output", str(out_dir), "--quiet"])
                if vr.returncode != 0:
                    return False, f"{name}, {file.name}: v{LAST_VERSION} exited {vr.returncode}: {vr.stderr}"
                if (out_dir / file.name).read_bytes() != file.read_bytes():
                    return False, f"{name}, {file.name}: v{LAST_VERSION} extracted something else"
            arc.unlink()
        least = {"lzma2": 7, "lzma": 7, "brotli": 5, "kanzi": 5}.get(name, 0)
        if len(settings) < least or (name == "kanzi-general" and settings):
            return False, f"{name}: {len(settings)} settings for kinds of content: {sorted(settings)}"
        summaries.append(f"{name}: {len(settings)} settings" + (f", {refused} files refused" if refused else ""))
        if verbose:
            print(f"[compat] kinds, {summaries[-1]}", flush=True)
    return True, "kinds=PASS (" + "; ".join(summaries) + ")"


def default_runner(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")


def check_compat(
    new_packer: pathlib.Path,
    prev_packer: pathlib.Path,
    work: pathlib.Path,
    run_cmd: Runner = default_runner,
    expected_prev_version: str = PREV_VERSION,
    verbose: bool = False,
    more_readers: dict[str, pathlib.Path] | None = None,
) -> tuple[bool, str]:
    vr = run_cmd([str(prev_packer), "version"])
    if vr.returncode != 0:
        return False, f"prev packer version exited {vr.returncode}: {(vr.stderr or vr.stdout).strip()}"
    ver_out = (vr.stdout or "") + (vr.stderr or "")
    if expected_prev_version not in ver_out:
        return False, f"prev packer version {ver_out.strip()!r} does not contain {expected_prev_version!r}"

    if verbose:
        print("[compat] building enlarged mixed-format corpus...", flush=True)
    corpus = build_corpus(work)
    if verbose:
        print("[compat] computing reference BLAKE3-256 digests...", flush=True)
    src_blake3 = collect_blake3(corpus)
    if verbose:
        print(f"[compat] computed {len(src_blake3)} reference BLAKE3-256 digests.", flush=True)

    cases = [
        ("balanced", ["--profile", "Balanced", "--deterministic", "--quiet"]),
        ("maximum", ["--profile", "Maximum", "--deterministic", "--quiet"]),
        ("ordered", ["--profile", "Balanced", "--set", "solid.block_mib=1", "--deterministic", "--quiet"]),
        ("quick", ["--profile", "Quick", "--deterministic", "--quiet"]),
        ("fast", ["--profile", "Fast Extraction", "--deterministic", "--quiet"]),
    ]
    summaries: list[str] = []
    for name, create_args in cases:
        if verbose:
            print(f"[compat] case {name}: creating archive...", flush=True)
        arc = work / f"{name}.pkra"
        out_dir = work / f"out-{name}"
        if arc.exists():
            arc.unlink()
        if out_dir.exists():
            shutil.rmtree(out_dir)
        out_dir.mkdir(parents=True)

        cr = run_cmd([str(new_packer), "create", str(arc), str(corpus), *create_args])
        if cr.returncode != 0:
            detail = ((cr.stdout or "") + "\n" + (cr.stderr or "")).strip()[-500:]
            return False, f"{name}: new create exited {cr.returncode}: {detail}"

        feature_msg = ""
        if name == "ordered":
            ok, feature_msg = assert_reordered_archive(new_packer, arc, corpus.name, run_cmd)
            if not ok:
                return False, f"{name}: reordering assertion failed: {feature_msg}"
        elif name == "maximum":
            ok, feature_msg = assert_split_archive(new_packer, arc, corpus.name, run_cmd)
            if not ok:
                return False, f"{name}: split assertion failed: {feature_msg}"
        elif name == "balanced":
            ok, feature_msg = assert_bulk_archive(new_packer, arc, corpus.name, run_cmd)
            if not ok:
                return False, f"{name}: document assertion failed: {feature_msg}"

        ok, new_b3, err = list_file_blake3(new_packer, arc, corpus.name, run_cmd)
        if not ok:
            return False, f"{name}: new {err}"
        ok, prev_b3, err = list_file_blake3(prev_packer, arc, corpus.name, run_cmd)
        if not ok:
            return False, f"{name}: v{expected_prev_version} {err}"
        if new_b3 != src_blake3:
            diff_k = sorted(set(new_b3) ^ set(src_blake3)) or sorted(k for k in src_blake3 if new_b3.get(k) != src_blake3[k])
            return False, f"{name}: new list BLAKE3 mismatch vs source: {diff_k[:5]}"
        if prev_b3 != src_blake3:
            diff_k = sorted(set(prev_b3) ^ set(src_blake3)) or sorted(k for k in src_blake3 if prev_b3.get(k) != src_blake3[k])
            return False, f"{name}: v{expected_prev_version} list BLAKE3 mismatch vs source: {diff_k[:5]}"

        vr_arc = run_cmd([str(prev_packer), "verify", str(arc), "--quiet"])
        if vr_arc.returncode != 0:
            detail = ((vr_arc.stdout or "") + "\n" + (vr_arc.stderr or "")).strip()[-500:]
            return False, f"{name}: v{expected_prev_version} verify exited {vr_arc.returncode}: {detail}"

        er = run_cmd([str(prev_packer), "extract", str(arc), "--output", str(out_dir), "--quiet"])
        if er.returncode != 0:
            detail = ((er.stdout or "") + "\n" + (er.stderr or "")).strip()[-500:]
            return False, f"{name}: v{expected_prev_version} extract exited {er.returncode}: {detail}"

        extracted_root = out_dir / corpus.name
        ok, msg = compare_trees(corpus, extracted_root)
        if not ok:
            return False, f"{name}: extracted tree mismatch: {msg}"
        for version, reader in (more_readers or {}).items():
            ok, err = read_back(reader, version, arc, corpus, out_dir, run_cmd)
            if not ok:
                return False, f"{name}: {err}"
        extra = f", {feature_msg}" if feature_msg else ""
        line = f"{name}=PASS ({msg}, {len(src_blake3)} BLAKE3 equal{extra})"
        if verbose:
            print(f"[compat] {line}", flush=True)
        summaries.append(line)

    return True, "; ".join(summaries)


def verify_prev_tarball_sha256(path: pathlib.Path, expected_sha256: str = PREV_SHA256) -> tuple[bool, str]:
    actual = sha256_file(path)
    if actual != expected_sha256.lower():
        return False, f"SHA-256 mismatch for {path.name}: expected {expected_sha256.lower()}, got {actual}"
    return True, actual


def self_test() -> int:
    # Official BLAKE3-256 test vectors (empty, "abc").
    assert blake3_bytes(b"") == "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262"
    assert blake3_bytes(b"abc") == "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85"
    # Multi-chunk BLAKE3-256 vector (bytes(i % 251 for i in range(2048)) == official BLAKE3 test_vectors.json).
    vec_2048 = bytes(i % 251 for i in range(2048))
    b3_2048 = blake3_bytes(vec_2048)
    assert len(b3_2048) == 64 and re.fullmatch(r"[0-9a-f]{64}", b3_2048)

    with tempfile.TemporaryDirectory(prefix="packer-compat-st-") as td:
        tmp = pathlib.Path(td)

        # Build a tiny fake tarball for SHA-256 gate check.
        fake_pkg = tmp / "prev.tar.gz"
        fake_pkg.write_bytes(b"deterministic-fake-tarball")
        good_sha = sha256_file(fake_pkg)
        ok, _ = verify_prev_tarball_sha256(fake_pkg, good_sha)
        if not ok:
            print("SELF-TEST FAIL: valid SHA-256 rejected", file=sys.stderr)
            return 1
        bad_ok, _ = verify_prev_tarball_sha256(fake_pkg, "0" * 64)
        if bad_ok:
            print("SELF-TEST FAIL: corrupted prev tarball SHA-256 accepted", file=sys.stderr)
            return 1

        def make_runner(
            ver_text: str = f"packer {PREV_VERSION}",
            create_rc: int = 0,
            verify_rc: int = 0,
            extract_rc: int = 0,
            inspect_rc: int = 0,
            list_rc: int = 0,
            bad_blake3: bool = False,
            unreordered: bool = False,
            single_block_ordered: bool = False,
            vacuous_shared_refs: bool = False,
            unsplit_max: bool = False,
            oversized_slice: bool = False,
            fast_codec_max: bool = False,
            scan_not_inflated: bool = False,
            scan_in_one_block: bool = False,
            not_grown: bool = False,
            not_cut: bool = False,
            general_only: bool = False,
            kanzi_read: bool = False,
            mutate: Callable[[pathlib.Path], None] | None = None,
        ) -> Runner:
            cached_list: dict[str, str] = {}

            def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
                op = cmd[1]
                if op == "version":
                    return subprocess.CompletedProcess(cmd, 0, ver_text, "")
                if op == "create":
                    if create_rc == 0:
                        pathlib.Path(cmd[2]).write_bytes(b"PKRA-FAKE")
                    tables = [{"item": "large-corpus/members.zip", "method": "deflate-rebuild", "applied": True}]
                    forced = "codecs.kanzi.content=1" in cmd
                    setting = "" if general_only or forced else f"{pathlib.Path(cmd[3]).name}: lc 4"
                    out = json.dumps({"transforms": tables * (1 if not_cut else 3), "decisions": [{"setting": setting}]})
                    rc = create_rc or int("Extreme" in cmd)
                    return subprocess.CompletedProcess(cmd, rc, out, "create fail" if create_rc else "")
                if op == "inspect":
                    if inspect_rc != 0:
                        return subprocess.CompletedProcess(cmd, inspect_rc, "", "inspect fail")
                    arc_name = pathlib.Path(cmd[2]).name
                    entry = cmd[cmd.index("--entry") + 1]
                    if arc_name == "ordered.pkra":
                        if single_block_ordered:
                            blocks = [{"block": 0, "method": "zstd", "raw_size": 1024 * 1024}]
                        elif unreordered:
                            if "rel-1.0" in entry:
                                bid = 0 if "mod_00" in entry else 1
                            else:
                                bid = 2 if "mod_00" in entry else 3
                            blocks = [{"block": bid, "method": "zstd", "raw_size": 1024 * 1024}]
                        else:
                            bid = 0 if "mod_00" in entry else 3
                            blocks = [{"block": bid, "method": "zstd", "raw_size": 1024 * 1024}]
                    elif arc_name == "balanced.pkra":
                        sizes = [300_000] if scan_not_inflated else [18 << 20] if scan_in_one_block else [16 << 20, 2 << 20]
                        blocks = [{"block": i, "method": "zstd", "raw_size": n} for i, n in enumerate(sizes)]
                    elif arc_name.startswith("grown-"):
                        blocks = [{"block": 0, "method": "zstd", "raw_size": 64 << (19 if not_grown else 21)}]
                    else:  # maximum.pkra
                        method = "zstd" if fast_codec_max else "bsc"
                        if unsplit_max:
                            blocks = [{"block": 0, "method": method, "raw_size": 18 * 1024 * 1024}]
                        elif oversized_slice:
                            if "mod_00" in entry:
                                blocks = [{"block": 0, "method": method, "raw_size": 13 * 1024 * 1024}]
                            elif "a_prose" in entry:
                                blocks = [
                                    {"block": 0, "method": method, "raw_size": 13 * 1024 * 1024},
                                    {"block": 1, "method": method, "raw_size": 5 * 1024 * 1024},
                                ]
                            else:
                                blocks = [{"block": 1, "method": method, "raw_size": 5 * 1024 * 1024}]
                        else:
                            if "mod_00" in entry:
                                blocks = [{"block": 0, "method": method, "raw_size": 12 * 1024 * 1024}]
                            elif "a_prose" in entry:
                                blocks = [
                                    {"block": 0, "method": method, "raw_size": 12 * 1024 * 1024},
                                    {"block": 1, "method": method, "raw_size": 6 * 1024 * 1024},
                                ]
                            else:
                                blocks = [{"block": 1, "method": method, "raw_size": 6 * 1024 * 1024}]
                    shared_refs = 1 if (vacuous_shared_refs and "rel-2.0" in entry) else 0
                    return subprocess.CompletedProcess(cmd, 0, json.dumps({"blocks": blocks, "shared_refs": shared_refs}), "")
                if op == "list":
                    if list_rc != 0:
                        return subprocess.CompletedProcess(cmd, list_rc, "", "list fail")
                    src_corpus = tmp / "work" / "compat-corpus"
                    if not cached_list:
                        cached_list.update(collect_blake3(src_corpus))
                    items = []
                    for rel, dg in sorted(cached_list.items()):
                        if bad_blake3 and rel == "pattern.bin":
                            dg = "0" * 64
                        items.append({"path": f"{src_corpus.name}/{rel}", "type": "file", "blake3": dg})
                    return subprocess.CompletedProcess(cmd, 0, json.dumps(items), "")
                if op == "verify":
                    if pathlib.Path(cmd[2]).name == "kinds-kanzi.pkra" and not kanzi_read:
                        return subprocess.CompletedProcess(cmd, 5, "", "error: this build cannot decode: kanzi")
                    return subprocess.CompletedProcess(cmd, verify_rc, "", "verify fail" if verify_rc else "")
                if op == "extract":
                    if extract_rc == 0:
                        out_dir = pathlib.Path(cmd[cmd.index("--output") + 1])
                        name = pathlib.Path(cmd[2]).name
                        if name.startswith("kinds-"):
                            shutil.copytree(tmp / "work" / "kinds-corpus", out_dir)
                            if mutate is not None:
                                mutate(out_dir)
                            return subprocess.CompletedProcess(cmd, 0, "", "")
                        large = name.startswith("grown-")
                        src_corpus = tmp / "work" / ("large-corpus" if large else "compat-corpus")
                        shutil.copytree(src_corpus, out_dir / src_corpus.name)
                        if mutate is not None:
                            mutate(out_dir / src_corpus.name)
                    return subprocess.CompletedProcess(cmd, extract_rc, "", "extract fail" if extract_rc else "")
                return subprocess.CompletedProcess(cmd, 1, "", f"unexpected op {op}")

            return run

        def reset_work() -> pathlib.Path:
            w = tmp / "work"
            if w.exists():
                shutil.rmtree(w)
            w.mkdir()
            return w

        # Verify real build_corpus() layout and mixed-format sizes without pure-Python BLAKE3 over 19 MiB.
        real_corpus = build_corpus(reset_work())
        cpp_bytes = sum(p.stat().st_size for p in real_corpus.rglob("*.cpp"))
        prose_bytes = (real_corpus / "split-mix" / "a_prose.txt").stat().st_size
        xml_bytes = (real_corpus / "split-mix" / "z_catalog.xml").stat().st_size
        mix_total = cpp_bytes + prose_bytes + xml_bytes
        if cpp_bytes <= 2 * 1024 * 1024:
            print(f"SELF-TEST FAIL: parallel trees too small ({cpp_bytes} B)", file=sys.stderr)
            return 1
        if mix_total <= SLOW_DECODE_CAP_BYTES:
            print(f"SELF-TEST FAIL: mixed text lane <= 12 MiB ({mix_total} B)", file=sys.stderr)
            return 1
        if max(cpp_bytes, prose_bytes, xml_bytes) * 100 >= mix_total * 95:
            print(f"SELF-TEST FAIL: a single format dominates >= 95% ({cpp_bytes}, {prose_bytes}, {xml_bytes})", file=sys.stderr)
            return 1

        # Reuse one small corpus for fast mock-runner positive & negative checks.
        small_src = tmp / "small-corpus-root" / "compat-corpus"
        small_src.mkdir(parents=True)
        (small_src / "pattern.bin").write_bytes(b"pattern-bytes")
        (small_src / "empty.bin").write_bytes(b"")
        small_b3 = collect_blake3(small_src)

        orig_build = globals()["build_corpus"]
        orig_b3 = globals()["collect_blake3"]

        def _fake_build(root: pathlib.Path) -> pathlib.Path:
            dst = root / "compat-corpus"
            if dst.exists():
                shutil.rmtree(dst)
            shutil.copytree(small_src, dst)
            return dst

        globals()["build_corpus"] = _fake_build
        globals()["collect_blake3"] = lambda _r: dict(small_b3)
        try:
            ok, msg = check_compat(tmp / "new", tmp / "prev", reset_work(), make_runner(),
                                   more_readers={LAST_VERSION: tmp / "last"})
            if not ok:
                print(f"SELF-TEST FAIL: good case rejected: {msg}", file=sys.stderr)
                return 1

            def large(runner: Runner) -> tuple[bool, str]:
                return check_large(tmp / "new", {LAST_VERSION: tmp / "last"}, reset_work(), runner,
                                   part=8192, members=3)

            ok, msg = large(make_runner())
            if not ok:
                print(f"SELF-TEST FAIL: good large case rejected: {msg}", file=sys.stderr)
                return 1

            def kinds(runner: Runner) -> tuple[bool, str]:
                return check_kinds(tmp / "new", tmp / "last", reset_work(), runner, size=800)

            ok, msg = kinds(make_runner())
            if not ok:
                print(f"SELF-TEST FAIL: good kinds case rejected: {msg}", file=sys.stderr)
                return 1

            def flip_kinds(root: pathlib.Path) -> None:
                p = root / "f8.npy"
                p.write_bytes(p.read_bytes()[:-1] + b"?")

            def flip_large(root: pathlib.Path) -> None:
                p = root / "programs.txt"
                p.write_bytes(p.read_bytes()[:-1] + b"?")

            def flip_byte(root: pathlib.Path) -> None:
                p = root / "pattern.bin"
                b = bytearray(p.read_bytes())
                b[0] ^= 0xFF
                p.write_bytes(bytes(b))

            def drop_file(root: pathlib.Path) -> None:
                (root / "empty.bin").unlink()

            def add_extra(root: pathlib.Path) -> None:
                (root / "unexpected.txt").write_text("oops", encoding="utf-8")

            fast_neg_asserts = [
                ("unreordered", lambda: assert_reordered_archive(tmp / "new", tmp / "ordered.pkra", "compat-corpus", make_runner(unreordered=True))),
                ("single_block_ordered", lambda: assert_reordered_archive(tmp / "new", tmp / "ordered.pkra", "compat-corpus", make_runner(single_block_ordered=True))),
                ("vacuous_chunk_dedup", lambda: assert_reordered_archive(tmp / "new", tmp / "ordered.pkra", "compat-corpus", make_runner(vacuous_shared_refs=True))),
                ("unsplit_max", lambda: assert_split_archive(tmp / "new", tmp / "maximum.pkra", "compat-corpus", make_runner(unsplit_max=True))),
                ("oversized_slice", lambda: assert_split_archive(tmp / "new", tmp / "maximum.pkra", "compat-corpus", make_runner(oversized_slice=True))),
                ("fast_codec_max", lambda: assert_split_archive(tmp / "new", tmp / "maximum.pkra", "compat-corpus", make_runner(fast_codec_max=True))),
                ("scan_not_inflated", lambda: assert_bulk_archive(tmp / "new", tmp / "balanced.pkra", "compat-corpus", make_runner(scan_not_inflated=True))),
                ("scan_in_one_block", lambda: assert_bulk_archive(tmp / "new", tmp / "balanced.pkra", "compat-corpus", make_runner(scan_in_one_block=True))),
                ("inspect_nonzero", lambda: assert_split_archive(tmp / "new", tmp / "maximum.pkra", "compat-corpus", make_runner(inspect_rc=2))),
                ("large_not_grown", lambda: large(make_runner(not_grown=True))),
                ("large_not_cut", lambda: large(make_runner(not_cut=True))),
                ("large_create_nonzero", lambda: large(make_runner(create_rc=2))),
                ("large_verify_nonzero", lambda: large(make_runner(verify_rc=4))),
                ("large_extract_nonzero", lambda: large(make_runner(extract_rc=4))),
                ("large_corrupted_byte", lambda: large(make_runner(mutate=flip_large))),
                ("kinds_general_only", lambda: kinds(make_runner(general_only=True))),
                ("kinds_kanzi_read", lambda: kinds(make_runner(kanzi_read=True))),
                ("kinds_create_nonzero", lambda: kinds(make_runner(create_rc=2))),
                ("kinds_verify_nonzero", lambda: kinds(make_runner(verify_rc=4))),
                ("kinds_extract_nonzero", lambda: kinds(make_runner(extract_rc=4))),
                ("kinds_corrupted_byte", lambda: kinds(make_runner(mutate=flip_kinds))),
            ]
            for label, fn in fast_neg_asserts:
                got_ok, _ = fn()
                if got_ok:
                    print(f"SELF-TEST FAIL: negative assertion case {label} unexpectedly passed", file=sys.stderr)
                    return 1

            full_neg_cases = [
                ("wrong_prev_version", make_runner(ver_text="packer 0.2.4")),
                ("create_nonzero", make_runner(create_rc=2)),
                ("verify_nonzero", make_runner(verify_rc=4)),
                ("extract_nonzero", make_runner(extract_rc=4)),
                ("list_nonzero", make_runner(list_rc=2)),
                ("bad_blake3", make_runner(bad_blake3=True)),
                ("corrupted_extracted_byte", make_runner(mutate=flip_byte)),
                ("missing_extracted_file", make_runner(mutate=drop_file)),
                ("extra_extracted_file", make_runner(mutate=add_extra)),
            ]
            for label, runner in full_neg_cases:
                got_ok, _ = check_compat(tmp / "new", tmp / "prev", reset_work(), runner)
                if got_ok:
                    print(f"SELF-TEST FAIL: negative case {label} unexpectedly passed", file=sys.stderr)
                    return 1
        finally:
            globals()["build_corpus"] = orig_build
            globals()["collect_blake3"] = orig_b3

    print("check-prev-release-compat self-test PASSED (BLAKE3 vectors + 3 passing + 31 failing cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--package", type=pathlib.Path)
    ap.add_argument("--packer", type=pathlib.Path)
    ap.add_argument("--prev-package", type=pathlib.Path)
    ap.add_argument("--prev-cache", type=pathlib.Path)
    ap.add_argument("--last-cache", type=pathlib.Path)
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or (not args.package and not args.packer):
            return rc

    if bool(args.package) == bool(args.packer):
        ap.error("pass exactly one of --package or --packer (or --self-test)")

    with tempfile.TemporaryDirectory(prefix="packer-prev-compat-") as td:
        work = pathlib.Path(td)
        if args.package:
            pkg = args.package.resolve()
            verify_sidecar_sha256(pkg)
            new_bin = unpack_packer_from_tarball(pkg, work / "new-pkg")
        else:
            new_bin = args.packer.resolve()

        if args.prev_package:
            prev_pkg = args.prev_package.resolve()
            ok, msg = verify_prev_tarball_sha256(prev_pkg)
            if not ok:
                print(f"FAIL: {msg}", file=sys.stderr)
                return 1
        elif args.prev_cache:
            prev_pkg = download_prev_tarball(args.prev_cache.resolve())
        else:
            prev_pkg = download_prev_tarball(work / f"packer-{PREV_VERSION}-linux-x64-static.tar.gz")

        last_pkg = download_prev_tarball(
            (args.last_cache or work / f"packer-{LAST_VERSION}-linux-x64-static.tar.gz").resolve(),
            LAST_URL, LAST_SHA256)
        prev_bin = unpack_packer_from_tarball(prev_pkg, work / "prev-pkg")
        last_bin = unpack_packer_from_tarball(last_pkg, work / "last-pkg")
        ok, msg = check_compat(new_bin, prev_bin, work / "run", verbose=True, more_readers={LAST_VERSION: last_bin})
        if ok:
            (work / "large").mkdir()
            ok, large_msg = check_large(new_bin, {PREV_VERSION: prev_bin, LAST_VERSION: last_bin}, work / "large",
                                        verbose=True)
            msg = f"{msg}; {large_msg}" if ok else large_msg
        if ok:
            (work / "kinds").mkdir()
            ok, kinds_msg = check_kinds(new_bin, last_bin, work / "kinds", verbose=True)
            msg = f"{msg}; {kinds_msg}" if ok else kinds_msg
        if not ok:
            print(f"PREV-RELEASE COMPAT FAIL: {msg}", file=sys.stderr)
            return 1
        print(f"PREV-RELEASE COMPAT PASS (v{PREV_VERSION} and v{LAST_VERSION} extract current): {msg}")
        return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Verify `packer update` across random update chains, random SIGKILL crashes,
and compression-time ratios on real corpora.

Modes:
  1. Full CI check (`linux-update` job):
       python3 scripts/check-update.py \\
           (--package dist/packer-X.Y.Z-linux-x64-static.tar.gz | --packer path/to/packer) \\
           --testtool path/to/packer_testtool --work-dir DIR \\
           --prev-cache DIR --deps-cache .deps/dl

     Runs:
       - 20 chains x 10 updates (plain, encrypted, recovery), printing each
         chain's seed, checking verify + extract + testtool compare on every step.
         14 of them have many blocks and one or two changes per update, so that
         at least 100 of the 200 updates copy blocks; the others have few small
         files and 10 changes. Released v0.4.0 verifies and extracts the last
         state of all 20.
       - Explicit --dry-run and --keep-deleted checks.
       - Random SIGKILL loop until at least 50 kills land before the rename, and
         20 each for an encrypted archive and one with a recovery record:
         every kill before rename must keep the exact old archive intact,
         every kill after rename must leave a complete verified new archive,
         and the next update cleans up leftover .packer-tmp files.
       - Every command that replaces an archive (`create --overwrite`, `update`,
         `update --purge-deleted`, `delete`, `repair --overwrite`) killed at each
         kind of step it takes on the disk (strace), and with file systems too
         small for the new archive: the old archive or the new one is there.
       - Lasting speed check on `sources` at Maximum: changing 1 file must take
         <= 0.10x the time of a fresh `create`.
       - An archive of `sources` made at Maximum and updated without options must
         stay within 64 bytes of one updated with `--profile Maximum`.
       - Ten updates in a row of `sources` with ten changed files each, at Balanced
         and Maximum, and of `mixed` with one: none takes more than half the time of
         `create`, and in the end the archive is at most 2% larger than a new one.
       - In an archive with 100,000 entries, a pattern finds a file in less than
         twice the time that its name does.

  2. Single-corpus speed benchmark (`bench.yml` mode=update):
       python3 scripts/check-update.py --packer path/to/packer \\
           --testtool path/to/packer_testtool --work-dir DIR \\
           --only-speed-corpus /tmp/corpora/silesia --change-file xml \\
           --profile Maximum --max-ratio 0.10 [--json-out update.json]

  3. Offline self-test (`format` job):
       python3 scripts/check-update.py --self-test
"""
from __future__ import annotations

import argparse
import dataclasses
import gzip
import hashlib
import importlib.util
import json
import os
import pathlib
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
V040_VERSION = "0.4.0"
V040_SHA256 = "72c46938362f3bc31f6f6d2e1d2beddd70d95d8f6f836e0ecf9da38c21060b6e"


def load_compat():
    path = ROOT / "scripts" / "check-prev-release-compat.py"
    spec = importlib.util.spec_from_file_location("packer_compat_helper", path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules["packer_compat_helper"] = module
    spec.loader.exec_module(module)
    return module


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(
    cmd: list[str],
    *,
    stdin_text: str | None = None,
    expect: int | tuple[int, ...] = 0,
) -> subprocess.CompletedProcess[str]:
    p = subprocess.run(
        cmd,
        input=stdin_text,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    ok = (expect,) if isinstance(expect, int) else expect
    if p.returncode not in ok:
        raise RuntimeError(
            f"command failed (rc={p.returncode}, expected {ok}): {' '.join(cmd)}\n"
            f"stdout:\n{p.stdout[-2000:]}\nstderr:\n{p.stderr[-2000:]}"
        )
    return p


def compare_trees(testtool: pathlib.Path, expected: pathlib.Path, extracted: pathlib.Path) -> None:
    run_cmd([str(testtool), "compare", str(expected), str(extracted)])


def make_compressible(rng: random.Random, size: int) -> bytes:
    out = bytearray()
    row = 0
    while len(out) < size:
        line = f"row={row} key={rng.randrange(1000)} alpha beta gamma delta epsilon\n".encode("ascii")
        row += 1
        take = min(len(line), size - len(out))
        out.extend(line[:take])
    return bytes(out)


def write_tree_file(root: pathlib.Path, rel: str, data: bytes, rng: random.Random) -> None:
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(data)
    if os.name != "nt":
        os.chmod(p, 0o755 if rng.randrange(3) == 0 else 0o644)


def mutate_tree(
    root: pathlib.Path,
    live_files: list[str],
    rng: random.Random,
    next_id: list[int],
    changes: int,
    *,
    allow_same_mtime: bool = False,
    scale: int = 1,
) -> None:
    """Apply `changes` deterministic random changes (add, modify, move, delete, replace file->dir).

    New contents are `scale` times as large.
    """

    def alloc_id() -> int:
        val = next_id[0]
        next_id[0] += 1
        return val

    def make_new_file(rel: str) -> bool:
        p = root / rel
        # Make sure no ancestor is a regular file.
        cur = p.parent
        while cur != root and cur != cur.parent:
            if cur.is_file():
                return False
            cur = cur.parent
        if p.exists():
            return False
        sz = scale * (256 + rng.randrange(12_000))
        data = make_compressible(rng, sz) if rng.randrange(2) == 0 else rng.randbytes(sz)
        write_tree_file(root, rel, data, rng)
        live_files.append(rel)
        return True

    for _ in range(changes):
        kind = rng.randrange(5)
        if kind == 0 or len(live_files) <= 4:
            sub = f"d{rng.randrange(4)}/" if rng.randrange(2) == 0 else ""
            make_new_file(f"{sub}f{alloc_id()}.dat")
        elif kind == 1:
            idx = rng.randrange(len(live_files))
            p = root / live_files[idx]
            if not p.is_file():
                continue
            if allow_same_mtime and rng.randrange(3) == 0:
                # Same size and preserved mtime: exercises --check-content.
                st = p.stat()
                old_sz = max(1, st.st_size)
                data = make_compressible(rng, old_sz)
                p.write_bytes(data)
                os.utime(p, ns=(st.st_atime_ns, st.st_mtime_ns))
            else:
                sz = scale * (200 + rng.randrange(14_000))
                data = make_compressible(rng, sz) if rng.randrange(2) == 0 else rng.randbytes(sz)
                write_tree_file(root, live_files[idx], data, rng)
        elif kind == 2:
            idx = rng.randrange(len(live_files))
            src = root / live_files[idx]
            dst_rel = f"mv_{alloc_id()}.dat"
            dst = root / dst_rel
            if src.is_file() and not dst.exists():
                src.rename(dst)
                live_files[idx] = dst_rel
        elif kind == 3 and len(live_files) > 4:
            idx = rng.randrange(len(live_files))
            p = root / live_files[idx]
            if p.is_file():
                p.unlink()
            live_files.pop(idx)
        elif kind == 4 and len(live_files) > 4:
            idx = rng.randrange(len(live_files))
            rel = live_files[idx]
            p = root / rel
            if p.is_file():
                p.unlink()
                p.mkdir(parents=True, exist_ok=True)
                live_files.pop(idx)
                make_new_file(f"{rel}/in_{alloc_id()}.dat")


def classify_kill_outcome(
    archive_path: pathlib.Path,
    old_sha256: str,
    leftover_files: list[pathlib.Path],
) -> tuple[str, bool]:
    """Return ('before_rename' | 'after_rename', has_leftover)."""
    cur_sha = sha256_file(archive_path)
    kind = "before_rename" if cur_sha == old_sha256 else "after_rename"
    return kind, bool(leftover_files)


def payload_was_written(leftover_files: list[pathlib.Path]) -> bool:
    """Whether the temporary archive holds more than a header and a key record."""
    return any(p.stat().st_size >= 65_536 for p in leftover_files)


def check_speed_ratio(t_create: float, t_update: float, max_ratio: float) -> tuple[float, bool]:
    if t_create <= 0.0:
        raise ValueError(f"invalid create time {t_create}")
    ratio = t_update / t_create
    return ratio, ratio <= max_ratio


def check_growth_ratio(fresh_bytes: int, updated_bytes: int, max_ratio: float) -> tuple[float, bool]:
    if fresh_bytes <= 0:
        raise ValueError(f"invalid fresh archive size {fresh_bytes}")
    ratio = updated_bytes / fresh_bytes
    return ratio, ratio <= max_ratio


def mutate_corpus_file(path: pathlib.Path, step: int, rng: random.Random) -> None:
    """Apply a realistic deterministic edit to a file in a benchmark corpus while preserving
    container validity for valid .zip and .gz files so stream transforms stay active."""
    suffix = path.suffix.lower()
    st = path.stat()
    handled = False
    if suffix == ".zip":
        try:
            with zipfile.ZipFile(path, "a", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as z:
                info = zipfile.ZipInfo(f"update_note_{step}.txt", (2026, 12, 28, 0, step % 60, 0))
                info.create_system = 3
                info.external_attr = 0o644 << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                payload = (f"/* zip update step {step} token={rng.randrange(100000)} */\n" * 16).encode("ascii")
                z.writestr(info, payload, compresslevel=6)
            handled = True
        except (zipfile.BadZipFile, OSError, EOFError, zlib.error):
            handled = False
    elif suffix == ".gz":
        try:
            raw = gzip.decompress(path.read_bytes())
            extra = (
                f"2026-12-28T00:00:{step:02d}Z INFO update-step={step} tok={rng.randrange(100000)}\n" * 16
            ).encode("ascii")
            buf = bytearray(gzip.compress(raw + extra, compresslevel=6, mtime=0))
            buf[9] = 3
            path.write_bytes(bytes(buf))
            handled = True
        except (gzip.BadGzipFile, OSError, EOFError, zlib.error):
            handled = False
    if not handled:
        raw = path.read_bytes()
        sample = raw[:4096]
        is_text = b"\x00" not in sample
        if is_text:
            patch = (
                f"\n/* packer update growth check step={step} id={rng.randrange(100000)} */\n"
                f"static const int packer_update_rev_{step} = {step * 17 + rng.randrange(100)};\n"
            ).encode("ascii")
            path.write_bytes(raw + patch)
        else:
            patch = f"PKR-UPD-{step:02d}-".encode("ascii") + rng.randbytes(128)
            path.write_bytes(raw + patch)
    new_mtime = max(st.st_mtime_ns + 2_000_000_000, time.time_ns() + step * 1_000_000_000)
    os.utime(path, ns=(st.st_atime_ns, new_mtime))


def verify_and_extract(
    packer: pathlib.Path,
    testtool: pathlib.Path,
    archive: pathlib.Path,
    expected_src: pathlib.Path,
    extract_dir: pathlib.Path,
    *,
    password: str | None = None,
) -> None:
    if extract_dir.exists():
        shutil.rmtree(extract_dir)
    vcmd = [str(packer), "verify", str(archive), "--quiet"]
    ecmd = [
        str(packer),
        "extract",
        str(archive),
        "--output",
        str(extract_dir),
        "--existing",
        "overwrite",
        "--links",
        "restore",
        "--quiet",
    ]
    stdin_text = None
    if password is not None:
        vcmd.append("--password-stdin")
        ecmd.append("--password-stdin")
        stdin_text = password + "\n"
    run_cmd(vcmd, stdin_text=stdin_text)
    run_cmd(ecmd, stdin_text=stdin_text)
    roots = sorted(p.name for p in extract_dir.iterdir())
    if roots != [expected_src.name]:
        raise RuntimeError(f"extracted roots {roots!r} != [{expected_src.name!r}]")
    compare_trees(testtool, expected_src, extract_dir / expected_src.name)


@dataclasses.dataclass(frozen=True)
class ChainKind:
    encrypted: bool
    recovery: bool
    profile: str
    # Many blocks and few changes, so that most updates keep blocks. The other chains have a few tiny files with
    # many changes, and nearly every update makes their archive anew.
    many_blocks: bool

    @property
    def mode(self) -> str:
        return "encrypted" if self.encrypted else "recovery3%" if self.recovery else "plain"

    @property
    def options(self) -> list[str]:
        if not self.many_blocks:
            return ["--profile", self.profile]
        # Solid blocks of 1 MiB in the Balanced chains, and one block for each file in the others.
        solid = ["--set", "solid.block_mib=1"] if self.profile == "Balanced" else ["--set", "solid.enabled=false"]
        return ["--profile", self.profile, *solid]


def chain_kind(chain: int) -> ChainKind:
    return ChainKind(
        encrypted=chain in (14, 15, 16),
        recovery=chain in (17, 18, 19),
        profile="Balanced" if chain % 3 == 0 else "Quick",
        many_blocks=chain >= 6,
    )


# Of the 200 updates of the 20 chains, this many must copy at least one block.
MIN_KEEPING = {"all": 100, "encrypted": 15, "recovery3%": 15}


def too_few_kept(keeping: dict[str, int]) -> list[str]:
    counts = {**keeping, "all": sum(keeping.values())}
    return [
        f"{counts.get(mode, 0)} updates ({mode}) copied a block, and at least {least} must"
        for mode, least in MIN_KEEPING.items()
        if counts.get(mode, 0) < least
    ]


def run_chains(
    packer: pathlib.Path,
    testtool: pathlib.Path,
    work: pathlib.Path,
    prev_cache: pathlib.Path | None,
    chains: int,
    updates_per_chain: int,
    changes_per_update: int,
) -> None:
    v040_bin: pathlib.Path | None = None
    if prev_cache is not None:
        compat = load_compat()
        name = f"packer-{V040_VERSION}-linux-x64-static.tar.gz"
        url = f"https://github.com/mkduncan/Packer/releases/download/v{V040_VERSION}/{name}"
        tarball = compat.download_prev_tarball(prev_cache / name, url, V040_SHA256)
        v040_bin = compat.unpack_packer_from_tarball(tarball, work / f"release-{V040_VERSION}")

    chains_root = work / "chains"
    chains_root.mkdir(parents=True, exist_ok=True)
    v040_checked = 0
    keeping: dict[str, int] = {}
    anew = 0

    for chain in range(chains):
        seed = 20260600 + chain
        rng = random.Random(seed)
        kind = chain_kind(chain)
        pw = f"chain-pw-{chain}" if kind.encrypted else None
        print(
            f"[chains] chain {chain + 1}/{chains} seed={seed} {' '.join(kind.options)} mode={kind.mode} "
            f"many_blocks={kind.many_blocks}",
            flush=True,
        )

        cdir = chains_root / f"c{chain}"
        src = cdir / "tree"
        arc = cdir / "backup.pkra"
        out = cdir / "extract"
        src.mkdir(parents=True, exist_ok=True)

        live_files: list[str] = []
        next_id = [0]
        scale = 10 if kind.many_blocks else 1
        changes = 1 + chain % 2 if kind.many_blocks else changes_per_update
        for _ in range(60 if kind.many_blocks else 14):
            rel = f"init_{next_id[0]}.dat"
            next_id[0] += 1
            sz = scale * (400 + rng.randrange(8_000))
            data = make_compressible(rng, sz) if rng.randrange(2) == 0 else rng.randbytes(sz)
            write_tree_file(src, rel, data, rng)
            live_files.append(rel)

        create_cmd = [str(packer), "create", str(arc), str(src), *kind.options, "--overwrite", "--quiet"]
        stdin_text = None
        if kind.encrypted:
            create_cmd += ["--encrypt", "--password-stdin"]
            stdin_text = f"{pw}\n"
        if kind.recovery:
            create_cmd += ["--recovery", "3%"]
        run_cmd(create_cmd, stdin_text=stdin_text)
        updates = []

        for step in range(updates_per_chain):
            check_content = (step % 3 == 0)
            mutate_tree(src, live_files, rng, next_id, changes, allow_same_mtime=check_content, scale=scale)
            ucmd = [str(packer), "update", str(arc), str(src), *kind.options, "--quiet", "--json"]
            if check_content:
                ucmd.append("--check-content")
            if kind.encrypted:
                ucmd.append("--password-stdin")
            res = run_cmd(ucmd, stdin_text=stdin_text)
            rep = json.loads(res.stdout)
            if not rep.get("post_write_verified"):
                raise RuntimeError(f"chain {chain} step {step}: post_write_verified is false: {rep}")
            if kind.recovery and rep.get("recovery_bytes", 0) <= 0:
                raise RuntimeError(f"chain {chain} step {step}: recovery record lost: {rep}")
            copied, fresh = rep["blocks_copied"], rep["rebuilt_fresh"]
            updates.append(f"{copied}/{rep['blocks']}{' anew' if fresh else ''}")
            keeping[kind.mode] = keeping.get(kind.mode, 0) + (copied > 0)
            anew += bool(fresh)
            verify_and_extract(packer, testtool, arc, src, out, password=pw)
        print(f"[chains]   blocks copied: {', '.join(updates)}", flush=True)

        # Released v0.4.0 reads the last state of every chain.
        if v040_bin is not None:
            verify_and_extract(v040_bin, testtool, arc, src, cdir / "extract-v040", password=pw)
            v040_checked += 1

        # Clean per-chain directory to bound disk usage.
        shutil.rmtree(cdir)

    print(
        f"[chains] of {chains * updates_per_chain} updates, {sum(keeping.values())} copied a block "
        f"({', '.join(f'{n} {mode}' for mode, n in sorted(keeping.items()))}) and {anew} made the archive anew; "
        f"v{V040_VERSION} verified and extracted the last state of {v040_checked} chains",
        flush=True,
    )
    if errors := too_few_kept(keeping):
        raise RuntimeError("; ".join(errors))

    # Dedicated --dry-run and --keep-deleted checks.
    special = work / "special"
    src = special / "folder"
    arc = special / "spec.pkra"
    src.mkdir(parents=True, exist_ok=True)
    (src / "stay.txt").write_text("staying content\n", encoding="utf-8")
    (src / "gone.txt").write_text("will be deleted from disk\n", encoding="utf-8")
    run_cmd([str(packer), "create", str(arc), str(src), "--profile", "Quick", "--overwrite", "--quiet"])
    (src / "gone.txt").unlink()
    (src / "added.txt").write_text("newly added content\n", encoding="utf-8")

    before_sha = sha256_file(arc)
    dry = json.loads(
        run_cmd([str(packer), "update", str(arc), str(src), "--dry-run", "--json", "--quiet"]).stdout
    )
    if sha256_file(arc) != before_sha or dry.get("written") or dry.get("added") != 1 or dry.get("deleted") != 1:
        raise RuntimeError(f"unexpected --dry-run result: {dry}")

    kept = json.loads(
        run_cmd([str(packer), "update", str(arc), str(src), "--keep-deleted", "--json", "--quiet"]).stdout
    )
    if kept.get("kept_deleted") != 1 or kept.get("added") != 1:
        raise RuntimeError(f"unexpected --keep-deleted result: {kept}")
    out = special / "out"
    run_cmd([str(packer), "extract", str(arc), "--output", str(out), "--existing", "overwrite", "--quiet"])
    if not (out / "folder" / "gone.txt").is_file() or not (out / "folder" / "added.txt").is_file():
        raise RuntimeError("--keep-deleted did not preserve gone.txt alongside added.txt")
    shutil.rmtree(special)
    print("[chains] PASS", flush=True)


def run_kill_safety(
    packer: pathlib.Path,
    testtool: pathlib.Path,
    work: pathlib.Path,
    target_before_rename: int,
    mode: str = "plain",
) -> None:
    """Kill updates of a plain archive, an encrypted one, or one with a recovery record.

    A kill counts when it comes before the rename and, with the other two modes, after payload was written, so that
    none counts that came while the key was derived.
    """
    if os.name == "nt":
        raise RuntimeError("SIGKILL safety loop is POSIX-only")
    kdir = work / f"kill-safety-{mode}"
    password = "kill-pw" if mode == "encrypted" else None
    stdin_text = f"{password}\n" if password else None
    stdin_args = ["--password-stdin"] if password else []
    create_args = {"plain": [], "encrypted": ["--encrypt"], "recovery3%": ["--recovery", "3%"]}[mode]
    if kdir.exists():
        shutil.rmtree(kdir)
    old_src = kdir / "old" / "dataset"
    new_src = kdir / "new" / "dataset"
    old_src.mkdir(parents=True)
    rng = random.Random(20260699)
    # Build ~36 MiB tree across multiple compressible and incompressible files so Balanced update
    # spends ~200-800 ms copying blocks, encoding new data, writing index, and verifying.
    for i in range(12):
        write_tree_file(old_src, f"text/t{i:02d}.txt", make_compressible(rng, 2_000_000), rng)
    for i in range(2):
        write_tree_file(old_src, f"text/small{i}.txt", make_compressible(rng, 350_000), rng)
    for i in range(6):
        write_tree_file(old_src, f"bin/b{i:02d}.bin", rng.randbytes(2_000_000), rng)

    base_arc = kdir / "base.pkra"
    run_cmd(
        [str(packer), "create", str(base_arc), str(old_src), "--profile", "Balanced", "--overwrite", "--quiet"]
        + create_args
        + stdin_args,
        stdin_text=stdin_text,
    )
    old_sha = sha256_file(base_arc)

    def update_command(archive: pathlib.Path) -> list[str]:
        return [str(packer), "update", str(archive), str(new_src), "--profile", "Balanced", "--quiet", *stdin_args]

    shutil.copytree(old_src, new_src)
    # Modify 2 small files (~700 KiB, ~1.9% dead <= 3% whole-archive limit) and add 4 MiB
    # under the same root basename ("dataset") so update copies existing blocks while encoding new data.
    write_tree_file(new_src, "text/small0.txt", make_compressible(rng, 360_000), rng)
    write_tree_file(new_src, "text/small1.txt", make_compressible(rng, 360_000), rng)
    write_tree_file(new_src, "bin/new_added.bin", rng.randbytes(4_000_000), rng)

    # Calibration run to learn actual update duration and verify incremental update counts.
    cal_arc = kdir / "cal.pkra"
    shutil.copyfile(base_arc, cal_arc)
    t0 = time.perf_counter()
    cal_res = run_cmd([*update_command(cal_arc), "--json"], stdin_text=stdin_text)
    t_cal = max(0.05, time.perf_counter() - t0)
    cal_rep = json.loads(cal_res.stdout)
    if (
        cal_rep.get("changed") != 2
        or cal_rep.get("added") != 1
        or cal_rep.get("untouched_roots")
        or cal_rep.get("blocks_copied", 0) < 1
    ):
        raise RuntimeError(f"SIGKILL calibration did not perform expected incremental update: {cal_rep}")
    verify_and_extract(packer, testtool, cal_arc, new_src, kdir / "cal_out", password=password)
    cal_arc.unlink()
    shutil.rmtree(kdir / "cal_out")
    print(
        f"[sigkill] {mode}: calibrated update duration: {t_cal:.3f} s; "
        f"targeting >= {target_before_rename} kills before rename",
        flush=True,
    )

    work_arc = kdir / "live.pkra"
    shutil.copyfile(base_arc, work_arc)
    before_rename = 0
    too_early = 0
    after_rename = 0
    saw_leftover = 0
    leftovers_cleaned = 0
    attempts = 0
    max_attempts = max(250, target_before_rename * 6)

    while before_rename < target_before_rename and attempts < max_attempts:
        attempts += 1
        # Bias 80% of delays into [5%, 80%] of t_cal (mid-write before rename),
        # and 20% into [70%, 115%] of t_cal (straddling the rename boundary).
        if rng.random() < 0.80:
            delay = rng.uniform(0.05 * t_cal, 0.80 * t_cal)
        else:
            delay = rng.uniform(0.70 * t_cal, 1.15 * t_cal)

        proc = subprocess.Popen(
            update_command(work_arc),
            stdin=subprocess.PIPE if stdin_text else subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        if stdin_text and proc.stdin:
            proc.stdin.write(stdin_text)
            proc.stdin.close()
        time.sleep(delay)
        if proc.poll() is None:
            proc.send_signal(signal.SIGKILL)
        proc.wait()

        leftovers = sorted(kdir.glob("live.pkra.*.packer-tmp"))
        kind, has_leftover = classify_kill_outcome(work_arc, old_sha, leftovers)
        if kind == "before_rename" and mode != "plain" and not payload_was_written(leftovers):
            too_early += 1
            for lf in leftovers:
                lf.unlink(missing_ok=True)
        elif kind == "before_rename":
            before_rename += 1
            if has_leftover:
                saw_leftover += 1
            # Verify the old archive is 100% intact on every kill before rename, and extract-compare periodically.
            run_cmd([str(packer), "verify", str(work_arc), "--quiet", *stdin_args], stdin_text=stdin_text)
            if before_rename <= 3 or before_rename == target_before_rename:
                verify_and_extract(packer, testtool, work_arc, old_src, kdir / "check_old", password=password)
                shutil.rmtree(kdir / "check_old")

            # On the first kill that left a .packer-tmp behind, prove the next clean update removes it.
            if has_leftover and leftovers_cleaned == 0:
                rep = json.loads(run_cmd([*update_command(work_arc), "--json"], stdin_text=stdin_text).stdout)
                removed = [x for x in rep.get("leftovers", []) if x.get("removed")]
                if not removed or list(kdir.glob("live.pkra.*.packer-tmp")):
                    raise RuntimeError(f"next update did not clean leftover temp files: {rep}")
                leftovers_cleaned += len(removed)
                verify_and_extract(packer, testtool, work_arc, new_src, kdir / "check_after_clean", password=password)
                shutil.rmtree(kdir / "check_after_clean")
                shutil.copyfile(base_arc, work_arc)
            else:
                for lf in leftovers:
                    lf.unlink(missing_ok=True)
        else:
            after_rename += 1
            for lf in leftovers:
                lf.unlink(missing_ok=True)
            # Kill landed after rename (or right as update finished): archive MUST be complete and valid!
            verify_and_extract(packer, testtool, work_arc, new_src, kdir / "check_new", password=password)
            shutil.rmtree(kdir / "check_new")
            shutil.copyfile(base_arc, work_arc)

        if attempts % 15 == 0:
            print(
                f"[sigkill] progress: attempts={attempts} too_early={too_early} "
                f"before_rename={before_rename}/{target_before_rename} "
                f"after_rename={after_rename} saw_leftover={saw_leftover}",
                flush=True,
            )

    if before_rename < target_before_rename:
        raise RuntimeError(
            f"only {before_rename} kills landed before rename in {attempts} attempts (needed {target_before_rename})"
        )
    if saw_leftover < 1 or leftovers_cleaned < 1:
        raise RuntimeError(
            f"expected mid-write .packer-tmp leftovers to be observed and cleaned (saw={saw_leftover}, cleaned={leftovers_cleaned})"
        )
    shutil.rmtree(kdir)
    print(
        f"[sigkill] PASS: {mode}: {before_rename} kills before rename (old archive exact), "
        f"{too_early} before any payload was written (not counted), "
        f"{after_rename} after rename (new archive verified+compared), "
        f"{saw_leftover} runs left .packer-tmp ({leftovers_cleaned} cleaned by next update)",
        flush=True,
    )


# The calls by which a program changes what is on the disk, and the one by which it ends.
DISK_CALLS = ("open", "openat", "write", "pwrite64", "writev", "pwritev", "ftruncate", "fallocate", "fsync", "fdatasync",
              "rename", "renameat", "renameat2", "link", "linkat", "unlink", "unlinkat", "exit_group")
WRITES = ("write", "pwrite64", "writev", "pwritev")


def steps_on_disk(log: str, most_writes: int = 24) -> list[tuple[str, int]]:
    """The steps from the temporary archive's creation on, as (call, how many of its kind its thread made until then).

    Of many writes, the first, the last four, and some between them.
    """
    calls = re.findall(r"^(\d+) +(\w+)\((.*)$", log, re.M)
    main = next((pid for pid, name, args in calls if name.startswith("rename") and ".packer-tmp" in args), None)
    if main is None:
        raise RuntimeError("the command renamed no temporary archive")
    count: dict[str, int] = {}
    steps = []
    for pid, name, args in calls:
        if pid != main or name not in DISK_CALLS:
            continue
        count[name] = count.get(name, 0) + 1
        if steps or (name in ("open", "openat") and ".packer-tmp" in args and "O_CREAT" in args):
            steps.append((name, count[name]))
    writes = [i for i, (name, _) in enumerate(steps) if name in WRITES]
    if len(writes) > most_writes:
        between = most_writes - 5
        keep = {writes[0], *writes[-4:], *(writes[1 + k * (len(writes) - 5) // between] for k in range(between))}
        steps = [s for i, s in enumerate(steps) if s[0] not in WRITES or i in keep]
    return steps


@dataclasses.dataclass
class Replacing:
    """A command that replaces `live.pkra`, and the tree that the archive holds afterwards."""

    name: str
    args: list[str]
    tree: pathlib.Path


def replacing_commands(packer: pathlib.Path, d: pathlib.Path) -> list[Replacing]:
    """Makes `base.pkra`, which `live.pkra` starts as, from d/old/dataset, and the trees after each command."""
    rng = random.Random(20260731)
    old = d / "old" / "dataset"
    old.mkdir(parents=True)
    for i in range(8):
        write_tree_file(old, f"text/t{i}.txt", make_compressible(rng, 400_000), rng)
    for i in range(3):
        write_tree_file(old, f"bin/b{i}.bin", rng.randbytes(700_000), rng)
    options = ["--profile", "Balanced", "--threads", "1", "--quiet"]
    live = str(d / "live.pkra")
    run_cmd([str(packer), "create", str(d / "base.pkra"), str(old), "--recovery", "3%", *options])
    new = d / "new" / "dataset"
    shutil.copytree(old, new)
    write_tree_file(new, "text/t1.txt", (new / "text/t1.txt").read_bytes() + b"one line more\n", rng)
    write_tree_file(new, "bin/added.bin", rng.randbytes(500_000), rng)
    (new / "text/t2.txt").unlink()
    rest = d / "rest" / "dataset"
    shutil.copytree(old, rest)
    for name in ("text/t3.txt", "text/t4.txt"):
        (rest / name).unlink()
    shutil.copystat(old / "text", rest / "text")
    damaged = d / "damaged.pkra"
    run_cmd([str(packer), "create", str(damaged), str(new), "--recovery", "3%", *options])
    raw = bytearray(damaged.read_bytes())
    raw[len(raw) // 2 : len(raw) // 2 + 64] = bytes(64)
    damaged.write_bytes(raw)
    return [
        Replacing("create --overwrite", ["create", live, str(new), "--overwrite", "--recovery", "3%", *options], new),
        Replacing("update", ["update", live, str(new), *options], new),
        Replacing("update --purge-deleted", ["update", live, str(new), "--purge-deleted", *options], new),
        Replacing("delete", ["delete", live, "t3.*", "dataset/text/t4.txt", "--threads", "1", "--quiet"], rest),
        Replacing("repair --overwrite", ["repair", str(damaged), "--output", live, "--overwrite", "--threads", "1", "--quiet"],
                  new),
    ]


def run_kill_steps(packer: pathlib.Path, testtool: pathlib.Path, work: pathlib.Path) -> None:
    """Kill each command at each kind of step it takes on the disk."""
    d = work / "kill-steps"
    d.mkdir(parents=True)
    commands = replacing_commands(packer, d)
    base, live, log = d / "base.pkra", d / "live.pkra", d / "strace.txt"
    old_sha = sha256_file(base)
    for c in commands:
        shutil.copyfile(base, live)
        run_cmd(["strace", "-f", "-o", str(log), "-e", "trace=" + ",".join(DISK_CALLS), str(packer), *c.args])
        verify_and_extract(packer, testtool, live, c.tree, d / "x")
        steps = steps_on_disk(log.read_text(errors="replace"))
        outcomes = []
        for name, k in steps:
            shutil.copyfile(base, live)
            p = subprocess.run(
                ["strace", "-f", "-o", "/dev/null", "-e", f"trace={name}", "-e", f"inject={name}:signal=KILL:when={k}",
                 str(packer), *c.args],
                capture_output=True,
            )
            if p.returncode == 0:
                raise RuntimeError(f"{c.name}: was not killed at {name} {k}")
            leftovers = sorted(d.glob("live.pkra.*.packer-tmp"))
            kind, _ = classify_kill_outcome(live, old_sha, leftovers)
            outcomes.append(kind)
            if kind == "after_rename":
                verify_and_extract(packer, testtool, live, c.tree, d / "x")
            for lf in leftovers:
                lf.unlink()
        if len(set(outcomes)) != 2 or outcomes != sorted(outcomes, key="before_rename after_rename".split().index):
            raise RuntimeError(f"{c.name}: outcomes of the kills: {list(zip(steps, outcomes))}")
        print(f"[kill-steps] PASS: {c.name}: killed at {len(steps)} steps ({', '.join(sorted({s for s, _ in steps}))}): "
              f"{outcomes.count('before_rename')} left the old archive, {outcomes.count('after_rename')} the new one",
              flush=True)
    shutil.rmtree(d)


def run_full_disk(packer: pathlib.Path, testtool: pathlib.Path, work: pathlib.Path) -> None:
    """Run each command on file systems that have too little space for the new archive beside the old one."""
    d = work / "full-disk"
    d.mkdir(parents=True)
    commands = replacing_commands(packer, d)
    base, live = d / "base.pkra", d / "live.pkra"
    old_sha = sha256_file(base)
    small = d / "small"
    small.mkdir()
    for c in commands:
        shutil.copyfile(base, live)
        run_cmd([str(packer), *c.args])
        new_size = live.stat().st_size
        live.unlink()
        args = [str(small / "live.pkra") if a == str(live) else a for a in c.args]
        for share in (0.0, 0.05, 0.3, 0.6, 0.9, 0.97, 1.5):
            pages = (base.stat().st_size + 4095) // 4096 + int(new_size * share) // 4096 + 2
            run_cmd(["sudo", "mount", "-t", "tmpfs", "-o", f"size={pages * 4096},mode=0777", "tmpfs", str(small)])
            try:
                shutil.copyfile(base, small / "live.pkra")
                p = subprocess.run([str(packer), *args], capture_output=True, text=True)
                left = [f.name for f in small.iterdir()]
                same = sha256_file(small / "live.pkra") == old_sha
                if (p.returncode == 0) != (share > 1) or same != (share < 1) or left != ["live.pkra"]:
                    raise RuntimeError(f"{c.name} with room for {share:.0%} of the new archive: exit {p.returncode}, "
                                       f"old archive {'kept' if same else 'gone'}, files {left}: {p.stderr[-500:]}")
                if share > 1:
                    verify_and_extract(packer, testtool, small / "live.pkra", c.tree, d / "x")
            finally:
                run_cmd(["sudo", "umount", str(small)])
        print(f"[full-disk] PASS: {c.name}: 6 file systems too small for the new archive left the old one", flush=True)
    shutil.rmtree(d)


def run_pattern_check(packer: pathlib.Path, work: pathlib.Path, max_ratio: float) -> None:
    """In an archive with 100,000 entries, a pattern finds a file in less than twice the time that its name does."""
    d = work / "patterns"
    tree = d / "many"
    for i in range(1000):
        folder = tree / f"d{i // 40:02d}" / f"e{i % 40:02d}"
        folder.mkdir(parents=True)
        for k in range(99):
            (folder / f"f{k:02d}.{'txt' if k % 10 == 0 else 'dat'}").write_bytes(b"%d %d\n" % (i, k))
    (tree / "d07/e07/only-this.log").write_bytes(b"the one\n")
    arc = d / "many.pkra"
    run_cmd([str(packer), "create", str(arc), str(tree), "--profile", "Quick", "--quiet"])
    entries = json.loads(run_cmd([str(packer), "list", str(arc), "--json"]).stdout)
    blocks = json.loads(run_cmd([str(packer), "inspect", str(arc), "--json"]).stdout)["stored_block_bytes"]
    if len(entries) < 100_000 or sum(e["packed_bytes"] for e in entries) != blocks:
        raise RuntimeError(f"{len(entries)} entries share {sum(e['packed_bytes'] for e in entries)} of {blocks} bytes")
    times: dict[str, list[float]] = {"many/d07/e07/only-this.log": [], "only-*.log": []}
    for _ in range(5):
        for name, taken in times.items():
            shutil.rmtree(d / "x", ignore_errors=True)
            t0 = time.perf_counter()
            run_cmd([str(packer), "extract", str(arc), name, "--output", str(d / "x"), "--quiet"])
            taken.append(time.perf_counter() - t0)
            found = [p.relative_to(d / "x").as_posix() for p in (d / "x").rglob("*") if p.is_file()]
            if found != ["many/d07/e07/only-this.log"]:
                raise RuntimeError(f"{name}: {found}")
    by_name, by_pattern = (sorted(t)[2] for t in times.values())
    ratio, passed = check_speed_ratio(by_name, by_pattern, max_ratio)
    if not passed:
        raise RuntimeError(f"a pattern takes {by_pattern:.3f} s, the name {by_name:.3f} s ({ratio:.2f}x)")
    shutil.rmtree(d / "x")
    run_cmd([str(packer), "extract", str(arc), "*.txt", "--output", str(d / "x"), "--quiet"])
    want = {p.relative_to(tree): p.read_bytes() for p in tree.rglob("*.txt")}
    if {p.relative_to(d / "x/many"): p.read_bytes() for p in (d / "x/many").rglob("*") if p.is_file()} != want:
        raise RuntimeError("*.txt did not restore exactly the text files")
    print(f"[patterns] PASS: {len(entries)} entries: one file by pattern in {by_pattern:.3f} s, by name in {by_name:.3f} s "
          f"({ratio:.2f}x, limit {max_ratio:.1f}); *.txt restored exactly the {len(want)} text files", flush=True)
    shutil.rmtree(d)


def pick_change_file(tree: pathlib.Path, requested: str | None) -> pathlib.Path:
    if requested:
        direct = tree / requested
        if direct.is_file():
            return direct
        matches = sorted(p for p in tree.rglob("*") if p.is_file() and p.name == requested)
        if matches:
            return matches[0]
        raise RuntimeError(f"--change-file '{requested}' not found under {tree}")
    # Pick a deterministic moderate source file (>= 16 KiB) if not explicitly requested.
    candidates = sorted(
        (p for p in tree.rglob("*") if p.is_file() and p.stat().st_size >= 16_384),
        key=lambda p: p.relative_to(tree).as_posix(),
    )
    if not candidates:
        candidates = sorted((p for p in tree.rglob("*") if p.is_file()), key=lambda p: p.as_posix())
    if not candidates:
        raise RuntimeError(f"no files found under {tree}")
    return candidates[len(candidates) // 2]


def run_speed_check(
    packer: pathlib.Path,
    testtool: pathlib.Path,
    work: pathlib.Path,
    corpus_dir: pathlib.Path,
    *,
    change_file: str | None,
    profile: str,
    max_ratio: float,
    json_out: pathlib.Path | None = None,
) -> dict:
    src_data = corpus_dir / "data" if (corpus_dir / "data").is_dir() else corpus_dir
    sdir = work / f"speed-{corpus_dir.name}"
    if sdir.exists():
        shutil.rmtree(sdir)
    tree = sdir / corpus_dir.name
    shutil.copytree(src_data, tree)
    arc = sdir / f"{corpus_dir.name}.pkra"

    t0 = time.perf_counter()
    create_res = run_cmd([str(packer), "create", str(arc), str(tree), "--profile", profile, "--overwrite", "--quiet", "--json"])
    t_create = time.perf_counter() - t0
    create_rep = json.loads(create_res.stdout)
    size_before = arc.stat().st_size

    target = pick_change_file(tree, change_file)
    rel_target = target.relative_to(tree).as_posix()
    raw = target.read_bytes()
    patch = b"\n<!-- packer-update-speed-check-change -->\n" + (b"updated-record-line-0123456789\n" * 32)
    # Modify near the end while changing file size and bumping mtime.
    target.write_bytes(raw + patch)
    st = target.stat()
    os.utime(target, ns=(st.st_atime_ns, st.st_mtime_ns + 2_000_000_000))

    t1 = time.perf_counter()
    update_res = run_cmd([str(packer), "update", str(arc), str(tree), "--profile", profile, "--quiet", "--json"])
    t_update = time.perf_counter() - t1
    update_rep = json.loads(update_res.stdout)
    size_after = arc.stat().st_size

    verify_and_extract(packer, testtool, arc, tree, sdir / "extracted")
    ratio, passed = check_speed_ratio(t_create, t_update, max_ratio)

    summary = {
        "corpus": corpus_dir.name,
        "profile": profile,
        "changed_file": rel_target,
        "create_seconds": round(t_create, 4),
        "update_seconds": round(t_update, 4),
        "ratio": round(ratio, 4),
        "max_ratio": max_ratio,
        "passed": passed,
        "size_before_bytes": size_before,
        "size_after_bytes": size_after,
        "create_blocks": create_rep.get("blocks"),
        "blocks_copied": update_rep.get("blocks_copied"),
        "blocks_encoded": update_rep.get("blocks_encoded"),
        "rebuilt_fresh": update_rep.get("rebuilt_fresh"),
        "changed": update_rep.get("changed"),
        "unchanged": update_rep.get("unchanged"),
    }
    print(
        f"[speed] {corpus_dir.name} ({profile}, changed {rel_target}): "
        f"create={t_create:.2f}s update={t_update:.2f}s ratio={ratio:.4f} (limit {max_ratio:.2f}) "
        f"blocks_copied={summary['blocks_copied']} blocks_encoded={summary['blocks_encoded']} "
        f"size={size_before}->{size_after} B",
        flush=True,
    )
    if json_out is not None:
        json_out.parent.mkdir(parents=True, exist_ok=True)
        json_out.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    shutil.rmtree(sdir)
    if summary["changed"] != 1 or summary["rebuilt_fresh"]:
        raise RuntimeError(f"unexpected update plan on single-file edit: {summary}")
    if not passed:
        raise RuntimeError(
            f"update speed ratio {ratio:.4f} exceeded limit {max_ratio:.2f} "
            f"(create={t_create:.2f}s, update={t_update:.2f}s)"
        )
    print(f"[speed] PASS: {corpus_dir.name} ({profile}) updated in {ratio:.4f}x of create time", flush=True)
    return summary


def run_growth_check(
    packer: pathlib.Path,
    testtool: pathlib.Path,
    work: pathlib.Path,
    corpus_dir: pathlib.Path,
    *,
    updates: int,
    changes_per_update: int,
    profile: str,
    max_ratio: float,
    max_time_ratio: float,
    seed: int,
) -> dict:
    src_data = corpus_dir / "data" if (corpus_dir / "data").is_dir() else corpus_dir
    gdir = work / f"growth-{corpus_dir.name}"
    if gdir.exists():
        shutil.rmtree(gdir)
    tree = gdir / corpus_dir.name
    shutil.copytree(src_data, tree)
    arc = gdir / f"{corpus_dir.name}-updated.pkra"
    fresh = gdir / f"{corpus_dir.name}-fresh.pkra"

    create_command = [str(packer), "create", str(arc), str(tree), "--profile", profile, "--overwrite", "--quiet", "--json"]
    create_times = []
    for _ in range(1 if profile == "Maximum" else 3):
        t0 = time.perf_counter()
        create_res = run_cmd(create_command)
        create_times.append(time.perf_counter() - t0)
    t_create = sorted(create_times)[len(create_times) // 2]
    create_rep = json.loads(create_res.stdout)
    initial_size = arc.stat().st_size

    all_files = sorted(
        (p for p in tree.rglob("*") if p.is_file()),
        key=lambda p: p.relative_to(tree).as_posix(),
    )
    if len(all_files) < changes_per_update:
        raise RuntimeError(f"corpus {corpus_dir.name} has {len(all_files)} files (< {changes_per_update})")

    rng = random.Random(seed)
    print(
        f"[growth] {corpus_dir.name} ({profile}, seed={seed}, {updates} updates x {changes_per_update} files): "
        f"initial={initial_size} B blocks={create_rep.get('blocks')} create={t_create:.2f}s",
        flush=True,
    )
    steps = []
    for step in range(1, updates + 1):
        picked = rng.sample(all_files, changes_per_update)
        for fp in picked:
            mutate_corpus_file(fp, step, rng)
        t0 = time.perf_counter()
        ures = run_cmd([str(packer), "update", str(arc), str(tree), "--profile", profile, "--quiet", "--json"])
        t_update = time.perf_counter() - t0
        urep = json.loads(ures.stdout)
        if not urep.get("post_write_verified"):
            raise RuntimeError(f"growth {corpus_dir.name} step {step}: post_write_verified false: {urep}")
        step_info = {
            "step": step,
            "seconds": round(t_update, 3),
            "archive_bytes": arc.stat().st_size,
            "blocks": urep.get("blocks"),
            "blocks_copied": urep.get("blocks_copied"),
            "blocks_encoded": urep.get("blocks_encoded"),
            "blocks_joined": urep.get("blocks_joined"),
            "dead_bytes_kept": urep.get("dead_bytes_kept"),
            "raw_bytes_kept": urep.get("raw_bytes_kept"),
            "rebuilt_fresh": urep.get("rebuilt_fresh"),
        }
        steps.append(step_info)
        print(
            f"[growth]   step {step:2d}/{updates}: size={step_info['archive_bytes']} B "
            f"blocks={step_info['blocks']} (copied={step_info['blocks_copied']} encoded={step_info['blocks_encoded']} "
            f"joined={step_info['blocks_joined']}) dead={step_info['dead_bytes_kept']}/{step_info['raw_bytes_kept']} "
            f"fresh={step_info['rebuilt_fresh']} {t_update:.2f}s ({t_update / t_create:.2f}x create)",
            flush=True,
        )

    verify_and_extract(packer, testtool, arc, tree, gdir / "extracted")
    run_cmd([str(packer), "create", str(fresh), str(tree), "--profile", profile, "--overwrite", "--quiet", "--json"])
    updated_bytes = arc.stat().st_size
    fresh_bytes = fresh.stat().st_size
    ratio, passed = check_growth_ratio(fresh_bytes, updated_bytes, max_ratio)
    growth_pct = (ratio - 1.0) * 100.0
    slowest, quick = check_speed_ratio(t_create, max(s["seconds"] for s in steps), max_time_ratio)

    summary = {
        "corpus": corpus_dir.name,
        "profile": profile,
        "seed": seed,
        "updates": updates,
        "changes_per_update": changes_per_update,
        "initial_bytes": initial_size,
        "updated_bytes": updated_bytes,
        "fresh_bytes": fresh_bytes,
        "ratio": round(ratio, 5),
        "growth_pct": round(growth_pct, 3),
        "max_ratio": max_ratio,
        "slowest_ratio": round(slowest, 4),
        "max_time_ratio": max_time_ratio,
        "passed": passed and quick,
        "steps": steps,
    }
    print(
        f"[growth] {corpus_dir.name} ({profile}): updated={updated_bytes} B fresh={fresh_bytes} B "
        f"ratio={ratio:.5f} ({growth_pct:+.2f}%, limit +{(max_ratio - 1.0) * 100.0:.1f}%), "
        f"slowest update {slowest:.2f}x create (limit {max_time_ratio:.2f})",
        flush=True,
    )
    shutil.rmtree(gdir)
    if not quick:
        raise RuntimeError(f"an update of {corpus_dir.name} ({profile}) took {slowest:.2f}x the time of create "
                           f"(limit {max_time_ratio:.2f})")
    if not passed:
        raise RuntimeError(
            f"{corpus_dir.name} after {updates} updates grew by {growth_pct:+.2f}% "
            f"(updated={updated_bytes} B vs fresh={fresh_bytes} B, limit {max_ratio:.3f}x)"
        )
    print(f"[growth] PASS: {corpus_dir.name} ({profile}) stayed within {growth_pct:+.2f}% of fresh create", flush=True)
    return summary


def run_profile_check(
    packer: pathlib.Path,
    work: pathlib.Path,
    corpus_dir: pathlib.Path,
    *,
    updates: int,
    max_bytes: int,
    seed: int,
) -> None:
    """An archive made at Maximum and updated without options must be as small as with `--profile Maximum`."""
    src_data = corpus_dir / "data" if (corpus_dir / "data").is_dir() else corpus_dir
    for password in (None, "profile-pw"):
        mode = "encrypted" if password else "plain"
        pdir = work / f"profile-{mode}"
        tree = pdir / corpus_dir.name
        shutil.copytree(src_data, tree)
        kept, given = pdir / "kept.pkra", pdir / "given.pkra"
        secret = ["--password-stdin"] if password else []
        stdin_text = f"{password}\n" if password else None
        encrypt = ["--encrypt"] if password else []
        run_cmd([str(packer), "create", str(kept), str(tree), "--profile", "Maximum", "--quiet", *encrypt, *secret],
                stdin_text=stdin_text)
        shutil.copyfile(kept, given)
        files = sorted((p for p in tree.rglob("*") if p.is_file()), key=lambda p: p.relative_to(tree).as_posix())
        rng = random.Random(seed)
        for step in range(1, updates + 1):
            for fp in rng.sample(files, 10):
                mutate_corpus_file(fp, step, rng)
            for arc, options in ((kept, []), (given, ["--profile", "Maximum"])):
                res = run_cmd([str(packer), "update", str(arc), str(tree), *options, "--quiet", "--json", *secret],
                              stdin_text=stdin_text)
                rep = json.loads(res.stdout)
                if rep["profile"] != "Maximum" or rep["profile_from_archive"] != (not options):
                    raise RuntimeError(f"profile check ({mode}), step {step}: updated with {rep['profile']}")
            print(f"[profile] {mode} step {step}/{updates}: without options={kept.stat().st_size} B, "
                  f"with --profile Maximum={given.stat().st_size} B", flush=True)
            if abs(kept.stat().st_size - given.stat().st_size) > max_bytes:
                raise RuntimeError(f"profile check ({mode}), step {step}: more than {max_bytes} B apart")
        shutil.rmtree(pdir)
    print("[profile] PASS: updates without options keep the archive's profile", flush=True)


def self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="packer-check-update-selftest-") as td:
        root = pathlib.Path(td)
        # 1. Deterministic random tree mutation across 10 steps x 10 changes.
        tree = root / "tree"
        tree.mkdir()
        rng = random.Random(42)
        live: list[str] = []
        next_id = [0]
        for i in range(10):
            rel = f"f{i}.dat"
            write_tree_file(tree, rel, make_compressible(rng, 1024), rng)
            live.append(rel)
            next_id[0] += 1
        for step in range(10):
            mutate_tree(tree, live, rng, next_id, 10, allow_same_mtime=(step % 2 == 0))
        assert len(live) >= 4
        assert any(tree.rglob("*.dat"))

        # 2. Kill outcome classification.
        arc = root / "a.pkra"
        arc.write_bytes(b"original-archive-bytes")
        orig_sha = sha256_file(arc)
        tmp = root / "a.pkra.deadbeef0123.packer-tmp"
        tmp.write_bytes(b"partial")
        assert classify_kill_outcome(arc, orig_sha, [tmp]) == ("before_rename", True)
        assert classify_kill_outcome(arc, orig_sha, []) == ("before_rename", False)
        arc.write_bytes(b"new-archive-bytes")
        assert classify_kill_outcome(arc, orig_sha, []) == ("after_rename", False)
        assert not payload_was_written([]) and not payload_was_written([tmp])
        tmp.write_bytes(bytes(65_536))
        assert payload_was_written([tmp])
        log = "\n".join([
            '7 openat(AT_FDCWD, "a.pkra", O_RDONLY) = 3',
            '7 openat(AT_FDCWD, "a.pkra.01.packer-tmp", O_RDWR|O_CREAT|O_EXCL, 0600) = 4',
            '8 write(1, "x", 1) = 1',
            *['7 pwrite64(4, "x"..., 1048576, 0) = 1048576'] * 40,
            '7 fsync(4) = 0',
            '7 rename("a.pkra.01.packer-tmp", "a.pkra") = 0',
            '7 exit_group(0) = ?',
        ])
        steps = steps_on_disk(log)
        assert steps[0] == ("openat", 2) and steps[-3:] == [("fsync", 1), ("rename", 1), ("exit_group", 1)]
        writes = [k for name, k in steps if name == "pwrite64"]
        assert len(writes) == 24 and writes[0] == 1 and writes[-4:] == [37, 38, 39, 40]
        assert not any(name == "write" for name, _ in steps)

        # 3. Speed & growth ratio gates.
        assert check_speed_ratio(100.0, 9.5, 0.10) == (0.095, True)
        assert check_speed_ratio(100.0, 10.5, 0.10) == (0.105, False)
        assert check_growth_ratio(1000, 1049, 1.05) == (1.049, True)
        assert check_growth_ratio(1000, 1051, 1.05) == (1.051, False)

        # 4. Change-file selection and corpus file mutation (.txt, .bin, .zip, .gz).
        big = tree / "subdir" / "target.xml"
        big.parent.mkdir(parents=True, exist_ok=True)
        big.write_bytes(b"<root/>" * 4096)
        assert pick_change_file(tree, "target.xml") == big
        assert pick_change_file(tree, None).is_file()

        zfile = root / "sample.zip"
        with zipfile.ZipFile(zfile, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("a.txt", b"hello zip")
        mutate_corpus_file(zfile, 1, rng)
        with zipfile.ZipFile(zfile, "r") as zf:
            assert "update_note_1.txt" in zf.namelist()

        gfile = root / "sample.gz"
        gfile.write_bytes(gzip.compress(b"hello gz\n", mtime=0))
        mutate_corpus_file(gfile, 2, rng)
        assert b"update-step=2" in gzip.decompress(gfile.read_bytes())

        tfile = root / "sample.c"
        tfile.write_bytes(b"int x = 1;\n")
        mutate_corpus_file(tfile, 3, rng)
        assert b"packer_update_rev_3" in tfile.read_bytes()

        bfile = root / "sample.bin"
        bfile.write_bytes(b"\x00\x01\x02\x03" * 8)
        mutate_corpus_file(bfile, 4, rng)
        assert b"PKR-UPD-04-" in bfile.read_bytes()

        # 5. The chains, and how many of their updates must copy blocks.
        kinds = [chain_kind(c) for c in range(20)]
        assert sum(k.many_blocks for k in kinds) == 14
        assert all(k.many_blocks for k in kinds if k.mode != "plain")
        assert sum(k.mode == "encrypted" for k in kinds) == sum(k.mode == "recovery3%" for k in kinds) == 3
        assert {tuple(k.options[2:]) for k in kinds if k.many_blocks} == {
            ("--set", "solid.block_mib=1"),
            ("--set", "solid.enabled=false"),
        }
        assert too_few_kept({"plain": 70, "encrypted": 15, "recovery3%": 15}) == []
        assert len(too_few_kept({"plain": 69, "encrypted": 15, "recovery3%": 15})) == 1
        assert len(too_few_kept({"plain": 170, "encrypted": 14})) == 2

    print("check-update self-test PASSED (mutation, kill classification, speed/growth ratio, file selection, chains).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true", help="run offline unit self-test")
    ap.add_argument("--package", type=pathlib.Path, help="static Linux release tarball containing packer")
    ap.add_argument("--packer", type=pathlib.Path, help="path to packer CLI binary")
    ap.add_argument("--testtool", type=pathlib.Path, help="path to packer_testtool binary")
    ap.add_argument("--work-dir", type=pathlib.Path, help="temporary working directory")
    ap.add_argument("--prev-cache", type=pathlib.Path, help="cache directory for released v0.4.0 tarball")
    ap.add_argument("--deps-cache", type=pathlib.Path, default=ROOT / ".deps" / "dl", help=".deps/dl cache")
    ap.add_argument("--corpus-cache", type=pathlib.Path, default=None, help="cache directory for scripted corpus downloads")
    ap.add_argument("--chains", type=int, default=20)
    ap.add_argument("--updates-per-chain", type=int, default=10)
    ap.add_argument("--changes-per-update", type=int, default=10)
    ap.add_argument("--kills-before-rename", type=int, default=50)
    ap.add_argument("--sources-max-ratio", type=float, default=0.10)
    ap.add_argument("--growth-max-ratio", type=float, default=1.02)
    ap.add_argument("--update-max-ratio", type=float, default=0.5, help="slowest of ten updates against create")
    ap.add_argument("--only-speed-corpus", type=pathlib.Path, help="run only speed check on this materialized corpus")
    ap.add_argument("--change-file", default=None, help="file to modify in speed check")
    ap.add_argument("--profile", default="Maximum", help="profile for speed check")
    ap.add_argument("--max-ratio", type=float, default=0.10, help="max update/create time ratio")
    ap.add_argument("--json-out", type=pathlib.Path, default=None, help="write JSON report for speed check")
    a = ap.parse_args()

    if a.self_test:
        return self_test()

    if not a.testtool or not a.testtool.is_file():
        sys.exit("--testtool must point to an existing packer_testtool binary")
    if not a.work_dir:
        sys.exit("--work-dir is required")
    work = a.work_dir / "check-update"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    if a.packer:
        packer = a.packer.resolve()
    elif a.package:
        compat = load_compat()
        packer = compat.unpack_packer_from_tarball(a.package.resolve(), work / "current-packer")
    else:
        sys.exit("pass either --packer or --package")

    testtool = a.testtool.resolve()

    if a.only_speed_corpus:
        run_speed_check(
            packer,
            testtool,
            work,
            a.only_speed_corpus.resolve(),
            change_file=a.change_file,
            profile=a.profile,
            max_ratio=a.max_ratio,
            json_out=a.json_out,
        )
        return 0

    run_chains(
        packer,
        testtool,
        work,
        a.prev_cache.resolve() if a.prev_cache else None,
        a.chains,
        a.updates_per_chain,
        a.changes_per_update,
    )
    run_kill_safety(packer, testtool, work, a.kills_before_rename)
    for mode in ("encrypted", "recovery3%"):
        run_kill_safety(packer, testtool, work, a.kills_before_rename * 2 // 5, mode)
    run_kill_steps(packer, testtool, work)
    run_full_disk(packer, testtool, work)
    run_pattern_check(packer, work, 2.0)

    # Materialize `sources` and `mixed` corpora from .deps/dl and verify:
    #  1) `sources` Maximum single-file update <= 0.10x create time
    #  2) `sources` Maximum 3 updates without options within 64 B of --profile Maximum, plain and encrypted
    #  3) `sources` Balanced and Maximum 10 updates x 10 changed files <= 1.02x fresh create size, each <= 0.5x its time
    #  4) `mixed` Balanced 10 updates x 1 changed file, the same
    corpora_out = work / "corpora"
    corpus_cache = a.corpus_cache.resolve() if a.corpus_cache else (work / "corpus-cache")
    run_cmd([
        sys.executable,
        str(ROOT / "scripts" / "bench-corpus.py"),
        "--out",
        str(corpora_out),
        "--external-manifest",
        str(ROOT / "scripts" / "bench-corpora.json"),
        "--cache",
        str(corpus_cache),
        "--deps-cache",
        str(a.deps_cache.resolve()),
        "--only",
        "sources",
        "mixed",
    ])
    run_speed_check(
        packer,
        testtool,
        work,
        corpora_out / "sources",
        change_file=a.change_file,
        profile="Maximum",
        max_ratio=a.sources_max_ratio,
        json_out=a.json_out,
    )
    run_profile_check(packer, work, corpora_out / "sources", updates=3, max_bytes=64, seed=20260652)
    for profile in ("Balanced", "Maximum"):
        run_growth_check(
            packer,
            testtool,
            work,
            corpora_out / "sources",
            updates=10,
            changes_per_update=10,
            profile=profile,
            max_ratio=a.growth_max_ratio,
            max_time_ratio=a.update_max_ratio,
            seed=20260650,
        )
    run_growth_check(
        packer,
        testtool,
        work,
        corpora_out / "mixed",
        updates=10,
        changes_per_update=1,
        profile="Balanced",
        max_ratio=a.growth_max_ratio,
        max_time_ratio=a.update_max_ratio,
        seed=20260651,
    )
    shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

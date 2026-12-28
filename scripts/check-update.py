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
       - 20 chains x 10 updates x 10 random changes (plain, encrypted, recovery),
         printing each chain's seed, checking verify + extract + testtool compare
         on every step, plus released v0.4.0 verify/extract compatibility.
       - Explicit --dry-run and --keep-deleted checks.
       - Random SIGKILL loop until at least 50 kills land before the rename:
         every kill before rename must keep the exact old archive intact,
         every kill after rename must leave a complete verified new archive,
         and the next update cleans up leftover .packer-tmp files.
       - Lasting speed check on `sources` at Maximum: changing 1 file must take
         <= 0.10x the time of a fresh `create`.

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
import hashlib
import importlib.util
import json
import os
import pathlib
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import time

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
) -> None:
    """Apply `changes` deterministic random changes (add, modify, move, delete, replace file->dir)."""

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
        sz = 256 + rng.randrange(12_000)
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
                sz = 200 + rng.randrange(14_000)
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


def check_speed_ratio(t_create: float, t_update: float, max_ratio: float) -> tuple[float, bool]:
    if t_create <= 0.0:
        raise ValueError(f"invalid create time {t_create}")
    ratio = t_update / t_create
    return ratio, ratio <= max_ratio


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

    for chain in range(chains):
        seed = 20260600 + chain
        rng = random.Random(seed)
        encrypted = chain in (14, 15, 16)
        recovery = chain in (17, 18, 19)
        profile = "Balanced" if (chain % 3 == 0) else "Quick"
        pw = f"chain-pw-{chain}" if encrypted else None
        mode_tag = "encrypted" if encrypted else ("recovery3%" if recovery else "plain")
        print(f"[chains] chain {chain + 1}/{chains} seed={seed} profile={profile} mode={mode_tag}", flush=True)

        cdir = chains_root / f"c{chain}"
        src = cdir / "tree"
        arc = cdir / "backup.pkra"
        out = cdir / "extract"
        src.mkdir(parents=True, exist_ok=True)

        live_files: list[str] = []
        next_id = [0]
        for _ in range(14):
            rel = f"init_{next_id[0]}.dat"
            next_id[0] += 1
            sz = 400 + rng.randrange(8_000)
            data = make_compressible(rng, sz) if rng.randrange(2) == 0 else rng.randbytes(sz)
            write_tree_file(src, rel, data, rng)
            live_files.append(rel)

        create_cmd = [str(packer), "create", str(arc), str(src), "--profile", profile, "--overwrite", "--quiet"]
        stdin_text = None
        if encrypted:
            create_cmd += ["--encrypt", "--password-stdin"]
            stdin_text = f"{pw}\n"
        if recovery:
            create_cmd += ["--recovery", "3%"]
        run_cmd(create_cmd, stdin_text=stdin_text)

        for step in range(updates_per_chain):
            check_content = (step % 3 == 0)
            mutate_tree(src, live_files, rng, next_id, changes_per_update, allow_same_mtime=check_content)
            ucmd = [str(packer), "update", str(arc), str(src), "--profile", profile, "--quiet", "--json"]
            if check_content:
                ucmd.append("--check-content")
            if encrypted:
                ucmd.append("--password-stdin")
            res = run_cmd(ucmd, stdin_text=stdin_text)
            rep = json.loads(res.stdout)
            if not rep.get("post_write_verified"):
                raise RuntimeError(f"chain {chain} step {step}: post_write_verified is false: {rep}")
            if recovery and rep.get("recovery_bytes", 0) <= 0:
                raise RuntimeError(f"chain {chain} step {step}: recovery record lost: {rep}")
            verify_and_extract(packer, testtool, arc, src, out, password=pw)

        # Verify released v0.4.0 reads plain, encrypted, and format 1.2 recovery updated archives.
        if v040_bin is not None and chain in (0, 14, 17):
            verify_and_extract(v040_bin, testtool, arc, src, cdir / "extract-v040", password=pw)
            v040_checked += 1
            print(f"[chains]   v{V040_VERSION} verified and extracted chain {chain} ({mode_tag}) bit-exactly", flush=True)

        # Clean per-chain directory to bound disk usage.
        shutil.rmtree(cdir)

    if v040_bin is not None and v040_checked < 3:
        raise RuntimeError(f"expected 3 v{V040_VERSION} compat checks, ran {v040_checked}")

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
    print(f"[chains] PASS: {chains} chains x {updates_per_chain} updates x {changes_per_update} changes + v{V040_VERSION} compat", flush=True)


def run_kill_safety(
    packer: pathlib.Path,
    testtool: pathlib.Path,
    work: pathlib.Path,
    target_before_rename: int,
) -> None:
    if os.name == "nt":
        raise RuntimeError("SIGKILL safety loop is POSIX-only")
    kdir = work / "kill-safety"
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
    for i in range(6):
        write_tree_file(old_src, f"bin/b{i:02d}.bin", rng.randbytes(2_000_000), rng)

    base_arc = kdir / "base.pkra"
    run_cmd([str(packer), "create", str(base_arc), str(old_src), "--profile", "Balanced", "--overwrite", "--quiet"])
    old_sha = sha256_file(base_arc)

    shutil.copytree(old_src, new_src)
    # Modify 2 files and add 1 file (~5.8 MiB) under the same root basename ("dataset")
    # so update performs an actual incremental replacement rather than appending a second root.
    write_tree_file(new_src, "text/t00.txt", make_compressible(rng, 2_200_000), rng)
    write_tree_file(new_src, "text/t01.txt", make_compressible(rng, 2_100_000), rng)
    write_tree_file(new_src, "bin/new_added.bin", rng.randbytes(1_500_000), rng)

    # Calibration run to learn actual update duration and verify incremental update counts.
    cal_arc = kdir / "cal.pkra"
    shutil.copyfile(base_arc, cal_arc)
    t0 = time.perf_counter()
    cal_res = run_cmd([str(packer), "update", str(cal_arc), str(new_src), "--profile", "Balanced", "--json", "--quiet"])
    t_cal = max(0.05, time.perf_counter() - t0)
    cal_rep = json.loads(cal_res.stdout)
    if (
        cal_rep.get("changed") != 2
        or cal_rep.get("added") != 1
        or cal_rep.get("untouched_roots")
        or cal_rep.get("blocks_copied", 0) < 1
    ):
        raise RuntimeError(f"SIGKILL calibration did not perform expected incremental update: {cal_rep}")
    verify_and_extract(packer, testtool, cal_arc, new_src, kdir / "cal_out")
    cal_arc.unlink()
    shutil.rmtree(kdir / "cal_out")
    print(f"[sigkill] calibrated update duration: {t_cal:.3f} s; targeting >= {target_before_rename} kills before rename", flush=True)

    work_arc = kdir / "live.pkra"
    shutil.copyfile(base_arc, work_arc)
    before_rename = 0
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
            [str(packer), "update", str(work_arc), str(new_src), "--profile", "Balanced", "--quiet"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(delay)
        if proc.poll() is None:
            proc.send_signal(signal.SIGKILL)
        proc.wait()

        leftovers = sorted(kdir.glob("live.pkra.*.packer-tmp"))
        kind, has_leftover = classify_kill_outcome(work_arc, old_sha, leftovers)
        if kind == "before_rename":
            before_rename += 1
            if has_leftover:
                saw_leftover += 1
            # Verify the old archive is 100% intact on every kill before rename, and extract-compare periodically.
            run_cmd([str(packer), "verify", str(work_arc), "--quiet"])
            if before_rename <= 3 or before_rename == target_before_rename:
                verify_and_extract(packer, testtool, work_arc, old_src, kdir / "check_old")
                shutil.rmtree(kdir / "check_old")

            # On the first kill that left a .packer-tmp behind, prove the next clean update removes it.
            if has_leftover and leftovers_cleaned == 0:
                rep = json.loads(
                    run_cmd([str(packer), "update", str(work_arc), str(new_src), "--profile", "Balanced", "--json", "--quiet"]).stdout
                )
                removed = [x for x in rep.get("leftovers", []) if x.get("removed")]
                if not removed or list(kdir.glob("live.pkra.*.packer-tmp")):
                    raise RuntimeError(f"next update did not clean leftover temp files: {rep}")
                leftovers_cleaned += len(removed)
                verify_and_extract(packer, testtool, work_arc, new_src, kdir / "check_after_clean")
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
            verify_and_extract(packer, testtool, work_arc, new_src, kdir / "check_new")
            shutil.rmtree(kdir / "check_new")
            shutil.copyfile(base_arc, work_arc)

        if attempts % 15 == 0:
            print(
                f"[sigkill] progress: attempts={attempts} before_rename={before_rename}/{target_before_rename} "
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
        f"[sigkill] PASS: {before_rename} kills before rename (old archive exact), "
        f"{after_rename} after rename (new archive verified+compared), "
        f"{saw_leftover} runs left .packer-tmp ({leftovers_cleaned} cleaned by next update)",
        flush=True,
    )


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

        # 3. Speed ratio gate.
        assert check_speed_ratio(100.0, 9.5, 0.10) == (0.095, True)
        assert check_speed_ratio(100.0, 10.5, 0.10) == (0.105, False)

        # 4. Change-file selection.
        big = tree / "subdir" / "target.xml"
        big.parent.mkdir(parents=True, exist_ok=True)
        big.write_bytes(b"<root/>" * 4096)
        assert pick_change_file(tree, "target.xml") == big
        assert pick_change_file(tree, None).is_file()

    print("check-update self-test PASSED (mutation, kill classification, speed ratio, file selection).")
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
    ap.add_argument("--chains", type=int, default=20)
    ap.add_argument("--updates-per-chain", type=int, default=10)
    ap.add_argument("--changes-per-update", type=int, default=10)
    ap.add_argument("--kills-before-rename", type=int, default=50)
    ap.add_argument("--sources-max-ratio", type=float, default=0.10)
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

    # Materialize `sources` corpus from .deps/dl and verify Maximum single-file update <= 0.10x create.
    corpora_out = work / "corpora"
    run_cmd([
        sys.executable,
        str(ROOT / "scripts" / "bench-corpus.py"),
        "--out",
        str(corpora_out),
        "--external-manifest",
        str(ROOT / "scripts" / "bench-corpora.json"),
        "--cache",
        str(work / "corpus-cache"),
        "--deps-cache",
        str(a.deps_cache.resolve()),
        "--only",
        "sources",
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
    shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

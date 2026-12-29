#!/usr/bin/env python3
"""Damage a large archive that has a recovery record, repair it, and compare.

  python3 scripts/check-recovery.py --package dist/packer-X.Y.Z-linux-x64-static.tar.gz \\
      --work-dir DIR --prev-cache DIR [--content-mib 1024] [--patterns 100] [--percent 3]
      [--repeat 12] [--min-speed 0.9]
  python3 scripts/check-recovery.py --self-test

1. Creates an archive of --content-mib MiB that cannot be compressed, with and
   without a record in turn, and compares the times (see speed_ratio).
2. Damages it in --patterns ways, each time as many sectors as the record can
   repair or fewer, and compares every repaired archive with the original.
3. Damages one sector more: the repair must fail and write nothing.
4. Lets released versions verify and extract an archive with a record.
"""
from __future__ import annotations

import argparse
import filecmp
import importlib.util
import json
import os
import pathlib
import random
import shutil
import statistics
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
SECTOR = 4096
CONTROL_ROWS = 496
SEGMENT_PARITY = 16384
RELEASES = {
    "0.2.5": "5d0710da97f33a8297c3d517d207d2558cc463e7e390048dd7c7b8f218921b08",
    "0.4.0": "72c46938362f3bc31f6f6d2e1d2beddd70d95d8f6f836e0ecf9da38c21060b6e",
}
KINDS = ("full budget", "record and data", "one run", "run over the record", "some")


def segments(data: int, parity: int) -> list[tuple[int, int, int, int, int]]:
    """(first data sector, data, first sector of its part of the record, parity, control sectors)"""
    count = -(-parity // SEGMENT_PARITY)
    out, first, at = [], 0, data
    for g in range(count):
        d = data // count + (g < data % count)
        p = parity // count + (g < parity % count)
        k = -(-(d + p) // CONTROL_ROWS)
        controls = k + max(2 * k, min(p, 8))
        out.append((first, d, at, p, controls))
        first += d
        at += p + controls
    return out


def pick_sectors(kind: str, rng: random.Random, data: int, parity: int) -> list[int]:
    """Sectors to damage: in every segment as many as it can repair, or fewer."""
    hit: list[int] = []
    for first, d, at, p, controls in segments(data, parity):
        of_data, of_record = range(first, first + d), range(at, at + p + controls)
        def anywhere(n: int) -> list[int]:
            return [of_data[i] if i < d else of_record[i - d] for i in rng.sample(range(d + p + controls), n)]
        if kind == "full budget":
            hit += anywhere(p)
        elif kind == "record and data":
            n = p // 2
            hit += rng.sample(of_record, n) + rng.sample(of_data, p - n)
        elif kind == "one run":
            start = rng.randrange(d - p + 1)
            hit += of_data[start:start + p]
        elif kind == "run over the record":
            start = rng.randrange(controls + 1)
            hit += of_record[start:start + p]
        else:
            hit += anywhere(rng.randint(1, p))
    return sorted(hit)


def load_compat():
    """The release packages' helpers of check-prev-release-compat.py."""
    path = ROOT / "scripts" / "check-prev-release-compat.py"
    spec = importlib.util.spec_from_file_location("compat", path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules["compat"] = module
    spec.loader.exec_module(module)
    return module


compat = load_compat()


def run(cmd: list[str], expect: int = 0) -> str:
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != expect:
        raise RuntimeError(f"{cmd[1]} ended with {p.returncode} instead of {expect}:\n{p.stdout}\n{p.stderr}")
    return p.stdout


def repair(tool: str, bad: pathlib.Path, good: pathlib.Path, expect: int = 0) -> dict:
    good.unlink(missing_ok=True)
    return json.loads(run([tool, "repair", str(bad), "--output", str(good), "--json", "--quiet"], expect))


def child_seconds() -> float:
    """Processor time of the programs that have ended (0 on Windows)."""
    t = os.times()
    return t.children_user + t.children_system


def speed_ratio(without: list[float], with_record: list[float]) -> float:
    """The median over pairs of rounds of the time without a record, divided by the time with one.

    How long a creation takes also depends on the one before it: with a record it took 5.9 s after one without, and
    5.2 s after one with (run 52244357375). So the rounds change their order, and only two together are compared.
    """
    assert len(without) == len(with_record) and len(without) % 2 == 0
    return statistics.median(sum(without[i:i + 2]) / sum(with_record[i:i + 2]) for i in range(0, len(without), 2))


def measure_speed(tool: str, content: pathlib.Path, work: pathlib.Path, percent: int,
                  repeat: int) -> tuple[pathlib.Path, float]:
    """The archive with a record, and how fast creating it is compared with one without."""
    times: dict[bool, list[float]] = {False: [], True: []}
    busy: dict[bool, list[float]] = {False: [], True: []}
    archive = {False: work / "without.pkra", True: work / "whole.pkra"}
    for n in range(repeat + 1):
        for record in ((False, True) if n % 2 else (True, False)):
            cmd = [tool, "create", str(archive[record]), str(content), "--overwrite", "--quiet"]
            if record:
                cmd += ["--recovery", f"{percent}%"]
            start, start_busy = time.perf_counter(), child_seconds()
            run(cmd)
            if n:  # the first round fills the caches
                times[record].append(time.perf_counter() - start)
                busy[record].append(child_seconds() - start_busy)
    speed = speed_ratio(times[False], times[True])
    sizes = [archive[r].stat().st_size for r in (False, True)]
    print(f"creation: {statistics.median(times[False]):.2f} s without a record, "
          f"{statistics.median(times[True]):.2f} s with {percent}%: speed ratio {speed:.3f}; "
          f"{sizes[0]} -> {sizes[1]} bytes (+{100 * (sizes[1] / sizes[0] - 1):.2f}%)", flush=True)
    for record, name in ((False, "without"), (True, "with")):
        print(f"  {name}: {' '.join(f'{t:.2f}' for t in times[record])} s, "
              f"processor time {statistics.median(busy[record]):.2f} s", flush=True)
    archive[False].unlink()
    return archive[True], speed


def check_repairs(tool: str, whole: pathlib.Path, work: pathlib.Path, patterns: int) -> None:
    bad, good = work / "bad.pkra", work / "good.pkra"
    intact = json.loads(run([tool, "repair", str(whole), "--dry-run", "--json", "--quiet"]))
    data, parity = intact["data_sectors"], intact["repairable_sectors"]
    assert not intact["damaged"]
    size = whole.stat().st_size
    expected = segments(data, parity)
    assert size == (expected[-1][2] + expected[-1][3] + expected[-1][4]) * SECTOR + 64, "layout differs"
    print(f"archive: {size} bytes, {data} data sectors, {parity} can be repaired, "
          f"{len(expected)} segment(s)", flush=True)
    shutil.copyfile(whole, bad)
    rng = random.Random(20261226)
    seconds = []

    def overwrite(sectors: list[int], restore: bool) -> None:
        with whole.open("rb") as src, bad.open("r+b") as dst:
            for s in sectors:
                src.seek(s * SECTOR)
                old = src.read(SECTOR)
                new = old if restore else rng.randbytes(len(old))
                assert restore or new != old
                dst.seek(s * SECTOR)
                dst.write(new)

    for n in range(patterns):
        kind = KINDS[n % len(KINDS)]
        sectors = pick_sectors(kind, rng, data, parity)
        overwrite(sectors, False)
        start = time.perf_counter()
        report = repair(tool, bad, good)
        seconds.append(time.perf_counter() - start)
        found = sum(report[k] for k in
                    ("damaged_data_sectors", "damaged_parity_sectors", "damaged_checksum_sectors"))
        if found != len(sectors) or not filecmp.cmp(whole, good, shallow=False):
            raise RuntimeError(f"pattern {n} ({kind}): {len(sectors)} sectors damaged, {found} found, "
                               "or the repaired archive differs")
        overwrite(sectors, True)
        if n % 10 == 9:
            print(f"  {n + 1} patterns repaired, the last: {kind}, {len(sectors)} sectors", flush=True)
    print(f"repairs: {patterns} of {patterns} identical, median {statistics.median(seconds):.1f} s", flush=True)

    first, d, _, p, _ = expected[0]
    sectors = sorted(rng.sample(range(first, first + d), p + 1))
    overwrite(sectors, False)
    report = repair(tool, bad, good, expect=4)
    if good.exists() or report["repairable"] or report["damaged_data_sectors"] != p + 1:
        raise RuntimeError(f"one sector more than the parity: {report}")
    print(f"one more: {report['reason']}; nothing written", flush=True)
    bad.unlink()


def check_releases(tool: str, work: pathlib.Path, cache: pathlib.Path) -> None:
    content = work / "small"
    content.mkdir()
    rng = random.Random(5)
    (content / "noise.bin").write_bytes(rng.randbytes(3_000_000))
    (content / "text.txt").write_text("".join(f"line {i} {rng.random()}\n" for i in range(50_000)))
    archive = work / "small.pkra"
    references = sorted((ROOT / "tests/reference-archives/format-1.2").glob("recovery-*.pkra"))
    assert references
    run([tool, "create", str(archive), str(content), "--recovery", "3%", "--quiet"])
    for version, digest in RELEASES.items():
        name = f"packer-{version}-linux-x64-static.tar.gz"
        url = f"https://github.com/mkduncan/Packer/releases/download/v{version}/{name}"
        old = str(compat.unpack_packer_from_tarball(
            compat.download_prev_tarball(cache / name, url, digest), work / f"release-{version}"))
        for a in (archive, *references):
            run([old, "verify", str(a), "--quiet"])
        out = work / f"out-{version}"
        run([old, "extract", str(archive), "--output", str(out), "--quiet"])
        for f in content.iterdir():
            if not filecmp.cmp(f, out / content.name / f.name, shallow=False):
                raise RuntimeError(f"{version} restores {f.name} with other bytes")
        print(f"release {version}: verifies {1 + len(references)} archives with a record and extracts one", flush=True)


def self_test() -> int:
    rng = random.Random(1)
    for data, parity in ((25, 1), (12208, 367), (262145, 7865), (262145, 26215)):
        parts = segments(data, parity)
        assert sum(s[1] for s in parts) == data and sum(s[3] for s in parts) == parity
        assert parts[0][2] == data
        for kind in KINDS:
            hit = pick_sectors(kind, rng, data, parity)
            assert len(set(hit)) == len(hit) <= parity, kind
            for first, d, at, p, controls in parts:
                mine = [s for s in hit if first <= s < first + d or at <= s < at + p + controls]
                assert 1 <= len(mine) <= p, kind
                if kind != "some":
                    assert len(mine) == p, kind
    assert segments(262145, 7865) == [(0, 262145, 262145, 7865, 1635)]
    assert round(speed_ratio([5.42, 5.02, 5.43, 5.04], [5.92, 5.16, 5.91, 5.16]), 3) == 0.944
    print("check-recovery self-test PASSED")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--package", type=pathlib.Path)
    ap.add_argument("--packer", type=pathlib.Path, help="an executable instead of a package")
    ap.add_argument("--work-dir", type=pathlib.Path)
    ap.add_argument("--prev-cache", type=pathlib.Path, help="released packages; without it they are not tried")
    ap.add_argument("--content-mib", type=int, default=1024)
    ap.add_argument("--patterns", type=int, default=100)
    ap.add_argument("--percent", type=int, default=3)
    ap.add_argument("--repeat", type=int, default=12, help="an even number of rounds")
    ap.add_argument("--min-speed", type=float, default=0.9)
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if args.repeat % 2:
        ap.error("--repeat must be even")
    if not args.work_dir or not (args.package or args.packer):
        ap.error("--work-dir and --package or --packer are needed")
    work = args.work_dir / "recovery"
    if work.exists():
        ap.error(f"{work} exists")
    content = work / "content"
    content.mkdir(parents=True)
    if args.package:
        tool = str(compat.unpack_packer_from_tarball(args.package, work / "tool"))
    else:
        tool = str(args.packer.resolve())
    rng = random.Random(3)
    for i in range(16):
        with (content / f"part{i:02}.bin").open("wb") as f:
            for _ in range(args.content_mib // 16):
                f.write(rng.randbytes(1 << 20))
    whole, speed = measure_speed(tool, content, work, args.percent, args.repeat)
    check_repairs(tool, whole, work, args.patterns)
    if args.prev_cache:
        check_releases(tool, work, args.prev_cache)
    shutil.rmtree(work)
    if speed < args.min_speed:
        raise RuntimeError(f"creation with a recovery record has {speed:.3f} of the speed without, "
                           f"and {args.min_speed} is the least allowed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Checks what a terminal shows while packer works: that it moves, and how good the time left is.

  check-progress.py PACKER WORK                         five commands on data of its own
  check-progress.py PACKER WORK --estimate FOLDER...    `create` at Maximum on each folder: the time left at half
                                                        of the time, against the time that it took from there

Needs a system with pseudo-terminals.
"""
from __future__ import annotations

import argparse
import os
import random
import re
import select
import shutil
import subprocess
import sys
import time
from pathlib import Path

# The clock on the line moves once a second, and the line is written four times a second.
MAX_STANDSTILL = 1.25 + 0.35
MAX_ERROR = 0.25
LEFT = re.compile(r"about (?:(\d+):)?(\d+):(\d\d) left")
# What --progress writes into a file, one line a second, as in every version since 0.2.0.
PLAIN = re.compile(r"[a-z]+ +\d+\.\d%  \d+\.\d/\d+\.\d MiB  .*")


def watch(command: list[str]) -> tuple[int, float, list[tuple[float, str]]]:
    """Exit code, seconds, and each line that a terminal showed with the second it appeared."""
    import pty

    parent, child = pty.openpty()
    began = time.monotonic()
    process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=child)
    os.close(child)
    pending, lines = b"", []
    while True:
        ready, _, _ = select.select([parent], [], [], 0.05)
        if ready:
            try:
                data = os.read(parent, 65536)
            except OSError:
                break
            if not data:
                break
            at = time.monotonic() - began
            pending += data
            *whole, pending = pending.split(b"\r\x1b[K")
            # What follows the last mark is the line that is shown now.
            for part in [*whole[1:], pending]:
                text = part.decode("utf-8", "replace").strip()
                if text and (not lines or lines[-1][1] != text):
                    lines.append((at, text))
        elif process.poll() is not None:
            break
    code = process.wait()
    os.close(parent)
    return code, time.monotonic() - began, lines


def standstill(seconds: float, lines: list[tuple[float, str]]) -> float:
    """The longest time that the terminal showed the same."""
    times = [0.0, *(t for t, _ in lines), seconds]
    return max(b - a for a, b in zip(times, times[1:]))


def seconds_left(text: str) -> float | None:
    found = LEFT.search(text)
    if not found:
        return None
    hours, minutes, seconds = (int(g or 0) for g in found.groups())
    return hours * 3600 + minutes * 60 + seconds


def shown_at(lines: list[tuple[float, str]], second: float) -> str:
    before = [text for t, text in lines if t <= second]
    return before[-1] if before else ""


def check_commands(packer: str, work: Path) -> list[str]:
    rng = random.Random(9)
    words = [bytes(rng.choices(b"abcdefghijklmnopqrstuvwxyz", k=rng.randrange(2, 11))) for _ in range(20000)]
    tree = work / "tree"
    tree.mkdir(parents=True)
    for i in range(12):
        (tree / f"text{i}.txt").write_bytes(b" ".join(rng.choices(words, k=900_000)))
    (tree / "noise.bin").write_bytes(rng.randbytes(64 << 20))
    archive = work / "a.pkra"
    damaged = work / "damaged.pkra"

    def change() -> None:
        with open(tree / "text3.txt", "ab") as f:
            f.write(b" ".join(rng.choices(words, k=2_000_000)))

    def damage() -> None:
        shutil.copyfile(archive, damaged)
        with open(damaged, "r+b") as f:
            f.seek(archive.stat().st_size // 2)
            f.write(bytes(4096))

    steps = [
        ("create", None, [packer, "create", str(archive), str(tree), "--profile", "maximum", "--recovery", "5%"]),
        ("verify", None, [packer, "verify", str(archive)]),
        ("extract", None, [packer, "extract", str(archive), "--output", str(work / "out")]),
        ("update", change, [packer, "update", str(archive), str(tree)]),
        ("repair", damage, [packer, "repair", str(damaged), "--output", str(work / "repaired.pkra")]),
    ]
    problems = []
    for name, before, command in steps:
        if before:
            before()
        code, seconds, lines = watch(command)
        still = standstill(seconds, lines)
        print(f"{name}: exit {code}, {seconds:.1f} s, {len(lines)} lines, at most {still:.2f} s without a change; "
              f"last: {lines[-1][1] if lines else '-'}")
        if code != 0:
            problems.append(f"{name} ended with {code}")
        if still > MAX_STANDSTILL:
            problems.append(f"{name}: the display stood still for {still:.2f} s")
        if any(len(text) > 79 for _, text in lines):
            problems.append(f"{name}: a line is longer than 79 columns")
    return problems


def check_estimates(packer: str, work: Path, folders: list[str], profile: str) -> list[str]:
    problems = []
    for folder in folders:
        archive = work / "estimate.pkra"
        code, seconds, lines = watch([packer, "create", str(archive), folder, "--profile", profile, "--overwrite"])
        if code != 0:
            problems.append(f"{folder}: create ended with {code}")
            continue
        cells = []
        for tenth in range(1, 10):
            at = seconds * tenth / 10
            left = seconds_left(shown_at(lines, at))
            cells.append(f"{tenth * 10}%: " + ("-" if left is None else f"{left:.0f}/{seconds - at:.0f}"))
            if tenth == 5:
                error = None if left is None else abs(left - (seconds - at)) / (seconds - at)
        print(f"{Path(folder).name} at {profile}: {seconds:.1f} s; seconds said/left at " + ", ".join(cells))
        print(f"  half of the time: " + ("nothing was said" if error is None else f"{100 * error:.0f}% off")
              + f"; at most {standstill(seconds, lines):.2f} s without a change")
        if error is None or error > MAX_ERROR:
            problems.append(f"{Path(folder).name}: the time left at half of the time was "
                            + ("not said" if error is None else f"{100 * error:.0f}% off"))
        if standstill(seconds, lines) > MAX_STANDSTILL:
            problems.append(f"{Path(folder).name}: the display stood still")
    return problems


def check_file(packer: str, work: Path) -> list[str]:
    log = work / "progress.txt"
    with open(log, "wb") as f:
        code = subprocess.run([packer, "create", str(work / "b.pkra"), str(work / "tree"), "--profile", "maximum",
                               "--progress"], stdout=subprocess.DEVNULL, stderr=f).returncode
    text = log.read_bytes().decode("utf-8")
    lines = [line for line in text.split("\n") if "%" in line]
    print(f"into a file: exit {code}, {len(lines)} lines; last: {lines[-1] if lines else '-'}")
    other = [line for line in lines if not PLAIN.fullmatch(line)]
    if code != 0 or not lines or other or "\r" in text or "\x1b" in text:
        return [f"--progress into a file: exit {code}, {len(lines)} lines, not as before: {other[:3]}"]
    return []


def self_test() -> None:
    assert PLAIN.fullmatch("compressing  40.0%  1.0/2.0 MiB  tree/a.txt")
    assert not PLAIN.fullmatch("compressing  40%  1.0/2.0 MiB  1:02, about 1:20 left  a")
    assert seconds_left("compressing 40%  1.0/2.0 MiB  1:02, about 1:20 left  a") == 80
    assert seconds_left("compressing 40%  1.0/2.0 MiB  1:02, about 1:01:20 left  a") == 3680
    assert seconds_left("scanning 0%  0.0/0.0 MiB  0:01  a") is None
    lines = [(0.2, "a"), (0.5, "b"), (2.5, "c")]
    assert standstill(3.0, lines) == 2.0
    assert standstill(9.0, lines) == 6.5
    assert shown_at(lines, 2.4) == "b" and shown_at(lines, 0.1) == ""
    print("self-test: ok")


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        return 0
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("packer")
    parser.add_argument("work", type=Path, help="a folder that does not exist yet")
    parser.add_argument("--estimate", nargs="+", metavar="FOLDER")
    parser.add_argument("--profile", default="maximum")
    args = parser.parse_args()
    args.work.mkdir(parents=True)
    packer = str(Path(args.packer).resolve())
    problems = (check_estimates(packer, args.work, args.estimate, args.profile) if args.estimate
                else check_commands(packer, args.work) + check_file(packer, args.work))
    for p in problems:
        print(f"FAILED: {p}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())

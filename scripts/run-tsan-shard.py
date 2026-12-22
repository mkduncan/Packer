#!/usr/bin/env python3
"""Run one disjoint shard of the Linux ThreadSanitizer CTest suite.

Part 1 runs `zopfli` together with `bzip2`, `lzma`, and `lzma2` (balanced
against Part 2 on `51046103884` TSan timings, where `zopfli` alone took 1603 s).
Part 2 runs the remaining heavy codecs (`zpaq`, `ppmd`, `brotli`, `bsc`).
Part 3 runs every other test.

Before invoking CTest, the script enumerates `ctest --preset <preset> --show-only=json-v1`
and verifies that the three shards are non-empty, pairwise disjoint, and cover
100% of the tests in the preset. After invoking CTest, it verifies that the
summary line reports `out of <expected_active>` matching the shard's exact
non-disabled test count.

Usage:
    python3 scripts/run-tsan-shard.py --self-test
    python3 scripts/run-tsan-shard.py --preset linux-tsan-full --part 1 --total 3
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys

SHARD_1_PATTERN = r"^full\.RoundTrip\.Codec\.(zopfli|bzip2|lzma|lzma2)$"
SHARD_2_PATTERN = r"^full\.RoundTrip\.Codec\.(zpaq|ppmd|brotli|bsc)$"
SHARD_3_EXCLUDE_PATTERN = r"^full\.RoundTrip\.Codec\.(zopfli|bzip2|lzma|lzma2|zpaq|ppmd|brotli|bsc)$"

SUMMARY_RE = re.compile(r"tests passed,\s+(\d+)\s+tests failed out of\s+(\d+)")


def shard_spec(part: int, total: int) -> tuple[str, str]:
    """Return (ctest_flag, regex) for the given shard."""
    if total != 3:
        raise ValueError(f"Expected --total 3, got {total}")
    if part == 1:
        return ("-R", SHARD_1_PATTERN)
    if part == 2:
        return ("-R", SHARD_2_PATTERN)
    if part == 3:
        return ("-E", SHARD_3_EXCLUDE_PATTERN)
    raise ValueError(f"Expected --part in {{1, 2, 3}}, got {part}")


def partition_tests(
    all_tests: list[str],
    p1: str = SHARD_1_PATTERN,
    p2: str = SHARD_2_PATTERN,
    p3_excl: str = SHARD_3_EXCLUDE_PATTERN,
) -> tuple[list[str], list[str], list[str]]:
    """Assign tests into 3 shards and enforce disjoint, exhaustive coverage."""
    if not all_tests:
        raise ValueError("CTest returned 0 tests")
    if len(set(all_tests)) != len(all_tests):
        raise ValueError("CTest test list contains duplicate test names")
    r1 = re.compile(p1)
    r2 = re.compile(p2)
    r3 = re.compile(p3_excl)
    s1 = [t for t in all_tests if r1.search(t)]
    s2 = [t for t in all_tests if r2.search(t)]
    s3 = [t for t in all_tests if not r3.search(t)]
    sets = [set(s1), set(s2), set(s3)]
    for i, s in enumerate(sets, 1):
        if not s:
            raise ValueError(f"Shard {i}/3 is empty")
    for i in range(3):
        for j in range(i + 1, 3):
            overlap = sorted(sets[i] & sets[j])
            if overlap:
                raise ValueError(f"Shards {i + 1} and {j + 1} overlap: {overlap[:5]}")
    union = sets[0] | sets[1] | sets[2]
    all_set = set(all_tests)
    missing = sorted(all_set - union)
    if missing:
        raise ValueError(f"Tests missing from all shards: {missing[:5]}")
    extra = sorted(union - all_set)
    if extra:
        raise ValueError(f"Unexpected tests in shards: {extra[:5]}")
    if len(s1) + len(s2) + len(s3) != len(all_tests):
        raise ValueError("Shard count sum mismatch")
    return s1, s2, s3


def parse_ctest_json(output: str) -> list[tuple[str, bool]]:
    """Return (test_name, is_disabled) entries from `ctest --show-only=json-v1`."""
    data = json.loads(output)
    raw_tests = data.get("tests")
    if not isinstance(raw_tests, list) or not raw_tests:
        raise ValueError("CTest JSON returned 0 tests")
    entries: list[tuple[str, bool]] = []
    for t in raw_tests:
        name = t.get("name")
        if not isinstance(name, str) or not name:
            raise ValueError(f"CTest JSON entry missing name: {t!r}")
        props = t.get("properties") or []
        is_disabled = any(
            isinstance(p, dict) and p.get("name") == "DISABLED" and bool(p.get("value"))
            for p in props
        )
        entries.append((name, is_disabled))
    return entries


def self_test() -> int:
    codecs = [
        "zstd", "lz4", "deflate", "snappy", "brotli", "lzma2", "lzma",
        "bzip2", "bsc", "ppmd", "zpaq", "deflate64", "zopfli", "lzfse", "kanzi",
    ]
    synthetic = [f"full.RoundTrip.Codec.{c}" for c in codecs]
    synthetic += [f"fast.Synthetic.Test{i:03d}" for i in range(732 - len(synthetic))]
    assert len(synthetic) == 732

    s1, s2, s3 = partition_tests(synthetic)
    if (len(s1), len(s2), len(s3)) != (4, 4, 724):
        print(
            f"SELF-TEST FAIL: expected (4, 4, 724), got ({len(s1)}, {len(s2)}, {len(s3)})",
            file=sys.stderr,
        )
        return 1

    # Overlapping shard must raise.
    try:
        partition_tests(synthetic, p1=r"^full\.RoundTrip\.Codec\.(zopfli|bsc)$")
    except ValueError as exc:
        if "overlap" not in str(exc):
            print(f"SELF-TEST FAIL: unexpected error for overlap case: {exc}", file=sys.stderr)
            return 1
    else:
        print("SELF-TEST FAIL: overlapping shard definition was accepted", file=sys.stderr)
        return 1

    # Incomplete shard (dropped test) must raise.
    try:
        partition_tests(synthetic, p2=r"^full\.RoundTrip\.Codec\.(zpaq|ppmd|brotli)$")
    except ValueError as exc:
        if "missing" not in str(exc):
            print(f"SELF-TEST FAIL: unexpected error for missing case: {exc}", file=sys.stderr)
            return 1
    else:
        print("SELF-TEST FAIL: incomplete shard definition was accepted", file=sys.stderr)
        return 1

    # Empty shard must raise.
    try:
        partition_tests(synthetic, p1=r"^no\.such\.test$")
    except ValueError as exc:
        if "empty" not in str(exc):
            print(f"SELF-TEST FAIL: unexpected error for empty case: {exc}", file=sys.stderr)
            return 1
    else:
        print("SELF-TEST FAIL: empty shard definition was accepted", file=sys.stderr)
        return 1

    # Parse synthetic `ctest --show-only=json-v1` output incl. parametrized & disabled tests.
    sample_json = json.dumps({
        "tests": [
            {"name": "full.RoundTrip.Codec.zpaq", "properties": []},
            {"name": "fast.Codecs/EveryCodec.ThroughThePipeline/zstd # GetParam() = 1", "properties": []},
            {"name": "full.Cli.MemoryCapDictExit5AndZopfliExit1", "properties": [{"name": "DISABLED", "value": True}]},
        ]
    })
    parsed = parse_ctest_json(sample_json)
    expected_parsed = [
        ("full.RoundTrip.Codec.zpaq", False),
        ("fast.Codecs/EveryCodec.ThroughThePipeline/zstd # GetParam() = 1", False),
        ("full.Cli.MemoryCapDictExit5AndZopfliExit1", True),
    ]
    if parsed != expected_parsed:
        print(f"SELF-TEST FAIL: unexpected parse_ctest_json output: {parsed}", file=sys.stderr)
        return 1
    disabled_map = dict(parsed)
    expected_total = len(parsed)
    expected_active = sum(1 for name, _ in parsed if not disabled_map[name])
    if expected_active != expected_total - 1:
        print(
            f"SELF-TEST FAIL: expected_active={expected_active}, expected_total={expected_total}",
            file=sys.stderr,
        )
        return 1

    print(
        f"run-tsan-shard self-test PASSED "
        f"(732 tests partitioned {len(s1)}+{len(s2)}+{len(s3)}=732; "
        f"json-v1 & disabled handling verified; 3 negative cases rejected)."
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--preset", default="linux-tsan-full")
    ap.add_argument("--part", type=int)
    ap.add_argument("--total", type=int, default=3)
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or args.part is None:
            return rc

    if args.part is None:
        ap.error("--part is required unless --self-test is used")

    flag, pattern = shard_spec(args.part, args.total)
    list_res = subprocess.run(
        ["ctest", "--preset", args.preset, "--show-only=json-v1"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if list_res.returncode != 0:
        sys.stderr.write(list_res.stdout + list_res.stderr)
        print(f"Failed to enumerate tests for preset {args.preset}", file=sys.stderr)
        return list_res.returncode or 1

    entries = parse_ctest_json(list_res.stdout)
    all_tests = [name for name, _ in entries]
    disabled_map = dict(entries)
    s1, s2, s3 = partition_tests(all_tests)
    expected = (s1, s2, s3)[args.part - 1]
    expected_total = len(expected)
    expected_active = sum(1 for name in expected if not disabled_map[name])
    print(
        f"TSan shard {args.part}/3: running {expected_active} active "
        f"({expected_total} total, {expected_total - expected_active} disabled) "
        f"of {len(all_tests)} tests "
        f"(partition verified: part1={len(s1)} + part2={len(s2)} + part3={len(s3)} == {len(all_tests)})",
        flush=True,
    )

    cmd = ["ctest", "--preset", args.preset, "--output-on-failure", flag, pattern]
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        bufsize=1,
    )
    assert proc.stdout is not None
    lines: list[str] = []
    for line in proc.stdout:
        sys.stdout.write(line)
        sys.stdout.flush()
        lines.append(line)
    rc = proc.wait()

    joined = "".join(lines)
    matches = list(SUMMARY_RE.finditer(joined))
    if not matches:
        print(f"TSan shard {args.part}/3 ERROR: could not find CTest summary line", file=sys.stderr)
        return rc or 1
    failed_n = int(matches[-1].group(1))
    total_n = int(matches[-1].group(2))
    if total_n != expected_active:
        print(
            f"TSan shard {args.part}/3 ERROR: CTest ran {total_n} active tests, "
            f"expected {expected_active} active ({expected_total} total)",
            file=sys.stderr,
        )
        return 1
    if rc != 0 or failed_n != 0:
        print(f"TSan shard {args.part}/3 FAILED (rc={rc}, failed={failed_n})", file=sys.stderr)
        return rc or 1
    print(f"TSan shard {args.part}/3 PASSED ({total_n}/{total_n}).", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

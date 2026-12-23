#!/usr/bin/env python3
"""Verify GitHub Actions CI run job completeness and compute all-attempts duration.

Stdlib-only (no PyYAML required). Supports two modes:
  1. Job completeness & success gate:
       python3 scripts/check-ci-jobs.py --workflow ci.yml --jobs-json jobs.json --run-id ID
     Parses expected job names from the `jobs:` block of `ci.yml` (including
     `strategy.matrix` lists and `include:` dicts), reads paginated job JSON
     (including concatenated arrays from `gh api --paginate --jq '.jobs'`),
     and fails unless every expected job is present, `status == "completed"`,
     and `conclusion == "success"`. Prints `<passed>/<expected>`.

  2. All-attempts wall/active duration formatter:
       python3 scripts/check-ci-jobs.py --duration-repo OWNER/REPO --run-json run.json
     For 1 attempt, prints e.g. `42m15s`.
     For multiple attempts, fetches each attempt's timestamps via `gh api` and
     prints e.g. `1h07m05s across 2 attempts; 1h09m10s wall` (no parentheses so
     release-gate regexes parse it cleanly).

  3. Self-test:
       python3 scripts/check-ci-jobs.py --self-test
"""
from __future__ import annotations

import argparse
import datetime
import itertools
import json
import pathlib
import re
import subprocess
import sys


def _strip_comment(line: str) -> str:
    in_s = False
    in_d = False
    for i, ch in enumerate(line):
        if ch == "'" and not in_d:
            in_s = not in_s
        elif ch == '"' and not in_s:
            in_d = not in_d
        elif ch == "#" and not in_s and not in_d:
            return line[:i]
    return line


def _scalar_str(raw: str) -> str:
    s = raw.strip()
    if len(s) >= 2 and ((s[0] == "'" and s[-1] == "'") or (s[0] == '"' and s[-1] == '"')):
        return s[1:-1]
    return s


def _parse_inline_list(raw: str) -> list[str]:
    inner = raw.strip()
    if not (inner.startswith("[") and inner.endswith("]")):
        raise ValueError(f"Expected inline list, got: {raw!r}")
    inner = inner[1:-1].strip()
    if not inner:
        return []
    return [_scalar_str(item) for item in inner.split(",")]


def _parse_inline_dict(raw: str) -> list[str]:
    """Return matrix value strings in declaration order from `{ k: v, ... }`."""
    inner = raw.strip()
    if not (inner.startswith("{") and inner.endswith("}")):
        raise ValueError(f"Expected inline dict, got: {raw!r}")
    inner = inner[1:-1].strip()
    vals: list[str] = []
    for part in inner.split(","):
        if ":" not in part:
            continue
        _, v = part.split(":", 1)
        vals.append(_scalar_str(v))
    return vals


def parse_expected_ci_jobs(yaml_text: str) -> list[str]:
    """Parse expected GitHub Actions job names from a workflow's `jobs:` block."""
    lines = yaml_text.splitlines()
    in_jobs = False
    blocks: list[tuple[str, list[tuple[int, str]]]] = []
    cur_id: str | None = None
    cur_lines: list[tuple[int, str]] = []

    for raw in lines:
        cleaned = _strip_comment(raw).rstrip()
        if not cleaned.strip():
            continue
        indent = len(cleaned) - len(cleaned.lstrip(" "))
        stripped = cleaned.lstrip(" ")
        if not in_jobs:
            if indent == 0 and stripped == "jobs:":
                in_jobs = True
            continue
        if indent == 0:
            break
        if indent == 2 and stripped.endswith(":"):
            if cur_id is not None:
                blocks.append((cur_id, cur_lines))
            cur_id = stripped[:-1].strip()
            cur_lines = []
        elif cur_id is not None:
            cur_lines.append((indent, stripped))
    if cur_id is not None:
        blocks.append((cur_id, cur_lines))

    if not blocks:
        raise ValueError("No jobs found in workflow YAML")

    expected: list[str] = []
    for job_id, body in blocks:
        display_name = job_id
        in_strategy = False
        strategy_indent = -1
        in_matrix = False
        matrix_indent = -1
        in_include = False
        include_indent = -1
        include_vals: list[list[str]] = []
        matrix_lists: list[tuple[str, list[str]]] = []
        cur_list_key: str | None = None
        cur_list_items: list[str] = []
        list_indent = -1

        def flush_list() -> None:
            nonlocal cur_list_key, cur_list_items, list_indent
            if cur_list_key is not None:
                matrix_lists.append((cur_list_key, cur_list_items))
                cur_list_key = None
                cur_list_items = []
                list_indent = -1

        for indent, stripped in body:
            if indent == 4 and stripped.startswith("name:"):
                display_name = _scalar_str(stripped.split(":", 1)[1])
            if in_matrix and indent <= matrix_indent:
                flush_list()
                in_matrix = False
                in_include = False
            if in_strategy and indent <= strategy_indent:
                flush_list()
                in_strategy = False
                in_matrix = False
                in_include = False
            if indent == 4 and stripped == "strategy:":
                in_strategy = True
                strategy_indent = indent
                continue
            if in_strategy and not in_matrix and stripped == "matrix:":
                in_matrix = True
                matrix_indent = indent
                continue
            if not in_matrix:
                continue
            if in_include:
                if indent <= include_indent and not stripped.startswith("-"):
                    in_include = False
                elif stripped.startswith("-"):
                    rest = stripped[1:].strip()
                    if rest.startswith("{"):
                        include_vals.append(_parse_inline_dict(rest))
                    continue
            if stripped == "include:":
                flush_list()
                in_include = True
                include_indent = indent
                continue
            if cur_list_key is not None and indent > list_indent and stripped.startswith("-"):
                cur_list_items.append(_scalar_str(stripped[1:]))
                continue
            if ":" in stripped and not stripped.startswith("-"):
                flush_list()
                k, v = stripped.split(":", 1)
                k = k.strip()
                v = v.strip()
                if k in ("exclude",):
                    continue
                if v.startswith("["):
                    matrix_lists.append((k, _parse_inline_list(v)))
                elif v == "":
                    cur_list_key = k
                    cur_list_items = []
                    list_indent = indent
        flush_list()

        if include_vals:
            for vals in include_vals:
                expected.append(f"{display_name} ({', '.join(vals)})")
        elif matrix_lists:
            keys = [k for k, _ in matrix_lists]
            lists = [vs for _, vs in matrix_lists]
            for combo in itertools.product(*lists):
                expected.append(f"{display_name} ({', '.join(combo)})")
        else:
            expected.append(display_name)
    return expected


def load_jobs_json(text: str) -> list[dict]:
    dec = json.JSONDecoder()
    idx = 0
    jobs: list[dict] = []
    n = len(text)
    while idx < n:
        while idx < n and text[idx].isspace():
            idx += 1
        if idx >= n:
            break
        obj, idx = dec.raw_decode(text, idx)
        if isinstance(obj, list):
            jobs.extend(obj)
        elif isinstance(obj, dict) and "jobs" in obj:
            jobs.extend(obj["jobs"])
        else:
            raise ValueError(f"Unexpected JSON element in jobs file: {type(obj).__name__}")
    return jobs


def verify_ci_jobs(expected: list[str], jobs: list[dict], run_id: str) -> tuple[bool, str]:
    if not jobs:
        return False, f"ci.yml run {run_id} has 0 jobs"
    present = {j.get("name", "") for j in jobs}
    missing = [name for name in expected if name not in present]
    if missing:
        return False, f"ci.yml run {run_id} is missing expected job(s): {', '.join(missing)}"
    bad = [
        f"{j.get('name')}={j.get('status')}/{j.get('conclusion')}"
        for j in jobs
        if j.get("status") != "completed" or j.get("conclusion") != "success"
    ]
    if bad:
        return False, f"ci.yml run {run_id} has non-passing job(s): {', '.join(bad)}"
    if len(jobs) != len(expected):
        extra = sorted(present - set(expected))
        return False, (
            f"ci.yml run {run_id} has unexpected job count {len(jobs)} != {len(expected)}"
            + (f" (extra: {', '.join(extra)})" if extra else "")
        )
    return True, f"{len(jobs)}/{len(expected)}"


def _parse_iso(ts: str) -> datetime.datetime:
    return datetime.datetime.fromisoformat(ts.replace("Z", "+00:00"))


def format_duration_seconds(sec: int) -> str:
    sec = max(0, int(sec))
    h, rem = divmod(sec, 3600)
    m, s = divmod(rem, 60)
    return f"{h}h{m:02d}m{s:02d}s" if h else f"{m}m{s:02d}s"


def compute_run_duration(run_obj: dict, attempts: list[dict] | None = None) -> str:
    run_attempt = int(run_obj.get("run_attempt") or 1)
    if run_attempt <= 1:
        t0 = _parse_iso(run_obj.get("run_started_at") or run_obj["created_at"])
        t1 = _parse_iso(run_obj["updated_at"])
        return format_duration_seconds(int((t1 - t0).total_seconds()))
    if attempts is None:
        raise ValueError("attempts list required when run_attempt > 1")
    active = 0
    for a in attempts:
        a0 = _parse_iso(a.get("run_started_at") or a["created_at"])
        a1 = _parse_iso(a["updated_at"])
        active += max(0, int((a1 - a0).total_seconds()))
    w0 = _parse_iso(run_obj["created_at"])
    w1 = _parse_iso(run_obj["updated_at"])
    wall = max(0, int((w1 - w0).total_seconds()))
    return f"{format_duration_seconds(active)} across {run_attempt} attempts; {format_duration_seconds(wall)} wall"


def fetch_attempts_gh(repo: str, run_id: int, run_attempt: int) -> list[dict]:
    attempts: list[dict] = []
    for a in range(1, run_attempt + 1):
        out = subprocess.check_output(
            ["gh", "api", f"repos/{repo}/actions/runs/{run_id}/attempts/{a}"],
            text=True,
            encoding="utf-8",
        )
        attempts.append(json.loads(out))
    return attempts


def self_test() -> int:
    root = pathlib.Path(__file__).resolve().parent.parent
    ci_path = root / ".github" / "workflows" / "ci.yml"
    expected_22 = [
        "format",
        "windows (win-release, full, true, true)",
        "windows (win-msvc-release, full, true, false)",
        "windows (win-release-cxx26, full, true, false)",
        "windows (win-debug, full, false, false)",
        "windows (win-asan, full, false, false)",
        "windows (win-clangcl-ubsan, full, false, false)",
        "win-cross-config",
        "win-coverage",
        "linux (linux-static-core)",
        "linux (linux-gui)",
        "linux-musl-static",
        "linux-container-memcap",
        "linux-prev-release-compat",
        "linux-asan-ubsan",
        "linux-tsan (1)",
        "linux-tsan (2)",
        "linux-tsan (3)",
        "linux-clang",
        "clang-tidy",
        "clang-tidy-windows",
        "macos",
    ]
    parsed_now = parse_expected_ci_jobs(ci_path.read_text(encoding="utf-8"))
    if parsed_now != expected_22:
        print(f"SELF-TEST FAIL: parsed ci.yml jobs mismatch:\n  got:  {parsed_now}\n  want: {expected_22}", file=sys.stderr)
        return 1

    # Embedded pre-split v0.2.5 ci.yml snippet (18 jobs, matching 50854082659).
    pre_split_yaml = """
jobs:
  format:
    runs-on: windows-2025
  windows:
    strategy:
      matrix:
        include:
          - { preset: win-release, tier: full, verify: true, package: true }
          - { preset: win-msvc-release, tier: full, verify: true, package: false }
          - { preset: win-release-cxx26, tier: full, verify: true, package: false }
          - { preset: win-debug, tier: full, verify: false, package: false }
          - { preset: win-asan, tier: full, verify: false, package: false }
          - { preset: win-clangcl-ubsan, tier: full, verify: false, package: false }
  win-cross-config:
    runs-on: windows-2025
  win-coverage:
    runs-on: windows-2025
  linux:
    strategy:
      matrix:
        preset: [linux-static-core, linux-gui]
  linux-musl-static:
    runs-on: ubuntu-24.04
  linux-sanitizers:
    strategy:
      matrix:
        preset: [linux-asan-ubsan, linux-tsan]
  linux-clang:
    runs-on: ubuntu-24.04
  clang-tidy:
    runs-on: ubuntu-24.04
  clang-tidy-windows:
    runs-on: windows-2025
  macos:
    runs-on: macos-15
"""
    parsed_18 = parse_expected_ci_jobs(pre_split_yaml)
    if len(parsed_18) != 18 or "linux-sanitizers (linux-tsan)" not in parsed_18:
        print(f"SELF-TEST FAIL: pre-split ci.yml parse failed: {parsed_18}", file=sys.stderr)
        return 1

    good_jobs = [{"name": n, "status": "completed", "conclusion": "success"} for n in expected_22]
    ok, msg = verify_ci_jobs(expected_22, good_jobs, "123")
    if not ok or msg != "22/22":
        print(f"SELF-TEST FAIL: good 22/22 rejected: {ok} {msg}", file=sys.stderr)
        return 1

    # Negative cases: missing, skipped, failure, cancelled, in_progress.
    neg_cases = [
        ("missing", good_jobs[:-1]),
        ("skipped", [dict(j, conclusion="skipped") if i == 2 else j for i, j in enumerate(good_jobs)]),
        ("failure", [dict(j, conclusion="failure") if i == 5 else j for i, j in enumerate(good_jobs)]),
        ("cancelled", [dict(j, conclusion="cancelled") if i == 9 else j for i, j in enumerate(good_jobs)]),
        ("in_progress", [dict(j, status="in_progress", conclusion=None) if i == 0 else j for i, j in enumerate(good_jobs)]),
    ]
    for label, case_jobs in neg_cases:
        ok, _ = verify_ci_jobs(expected_22, case_jobs, "123")
        if ok:
            print(f"SELF-TEST FAIL: negative case {label} unexpectedly passed", file=sys.stderr)
            return 1

    # Duration tests (1 attempt and exact 50854082659 2-attempt timestamps).
    d1 = compute_run_duration({
        "run_attempt": 1,
        "created_at": "2026-12-21T10:00:00Z",
        "run_started_at": "2026-12-21T10:00:00Z",
        "updated_at": "2026-12-21T10:42:15Z",
    })
    if d1 != "42m15s":
        print(f"SELF-TEST FAIL: single-attempt duration got {d1!r}, want '42m15s'", file=sys.stderr)
        return 1
    d2 = compute_run_duration(
        {
            "run_attempt": 2,
            "created_at": "2026-12-21T17:07:39Z",
            "run_started_at": "2026-12-21T18:08:52Z",
            "updated_at": "2026-12-21T18:16:49Z",
        },
        attempts=[
            {"created_at": "2026-12-21T17:07:39Z", "run_started_at": "2026-12-21T17:07:39Z", "updated_at": "2026-12-21T18:06:47Z"},
            {"created_at": "2026-12-21T18:08:54Z", "run_started_at": "2026-12-21T18:08:52Z", "updated_at": "2026-12-21T18:16:49Z"},
        ],
    )
    want_d2 = "1h07m05s across 2 attempts; 1h09m10s wall"
    if d2 != want_d2:
        print(f"SELF-TEST FAIL: multi-attempt duration got {d2!r}, want {want_d2!r}", file=sys.stderr)
        return 1
    if "(" in d2 or ")" in d2:
        print(f"SELF-TEST FAIL: duration must not contain parentheses: {d2!r}", file=sys.stderr)
        return 1

    # Concatenated paginated JSON arrays.
    concat = json.dumps(good_jobs[:10]) + "\n" + json.dumps(good_jobs[10:])
    loaded = load_jobs_json(concat)
    ok, msg = verify_ci_jobs(expected_22, loaded, "456")
    if not ok or msg != "22/22":
        print(f"SELF-TEST FAIL: paginated load failed: {ok} {msg}", file=sys.stderr)
        return 1

    print(
        "check-ci-jobs self-test PASSED "
        "(22/22 current + 18/18 pre-split parsed, 5 negative job cases rejected, 1- and 2-attempt durations exact)."
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--workflow", type=pathlib.Path)
    ap.add_argument("--jobs-json", type=pathlib.Path)
    ap.add_argument("--run-id", default="")
    ap.add_argument("--duration-repo", default="")
    ap.add_argument("--run-json", type=pathlib.Path)
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or (not args.workflow and not args.run_json):
            return rc

    if args.run_json:
        run_obj = json.loads(args.run_json.read_text(encoding="utf-8"))
        run_attempt = int(run_obj.get("run_attempt") or 1)
        attempts = None
        if run_attempt > 1:
            if not args.duration_repo:
                ap.error("--duration-repo is required for multi-attempt runs")
            attempts = fetch_attempts_gh(args.duration_repo, int(run_obj["id"]), run_attempt)
        print(compute_run_duration(run_obj, attempts))
        return 0

    if not args.workflow or not args.jobs_json:
        ap.error("--workflow and --jobs-json are required (or --run-json / --self-test)")
    expected = parse_expected_ci_jobs(args.workflow.read_text(encoding="utf-8"))
    jobs = load_jobs_json(args.jobs_json.read_text(encoding="utf-8"))
    ok, msg = verify_ci_jobs(expected, jobs, args.run_id or "?")
    if not ok:
        print(f"Release gate failed: {msg}", file=sys.stderr)
        return 1
    print(msg)
    return 0


if __name__ == "__main__":
    sys.exit(main())

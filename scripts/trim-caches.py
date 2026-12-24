#!/usr/bin/env python3
"""Keep the repository's GitHub Actions caches small enough that GitHub evicts none.

Compiler caches are saved under a key that ends in the run id, so every run adds
a set. This deletes, in order:
  1. every cache that belongs to a pull request that is no longer open;
  2. all but the newest cache of each (ref, key without its run id, version);
     the version tells apart caches that Windows and Linux save under one key;
  3. while the total is still above --max-mib, the oldest caches that do not
     belong to main.

Usage: python3 scripts/trim-caches.py --repo OWNER/REPO [--max-mib 8000] [--dry-run]
       python3 scripts/trim-caches.py --self-test
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys

RUN_ID_RE = re.compile(r"-\d{9,}$")
PR_REF_RE = re.compile(r"^refs/pull/(\d+)/")
MAIN = "refs/heads/main"


def plan(caches: list[dict], open_prs: set[int], max_bytes: int) -> list[tuple[dict, str]]:
    """Return (cache, reason) for every cache to delete."""
    doomed: list[tuple[dict, str]] = []
    kept: list[dict] = []
    seen: set[tuple[str, str, str]] = set()
    for c in sorted(caches, key=lambda c: (c["created_at"], c["id"]), reverse=True):
        m = PR_REF_RE.match(c["ref"])
        if m and int(m.group(1)) not in open_prs:
            doomed.append((c, "pull request closed"))
            continue
        group = (c["ref"], RUN_ID_RE.sub("", c["key"]), c["version"])
        if group in seen:
            doomed.append((c, "superseded by a newer run"))
            continue
        seen.add(group)
        kept.append(c)
    total = sum(c["size_in_bytes"] for c in kept)
    for c in reversed(kept):
        if total <= max_bytes:
            break
        if c["ref"] != MAIN:
            doomed.append((c, "over the size limit"))
            total -= c["size_in_bytes"]
    return doomed


def gh_json_lines(path: str, jq: str) -> list[dict]:
    out = subprocess.check_output(["gh", "api", "--paginate", path, "--jq", jq], text=True, encoding="utf-8")
    return [json.loads(line) for line in out.splitlines() if line.strip()]


def self_test() -> int:
    def cache(i: int, ref: str, key: str, size: int, day: int, version: str = "linux") -> dict:
        return {"id": i, "version": version, "ref": ref, "key": key, "size_in_bytes": size, "created_at": f"2026-12-{day:02d}T00:00:00Z"}

    pr7, pr8 = "refs/pull/7/merge", "refs/pull/8/merge"
    caches = [
        cache(1, MAIN, "ccache-x-51000000001", 10, 1),
        cache(2, MAIN, "ccache-x-51000000002", 10, 2),
        cache(3, MAIN, "thirdparty-x-9c8a9bdc619b636be76ef9a2", 10, 1),
        cache(4, pr7, "ccache-x-51000000003", 10, 3),
        cache(5, pr8, "ccache-x-51000000004", 10, 3),
        cache(6, pr8, "ccache-x-51000000005", 10, 4),
        cache(7, pr8, "ccache-y-51000000005", 10, 5),
        cache(8, MAIN, "deps-13e8", 1, 1, "linux"),
        cache(9, MAIN, "deps-13e8", 1, 1, "windows"),
    ]
    got = {c["id"]: why for c, why in plan(caches, {8}, 1000)}
    assert got == {1: "superseded by a newer run", 4: "pull request closed", 5: "superseded by a newer run"}, got
    got = {c["id"]: why for c, why in plan(caches, {8}, 32)}
    assert got[6] == "over the size limit" and 7 not in got, got
    got = {c["id"] for c, _ in plan(caches, {8}, 0)}
    assert got == {1, 4, 5, 6, 7}, f"main's newest caches must stay: {got}"
    assert plan([], set(), 0) == []
    print("trim-caches self-test PASSED (4 cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo", default="")
    ap.add_argument("--max-mib", type=int, default=8000)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if not args.repo:
        ap.error("--repo is required")
    caches = gh_json_lines(
        f"repos/{args.repo}/actions/caches?per_page=100",
        ".actions_caches[] | {id, ref, key, version, size_in_bytes, created_at}",
    )
    open_prs = {p["number"] for p in gh_json_lines(f"repos/{args.repo}/pulls?state=open&per_page=100", ".[] | {number}")}
    doomed = plan(caches, open_prs, args.max_mib << 20)
    failed = 0
    for c, why in doomed:
        print(f"delete {c['size_in_bytes'] / 1048576:7.1f} MiB  {c['ref']}  {c['key']}  ({why})")
        if not args.dry_run:
            r = subprocess.run(
                ["gh", "api", "-X", "DELETE", f"repos/{args.repo}/actions/caches/{c['id']}"],
                capture_output=True,
                text=True,
            )
            # 404: GitHub or a parallel run has already removed it.
            if r.returncode != 0 and "404" not in r.stderr:
                print(f"  failed: {r.stderr.strip()}", file=sys.stderr)
                failed += 1
    before = sum(c["size_in_bytes"] for c in caches)
    after = before - sum(c["size_in_bytes"] for c, _ in doomed)
    print(f"{len(caches)} caches, {before / 1048576:.0f} MiB -> {len(caches) - len(doomed)} caches, {after / 1048576:.0f} MiB")
    if after > args.max_mib << 20:
        print(f"Still above {args.max_mib} MiB: main's own caches need to shrink.", file=sys.stderr)
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Determine CI job gating: docs-only PRs, memcap-draft triggers, and same-tree reuse.

Modes:
  1. docs-only:
       python3 scripts/check-ci-tree-reuse.py --mode docs-only --base-sha BASE --head-sha HEAD
     Outputs `docs_only=<true|false>` and `run_<name>_draft=<true|false>` for memcap, compat, and recovery.

  2. tree-reuse:
       python3 scripts/check-ci-tree-reuse.py --mode tree-reuse --repo OWNER/REPO \
         --workflow ci.yml --head-sha HEAD --current-run-id ID --dep-hash HASH
     Checks in ONE `gh api` call for a prior completed `success` run of `ci.yml`
     whose commit has the exact same git tree (`^{tree}`) and passed every
     expected job (via `check-ci-jobs.py`, zero skipped). Also checks in ONE
     `gh api` call that `main` already has the core third-party caches for
     `dep_hash` so `main` seeds its caches once whenever dependencies change.
     Outputs `skip_all=<true|false>` and `reuse_run_id=<id>`.

  3. self-test:
       python3 scripts/check-ci-tree-reuse.py --self-test
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

DOCS_RE = re.compile(r"^(docs/.*|.*\.md)$")
MEMCAP_DRAFT_RE = re.compile(
    r"(^scripts/check-container-memcap\.py$|"
    r"^tests/cli/memory_cap|"
    r"^src/core/oom_inject|"
    r"^src/engine/memory)"
)
COMPAT_DRAFT_RE = re.compile(
    r"(^scripts/check-prev-release-compat\.py$|"
    r"^src/archive/)"
)
RECOVERY_DRAFT_RE = re.compile(
    r"(^scripts/check-recovery\.py$|"
    r"^src/archive/recovery|"
    r"^src/core/erasure_code|"
    r"^src/engine/repair)"
)
UPDATE_DRAFT_RE = re.compile(
    r"(^scripts/check-update\.py$|"
    r"^src/engine/update)"
)


def classify_changed_files(paths: list[str]) -> tuple[bool, bool, bool, bool, bool]:
    """Return (docs_only, run_memcap_draft, run_compat_draft, run_recovery_draft, run_update_draft)."""
    cleaned = [p.strip().replace("\\", "/") for p in paths if p.strip()]
    if not cleaned:
        return False, False, False, False, False
    docs_only = all(DOCS_RE.match(p) for p in cleaned)
    run_memcap_draft = any(MEMCAP_DRAFT_RE.search(p) for p in cleaned)
    run_compat_draft = any(COMPAT_DRAFT_RE.search(p) for p in cleaned)
    run_recovery_draft = any(RECOVERY_DRAFT_RE.search(p) for p in cleaned)
    run_update_draft = any(UPDATE_DRAFT_RE.search(p) for p in cleaned)
    return docs_only, run_memcap_draft, run_compat_draft, run_recovery_draft, run_update_draft


def _load_check_ci_jobs():
    mod_path = pathlib.Path(__file__).resolve().parent / "check-ci-jobs.py"
    spec = importlib.util.spec_from_file_location("check_ci_jobs", mod_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def repo_sources_of_deps(root: pathlib.Path) -> list[pathlib.Path]:
    """Files of this repository that a third-party library is built from: those cmake/deps names, and what
    they or the patches there include from the same folders."""
    texts = [p.read_text(encoding="utf-8", errors="replace")
             for p in sorted((root / "cmake" / "deps").rglob("*")) if p.is_file()]
    named = {root / m for t in texts for m in re.findall(r'\$\{PROJECT_SOURCE_DIR\}/([^"\s;)]+)', t)}
    found = {p for p in named if p.is_file()}
    dirs = {p if p.is_dir() else p.parent for p in named}
    texts += [p.read_text(encoding="utf-8", errors="replace") for p in sorted(found)]
    while texts:
        for name in re.findall(r'#include "([^"]+)"', texts.pop()):
            for p in (d / name for d in dirs):
                if p.is_file() and p not in found:
                    found.add(p)
                    texts.append(p.read_text(encoding="utf-8", errors="replace"))
    return sorted(found)


def compute_dep_hash(root: pathlib.Path = pathlib.Path(".")) -> str:
    """Compute a 24-hex-char SHA-256 over CMake dependency & toolchain files (LF-normalized)."""
    h = hashlib.sha256()
    files = [
        root / "dependencies" / "manifest.cmake",
        root / "cmake" / "PackerDeps.cmake",
        root / "cmake" / "PackerPrebuiltDeps.cmake",
        root / "cmake" / "PackerToolchain.cmake",
    ]
    deps_dir = root / "cmake" / "deps"
    if deps_dir.is_dir():
        files.extend(sorted(p for p in deps_dir.rglob("*") if p.is_file()))
        files.extend(repo_sources_of_deps(root))
    for p in files:
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            h.update(rel.encode("utf-8"))
            h.update(b"\0")
            h.update(p.read_bytes().replace(b"\r\n", b"\n"))
            h.update(b"\0")
    return h.hexdigest()[:24]


def _git_tree_for(sha: str, repo: str = "") -> str | None:
    r = subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"{sha}^{{tree}}"],
        capture_output=True,
        text=True,
    )
    if r.returncode == 0 and r.stdout.strip():
        return r.stdout.strip()
    if repo:
        ga = subprocess.run(
            ["gh", "api", f"repos/{repo}/commits/{sha}", "--jq", ".commit.tree.sha"],
            capture_output=True,
            text=True,
        )
        if ga.returncode == 0 and ga.stdout.strip():
            return ga.stdout.strip()
    return None


def _gh_json(path: str) -> dict | list:
    out = subprocess.check_output(["gh", "api", path], text=True, encoding="utf-8")
    return json.loads(out)


def _gh_jobs(repo: str, run_id: int) -> list[dict]:
    ccj = _load_check_ci_jobs()
    out = subprocess.check_output(
        ["gh", "api", "--paginate", f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=100", "--jq", ".jobs"],
        text=True,
        encoding="utf-8",
    )
    return ccj.load_jobs_json(out)


def find_reusable_ci_run(
    head_tree: str,
    runs: list[dict],
    current_run_id: str,
    expected_jobs: list[str],
    tree_lookup,
    jobs_lookup,
    caches_present: bool,
    is_push_main: bool,
) -> tuple[bool, str]:
    """Return (skip_all, reuse_run_id)."""
    if is_push_main and not caches_present:
        return False, ""
    ccj = _load_check_ci_jobs()
    candidates = [
        r
        for r in runs
        if r.get("status") == "completed"
        and r.get("conclusion") == "success"
        and str(r.get("id")) != str(current_run_id)
    ]
    candidates.sort(key=lambda r: int(r.get("run_number") or 0), reverse=True)
    for r in candidates:
        r_sha = r.get("head_sha") or ""
        if not r_sha:
            continue
        r_tree = tree_lookup(r_sha)
        if not r_tree or r_tree != head_tree:
            continue
        rid = str(r["id"])
        jobs = jobs_lookup(rid)
        ok, _ = ccj.verify_ci_jobs(expected_jobs, jobs, rid)
        if ok:
            return True, rid
    return False, ""


def write_outputs(kv: dict[str, str]) -> None:
    for k, v in kv.items():
        print(f"{k}={v}")


def self_test() -> int:
    # 1. docs-only classification.
    assert classify_changed_files(["README.md", "docs/VERIFICATION.md", "docs/reports/a.md"]) == (True, False, False, False, False)
    assert classify_changed_files(["README.md", "src/core/version.cpp"]) == (False, False, False, False, False)
    assert classify_changed_files([]) == (False, False, False, False, False)
    assert classify_changed_files(["scripts/check-container-memcap.py"]) == (False, True, False, False, False)
    assert classify_changed_files(["scripts/check-prev-release-compat.py"]) == (False, False, True, False, False)
    assert classify_changed_files(["src/archive/format.cpp"]) == (False, False, True, False, False)
    assert classify_changed_files(["src/engine/create.cpp"]) == (False, False, False, False, False)
    assert classify_changed_files(["src/archive/recovery.cpp"]) == (False, False, True, True, False)
    for path in ("src/core/erasure_code.cpp", "src/engine/repair.cpp", "scripts/check-recovery.py"):
        assert classify_changed_files([path]) == (False, False, False, True, False), path
    for path in ("src/engine/update.cpp", "src/engine/update.hpp", "scripts/check-update.py"):
        assert classify_changed_files([path]) == (False, False, False, False, True), path

    # 2. tree-reuse matching.
    expected = ["format", "win-release", "linux-gui"]
    full_ok = [{"name": n, "status": "completed", "conclusion": "success"} for n in expected]
    skipped_ok = [
        {"name": "format", "status": "completed", "conclusion": "success"},
        {"name": "win-release", "status": "completed", "conclusion": "skipped"},
        {"name": "linux-gui", "status": "completed", "conclusion": "skipped"},
    ]
    runs = [
        {"id": 100, "run_number": 10, "status": "completed", "conclusion": "success", "head_sha": "sha_full"},
        {"id": 101, "run_number": 11, "status": "completed", "conclusion": "success", "head_sha": "sha_skip"},
        {"id": 102, "run_number": 12, "status": "completed", "conclusion": "failure", "head_sha": "sha_full"},
        {"id": 103, "run_number": 13, "status": "completed", "conclusion": "success", "head_sha": "sha_other"},
    ]
    trees = {"sha_full": "TREE_A", "sha_skip": "TREE_A", "sha_other": "TREE_B"}
    jobs_map = {"100": full_ok, "101": skipped_ok, "103": full_ok}

    ok, rid = find_reusable_ci_run(
        "TREE_A", runs, "999", expected, trees.get, jobs_map.get, True, True
    )
    assert (ok, rid) == (True, "100"), f"got {(ok, rid)}"

    # Missing main caches forces push run on main even when tree matches.
    ok2, rid2 = find_reusable_ci_run(
        "TREE_A", runs, "999", expected, trees.get, jobs_map.get, False, True
    )
    assert (ok2, rid2) == (False, ""), f"got {(ok2, rid2)}"

    # Same run ID excluded.
    ok3, rid3 = find_reusable_ci_run(
        "TREE_A", runs, "100", expected, trees.get, jobs_map.get, True, True
    )
    assert (ok3, rid3) == (False, ""), f"got {(ok3, rid3)}"

    # Different tree rejected.
    ok4, rid4 = find_reusable_ci_run(
        "TREE_C", runs, "999", expected, trees.get, jobs_map.get, True, True
    )
    assert (ok4, rid4) == (False, ""), f"got {(ok4, rid4)}"

    # 3. dep-hash determinism and format.
    dh = compute_dep_hash(pathlib.Path(__file__).resolve().parent.parent)
    assert len(dh) == 24 and re.fullmatch(r"[0-9a-f]{24}", dh), f"bad dep_hash: {dh!r}"
    assert dh == compute_dep_hash(pathlib.Path(__file__).resolve().parent.parent)

    # 4. A change to any file of src/ that a third-party library is built from changes the hash.
    repo = pathlib.Path(__file__).resolve().parent.parent
    own = [p.relative_to(repo).as_posix() for p in repo_sources_of_deps(repo)]
    assert own == ["src/codecs/zopfli_oom.c", "src/codecs/zopfli_oom.h", "src/codecs/zopfli_oom_wrap.h"], own
    with tempfile.TemporaryDirectory() as tmp:
        copy = pathlib.Path(tmp)
        shutil.copytree(repo / "cmake", copy / "cmake")
        shutil.copytree(repo / "dependencies", copy / "dependencies")
        for f in own:
            (copy / f).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(repo / f, copy / f)
        assert compute_dep_hash(copy) == dh
        for f in own:
            before = (copy / f).read_bytes()
            (copy / f).write_bytes(before + b"\n")
            assert compute_dep_hash(copy) != dh, f"{f} is not part of dep_hash"
            (copy / f).write_bytes(before)

    print("check-ci-tree-reuse self-test PASSED (8 docs-only + 4 tree-reuse + dep-hash + 3 source-file cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--mode", choices=("docs-only", "tree-reuse", "dep-hash"))
    ap.add_argument("--root", type=pathlib.Path, default=pathlib.Path("."))
    ap.add_argument("--base-sha", default="")
    ap.add_argument("--head-sha", default="HEAD")
    ap.add_argument("--repo", default="")
    ap.add_argument("--workflow", default="ci.yml")
    ap.add_argument("--current-run-id", default="")
    ap.add_argument("--dep-hash", default="")
    ap.add_argument("--is-push-main", action="store_true")
    ap.add_argument("--expected-workflow-file", type=pathlib.Path, default=None)
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or not args.mode:
            return rc

    if args.mode == "dep-hash":
        write_outputs({"dep_hash": compute_dep_hash(args.root.resolve())})
        return 0

    if args.mode == "docs-only":
        r = subprocess.run(
            ["git", "diff", "--name-only", f"{args.base_sha}...{args.head_sha}"],
            capture_output=True,
            text=True,
        )
        if r.returncode != 0:
            # Fallback to direct diff if merge-base unavailable (e.g. shallow clone).
            r = subprocess.run(
                ["git", "diff", "--name-only", args.base_sha, args.head_sha],
                capture_output=True,
                text=True,
            )
        if r.returncode != 0:
            print(f"git diff failed: {r.stderr.strip()}", file=sys.stderr)
            write_outputs({"docs_only": "false", "run_memcap_draft": "false", "run_compat_draft": "false",
                           "run_recovery_draft": "false", "run_update_draft": "false"})
            return 0
        docs_only, memcap_draft, compat_draft, recovery_draft, update_draft = classify_changed_files(r.stdout.splitlines())
        write_outputs(
            {
                "docs_only": "true" if docs_only else "false",
                "run_memcap_draft": "true" if memcap_draft else "false",
                "run_compat_draft": "true" if compat_draft else "false",
                "run_recovery_draft": "true" if recovery_draft else "false",
                "run_update_draft": "true" if update_draft else "false",
            }
        )
        return 0

    if args.mode == "tree-reuse":
        if not args.repo:
            ap.error("--repo is required for --mode tree-reuse")
        head_tree = _git_tree_for(args.head_sha, args.repo)
        if not head_tree:
            print(f"Could not resolve tree for {args.head_sha}", file=sys.stderr)
            write_outputs({"skip_all": "false", "reuse_run_id": ""})
            return 0
        caches_present = True
        if args.is_push_main and args.dep_hash:
            try:
                cdata = _gh_json(
                    f"repos/{args.repo}/actions/caches?ref=refs/heads/main&key=thirdparty-&per_page=100"
                )
                keys = {c.get("key", "") for c in cdata.get("actions_caches", [])}
                need = {
                    f"thirdparty-win-release-{args.dep_hash}",
                    f"thirdparty-linux-gcc14-{args.dep_hash}",
                    f"thirdparty-linux-tsan-{args.dep_hash}",
                }
                caches_present = need.issubset(keys)
                if not caches_present:
                    print(f"main caches missing {sorted(need - keys)}; running full CI to seed.")
            except Exception as exc:
                print(f"Warning: could not query main caches: {exc}", file=sys.stderr)
                caches_present = False
        try:
            rdata = _gh_json(
                f"repos/{args.repo}/actions/workflows/{args.workflow}/runs?status=success&per_page=30"
            )
            runs = rdata.get("workflow_runs", [])
        except Exception as exc:
            print(f"Warning: could not query workflow runs: {exc}", file=sys.stderr)
            write_outputs({"skip_all": "false", "reuse_run_id": ""})
            return 0
        ccj = _load_check_ci_jobs()
        wf_path = args.expected_workflow_file or (pathlib.Path(".github/workflows") / args.workflow)
        expected = ccj.parse_expected_ci_jobs(wf_path.read_text(encoding="utf-8"))
        skip_all, rid = find_reusable_ci_run(
            head_tree=head_tree,
            runs=runs,
            current_run_id=args.current_run_id,
            expected_jobs=expected,
            tree_lookup=lambda sha: _git_tree_for(sha, args.repo),
            jobs_lookup=lambda run_id: _gh_jobs(args.repo, int(run_id)),
            caches_present=caches_present,
            is_push_main=args.is_push_main,
        )
        write_outputs({"skip_all": "true" if skip_all else "false", "reuse_run_id": rid})
        return 0

    ap.error("--mode or --self-test is required")
    return 2


if __name__ == "__main__":
    sys.exit(main())

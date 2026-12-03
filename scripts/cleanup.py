#!/usr/bin/env python3
"""Find and delete files in the repository that can be regenerated or are junk.

Removed (everything here is rebuilt by a build, a test run, or a script):
  build trees     every directory holding a CMakeCache.txt (build/<preset>, out/...)
  packages        dist/ (scripts/package.cmake output)
  IDE state       .vs/, Testing/ (CTest), CMakeUserPresets.json, *.user
  logs            build-*.log, fuzz-run.log, *.log and *.log.out under fuzz-artifacts/
  Python caches   __pycache__/, *.pyc, *.pyo
  junk            Thumbs.db, desktop.ini, .DS_Store, *.tmp, *.temp, *.bak, *.orig, *.rej,
                  *~, *.swp, *.swo, *.dmp
  with --downloads also .deps/ (dependency archives; the next configure downloads them again)

Never removed: anything git tracks, anything inside .git, fuzz corpora and crash
reproducers (fuzz-artifacts/corpus-*, crash-*, leak-*, timeout-*, oom-*).

    python scripts/cleanup.py                 list, then ask before deleting
    python scripts/cleanup.py --dry-run       list only
    python scripts/cleanup.py --yes           delete without asking
"""
import argparse
import fnmatch
import os
import shutil
import stat
import subprocess
import sys

JUNK_FILES = ['Thumbs.db', 'desktop.ini', '.DS_Store', '*.tmp', '*.temp', '*.bak', '*.orig', '*.rej', '*~',
              '*.swp', '*.swo', '*.dmp', '*.pyc', '*.pyo', 'build-*.log', 'fuzz-run.log', 'CMakeUserPresets.json',
              '*.user']
JUNK_DIRS = ['__pycache__', 'Testing']
TOP_DIRS = ['dist', 'out', '.vs']
KEEP = ['crash-*', 'leak-*', 'timeout-*', 'oom-*', 'corpus-*']


def long_path(p):
    p = os.path.abspath(p)
    return '\\\\?\\' + p if os.name == 'nt' and not p.startswith('\\\\?\\') else p


def size_of(path):
    if os.path.isfile(path) or os.path.islink(path):
        try:
            return os.lstat(long_path(path)).st_size
        except OSError:
            return 0
    total = 0
    for dirpath, _, files in os.walk(long_path(path)):
        for f in files:
            try:
                total += os.lstat(os.path.join(dirpath, f)).st_size
            except OSError:
                pass
    return total


def tracked_files(root):
    try:
        out = subprocess.run(['git', '-C', root, 'ls-files', '-z'], capture_output=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        sys.exit('git ls-files failed: run this inside the repository with git installed')
    return {os.path.normcase(os.path.normpath(os.path.join(root, p.decode('utf-8'))))
            for p in out.split(b'\0') if p}


def find(root, downloads):
    tracked = tracked_files(root)
    tracked_dirs = set()
    for f in tracked:
        d = os.path.dirname(f)
        while len(d) > len(root) and d not in tracked_dirs:
            tracked_dirs.add(d)
            d = os.path.dirname(d)
    found = []  # (path, reason)

    def add(path, reason):
        n = os.path.normcase(os.path.normpath(path))
        if n in tracked or n in tracked_dirs:
            return False
        found.append((path, reason))
        return True

    for d in TOP_DIRS:
        p = os.path.join(root, d)
        if os.path.isdir(p):
            add(p, 'package output' if d == 'dist' else 'build output' if d == 'out' else 'IDE state')
    if downloads and os.path.isdir(os.path.join(root, '.deps')):
        add(os.path.join(root, '.deps'), 'dependency download cache')

    claimed = {os.path.normcase(p) for p, _ in found}
    for dirpath, dirs, files in os.walk(root):
        if os.path.normcase(dirpath) in claimed:
            dirs[:] = []
            continue
        dirs[:] = [d for d in dirs if d != '.git' and not any(fnmatch.fnmatch(d, k) for k in KEEP)]
        if 'CMakeCache.txt' in files and add(dirpath, 'CMake build tree'):
            dirs[:] = []
            continue
        for d in list(dirs):
            if d in JUNK_DIRS and add(os.path.join(dirpath, d), 'cache' if d == '__pycache__' else 'test output'):
                dirs.remove(d)
        in_fuzz = os.path.basename(dirpath) == 'fuzz-artifacts'
        for f in files:
            if any(fnmatch.fnmatch(f, k) for k in KEEP):
                continue
            if any(fnmatch.fnmatch(f, k) for k in JUNK_FILES):
                add(os.path.join(dirpath, f), 'log' if f.endswith('.log') else 'junk or cache')
            elif in_fuzz and (f.endswith('.log') or f.endswith('.log.out')):
                add(os.path.join(dirpath, f), 'fuzz log')
    return found


def human(n):
    for unit in ('B', 'KiB', 'MiB', 'GiB'):
        if n < 1024 or unit == 'GiB':
            return f'{n:.1f} {unit}' if unit != 'B' else f'{n} B'
        n /= 1024


def remove(path):
    def unlock(func, p, _):
        os.chmod(p, stat.S_IWRITE)
        func(p)

    lp = long_path(path)
    if os.path.isdir(lp) and not os.path.islink(lp):
        shutil.rmtree(lp, onerror=unlock)
    else:
        try:
            os.remove(lp)
        except PermissionError:
            os.chmod(lp, stat.S_IWRITE)
            os.remove(lp)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--root', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
    ap.add_argument('--dry-run', action='store_true', help='list what would be removed and stop')
    ap.add_argument('--yes', action='store_true', help='delete without asking')
    ap.add_argument('--downloads', action='store_true', help='also remove the .deps download cache')
    a = ap.parse_args()
    root = os.path.normpath(os.path.abspath(a.root))
    if not os.path.isdir(os.path.join(root, '.git')):
        sys.exit(f'{root} is not the repository root (no .git)')

    found = find(root, a.downloads)
    if not found:
        print('Nothing to remove.')
        return 0
    total = 0
    for path, reason in sorted(found):
        n = size_of(path)
        total += n
        print(f'{human(n):>12}  {reason:<26} {os.path.relpath(path, root)}')
    print(f'\n{len(found)} items, {human(total)}')
    if a.dry_run:
        return 0
    if not a.yes and input('Delete these items? [y/N] ').strip().lower() not in ('y', 'yes'):
        print('Nothing deleted.')
        return 0
    failed = 0
    for path, _ in found:
        try:
            remove(path)
        except OSError as e:
            failed += 1
            print(f'could not remove {os.path.relpath(path, root)}: {e}')
    print(f'Removed {len(found) - failed} of {len(found)} items.')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())

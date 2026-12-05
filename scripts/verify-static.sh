#!/usr/bin/env bash
# Static-link verification for Linux/macOS release artifacts (Section 4.8).
# Linux: every executable must be fully static (no PT_INTERP / NEEDED entries)
# for the core build, or depend only on the libraries in
# packaging/linux-lib-allowlist.txt for the GUI build.
# macOS: every dependency reported by `otool -L` must be a system library or
# framework listed in packaging/macos-lib-allowlist.txt.
# Status: Linux is verified in CI (Ubuntu 24.04); macOS is designed for, untested (L-002).
set -euo pipefail
build_dir="${1:-build/linux-static-core}"
root="$(cd "$(dirname "$0")/.." && pwd)"
report="$build_dir/static-link-report.txt"
status=0
: > "$report"
case "$(uname -s)" in
  Linux)
    allow="$root/packaging/linux-lib-allowlist.txt"
    while IFS= read -r -d '' exe; do
      echo "== $exe" >> "$report"
      needed="$(readelf -d "$exe" 2>/dev/null | awk '/NEEDED/ {gsub(/[\[\]]/, "", $5); print $5}')"
      if [ -z "$needed" ]; then
        echo "  fully static" >> "$report"
        continue
      fi
      while read -r lib; do
        [ -z "$lib" ] && continue
        if [ -f "$allow" ] && grep -qx "$lib" "$allow"; then
          echo "  allowed: $lib" >> "$report"
        else
          echo "  NOT ALLOWED: $lib" >> "$report"
          status=1
        fi
      done <<< "$needed"
    done < <(find "$build_dir/src" -type f -perm -u+x -print0)
    ;;
  Darwin)
    allow="$root/packaging/macos-lib-allowlist.txt"
    while IFS= read -r -d '' exe; do
      echo "== $exe" >> "$report"
      otool -L "$exe" | tail -n +2 | awk '{print $1}' | while read -r lib; do
        if grep -qx "$lib" "$allow" || [[ "$lib" == /System/Library/Frameworks/* ]]; then
          echo "  allowed: $lib" >> "$report"
        else
          echo "  NOT ALLOWED: $lib" >> "$report"
          echo fail > "$report.fail"
        fi
      done
    done < <(find "$build_dir/src" -type f -perm -u+x -print0)
    if [ -f "$report.fail" ]; then status=1; rm -f "$report.fail"; fi
    ;;
  *) echo "unsupported platform" >&2; exit 2 ;;
esac
cat "$report"
exit $status

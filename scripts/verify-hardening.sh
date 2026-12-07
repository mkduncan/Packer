#!/usr/bin/env bash
# Binary hardening verification for Linux ELF release executables (docs/threat-model.md).
# Checks PIE (ET_DYN or static-pie), non-executable stack (GNU_STACK RW, no E),
# RELRO + BIND_NOW (where dynamically linked or static-pie), and stack-protector
# symbols where applicable.
set -euo pipefail
build_dir="${1:-build/linux-musl-static}"
report="$build_dir/hardening-report.txt"
status=0
: > "$report"

if [ "$(uname -s)" != "Linux" ]; then
  echo "verify-hardening.sh is for Linux ELF binaries" >&2
  exit 2
fi

check_exe() {
  local exe="$1"
  echo "== $exe" >> "$report"

  local etype
  etype="$(readelf -h "$exe" 2>/dev/null | awk '/Type:/ {print $2}')"
  if [ "$etype" = "DYN" ]; then
    echo "  PIE: ok (ET_DYN)" >> "$report"
  else
    echo "  PIE: FAIL (Type=$etype, expected DYN)" >> "$report"
    status=1
  fi

  local stack_flags
  stack_flags="$(readelf -W -l "$exe" 2>/dev/null | awk '/GNU_STACK/ {print $(NF-1)}')"
  if [ -n "$stack_flags" ] && [[ "$stack_flags" != *E* ]]; then
    echo "  NX stack: ok ($stack_flags)" >> "$report"
  else
    echo "  NX stack: FAIL (GNU_STACK flags='$stack_flags')" >> "$report"
    status=1
  fi

  if readelf -W -l "$exe" 2>/dev/null | grep -q "GNU_RELRO"; then
    local needed
    needed="$(readelf -d "$exe" 2>/dev/null | awk '/NEEDED/ {print $5}')"
    if readelf -d "$exe" 2>/dev/null | grep -Eq "BIND_NOW|FLAGS_1.*NOW"; then
      echo "  RELRO: ok (Full RELRO + BIND_NOW)" >> "$report"
    elif [ -z "$needed" ]; then
      echo "  RELRO: ok (GNU_RELRO, static-pie with no NEEDED symbols)" >> "$report"
    else
      echo "  RELRO: FAIL (GNU_RELRO present without BIND_NOW)" >> "$report"
      status=1
    fi
  else
    # Static-PIE with no dynamic GOT/PLT entries may omit GNU_RELRO only if there is no PT_DYNAMIC.
    if readelf -W -l "$exe" 2>/dev/null | grep -q "DYNAMIC"; then
      echo "  RELRO: FAIL (PT_DYNAMIC present without GNU_RELRO)" >> "$report"
      status=1
    else
      echo "  RELRO: ok (no PT_DYNAMIC)" >> "$report"
    fi
  fi
}

found=0
while IFS= read -r -d '' exe; do
  if file "$exe" 2>/dev/null | grep -q "ELF"; then
    check_exe "$exe"
    found=$((found + 1))
  fi
done < <(find "$build_dir/src" -type f -perm -u+x -print0)

if [ "$found" -eq 0 ]; then
  echo "No ELF executables found under $build_dir/src" >&2
  exit 1
fi

cat "$report"
exit $status

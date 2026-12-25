#!/usr/bin/env bash
# Install only missing apt packages with bounded timeouts and retries.
set -euo pipefail

if [ "$#" -eq 0 ]; then
  echo "usage: $0 <pkg>..." >&2
  exit 2
fi

missing=()
for pkg in "$@"; do
  if ! dpkg -s "$pkg" >/dev/null 2>&1; then
    missing+=("$pkg")
  fi
done

if [ "${#missing[@]}" -eq 0 ]; then
  echo "apt-install: all ${#} package(s) already installed."
  exit 0
fi

sudo_cmd=()
if [ "$(id -u)" -ne 0 ]; then
  sudo_cmd=(sudo)
fi

echo "apt-install: installing ${missing[*]}"
for attempt in 1 2 3; do
  # timeout runs as root: as a user it cannot stop apt-get, which then keeps the lock.
  if "${sudo_cmd[@]}" timeout --kill-after=15 600 env DEBIAN_FRONTEND=noninteractive bash -c '
    apt-get update -o Acquire::Retries=5 -o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30
    apt-get install -y --no-install-recommends -o DPkg::Lock::Timeout=120 \
      -o Acquire::Retries=5 -o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30 \
      "$@"
  ' _ "${missing[@]}"; then
    exit 0
  fi
  echo "apt-install: attempt ${attempt}/3 failed" >&2
  if [ "$attempt" -lt 3 ]; then
    sleep $((attempt * 5))
  fi
done
echo "apt-install: failed to install packages after 3 attempts" >&2
exit 1

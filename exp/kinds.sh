#!/bin/bash
# kinds.sh <kind>...: public sample files of kinds that the corpora do not hold, each in /tmp/corpora/<kind>/data. Measured, never kept.
get() { curl -fsSL --retry 3 -A packer-experiment -o "$2" "$1" || echo "FETCH FAILED $1"; }
for k in "$@"; do K=/tmp/corpora/$k/data; mkdir -p $K; cd $K; case $k in
  photo) git clone -q --depth 1 https://github.com/ianare/exif-samples /tmp/g-exif && find /tmp/g-exif -iname '*.jpg' -exec cp --backup=numbered {} . \;
  python3 - $K 60 <<'P'
import sys, pathlib, hashlib
root, cap = pathlib.Path(sys.argv[1]), int(sys.argv[2]) << 20
fs = sorted((p for p in root.rglob('*') if p.is_file() and not p.is_symlink()), key=lambda p: hashlib.sha1(str(p.relative_to(root)).encode()).digest())
t = 0
for p in fs:
    s = p.stat().st_size
    if t + s > cap or s > cap // 3: p.unlink()
    else: t += s
P
  ;;
  apk) get https://f-droid.org/repo/org.fdroid.fdroid_1020050.apk a.apk; get https://f-droid.org/repo/de.danoeh.antennapod_3040095.apk b.apk;;
  esac; cd - >/dev/null; echo "KIND $k $(find $K -type f | wc -l) files $(du -sb $K | cut -f1) bytes"; done

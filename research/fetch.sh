#!/bin/bash
# fetch.sh <kind>...: public sample files of kinds that the corpora do not hold, each kind in /tmp/kinds/<kind>. Measured, never kept.
K=/tmp/kinds; mkdir -p $K; UA="packer-experiment"
get() { curl -fsSL --retry 3 -A "$UA" -o "$2" "$1" || echo "FETCH FAILED $1"; }
sparse() { # repo dir dest
  git clone -q --depth 1 --filter=blob:none --sparse "https://github.com/$1" "/tmp/g-$3" && git -C "/tmp/g-$3" sparse-checkout set "$2" && mkdir -p "$K/$3" && cp -r "/tmp/g-$3/$2/." "$K/$3/"; }
cap() { # keep files of a folder up to n MiB in the order of a hash of their names, so that no size is preferred
  python3 - "$1" "$2" <<'P'
import sys, pathlib, hashlib
root, cap = pathlib.Path(sys.argv[1]), int(sys.argv[2]) << 20
fs = sorted((p for p in root.rglob('*') if p.is_file() and not p.is_symlink()), key=lambda p: hashlib.sha1(str(p.relative_to(root)).encode()).digest())
t = 0
for p in fs:
    s = p.stat().st_size
    if t + s > cap or s > cap // 3: p.unlink()
    else: t += s
P
}
for k in "$@"; do mkdir -p $K/$k; cd $K/$k; case $k in
  office) sparse apache/poi test-data office; find $K/office -type f ! \( -iname '*.docx' -o -iname '*.xlsx' -o -iname '*.pptx' -o -iname '*.doc' -o -iname '*.xls' -o -iname '*.ppt' -o -iname '*.xlsm' -o -iname '*.vsdx' \) -delete; python3 - $K/office <<'P'
import sys, pathlib, zipfile
for p in pathlib.Path(sys.argv[1]).rglob('*'): # test files made to be broken or to inflate without end are no example of what people keep
    if p.is_file():
        try:
            if p.suffix.lower() in ('.docx', '.xlsx', '.pptx', '.xlsm', '.vsdx') and sum(i.file_size for i in zipfile.ZipFile(p).infolist()) > 30 << 20: p.unlink()
        except Exception: p.unlink()
P
  cap $K/office 60;;
  pdf) sparse mozilla/pdf.js test/pdfs pdf; find $K/pdf -type f ! -iname '*.pdf' -delete; cap $K/pdf 60;;
  mail) for m in 2010-January 2010-February 2010-March 2010-April 2012-May 2012-June; do get https://stat.ethz.ch/pipermail/r-help/$m.txt.gz $m.gz; done; gunzip -f *.gz;;
  sqlite) get https://github.com/jpwhite3/northwind-SQLite3/raw/main/dist/northwind.db northwind.db; get https://github.com/lerocha/chinook-database/raw/master/ChinookDatabase/DataSources/Chinook_Sqlite.sqlite chinook.sqlite;;
  sqlite2) for p in proj-data qgis-providers-common; do apt-get download $p 2>/dev/null; done; for d in *.deb; do dpkg-deb -x $d x; done; rm -f *.deb; find x -type f \( -name '*.db' -o -name '*.sqlite' \) -exec mv {} . \; ; rm -rf x; for f in /var/lib/command-not-found/commands.db; do [ -s $f ] && cp $f .; done; ls -l;;
  disk) get https://download.cirros-cloud.net/0.6.2/cirros-0.6.2-x86_64-disk.img cirros.qcow2; qemu-img convert -O raw cirros.qcow2 cirros.raw;;
  qcow) get https://download.cirros-cloud.net/0.6.2/cirros-0.6.2-x86_64-disk.img cirros.qcow2;;
  iso) get https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/alpine-virt-3.20.3-x86_64.iso alpine.iso;;
  node) npm init -y >/dev/null; npm install --ignore-scripts --no-audit --no-fund --silent typescript@5.4.5 webpack@5.91.0 eslint@8.57.0 react-scripts@5.0.1 >/dev/null 2>&1; find . -type l -delete; find . -type f | wc -l;;
  python) python3 -m pip install -q --target . --only-binary=:all: numpy==1.26.4 pandas==2.2.2 matplotlib==3.8.4 requests==2.31.0 2>&1 | tail -1; find . -type l -delete;;
  jar) for u in org/springframework/spring-core/6.1.6/spring-core-6.1.6 com/google/guava/guava/33.1.0-jre/guava-33.1.0-jre org/apache/commons/commons-lang3/3.14.0/commons-lang3-3.14.0 com/fasterxml/jackson/core/jackson-databind/2.17.0/jackson-databind-2.17.0 org/hibernate/orm/hibernate-core/6.4.4.Final/hibernate-core-6.4.4.Final io/netty/netty-common/4.1.109.Final/netty-common-4.1.109.Final org/scala-lang/scala-library/2.13.13/scala-library-2.13.13; do get https://repo1.maven.org/maven2/$u.jar $(basename $u).jar; done;;
  srczip) get https://github.com/git/git/archive/refs/tags/v2.45.0.zip git.zip; get https://github.com/redis/redis/archive/refs/tags/7.2.4.zip redis.zip; get https://github.com/django/django/archive/refs/tags/5.0.6.zip django.zip; for z in *.zip; do echo "$z $(unzip -Z1 $z | wc -l) members"; done;;
  deb) for p in vim-common git python3.12-minimal libicu74 perl-base openssl curl gdb; do apt-get download $p 2>/dev/null; done;;
  game) apt-get download openarena-data 2>/dev/null || true; for d in *.deb; do dpkg-deb -x $d x; done; rm -f *.deb; find x -type f -name '*.pk3' -exec mv {} . \; ; rm -rf x; cap $K/game 90;;
  kart) apt-get download supertuxkart-data 2>/dev/null; for d in *.deb; do dpkg-deb -x $d x; done; rm -f *.deb; find . -type l -delete; cap $K/kart 60;;
  netcdf) for f in air_temperature.nc rasm.nc ersstv5.nc basin_mask.nc; do get https://github.com/pydata/xarray-data/raw/master/$f $f; done;;
  model) get https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2/resolve/main/model.safetensors model.safetensors;;
  mesh) sparse alecjacobson/common-3d-test-models data mesh; cap $K/mesh 60;;
  video) get https://test-videos.co.uk/vids/bigbuckbunny/mp4/h264/1080/Big_Buck_Bunny_1080_10s_30MB.mp4 a.mp4; get https://test-videos.co.uk/vids/jellyfish/mkv/1080/Jellyfish_1080_10s_20MB.mkv b.mkv;;
  photo) git clone -q --depth 1 https://github.com/ianare/exif-samples /tmp/g-exif && find /tmp/g-exif -iname '*.jpg' -exec cp --backup=numbered {} . \; ; cap $K/photo 60;;
  raw) get https://raw.pixls.us/getfile.php/1031/nice/x.dng x.dng;;
  doc) sparse python/cpython Doc doc;;
  xz) get https://www.kernel.org/pub/software/scm/git/git-2.45.0.tar.xz a.tar.xz; get https://ftp.gnu.org/gnu/coreutils/coreutils-9.5.tar.xz b.tar.xz; get https://www.python.org/ftp/python/3.12.3/Python-3.12.3.tar.xz c.tar.xz;;
  apk) get https://f-droid.org/repo/org.fdroid.fdroid_1020050.apk a.apk; get https://f-droid.org/repo/de.danoeh.antennapod_3040095.apk b.apk;;
  esac; cd /; echo "KIND $k $(find $K/$k -type f | wc -l) files $(du -sb $K/$k | cut -f1) bytes"; done

#!/bin/bash
# The LZMA encoder of 7-Zip with its match finder on one thread and on a second one: the same bytes? how much faster?
Z=$PWD/stage/baselines/7zz; mkdir -p /tmp/mt; cd /tmp/mt
cat /tmp/art/out-large/blocks-binaries/*executable > exe; cp /tmp/art/out-small/blocks-sources/0013* text; cp /tmp/art/out-small/blocks-sources/0009* bin; cp /tmp/art/out-small/blocks-tables/0001* tables
for f in exe text bin tables; do for r in 1 2 3; do for t in 1 2; do rm -f $f-$t.7z
  /usr/bin/time -f "%e %U" -o tm $Z a -t7z -mx9 -m0=LZMA2:d=128m:fb=273:c=2g -mmt$t $f-$t.7z $f > /dev/null; echo "$f $t $(cat tm) $(stat -c %s $f-$t.7z) $(tail -c +33 $f-$t.7z | head -c $(( $(stat -c %s $f-$t.7z) - 300 )) | sha256sum | cut -c1-12)" >> all; done; done; done
sort -k1,1 -k2,2n -k3,3n all | awk '{k=$1" "$2; a[k]=a[k]" "$3; s[k]=$5; h[k]=$6; u[k]=$4} END {for (k in a) print "ROW lzma-mt " k " threads: wall" a[k] " s, cpu " u[k] ", " s[k] " B " h[k]}' | sort

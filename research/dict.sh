#!/bin/bash
# dict.sh: what a dictionary for words in front of the other codecs is worth (kanzi's own TEXT and UTF transforms, without its entropy coder).
B=$PWD/stage/baselines; mkdir -p /tmp/work; cd /tmp/work
one() { # name glob
  cat $2 > in; for t in NONE TEXT TEXT+UTF; do
    if [ $t = NONE ]; then cp in t; else $B/kanzi -c -f -i in -o t -b 256m -j 1 -t $t -e NONE >/dev/null; $B/kanzi -d -f -i t -o back -j 1 >/dev/null; cmp in back || echo "NOT EQUAL $1 $t"; fi
    rm -f o.7z o2.7z o.bsc; $B/bsc e t o.bsc -b1000 -e1 >/dev/null; $B/7zz a -t7z -mx9 -m0=PPMd:o=16:mem=256m o.7z t >/dev/null; $B/7zz a -t7z -mx9 -m0=PPMd:o=8:mem=256m o2.7z t >/dev/null
    c=$(/tmp/cm e t 1,2,3,4,5,6,w,ww,www,i,s24,s13,n,st,ord,mm8,lr60 | awk '{print $3}')
    echo "ROW dict $1 $t: $(stat -c %s in) -> $(stat -c %s t); bsc $(stat -c %s o.bsc) ppmd8 $(stat -c %s o2.7z) ppmd16 $(stat -c %s o.7z) cm $c"
  done; }
S=/tmp/art/out-small/blocks-; L=/tmp/art/out-large/blocks-
one public-text "${S}public-text/0001*"; one sources-text "${S}sources/0013*"; one mixed-text "${S}mixed/0011*"; one logs "${S}logs/0000*"; one silesia-text "${L}silesia/0023*"; one enwik8 "${L}enwik8/*text"

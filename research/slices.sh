#!/bin/bash
# slices.sh: the mixer on slices that are read back side by side: what the slices cost, and how long four of them take.
A=1,2,3,4,5,6,8,w,ww,c,u,a,p,l,ord,lr40,mm8; C=1,2,3,4,5,6,w,ww,www,i,s24,s13,n,st,ord,mm8,lr60; S=/tmp/art/out-small/blocks-; L=/tmp/art/out-large/blocks-
one() { # name glob contexts
  for mb in 8 16 32; do rm -rf /tmp/sl; mkdir -p /tmp/sl; cat $2 | split -b ${mb}M - /tmp/sl/p; t0=$(date +%s.%N)
    ls /tmp/sl/p* | xargs -P 4 -I{} /tmp/cm t {} $3 > /tmp/sl.txt; t1=$(date +%s.%N)
    echo "ROW slices $1 $mb MiB: $(awk '{n+=$1; s+=$3; e+=$7; d+=$10; if ($12!="equal") b++} END {printf "%d -> %d  enc %.1f s dec %.1f s in all, %d not equal", n, s, e, d, b}' /tmp/sl.txt), both ways in $(echo "$t1 - $t0" | bc) s on 4 threads"; done; }
one sources-text "${S}sources/0013*" $C; one logs "${S}logs/0000*" $A; one tables "${S}tables/0001*" $A; one mixed-exe "${S}mixed/0010*" $C; one enwik8 "${L}enwik8/*text" $C

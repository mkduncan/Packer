#!/bin/bash
# diag.sh <heap|fe|grow|max>: where memory and time go
set -u
D() { d=/tmp/corpora/$1/data; [ -d $d ] || d=/tmp/corpora/$1; echo $d; }
P=$PWD/build/linux-static-core/src/packer
N() { ls $1 | grep -v manifest.json; }
case $1 in
heap) sudo apt-get install -y -qq heaptrack >/dev/null 2>&1
  for c in gif-docs base64-text docs-office jar; do cd $(D $c); rm -f /tmp/a; heaptrack -o /tmp/h-$c $P create /tmp/a $(N .) --profile Balanced --deterministic --no-security --no-verify --threads 4 >/dev/null 2>&1
    echo "== $c"; ls /tmp/h-$c*; heaptrack_print -f /tmp/h-$c* -p 1 -a 0 -T 0 -l 0 -n 12 -s 3 2>/dev/null | grep -v "^$" | cut -c1-190 | head -260; cd - >/dev/null; done;;
fe) sudo apt-get install -y -qq strace >/dev/null 2>&1; cd $(D enwik8)
  for v in "4 12" "4 11" "4 10" "4 9" "2 12" "8 12" "16 12" "8 11" "16 11"; do set -- $v; rm -f /tmp/a; $P create /tmp/a $(N .) --profile "Fast Extraction" --deterministic --no-security --no-verify --set solid.block_mib=$1 --set codecs.zstd.level=$2 >/dev/null 2>&1; s=$(stat -c %s /tmp/a)
    for t in 1 4; do for i in 1 2 3 4 5 6 7; do rm -rf /tmp/x; /usr/bin/time -f "%e %U %S %M" -o /tmp/t $P extract /tmp/a --output /tmp/x --threads $t >/dev/null 2>&1; cat /tmp/t; done | sort -n | sed -n 4p | sed "s/^/FE block $1 level $2 size $s threads $t: /"; done; done
  rm -f /tmp/a; $P create /tmp/a $(N .) --profile "Fast Extraction" --deterministic --no-security --no-verify >/dev/null 2>&1; rm -rf /tmp/x; strace -f -r -e trace=mmap,munmap,madvise,mprotect,futex,write,pwrite64,pread64,clone3,ftruncate,fallocate -o /tmp/s.txt $P extract /tmp/a --output /tmp/x --threads 4 >/dev/null 2>&1; awk '{split($3,a,"("); n[$1" "a[1]]++} END {for (k in n) print n[k], k}' /tmp/s.txt | sort -rn | head -40; sed -n 60,260p /tmp/s.txt | cut -c1-150;;
grow) for c in binaries base64-text gif-docs two-releases two-releases-large silesia office sources mail tables game-data; do for p in Balanced Maximum; do [ -d /tmp/corpora/$c ] || continue; cd $(D $c); rm -f /tmp/a; $P create /tmp/a $(N .) --profile $p --deterministic --no-security --no-verify 2>&1 | grep GROW | sed "s/^/$c $p /"; echo "$c $p $(stat -c %s /tmp/a)"; cd - >/dev/null; done; done;;
part) for c in binaries base64-text game-data mail silesia; do for p in Balanced Maximum; do for g in 2 0.2 0.16 0.125; do [ $c$p$g != silesiaMaximum0.2 ] || continue; cd $(D $c); rm -f /tmp/a; GROW_PART=$g $P create /tmp/a $(N .) --profile $p --deterministic --no-security --no-verify --json > /tmp/j 2>/tmp/e; [ $g = 0.125 ] && grep GROW /tmp/e | sed "s/^/$c $p /"; echo "PART $c $p $g $(stat -c %s /tmp/a)"; python3 -c "
import json
for d in json.load(open('/tmp/j'))['decisions']:
    if d['raw_size'] > 20<<20: print('DEC $c $p $g', d['block'], d['lane'], d['raw_size']>>20, d['stored_cost'], str(d['chosen'])[:110])
"; cd - >/dev/null; done; done; done;;
mem) ls stage; S=$PWD/stage; for c in gif-docs base64-text docs-office jar office photo mixed sources; do cd $(D $c); for i in 1 2 3; do for b in i3 new here; do e=$S/packer-$b; [ $b = here ] && e=$P; rm -f /tmp/a; /usr/bin/time -f "%e %M" -o /tmp/t $e create /tmp/a $(N .) --profile Balanced --deterministic --no-security --no-verify --threads 4 >/dev/null 2>&1; echo "MEM $c $b $i $(cat /tmp/t) $(stat -c %s /tmp/a)"; done; done; cd - >/dev/null; done;;
max) cd $(D docs-office); for b in i3 new nogrow; do for i in 1 2; do rm -f /tmp/a; $OLDPWD/stage/packer-$b create /tmp/a $(N .) --profile Maximum --deterministic --no-security --no-verify --threads 4 --json > /tmp/j-$b 2>/dev/null; python3 -c "
import json,sys
j=json.load(open('/tmp/j-$b'))
def show(x,p=''):
    for k,v in x.items():
        if isinstance(v,dict): show(v,p+k+'.')
        elif isinstance(v,(int,float)) and ('sec' in k or 'sec' in p or 'time' in p): print('$b',p+k,v)
show(j)
for d in j['decisions']: print('$b',d['block'],d['lane'],d['raw_size'],d['stored_cost'],d['chosen'])
" | head -60; done; done;;
esac

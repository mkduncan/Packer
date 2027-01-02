#!/bin/bash
# kz3.sh <kanzi> <file>: chains with LZP for text and for numbers.
K=$1; f=$2; n=$(basename "$f"); O=$(mktemp); R=$(mktemp)
one() { "$K" -c -i "$f" -o "$O" -f -v 0 -j 1 -b $B "${@:2}" >/dev/null 2>"$R" && echo "K $n $1 $(stat -c %s "$O")" || echo "K $n $1 FAIL $(head -c 200 "$R")"; }
case $n in text*|source*|utf16*|tab*) C="TEXT+UTF+PACK LZP+TEXT+UTF TEXT+UTF+LZP TEXT+UTF+PACK+LZP LZP+TEXT+UTF+PACK LZP PACK";; dna*) C="DNA DNA+LZP DNA+PACK DNA+PACK+LZP LZP";; *) C="MM MM+LZP MM+RLT MM+RLT+LZP LZP LZP+MM";; esac
for l in 1 2 3 4 5 6 7; do
  case $l in 6) B=8m;; 7) B=16m;; *) B=4m;; esac
  one $l:level -l $l
  case $l in 1) t=LZX e=NONE;; 2) t=LZ e=HUFFMAN;; 3) t=LZX e=HUFFMAN;; 4) t=ROLZ e=NONE;; 5) t=BWT+RANK+ZRLT e=ANS0;; 6) t=BWT+SRT+ZRLT e=FPAQ;; 7) t=BWT+LZP e=CM;; esac
  for p in $C; do one $l:$p+tail -t $p+$t -e $e; done
  [ $l = 7 ] && for p in $C; do one 7:$p+BWT -t $p+BWT -e CM; done
done
exit 0

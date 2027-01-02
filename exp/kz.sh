#!/bin/bash
# kz.sh <kanzi> <file>: sizes for each level with its own chain and with others. One output file, written again each time.
K=$1; f=$2; n=$(basename "$f"); O=$(mktemp); R=$(mktemp)
one() { "$K" -c -i "$f" -o "$O" -f -v 0 -j 1 -b $B "${@:2}" >/dev/null 2>"$R" && echo "K $n $1 $(stat -c %s "$O")" || echo "K $n $1 FAIL $(head -c 200 "$R")"; }
for l in 1 2 3 4 5 6 7; do
  case $l in 6) B=8m;; 7) B=16m;; *) B=4m;; esac
  one $l:level -l $l
  case $l in 1) t=LZX e=NONE;; 2) t=LZ e=HUFFMAN;; 3) t=LZX e=HUFFMAN;; 4) t=ROLZ e=NONE;; 5) t=BWT+RANK+ZRLT e=ANS0;; 6) t=BWT+SRT+ZRLT e=FPAQ;; 7) t=BWT+LZP e=CM;; esac
  for p in "" TEXT UTF EXE MM DNA PACK RLT LZP TEXT+RLT EXE+RLT TEXT+UTF+PACK UTF+PACK DNA+PACK MM+RLT EXE+MM PACK+RLT; do
    one $l:${p:-none}+tail -t ${p:+$p+}$t -e $e; done
  [ $l = 7 ] && for p in "" TEXT EXE MM DNA PACK RLT TEXT+RLT EXE+RLT LZP; do one 7:${p:-none}+BWT -t ${p:+$p+}BWT -e CM; done
done
exit 0

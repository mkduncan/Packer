#!/bin/bash
# Does the second block of a lane repeat the first? The size of a fast zstd of it, alone and with the first block in view.
Z=$PWD/stage/baselines/zstd; L=/tmp/art/out-large
t() { a=$2; b=$3; s=$(date +%s.%N); n=$($Z -q -3 --long=27 -c $b | wc -c); m=$(date +%s.%N); w=$($Z -q -3 --long=28 --patch-from=$a -c $b | wc -c); e=$(date +%s.%N)
  echo "ROW merge $1: alone $n, after the first block $w ($(python3 -c "print(round(($w/$n-1)*100,1))")%), $(python3 -c "print(round($m-$s,2), round($e-$m,2))") s"; }
t binaries $L/blocks-binaries/0000* $L/blocks-binaries/0002*
t enwik8 $L/blocks-enwik8/0000* $L/blocks-enwik8/0001*
t silesia-text $L/blocks-silesia/0023* $L/blocks-silesia/0028*
t silesia-binary $L/blocks-silesia/0022* $L/blocks-silesia/0024*

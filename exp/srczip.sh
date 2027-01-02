#!/bin/bash
# The source ZIPs of three large projects, in /tmp/corpora/srczip.
K=/tmp/corpora/srczip; mkdir -p $K; cd $K
get() { curl -fsSL --retry 5 -A packer-experiment -o "$2" "$1" || echo "FETCH FAILED $1"; }
get https://github.com/git/git/archive/refs/tags/v2.45.0.zip git.zip
get https://github.com/redis/redis/archive/refs/tags/7.2.4.zip redis.zip
get https://github.com/django/django/archive/refs/tags/5.0.6.zip django.zip
for z in *.zip; do echo "$z $(unzip -Z1 $z | wc -l) members $(stat -c %s $z) bytes $(sha256sum $z | cut -c1-16)"; done

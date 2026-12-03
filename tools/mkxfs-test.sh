#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-03
# SPDX-License-Identifier: MIT
#
# Populate disposable fixtures using a V4-capable mkfs.xfs.
set -eu

out=$1
mkfs=${MKFS_XFS:-mkfs.xfs}
mkdir -p "$out"
out=$(cd "$out" && pwd)

printf 'Belka XFS V4\n' > "$out/payload"
{
        printf '%s\n' none '0 0' 'd--755 0 0'
        printf '%s\n' 'small d--755 0 0' "hello ---644 0 0 $out/payload" \
            'local l--777 0 0 hello'
        printf 'remote l--777 0 0 %0200d\n' 0
        printf '%s\n' '$'
        for shape in 'block 25' 'leaf 160' 'node 1200'; do
                set -- $shape
                printf '%s d--755 0 0\n' "$1"
                i=0
                while [ "$i" -lt "$2" ]; do
                        printf 'entry-%04d-with-a-long-name ---644 0 0 %s/payload\n' \
                            "$i" "$out"
                        i=$((i + 1))
                done
                printf '%s\n' '$'
        done
        printf '%s\n' '$'
} > "$out/prototype"

for name in v4 v5 v4-4k; do
        truncate -s 0 "$out/$name.img"
        truncate -s 400M "$out/$name.img"
done
"$mkfs" -q -f -m crc=0 -i sparse=0 -n ftype=1 \
    -p "$out/prototype" "$out/v4.img"
"$mkfs" -q -f -m crc=1 "$out/v5.img"
"$mkfs" -q -f -m crc=0 -i sparse=0 -n ftype=0,size=16k -s size=4096 \
    -p "$out/prototype" "$out/v4-4k.img"

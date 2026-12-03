#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-03
# SPDX-License-Identifier: MIT
set -eu

check=$1
fixture=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

for kind in clean dirty wrap crc sequence; do
        "$fixture" "$tmp/$kind.img" "$kind"
done

test "$("$check" "$tmp/clean.img")" = "clean: head=1:2"
"$check" "$tmp/dirty.img" > "$tmp/out"
grep -Fx 'dirty: tail=1:0 head=1:4' "$tmp/out"
grep -Fx 'committed=1 incomplete=1 buffers=1 inodes=0' "$tmp/out"
"$check" "$tmp/wrap.img" > "$tmp/out"
grep -Fx 'dirty: tail=1:31 head=2:3' "$tmp/out"
grep -Fx 'committed=1 incomplete=1 buffers=1 inodes=0' "$tmp/out"
if "$check" "$tmp/crc.img" > "$tmp/out" 2> "$tmp/err"; then
        echo 'bad CRC accepted' >&2
        exit 1
fi
grep -F 'invalid cycle stamp or checksum at log block 2' "$tmp/err"
if "$check" "$tmp/sequence.img" > "$tmp/out" 2> "$tmp/err"; then
        echo 'bad sequence accepted' >&2
        exit 1
fi
grep -F 'missing continuation' "$tmp/err"

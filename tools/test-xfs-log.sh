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

# Replaying the split buffer replaces exactly one 128-byte chunk.
cp "$tmp/dirty.img" "$tmp/expected.img"
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512)) conv=notrunc status=none
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 64)) conv=notrunc status=none
"$check" --replay "$tmp/replayed.img" "$tmp/dirty.img" > "$tmp/out"
grep -Fx 'replay: applied=1 suppressed=0' "$tmp/out"
cmp "$tmp/expected.img" "$tmp/replayed.img"

cp "$tmp/wrap.img" "$tmp/expected.img"
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512)) conv=notrunc status=none
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 64)) conv=notrunc status=none
"$check" --replay "$tmp/wrapped.img" "$tmp/wrap.img" > "$tmp/out"
cmp "$tmp/expected.img" "$tmp/wrapped.img"

"$fixture" "$tmp/scatter.img" scatter
cp "$tmp/scatter.img" "$tmp/expected.img"
printf '%0128d' 0 | tr '0' A |
        dd of="$tmp/expected.img" bs=1 seek=$((48 * 512)) conv=notrunc status=none
printf '%0128d' 0 | tr '0' B |
        dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 256)) conv=notrunc status=none
"$check" --replay "$tmp/scatter-replayed.img" "$tmp/scatter.img" > "$tmp/out"
cmp "$tmp/expected.img" "$tmp/scatter-replayed.img"

"$fixture" "$tmp/cancel.img" cancel
cp "$tmp/cancel.img" "$tmp/expected.img"
printf '%0128d' 0 | tr '0' R |
        dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 128)) conv=notrunc status=none
"$check" --replay "$tmp/cancel-replayed.img" "$tmp/cancel.img" > "$tmp/out"
grep -Fx 'replay: applied=1 suppressed=2' "$tmp/out"
cmp "$tmp/expected.img" "$tmp/cancel-replayed.img"

for kind in bitmap target unsupported crc sequence; do
        case $kind in
        bitmap) pattern='buffer data spans a bitmap gap' ;;
        target) pattern='invalid buffer destination' ;;
        unsupported) pattern='unsupported replay item' ;;
        crc) pattern='invalid cycle stamp or checksum' ;;
        sequence) pattern='missing continuation' ;;
        esac
        "$fixture" "$tmp/$kind.img" "$kind"
        if "$check" --replay "$tmp/rejected.img" "$tmp/$kind.img" > "$tmp/out" 2> "$tmp/err"; then
                echo "replay accepted $kind" >&2
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done

# A caller cannot use the original image as the output.
"$fixture" "$tmp/original.img" dirty
if "$check" --replay "$tmp/dirty.img" "$tmp/dirty.img" > "$tmp/out" 2> "$tmp/err"; then
        echo 'replay overwrote the source image' >&2
        exit 1
fi
cmp "$tmp/original.img" "$tmp/dirty.img"

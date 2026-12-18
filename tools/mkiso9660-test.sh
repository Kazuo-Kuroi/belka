#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-17
# SPDX-License-Identifier: MIT

set -eu
out=$1
test_prog=$2
xorriso=${XORRISO:-xorriso}
fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
mkdir -p "$out" "$fixture/rr/a/b/c/d/e/f/g/h/i/j" "$fixture/rr/many" "$fixture/plain"
rr=$fixture/rr

dd if=/dev/zero of="$rr/Mixed Case.txt" bs=4096 count=2 status=none
printf X >> "$rr/Mixed Case.txt"
TZ=UTC touch -t 202311142213.20 "$rr/Mixed Case.txt"
chmod 4640 "$rr/Mixed Case.txt"
ln "$rr/Mixed Case.txt" "$rr/Hard Link.txt"
ln -s "Mixed Case.txt" "$rr/relative"
ln -s /absolute/path "$rr/absolute"
longdir=$(printf '%0245d' 0 | tr 0 n)
longfile=$(printf '%0245d' 0 | tr 0 m)
mkdir "$rr/$longdir"
printf 'long name\n' > "$rr/$longdir/$longfile"
ln -s "$longdir/$longfile" "$rr/longlink"
printf 'deep leaf\n' > "$rr/a/b/c/d/e/f/g/h/i/j/leaf"
for i in $(seq 1 96); do
        : > "$rr/many/entry-$i-with-a-long-name"
done
cp "$test_prog" "$rr/isotest"

printf 'plain ISO\n' > "$fixture/plain/PLAIN.TXT"
"$xorriso" -as mkisofs --norock -o "$out/plain.iso" "$fixture/plain"
TZ=UTC "$xorriso" -as mkisofs -R --hardlinks -uid 123 -gid 234 \
    -rr_reloc_dir RR_MOVED -o "$out/rock.iso" "$rr"
cp "$out/rock.iso" "$out/rock-4k.iso"
size=$(wc -c < "$out/rock-4k.iso")
truncate -s "$(((size + 4095) / 4096 * 4096))" "$out/rock-4k.iso"
cp "$out/plain.iso" "$out/bad.iso"
# Flip one byte of the PVD volume size's big-endian half.
printf '\377' | dd of="$out/bad.iso" bs=1 seek=$((16 * 2048 + 84)) \
    conv=notrunc status=none

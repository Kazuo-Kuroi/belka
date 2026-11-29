#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-29
# SPDX-License-Identifier: MIT
#
# Build a live USB disk image: a GUID partition table with an EFI system
# partition (FAT32, 64 MB: Limine, its configuration and the kernel,
# made by mkesp) and the root image after it as partition 2. Limine
# boots the kernel with root=ud0p2, the stick's own root partition, so
# the stick must be the only USB disk at boot. Write it to a stick with
# dd; nothing else on the stick survives.
#
# usage: mklive.sh mkesp mkgpt kernel limine-dir root.img cmdline out.img
#

set -eu

if [ $# -ne 7 ]; then
        echo "usage: $0 mkesp mkgpt kernel limine-dir root.img cmdline" \
            "out.img" >&2
        exit 1
fi
mkesp=$1
mkgpt=$2
kernel=$3
limine=$4
rootimg=$5
cmdline=$6
out=$7

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

{
        echo "timeout: 3"
        echo
        echo "/Belka"
        echo "    protocol: limine"
        echo "    path: boot():/boot/belka"
        echo "    cmdline: $cmdline"
} > "$tmp/limine.conf"

# Sectors of 512 bytes: the ESP at 1 MB, the root after it, then the
# backup table's 33 sectors, rounded up to a whole MB.
esp_mb=64
esp_start=2048
esp_end=$((esp_start + esp_mb * 2048 - 1))
root_start=$((esp_end + 1))
root_bytes=$(wc -c < "$rootimg")
root_secs=$(((root_bytes + 511) / 512))
root_end=$((root_start + root_secs - 1))
total=$(((root_end + 1 + 33 + 2047) / 2048 * 2048))

"$mkesp" -h $esp_start "$tmp/esp.img" $esp_mb \
    EFI/BOOT/BOOTX64.EFI="$limine/BOOTX64.EFI" \
    boot/belka="$kernel" \
    boot/limine/limine.conf="$tmp/limine.conf"

rm -f "$out"
dd if=/dev/zero of="$out" bs=512 count=0 seek=$total 2>/dev/null
dd if="$tmp/esp.img" of="$out" bs=512 seek=$esp_start conv=notrunc \
    2>/dev/null
dd if="$rootimg" of="$out" bs=1048576 seek=$((root_start / 2048)) \
    conv=notrunc,sparse 2>/dev/null
"$mkgpt" "$out" $esp_start,$esp_end,efi,ESP \
    $root_start,$root_end,linux,belka-root
echo "$out: $((total / 2048)) MB; root=ud0p2"

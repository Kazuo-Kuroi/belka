#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# An upgrade with sysinstall, on a disk that boots by UEFI as an
# installed system does, a live image (tools/mklive.sh) on a USB disk;
# the next release is on a second disk. Both are made here from the same
# programs, the next one changed by usr/tests/sysinstall-next.sh.
#
# usage: sysinstall-test.sh dir root.img sysdir libdir kernel limine-dir
#     mkesp mkgpt condrive log qemu-command...
#

set -eu

dir=$1
root=$2
sys=$3
lib=$4
kernel=$5
limine=$6
mkesp=$7
mkgpt=$8
condrive=$9
shift 9
log=$1
shift

rm -rf "$dir/disk"
mkdir -p "$dir/disk/release"
build=$(date -u +%Y%m%d%H%M%S)
ZSTD_LEVEL=3 BELKA_BUILD=$build sh tools/mkroot.sh -r ud0p2 \
    -R "$dir/disk/release" -e usr/tests/sysinstall-next.sh "$dir/next.img" \
    "$sys" "$lib"
rm -f "$dir/next.img" "$dir/disk.img"
echo "$build" > "$dir/disk/build"
cp usr/tests/sysinstall-boot.sh "$dir/disk/"
"${MKE2FS:-/sbin/mke2fs}" -q -F -t ext2 -b 4096 -L release \
    -d "$dir/disk" "$dir/disk.img" 512M
sh tools/mklive.sh "$mkesp" "$mkgpt" "$kernel" "$limine" "$root" \
    "root=ud0p2 debugexit" "$dir/system.img"

QEMU_TIMEOUT=${QEMU_TIMEOUT:-1500} \
    sh tools/console-test.sh "$condrive" usr/tests/sysinstall.script "$log" \
    "$@" \
    -drive "file=$dir/disk.img,if=none,id=release,format=raw,readonly=on" \
    -device virtio-blk-pci,drive=release,disable-legacy=on \
    -device qemu-xhci,id=xhci \
    -drive "file=$dir/system.img,if=none,id=system,format=raw" \
    -device usb-storage,bus=xhci.0,drive=system,bootindex=1

#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# An upgrade with sysinstall, on a disk that boots by UEFI as an
# installed system does, a live image (tools/mklive.sh) on a USB disk;
# the next release is on a second disk. Both are made here from the same
# programs, the next one changed by usr/tests/sysinstall-next.sh. A
# third disk, with an empty EFI system partition and an empty XFS, gets
# a new root from the next release (sysinstall -n), which then boots by
# itself, the release disk beside it so that it is vd1 again.
#
# usage: sysinstall-test.sh dir root.img sysdir libdir kernel limine-dir
#     mkesp mkgpt condrive mkfs-xfs log qemu-command...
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
mkfs=$1
log=$2
shift 2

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

# The new root's disk: a 64 MB ESP at 1 MB, with nothing to boot, and a
# GB of XFS after it.
echo "sysinstall -n puts Belka here" > "$dir/readme"
"$mkesp" -h 2048 "$dir/esp.img" 64 README="$dir/readme"
rm -f "$dir/xfs.img" "$dir/target.img"
"$mkfs" -m 1024 "$dir/xfs.img"
dd if=/dev/zero of="$dir/target.img" bs=1048576 count=0 seek=1090 2>/dev/null
dd if="$dir/esp.img" of="$dir/target.img" bs=1048576 seek=1 conv=notrunc \
    2>/dev/null
dd if="$dir/xfs.img" of="$dir/target.img" bs=1048576 seek=65 \
    conv=notrunc,sparse 2>/dev/null
"$mkgpt" "$dir/target.img" 2048,133119,efi,ESP 133120,2230271,linux,root
rm -f "$dir/esp.img" "$dir/xfs.img"

QEMU_TIMEOUT=${QEMU_TIMEOUT:-1500} \
    sh tools/console-test.sh "$condrive" usr/tests/sysinstall.script "$log" \
    "$@" \
    -drive "file=$dir/disk.img,if=none,id=release,format=raw,readonly=on" \
    -device virtio-blk-pci,drive=release,disable-legacy=on \
    -drive "file=$dir/target.img,if=none,id=target,format=raw" \
    -device virtio-blk-pci,drive=target,disable-legacy=on \
    -device qemu-xhci,id=xhci \
    -drive "file=$dir/system.img,if=none,id=system,format=raw" \
    -device usb-storage,bus=xhci.0,drive=system,bootindex=1

QEMU_TIMEOUT=${QEMU_TIMEOUT_NEW:-300} \
    sh tools/console-test.sh "$condrive" usr/tests/sysinstall-new.script \
    "${log%.log}-new.log" "$@" \
    -drive "file=$dir/disk.img,if=none,id=release,format=raw,readonly=on" \
    -device virtio-blk-pci,drive=release,disable-legacy=on \
    -drive "file=$dir/target.img,if=none,id=target,format=raw" \
    -device virtio-blk-pci,drive=target,disable-legacy=on,bootindex=1

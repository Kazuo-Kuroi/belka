#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-08
# SPDX-License-Identifier: MIT

# Populate a fresh native image through Belka from a root staging image.
set -eu

out=$1
device=$2
sys=$3
lib=$4
mkfs=$5
check=$6
condrive=$7
shift 7

work=$(mktemp -d "$(dirname "$out")/.xfs-root.XXXXXX")
trap 'rm -rf "$work"' EXIT

if [ "$device" != vd0 ]; then
        sh tools/mkroot.sh -I -r "$device" "$work/seed.img" "$sys" "$lib"
else
        sh tools/mkroot.sh -I "$work/seed.img" "$sys" "$lib"
fi
bytes=$(stat -c %s "$work/seed.img")
mib=$(((bytes + 4194303) / 4194304 * 4))
"$mkfs" -m "$mib" "$work/native.img"

# The target is private to this run. Defer host flushes until copying
# and validation finish, then sync the image before publishing it.
QEMU_TIMEOUT=${XFS_ROOT_TIMEOUT:-1200} \
    sh tools/console-test.sh "$condrive" tools/xfs-root-install.script "$out.seed.log" \
    "$@" -drive "file=$work/seed.img,if=none,id=seed,format=raw,readonly=on" \
    -device virtio-blk-pci,drive=seed,disable-legacy=on \
    -drive "file=$work/native.img,if=none,id=root,format=raw,cache=unsafe" \
    -device virtio-blk-pci,drive=root,disable-legacy=on
"$check" --native "$work/native.img"
sync "$work/native.img"
mv "$work/native.img" "$out"

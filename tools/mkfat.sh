#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-29
# SPDX-License-Identifier: MIT
#
# Build fresh, empty FAT test images with mkfs.fat, one of each type,
# with clusters smaller than, equal to and larger than a page:
#
#   fat12   2 MB, FAT12, 1 KB clusters
#   fat16   16 MB, FAT16, 512-byte clusters
#   fat32   600 MB (sparse), FAT32, 8 KB clusters
#
# and a copy of Limine's EFI image (FAT12, written by mtools), which
# the self-tests only read.
#
# usage: mkfat.sh dir limine-uefi-cd.bin
#

set -eu

if [ $# -ne 2 ]; then
        echo "usage: $0 dir limine-uefi-cd.bin" >&2
        exit 1
fi
dir=$1
MKFS_FAT=${MKFS_FAT:-/sbin/mkfs.fat}

mk() {
        rm -f "$1"
        "$MKFS_FAT" -C -i 12345678 -n BELKATEST "$@" >/dev/null
}

mk "$dir/test-fat12.img" -F 12 -s 2 2048
mk "$dir/test-fat16.img" -F 16 -s 1 16384
mk "$dir/test-fat32.img" -F 32 -s 16 614400
cp "$2" "$dir/test-fat-limine.img"

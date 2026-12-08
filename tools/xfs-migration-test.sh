#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-08
# SPDX-License-Identifier: MIT

# Exercise filesystem-aware migration in both directions on disposable images.
set -eu
LC_ALL=C
export LC_ALL

condrive=$1
base=$2
mkfs_native=$3
check=$4
shift 4

out=$(mktemp -d "$base/run.XXXXXX")
printf 'XFS migration fixtures and serial logs in %s\n' "$out"
for sector in 512 4096; do
        stock=$out/stock-$sector.img
        native=$out/native-$sector.img
        truncate -s 320M "$stock"
        "$MKFS_XFS" -q -f -m crc=0 -i sparse=0 -d agcount=4 \
            -n ftype=1,size=4096 -s "size=$sector" "$stock"
        "$mkfs_native" -s "$sector" "$native"
        sh tools/console-test.sh "$condrive" usr/tests/xfs-migration.script \
            "$out/serial-$sector.log" "$@" \
            -device nvme,serial=xfs-migrate,id=xfs-migrate \
            -drive "file=$stock,if=none,id=stock,format=raw" \
            -device "nvme-ns,bus=xfs-migrate,drive=stock,nsid=1,logical_block_size=$sector,physical_block_size=$sector" \
            -drive "file=$native,if=none,id=native,format=raw" \
            -device "nvme-ns,bus=xfs-migrate,drive=native,nsid=2,logical_block_size=$sector,physical_block_size=$sector"
        "$check" --native "$native"
        "$XFS_REPAIR" -n -f "$stock"

        # Stock recovery must also refuse a native image with no primary.
        cp --sparse=always "$native" "$out/native-$sector-no-primary.img"
        dd if=/dev/zero of="$out/native-$sector-no-primary.img" bs=4 count=1 \
            conv=notrunc status=none
        for image in "$native" "$out/native-$sector-no-primary.img"; do
                if "$XFS_REPAIR" -n -f "$image" > "$image.stock-repair" 2>&1; then
                        printf 'stock xfs_repair accepted %s\n' "$image" >&2
                        exit 1
                fi
                grep -o 'could not find valid secondary superblock' "$image.stock-repair"
        done
done

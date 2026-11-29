#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-29
# SPDX-License-Identifier: MIT
#
# After a test boot, check each FAT image with fsck.fat: it must be
# consistent, and must list the files the kernel self-tests left there,
# by their long names.
#
# usage: check-fat.sh fsck.fat image...
#

set -eu

if [ $# -lt 2 ]; then
        echo "usage: $0 fsck.fat image..." >&2
        exit 1
fi
fsck=$1
shift

for img in "$@"; do
        if ! out=$("$fsck" -n -l "$img" 2>&1); then
                printf '%s\n' "$out" >&2
                echo "dosfs: $img: fsck.fat found errors" >&2
                exit 1
        fi
        for f in "/persist.txt" "/Long Directory Name/inner file.txt" \
            "/many/entry number 123" "/d/g"; do
                if ! printf '%s\n' "$out" | grep -qiF "Checking file $f"; then
                        printf '%s\n' "$out" >&2
                        echo "dosfs: $img: $f not listed" >&2
                        exit 1
                fi
        done
done
echo "dosfs: host fsck.fat clean, files written by the kernel present"

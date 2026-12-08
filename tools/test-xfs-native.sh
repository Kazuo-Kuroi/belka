#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-08
# SPDX-License-Identifier: MIT

set -eu
LC_ALL=C
export LC_ALL
mkfs=$1
check=$2
fixture=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

patch_image()
{
        printf '%b' "$3" | dd of="$1" bs=1 seek="$2" conv=notrunc status=none
}

expect_status()
{
        want=$1
        pattern=$2
        shift 2
        status=0
        "$@" > "$tmp/out" 2> "$tmp/err" || status=$?
        if [ "$status" -ne "$want" ]; then
                cat "$tmp/out" "$tmp/err" >&2
                printf 'expected status %s, got %s\n' "$want" "$status" >&2
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
}

for sector in 512 4096; do
        img="$tmp/native-$sector.img"
        bad="$tmp/damaged.img"
        # A non-power-of-two AG exercises the distinction between packed
        # filesystem block addresses and linear image offsets.
        "$mkfs" -s "$sector" -m 76 "$img"
        sha256sum "$img" > "$tmp/hash"
        "$check" --native "$img" > "$tmp/out"
        grep -F 'native allocation: groups=4 inodes=64 free-inodes=61' "$tmp/out"
        expect_status 1 'File exists' "$mkfs" "$img"
        expect_status 1 'expected a stock XFS V4 image' "$check" "$img"
        sha256sum -c "$tmp/hash"

        # All secondaries carry the native magic.
        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((19 * 1024 * 1024)) XFSB
        expect_status 1 'inconsistent native superblock in AG 1' "$check" --native "$bad"

        roots=$(((4 * sector + 4095) / 4096))
        log=$((38 * 1024 * 1024 + (roots + 7) * 4096))
        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((log + 32)) '\001\002\003\004'
        expect_status 1 'invalid cycle stamp or checksum' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((sector + 52)) '\000\000\000\001'
        expect_status 1 'free-space counters disagree' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $(((roots + 2) * 4096 + 20)) '\000\000\000\077'
        expect_status 1 'incorrect inode chunk free count' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((2 * sector + 40)) '\000\000\000\200'
        expect_status 1 'clean journal has unlinked inodes' "$check" --native "$bad"
done

"$fixture" "$tmp/dirty.img" native-dirty
sha256sum "$tmp/dirty.img" > "$tmp/hash"
expect_status 2 'native journal requires recovery' "$check" --native "$tmp/dirty.img"
sha256sum -c "$tmp/hash"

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

be32()
{
        printf '\\%03o\\%03o\\%03o\\%03o' \
            "$((($1 >> 24) & 255))" "$((($1 >> 16) & 255))" \
            "$((($1 >> 8) & 255))" "$(($1 & 255))"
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

        chunk=$(((roots + 10) / 4 * 4))
        root=$((chunk * 16))
        root_at=$((root * 256))
        rbmino=$((root_at + 256))
        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((rbmino + 68)) "$(be32 1)"
        patch_image "$bad" $((rbmino + 76)) "$(be32 1)"
        patch_image "$bad" $((rbmino + 112)) "$(be32 "$((chunk * 2097152 + 1))")"
        expect_status 1 'claimed twice in AG 0' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((rbmino + 68)) "$(be32 1)"
        patch_image "$bad" $((rbmino + 80)) '\000\001\014\002'
        patch_image "$bad" $((rbmino + 208)) "$(be32 "$((chunk * 2097152 + 1))")"
        expect_status 1 'claimed twice in AG 0' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        first=$((chunk + 5))
        free=$((19 * 256 - first))
        for tree in "$roots" "$((roots + 1))"; do
                patch_image "$bad" $((tree * 4096 + 16)) "$(be32 "$first")$(be32 "$free")"
        done
        patch_image "$bad" $((sector + 52)) "$(be32 "$free")$(be32 "$free")"
        patch_image "$bad" 148 "$(be32 "$((76 * 256 - 4 * (roots + 3) - 4 - 2048 - 1))")"
        expect_status 1 'has no owner in AG 0' "$check" --native "$bad"

        # Give that block to the root directory and attach an index.
        data_at=$(((first - 1) * 4096))
        patch_image "$bad" $((root_at + 5)) '\002'
        patch_image "$bad" $((root_at + 60)) "$(be32 4096)"
        patch_image "$bad" $((root_at + 68)) "$(be32 1)"
        patch_image "$bad" $((root_at + 76)) "$(be32 1)"
        patch_image "$bad" $((root_at + 100)) "$(be32 0)$(be32 0)$(be32 0)$(be32 "$(((first - 1) * 2097152 + 1))")"
        patch_image "$bad" "$data_at" XD2B
        ino="$(be32 0)$(be32 "$root")"
        patch_image "$bad" $((data_at + 16)) "${ino}\001.\002\000\000\000\000\020"
        patch_image "$bad" $((data_at + 32)) "${ino}\002..\002\000\000\000\040"
        patch_image "$bad" $((data_at + 48)) '\377\377\017\270'
        patch_image "$bad" $((data_at + 4070)) '\000\060'
        patch_image "$bad" $((data_at + 4072)) "$(be32 46)$(be32 2)$(be32 5934)$(be32 4)$(be32 2)$(be32 0)"
        "$check" --native "$bad"
        patch_image "$bad" $((data_at + 4076)) "$(be32 1)"
        expect_status 1 'index does not match its live data entry' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((root_at + 102)) "$(be32 1)"
        expect_status 1 'references invalid inode 1' "$check" --native "$bad"

        cp --sparse=always "$img" "$bad"
        patch_image "$bad" $((root_at + 16)) "$(be32 3)"
        expect_status 1 'directory references disagree with link count' "$check" --native "$bad"

        # Two internally consistent directories with no path to root.
        cp --sparse=always "$img" "$bad"
        patch_image "$bad" 140 "$(be32 59)"
        patch_image "$bad" $((sector * 2 + 28)) "$(be32 59)"
        patch_image "$bad" $(((roots + 2) * 4096 + 20)) "$(be32 59)"
        patch_image "$bad" $(((roots + 2) * 4096 + 31)) '\340'
        dd if="$img" of="$tmp/inode" bs=256 count=1 skip="$root" status=none
        for i in 3 4; do
                ino=$((root + i))
                peer=$(be32 "$((root + 7 - i))")
                dd if="$tmp/inode" of="$bad" bs=256 seek="$ino" conv=notrunc status=none
                patch_image "$bad" $((ino * 256 + 16)) "$(be32 3)"
                patch_image "$bad" $((ino * 256 + 60)) "$(be32 15)"
                patch_image "$bad" $((ino * 256 + 100)) "\001\000${peer}\001\000\060x\002${peer}"
        done
        expect_status 1 'directory ancestry cycle' "$check" --native "$bad"
done

"$fixture" "$tmp/dirty.img" native-dirty
sha256sum "$tmp/dirty.img" > "$tmp/hash"
expect_status 2 'native journal requires recovery' "$check" --native "$tmp/dirty.img"
sha256sum -c "$tmp/hash"

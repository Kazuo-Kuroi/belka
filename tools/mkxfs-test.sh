#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-03
# SPDX-License-Identifier: MIT
#
# usage: mkxfs-test.sh directory maptest xfs-logcheck
#
# Populate disposable fixtures using a V4-capable mkfs.xfs, then shape the
# cases a prototype file cannot express with xfs_db from the same xfsprogs:
# unwritten extents, a socket, extended attributes and a damaged directory
# index. Both are the user's installed host tools; nothing is downloaded.
# xfs_repair -n checks the stock-shaped images before the deliberate damage.
# Copies taken before the damage, writer.img and writer-4k.img, are for the
# writer's tests.
set -eu

out=$1
# A Belka program for the guest to run from the image: maptest.
maptest=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
logcheck=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
mkfs=${MKFS_XFS:-mkfs.xfs}
case $mkfs in
*/*)    tools=$(dirname "$mkfs") ;;
*)      tools=$(dirname "$(command -v "$mkfs")") ;;
esac
db=${XFS_DB:-$tools/xfs_db}
repair=${XFS_REPAIR:-$tools/xfs_repair}
mkdir -p "$out"
out=$(cd "$out" && pwd)

# Write a marker line at the start of each listed 4 KiB block of a file.
blocks() {
        file=$1
        shift
        for b in "$@"; do
                printf '%s-%06d\n' "${file##*/}" "$b" |
                    dd of="$file" bs=4096 seek="$b" conv=notrunc 2>/dev/null
        done
}

printf 'Belka XFS V4\n' > "$out/payload"
# Several extents: a hole at the start, between extents and at the end.
rm -f "$out/extents" "$out/btree" "$out/prealloc"
blocks "$out/extents" 1 2 4 5 6 9
truncate -s 49152 "$out/extents"
# 600 one-block extents: a B+tree data fork with three leaves.
blocks "$out/btree" $(i=0; while [ $i -lt 600 ]; do echo $((i * 2)); i=$((i + 1)); done)
truncate -s 4919296 "$out/btree"
# Two extents; xfs_db marks the second unwritten below.
blocks "$out/prealloc" 0 1 3 4

# Two names with the same directory hash (0xfc3b368c, as xfs_db's hash
# command reports) in each indexed directory.
collide='collide-000008 collide-100000'
{
        printf '%s\n' none '0 0' 'd--755 0 0'
        printf '%s\n' 'small d--755 0 0' "hello ---644 0 0 $out/payload" \
            'local l--777 0 0 hello'
        printf 'remote l--777 0 0 %0200d\n' 0
        printf '%s\n' '$'
        for shape in 'block 25' 'leaf 160' 'node 1200' 'badindex 25'; do
                set -- $shape
                printf '%s d--755 0 0\n' "$1"
                i=0
                while [ "$i" -lt "$2" ]; do
                        printf 'entry-%04d-with-a-long-name ---644 0 0 %s/payload\n' \
                            "$i" "$out"
                        i=$((i + 1))
                done
                for name in $collide; do
                        printf '%s ---644 0 0 %s/payload\n' "$name" "$out"
                done
                printf '%s\n' '$'
        done
        printf '%s\n' 'data d--755 0 0' \
            "extents ---644 0 0 $out/extents" \
            "btree ---644 0 0 $out/btree" \
            "prealloc ---644 0 0 $out/prealloc" \
            "maptest ---755 0 0 $maptest" '$'
        printf '%s\n' 'special d--755 0 0' 'cdev c--620 0 5 4 5' \
            'bdev b--640 0 6 7 9' 'fifo p--666 0 0' 'sock p--666 0 0' '$'
        printf 'attr d--755 0 0\n'
        for name in none short leaf node remote acl acldefault aclremote \
            aclhole; do
                printf '%s ---644 0 0 %s/payload\n' "$name" "$out"
        done
        printf '%s\n' '$' '$'
} > "$out/prototype"

for name in v4 v5 v4-4k; do
        truncate -s 0 "$out/$name.img"
        truncate -s 400M "$out/$name.img"
done
# 120 MiB AGs leave a 40 MiB last AG on the 512-byte-sector image.
"$mkfs" -q -f -m crc=0 -i sparse=0 -n ftype=1 -d agsize=120m \
    -p "$out/prototype" "$out/v4.img"
"$mkfs" -q -f -m crc=1 "$out/v5.img"
"$mkfs" -q -f -m crc=0 -i sparse=0 -n ftype=0,size=16k -s size=4096 \
    -p "$out/prototype" "$out/v4-4k.img"


# Stock shapes that a prototype cannot express, checked by xfs_repair -n.
stock() {
        ftype=$1
        printf '%s\n' 'path /data/prealloc' 'write u.bmx[1].extentflag 1'
        printf '%s\n' 'path /special/sock' 'write core.mode 0140666'
        [ "$ftype" -eq 0 ] ||
            printf '%s\n' 'path /special' 'write u.sfdir3.list[3].filetype 6'
        printf '%s\n' 'path /attr/short' 'attr_set colour blue' \
            'attr_set -r note value' 'attr_set -s label x'
        attrs leaf 40 40
        attrs node 400 48
        printf '%s\n' 'path /attr/remote' 'attr_set -v 9000 big' \
            'attr_set small x'
}

attrs() {
        printf 'path /attr/%s\n' "$1"
        i=0
        while [ $i -lt "$2" ]; do
                printf 'attr_set -v %d attribute-%04d\n' "$3" $i
                i=$((i + 1))
        done
}

# Damage after the repair check: placeholder access control lists, which
# the driver refuses by name, a remote value whose block is unmapped, and
# a block directory index entry that points into the middle of an entry.
damage() {
        img=$1
        printf '%s\n' 'path /attr/acl' 'attr_set -r -v 28 SGI_ACL_FILE'
        printf '%s\n' 'path /attr/acldefault' 'attr_set -r -v 28 SGI_ACL_DEFAULT'
        for f in aclremote aclhole; do
                attrs $f 30 40
                printf 'attr_set -r -v 6000 SGI_ACL_FILE\n'
        done
        # Unmap the two value blocks after the leaf.
        printf '%s\n' 'path /attr/aclhole' 'write a.bmx[0].blockcount 1'
        hash=$("$db" -r -c 'hash entry-0003-with-a-long-name' "$img")
        "$db" -r -c 'path /badindex' -c 'dblock 0' -c 'p bleaf' "$img" |
            awk -v hash="$hash" '
                function hex(s,  v, i) {
                        v = 0
                        for (i = 3; i <= length(s); i++)
                                v = v * 16 + index("0123456789abcdef",
                                    substr(s, i, 1)) - 1
                        return v
                }
                $3 == hash { split($1, a, /[][]/); slot = a[2] }
                /address/ { split($1, a, /[][]/); addr[a[2]] = hex($3) }
                END {
                        if (slot == "")
                                exit 1
                        printf "path /badindex\ndblock 0\n"
                        printf "write bleaf[%d].address %d\n", slot,
                            addr[slot] + 1
                }'
}

for name in v4 v4-4k; do
        img=$out/$name.img
        stock $([ $name = v4 ] && echo 1 || echo 0) |
            "$db" -x -f "$img" > "$out/stock-$name.log"
        if ! "$repair" -n -f "$img" > "$out/repair-$name.log" 2>&1; then
                echo "mkxfs-test: xfs_repair -n rejects $img" >&2
                exit 1
        fi
        # The writer's copies (writer.img, writer-4k.img) stay undamaged.
        cp --sparse=always "$img" "$out/writer${name#v4}.img"
        damage "$img" > "$out/damage-$name"
        "$db" -x -f "$img" < "$out/damage-$name" > "$out/damage-$name.log"
done

# Crash fixtures: a clean image is checked by xfs_repair -n, then put in the
# state a crash leaves after an unlink and a truncate commit and before their
# completions. At home, /orphan/victim loses its name and links and
# /crash/freed loses its one extent. xfs-logcheck then appends a checkpoint
# that puts the victim on its AGI unlinked list and leaves an extent-free
# intent for the detached blocks. Only the journal holds that pointer and
# intent, so only replay can make the image consistent again.
head -c 16384 /dev/zero | tr '\0' 'f' > "$out/four"
{
        printf '%s\n' none '0 0' 'd--755 0 0' 'crash d--755 0 0' \
            "keep ---644 0 0 $out/payload" "freed ---644 0 0 $out/four" '$' \
            'orphan d--755 0 0' "victim ---644 0 0 $out/four" '$' '$'
} > "$out/crash-prototype"
for name in dirty dirty-4k; do
        img=$out/$name.img
        truncate -s 0 "$img"
        truncate -s 320M "$img"
        "$mkfs" -q -f -m crc=0 -i sparse=0 -n ftype=1 \
            $([ $name = dirty-4k ] && echo -s size=4096) \
            -p "$out/crash-prototype" "$img"
        if ! "$repair" -n -f "$img" > "$out/repair-$name.log" 2>&1; then
                echo "mkxfs-test: xfs_repair -n rejects $img" >&2
                exit 1
        fi
        ino=$("$db" -r -f -c 'path /orphan' -c 'print u.sfdir3.list[0].inumber.i4' "$img")
        ino=${ino##* }
        extent=$("$db" -r -f -c 'path /crash/freed' -c 'print u.bmx[0]' "$img" |
            sed -n 's/^0:\[0,\([0-9]*\),\([0-9]*\),0\]$/\1 \2/p')
        [ -n "$ino" ] && [ -n "$extent" ] || {
                echo "mkxfs-test: cannot find the crash inode or extent in $img" >&2
                exit 1
        }
        "$db" -x -f -c 'path /crash/freed' -c 'write core.nextents 0' \
            -c 'write core.size 0' -c 'write core.nblocks 0' \
            -c 'path /orphan/victim' -c 'write core.nlinkv2 0' \
            -c 'path /orphan' -c 'write u.sfdir3.hdr.count 0' \
            -c 'write core.size 6' "$img" > "$out/crash-$name.log"
        "$logcheck" --inject-crash "$ino" $extent "$img" >> "$out/crash-$name.log"
done

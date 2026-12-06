#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-06
# SPDX-License-Identifier: MIT
#
# usage: xfs-crash-test.sh condrive directory qemu-command...
#
# Power cuts at every write of XFS V4 journal recovery, on the 512-byte and
# 4 KiB sector crash fixtures that mkxfs-test.sh leaves in directory. Each
# copy sits on its own NVMe namespace behind QEMU's blkdebug driver, which
# fails every write from the Kth on, so the device keeps exactly the first
# K-1 writes. One boot runs recovery into the cuts (usr/tests/xfs-cut.script).
# A second boot, without the cuts, must finish recovery on every copy and
# find the expected files (usr/tests/xfs-cut-check.script). On the host,
# xfs_repair -n must then accept each copy, its journal must be clean, and
# everything outside the journal must match the copy whose recovery ended
# before its cut.
#
# Batches of cut points continue until a copy finishes recovery before its
# cut, which shows that the sweep passed the last write.
set -eu

condrive=$1
dir=$2
shift 2
qemu="$*"
tools=$(dirname "$0")
db=${XFS_DB:-xfs_db}
repair=${XFS_REPAIR:-xfs_repair}
logprint=${XFS_LOGPRINT:-xfs_logprint}
per=24          # cut points per sector size per boot
batches=6
work=$dir/cuts

fail() {
        echo "xfs-crash-test: $*" >&2
        exit 1
}

# The byte range of the internal journal, which copies may differ in.
journal() {
        set -- $("$db" -r -f -c 'sb 0' -c 'print logstart logblocks agblklog agblocks' "$1" |
            sed 's/.* = //')
        start=$((($1 >> $3) * $4 + ($1 & ((1 << $3) - 1))))
        echo $((start * 4096)) $(((start + $2) * 4096))
}

same_home() {
        set -- "$1" "$2" $(journal "$1")
        cmp -s -n "$3" "$1" "$2" && cmp -s -i "$4" "$1" "$2"
}

clean_log() {
        "$logprint" -t "$1" 2>&1 | grep -q 'state: <CLEAN>'
}

# A blkdebug configuration that fails every write from the cut on.
cut_config() {
        i=1
        while [ $i -lt "$1" ]; do
                printf '[set-state]\nstate = "%d"\nevent = "pwritev"\nnew_state = "%d"\n\n' \
                    $i $((i + 1))
                i=$((i + 1))
        done
        printf '[inject-error]\nstate = "%d"\nevent = "pwritev"\nerrno = "5"\n' "$1"
}

# Boot with one NVMe namespace per image, four to a controller, with the
# controllers as functions of two PCI slots. With "cut", each image is
# behind its blkdebug configuration.
boot() {
        script=$1 mode=$2 serial=$3
        shift 3
        args="" ctrl=0 count=4 size=""
        for img in "$@"; do
                case $img in
                */4k-*) want=4096 ;;
                *) want=512 ;;
                esac
                if [ $count -eq 4 ] || [ "$want" != "$size" ]; then
                        ctrl=$((ctrl + 1))
                        count=0
                        size=$want
                        addr=$(printf '0x%x.0x%x' $((16 + (ctrl - 1) / 8)) $(((ctrl - 1) % 8)))
                        args="$args -device nvme,serial=cut$ctrl,id=cut$ctrl,addr=$addr,multifunction=on"
                fi
                count=$((count + 1))
                node=n$ctrl-$count
                if [ "$mode" = cut ]; then
                        file="file.driver=blkdebug,file.config=${img%.img}.conf"
                        file="$file,file.image.driver=file,file.image.filename=$img"
                else
                        file="file.driver=file,file.filename=$img"
                fi
                args="$args -blockdev driver=raw,node-name=$node,$file"
                args="$args -device nvme-ns,bus=cut$ctrl,drive=$node,nsid=$count"
                args="$args,logical_block_size=$size,physical_block_size=$size"
        done
        QEMU_TIMEOUT=900 sh "$tools/console-test.sh" "$condrive" "$script" "$serial" \
            $qemu $args > /dev/null 2>&1 || fail "the boot did not finish; see $serial"
}

rm -rf "$work"
mkdir -p "$work"
done512=0 done4k=0 first=1 batch=0
while [ $done512 -eq 0 ] || [ $done4k -eq 0 ]; do
        batch=$((batch + 1))
        [ $batch -le $batches ] ||
            fail "recovery made more than $((batches * per)) writes"
        images=""
        for kind in 512 4k; do
                eval "finished=\$done$kind"
                [ "$finished" -eq 0 ] || continue
                src=$dir/dirty.img
                [ $kind = 512 ] || src=$dir/dirty-4k.img
                k=$first
                while [ $k -lt $((first + per)) ]; do
                        img=$work/$kind-$k.img
                        cp --sparse=always "$src" "$img"
                        cut_config $k > "$work/$kind-$k.conf"
                        images="$images $img"
                        k=$((k + 1))
                done
        done
        boot usr/tests/xfs-cut.script cut "$dir/crash-$batch-cut.log" $images
        for img in $images; do
                name=${img##*/}
                kind=${name%-*}
                k=${name#*-}
                k=${k%.img}
                src=$dir/dirty.img
                [ $kind = 512 ] || src=$dir/dirty-4k.img
                if [ "$k" -eq 1 ]; then
                        cmp -s "$src" "$img" || fail "$img changed before its first write"
                fi
                # The first copy whose recovery ended before its cut.
                eval "finished=\$done$kind"
                if [ "$finished" -eq 0 ] && clean_log "$img"; then
                        eval "done$kind=$k"
                        cp --sparse=always "$img" "$work/reference-$kind"
                fi
        done
        boot usr/tests/xfs-cut-check.script plain "$dir/crash-$batch-check.log" $images
        count=$(echo $images | wc -w)
        grep -aq "^checked $count bad 0" "$dir/crash-$batch-check.log" ||
            fail "recovery after a cut failed; see $dir/crash-$batch-check.log"
        for img in $images; do
                "$repair" -n -f "$img" > "${img%.img}.repair" 2>&1 ||
                    fail "xfs_repair -n rejects $img; see ${img%.img}.repair"
                clean_log "$img" || fail "$img still has a dirty journal"
        done
        first=$((first + per))
done
for img in "$work"/*.img; do
        name=${img##*/}
        ref=$work/reference-${name%-*}
        same_home "$ref" "$img" || fail "$img differs from $ref outside the journal"
done
echo "xfs-crash-test: recovery survived cuts before each of writes 1-$((done512 - 1))" \
    "(512-byte sectors) and 1-$((done4k - 1)) (4 KiB sectors)"

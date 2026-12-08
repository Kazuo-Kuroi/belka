#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-07
# SPDX-License-Identifier: MIT
#
# Exchange stock V4 images with an installed V4-capable Linux kernel.
# Usage: xfs-interop.sh condrive xfs-test-dir qemu-command [Belka QEMU args...]
# Belka's root drive in the supplied args must point to xfs-test-dir/interop/root.img.
set -eu

condrive=$1
dir=$2
shift 2
qemu=$1
work=$dir/interop
release=${XFS_LINUX_RELEASE:-$(uname -r)}
kernel=${XFS_LINUX_KERNEL:-/boot/vmlinuz-$release}
db=${XFS_DB:-xfs_db}
mkfs=${MKFS_XFS:-mkfs.xfs}
logprint=${XFS_LOGPRINT:-xfs_logprint}
busybox=${XFS_LINUX_BUSYBOX:-$(command -v busybox)}
modprobe=${MODPROBE:-/sbin/modprobe}

fail() {
        echo "xfs-interop: $*" >&2
        exit 1
}

[ -r "$kernel" ] || fail "missing Linux kernel $kernel"
[ -x "$busybox" ] || fail "an installed Linux BusyBox is required"
mkdir -p "$work"
work=$(cd "$work" && pwd)
tree=$(mktemp -d "$work/initramfs.XXXXXX")
trap 'rm -rf "$tree"' EXIT
mkdir -p "$tree/bin" "$tree/dev" "$tree/proc" "$tree/mnt" "$tree/mnt2" "$tree/modules"
cp "$busybox" "$tree/bin/busybox"
for cmd in sh cat chmod grep insmod ln ls mkdir mount stat sync umount; do
        ln -s busybox "$tree/bin/$cmd"
done
# A static BusyBox has no libraries; a dynamic one needs its loader too.
ldd "$busybox" 2>/dev/null | awk '{for (i=1; i<=NF; i++) if ($i ~ /^\//) print $i}' |
while IFS= read -r library; do
        cp -L --parents "$library" "$tree"
done

modules=$(for name in xfs virtio_pci virtio_blk; do
        "$modprobe" -S "$release" --show-depends "$name" || exit 1
done) || fail "cannot find Linux XFS and virtio block dependencies for $release"
printf '%s\n' "$modules" | awk '$1 == "insmod" && !seen[$2]++ {print $2}' |
while IFS= read -r module; do
        n=${n:-0}
        n=$((n + 1))
        dest=$tree/modules/$(printf '%03d' "$n").ko
        case $module in
        *.zst) zstd -dc "$module" >"$dest" ;;
        *.xz) xz -dc "$module" >"$dest" ;;
        *.gz) gzip -dc "$module" >"$dest" ;;
        *) cp "$module" "$dest" ;;
        esac
done
cp usr/tests/xfs-linux-init.sh "$tree/init"
chmod 755 "$tree/init"
(cd "$tree" && find . -print | cpio --quiet -o -H newc --owner 0:0) >"$work/linux.cpio"

linux_boot() {
        phase=$1 image512=$2 image4k=$3 marker=$4
        serial=$work/linux-$phase.log
        timeout "${QEMU_TIMEOUT:-120}" "$qemu" -machine q35,accel=kvm:tcg \
            -cpu max -m 256 -nodefaults -display none -serial stdio -no-reboot \
            -kernel "$kernel" -initrd "$work/linux.cpio" \
            -append "console=ttyS0 quiet rdinit=/init panic=1 interop=$phase" \
            -drive "file=$image512,if=none,id=x1,format=raw" -device virtio-blk-pci,drive=x1 \
            -drive "file=$image4k,if=none,id=x2,format=raw" \
            -device virtio-blk-pci,drive=x2,logical_block_size=4096,physical_block_size=4096 \
            >"$serial" 2>&1 || fail "Linux $phase boot failed; see $serial"
        grep -aq "^LINUX-XFS-$marker" "$serial" || fail "Linux $phase failed; see $serial"
}

# The first home write follows two journal writes on the 512-byte image
# and one on the 4 KiB image. Fail that and every subsequent write.
cut_config() {
        limit=$1
        i=1
        while [ "$i" -lt "$limit" ]; do
                printf '[set-state]\nstate = "%d"\nevent = "pwritev"\nnew_state = "%d"\n\n' \
                    "$i" "$((i + 1))"
                i=$((i + 1))
        done
        printf '[inject-error]\nstate = "%d"\nevent = "pwritev"\nerrno = "5"\n' "$limit"
}

belka_boot() {
        phase=$1 image512=$2 image4k=$3
        shift 3
        if [ "${phase%%-*}" = cut ]; then
                first="file.driver=blkdebug,file.config=$work/cut-512.conf"
                first="$first,file.image.driver=file,file.image.filename=$image512"
                second="file.driver=blkdebug,file.config=$work/cut-4k.conf"
                second="$second,file.image.driver=file,file.image.filename=$image4k"
        else
                first="file.driver=file,file.filename=$image512"
                second="file.driver=file,file.filename=$image4k"
        fi
        script=usr/tests/xfs-interop-$phase.script
        if [ "$phase" = cut-recovery ]; then
                script=usr/tests/xfs-cut.script
        fi
        cp --sparse=always "$dir/root.img" "$work/root.img"
        sh tools/console-test.sh "$condrive" "$script" \
            "$work/belka-$phase.log" "$@" -device nvme,serial=xfs-interop,id=xfs-interop \
            -blockdev "driver=raw,node-name=x1,$first" \
            -device nvme-ns,bus=xfs-interop,drive=x1,nsid=1,logical_block_size=512,physical_block_size=512 \
            -blockdev "driver=raw,node-name=x2,$second" \
            -device nvme-ns,bus=xfs-interop,drive=x2,nsid=2,logical_block_size=4096,physical_block_size=4096
}

pending_mode() {
        image=$1
        wanted=$2
        mode=$("$db" -r -f -c 'path /small/hello' -c 'p core.mode' "$image")
        [ "$mode" = "core.mode = $wanted" ] || fail "home inode already changed on $image"
        pending_log "$image"
}

pending_log() {
        image=$1
        "$logprint" -t "$image" >"$image.logprint" 2>&1 ||
            fail "cannot inspect the journal on $image"
        grep -q 'state: <DIRTY>' "$image.logprint" || fail "no pending journal on $image"
}

cp --sparse=always "$dir/writer.img" "$work/clean-512.img"
cp --sparse=always "$dir/writer-4k.img" "$work/clean-4k.img"
linux_boot clean "$work/clean-512.img" "$work/clean-4k.img" PASS
for sector in 512 4k; do
        for origin in belka linux; do
                cp --sparse=always "$work/clean-$sector.img" "$work/from-$origin-$sector.img"
        done
done

cut_config 3 >"$work/cut-512.conf"
cut_config 2 >"$work/cut-4k.conf"
belka_boot cut "$work/from-belka-512.img" "$work/from-belka-4k.img" "$@"
pending_mode "$work/from-belka-512.img" 0100751
pending_mode "$work/from-belka-4k.img" 0100640
linux_boot replay "$work/from-belka-512.img" "$work/from-belka-4k.img" PASS

linux_boot cut "$work/from-linux-512.img" "$work/from-linux-4k.img" CUT
pending_mode "$work/from-linux-512.img" 0100751
pending_mode "$work/from-linux-4k.img" 0100640
belka_boot replay "$work/from-linux-512.img" "$work/from-linux-4k.img" "$@"

for sector in 512 4k; do
        sh tools/xfs-writer-check.sh "$work/from-belka-$sector.img" /small/hello core.mode 0100605
        sh tools/xfs-writer-check.sh "$work/from-linux-$sector.img" /small/hello core.mode 0100604
done
# A remote symlink commits the directory, the inode allocation and the
# data extent together. The target block is flushed before the journal.
for sector in 512 4k; do
        for origin in belka linux; do
                cp --sparse=always "$work/clean-$sector.img" "$work/names-$origin-$sector.img"
        done
done
cut_config 4 >"$work/cut-512.conf"
cut_config 3 >"$work/cut-4k.conf"
belka_boot cut-names "$work/names-belka-512.img" "$work/names-belka-4k.img" "$@"
linux_boot cut-names "$work/names-linux-512.img" "$work/names-linux-4k.img" CUT
for sector in 512 4k; do
        for origin in belka linux; do
                image=$work/names-$origin-$sector.img
                pending_log "$image"
                if home=$(LC_ALL=C "$db" -r -f -c 'path /interop/link' "$image" 2>&1); then
                        fail "the symlink reached its home before the cut on $image"
                fi
                printf '%s\n' "$home" | grep -q '^/interop/link: No such file or directory$' ||
                    fail "cannot verify the old namespace on $image: $home"
        done
done
linux_boot replay-names "$work/names-belka-512.img" "$work/names-belka-4k.img" PASS
belka_boot replay-names "$work/names-linux-512.img" "$work/names-linux-4k.img" "$@"
for sector in 512 4k; do
        for origin in belka linux; do
                sh tools/xfs-writer-check.sh "$work/names-$origin-$sector.img" \
                    /interop/link core.format 2 /interop/link core.nblocks 1
        done
done
# Fill 255 chunks in AG 0 using the stock formatter's prototype support.
# The root, recovery directory and create-here account for its other inodes.
awk 'BEGIN {
        print "none\n0 0\nd--755 0 0\ncreate-here d--755 0 0\n$"
        for (i=0; i<16316; i++) printf "entry-%05d ---644 0 0 /dev/null\n", i
        print "$"
}' >"$work/split-prototype"
for sector in 512 4096; do
        image=$work/split-$sector.img
        truncate -s 0 "$image"
        truncate -s 480M "$image"
        "$mkfs" -q -f -m crc=0 -i sparse=0 -n ftype=1,size=4096 -d agcount=2 \
            -s "size=$sector" -p "$work/split-prototype" "$image"
        agi=$("$db" -r -f -c 'agi 0' -c 'p count freecount level' "$image")
        [ "$agi" = "$(printf 'count = 16320\nfreecount = 0\nlevel = 1')" ] ||
            fail "expected a full inode root leaf on $image, got $agi"
done
cut_config 3 >"$work/cut-512.conf"
cut_config 3 >"$work/cut-4k.conf"
belka_boot cut-split "$work/split-512.img" "$work/split-4096.img" "$@"
for sector in 512 4096; do
        image=$work/split-$sector.img
        pending_log "$image"
        agi=$("$db" -r -f -c 'agi 0' -c 'p level' "$image")
        [ "$agi" = 'level = 1' ] || fail "inode root reached home before the cut on $image"
done
linux_boot replay-split "$work/split-512.img" "$work/split-4096.img" PASS
for sector in 512 4096; do
        image=$work/split-$sector.img
        agi=$("$db" -r -f -c 'agi 0' -c 'p count freecount level' "$image")
        [ "$agi" = "$(printf 'count = 16384\nfreecount = 64\nlevel = 2')" ] ||
            fail "stock replay did not grow the inode root on $image: $agi"
        sh tools/xfs-writer-check.sh "$image"
done

belka_boot write-split "$work/split-512.img" "$work/split-4096.img" "$@"
for sector in 512 4096; do
        sh tools/xfs-writer-check.sh "$work/split-$sector.img" \
            /create-here/after core.size 12 /create-here/after core.nlinkv2 1
done

# The stock-format dirty fixtures carry an extent-free intent and an
# orphan. Cut Belka's recovery after its completion is in the journal.
cp --sparse=always "$dir/dirty.img" "$work/recovery-512.img"
cp --sparse=always "$dir/dirty-4k.img" "$work/recovery-4k.img"
cut_config 8 >"$work/cut-512.conf"
cut_config 8 >"$work/cut-4k.conf"
belka_boot cut-recovery "$work/recovery-512.img" "$work/recovery-4k.img" "$@"
for sector in 512 4k; do
        image=$work/recovery-$sector.img
        pending_log "$image"
        grep -q '^EFD:' "$image.logprint" || fail "no Belka recovery completion on $image"
done
linux_boot replay-recovery "$work/recovery-512.img" "$work/recovery-4k.img" PASS
for sector in 512 4k; do
        sh tools/xfs-writer-check.sh "$work/recovery-$sector.img" \
            /crash/freed core.nblocks 0
done
echo "xfs-interop: clean exchange, writer replay in both directions and recovery continuation passed"

#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-07
# SPDX-License-Identifier: MIT
#
# Init for the disposable Linux guest in tools/xfs-interop.sh.
set -e
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
trap 'echo LINUX-XFS-FAILED; echo b >/proc/sysrq-trigger' EXIT
for module in /modules/*.ko; do
        [ ! -f "$module" ] || insmod "$module"
done
read -r cmdline </proc/cmdline
case " $cmdline " in
*' interop=clean '*)
        for dev in /dev/vda /dev/vdb; do
                mount -t xfs "$dev" /mnt
                grep -q 'Belka XFS V4' /mnt/small/hello
                if [ "$dev" = /dev/vda ]; then
                        grep -q 'Belka XFS V4' /mnt/small/remote-new
                        grep -q 'grown' /mnt/grown-node/renamed
                fi
                echo stock-linux >/mnt/small/linux-file
                chmod 0640 /mnt/small/linux-file
                mkdir /mnt/interop
                umount /mnt
        done
        ;;
*' interop=cut '*)
        mount -t xfs /dev/vda /mnt
        mount -t xfs /dev/vdb /mnt2
        for dir in /mnt /mnt2; do
                chmod 0604 "$dir/small/hello"
                sync "$dir/small/hello"
        done
        # Reset without global sync or unmount so the inode needs replay.
        echo LINUX-XFS-CUT
        echo b >/proc/sysrq-trigger
        exit 1
        ;;
*' interop=replay '*)
        for dev in /dev/vda /dev/vdb; do
                mount -t xfs "$dev" /mnt
                [ "$(stat -c %a /mnt/small/hello)" = 605 ]
                umount /mnt
        done
        ;;
*' interop=cut-names '*)
        mount -t xfs /dev/vda /mnt
        mount -t xfs /dev/vdb /mnt2
        target=../small/hello
        i=0
        while [ "$i" -lt 100 ]; do
                target="./$target"
                i=$((i + 1))
        done
        for dir in /mnt /mnt2; do
                ln -s "$target" "$dir/interop/link"
                sync "$dir/interop"
        done
        echo LINUX-XFS-CUT
        echo b >/proc/sysrq-trigger
        exit 1
        ;;
*' interop=replay-names '*)
        for dev in /dev/vda /dev/vdb; do
                mount -t xfs "$dev" /mnt
                [ -h /mnt/interop/link ]
                grep -q 'Belka XFS V4' /mnt/interop/link
                umount /mnt
        done
        ;;
*' interop=replay-recovery '*)
        for dev in /dev/vda /dev/vdb; do
                mount -t xfs "$dev" /mnt
                grep -q 'Belka XFS V4' /mnt/crash/keep
                [ ! -s /mnt/crash/freed ]
                [ -z "$(ls -A /mnt/orphan)" ]
                umount /mnt
        done
        ;;
*' interop=replay-split '*)
        for dev in /dev/vda /dev/vdb; do
                mount -t xfs "$dev" /mnt
                [ -f /mnt/entry-16315 ]
                [ ! -e /mnt/create-here/new ]
                umount /mnt
        done
        ;;
*) exit 1 ;;
esac
trap - EXIT
echo LINUX-XFS-PASS
echo b >/proc/sysrq-trigger

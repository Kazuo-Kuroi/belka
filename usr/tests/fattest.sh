#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-29
# SPDX-License-Identifier: MIT
#
# The boot test's blank disk (vd2): a GUID partition table made and
# changed with gpt, then FAT on the whole disk, with newfs_msdos and
# fsck_msdos: made as FAT16 and then FAT32, checked, mounted, filled,
# unmounted, checked again, and read back read-only (mount finding its
# type). The disk's node is refused writes while it is mounted. Prints
# "fattest: ok" at the end; anything else is a failure.
#

set -eu

dev=/dev/vd2
mnt=/mnt/fat

fail() {
        echo "fattest: $*"
        exit 1
}

one() {         # FAT type, newfs_msdos options
        type=$1
        shift
        newfs_msdos -F "$type" "$@" -L BELKA "$dev" >/dev/null ||
            fail "newfs_msdos -F $type"
        fsck_msdos -n "$dev" >/dev/null || fail "fsck_msdos: new FAT$type"
        mount -F dosfs "$dev" "$mnt" || fail "mount FAT$type"
        newfs_msdos -F "$type" "$dev" >/dev/null 2>&1 &&
            fail "newfs_msdos wrote a mounted disk"
        cp /etc/rc.conf "$mnt/Some Settings.conf"
        mkdir "$mnt/Directory One" "$mnt/Directory One/two"
        cp /usr/bin/ls "$mnt/Directory One/two/ls copy"
        i=0
        while [ $i -lt 60 ]; do
                echo "file $i" > "$mnt/Directory One/file number $i.txt"
                i=$((i + 1))
        done
        mv "$mnt/Some Settings.conf" "$mnt/Directory One/settings.conf"
        rm "$mnt/Directory One/file number 7.txt"
        [ "$(ls "$mnt/Directory One" | wc -l)" -eq 61 ] ||
            fail "FAT$type: entries"
        df "$mnt" >/dev/null || fail "df FAT$type"
        umount "$mnt" || fail "umount FAT$type"
        fsck_msdos -n "$dev" >/dev/null || fail "fsck_msdos: FAT$type used"
        mount -r "$dev" "$mnt" || fail "mount -r FAT$type (its type found)"
        cmp /etc/rc.conf "$mnt/directory one/SETTINGS.CONF" ||
            fail "FAT$type: settings.conf"
        cmp /usr/bin/ls "$mnt/Directory One/two/ls copy" ||
            fail "FAT$type: ls copy"
        [ "$(cat "$mnt/Directory One/file number 59.txt")" = "file 59" ] ||
            fail "FAT$type: file 59"
        umount "$mnt" || fail "umount -r FAT$type"
}

mkdir -p "$mnt"

# First a partition table on it, with gpt: made, filled, shown, changed.
gpt create vd2 >/dev/null || fail "gpt create"
gpt create vd2 >/dev/null 2>&1 && fail "gpt create over a table"
gpt add -t efi -l ESP -s 16M vd2 >/dev/null || fail "gpt add efi"
gpt add -t linux -l root vd2 >/dev/null || fail "gpt add linux"
gpt show vd2 | grep -q ' 2048  *34815  *16  efi  *ESP$' ||
    fail "gpt show: the ESP"
gpt show vd2 | grep -q ' linux  root$' || fail "gpt show: the root"
gpt remove -i 2 vd2 >/dev/null || fail "gpt remove"
[ "$(gpt show vd2 | grep -cE ' (efi|linux) ')" -eq 1 ] ||
    fail "gpt show after remove"
gpt add -t swap -s 99999M vd2 >/dev/null 2>&1 && fail "gpt add: too big"
# The disk again whole, for newfs_msdos.
dd if=/dev/zero of=$dev bs=512 count=34 2>/dev/null || fail "dd"

one 16
one 32 -c 1
rmdir "$mnt"
echo "fattest: ok"

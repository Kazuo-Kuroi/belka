#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-08
# SPDX-License-Identifier: MIT

set -eu

stock=/mnt/stock
native=/mnt/native
timeprobe=/usr/tests/xfsmigtime

copy_tree()
{
        (cd "$1" && pax -rw -pe tree "$2")
}

verify_tree()
(
        cd "$1/tree"
        test "$(stat -f '%Lp %u %g %l %a %m' sub/file)" = '640 42 17 2 946684800 2147483647'
        test "$(stat -f '%Lp %u %g %m' sub)" = '750 42 17 -2'
        test "$(stat -f %i sub/file)" = "$(stat -f %i hard)"
        test "$(readlink ref)" = sub/file
        test "$(stat -f '%a %m' ref)" = '946684801 946684802'
        test "$(cat ref)" = payload
        test "$(stat -f %z sparse)" -eq 262148
        test "$(stat -f %b sparse)" -eq 16
        test "$(dd if=sparse bs=5 count=1 2>/dev/null)" = first
        test "$(tail -c 4 sparse)" = last
        test "$(dd if=sparse bs=4096 skip=32 count=1 2>/dev/null |
            tr -d '\000' | wc -c)" -eq 0
)

mkdir -p "$stock" "$native"
mount -F xfs /dev/nvd0 "$stock"
mount -F xfs /dev/nvd1 "$native"
(
        cd "$stock"
        mkdir -p tree/sub
        echo payload > tree/sub/file
        ln tree/sub/file tree/hard
        ln -s sub/file tree/ref
        printf first | dd of=tree/sparse bs=4096
        printf last | dd of=tree/sparse bs=4096 seek=64 conv=notrunc
        chown 42:17 tree/sub tree/sub/file
        chmod 0750 tree/sub
        chmod 0640 tree/sub/file
        "$timeprobe" set tree/sub/file 946684800 2147483647
        "$timeprobe" set tree/sub 946684800 -2
        "$timeprobe" set tree/ref 946684801 946684802
)
umount "$stock"
mount -F xfs -o ro /dev/nvd0 "$stock"
verify_tree "$stock"
echo migration-source-verified

copy_tree "$stock" "$native"
verify_tree "$native"
"$timeprobe" seconds "$native/tree/sub/file" 946684800 2147483647
"$timeprobe" seconds "$native/tree/sub" 946684800 -2
"$timeprobe" seconds "$native/tree/ref" 946684801 946684802
echo migration-forward

(
        cd "$native"
        echo future > future
        "$timeprobe" set future 946684800 2208988800
        mkdir extended
        pax -rw -pe future extended
        "$timeprobe" seconds extended/future 946684800 2208988800
)
umount "$native"
mount -F xfs -o ro /dev/nvd1 "$native"
umount "$stock"
mount -F xfs /dev/nvd0 "$stock"
mkdir -p "$stock/back" "$stock/rejected"
copy_tree "$native" "$stock/back"
verify_tree "$stock/back"
echo migration-reverse

status=0
(cd "$native" && pax -rw -pe future "$stock/rejected") 2>/tmp/migration-overflow ||
    status=$?
cat /tmp/migration-overflow
test "$status" -eq 1
grep -F EOVERFLOW /tmp/migration-overflow > /dev/null
"$timeprobe" reject "$stock/back/tree/sub/file" 1 2208988800
test "$(stat -f %m "$native/future")" = 2208988800
verify_tree "$stock/back"
echo migration-range-verified

umount "$native"
umount "$stock"

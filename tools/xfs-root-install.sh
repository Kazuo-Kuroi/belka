#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-08
# SPDX-License-Identifier: MIT

# Run from the bootstrap shell on the read-only seed image.
set -eu

mount -F xfs /dev/vd1 /mnt
cd /
pax -rw -X -pe -s ',^usr/tests/xfs-root-install$,,' \
    adm bin etc opt sbin stand tmp usr var /mnt
mkdir /mnt/dev /mnt/mnt /mnt/proc
test -x /mnt/sbin/init
test ! -e /mnt/usr/tests/xfs-root-install
umount /mnt
echo xfs-root-installed
halt

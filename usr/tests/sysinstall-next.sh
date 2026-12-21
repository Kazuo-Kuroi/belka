#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# Make the "next" release for tools/sysinstall-test.sh: change a root
# tree in each way an upgrade has to deal with (tools/mkroot.sh -e).
# usr/tests/sysinstall-boot.sh looks for each on the system upgraded.
#
# usage: sysinstall-next.sh tree
#

set -eu
cd "$1"

# Files that are in use: the kernel, libc, the linker, and sysinstall
# itself. What is after an ELF file's sections is nobody's.
for f in stand/belka usr/lib64/libc.so.1 usr/lib64/ld.so.1 sbin/sysinstall; do
        printf next >> "$f"
done
# One with other names (ex and view).
printf next >> usr/bin/vi
# New ones, in a new directory, with a link of each kind.
mkdir -p usr/share/misc/next/deep
echo next > usr/share/misc/next/deep/file
ln usr/share/misc/next/deep/file usr/share/misc/next/hard
ln -s deep/file usr/share/misc/next/soft
# Gone, with the directory.
rm -r usr/share/licenses/stty
# Configuration: hosts and profile are the next release's too; the test
# has changed hosts, and not profile.
echo "# next" >> etc/hosts
echo "# next" >> etc/profile

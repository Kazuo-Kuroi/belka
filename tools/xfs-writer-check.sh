#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-06
# SPDX-License-Identifier: MIT
#
# usage: xfs-writer-check.sh image path mode uid gid [path mode ...]
#
# Host checks of a stock V4 image after Belka's writer changed it:
# xfs_repair -n must accept it, its journal must be clean, and xfs_db
# must read each path's mode (octal, with the file type) and owner.
set -eu

db=${XFS_DB:-xfs_db}
repair=${XFS_REPAIR:-xfs_repair}
logprint=${XFS_LOGPRINT:-xfs_logprint}
image=$1
shift

fail() {
        echo "xfs-writer-check: $image: $*" >&2
        exit 1
}

"$repair" -n -f "$image" > "$image.repair" 2>&1 ||
    fail "xfs_repair -n rejects it; see $image.repair"
"$logprint" -t "$image" 2>&1 | grep -q 'state: <CLEAN>' || fail "the journal is dirty"
while [ $# -ge 4 ]; do
        got=$("$db" -r -c "path $1" -c 'print core.mode core.uid core.gid' "$image" |
            sed 's/.* = //' | tr '\n' ' ')
        [ "$got" = "$2 $3 $4 " ] || fail "$1 has mode, uid and gid $got, not $2 $3 $4"
        shift 4
done
[ $# -eq 0 ] || fail "unpaired arguments: $*"
echo "xfs-writer-check: $image: clean, repair accepts it, attributes as written"

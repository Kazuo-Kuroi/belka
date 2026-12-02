#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-01
# SPDX-License-Identifier: MIT
#
# Boot under QEMU with the serial console on a Unix socket and the
# monitor on another, drive the console with tools/condrive through a
# script that ends in a panic, then take a picture of the display
# device "gpu" (screendump) and check with tools/fbcheck that it shows
# the console. The kernel is booted without debugexit, so that it stays
# halted after the panic for the picture to be taken.
#
# usage: gpupanic-test.sh condrive fbcheck script logfile picture
#            width height qemu-command...
#

set -u

if [ $# -lt 8 ]; then
        echo "usage: $0 condrive fbcheck script logfile picture" \
            "width height qemu-command..." >&2
        exit 1
fi
condrive=$1
fbcheck=$2
script=$3
log=$4
picture=$5
width=$6
height=$7
shift 7
timeout_secs=${QEMU_TIMEOUT:-300}

dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
sock=$dir/console
mon=$dir/monitor

rm -f "$picture"
timeout "$timeout_secs" "$@" \
    -chardev "socket,id=con,path=$sock,server=on,wait=on" \
    -serial chardev:con \
    -monitor "unix:$mon,server=on,wait=off" </dev/null &
qemu=$!
"$condrive" "$sock" "$script" "$log"
drive=$?
if [ "$drive" -eq 0 ]; then
        echo "screendump $picture gpu" |
            socat -t 5 - "UNIX-CONNECT:$mon" >"$dir/monitor.out" 2>&1
fi
echo quit | socat -t 2 - "UNIX-CONNECT:$mon" >/dev/null 2>&1
sleep 1
kill "$qemu" 2>/dev/null
wait "$qemu"
cat "$log"
echo

if [ "$drive" -ne 0 ]; then
        echo "test: FAIL (the script stopped)" >&2
        exit 1
fi
if [ ! -s "$picture" ]; then
        tr -d '\033' <"$dir/monitor.out" | tail -c 300 >&2
        echo "test: FAIL (no picture of the display)" >&2
        exit 1
fi
if ! "$fbcheck" "$picture" "$width" "$height"; then
        echo "test: FAIL (the display does not show the console)" >&2
        exit 1
fi
echo "test: PASS (the panic, on the lent display)"

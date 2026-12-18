#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-17
# SPDX-License-Identifier: MIT
#
# A scene for the capture test-boot keeps of QEMU's HDA, played with
# audioplay through audiod; tools/check-mix.c measures it on the host.
#   - A marker, 3 kHz at half scale for half a second, which the check
#     finds and measures the others against.
#   - Two clients at once for 1.5 s: 500 Hz at a quarter of full scale,
#     48 kHz stereo 16-bit; and 1250 Hz, also a quarter, from a 44.1 kHz
#     mono float file played at -6.02 dB (half). Mixed: 500 Hz at half
#     the marker, and 1250 Hz at a quarter.
#   - 700 Hz for 5 s; beside it 900 Hz for 3 s, its client stopped
#     (SIGSTOP) for a second after the first: the 900 Hz drops out while
#     the 700 Hz plays on, then comes back.

set -e
d=/tmp/mixscene
gen=/usr/tests/wavgen
mkdir -p $d
$gen -f 3000 -a 0.5 -t 500 $d/marker.wav
$gen -f 500 -t 1500 $d/a.wav
$gen -r 44100 -c 1 -b 32 -F -f 1250 -t 1500 $d/b.wav
$gen -f 700 -t 5000 $d/c.wav
$gen -f 900 -t 3000 $d/d.wav
audioctl -l 0 -M
audioplay $d/marker.wav
audioplay $d/a.wav &
a=$!
audioplay -l -6.02 $d/b.wav
wait $a
audioplay $d/c.wav &
c=$!
audioplay $d/d.wav &
p=$!
sleep 1
kill -STOP $p
sleep 1
kill -CONT $p
wait $p
wait $c

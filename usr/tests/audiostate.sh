#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-27
# SPDX-License-Identifier: MIT
#
# audiod's state, run by utiltest.sh as root on test-boot, after the
# mixing scene: a device's level and mute kept across a restart of the
# server, and the device chosen taken up when it is plugged in while
# another plays. QEMU plugs and unplugs a USB audio device when this
# says so on the console (test-boot's QEMU_MONITOR); the HDA is unit 0,
# its recording side 1, so the USB device is 2.

state=/var/db/audiod/state

fail() {
        echo "audiostate: $*"
        audioctl
        exit 1
}

# Up to 15 seconds for a shell condition.
until_true() {
        i=0
        until eval "$1"; do
                i=$((i + 1))
                [ $i -lt 15 ] || return 1
                sleep 1
        done
}

say() {
        echo "audiostate: $*" >/dev/console
}

# A level and mute, written to the state and kept by a restart.
audioctl -u 0 -l -12 -m || fail "setting the level"
grep -q '^level hda -1200 1$' $state || fail "the state: $(cat $state)"
/etc/rc.d/audiod restart >/dev/null 2>&1 || fail "the restart"
# (The old server may hold the HDA a moment yet: wait for it listed.)
until_true 'audioctl 2>/dev/null | grep -q "^0 hda "' ||
    fail "audiod not back"
audioctl | grep -q '^0 hda -12.00 dB muted ' ||
    fail "the level after the restart"
audioctl -u 0 -l 0 -M || fail "the level back"

# The USB device, chosen with a level of its own on its hardware.
say "plug the USB audio device"
until_true 'audioctl | grep -q "^2 uaudio "' || fail "no uaudio"
audioctl | grep -q '^2 uaudio .* dB ([^,]*)$' || fail "no hardware level"
audioctl -u 2 -l -20 || fail "the uaudio level"
uaudio=$(audioctl | grep '^2 uaudio ')
audioctl -d 2 || fail "choosing uaudio"
grep -q '^device uaudio$' $state || fail "the choice: $(cat $state)"

# Gone, the HDA plays; back, it is taken up while the player plays on.
say "unplug the USB audio device"
until_true '! audioctl | grep -q "^2 uaudio "' || fail "uaudio not gone"
/usr/tests/wavgen -t 20000 /tmp/audiostate.wav
audioplay -l -90 /tmp/audiostate.wav &
player=$!
until_true 'audioctl | grep -q "^0 hda .* playing$"' ||
    fail "the HDA not playing"
say "plug it again"
until_true 'audioctl | grep -q "^2 uaudio .* playing$"' ||
    fail "uaudio not taken up"
kill -0 $player 2>/dev/null || fail "the player stopped"
[ "$(audioctl | grep '^2 uaudio ' | sed 's/ playing$//')" = "$uaudio" ] ||
    fail "the uaudio level not kept"
kill $player
wait $player >/dev/null 2>&1

audioctl -d 0 || fail "choosing the HDA again"
rm -f /tmp/audiostate.wav
echo "audiostate: ok"

#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# In the guest of tools/sysinstall-test.sh: an upgrade across restarts,
# a stage a run, driven by usr/tests/sysinstall.script. The release is
# beside this file; its number is in "build". Prints "stage N: ok" or
# what failed.
#
# usage: sysinstall-boot.sh stage
#

here=${0%/*}
build=$(cat "$here/build")
rel=$here/release
failed=0

fail() {
        echo "sysinstall-boot: $*"
        failed=1
}

ok() {                  # what, command ...
        what=$1
        shift
        "$@" || fail "$what"
}

old() {                 # the system before the upgrade
        ok "$1: clean" sysinstall -v
        ok "$1: no new file" test ! -e /usr/share/misc/next
        ok "$1: the old licence" test -f /usr/share/licenses/stty/NOTICE
        ok "$1: old profile" sh -c '! grep -q "^# next" /etc/profile'
        ok "$1: hosts kept" grep -q '^# mine' /etc/hosts
        ok "$1: xbps agrees" sh -c "xbps-query -l | grep -q ' world-'"
}

new() {                 # and after it
        ok "$1: clean" sysinstall -v
        ok "$1: every fileset is new" sh -c \
            "test \$(sysinstall -l | grep -c ' $build ') -eq \$(sysinstall -l | wc -l)"
        ok "$1: new file" grep -q next /usr/share/misc/next/soft
        ok "$1: hard link" test /usr/share/misc/next/deep/file -ef /usr/share/misc/next/hard
        ok "$1: ex is vi" test /usr/bin/ex -ef /usr/bin/vi
        ok "$1: old directory gone" test ! -e /usr/share/licenses/stty
        ok "$1: new profile" grep -q '^# next' /etc/profile
        ok "$1: hosts kept" grep -q '^# mine' /etc/hosts
        ok "$1: hosts not replaced" sh -c '! grep -q "^# next" /etc/hosts'
        ok "$1: hosts beside" grep -q '^# next' /etc/hosts.new
        ok "$1: a removed file stays so" test ! -e /etc/rc.d/ntpdate
        ok "$1: nothing left staged" test ! -e /var/adm/staging
        ok "$1: the old system is kept" test -f /var/adm/previous/plan
}

case $1 in
1)      # The keys, the administrator's changes, and refusals.
        echo "# mine" >> /etc/hosts
        old before
        rm /etc/rc.d/ntpdate
        mkdir /var/tmp/release
        ln -s "$here"/release/* /var/tmp/release/ || fail "links"
        rel=/var/tmp/release
        sysinstall -u -r $rel 2>/dev/null && fail "an unsigned release"
        cd /var/tmp || exit 1
        signify -G -n -p key.pub -s key.sec || fail "signify -G"
        signify -S -s key.sec -m "$here/release/release" -x $rel/release.sig ||
            fail "signify -S"
        sysinstall -u -r $rel 2>/dev/null && fail "an unknown key"
        cp key.pub /usr/share/sysinstall/keys/
        sysinstall -b 2>/dev/null && fail "back to nothing"
        sysinstall -d world 2>/dev/null && fail "world deleted"
        ;;
2)      # Staged, forgotten, and staged again; nothing changes yet.
        rel=/var/tmp/release
        ok "stage" sysinstall -u -r $rel
        sysinstall -u -r $rel 2>/dev/null && fail "staged twice"
        sysinstall -d ukiyoe 2>/dev/null && fail "deleted while staged"
        ok "forget" sysinstall -c
        ok "forgotten" test ! -e /var/adm/staging
        ok "mount" mount /stand/efi
        ok "the menu is back" sh -c '! grep -q upgrade= /stand/efi/boot/limine/limine.conf'
        ok "one kernel" test "$(ls /stand/efi/boot | grep -c belka)" -eq 1
        ok "umount" umount /stand/efi
        ok "stage again" sysinstall -u -r $rel
        old staged
        # Choose the old kernel, the second entry, as the menu would.
        conf=/stand/efi/boot/limine/limine.conf
        mount /stand/efi
        ok "two kernels" test "$(ls /stand/efi/boot | grep -c belka)" -eq 2
        { echo "default_entry: 2"; cat $conf; } > /var/tmp/conf
        cp /var/tmp/conf $conf
        cat $conf
        umount /stand/efi
        ;;
3)      # The old kernel was booted: nothing has changed.
        ok "still staged" test -f /var/adm/staging/state
        old "the old kernel"
        mount /stand/efi
        sed 1d /var/tmp/conf > /stand/efi/boot/limine/limine.conf
        umount /stand/efi
        ;;
4)      new upgraded
        ok "stage the way back" sysinstall -b
        ;;
5)      old back
        ok "nothing staged" test ! -e /var/adm/staging
        ok "and forward again" sysinstall -b
        ;;
6)      new "forward again"
        ok "ukiyoe deleted" sysinstall -d ukiyoe
        ok "and gone" test ! -e /usr/bin/ukiyoe
        ok "its directory too" test ! -e /usr/share/ukiyoe
        sysinstall -b 2>/dev/null && fail "back past a deletion"
        ok "ukiyoe installed" sysinstall -i -r /var/tmp/release ukiyoe
        ok "all well" sysinstall -v
        ok "back again" sysinstall -b
        ok "forgotten" sysinstall -c
        ok "but still kept" test -f /var/adm/previous/plan
        ;;
7)      # A new root on the third disk, vd1: an empty XFS on vd1p2, and an
        # ESP with nothing to boot on vd1p1.
        rel=/var/tmp/release
        sysinstall -i -r $rel -n /dev/vd1p1 world 2>/dev/null &&
            fail "a root on FAT"
        sysinstall -i -r $rel -n vd1 world 2>/dev/null && fail "a whole disk"
        sysinstall -d -n vd1p2 world 2>/dev/null && fail "nothing to delete"
        ok "nothing left mounted by a refusal" sh -c '! grep -q vd1 /etc/mnttab'
        # The options after the filesets, as in an installer's words.
        ok "installed" sysinstall -i kernel world -r $rel -n /dev/vd1p2
        ok "nothing left mounted" sh -c '! grep -q vd1 /etc/mnttab'
        ok "this system untouched" sysinstall -v
        ok "theirs" test "$(sysinstall -l -n vd1p2 | wc -l)" -eq 2
        ok "theirs clean" sysinstall -v -n vd1p2
        ok "and one more" sysinstall -i -r $rel -n vd1p2 ukiyoe
        sysinstall -d -n vd1p2 world 2>/dev/null && fail "their world deleted"
        ok "their ukiyoe deleted" sysinstall -d -n vd1p2 ukiyoe
        ok "and back" sysinstall -i -r $rel -n vd1p2 ukiyoe
        ok "upgraded at once" sysinstall -u -r $rel -n vd1p2
        mkdir -p /var/tmp/new /var/tmp/esp
        ok "mount it" mount /dev/vd1p2 /var/tmp/new
        ok "its root" grep -q "^/dev/vd1p2[[:space:]]*-[[:space:]]*/[[:space:]]*xfs" \
            /var/tmp/new/etc/vfstab
        ok "its ESP" grep -q "^/dev/vd1p1[[:space:]].*/stand/efi[[:space:]]*dosfs" \
            /var/tmp/new/etc/vfstab
        ok "nothing staged there" test ! -e /var/tmp/new/var/adm/staging
        ok "mount its ESP" mount /dev/vd1p1 /var/tmp/esp
        ok "the kernel" cmp /var/tmp/new/stand/belka /var/tmp/esp/boot/belka
        ok "the loader" cmp /var/tmp/new/stand/BOOTX64.EFI \
            /var/tmp/esp/EFI/BOOT/BOOTX64.EFI
        conf=/var/tmp/esp/boot/limine/limine.conf
        ok "the menu" grep -q "cmdline: root=vd1p2$" $conf
        ok "what was there" test -f /var/tmp/esp/README
        # So that its halt ends the test.
        sed 's/root=vd1p2$/root=vd1p2 debugexit/' $conf > /var/tmp/conf
        cp /var/tmp/conf $conf
        umount /var/tmp/esp
        umount /var/tmp/new
        ;;
8)      # The new root, booted by itself.
        ok "on vd1p2" sh -c "awk '\$2 == \"/\" && \$1 ~ /vd1p2/' /etc/mnttab | grep -q ."
        ok "clean" sysinstall -v
        ok "three filesets" test "$(sysinstall -l | wc -l)" -eq 3
        ok "all of the release" test \
            "$(sysinstall -l | grep -c " $build ")" -eq 3
        ok "its ESP" mount /stand/efi
        ok "its menu" grep -q root=vd1p2 /stand/efi/boot/limine/limine.conf
        umount /stand/efi
        ;;
esac
[ $failed -eq 0 ] && echo "stage $1: ok"

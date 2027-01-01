#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-14
# SPDX-License-Identifier: MIT
#
# The utilities (ksenon-utils) on Belka, run by usr/tests/boottest as
# root on the booted test image. It uses nothing but the utilities and
# the shell (mksh), and looks most at what rests on Belka's own calls:
# df (statvfs, /dev/mnttab), touch (utimensat), nice, tty (ttyname),
# chown, ln, and the device numbers ls shows; then the other programs:
# terminfo, ed, sed, grep, awk, ex and ps. The utilities' own suite runs
# on GNU/Linux.
#
# Prints "utiltest: N failures" and exits with N.

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH
LC_ALL=C
TZ=UTC0
export LC_ALL TZ

fail=0
pass=0

# check NAME EXPECTED COMMAND...: the command's output, with its last
# newline removed, must be EXPECTED, and its status 0.
check() {
        name=$1
        want=$2
        shift 2
        got=$("$@" 2>&1)
        st=$?
        if [ "$st" -eq 0 ] && [ "$got" = "$want" ]; then
                pass=$((pass + 1))
        else
                fail=$((fail + 1))
                echo "utiltest: FAIL $name: status $st, want [$want], got [$got]"
        fi
}

# status NAME EXPECTED COMMAND...: only the exit status counts.
status() {
        name=$1
        want=$2
        shift 2
        diagnostics=$("$@" 2>&1)
        st=$?
        if [ "$st" -eq "$want" ]; then
                pass=$((pass + 1))
        else
                fail=$((fail + 1))
                echo "utiltest: FAIL $name: status $st, want $want"
                printf '%s\n' "$diagnostics"
        fi
}

# The words of a command's output, one per line, for picking fields.
field() {
        n=$1
        shift
        set -- $("$@")
        eval "echo \${$n}"
}

work=/tmp/utiltest.$$
mkdir "$work" || { echo "utiltest: cannot make $work"; exit 1; }
cd "$work" || exit 1
umask 022

# Text.
check echo "a b" echo a b
check printf "x-5-0a" printf '%s-%d-%02x' x 5 10
check basename "c" basename /a/b/c.txt .txt
check dirname "/a/b" dirname /a/b/c
check expr "7" expr 3 + 4
status true 0 true
status false 1 false
printf 'pear\napple\npear\nfig\n' > fruit
check cat "pear
apple
pear
fig" cat fruit
check sort "apple
fig
pear
pear" sort fruit
check "sort | uniq -c" "1 apple
1 fig
2 pear" sh -c 'sort fruit | uniq -c'
check "wc -l" "4" sh -c 'wc -l < fruit'
check head "pear" head -n 1 fruit
check tail "fig" tail -n 1 fruit
check cut "ea" sh -c 'head -n 1 fruit | cut -c 2-3'
printf 'a\nb\n' > c1
printf 'b\nc\n' > c2
check comm "$(printf 'a\n\t\tb\n\tc')" comm c1 c2
check paste "$(printf 'a\tb\nb\tc')" paste c1 c2
check tr "PEAR" sh -c 'head -n 1 fruit | tr a-z A-Z'
check od " 61 62 0a" sh -c 'printf "ab\n" | od -An -tx1 | tr -s " "'
check dd "pe" sh -c 'dd if=fruit bs=1 count=2 2>/dev/null'
check tee "hi" sh -c 'echo hi | tee t1 >/dev/null && cat t1'
check env "FOO=bar" env -i FOO=bar /bin/env

# Files and directories.
check "mkdir -p, ls" "f" sh -c 'mkdir -p d/e && touch d/e/f && ls d/e'
check "cp, cmp" "" sh -c 'cp fruit f2 && cmp fruit f2'
check mv "f3" sh -c 'mv f2 f3 && ls f2 2>/dev/null; ls f3'
check "ln, links" "2" field 2 sh -c 'ln fruit hard && ls -l hard'
status "ln -s" 0 sh -c 'ln -s fruit soft && test -h soft'
check "chmod, ls -l" "-rw-r-----" field 1 sh -c 'chmod 640 fruit && ls -l fruit'
check "chown, ls -n" "100 100" sh -c 'chown 100:100 fruit && set -- $(ls -n fruit) && echo $3 $4'
check chgrp "0" sh -c 'chgrp 0 fruit && set -- $(ls -n fruit) && echo $4'
status mkfifo 0 sh -c 'mkfifo fifo && test -p fifo'
status du 0 du -s d
check "rm -r" "gone" sh -c 'rm -r d && test ! -d d && echo gone'
check rmdir "" sh -c 'mkdir x && rmdir x'
check pwd "$work" pwd

# Times: touch -t through utimensat, as ls -l shows them.
check "touch -t" "Jan 1 2010" sh -c 'touch -t 201001011200 t1 && set -- $(ls -l t1) && echo $6 $7 $8'
check "touch -r" "Jan 1 2010" sh -c 'touch -r t1 t2 && set -- $(ls -l t2) && echo $6 $7 $8'

# The mount table and statvfs.
check "mnttab root" "/dev/vd0 / ext2fs" sh -c 'set -- $(head -n 1 /etc/mnttab) && echo $1 $2 $3'
check "df -P /" "/" sh -c 'set -- $(df -P / | tail -n 1) && echo $6'
check "df -P /dev" "/dev" sh -c 'set -- $(df -P /dev | tail -n 1) && echo $6'
status "df blocks" 0 sh -c 'set -- $(df -P / | tail -n 1) && test "$2" -gt 0 && test "$4" -gt 0'

# mount and umount (mount(2), umount(2)): /etc/rc mounted /tmp from
# /etc/vfstab; the boot test's second disk, vd1, is blank ext2.
check "vfstab: /tmp" "swap /tmp tmpfs" awk '$2 == "/tmp" { print $1, $2, $3 }' /etc/mnttab
check "/tmp mode" "drwxrwxrwt" field 1 ls -ld /tmp
check "mount lists" "/ on /dev/vd0 read/write" sh -c 'mount | head -n 1 | { read m on s rw rest; echo $m $on $s $rw; }'
check "ls -l vd1" "b 6, 1" sh -c 'set -- $(ls -l /dev/vd1) && echo ${1%${1#?}} $5 $6'
status "mount vd1" 0 mount /dev/vd1 /mnt
check "mnttab vd1" "/dev/vd1 /mnt ext2fs rw" awk '$1 == "/dev/vd1" { print $1, $2, $3, $4 }' /etc/mnttab
check "df vd1" "/dev/vd1 /mnt" sh -c 'set -- $(df -P /mnt | tail -n 1) && echo $1 $6'
check "write on vd1" "on vd1" sh -c 'echo "on vd1" > /mnt/f && cat /mnt/f'
status "mount twice" 1 mount /dev/vd1 /mnt
status "mount twice elsewhere" 1 sh -c 'mkdir -p /tmp/m2 && mount /dev/vd1 /tmp/m2'
status "mount the root again" 1 sh -c 'mkdir -p /tmp/m3 && mount -r /dev/vd0 /tmp/m3'
status "umount busy" 1 sh -c 'cd /mnt && umount /mnt'
status "umount" 0 umount /mnt
check "unmounted" "" awk '$1 == "/dev/vd1"' /etc/mnttab
status "mount -r" 0 mount -r /dev/vd1 /mnt
check "read-only kept" "on vd1" cat /mnt/f
status "write refused" 1 sh -c 'echo x > /mnt/g'
check "mount says ro" "read-only" sh -c 'mount | grep "^/mnt " | { read m on s ro rest; echo $ro; }'
status "umount by device" 0 umount /dev/vd1
status "mount tmpfs" 0 mount -F tmpfs swap /mnt
check "move across" "f" sh -c 'echo z > /tmp/acrossf && mv /tmp/acrossf /mnt/f && ls /mnt && test ! -e /tmp/acrossf'
status "umount tmpfs" 0 umount /mnt
status "mount no type" 1 mount swap /mnt
status "mount not a disk" 1 mount -F ext2fs /dev/null /mnt

# lofs, the loopback file system (bind mounts): a directory on the ext2
# disk shown again in /tmp (tmpfs), read and write and read-only; then a
# tree of loopback mounts that a chroot runs dynamic programs in, their
# run-time linker and libc mapped through read-only views of the root.
status "mount vd1 for lofs" 0 mount /dev/vd1 /mnt
rm -rf /mnt/lsrc
mkdir -p /mnt/lsrc/sub /tmp/lb /tmp/lbro
echo ext2 > /mnt/lsrc/f
status "mount lofs" 0 mount -F lofs /mnt/lsrc /tmp/lb
check "mnttab lofs" "/mnt/lsrc /tmp/lb lofs rw" awk '$3 == "lofs" { print $1, $2, $3, $4 }' /etc/mnttab
check "lofs read" "ext2" cat /tmp/lb/f
check "lofs ls" "f sub" sh -c 'echo $(ls /tmp/lb)'
check "lofs write" "via lofs" sh -c 'echo "via lofs" > /tmp/lb/g && cat /mnt/lsrc/g'
check "lofs sees a remove" "gone" sh -c 'rm /mnt/lsrc/g && { test -e /tmp/lb/g || echo gone; }'
check "lofs mv" "h" sh -c 'echo h > /tmp/lb/h1 && mv /tmp/lb/h1 /tmp/lb/sub/h && cat /mnt/lsrc/sub/h'
check "lofs inode" "same" sh -c 'set -- $(ls -i /tmp/lb/f) $(ls -i /mnt/lsrc/f) && test "$1" = "$3" && echo same'
check "df lofs" "/tmp/lb" sh -c 'set -- $(df -P /tmp/lb | tail -n 1) && echo $6'
check "lofs: pwd -P" "/tmp/lb/sub" sh -c 'cd -P /tmp/lb/sub && /bin/pwd -P'
check "lofs ..: out to /tmp" "/tmp" sh -c 'cd -P /tmp/lb/sub && cd -P ../.. && /bin/pwd -P'
status "umount under lofs" 1 umount /mnt
status "lofs onto itself" 1 mount -F lofs /mnt/lsrc /mnt/lsrc/sub
status "lofs below itself, through itself" 1 mount -F lofs /mnt/lsrc /tmp/lb/sub
status "lofs relative" 1 mount -F lofs lsrc /tmp/lbro
status "lofs of a file" 1 mount -F lofs /mnt/lsrc/f /tmp/lbro
status "lofs busy" 1 sh -c 'cd /tmp/lb/sub && umount /tmp/lb'
status "mount lofs ro" 0 mount -F lofs -o ro /mnt/lsrc /tmp/lbro
check "lofs ro read" "ext2" cat /tmp/lbro/f
check "lofs ro: no write" "refused" sh -c '{ echo x >> /tmp/lbro/f; } 2>/dev/null || echo refused'
check "lofs ro: no create" "refused" sh -c '{ echo x > /tmp/lbro/new; } 2>/dev/null || echo refused'
check "lofs ro: no rm" "refused" sh -c 'rm -f /tmp/lbro/f 2>/dev/null; test -f /tmp/lbro/f && echo refused'
check "lofs ro: no mkdir" "refused" sh -c 'mkdir /tmp/lbro/d 2>/dev/null || echo refused'
check "lofs ro: mount says" "read-only" sh -c 'mount | grep "^/tmp/lbro " | { read m on s ro rest; echo $ro; }'
check "lofs ro: changes underneath" "ok" sh -c 'echo ok > /mnt/lsrc/f2 && cat /tmp/lbro/f2'
status "umount lofs ro" 0 umount /tmp/lbro
croot=/tmp/lofsroot
mkdir -p $croot/usr/lib64 $croot/usr/bin $croot/data
ln -s usr/bin $croot/bin
status "lofs: libraries" 0 mount -F lofs -o ro /usr/lib64 $croot/usr/lib64
status "lofs: programs" 0 mount -F lofs -o ro /usr/bin $croot/usr/bin
status "lofs: data" 0 mount -F lofs /mnt/lsrc $croot/data
check "chroot: dynamic cat through lofs" "ext2" chroot $croot /bin/cat /data/f
check "chroot: pwd -P in lofs" "/data/sub" chroot $croot /bin/sh -c 'cd -P /data/sub && /bin/pwd -P'
check "chroot: ls of /" "bin data usr" sh -c "echo \$(chroot $croot /bin/ls /)"
check "chroot: .. stops at its root" "bin data usr" sh -c "echo \$(chroot $croot /bin/ls /data/../../..)"
check "chroot: writes through lofs" "in chroot" sh -c "chroot $croot /bin/sh -c 'echo in chroot > /data/c' && cat /mnt/lsrc/c"
check "chroot: read-only view" "refused" chroot $croot /bin/sh -c 'exec 2>&-; { echo x > /usr/lib64/x; } || echo refused'
status "chroot: no outside" 1 chroot $croot /bin/cat /etc/passwd
status "chroot: umount busy" 1 sh -c "chroot $croot /bin/sh -c 'cd /data && /usr/bin/sleep 3' & sleep 1; umount $croot/data"
sleep 3
status "umount lofs: data" 0 umount $croot/data
status "umount lofs: programs" 0 umount $croot/usr/bin
status "umount lofs: libraries" 0 umount $croot/usr/lib64
status "umount lofs" 0 umount /tmp/lb
check "lofs gone" "" awk '$3 == "lofs"' /etc/mnttab
check "lofs: covered again" "" ls /tmp/lb
rm -rf $croot /tmp/lb /tmp/lbro /mnt/lsrc
status "umount vd1 after lofs" 0 umount /mnt

# bindroot: a root of loopback mounts for a user of the group build,
# as xbps-src's chroot style (belka.sh) uses it; test is in build, and
# test2 is not. sid is a set-user-ID root copy of id in the user's root.
br=/tmp/brt
mkdir -p $br/root/usr/lib64 $br/root/usr/bin $br/root/src $br/root/cache \
    $br/root/etc $br/src $br/cache $br/xtra $br/secret
ln -s usr/bin $br/root/bin
ln -s /etc $br/root/evil
echo source > $br/src/f
echo extra > $br/xtra/e
cp /usr/bin/id $br/root/sid
chown -R test $br
chown root $br/root/sid $br/secret
chmod 4755 $br/root/sid
chmod 700 $br/secret
BR="/usr/sbin/bindroot -r /usr/lib64:/usr/lib64 -r /usr/bin:/usr/bin"
check "bindroot mode" "-rwsr-x--- root build" sh -c 'set -- $(ls -l /usr/sbin/bindroot) && echo $1 $3 $4'
status "bindroot: not for others" 126 su test2 -c "$BR $br/root /bin/true"
check "bindroot: as the caller" "100" su test -c "$BR $br/root /bin/id -u"
check "set-user-ID outside" "0" su test -c "$br/root/sid -u"
check "bindroot: nosuid" "100" su test -c "$BR $br/root /sid -u"
check "bindroot: source read" "source" su test -c "$BR -r $br/src:/src $br/root /bin/cat /src/f"
check "bindroot: source read-only" "refused" su test -c "$BR -r $br/src:/src $br/root /bin/sh -c 'exec 2>&-; { echo x > /src/g; } || echo refused'"
check "bindroot: cache written" "built" sh -c "su test -c \"$BR -b $br/cache:/cache $br/root /bin/sh -c 'echo built > /cache/out'\" && cat $br/cache/out"
check "bindroot: root written" "in root" sh -c "su test -c \"$BR $br/root /bin/sh -c 'echo in root > /etc/r'\" && cat $br/root/etc/r"
check "bindroot: a link stays inside" "built" su test -c "$BR -b $br/cache:/evil $br/root /bin/cat /etc/out"
status "bindroot: unreadable source" 125 su test -c "$BR -r $br/secret:/src $br/root /bin/true"
status "bindroot: .. refused" 125 su test -c "$BR -b $br/cache:/src/../cache $br/root /bin/true"
status "bindroot: command's status" 3 su test -c "$BR $br/root /bin/sh -c 'exit 3'"
status "bindroot: not found" 127 su test -c "$BR $br/root /nonexistent"
check "bindroot: mnttab" "/var/run/bindroot/100.P rw,nosuid /var/run/bindroot/100.P/src ro,nosuid /var/run/bindroot/100.P/usr/bin ro,nosuid /var/run/bindroot/100.P/usr/lib64 ro,nosuid" sh -c "su test -c \"$BR -r $br/src:/src $br/root /bin/sleep 2\" & sleep 1; echo \$(grep bindroot /etc/mnttab | cut -f2,4 | sed 's/100\.[0-9]*/100.P/' | sort); wait"
check "bindroot: all unmounted" "" sh -c 'grep bindroot /etc/mnttab; ls /var/run/bindroot'
check "bindroot: busy, left" "left" sh -c "su test -c \"$BR -b $br/cache:/cache $br/root /bin/sh -c 'cd /cache && exec >&- 2>&- && /usr/bin/sleep 14 &'\" 2>&1 | grep -q 'left mounted' && echo left"
status "bindroot -u: busy" 1 su test -c "/usr/sbin/bindroot -u $br/root"
sleep 5
status "bindroot -u" 0 su test -c "/usr/sbin/bindroot -u $br/root"
check "bindroot -u: all gone" "" sh -c 'grep bindroot /etc/mnttab; ls /var/run/bindroot'
check "xbps-src style" "source extra built devnull proc" su test -c "/usr/share/xbps-src/chroot-style/belka.sh $br/root $br/src $br/cache '-b $br/xtra:/xtra' /bin/sh -c 'echo \$(cat /void-packages/f /xtra/e /host/out) \$(echo x > /dev/null && echo devnull) \$(test -f /proc/1 && echo proc)'"
check "xbps-src style: the system's base, read-only" "/usr/sbin/bindroot refused no homes" su test -c "/usr/share/xbps-src/chroot-style/belka.sh $br/root $br/src '' '' /bin/sh -c 'exec 2>&-; echo \$(ls /usr/sbin/bindroot) \$({ echo x > /usr/bin/x; } || echo refused) \$(test -e /usr/people || echo no homes)'"
check "xbps-src style: unmounted" "" sh -c 'grep bindroot /etc/mnttab; ls /var/run/bindroot'
rm -rf $br
check "chroot manual page" "" mandoc -Tlint -Wwarning /usr/share/man/man8/chroot.8 /usr/share/man/man8/mount.8 /usr/share/man/man8/bindroot.8

# getopt(1): options first, quoted for eval, as xbps-src uses it.
check "getopt" " -a -b 'two words' -c -- 'file'" getopt ab:c file -a -b "two words" -c
check "getopt grouped, attached" " -a -c -b 'X' -- '-a'" getopt ab:c -acbX -- -a
check "getopt +: in order" " -- 'x' '-a'" getopt +ab x -a
check "getopt quotes" "[-b][it's][--][a  b][]" sh -c 'eval set -- "$(getopt b: -b "it'\''s" "a  b" "")"; printf "[%s]" "$@"'
status "getopt unknown" 1 getopt a -z
status "getopt no argument" 1 getopt b: -b
status "getopt usage" 2 getopt
check "getopt manual page" "" mandoc -Tlint -Wwarning /usr/share/man/man1/getopt.1

# zsh: the shell itself, its linked-in modules, its function library,
# and the bash-like ways xbps-src uses it (emulate ksh, $functions,
# =~ with BASH_REMATCH, getopt and eval).
check "zsh version" "5.9" zsh -fc 'print -r -- $ZSH_VERSION'
check "zsh substitution" "hi there" zsh -fc 'x=$(echo hi); y=`echo there`; print -r -- "$x $y"'
check "zsh pipeline" "B" zsh -fc 'echo a | tr a-z A-Z | tr A b | tr b B'
check "zsh process substitution" "a b" zsh -fc 'print -r -- $(cat <(echo a) <(echo b))'
check "zsh echo into a pipe" "one two" sh -c "zsh -fc 'echo one > /dev/null; echo one two | { read -r a; print -r -- \$a; }' 2>&1"
check "zsh arithmetic" "42 8" zsh -fc 'integer n=6; print $((n * 7)) $(( 2 ** 3 ))'
check "zsh arrays" "c 3 a b" zsh -fc 'a=(a b c); print $a[-1] ${#a} ${a[1,2]}'
check "zsh glob" "/usr/bin/zsh" zsh -fc 'print /usr/bin/zs[h]'
check "zsh background job" "done 3" zsh -fc 'sh -c "exit 3" & wait $!; print done $?'
check "zsh trap" "in out" zsh -fc 'trap "print out" EXIT; print -n "in "'
check "zsh signal names" "HUP INT KILL TERM" zsh -fc 'print $signals[2] $signals[3] $signals[10] $signals[16]'
check "zsh ksh emulation" "x 2" zsh -fc 'emulate -R ksh; setopt KSH_ARRAYS; a=(x y); print ${a[0]} ${#a[@]}'
check "zsh \$functions" "f1 f2" zsh -fc 'f1() { :; }; f2() { :; }; print ${(ko)functions[(I)f*]}'
check "zsh BASH_REMATCH" "abc b" zsh -fc 'setopt BASH_REMATCH; [[ xabcx =~ a(b)c ]] && print $BASH_REMATCH[1] $BASH_REMATCH[2]'
check "zsh regex module" "yes" zsh -fc 'zmodload zsh/regex; [[ abc -regex-match ^a.c$ ]] && print yes'
check "zsh getopt and eval" "[-b][a b][--][f]" zsh -fc 'eval set -- $(getopt b: -b "a b" f); printf "[%s]" "$@"'
check "zsh zstat" "4" zsh -fc 'zmodload zsh/stat; print abc > s; zstat +size s'
check "zsh ulimit" "64" zsh -fc 'ulimit -S -n 64; ulimit -n'
check "zsh datetime" "1" zsh -fc 'zmodload zsh/datetime; (( EPOCHSECONDS > 1700000000 )) && print 1'
check "zsh terminfo" "80" zsh -fc 'zmodload zsh/terminfo; TERM=vt100; print $terminfo[cols]'
check "zsh compinit" "ok" zsh -fc 'autoload -Uz compinit && compinit -u -d ./zcompdump && (( $+_comps[ls] )) && print ok'
status "zsh manual page" 0 sh -c 'MANPAGER=cat man zsh | grep "the Z shell" > /dev/null'

# pkgconf, as pkg-config: a package in a directory of its own, one that
# requires it, and the system directories left out of the flags.
mkdir -p $work/pc
cat > $work/pc/foo.pc <<'PC'
prefix=/opt
libdir=${prefix}/lib
includedir=${prefix}/include

Name: foo
Description: test package
Version: 1.2.3
Libs: -L${libdir} -lfoo
Cflags: -I${includedir}/foo -DFOO
PC
cat > $work/pc/bar.pc <<'PC'
Name: bar
Description: needs foo
Version: 0.1
Requires: foo >= 1.0
Libs: -L/usr/lib64 -lbar
Cflags: -I/usr/include
PC
check "pkgconf version" "2.5.1" pkgconf --version
check "pkg-config is pkgconf" "2.5.1" pkg-config --version
check "pkg-config modversion" "1.2.3" env PKG_CONFIG_PATH=$work/pc pkg-config --modversion foo
check "pkg-config libs" "-L/opt/lib -lfoo" env PKG_CONFIG_PATH=$work/pc pkg-config --libs foo
check "pkg-config requires" "-I/opt/include/foo -DFOO -lbar -L/opt/lib -lfoo" env PKG_CONFIG_PATH=$work/pc pkg-config --cflags --libs bar
status "pkg-config version check" 0 env PKG_CONFIG_PATH=$work/pc pkg-config --atleast-version=1.2 foo
status "pkg-config version too old" 1 env PKG_CONFIG_PATH=$work/pc pkg-config "foo >= 2"
status "pkg-config missing package" 1 env PKG_CONFIG_PATH=$work/pc pkg-config --exists nosuch
check "pkg-config search path" "/opt/lib/pkgconfig:/opt/share/pkgconfig:/usr/lib64/pkgconfig:/usr/share/pkgconfig" pkg-config --variable=pc_path pkg-config
status "pkgconf manual page" 0 sh -c 'MANPAGER=cat man pkg-config | grep "a system for configuring build" > /dev/null'

# A byte the C locale has no character for, through grep -i (NetBSD's
# regex once sign-extended it and read far outside a set) and as a
# character of its own; and man, which in the C locale writes ASCII.
check "grep -i past 0xA0" "1" sh -c 'printf "a\240b\n" | grep -i x; echo $?'
check "grep -i beside 0xA0" "1" sh -c 'printf "The PKGconf\240x\n" | grep -ci pkgconf'
check "grep dot over 0xA0" "1" sh -c 'printf "a\240b\n" | grep -ci "a.b"'
check "grep 0xA0 in a bracket" "1" sh -c "printf 'a\240b\n' | grep -c '[$(printf '\240')]'"
status "man -i through grep" 0 sh -c 'MANPAGER=cat man pkg-config | grep -i "UTILITY exits 0 on success" > /dev/null'
check "man in ASCII" "0" sh -c 'MANPAGER=cat man pkg-config | LC_ALL=C tr -d "\000-\177" | wc -c | tr -d " "'

# The built-in UTF-8 locale, through NetBSD's regex built with NLS: a
# character of several bytes is one to a dot, a class and -i, in grep,
# its fast matcher and sed; in C it is still its bytes. A byte that is
# no character of UTF-8 is matched by no dot, and breaks nothing.
check "grep dot, UTF-8" "1" sh -c "printf '\303\251\n' | LC_ALL=C.UTF-8 grep -c '^.\$'"
check "grep dot, C" "1" sh -c "printf '\303\251\n' | LC_ALL=C grep -c '^..\$'"
check "grep dots, UTF-8" "1" sh -c "printf 'a\344\270\255b\n' | LC_ALL=en_US.UTF-8 grep -c 'a.b'"
check "grep -i, UTF-8" "1" sh -c "printf '\303\251\n' | LC_ALL=C.UTF-8 grep -ci \"\$(printf '\303\211')\""
check "grep class, UTF-8" "1" sh -c "printf '\303\251\n' | LC_ALL=C.UTF-8 grep -c '^[[:lower:]]\$'"
check "grep -o, UTF-8" "$(printf '\344\270\255')" sh -c "printf 'a\344\270\255b\n' | LC_ALL=C.UTF-8 grep -o '[^ab]'"
status "grep stray byte, UTF-8" 1 sh -c "printf 'a\240b\n' | LC_ALL=C.UTF-8 grep -ci 'a.b'"
check "sed dot, UTF-8" "X" sh -c "printf '\303\251\n' | LC_ALL=C.UTF-8 sed 's/./X/'"
check "sed dot, C" "X$(printf '\251')" sh -c "printf '\303\251\n' | LC_ALL=C sed 's/./X/'"
check "wc -m, UTF-8" "2" sh -c "printf '\303\251\n' | LC_ALL=C.UTF-8 wc -m | tr -d ' '"

# bsdtar (libarchive): archives in its formats, gzip through zlib, links
# and modes kept, what Belka's own tar (pax) made, regex substitution.
mkdir -p $work/la/src/sub $work/la/out
echo one > $work/la/src/a
echo two > $work/la/src/sub/b
chmod 751 $work/la/src/sub/b
ln -s a $work/la/src/link
ln $work/la/src/a $work/la/src/hard
long=$work/la/src/sub/$(printf 'n%.0s' 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 66 67 68 69 70 71 72 73 74 75 76 77 78 79 80 81 82 83 84 85 86 87 88 89 90 91 92 93 94 95 96 97 98 99 100 101 102 103 104 105 106 107 108 109 110)
echo long > $long
check "bsdtar version" "bsdtar 3.8.11" sh -c 'bsdtar --version | cut -d" " -f1,2'
status "bsdtar create gzip" 0 bsdtar -czf $work/la/t.tgz -C $work/la/src .
check "bsdtar sees gzip" "gzip compressed" sh -c "file -b $work/la/t.tgz | cut -d, -f1 | cut -c1-15"
check "bsdtar list" "5" sh -c "bsdtar -tzf $work/la/t.tgz | grep -v '/\$' | wc -l | tr -d ' '"
status "bsdtar extract" 0 bsdtar -xpf $work/la/t.tgz -C $work/la/out
status "bsdtar contents" 0 diff -r $work/la/src $work/la/out
check "bsdtar symlink" "a" readlink $work/la/out/link
check "bsdtar hard link" "2" sh -c "ls -l $work/la/out/a | awk '{print \$2}'"
check "bsdtar mode" "-rwxr-x--x" sh -c "ls -l $work/la/out/sub/b | cut -c1-10"
check "bsdtar long name" "long" cat $work/la/out/${long#$work/la/src/}
check "bsdtar reads pax's tar" "two" sh -c "cd $work/la/src && tar cf $work/la/p.tar sub && bsdtar -xOf $work/la/p.tar sub/b"
check "pax reads bsdtar's" "one" sh -c "bsdtar -cf $work/la/b.tar -C $work/la/src a && cd $work/la && rm -f a && tar xf b.tar && cat a"
check "bsdtar zip" "two" sh -c "bsdtar --format zip -cf $work/la/t.zip -C $work/la/src sub/b && bsdtar -xOf $work/la/t.zip sub/b"
check "bsdtar cpio" "one" sh -c "bsdtar --format newc -cf $work/la/t.cpio -C $work/la/src a && bsdtar -xOf $work/la/t.cpio a"
check "bsdtar substitution" "x/b" sh -c "bsdtar -cf - -C $work/la/src -s ',^sub/,x/,' sub/b | bsdtar -tf -"
check "bsdtar exclude" "a" sh -c "bsdtar -cf - -C $work/la/src --exclude sub --exclude link --exclude hard a sub link hard | bsdtar -tf -"
status "bsdtar manual page" 0 sh -c 'MANPAGER=cat man bsdtar | grep -i "manipulate tape archives" > /dev/null'

# xz and zstd: round trips, threads, their alternate names, damage
# found, and bsdtar compressing and reading through liblzma and libzstd.
mkdir -p $work/cz
awk 'BEGIN { for (i = 0; i < 20000; i++) print i, i * i, "the quick brown fox" }' > $work/cz/data
sum=$(cksum < $work/cz/data)
check "xz version" "xz (XZ Utils) 5.8.5" sh -c 'xz --version | head -n 1'
check "xz round trip" "$sum" sh -c "xz -c $work/cz/data | xz -dc | cksum"
check "xz threads" "$sum" sh -c "xz -T2 -6 -c $work/cz/data | unxz -c | cksum"
check "xz -T0" "$sum" sh -c "xz -T0 -c $work/cz/data | xzcat | cksum"
check "xz XZ_OPT" "$sum" sh -c "XZ_OPT=-9e xz -c $work/cz/data | xz -dc | cksum"
check "lzma format" "$sum" sh -c "lzma -c $work/cz/data | unlzma -c | cksum"
status "xz test" 0 sh -c "xz -k $work/cz/data && xz -t $work/cz/data.xz"
check "xz list" "1" sh -c "xz -l --robot $work/cz/data.xz | grep -c '^file'"
status "xz finds damage" 1 sh -c "dd if=$work/cz/data.xz bs=1 count=200 2>/dev/null | xz -t"
check "zstd version" "1.6.0" sh -c "zstd --version | sed 's/.* v\([0-9.]*\),.*/\1/'"
check "zstd round trip" "$sum" sh -c "zstd -q -c $work/cz/data | zstd -dc | cksum"
check "zstd -19" "$sum" sh -c "zstd -q -19 -c $work/cz/data | unzstd -c | cksum"
check "zstd threads" "$sum" sh -c "zstd -q -T2 -c $work/cz/data | zstdcat | cksum"
check "zstd -T0" "$sum" sh -c "zstd -q -T0 -c $work/cz/data | zstdcat | cksum"
status "zstd test" 0 sh -c "zstd -q -k $work/cz/data && zstd -q -t $work/cz/data.zst"
status "zstd finds damage" 1 sh -c "dd if=$work/cz/data.zst bs=1 count=100 2>/dev/null | zstd -q -t"
check "bsdtar xz" "$sum" sh -c "bsdtar -cJf $work/cz/t.txz -C $work/cz data && bsdtar -xOf $work/cz/t.txz data | cksum"
check "bsdtar zstd" "$sum" sh -c "bsdtar --zstd -cf $work/cz/t.tzst -C $work/cz data && bsdtar -xOf $work/cz/t.tzst data | cksum"
check "bsdtar reads xz's" "$sum" sh -c "cd $work/cz && tar cf - data | xz > p.txz && bsdtar -xOf p.txz data | cksum"
check "zstd reads bsdtar's" "$sum" sh -c "zstd -dc $work/cz/t.tzst | bsdtar -xOf - data | cksum"
check "bsdtar sees xz" "XZ compressed data" sh -c "file -b $work/cz/t.txz | cut -c1-18"
status "xz manual page" 0 sh -c 'MANPAGER=cat man unxz | grep -i "compress or decompress .xz" > /dev/null'
status "zstd manual page" 0 sh -c 'MANPAGER=cat man zstd | grep -i "zstandard" > /dev/null'

# The processor and memory counts sysconf gives (the kernel's sysconfig),
# against what the kernel said at boot, and the programs that use them.
cpus=$(dmesg | sed -n 's/^cpu: \([0-9]*\) of \([0-9]*\) processors running$/\1 \2/p' | tail -n 1)
pages=$(dmesg | awk '/^pages: [0-9]+ managed/ { p = $2 } /^reclaimed [0-9]+ KB of boot loader memory$/ { r = $2 } END { print p + r / 4 }')
check "sysconf: processors running" "${cpus% *}" getconf _NPROCESSORS_ONLN
check "sysconf: processors found" "${cpus#* }" getconf NPROCESSORS_CONF
check "sysconf: physical pages" "$pages" getconf _PHYS_PAGES
check "sysconf: exec's argument space" 262144 getconf ARG_MAX
# xargs fills command lines to ARG_MAX: what libc says must be what exec
# takes, environment and all.
mkdir /tmp/argmax
status "xargs: many names" 0 sh -c 'cd /tmp/argmax && i=0 &&
    while [ $i -lt 4000 ]; do : > a-name-of-some-length-for-xargs-$i; i=$((i+1)); done &&
    ls | xargs touch && ls | xargs rm'
status "xargs: every name went" 0 rmdir /tmp/argmax
status "sysconf: available pages" 0 sh -c 'a=$(getconf AVPHYS_PAGES) && [ "$a" -gt 0 ] && [ "$a" -le $(getconf PHYS_PAGES) ]'
check "xz: memory and threads" "$((pages * 4096)) ${cpus% *}" sh -c 'xz --robot --info-memory | awk -F "\t" "{ print \$1, \$6 }"'
check "zstd -T0: one worker each" "${cpus% *}" sh -c "zstd -T0 -vvvv -c $work/cz/data 2>&1 >/dev/null | sed -n 's/^Compressing with \([0-9]*\) worker threads *$/\1/p'"
check "xz -T0 round trip" "$sum" sh -c "xz -T0 -c $work/cz/data | xz -T0 -dc | cksum"
check "nproc" "${cpus% *}" sh -c 'unset OMP_NUM_THREADS OMP_THREAD_LIMIT; nproc'
check "nproc --all" "${cpus#* }" env OMP_NUM_THREADS=1 nproc --all
check "nproc --ignore" "$(( ${cpus% *} > 1 ? ${cpus% *} - 1 : 1 ))" nproc --ign 1
check "nproc never below 1" "1" nproc --ignore 1000
check "nproc OMP_NUM_THREADS" "7" env OMP_NUM_THREADS=7,2 nproc
check "nproc OMP_THREAD_LIMIT" "3" env OMP_NUM_THREADS=7 OMP_THREAD_LIMIT=3 nproc
check "nproc bad OMP_NUM_THREADS" "${cpus% *}" env OMP_NUM_THREADS=x nproc
status "nproc bad --ignore" 2 nproc --ignore=-1
status "nproc operand" 2 nproc 4
status "nproc manual page" 0 sh -c 'MANPAGER=cat man nproc | grep "number of processors available" > /dev/null'

# su: root becomes anyone without a password.
check "su as root" "test" su test -c 'id -un'

# passwd's ageing and its state (passwd -s), on test2; then as it was.
check "passwd -s" "test2 PS" sh -c 'set -- $(passwd -s test2) && echo $1 $2'
status "passwd -x -n -w" 0 passwd -n 0 -x 30 -w 7 test2
check "passwd -s ageing" "0 30 7" sh -c 'set -- $(passwd -s test2) && echo $4 $5 $6'
check "shadow fields" "0:30:7" sh -c 'awk -F: "\$1 == \"test2\" { print \$4 \":\" \$5 \":\" \$6 }" /etc/shadow'
status "passwd back" 0 passwd -n -1 -x -1 -w -1 test2
check "passwd -s again" "3" sh -c 'set -- $(passwd -s test2) && echo $#'

# The host name: the boot set it from /etc/myname (rc.d/hostname), and
# uname, sysinfo and hostname agree; root may change it.
check "hostname" "belkatest" hostname
check "uname -n" "belkatest" uname -n
check "hostname -s" "belka" sh -c 'hostname belka.example.org && hostname -s'
check "uname -n, set" "belka.example.org" uname -n
status "hostname back" 0 hostname belkatest

# rcorder: PROVIDE, REQUIRE, BEFORE and KEYWORD, as /etc/rc uses them.
mkdir rco
printf '# PROVIDE: c\n# REQUIRE: b\n' > rco/c
printf '# PROVIDE: a\n# KEYWORD: nostart\n' > rco/a
printf '# PROVIDE: b\n# REQUIRE: a\n' > rco/b
printf '# PROVIDE: z\n# BEFORE: a\n\necho # PROVIDE: ignored\n' > rco/z
check "rcorder" "rco/z rco/a rco/b rco/c" sh -c 'echo $(rcorder rco/c rco/a rco/b rco/z)'
check "rcorder -s" "rco/z rco/b rco/c" sh -c 'echo $(rcorder -s nostart rco/c rco/a rco/b rco/z)'
check "rcorder -k" "rco/a" sh -c 'echo $(rcorder -k nostart rco/c rco/a rco/b rco/z)'
check "rcorder: none" "rco/n" sh -c 'printf "# REQUIRE: nothing\n" > rco/n && rcorder rco/n 2>/dev/null'
printf '# PROVIDE: x\n# REQUIRE: y\n' > rco/x
printf '# PROVIDE: y\n# REQUIRE: x\n' > rco/y
status "rcorder: circle" 1 rcorder rco/x rco/y
check "rc.d order" "mountall terminfo local" sh -c 'echo $(rcorder -s nostart /etc/rc.d/* | sed "s,.*/,," | grep -e mountall -e terminfo -e local)'

# S-PF (rc.d/spf): the test image says spf=YES, so the boot loaded
# /etc/spf.conf before rc.d/network, and every test after this one runs
# under it. stop and start go round once; reload keeps it loaded.
check "rc.d order: spf" "spf network" sh -c 'echo $(rcorder -s nostart /etc/rc.d/* | sed "s,.*/,," | grep -x -e spf -e network)'
check "spf at boot" "default block, 10 rules" sh -c 'spfctl status | sed -n "1s/, [0-9]* fallback verdicts$//p"'
status "rc.d/spf check" 0 /etc/rc.d/spf check
check "rc.d/spf stop" "S-PF: disabled.
disabled" sh -c '/etc/rc.d/spf stop && spfctl status'
check "rc.d/spf start" "S-PF: /etc/spf.conf loaded." /etc/rc.d/spf start
check "rc.d/spf reload" "S-PF: /etc/spf.conf loaded." /etc/rc.d/spf reload
check "rc.d/spf status" "default block, 10 rules" sh -c '/etc/rc.d/spf status | sed -n "1s/, [0-9]* fallback verdicts$//p"'

# Devices, the terminal and processes.
check "ls -l console" "c 1, 0" sh -c 'set -- $(ls -l /dev/console) && echo ${1%${1#?}} $5 $6'
check "ls -l null" "2, 0" sh -c 'set -- $(ls -l /dev/null) && echo $5 $6'
check "tty console" "/dev/console" sh -c 'tty </dev/console'
status "tty not" 1 sh -c 'tty </dev/null'
status "nice -n 5" 0 nice -n 5 true
status "nice -n -5, root" 0 nice -n -5 true
check "nice runs it" "ran" nice -n 19 sh -c 'echo ran'
check "id -u" "0" id -u
check "uname -s" "Belka" uname -s
check "uname -r" "0.3" uname -r
check "uname -v" "CURRENT" uname -v
# terminfo: the database /etc/rc compiled, and its programs.
status "terminfo.cdb" 0 test -s /usr/share/misc/terminfo.cdb
check "tput clear" " 033 [ H 033 [ 2 J" sh -c 'tput -T xterm clear | od -An -c | tr -s " "'
check "tput cols" "80" tput -T vt100 cols
check "tput colors" "256" tput -T xterm-256color colors
check "clear" " 033 [ H 033 [ 2 J" sh -c 'TERM=xterm clear | od -An -c | tr -s " "'
check "infocmp" "vt100|vt100-am|dec vt100 (w/advanced video)," sh -c 'infocmp vt100 | head -n 2 | tail -n 1'
# The console's own: the keys its keyboards send, and color.
check "tput khome" " 033 O H" sh -c 'tput -T belka khome | od -An -c | tr -s " "'
check "tput kend" " 033 O F" sh -c 'tput -T belka kend | od -An -c | tr -s " "'
check "tput colors belka" "8" tput -T belka colors
check "console TERM" "belka" awk '$1 == "console" { print $4 }' /etc/ttys

# ed: write a file, change it, read it back.
check "ed" "hello
world" sh -c 'printf "a\nhello\nwurld\n.\n2s/u/o/\nw edfile\nq\n" | ed -s && cat edfile'
check "ed: line count" "12" sh -c 'printf "a\nhello\nworld\n.\nw edfile2\nq\n" | ed'

# sed, grep and awk (NetBSD's), over NetBSD's regex in the compat
# library.
printf 'alpha beta\nGamma delta\nepsilon\nbeta beta\n' > words
check "sed s///g" "alpha BETA
Gamma delta
epsilon
BETA BETA" sed 's/beta/BETA/g' words
check "sed -n p" "epsilon" sed -n '3p' words
check "sed -E backref" "beta alpha" sed -E -n '1s/^([a-z]+) ([a-z]+)$/\2 \1/p' words
check "sed y, d" "ALPHA BETA" sed -e '2,$d' -e 'y/abehlpt/ABEHLPT/' words
check "sed {}" "$(printf 'epsilon\nzeta')" sed -n -e '/^eps/{p' -e 's/.*/zeta/p' -e '}' words
check "sed -i" "one
TWO" sh -c 'printf "one\ntwo\n" > si && sed -i "s/two/TWO/" si && cat si'
check "sed -g \\|" "x" sh -c 'echo b | sed -g "s/a\\|b/x/"'
check grep "alpha beta
beta beta" grep beta words
check "grep -c -v" "2" grep -c -v beta words
check "grep -i" "Gamma delta" grep -i '^gamma' words
check "grep -w" "alpha beta" grep -w alpha words
check "grep -o" "beta
beta
beta" grep -o 'beta' words
check "grep -n" "3:epsilon" grep -n eps words
check "egrep" "Gamma delta
epsilon" egrep 'mm|^e' words
check "fgrep" "beta beta" fgrep 'ta b' words
check "grep -E -x" "epsilon" grep -E -x 'e[a-z]+' words
mkdir -p gr/sub && echo needle > gr/sub/hay && echo straw > gr/top
check "grep -r" "gr/sub/hay:needle" grep -r needle gr
check "grep -l" "words" grep -l Gamma words fruit
status "grep none" 1 grep zzz words
check "awk fields" "beta
delta" awk 'NR <= 2 { print $2 }' words
check "awk -F, NF" "3" sh -c 'echo a:b:c | awk -F: "{ print NF }"'
check "awk sum" "10" sh -c 'printf "1\n2\n3\n4\n" | awk "{ s += \$1 } END { print s }"'
check "awk arrays" "beta 3" awk '{ for (i = 1; i <= NF; i++) n[$i]++ } END { print "beta", n["beta"] }' words
check "awk printf, math" "2.72 1.00 8" awk 'BEGIN { printf "%.2f %.2f %d\n", exp(1), sin(3.14159265/2), 2^3 }'
check "awk gsub, length" "BxtB 4" sh -c 'echo beta | awk "{ gsub(/[ae]/, \"x\"); \$0 = toupper(substr(\$0, 1, 1)) substr(\$0, 2, 2) \"B\"; print \$0, length }"'
check "awk split, match" "3 b 2" awk 'BEGIN { n = split("a,b,c", p, ","); match("abc", /bc/); print n, p[2], RSTART }'
check "awk getline" "pear" awk 'BEGIN { getline l < "fruit"; print l }'
check "awk | sort" "apple
fig
pear" sh -c 'awk "!seen[\$0]++" fruit | sort'

# ex (nvi), in batch mode: its own regex, and its lines in db(3)'s
# recno. It wants a terminal type even so, and its standard error on a
# terminal, whose mode it sets for messages (mesg) as vi does.
check "ex -s" "h_ll_
w_rld" sh -c 'printf "a\nhello\nworld\n.\n%%s/[aeiou]/_/g\nw exfile\nq\n" | TERM=vt100 ex -s 2>/dev/console && cat exfile'
check "ex -s, read" "2" sh -c 'printf "\$=\nq\n" | TERM=vt100 ex -s exfile 2>/dev/console'

# ex locks the file it edits (flock, over fcntl's record locks): while
# one ex has it, a second finds it locked, edits it read-only, and its
# write fails; once the first has gone, the second may write.
check "ex: locked" "aaa" sh -c 'echo aaa > lockf; (sleep 3 | TERM=vt100 ex lockf >/dev/null 2>/dev/console) & sleep 1; printf "s/a/b/\nw\nq!\n" | TERM=vt100 ex -s lockf >/dev/null 2>/dev/console; wait; cat lockf'
check "ex: unlocked" "baa" sh -c 'printf "s/a/b/\nw\nq!\n" | TERM=vt100 ex -s lockf >/dev/null 2>/dev/console; cat lockf'

# The console's mode can change (login and vi's mesg change it).
check "chmod console" "crw-------" field 1 sh -c 'chmod 600 /dev/console && ls -l /dev/console'
status "chmod console back" 0 chmod 620 /dev/console

# ps, over /proc/pinfo.
check "ps -p 1" "1 init" sh -c 'set -- $(ps -p 1 | tail -n 1) && echo $1 $4'
check "ps -f -p 1" "root 0" sh -c 'set -- $(ps -f -p 1 | tail -n 1) && echo $1 $3'
check "ps -e: init" "yes" sh -c 'ps -e | while read pid tty time cmd; do [ "$cmd" = init ] && echo yes; done; true'
check "ps -l: state" "S" sh -c 'set -- $(ps -l -p $PPID | tail -n 1) && echo $2'
status date 0 date -u +%Y
status sleep 0 sleep 1
status who 0 who

# Archive round trips preserve names, bytes, symlinks, and hard links.
mkdir archive-src archive-out archive-pax archive-cpio
printf 'archive-data\n' > archive-src/file
ln archive-src/file archive-src/hard
ln -s file archive-src/link
mkfifo archive-src/fifo
status "tar create" 0 tar -cf test.tar archive-src
status "tar extract" 0 sh -c 'cd archive-out && tar -xf ../test.tar'
status "tar bytes" 0 cmp archive-src/file archive-out/archive-src/file
check "tar symlink" file readlink archive-out/archive-src/link
check "tar hard links" 2 stat -f %l archive-out/archive-src/file
check "tar fifo" prw-r--r-- stat -f %Sp archive-out/archive-src/fifo
status "pax create" 0 pax -w -x ustar -f test.pax archive-src
status "pax extract" 0 sh -c 'cd archive-pax && pax -r -f ../test.pax'
status "pax bytes" 0 cmp archive-src/file archive-pax/archive-src/file
status "pax copy" 0 pax -r -w archive-src archive-cpio
status "pax copy bytes" 0 cmp archive-src/file archive-cpio/archive-src/file
status "cpio create" 0 sh -c 'printf "archive-src/file\n" | cpio -o > test.cpio'
status "cpio extract" 0 sh -c 'cd archive-cpio && cpio -i < ../test.cpio'
status "archive truncated input" 1 sh -c 'printf bad | tar -tf - >/dev/null 2>&1'

# gzip streams, metadata, concatenated members, integrity errors, and tar -z.
printf 'compressed-data\n' > gzip-original
status "gzip stream" 0 sh -c 'gzip -n -c gzip-original > stream.gz'
status "gzip test" 0 gzip -t stream.gz
check "gunzip stream" compressed-data gunzip -c stream.gz
check "zcat alias" compressed-data zcat stream.gz
check "gzcat alias" compressed-data gzcat stream.gz
cat stream.gz stream.gz > joined.gz
check "gzip concatenated" "compressed-data
compressed-data" gunzip -c joined.gz
cp gzip-original gzip-file
chmod 640 gzip-file
touch -t 202001020304 gzip-file
original_time=$(stat -f %m gzip-file)
status "gzip file" 0 gzip gzip-file
status "gzip removes input" 1 test -e gzip-file
status "gunzip file" 0 gunzip gzip-file.gz
status "gzip round trip" 0 cmp gzip-original gzip-file
check "gzip permissions" 640 stat -f %Lp gzip-file
check "gzip modification time" "$original_time" stat -f %m gzip-file
printf 'preserved-output\n' > gzip-file.gz
status "gzip refuses overwrite" 1 gzip gzip-file
check "gzip overwrite content" preserved-output cat gzip-file.gz
status "gzip keeps source on failure" 0 cmp gzip-original gzip-file
printf '\037\213\010\000' > broken.gz
status "gzip truncated stream" 1 gzip -t broken.gz
mkdir gzip-tar-out
status "tar gzip create" 0 tar -czf test.tar.gz archive-src
status "tar gzip extract" 0 sh -c 'cd gzip-tar-out && tar -xzf ../test.tar.gz'
status "tar gzip bytes" 0 cmp archive-src/file gzip-tar-out/archive-src/file
status "mandoc gzip input" 0 sh -c 'gzip -n -c /usr/share/man/man1/stty.1 > stty.1.gz && mandoc -Tascii stty.1.gz > formatted'
status "mandoc gzip content" 0 grep -q STTY formatted

# NetBSD diff/patch produce and apply source changes in both directions.
printf 'one\ntwo\nthree\n' > diff-old
printf 'one\nTWO\nthree\nfour\n' > diff-new
status "diff same" 0 diff diff-old diff-old
status "diff differs" 1 sh -c 'diff -u diff-old diff-new > changes.diff'
status "diff missing input" 2 diff diff-missing diff-new
cp diff-old patch-target
status "patch unified" 0 patch patch-target changes.diff
status "patch bytes" 0 cmp patch-target diff-new
status "patch reverse" 0 patch -R patch-target changes.diff
status "patch reverse bytes" 0 cmp patch-target diff-old
status "patch dry run" 0 patch -C patch-target changes.diff
status "patch dry run bytes" 0 cmp patch-target diff-old
mkdir diff-tree-old diff-tree-new patch-tree
cp diff-old diff-tree-old/file
cp diff-new diff-tree-new/file
cp diff-old patch-tree/file
status "diff recursive" 1 sh -c 'diff -ru diff-tree-old diff-tree-new > tree.diff'
status "patch directory strip" 0 sh -c 'cd patch-tree && patch -p1 < ../tree.diff'
status "patch directory bytes" 0 cmp patch-tree/file diff-new
status "patch mismatch" 1 sh -c 'printf "unrelated\n" > mismatch && patch -f mismatch changes.diff'
check "patch mismatch preserved" unrelated cat mismatch
status "patch rejects" 0 test -s mismatch.rej

# New images reserve all installed UIDs. Simulate interrupted creation of
# the history on a pre-upgrade image, then let groupadd seed it from passwd.
awk -F: 'NF == 7 { print $3 }' /etc/passwd | sort -nu > account-base-uids
awk -F: 'NF == 4 { print $3 }' /etc/group | sort -nu > account-base-gids
status "base UIDs seeded" 0 cmp account-base-uids /etc/uid.history
status "base GIDs seeded" 0 cmp account-base-gids /etc/gid.history
check "UID history mode" 600 stat -f %Lp /etc/uid.history
check "GID history mode" 600 stat -f %Lp /etc/gid.history
status "simulate a root from before UID history" 0 rm /etc/uid.history
mkdir -m 700 /etc/.accttxn
ln /etc/passwd /etc/.accttxn/0.old
ln /etc/shadow /etc/.accttxn/1.old
ln /etc/group /etc/.accttxn/2.old
touch /etc/.accttxn/uid-history.absent /etc/.accttxn/ready
printf '59999\n' > /etc/uid.history
status "UID history first publication rollback" 0 acctrecover
status "UID history restored to absent" 1 test -e /etc/uid.history
status "groupadd" 0 groupadd -g 2200 acct-primary
status "first transaction seeds legacy UIDs" 0 cmp account-base-uids /etc/uid.history
check "upgraded UID history mode" 600 stat -f %Lp /etc/uid.history

# Recover an interrupted first GID history publication on a UID-aware root.
status "simulate a root from before GID history" 0 rm /etc/gid.history
mkdir -m 700 /etc/.accttxn
ln /etc/passwd /etc/.accttxn/0.old
ln /etc/shadow /etc/.accttxn/1.old
ln /etc/group /etc/.accttxn/2.old
ln /etc/uid.history /etc/.accttxn/3.old
touch /etc/.accttxn/gid-history.absent /etc/.accttxn/ready
printf '59999\n' > /etc/gid.history
status "GID history first publication rollback" 0 acctrecover
status "GID history restored to absent" 1 test -e /etc/gid.history
status "UID history survives GID rollback" 0 cmp account-base-uids /etc/uid.history
status "groupadd supplementary" 0 groupadd -g 2201 acct-extra
awk -F: 'NF == 4 { print $3 }' /etc/group | sort -nu > account-live-gids
sort -nu /etc/gid.history > account-issued-gids
status "first transaction seeds legacy GIDs" 0 cmp account-live-gids account-issued-gids
check "upgraded GID history mode" 600 stat -f %Lp /etc/gid.history
status "useradd" 0 useradd -m -u 2200 -g acct-primary -G acct-extra -s /bin/tcsh -c 'Account test' acct-test
check "useradd uid" 2200 id -u acct-test
check "useradd gid" 2200 id -g acct-test
status "useradd supplementary" 0 sh -c 'id -Gn acct-test | grep -q acct-extra'
check "useradd locked" LK sh -c 'set -- $(passwd -s acct-test); echo $2'
check "useradd home owner" 2200 stat -f %u /usr/people/acct-test
check "useradd home group" 2200 stat -f %g /usr/people/acct-test
status "useradd duplicate" 1 useradd acct-test
status "useradd duplicate uid" 1 useradd -u 2200 acct-duplicate
status "groupadd duplicate gid" 1 groupadd -g 2200 acct-duplicate
status "useradd invalid name" 1 useradd 'bad:name'
status "useradd invalid field" 1 useradd -c 'bad:comment' acct-invalid
status "useradd invalid shell" 1 useradd -s /bin/not-a-shell acct-invalid
status "useradd unknown group" 1 useradd -g acct-missing acct-invalid
status "useradd unknown supplementary group" 1 useradd -G acct-missing acct-invalid
status "failed useradd absent" 1 id acct-invalid
status "groupdel primary refused" 1 groupdel acct-primary
status "groupmod" 0 groupmod -g 2202 -n acct-primary-new acct-primary
check "groupmod primary migration" 2202 id -g acct-test
status "usermod" 0 usermod -l acct-renamed -u 2203 -G '' -s /bin/sh -c Updated acct-test
check "usermod uid" 2203 id -u acct-renamed
check "usermod comment" Updated awk -F: '$1 == "acct-renamed" { print $5 }' /etc/passwd
check "usermod shell" /bin/sh awk -F: '$1 == "acct-renamed" { print $7 }' /etc/passwd
check "usermod shadow name" LK sh -c 'set -- $(passwd -s acct-renamed); echo $2'
status "usermod clears supplementary" 1 sh -c 'id -Gn acct-renamed | grep -q acct-extra'
status "usermod old name absent" 1 id acct-test
status "usermod adds supplementary" 0 usermod -G acct-extra acct-renamed
status "usermod renames supplementary" 0 usermod -l acct-final acct-renamed
check "renamed supplementary member" acct-final awk -F: '$1 == "acct-extra" { print $4 }' /etc/group
status "userdel" 0 userdel acct-final
status "userdel passwd absent" 1 id acct-final
status "userdel shadow absent" 1 sh -c 'grep -q "^acct-final:" /etc/shadow'
check "userdel removes supplementary" "" awk -F: '$1 == "acct-extra" { print $4 }' /etc/group
status "old UID retired by usermod" 1 useradd -u 2200 acct-reuse
status "deleted UID cannot be assigned explicitly" 1 useradd -u 2203 acct-reuse
status "automatic UID on first creation" 0 useradd acct-cycle
retired_uid=$(id -u acct-cycle)
status "delete automatic UID" 0 userdel acct-cycle
status "recreate login after deletion" 0 useradd acct-cycle
fresh_uid=$(id -u acct-cycle)
status "recreated login receives a fresh UID" 0 test "$retired_uid" != "$fresh_uid"
status "useradd rejects retired automatic UID" 1 useradd -u "$retired_uid" acct-reuse
status "usermod rejects retired automatic UID" 1 usermod -u "$retired_uid" acct-cycle
check "rejected usermod preserves UID" "$fresh_uid" id -u acct-cycle
status "usermod may keep the same UID" 0 usermod -u "$fresh_uid" acct-cycle
status "remove recreated login" 0 userdel acct-cycle
status "groupdel primary" 0 groupdel acct-primary-new
status "groupdel supplementary" 0 groupdel acct-extra
status "old GID retired by groupmod" 1 groupadd -g 2200 acct-group-reuse
status "deleted GID cannot be assigned explicitly" 1 groupadd -g 2202 acct-group-reuse
status "automatic GID on first creation" 0 groupadd acct-group-cycle
retired_gid=$(awk -F: '$1 == "acct-group-cycle" { print $3 }' /etc/group)
status "delete automatic GID" 0 groupdel acct-group-cycle
status "recreate group after deletion" 0 groupadd acct-group-cycle
fresh_gid=$(awk -F: '$1 == "acct-group-cycle" { print $3 }' /etc/group)
status "recreated group receives a fresh GID" 0 test "$retired_gid" != "$fresh_gid"
status "groupadd rejects retired automatic GID" 1 groupadd -g "$retired_gid" acct-group-reuse
status "groupmod rejects retired automatic GID" 1 groupmod -g "$retired_gid" acct-group-cycle
check "rejected groupmod preserves GID" "$fresh_gid" awk -F: '$1 == "acct-group-cycle" { print $3 }' /etc/group
status "groupmod may keep the same GID" 0 groupmod -g "$fresh_gid" acct-group-cycle
status "remove recreated group" 0 groupdel acct-group-cycle
status "account journal clean" 1 test -e /etc/.accttxn
status "home separately removable" 0 rmdir /usr/people/acct-test

# Reconstruct an interrupted publication, then recover its original files.
cp /etc/passwd account-passwd-before
cp /etc/shadow account-shadow-before
cp /etc/group account-group-before
cp /etc/uid.history account-history-before
cp /etc/gid.history account-gid-history-before
mkdir -m 700 /etc/.accttxn
ln /etc/passwd /etc/.accttxn/0.old
ln /etc/shadow /etc/.accttxn/1.old
ln /etc/group /etc/.accttxn/2.old
ln /etc/uid.history /etc/.accttxn/3.old
ln /etc/gid.history /etc/.accttxn/4.old
touch /etc/.accttxn/ready
sed 's/Superuser/Interrupted update/' /etc/passwd > /etc/acct-test-new
mv /etc/acct-test-new /etc/passwd
{ cat /etc/uid.history; printf '59999\n'; } > /etc/acct-test-new
chmod 600 /etc/acct-test-new
mv /etc/acct-test-new /etc/uid.history
{ cat /etc/gid.history; printf '59999\n'; } > /etc/acct-test-new
chmod 600 /etc/acct-test-new
mv /etc/acct-test-new /etc/gid.history
status "account rollback" 0 acctrecover
status "account passwd restored" 0 cmp account-passwd-before /etc/passwd
status "account shadow restored" 0 cmp account-shadow-before /etc/shadow
status "account group restored" 0 cmp account-group-before /etc/group
status "UID history restored" 0 cmp account-history-before /etc/uid.history
status "GID history restored" 0 cmp account-gid-history-before /etc/gid.history
status "account rollback cleanup" 1 test -e /etc/.accttxn
check "shadow mode preserved" 400 stat -f %Lp /etc/shadow
status "account writers serialize" 0 sh -c 'groupadd acct-parallel-a & first=$!; groupadd acct-parallel-b & second=$!; wait "$first"; a=$?; wait "$second"; b=$?; [ "$a" -eq 0 ] && [ "$b" -eq 0 ]'
first_gid=$(awk -F: '$1 == "acct-parallel-a" { print $3 }' /etc/group)
second_gid=$(awk -F: '$1 == "acct-parallel-b" { print $3 }' /etc/group)
status "parallel unique groups" 0 test "$first_gid" != "$second_gid"
status "parallel first group" 0 groupdel acct-parallel-a
status "parallel second group" 0 groupdel acct-parallel-b

# A committed transaction keeps its published data during cleanup.
mkdir -m 700 /etc/.accttxn
ln /etc/passwd /etc/.accttxn/0.old
ln /etc/shadow /etc/.accttxn/1.old
ln /etc/group /etc/.accttxn/2.old
ln /etc/uid.history /etc/.accttxn/3.old
touch /etc/.accttxn/committed
sed 's/Superuser/Committed account update/' /etc/passwd > /etc/acct-test-new
mv /etc/acct-test-new /etc/passwd
{ cat /etc/uid.history; printf '59999\n'; } > /etc/acct-test-new
chmod 600 /etc/acct-test-new
mv /etc/acct-test-new /etc/uid.history
status "account committed cleanup" 0 acctrecover
status "account committed data retained" 0 grep -q 'Committed account update' /etc/passwd
status "committed UID stays reserved" 1 useradd -u 59999 acct-reuse
status "restore root comment" 0 usermod -c Superuser root
status "restored root record" 0 cmp account-passwd-before /etc/passwd
status "oversized uid refused" 1 useradd -u 4294967295 acct-invalid
# passwd-file writers also recover before making their own update.
mkdir -m 700 /etc/.accttxn
ln /etc/passwd /etc/.accttxn/0.old
ln /etc/shadow /etc/.accttxn/1.old
ln /etc/group /etc/.accttxn/2.old
touch /etc/.accttxn/ready
sed 's/Superuser/Interrupted writer update/' /etc/passwd > /etc/acct-test-new
mv /etc/acct-test-new /etc/passwd
status "chsh recovers account update" 0 chsh -s /bin/sh root
status "chsh recovered data" 0 cmp account-passwd-before /etc/passwd
status "chsh recovery cleanup" 1 test -e /etc/.accttxn



# Pager output is usable in pipelines, and mandoc indexes installed pages.
check "less pipe" pager-pipe sh -c 'printf "pager-pipe\n" | less'
check "more pipe" pager-pipe sh -c 'printf "pager-pipe\n" | more'
status "mandoc man macro" 0 sh -c 'mandoc -Tascii /usr/share/man/man1/less.1 > formatted'
status "mandoc output" 0 grep -q LESS formatted
status "mandoc mdoc macro" 0 sh -c 'mandoc -Tascii /usr/share/man/man1/stty.1 > formatted'
status "man lookup" 0 sh -c 'MANPAGER=cat man stty > formatted'
status "man content" 0 grep -q STTY formatted
# Ports' pages, in /opt/share/man, are on man's default path.
if [ ! -e /opt/share/man/man1/belkaport.1 ]; then
        mkdir -p /opt/share/man/man1
        printf '.Dd December 22, 2026\n.Dt BELKAPORT 1\n.Os\n.Sh NAME\n.Nm belkaport\n.Nd a port of the test\n' > /opt/share/man/man1/belkaport.1
        check "man in /opt" "/opt/share/man/man1/belkaport.1" man -w belkaport
        rm -f /opt/share/man/man1/belkaport.1
fi
mkdir -p manual-fixture/man1
cp /usr/share/man/man1/stty.1 manual-fixture/man1/
status "man fallback lookup" 0 sh -c 'MANPAGER=cat man -M "$PWD/manual-fixture" stty > formatted'
status "man fallback content" 0 grep -q STTY formatted
status "tcsh manual" 0 sh -c 'MANPAGER=cat man tcsh > formatted'
status "mandoc UTF-8" 0 sh -c 'mandoc -Tutf8 /usr/share/man/man1/stty.1 > formatted'
status "makewhatis" 0 makewhatis /usr/share/man
status "apropos lookup" 0 sh -c 'apropos stty | grep -q stty'
status "whatis lookup" 0 sh -c 'whatis chsh | grep -q chsh'
status "man missing" 5 sh -c 'man belka-no-such-manual >/dev/null 2>&1'

# Development tools: dependency scheduling, generators, archives, native ld.
cat > dev.mk <<'MAKE'
all: one two
	@cat one two > combined
one:
	@echo one > one
two:
	@echo two > two
MAKE
status "bmake parallel jobs" 0 bmake -j2 -f dev.mk
check "bmake dependencies" 'one
two' cat combined
rm one two combined
status "gmake parallel jobs" 0 gmake -j2 -f dev.mk
check "gmake dependencies" 'one
two' cat combined
status "gmake no-op" 0 gmake -q -f dev.mk one
check "tsort ordering" 'a
b
c' sh -c 'printf "a b\nb c\n" | tsort'
check "m4 expansion" hello sh -c 'printf "define(\140word\047,\140hello\047)word\n" | m4'
status "install directories" 0 install -d -m 700 dev-install
status "install file" 0 install -m 640 one dev-install/copy
status "install contents" 0 cmp one dev-install/copy
check "install mode" 640 stat -f %Lp dev-install/copy
cat > grammar.y <<'YACC'
%token NUMBER
%%
input: NUMBER;
%%
YACC
status "yacc generation" 0 yacc -d grammar.y
status "yacc header" 0 grep -q NUMBER y.tab.h
cat > scanner.l <<'LEX'
%option noyywrap
%%
[0-9]+ return 1;
. ;
%%
LEX
status "lex generation" 0 lex scanner.l
status "lex scanner" 0 grep -q yylex lex.yy.c
status "ar create" 0 ar rcs libfixture.a one two
check "ar contents" 'one
two' ar t libfixture.a
status "ar extract" 0 sh -c 'mkdir ar-out && cd ar-out && ar x ../libfixture.a'
status "ar extracted bytes" 0 cmp one ar-out/one
status "ranlib index" 0 ranlib libfixture.a
status "native archive" 0 ar rcs libnative.a /usr/tests/dev/devvalue.o
status "native archive index" 0 ranlib libnative.a
if command -v as >/dev/null 2>&1; then
        cat > native-main.s <<'ASM'
.text
.globl main
.type main,@function
main:
        xorl %eax, %eax
        ret
.section .note.GNU-stack,"",@progbits
ASM
        status "native assembly" 0 as --64 -o native-main.o native-main.s
        status "assembled program link" 0 sh -c 'ld -64 -dy -z defs -I /usr/lib64/ld.so.1 -o assembled /usr/lib64/crt1.o /usr/lib64/crti.o /usr/lib64/crtbegin.o native-main.o -L/usr/lib64 -lc /usr/lib64/libcompiler_rt.a /usr/lib64/crtend.o /usr/lib64/crtn.o'
        status "assembled program" 0 ./assembled
fi
status "native partial link" 0 ld -64 -r -o hello.o /usr/tests/dev/devhello.o
status "native executable link" 0 sh -c 'ld -64 -dy -z defs -I /usr/lib64/ld.so.1 -o hello /usr/lib64/crt1.o /usr/lib64/crti.o /usr/lib64/crtbegin.o hello.o libnative.a -L/usr/lib64 -lc /usr/lib64/libcompiler_rt.a /usr/lib64/crtend.o /usr/lib64/crtn.o'
check "native executable" 'native linker' ./hello
status "native static link" 0 sh -c 'ld -64 -dn -o hello.static /usr/lib64/crt1.o /usr/lib64/crti.o /usr/lib64/crtbegin.o hello.o libnative.a /usr/lib64/libc.a /usr/lib64/libcompiler_rt.a /usr/lib64/crtend.o /usr/lib64/crtn.o'
check "native static executable" 'native linker' ./hello.static
status "libelf m4 generation" 0 sh -c 'm4 < /usr/src/illumos-ld/usr/src/cmd/sgs/libelf/common/xlate.m4 > xlate.c'
status "libelf m4 compatibility" 0 cmp /usr/tests/dev/xlate.expected xlate.c
status "native message generator" 0 /usr/libexec/sgsmsg -i /usr/src/illumos-ld/usr/src/cmd/sgs/messages/sgs.ident -h native-msg.h -d native-msg.c /usr/src/illumos-ld/usr/src/cmd/sgs/ar/common/ar.msg
status "native message header" 0 grep -q MSG_ native-msg.h
status "nm native ld" 0 sh -c 'nm /usr/bin/ld > native-symbols'
status "nm symbols" 0 grep -q main native-symbols
status "native ld relink" 0 gmake -f /usr/src/illumos-ld/relink.mk
mv ld.stage2 ld.bootstrap
status "second stage relink" 0 gmake -f /usr/src/illumos-ld/relink.mk LD=./ld.bootstrap
status "linker reproducibility" 0 cmp ld.bootstrap ld.stage2

status "mkdir existing dot and root" 0 mkdir -p . ./ /

mkdir /tmp/tmpfsrace
status "tmpfs: last name and last reference together" 0 \
    /usr/tests/tmpfsrace /tmp/tmpfsrace 5
status "tmpfs: no name is left behind" 0 rmdir /tmp/tmpfsrace
status "execvp scripts and PATH" 0 /usr/tests/exectest "$PWD"
printf '#!/usr/tests/exectest -ids\n' > /tmp/idscript
chmod 4755 /tmp/idscript
check "set-user-ID script: ignored" "100 100" su test -c /tmp/idscript
printf '#!/bin/sh\nsleep 3\n' > /tmp/namedscript
chmod 755 /tmp/namedscript
check "a script's name in ps" "namedscript" sh -c '/tmp/namedscript & sleep 1; set -- $(ps -p $! | tail -n 1) && echo $4; wait'
rm -f /tmp/idscript /tmp/namedscript

# The log: syslogd (rc.d/syslogd) on the log driver takes what logger,
# syslog(3) and the kernel log, and files it as /etc/syslog.conf says.
status "syslogd running" 0 sh -c 'kill -0 $(cat /var/run/syslogd.pid)'
logger -t utiltest -p user.notice "mark $$"
logger -t utiltest -p user.debug "debug $$"
sleep 1
check "logger to messages" "1" grep -c "utiltest: mark $$" /var/adm/messages
check "debug not kept" "0" sh -c "grep -c 'utiltest: debug $$' /var/adm/messages || true"
status "kernel in messages" 0 grep -q "kernel: vfs: root is" /var/adm/messages
status "auth to authlog" 0 sh -c 'logger -p auth.info utiltest-auth && sleep 1 && grep -q utiltest-auth /var/adm/authlog'
check "logger -s" "utiltest: both" sh -c 'logger -s -t utiltest both 2>&1 >/dev/null'
status "a second console logger refused" 1 sh -c '/usr/sbin/syslogd -d -f /dev/null 2>/dev/null'

# cron, and its tables.
status "cron running" 0 sh -c 'kill -0 $(cat /var/run/cron.pid)'
status "crontab installed" 0 sh -c 'echo "17 3 * * * true" | crontab -'
check "crontab -l" "17 3 * * * true" sh -c 'crontab -l | grep -v "^#"'
status "crontab -r" 0 crontab -r

# NetBSD's small utilities.
check "cal" "   February 2026" sh -c 'cal 2 2026 | sed -n "1s/ *$//p"'
check "rev" "cba" sh -c 'echo abc | rev'
check "yes" "y
y" sh -c 'yes | sed 2q'
check "nl" "     1	a
     2	b" sh -c 'printf "a\nb\n" | nl'
check "fold" "abc
def" sh -c 'echo abcdef | fold -w 3'
check "expand" "a       b" sh -c 'printf "a\tb\n" | expand'
check "unexpand" "	b" sh -c 'printf "        b\n" | unexpand -a'
check "join" "1 a x" sh -c 'echo "1 a" > j1 && echo "1 x" > j2 && join j1 j2'
check "split" "xaa xab" sh -c 'seq 1 4 > s && split -l 2 s && echo xa*'
check "csplit" "2" sh -c 'seq 1 6 | csplit -s -f cs - 4 && ls cs* | wc -l | tr -d " "'
check "pr" "hello" sh -c 'echo hello | pr -t'
check "kill -l" "TERM" /usr/bin/kill -l 15
# The kill is seen by the time it saves: mksh's builtin sleep, in the
# background subshell, catches SIGTERM and returns 0, as it does on
# other systems (an external sleep gives 143). waittest checks the
# status a shell reaps, from the kernel and the C library.
check "kill -s" "ok" sh -c 'sleep 30 & p=$!; sleep 1; /usr/bin/kill -s TERM $p; wait $p; [ $SECONDS -lt 10 ] && echo ok'
status "a killed child's status" 0 /usr/tests/waittest

# /proc control (proctest), and truss over it: calls with their
# arguments and results, errors, the command's status, children (-f),
# and a running process taken and let go (-p).
check "proctest" "proctest: 0 failures" /usr/tests/proctest

# System V IPC (ipctest), and ipcs and ipcrm over what it leaves: one
# segment, set and queue with the keys 0x1c1-0x1c3, removed by key and
# by id.
check "ipctest" "ipctest: 0 failures" /usr/tests/ipctest

# POSIX timers (timertest).
check "timertest" "timertest: 0 failures" /usr/tests/timertest

# Priorities, priocntl, the load average and RLIMIT_NPROC (priotest);
# priocntl, uptime and w; the shells' process limits.
check "priotest" "priotest: 0 failures" /usr/tests/priotest
check "priocntl -l" "SYS TS RT" sh -c 'priocntl -l | awk "/^[A-Z]+ [(]/ { printf \"%s%s\", s, \$1; s = \" \" }"'
check "priocntl -e" "7 RT_TQINF" sh -c 'priocntl -e -c RT -p 7 -t inf sh -c "priocntl -d \$\$" | awk "NR == 3 { print \$2, \$3 }"'
check "priocntl -s" "-4" sh -c 'sleep 5 & priocntl -s -c TS -p -4 $!; priocntl -d $! | awk "NR == 3 { print \$3 }"; kill $!'
check "stty speed" "115200 921600 38400" sh -c 'f() { stty -f /dev/console "$1"; stty -f /dev/console speed; }; echo $(f 115200) $(f 921600) $(f 38400)'
check "stty iutf8" "iutf8 -iutf8 -istrip iutf8 cs8" sh -c 'f() { stty -f /dev/console -a | tr " " "\n" | grep -E "^-?($1)\$" | tr "\n" " "; }; a=$(f iutf8); stty -f /dev/console -iutf8; b=$(f iutf8); stty -f /dev/console sane; c=$(f "iutf8|cs8|istrip"); echo $a $b $c'
status "uptime" 0 sh -c 'uptime | grep -q " up .* load average: [0-9]*\.[0-9][0-9], [0-9]*\.[0-9][0-9], [0-9]*\.[0-9][0-9]$"'
check "w -h" "0" sh -c 'w -h | awk "/^USER/ { n++ } END { print n + 0 }"'
check "mlocktest" "mlocktest: 0 failures" sh -c "/usr/tests/mlocktest | tail -n 1"
check "misctest" "misctest: 0 failures" sh -c "/usr/tests/misctest | tail -n 1"
check "pwd: searchable, unreadable parent" "/var/tmp/pwchk/a/b" sh -c 'mkdir -p /var/tmp/pwchk/a/b && chmod 711 /var/tmp/pwchk/a && su -m nobody -c "cd /var/tmp/pwchk/a/b && /bin/pwd"; rm -rf /var/tmp/pwchk'
check "ulimit: locked memory" "64 32" sh -c 'echo $(ulimit -l) $(ulimit -l 32; ulimit -l)'
check "ulimit: processes" "4096 30" sh -c 'echo $(ulimit -p) $(ulimit -p 30; ulimit -p)'
status "ipctest make" 0 /usr/tests/ipctest make
check "ipcs: one of each" "m 0x000001c1 --rw-r----- 8192
q 0x000001c3 --rw-r--r-- 65536
s 0x000001c2 --ra------- 4" sh -c 'ipcs -bo | awk "\$3 ~ /^0x000001c/ { print \$1, \$3, \$4, \$(NF) }" | sort'
status "ipcrm: by key" 0 ipcrm -M 0x1c1 -Q 0x1c3
check "ipcrm: by id" "" sh -c 'ipcrm -s $(ipcs -s | awk "\$3 == \"0x000001c2\" { print \$2 }") && ! ipcs | grep 0x000001c'
check "ipcrm: gone" "ipcrm: key 0x1c1: No such file or directory (ENOENT)
1" sh -c 'ipcrm -M 0x1c1; echo $?'
status "truss: a write" 0 sh -c 'truss -o tr1 /bin/echo hi >/dev/null && grep -q "^write(1, " tr1'
status "truss: an error" 0 sh -c 'truss -o tr2 /bin/ls /nonexistent 2>/dev/null; grep -q " Err#2 " tr2'
check "truss: the status" "3" sh -c 'truss -o /dev/null /bin/sh -c "exit 3"; echo $?'
status "truss -f" 0 sh -c 'truss -f -o tr3 /bin/sh -c "/bin/true; /bin/true" && [ "$(grep -c "execve(" tr3)" -ge 3 ]'
status "truss -p" 0 sh -c '/bin/sleep 2 & p=$!; truss -o tr4 -p $p; grep -q "^exit(" tr4'

# A PCI function driven from user mode through its handle: QEMU's edu
# device, claimed, mapped, its DMA and interrupt, then revoked.
check "pcitest" "pcitest: 0 failures" /usr/tests/pcitest
check "inputtest" "inputtest: 0 failures" /usr/tests/inputtest

# An audio device's ring from user mode: QEMU's HDA, opened, mapped,
# played with poll waking each period, stopped, and taken back.
check "pcmtest" "pcmtest: 0 failures" /usr/tests/pcmtest

# audiod's mixing by itself: the 44.1 kHz resampler's accuracy, the
# encodings in and out, and the gains.
check "mixtest" "mixtest: 0 failures" /usr/tests/mixtest

# audiod, as rc.d started it, on that HDA: ports played and mixed, a
# 44.1 kHz port, dropouts, drain, the levels, clients that misbehave,
# and the device let go when nothing plays.
check "audiodtest" "audiodtest: 0 failures" /usr/tests/audiodtest

# libaport, the clients' library, on that server: played and drained,
# a poll loop's wakes, a dropout, the devices, and a server that goes.
check "aporttest" "aporttest: 0 failures" /usr/tests/aporttest

# Recording: through libaport at 48 and 44.1 kHz, an overrun, the
# capture device listed, and who may record; then audiorecord's file.
check "rectest" "rectest: 0 failures" /usr/tests/rectest
check "sndiotest" "sndiotest: 0 failures" /usr/tests/sndiotest
status "audiorecord" 0 audiorecord -d 1 /tmp/rec.wav
check "audiorecord length" "192044" sh -c 'wc -c < /tmp/rec.wav | tr -d " "'

# audioplay: each sample format it converts, played whole; and what it
# refuses. audioctl: the list, the device chosen, and its errors.
for fmt in "8:" "24:" "32:" "32:-F" "64:-F"; do
        b=${fmt%%:*}
        /usr/tests/wavgen -b $b ${fmt#*:} -t 100 /tmp/ap$b${fmt#*:}.wav
done
check "audioplay 8-bit" "/tmp/ap8.wav: 48000 Hz, 2 channels, 8-bit integer
/tmp/ap8.wav: 4800 frames, 0 dropped" audioplay -v /tmp/ap8.wav
check "audioplay 24-bit" "/tmp/ap24.wav: 48000 Hz, 2 channels, 24-bit integer
/tmp/ap24.wav: 4800 frames, 0 dropped" audioplay -v /tmp/ap24.wav
check "audioplay 32-bit" "/tmp/ap32.wav: 48000 Hz, 2 channels, 32-bit integer
/tmp/ap32.wav: 4800 frames, 0 dropped" audioplay -v /tmp/ap32.wav
check "audioplay float" "/tmp/ap32-F.wav: 48000 Hz, 2 channels, 32-bit float
/tmp/ap32-F.wav: 4800 frames, 0 dropped" audioplay -v /tmp/ap32-F.wav
check "audioplay double" "-: 48000 Hz, 2 channels, 64-bit float
-: 4800 frames, 0 dropped" sh -c 'audioplay -v - < /tmp/ap64-F.wav'
/usr/tests/wavgen -r 22050 -t 100 /tmp/ap22k.wav
/usr/tests/wavgen -c 3 -t 100 /tmp/ap3ch.wav
check "audioplay rate" "audioplay: /tmp/ap22k.wav: 22050 Hz: not 44100 or 48000
1" sh -c 'audioplay /tmp/ap22k.wav; echo $?'
check "audioplay channels" "audioplay: /tmp/ap3ch.wav: 3 channels: not 1 or 2
1" sh -c 'audioplay /tmp/ap3ch.wav; echo $?'
check "audioplay not wav" "audioplay: /etc/passwd: not a WAV file
1" sh -c 'audioplay /etc/passwd; echo $?'
status "audioplay level" 2 audioplay -l 3 /tmp/ap8.wav
status "audioctl list" 0 sh -c 'audioctl | grep -q "^0 hda .* dB (.* to .* dB)"'
status "audioctl device" 0 audioctl -d 0
status "audioctl no device" 1 audioctl -d 6
status "audioctl no unit" 1 audioctl -u 6 -l 0
status "audioctl usage" 2 audioctl -u 0
check "audioctl mute" "muted" sh -c 'audioctl -m && audioctl | grep -o muted; audioctl -M'

# The audio pages, clean under mandoc's lint.
check "audio manual pages" "" mandoc -Tlint -Wwarning \
    /usr/share/man/man1/audioplay.1 /usr/share/man/man1/audioctl.1 \
    /usr/share/man/man8/audiod.8

# The mixing scene, which the host measures in the capture (check-mix).
status "mixscene" 0 sh /usr/tests/mixscene.sh

# audiod's state: levels kept across a restart, and the device chosen
# taken up when plugged in during playback (QEMU plugs it on cue).
check "audio state" "audiostate: ok" sh /usr/tests/audiostate.sh

# Shared memory: shm_open on /dev/shm (a tmpfs mounted at boot), a
# buffer passed over a local socket, grown while mapped; MAP_ANON shared.
check "vfstab: /dev/shm" "swap /dev/shm tmpfs" awk '$2 == "/dev/shm" { print $1, $2, $3 }' /etc/mnttab
check "shmtest" "shmtest: 0 failures" /usr/tests/shmtest

# The display protocol (libdisplay) against skld's service on its
# made-up GPU: outputs, modes, buffers, presents, the cursor, one client.
check "disptest" "disptest: 0 failures" /usr/tests/disptest

# ukdm, the display manager, on skld's made-up GPU: a login refused, one
# taken and its session handed the display, the greeter back after it.
check "dmtest" "dmtest: 0 failures" /usr/tests/dmtest

# Ukiyo-e's server through its Belka backend on the made-up GPU: its
# socket in a private folder, a client's frames paced by the driver's
# presents, the display refused to a second server, Ctrl+Alt+Backspace.
check "uktest" "uktest: 0 failures" /usr/tests/uktest
status "disptest against a running service" 0 sh -c '/usr/sbin/skld -S -F -p /tmp/dl >/dev/null 2>&1 & p=$!; sleep 1; /usr/tests/disptest /tmp/dl > /tmp/dl.log 2>&1; r=$?; kill $p; wait $p; cat /tmp/dl.log; [ $r -eq 0 ] && grep -q "10 of 10 presents shown" /tmp/dl.log'

# A user-mode virtio-net driver (the function the boot leaves to user
# drivers): it asks QEMU's gateway for its address by ARP.
check "uvnettest" "uvnettest: 0 failures" /usr/tests/uvnettest

# A user Ethernet interface comes with its driver side's first open and
# goes with its close, nothing else having it.
status "uether: an interface made and taken away" 0 sh -c '[ ! -e /dev/ue1 ] && exec 3<>/dev/uether1 && [ -e /dev/ue1 ] && exec 3>&- && [ ! -e /dev/ue1 ]'

# A user-mode driver serving the system: uvnetd drives that function as
# ue0, which gets an address on the function's own network; its gateway
# answers ping, through the kernel's IP, /dev/uether0, uvnetd and the
# device's DMA behind the IOMMU. Stopped, uvnetd removes its pidfile.
# Without the IOMMU uvnetd may not have the function, which is right.
status "uvnetd: ping through a user-mode driver" 0 sh -c '/usr/sbin/uvnetd -P /tmp/uvnetd.pid /dev/pci/3:00.0 2>/dev/null || { dmesg | grep -q "interrupt remapping on" && exit 1; exit 0; }; netcfg attach ue0 && netcfg addr ue0 10.0.3.15/24 && ping -c 2 10.0.3.2 >/dev/null; r=$?; netcfg addr ue0 none; p=$(cat /tmp/uvnetd.pid); kill $p; while kill -0 $p 2>/dev/null; do sleep 1; done; [ ! -f /tmp/uvnetd.pid ] || r=9; exit $r'

# A packet capture's promiscuous mode on ue0 reaches the device: uvnetd
# sets it through the device's control queue, and unsets it when the
# capture ends.
status "uvnetd: promiscuous mode to the device" 0 sh -c '/usr/sbin/uvnetd -v -P /tmp/uvnetd.pid /dev/pci/3:00.0 2>/tmp/uvnetd.log || { dmesg | grep -q "interrupt remapping on" && exit 1; exit 0; }; /usr/tests/dlpromisc /dev/ue0 1; r=$?; sleep 1; p=$(cat /tmp/uvnetd.pid); kill $p; while kill -0 $p 2>/dev/null; do sleep 1; done; [ $r -eq 0 ] && grep -q "ue0: promiscuous on" /tmp/uvnetd.log && grep -q "ue0: promiscuous off" /tmp/uvnetd.log'

# A group enabled on ue0 reaches the device's filter (its MAC table,
# through its control queue), and goes when the stream closes.
status "uvnetd: a group to the device" 0 sh -c '/usr/sbin/uvnetd -v -P /tmp/uvnetd.pid /dev/pci/3:00.0 2>/tmp/uvnetd.log || { dmesg | grep -q "interrupt remapping on" && exit 1; exit 0; }; /usr/tests/dlpromisc /dev/ue0 1 01:00:5e:7f:00:01; r=$?; sleep 1; p=$(cat /tmp/uvnetd.pid); kill $p; while kill -0 $p 2>/dev/null; do sleep 1; done; [ $r -eq 0 ] && grep -q "ue0: 1 groups" /tmp/uvnetd.log && grep groups /tmp/uvnetd.log | tail -n 1 | grep -q "ue0: 0 groups$"'

# A function taken from its kernel driver for a user claim, and given
# back; and uvnetd driving it in the kernel driver's stead.
check "detachtest" "detachtest: 0 failures" /usr/tests/detachtest

# A user-mode display driver: QEMU's VGA claimed, the console letting
# its display go, a mode set and the framebuffer drawn on.
check "fbtest" "fbtest: 0 failures" /usr/tests/fbtest

# libgfx: EDID, the DMT modes, I2C against a simulated EEPROM, and its
# device calls on edu.
check "gfxtest" "gfxtest: 0 failures" /usr/tests/gfxtest

# gfxtest's claim of any function (as on a real GPU), here the RV100:
# remapped, enabled, scattered DMA in one device range, its interrupt,
# no faults. Without interrupt remapping it must find the claim not
# remapped, and fail.
status "gfxtest: a claim of the RV100" 0 sh -c 'p=$(dmesg | sed -n "s/^pci \([0-9]*:[0-9]*\.[0-9]*\): 1002:5159 .*/\1/p" | head -n 1); [ -n "$p" ] || exit 1; o=$(/usr/tests/gfxtest "/dev/pci/$p" 2>&1); echo "$o"; if dmesg | grep -q "interrupt remapping on"; then echo "$o" | grep -q "gfxtest: 0 failures"; else echo "$o" | grep -q "gfxtest: 1 failures"; fi'

# rv100d, the RV100 driver on libgfx, tests itself against QEMU's
# RV100: EDID over DDC, the mode, 2D fills and copies checked in VRAM,
# the cursor, vertical blank interrupts and flips, the CRTC put back.
# Without the IOMMU the chip may not be claimed, which is right.
status "rv100d: the RV100 driver's own test" 0 sh -c '/usr/sbin/rv100d -t >/tmp/rv100d.log 2>&1; r=$?; cat /tmp/rv100d.log; [ $r -eq 0 ] && grep -q "rv100d: test: 0 failures" /tmp/rv100d.log && exit 0; grep -q "cannot enable" /tmp/rv100d.log && ! dmesg | grep -q "interrupt remapping on" && exit 0; exit 1'

# skld, the Skylake and Kaby Lake display driver: its own test against
# a made-up register file, and, QEMU having no such GPU, none found.
status "skld: the state dump's own test" 0 sh -c '/usr/sbin/skld -T 2>&1 | tee /tmp/skld.log; grep -q "skld: test: 0 failures" /tmp/skld.log'
status "skld: no Skylake or Kaby Lake GPU here" 0 sh -c 'o=$(/usr/sbin/skld 2>&1); r=$?; echo "$o"; [ $r -eq 1 ] && echo "$o" | grep -q "no Skylake or Kaby Lake GPU"'

# par: the reports of made traces (partest), then live: a command's
# calls with their data, a capture saved and replayed, the whole
# system's scheduling for a second, a child followed (-i), a running
# process taken (-p), and the whole system refused an ordinary user.
check "partest" "partest: 0 failures" sh /usr/tests/partest.sh par /usr/tests/parfix
status "par: a command" 0 sh -c 'par -o pr1 /bin/echo hi >/dev/null && grep -q "write(1, \"hi\\\\n\", 3) = 3" pr1 && grep -q "^System call summary" pr1'
status "par: saved, replayed" 0 sh -c 'par -s -O cap1 /bin/ls / >/dev/null && par -SS < cap1 > pr2 && grep -q "execve(\"/bin/ls\"" pr2'
status "par: the system" 0 sh -c 'par -r -Q -t 1 -o pr3 && grep -q "^Processors" pr3 && grep -q "^Threads" pr3'
status "par -i" 0 sh -c 'par -i -o pr4 /bin/sh -c "/bin/true; echo" >/dev/null && grep -q "fork: child" pr4 && grep -q "execve(\"/bin/true\"" pr4'
status "par -p" 0 sh -c '/bin/sleep 2 & p=$!; par -s -SS -o pr5 -p $p && grep -q "exit, status" pr5'
status "par: the system refused" 1 su test -c 'par -s -S -t 1 -o /dev/null' </dev/null
check "nohup" "ok" sh -c 'nohup sh -c "echo ok" 2>/dev/null; cat nohup.out 2>/dev/null || true'
check "renice" "-5" sh -c 'sleep 5 & renice -n 5 -p $! >/dev/null; priocntl -d $! | awk "NR == 3 { print \$3 }"; kill $!'
status "sync" 0 sync

# Swap, on the boot test's scratch disk vd3: added, listed, refused a
# second time and to mount, filled past the 512 MB of memory by
# swaptest (and its fork), its pages back, and removed: swap -s adds
# up to the device.
status "swap -a" 0 swap -a /dev/vd3
check "swap -l" "/dev/vd3 0 1048576" sh -c 'swap -l | awk "NR == 2 { print \$1, \$3, \$4 }"'
status "swap -a twice" 1 swap -a /dev/vd3
status "mounting swap refused" 0 sh -c '! mount -F ext2fs /dev/vd3 /mnt 2>/dev/null'
check "swaptest" "swaptest: ok, 640 MB" /usr/tests/swaptest 640
check "swap -s" "524288" sh -c 'swap -s | sed "s/.* = \([0-9]*\)k used, \([0-9]*\)k available/\1 \2/" | awk "{ print \$1 + \$2 }"'
# The pager took idle pages of other processes too: swap -d brings
# them back in before it lets the device go.
status "swap -d" 0 swap -d /dev/vd3
check "swap -s, none" "total: 0k bytes allocated + 0k reserved = 0k used, 0k available" swap -s
check "swap -l, none" "swap: no swap devices configured" swap -l

. /usr/tests/signify.sh
. /usr/tests/xbps.sh
. /usr/tests/sysinstall.sh

. /usr/tests/buildtools.sh

if command -v gcc >/dev/null 2>&1; then
        . /usr/tests/compiler.sh
fi

cd /
[ "$fail" -ne 0 ] || rm -rf "$work"
echo "utiltest: $pass passed, $fail failures"
exit $fail

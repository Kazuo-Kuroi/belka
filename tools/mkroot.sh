#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-14
# SPDX-License-Identifier: MIT
#
# Build a root file system image (ext2) that boots to init and logins:
#
#   laid out as doc/design/hierarchy.md says:
#   /sbin: init, reboot and halt, uadmin, dmesg, gpt, mount and umount, rcorder,
#     netcfg, spfctl, newfs_msdos and fsck_msdos, and copies of sh and ed, all
#     static, to start and recover the system
#   /usr/bin/sh (mksh), mksh, tcsh, zsh, ls, cat, cp ... (ksenon-utils), ps
#     (Belka's), and the rest; /bin a link to usr/bin
#   /usr/libexec/getty, /usr/bin/login, /usr/sbin/nologin
#   /etc from the tree's etc/, with /etc/mnttab a link to /dev/mnttab
#   /dev and /proc (devfs and procfs go on them), /tmp and /var/run
#     (tmpfs), /adm (root's home), /usr/people (homes)
#   /opt, /etc/opt and /var/opt, empty but for their people/ (and
#     /var/opt/log, which /var/log links to)
#   /usr/sbin/chroot, and /usr/sbin/bindroot (set-user-ID root, for the
#     group build)
#   /usr/share/xbps-src/chroot-style/belka.sh, xbps-src's chroot style
#     over bindroot, for the void-packages tree to link
#   /usr/sbin/dnscache, /usr/bin/dnsip, dnsname, dnsq, dnsqr (djbdns),
#     with dnscache's root in /etc/dnscache/root
#   /usr/sbin/dhcpcd (NetBSD's DHCP client) and its hook,
#     /usr/libexec/dhcpcd-run-hooks; its state in /var/db/dhcpcd
#   /usr/sbin/tcpserver, tcprules, tcprulescheck, /usr/bin/tcpclient
#     (ucspi-tcp), for /etc/rc.d/inetd and /etc/inetd.conf
#   Dropbear's SSH programs under OpenSSH's names: /usr/sbin/sshd,
#     /usr/bin/ssh, ssh-keygen and scp, and dropbearconvert
#
# Everything is owned by root, and login is set-user-ID, through
# fakeroot(1). The password hashes are in /etc/shadow (mode 0400);
# root has no password.
#
# With -t, the image is the boot test's: user "test" (uid 100, password
# "belka-test", its hash written here) and an /etc/rc.local that runs
# /usr/tests/boottest in the background as the system comes up.
#
# The utilities but mv are dynamic, so /usr/lib64 gets the runtime
# linker and libc.so.1 from libdir.
#
# With -r dev, /etc/vfstab names /dev/dev as the root (a live USB
# stick's ud0p2, say), not vd0, and /etc/rc.conf takes the address of
# an Intel LAN (e1000g0) by DHCP too. ROOT_SIZE, if set, is the image's
# size (mke2fs's form: 1G).
#
# With -I, build a read-only ext2 seed for the XFS image builder. Its
# installed vfstab describes the destination root.
#
# The tree is divided into filesets (tools/mkfilesets.sh). With -R, they
# are also written, as a release, to releasedir; with -e, the tree is
# first changed by a script, given its path, for tests. BELKA_KERNEL and
# BELKA_LOADER name the kernel and the boot loader, for /stand, and
# BELKA_BUILD the build's number, if not the time.
#
# usage: mkroot.sh [-t] [-I] [-r dev] [-R releasedir] [-e script] image
#     sysdir libdir
#

set -eu
# Not the host's: what is made here is root's, writable by root alone.
umask 022

test=0
xfs_seed=0
rootdev=
releasedir=
edit=
while [ $# -gt 0 ]; do
        case $1 in
        -t)     test=1; shift ;;
        -I)     xfs_seed=1; shift ;;
        -r)     rootdev=$2; shift 2 ;;
        -R)     releasedir=$2; shift 2 ;;
        -e)     edit=$2; shift 2 ;;
        *)      break ;;
        esac
done
if [ $# -ne 3 ]; then
        echo "usage: $0 [-t] [-I] [-r dev] [-R releasedir] [-e script]" \
            "image sysdir libdir" >&2
        exit 1
fi
img=$1
sys=$2
libdir=$3
MKE2FS=${MKE2FS:-/sbin/mke2fs}
FAKEROOT=${FAKEROOT:-fakeroot}
STRIP=${STRIP:-strip}

src=$(mktemp -d)
trap 'rm -rf "$src"' EXIT

mkdir -p "$src/sbin" "$src/mnt" "$src/usr/bin" "$src/usr/sbin" "$src/usr/libexec" \
    "$src/usr/tests" "$src/usr/lib64" "$src/etc/defaults" "$src/dev" \
    "$src/proc" "$src/tmp" "$src/adm" "$src/usr/people" "$src/var/adm" \
    "$src/var/db" "$src/opt/people" "$src/etc/opt/people" \
    "$src/var/opt/log" "$src/var/opt/people" \
    "$src/var/tmp" "$src/var/run"

install_prog() {        # program destination
        $STRIP --strip-debug -o "$src/$2" "$sys/$1"
}
install_prog accounts usr/sbin/useradd
for name in usermod userdel groupadd groupmod groupdel acctrecover; do
        ln "$src/usr/sbin/useradd" "$src/usr/sbin/$name"
done
install_prog init sbin/init
install_prog reboot sbin/reboot
install_prog uadmin sbin/uadmin
install_prog dmesg sbin/dmesg
install_prog syslogd usr/sbin/syslogd
install_prog swap usr/sbin/swap
install_prog uvnetd usr/sbin/uvnetd
install_prog rv100d usr/sbin/rv100d
install_prog skld usr/sbin/skld
install_prog ukdm usr/sbin/ukdm
install_prog audiod usr/sbin/audiod
install_prog audioplay usr/bin/audioplay
install_prog audiorecord usr/bin/audiorecord
install_prog audioctl usr/bin/audioctl
# Ukiyo-e (contrib/ukiyoe): the server and desktop, its C programs, the
# fonts compiled for it (build/ukiyoe-fonts), with their licences, and
# its default chestrc, filetypes and termrc, and its manual pages.
for name in ukiyoe ukiyoe-hello ukiyoe-demo ukiyoe-files ukiyoe-open \
    ukiyoe-term; do
        install_prog $name usr/bin/$name
done
# The gallery is C++, built when GCC's cross compiler is.
if [ -f "$sys/ukiyoe-gallery" ]; then
        install_prog ukiyoe-gallery usr/bin/ukiyoe-gallery
fi
mkdir -p "$src/usr/share/ukiyoe/fonts" "$src/usr/share/doc/ukiyoe"
cp build/ukiyoe-fonts/*.ukf "$src/usr/share/ukiyoe/fonts/"
cp contrib/ukiyoe/third_party/unifont/OFL-1.1.txt "$src/usr/share/ukiyoe/fonts/"
cp contrib/ukiyoe/third_party/noto/OFL.txt \
    "$src/usr/share/ukiyoe/fonts/NotoSans-OFL.txt"
cp contrib/ukiyoe/third_party/noto-cjk/LICENSE \
    "$src/usr/share/ukiyoe/fonts/NotoSansCJK-OFL.txt"
cp contrib/ukiyoe/data/chestrc contrib/ukiyoe/data/filetypes \
    contrib/ukiyoe/data/termrc "$src/usr/share/ukiyoe/"
mkdir -p "$src/usr/share/man/man1" "$src/usr/share/man/man3" \
    "$src/usr/share/man/man5" "$src/usr/share/man/man7" \
    "$src/usr/share/man/man8"
for page in contrib/ukiyoe/man/*.[1358]; do
        sect=${page##*.}
        cp "$page" "$src/usr/share/man/man$sect/"
done
# ukiyoe-gallery(1) and ukiyoe-hello(1) are ukiyoe-demo(1).
for alias in ukiyoe-gallery ukiyoe-hello; do
        ln "$src/usr/share/man/man1/ukiyoe-demo.1" \
            "$src/usr/share/man/man1/$alias.1"
done
cp contrib/ukiyoe/README.md contrib/ukiyoe/CHANGES contrib/ukiyoe/LICENSE \
    contrib/ukiyoe/docs/DESKTOP.md contrib/ukiyoe/docs/WIDGETS.md \
    contrib/ukiyoe/README.belka "$src/usr/share/doc/ukiyoe/"
# skld -S's client until there is a display server: on every image.
install_prog disptest usr/tests/disptest
install_prog gpt sbin/gpt
ln "$src/sbin/reboot" "$src/sbin/halt"
ln "$src/sbin/reboot" "$src/sbin/poweroff"
install_prog sysinstall sbin/sysinstall
install_prog mount sbin/mount
install_prog chroot usr/sbin/chroot
install_prog bindroot usr/sbin/bindroot
install_prog rcorder sbin/rcorder
install_prog netcfg sbin/netcfg
install_prog spfctl sbin/spfctl
install_prog newfs_msdos sbin/newfs_msdos
install_prog fsck_msdos sbin/fsck_msdos
ln "$src/sbin/mount" "$src/sbin/umount"
install_prog getty usr/libexec/getty
install_prog login usr/bin/login
install_prog chsh usr/bin/chsh
install_prog getopt usr/bin/getopt
install_prog nproc usr/bin/nproc
install_prog ipcs usr/bin/ipcs
install_prog ipcrm usr/bin/ipcrm
install_prog priocntl usr/bin/priocntl
install_prog w usr/bin/w
ln "$src/usr/bin/w" "$src/usr/bin/uptime"
install_prog signify usr/bin/signify
for name in alternatives checkvers create dgraph digest fbulk fetch install \
    pkgdb query reconfigure remove rindex uhelper; do
        install_prog xbps-$name usr/bin/xbps-$name
done
install_prog pkgconf usr/bin/pkgconf
ln "$src/usr/bin/pkgconf" "$src/usr/bin/pkg-config"
install_prog bsdtar usr/bin/bsdtar
install_prog xz usr/bin/xz
for name in unxz xzcat lzma unlzma lzcat; do
        ln "$src/usr/bin/xz" "$src/usr/bin/$name"
done
install_prog zstd usr/bin/zstd
for name in unzstd zstdcat zstdmt; do
        ln "$src/usr/bin/zstd" "$src/usr/bin/$name"
done
install_prog mksh usr/bin/mksh
install_prog tcsh usr/bin/tcsh
install_prog zsh usr/bin/zsh
# zsh's function library and completions (contrib/zsh), flat in one
# directory as its own build lays them out, and the script its newuser
# module runs.
zfn="$src/usr/share/zsh/5.9/functions"
mkdir -p "$zfn" "$src/usr/share/zsh/5.9/scripts" "$src/usr/share/zsh/site-functions"
for d in Calendar Chpwd Exceptions Math MIME Misc Newuser Prompts TCP VCS_Info \
    VCS_Info/Backends Zftp Zle; do
        find "contrib/zsh/Functions/$d" -maxdepth 1 -type f -exec cp {} "$zfn/" \;
done
cp contrib/zsh/Completion/*comp* "$zfn/"
for d in Base BSD Solaris Unix X Zsh; do
        cp contrib/zsh/Completion/$d/*/* "$zfn/"
done
cp contrib/zsh/Scripts/newuser "$src/usr/share/zsh/5.9/scripts/"
# djbdns' caching resolver and its client tools (contrib/djbdns).
install_prog dnscache usr/sbin/dnscache
for prog in dnsip dnsname dnsq dnsqr dnsmx dnstxt dnsipq dnstrace dnsfilter \
    xdig; do
        install_prog $prog usr/bin/$prog
done
# dnstracesort, djbdns' script, with sort's keys in -k form, which
# Belka's sort takes (it has not the old +pos -pos form).
{ echo "#!/bin/sh"; sed "s/sort -t: +0 -2 +4 +3 -4 +2 -3/sort -t: -k1,2 -k5 -k4,4 -k3,3/" \
    contrib/djbdns/dnstracesort.sh; } > "$src/usr/bin/dnstracesort"
# host, dig and drill: Belka's wrappers over dnsqr (usr/bin/dnstools).
cp usr/bin/dnstools/host.sh "$src/usr/bin/host"
cp usr/bin/dnstools/dig.sh "$src/usr/bin/dig"
ln "$src/usr/bin/dig" "$src/usr/bin/drill"
# ping (NetBSD's) and traceroute (Belka's), set-user-ID root below for
# their raw sockets; whois (NetBSD's).
install_prog ping usr/bin/ping
install_prog traceroute usr/bin/traceroute
cp "$sys/whois" "$src/usr/bin/whois"
# NetBSD's small utilities (mk/userland.mk's SMALL_TOOLS) and their pages.
for prog in logger cal nohup split fold kill sync rev yes nl join expand \
    unexpand renice script pr csplit; do
        cp "$sys/$prog" "$src/usr/bin/$prog"
done
# truss, over /proc (usr/bin/truss).
cp "$sys/truss" "$src/usr/bin/truss"
# pstack, which reads core files (usr/bin/pstack).
cp "$sys/pstack" "$src/usr/bin/pstack"
# Time zones: zic (usr/sbin/zic), the zones it compiled from
# contrib/tzdata (hard links kept), and UTC as the local time until
# /etc/localtime is made a link to another.
cp "$sys/zic" "$src/usr/sbin/zic"
# ntpdate, which sets the clock from NTP servers (usr/sbin/ntpdate).
cp "$sys/ntpdate" "$src/usr/sbin/ntpdate"
mkdir -p "$src/usr/share/zoneinfo" "$src/usr/share/licenses/tzdata"
(cd build/zoneinfo && tar cf - .) | (cd "$src/usr/share/zoneinfo" && tar xf -)
cp contrib/tzdata/LICENSE contrib/tzdata/README.belka \
    "$src/usr/share/licenses/tzdata/"
ln -s /usr/share/zoneinfo/UTC "$src/etc/localtime"
# par, over /dev/trace (usr/bin/par).
cp "$sys/par" "$src/usr/bin/par"
# cron and crontab (ISC cron, NetBSD's): the spool in /var/cron, the
# system's table in /etc/crontab, crontab set-user-ID root below.
cp "$sys/cron" "$src/usr/sbin/cron"
cp "$sys/crontab" "$src/usr/bin/crontab"
mkdir -p "$src/var/cron/tabs" "$src/etc/cron.d"
cp etc/crontab "$src/etc/crontab"
: > "$src/var/cron/deny"          # nobody denied: every user may have a table
mkdir -p "$src/usr/share/licenses/djbdns"
cp contrib/djbdns/README.belka "$src/usr/share/licenses/djbdns/"
# dhcpcd, NetBSD's DHCP client (contrib/dhcpcd), its state and licence.
install_prog dhcpcd usr/sbin/dhcpcd
cp usr/sbin/dhcpcd/dhcpcd-run-hooks "$src/usr/libexec/dhcpcd-run-hooks"
mkdir -p "$src/usr/share/licenses/dhcpcd" "$src/var/db/dhcpcd"
cp contrib/dhcpcd/LICENSE contrib/dhcpcd/README.belka \
    "$src/usr/share/licenses/dhcpcd/"
# ucspi-tcp's tcpserver and its tools (contrib/ucspi-tcp), for inetd.
for prog in tcpserver tcprules tcprulescheck; do
        install_prog $prog usr/sbin/$prog
done
install_prog tcpclient usr/bin/tcpclient
mkdir -p "$src/usr/share/licenses/ucspi-tcp" "$src/etc/inetd"
cp contrib/ucspi-tcp/README.belka "$src/usr/share/licenses/ucspi-tcp/"
# Dropbear (contrib/dropbear), under OpenSSH's names; its host keys
# are made in /etc/dropbear at the first boot (/etc/rc.d/sshd).
install_prog dropbear usr/sbin/sshd
install_prog dbclient usr/bin/ssh
install_prog dropbearkey usr/bin/ssh-keygen
install_prog dropbearconvert usr/bin/dropbearconvert
install_prog scp usr/bin/scp
mkdir -p "$src/usr/share/licenses/dropbear" "$src/etc/dropbear"
chmod 700 "$src/etc/dropbear"
# The login records, writable by group utmp, which sshd keeps as its
# saved group after giving up root, for the record of a logout.
: > "$src/var/adm/utmpx"
: > "$src/var/adm/wtmpx"
cp contrib/dropbear/LICENSE contrib/dropbear/README.belka \
    "$src/usr/share/licenses/dropbear/"
mkdir -p "$src/usr/share/licenses/tcsh"
cp contrib/tcsh/Copyright contrib/tcsh/NOTICE "$src/usr/share/licenses/tcsh/"
mkdir -p "$src/usr/share/licenses/zsh"
cp contrib/zsh/LICENCE contrib/zsh/README.belka "$src/usr/share/licenses/zsh/"
mkdir -p "$src/usr/share/licenses/pkgconf"
cp contrib/pkgconf/COPYING contrib/pkgconf/AUTHORS contrib/pkgconf/README.belka \
    "$src/usr/share/licenses/pkgconf/"
mkdir -p "$src/usr/share/licenses/libarchive"
cp contrib/libarchive/COPYING contrib/libarchive/README.belka \
    "$src/usr/share/licenses/libarchive/"
mkdir -p "$src/usr/share/licenses/xz" "$src/usr/share/licenses/zstd"
cp contrib/xz/COPYING contrib/xz/COPYING.0BSD contrib/xz/README.belka \
    "$src/usr/share/licenses/xz/"
cp contrib/zstd/LICENSE contrib/zstd/README.belka "$src/usr/share/licenses/zstd/"
mkdir -p "$src/usr/share/licenses/monocypher" "$src/usr/share/licenses/signify"
cp contrib/monocypher/LICENCE.md contrib/monocypher/AUTHORS.md \
    contrib/monocypher/README.belka "$src/usr/share/licenses/monocypher/"
cp contrib/openbsd/NOTICE contrib/openbsd/README.belka \
    "$src/usr/share/licenses/signify/"
mkdir -p "$src/usr/share/licenses/xbps"
cp contrib/xbps/LICENSE contrib/xbps/LICENSE.3RDPARTY contrib/xbps/3RDPARTY \
    contrib/xbps/README.belka "$src/usr/share/licenses/xbps/"
ln "$src/usr/bin/mksh" "$src/usr/bin/sh"
# /sbin's own static copies, apart from /usr's, for recovery.
install_prog mksh sbin/sh
install_prog nologin usr/sbin/nologin

# The utilities (ksenon-utils): cp and ln are mv, chgrp is chown, [ is
# test.
for prog in "$sys"/xn/*; do
        name=${prog##*/}
        case $name in
        *.a)    continue ;;
        esac
        # GNU strip mangles the illumos link-editor's dynamic objects.
        if [ "$name" = mv ]; then
                install_prog "xn/$name" "usr/bin/$name"
        else
                cp "$prog" "$src/usr/bin/$name"
        fi
done
ln "$src/usr/bin/mv" "$src/usr/bin/cp"
ln "$src/usr/bin/mv" "$src/usr/bin/ln"
ln "$src/usr/bin/chown" "$src/usr/bin/chgrp"
ln "$src/usr/bin/test" "$src/usr/bin/["
cp "$sys/ps" "$src/usr/bin/ps"            # dynamic: not stripped
for prog in bc file time; do
        cp "$sys/$prog" "$src/usr/bin/$prog"
done
cp "$sys/libmagic.so.1" "$src/usr/lib64/"
ln -s libmagic.so.1 "$src/usr/lib64/libmagic.so"
belka_release=$(sed -n 's/^#define BELKA_RELEASE *"\(.*\)"$/\1/p' \
    sys/sys/version.h)
# curses and terminfo, for packages and vi
mkdir -p "$src/usr/lib64/pkgconfig" "$src/usr/include"
for name in curses terminfo; do
        cp "$sys/lib$name.so.1" "$src/usr/lib64/"
        ln -s "lib$name.so.1" "$src/usr/lib64/lib$name.so"
        sed -e "s/@RELEASE@/$belka_release/" "usr/lib/compat/curses/$name.pc" \
            > "$src/usr/lib64/pkgconfig/$name.pc"
done
cp "$sys/curses-include/"*.h "$src/usr/include/"
# sndio's library, over audiod, for ported programs (contrib/sndio)
cp "$sys/libsndio.so.7" "$src/usr/lib64/"
ln -s libsndio.so.7 "$src/usr/lib64/libsndio.so"
cp contrib/sndio/sndio.h "$src/usr/include/"
sed -e "s/@RELEASE@/$belka_release/" contrib/sndio/sndio.pc \
    > "$src/usr/lib64/pkgconfig/sndio.pc"
cp contrib/sndio/sio_open.3 contrib/sndio/mio_open.3 \
    contrib/sndio/sioctl_open.3 "$src/usr/share/man/man3/"
cp contrib/sndio/sndio.7 "$src/usr/share/man/man7/"

cp "$sys/hostname" "$src/usr/bin/hostname"
cp "$sys/stty" "$src/usr/bin/stty"
cp "$sys/gzip" "$src/usr/bin/gzip"
for name in gunzip gzcat zcat; do
        ln "$src/usr/bin/gzip" "$src/usr/bin/$name"
done
mkdir -p "$src/usr/share/licenses/gzip"
cp contrib/netbsd/usr.bin/gzip/NOTICE "$src/usr/share/licenses/gzip/"
mkdir -p "$src/usr/share/licenses/stty"
cp contrib/netbsd/bin/stty/NOTICE "$src/usr/share/licenses/stty/"
# terminfo: the programs, the descriptions' source (/etc/rc compiles
# the database), and ed.
for prog in tic infocmp tput passwd su less mandoc; do
        cp "$sys/$prog" "$src/usr/bin/$prog"    # dynamic: not stripped
done
for prog in tabs mesg write newgrp uuencode uudecode ctags; do
        cp "$sys/$prog" "$src/usr/bin/$prog"
done
# Development tools remain unstripped: GNU strip damages dynamic illumos ELF.
for prog in bmake gmake m4 tsort yacc lex ld ar nm samu muon; do
        cp "$sys/$prog" "$src/usr/bin/$prog"
done
mkdir -p "$src/usr/share/licenses/samurai" "$src/usr/share/licenses/muon"
cp contrib/samurai/LICENSE "$src/usr/share/licenses/samurai/"
cp -R contrib/muon/LICENSES/. "$src/usr/share/licenses/muon/"
ln "$src/usr/bin/gmake" "$src/usr/bin/make"
ln "$src/usr/bin/samu" "$src/usr/bin/ninja"
ln "$src/usr/bin/yacc" "$src/usr/bin/byacc"
ln "$src/usr/bin/lex" "$src/usr/bin/flex"
cp contrib/gmake/build-aux/install-sh "$src/usr/bin/install"
chmod 755 "$src/usr/bin/install"
cp usr/bin/ranlib/ranlib.sh "$src/usr/bin/ranlib"
chmod 755 "$src/usr/bin/ranlib"
cp "$sys/illumos-ld/sgsmsg" "$src/usr/libexec/sgsmsg"
mkdir -p "$src/usr/share/mk"
cp usr/share/mk/sys.mk "$src/usr/share/mk/sys.mk"
for prog in make m4 tsort; do
        mkdir -p "$src/usr/share/licenses/$prog"
        cp "contrib/netbsd/usr.bin/$prog/NOTICE" "$src/usr/share/licenses/$prog/"
done
mkdir -p "$src/usr/share/licenses/gmake" "$src/usr/share/licenses/byacc" \
    "$src/usr/share/licenses/flex"
cp contrib/gmake/COPYING "$src/usr/share/licenses/gmake/"
cp contrib/netbsd/external/bsd/byacc/dist/LICENSE \
    contrib/netbsd/external/bsd/byacc/dist/NOTICE "$src/usr/share/licenses/byacc/"
cp contrib/netbsd/external/bsd/flex/dist/COPYING \
    contrib/netbsd/external/bsd/flex/dist/COPYING.LIB \
    contrib/netbsd/external/bsd/flex/dist/NOTICE "$src/usr/share/licenses/flex/"
ln "$src/usr/bin/less" "$src/usr/bin/more"
for name in man apropos whatis makewhatis; do
        ln "$src/usr/bin/mandoc" "$src/usr/bin/$name"
done
cp "$sys/pax" "$src/usr/bin/pax"
ln "$src/usr/bin/pax" "$src/usr/bin/tar"
ln "$src/usr/bin/pax" "$src/usr/bin/cpio"

mkdir -p "$src/usr/share/man/man1" "$src/usr/share/man/man3" \
    "$src/usr/share/man/man5" "$src/usr/share/man/man7" "$src/usr/share/man/man8"
cp "$sys/file.1" contrib/bc/manuals/bc.1 usr/bin/time/time.1 \
    "$src/usr/share/man/man1/"
for prog in tabs mesg ctags; do
        cp "contrib/freebsd/usr.bin/$prog/$prog.1" "$src/usr/share/man/man1/"
done
cp usr/bin/newgrp/newgrp.1 usr/bin/write/write.1 usr/bin/uuencode/uuencode.1 \
    "$src/usr/share/man/man1/"
ln "$src/usr/share/man/man1/uuencode.1" "$src/usr/share/man/man1/uudecode.1"
cp contrib/freebsd/usr.bin/bintrans/uuencode.format.5 "$src/usr/share/man/man5/"
mkdir -p "$src/usr/share/licenses/stage3"
cp contrib/freebsd/usr.bin/NOTICE.stage3 "$src/usr/share/licenses/stage3/NOTICE"
cp "$sys/libmagic.3" "$src/usr/share/man/man3/"
cp "$sys/magic.5" "$src/usr/share/man/man5/"
mkdir -p "$src/usr/share/licenses/file" "$src/usr/share/licenses/bc"
cp contrib/file/COPYING contrib/file/AUTHORS contrib/file/README.belka \
    "$src/usr/share/licenses/file/"
cp contrib/bc/LICENSE.md contrib/bc/NOTICE.md contrib/bc/README.belka \
    "$src/usr/share/licenses/bc/"
for section in 1 5 7 8; do
        for page in contrib/mandoc/*.$section; do
                case ${page##*/} in
                catman.8|mandocd.8|man.cgi.8|demandoc.1|soelim.1) continue ;;
                esac
                cp "$page" "$src/usr/share/man/man$section/"
        done
done
cp contrib/illumos-ld/usr/src/man/man1/ar.1 \
    contrib/illumos-ld/usr/src/man/man1/nm.1 \
    contrib/illumos-ld/usr/src/man/man1/ld.1 "$src/usr/share/man/man1/"
cp contrib/netbsd/external/bsd/flex/dist/doc/flex.1 "$src/usr/share/man/man1/lex.1"
ln "$src/usr/share/man/man1/lex.1" "$src/usr/share/man/man1/flex.1"
cp contrib/netbsd/usr.bin/make/make.1 "$src/usr/share/man/man1/bmake.1"
cp contrib/samurai/samu.1 "$src/usr/share/man/man1/samu.1"
cp contrib/netbsd/sbin/newfs_msdos/newfs_msdos.8 \
    contrib/netbsd/sbin/fsck_msdos/fsck_msdos.8 "$src/usr/share/man/man8/"
ln "$src/usr/share/man/man1/samu.1" "$src/usr/share/man/man1/ninja.1"
cp contrib/gmake/doc/make.1 "$src/usr/share/man/man1/gmake.1"
# NetBSD's pages say /libexec; Belka's is /usr/libexec.
sed s,/libexec/dhcpcd,/usr/libexec/dhcpcd,g contrib/dhcpcd/src/dhcpcd.8 \
    > "$src/usr/share/man/man8/dhcpcd.8"
sed s,/libexec/dhcpcd,/usr/libexec/dhcpcd,g contrib/dhcpcd/src/dhcpcd.conf.5 \
    > "$src/usr/share/man/man5/dhcpcd.conf.5"
ln "$src/usr/share/man/man1/gmake.1" "$src/usr/share/man/man1/make.1"
# Dropbear's pages, also under the names its programs have here.
cp contrib/dropbear/manpages/dropbear.8 "$src/usr/share/man/man8/"
ln "$src/usr/share/man/man8/dropbear.8" "$src/usr/share/man/man8/sshd.8"
cp contrib/dropbear/manpages/dbclient.1 contrib/dropbear/manpages/dropbearkey.1 \
    contrib/dropbear/manpages/dropbearconvert.1 "$src/usr/share/man/man1/"
ln "$src/usr/share/man/man1/dbclient.1" "$src/usr/share/man/man1/ssh.1"
ln "$src/usr/share/man/man1/dropbearkey.1" "$src/usr/share/man/man1/ssh-keygen.1"
cp contrib/netbsd/usr.bin/m4/m4.1 contrib/netbsd/usr.bin/tsort/tsort.1 \
    contrib/netbsd/external/bsd/byacc/dist/yacc.1 "$src/usr/share/man/man1/"
cp contrib/netbsd/bin/stty/stty.1 contrib/netbsd/bin/pax/pax.1 \
    contrib/netbsd/bin/pax/tar.1 contrib/netbsd/bin/pax/cpio.1 \
    "$src/usr/share/man/man1/"
cp contrib/netbsd/external/bsd/less/dist/less.1 \
    "$src/usr/share/man/man1/less.1"
ln "$src/usr/share/man/man1/less.1" "$src/usr/share/man/man1/more.1"
sed -e 's/@PACKAGE_VERSION@/6.24.16/g' \
    -e 's/@PACKAGE_ORIGIN@/Astron/g' -e 's/@PACKAGE_DATE@/2025-07-09/g' \
    -e 's/@PACKAGE_ENGLISH_DATE@/July 9, 2025/g' \
    -e 's|@PACKAGE_BUGREPORT@|https://www.tcsh.org/|g' \
    -e 's|@PACKAGE_MAILLIST@|https://www.tcsh.org/|g' contrib/tcsh/tcsh.man.in \
    > "$src/usr/share/man/man1/tcsh.1"
cp contrib/zsh/Doc/*.1 "$src/usr/share/man/man1/"
cp contrib/pkgconf/man/pkgconf.1 "$src/usr/share/man/man1/"
ln "$src/usr/share/man/man1/pkgconf.1" "$src/usr/share/man/man1/pkg-config.1"
cp contrib/pkgconf/man/pc.5 contrib/pkgconf/man/pkgconf-personality.5 \
    "$src/usr/share/man/man5/"
cp contrib/libarchive/tar/bsdtar.1 "$src/usr/share/man/man1/"
cp contrib/xz/src/xz/xz.1 contrib/zstd/programs/zstd.1 "$src/usr/share/man/man1/"
for name in unxz xzcat lzma unlzma lzcat; do
        ln "$src/usr/share/man/man1/xz.1" "$src/usr/share/man/man1/$name.1"
done
for name in unzstd zstdcat zstdmt; do
        ln "$src/usr/share/man/man1/zstd.1" "$src/usr/share/man/man1/$name.1"
done
cp contrib/libarchive/libarchive/libarchive-formats.5 \
    contrib/libarchive/libarchive/tar.5 contrib/libarchive/libarchive/cpio.5 \
    contrib/libarchive/libarchive/mtree.5 "$src/usr/share/man/man5/"
cp usr/sbin/accounts/accounts.8 "$src/usr/share/man/man8/useradd.8"
cp usr/sbin/netcfg/netcfg.8 "$src/usr/share/man/man8/netcfg.8"
cp usr/sbin/spfctl/spfctl.8 "$src/usr/share/man/man8/spfctl.8"
cp usr/sbin/uvnetd/uvnetd.8 "$src/usr/share/man/man8/uvnetd.8"
cp usr/sbin/rv100d/rv100d.8 "$src/usr/share/man/man8/rv100d.8"
cp usr/sbin/skld/skld.8 "$src/usr/share/man/man8/skld.8"
cp usr/sbin/audiod/audiod.8 "$src/usr/share/man/man8/audiod.8"
cp usr/sbin/uadmin/uadmin.8 "$src/usr/share/man/man8/uadmin.8"
cp usr/sbin/mount/mount.8 "$src/usr/share/man/man8/mount.8"
ln "$src/usr/share/man/man8/mount.8" "$src/usr/share/man/man8/umount.8"
cp usr/sbin/chroot/chroot.8 "$src/usr/share/man/man8/chroot.8"
cp usr/sbin/bindroot/bindroot.8 "$src/usr/share/man/man8/bindroot.8"
mkdir -p "$src/usr/share/xbps-src/chroot-style"
install -m 0755 usr/share/xbps-src/chroot-style/belka.sh \
    "$src/usr/share/xbps-src/chroot-style/belka.sh"
cp contrib/netbsd/sbin/ping/ping.8 "$src/usr/share/man/man8/ping.8"
for page in usr.bin/logger/logger.1 usr.bin/cal/cal.1 usr.bin/nohup/nohup.1 \
    usr.bin/split/split.1 usr.bin/fold/fold.1 bin/kill/kill.1 \
    usr.bin/rev/rev.1 usr.bin/yes/yes.1 usr.bin/nl/nl.1 usr.bin/join/join.1 \
    usr.bin/expand/expand.1 usr.bin/script/script.1 usr.bin/pr/pr.1 \
    usr.bin/csplit/csplit.1 external/bsd/cron/dist/crontab.1; do
        cp "contrib/netbsd/$page" "$src/usr/share/man/man1/"
done
ln "$src/usr/share/man/man1/expand.1" "$src/usr/share/man/man1/unexpand.1"
cp contrib/netbsd/bin/sync/sync.8 contrib/netbsd/usr.bin/renice/renice.8 \
    contrib/netbsd/external/bsd/cron/dist/cron.8 "$src/usr/share/man/man8/"
mkdir -p "$src/usr/share/man/man5"
cp contrib/netbsd/external/bsd/cron/dist/crontab.5 "$src/usr/share/man/man5/"
cp contrib/netbsd/usr.bin/whois/whois.1 usr/bin/traceroute/traceroute.1 \
    usr/bin/xdig/xdig.1 usr/bin/dnstools/host.1 usr/bin/dnstools/dig.1 \
    "$src/usr/share/man/man1/"
ln "$src/usr/share/man/man1/dig.1" "$src/usr/share/man/man1/drill.1"
for name in usermod userdel groupadd groupmod groupdel acctrecover; do
        ln "$src/usr/share/man/man8/useradd.8" "$src/usr/share/man/man8/$name.8"
done
cp usr/bin/chsh/chsh.1 usr/bin/getopt/getopt.1 usr/bin/nproc/nproc.1 usr/bin/ipcs/ipcs.1 usr/bin/ipcrm/ipcrm.1 usr/bin/priocntl/priocntl.1 usr/bin/w/w.1 contrib/netbsd/usr.bin/gzip/gzip.1 \
    contrib/openbsd/usr.bin/signify/signify.1 \
    usr/bin/audioplay/audioplay.1 usr/bin/audiorecord/audiorecord.1 \
    usr/bin/audioctl/audioctl.1 \
    contrib/netbsd/usr.bin/diff/diff.1 contrib/netbsd/usr.bin/patch/patch.1 \
    "$src/usr/share/man/man1/"
ln "$src/usr/share/man/man1/w.1" "$src/usr/share/man/man1/uptime.1"
for name in gunzip gzcat zcat; do
        ln "$src/usr/share/man/man1/gzip.1" "$src/usr/share/man/man1/$name.1"
done

# xbps's pages and sample configuration, with Belka's paths (mk/xbps.mk)
# for upstream's, and without https or Void's mirrors.
mkdir -p "$src/usr/share/xbps.d/keys" "$src/usr/share/man/man7"
# The keys the base trusts for any repository: Belka's own.
for key in usr/share/xbps.d/keys/*.pub; do
        [ ! -f "$key" ] || cp "$key" "$src/usr/share/xbps.d/keys/"
done
for page in contrib/xbps/bin/*/*.1 contrib/xbps/data/xbps.7 \
    contrib/xbps/data/xbps.d.5 contrib/xbps/data/xbps.conf; do
        case $page in
        *.conf) dest=usr/share/xbps.d ;;
        *)      dest=usr/share/man/man${page##*.} ;;
        esac
        sed -e 's,/etc/xbps\.d,/etc/opt/xbps.d,g' \
            -e 's,var/db/xbps,var/opt/xbps,g' \
            -e 's,var/cache/xbps,var/opt/xbps/cache,g' \
            -e 's/ftp, http or https/ftp or http/' \
            -e '/^#.*repository=https:/d' \
            -e 's|https://repo-default.voidlinux.org/current|http://repo.example.org/current|' \
            -e '/REPOSITORY MIRRORS/,/xmirror/d' \
            "$page" > "$src/$dest/${page##*/}"
done
for name in less mandoc pax zlib diff patch; do
        mkdir -p "$src/usr/share/licenses/$name"
done
cp contrib/netbsd/external/bsd/less/dist/LICENSE \
    "$src/usr/share/licenses/less/"
cp contrib/mandoc/LICENSE contrib/mandoc/NOTICE "$src/usr/share/licenses/mandoc/"
cp contrib/netbsd/bin/pax/NOTICE "$src/usr/share/licenses/pax/"
cp contrib/zlib/README "$src/usr/share/licenses/zlib/"
cp contrib/netbsd/usr.bin/diff/NOTICE "$src/usr/share/licenses/diff/"
cp contrib/netbsd/usr.bin/patch/NOTICE "$src/usr/share/licenses/patch/"

cp usr/bin/clear/clear.sh "$src/usr/bin/clear"
# sed, grep and awk (NetBSD's); egrep and fgrep are grep.
for prog in sed grep awk diff patch; do
        cp "$sys/$prog" "$src/usr/bin/$prog"
done
ln "$src/usr/bin/grep" "$src/usr/bin/egrep"
ln "$src/usr/bin/grep" "$src/usr/bin/fgrep"
# mktemp, seq, stat, find, xargs, getconf (NetBSD's); readlink is stat.
for prog in mktemp seq stat find xargs getconf; do
        cp "$sys/$prog" "$src/usr/bin/$prog"
done
ln "$src/usr/bin/stat" "$src/usr/bin/readlink"
# vi (nvi): ex and view are vi; its recovery files go in
# /var/tmp/vi.recover.
cp "$sys/vi" "$src/usr/bin/vi"
ln "$src/usr/bin/vi" "$src/usr/bin/ex"
ln "$src/usr/bin/vi" "$src/usr/bin/view"
mkdir -p "$src/var/tmp/vi.recover"
install_prog ed usr/bin/ed
install_prog ed sbin/ed
mkdir -p "$src/usr/share/misc"
cp contrib/netbsd/share/terminfo/terminfo "$src/usr/share/misc/terminfo"
cp "$sys/obj/file/magic" "$sys/obj/file/magic.mgc" "$src/usr/share/misc/"
# And Belka's console's own (TERM=belka, /etc/ttys).
cat etc/terminfo.belka >> "$src/usr/share/misc/terminfo"
cp "$libdir/ld.so.1" "$libdir/libc.so.1" "$src/usr/lib64/"
cp -R "$sys/sdk/." "$src/"
cp "$sys/obj/file/magic.h" "$src/usr/include/"
mkdir -p "$src/usr/share/licenses/mlibc" "$src/usr/share/licenses/compiler-runtime"
cp contrib/mlibc/LICENSE contrib/mlibc/LICENSE.unicode "$src/usr/share/licenses/mlibc/"
cp -R contrib/compiler-runtime-licenses/. "$src/usr/share/licenses/compiler-runtime/"
# GCC's C++ runtime, once the cross compiler has been built: libgcc_s
# (the unwinder) and libstdc++, which g++ links programs against. They
# are the base's, so a C++ port runs without the compiler installed.
cxxrt=build/toolchain-cross/x86_64-unknown-belka/lib
if [ -f "$cxxrt/libstdc++.so.6" ]; then
        for lib in libgcc_s.so.1 libstdc++.so.6; do
                $STRIP --strip-debug -o "$src/usr/lib64/$lib" "$cxxrt/$lib"
        done
fi

for f in rc rc.conf ttys passwd shadow group shells profile vfstab \
    hosts resolv.conf services defaults/rc.conf dhcpcd.conf inetd.conf \
    syslog.conf spf.conf; do
        cp "etc/$f" "$src/etc/$f"
done
cp contrib/ukiyoe/data/ukdm.conf "$src/etc/ukdm.conf"
# /bin is /usr/bin, and /var/log the shared prefix's logs.
ln -s usr/bin "$src/bin"
ln -s opt/log "$src/var/log"
# The mount table is the kernel's (devfs).
ln -s ../dev/mnttab "$src/etc/mnttab"
# The start-up scripts: NetBSD's rc.subr and some of its rc.d, and
# Belka's own (etc/rc.d).
mkdir -p "$src/etc/rc.d"
cp contrib/netbsd/etc/rc.subr "$src/etc/rc.subr"
cp contrib/netbsd/etc/rc.d/* etc/rc.d/* "$src/etc/rc.d/"
# The static routes, for rc.d/staticroute.
mkdir -p "$src/etc/routed"
cp etc/routed/static_route.conf "$src/etc/routed/static_route.conf"
# dnscache's root: the clients it serves, and where it starts from.
cp -R etc/dnscache "$src/etc/dnscache"
mkdir -p "$src/etc/dnscache/root/servers"

if [ $test -eq 1 ]; then
        install_prog boottest usr/tests/boottest
        install_prog exectest usr/tests/exectest
        install_prog tmpfsrace usr/tests/tmpfsrace
        install_prog swaptest usr/tests/swaptest
        install_prog waittest usr/tests/waittest
        install_prog proctest usr/tests/proctest
        install_prog ipctest usr/tests/ipctest
        install_prog timertest usr/tests/timertest
        install_prog priotest usr/tests/priotest
        install_prog mlocktest usr/tests/mlocktest
        install_prog misctest usr/tests/misctest
        install_prog pcitest usr/tests/pcitest
        install_prog inputtest usr/tests/inputtest
        install_prog shmtest usr/tests/shmtest
        install_prog pcmtest usr/tests/pcmtest
        install_prog mixtest usr/tests/mixtest
        install_prog audiodtest usr/tests/audiodtest
        install_prog aporttest usr/tests/aporttest
        install_prog rectest usr/tests/rectest
        install_prog sndiotest usr/tests/sndiotest
        install_prog wavgen usr/tests/wavgen
        cp usr/tests/mixscene.sh "$src/usr/tests/mixscene.sh"
        cp usr/tests/audiostate.sh "$src/usr/tests/audiostate.sh"
        install_prog dmtest usr/tests/dmtest
        install_prog uktest usr/tests/uktest
        install_prog uvnettest usr/tests/uvnettest
        install_prog dlpromisc usr/tests/dlpromisc
        install_prog detachtest usr/tests/detachtest
        install_prog fbtest usr/tests/fbtest
        install_prog gfxtest usr/tests/gfxtest
        install_prog parfix usr/tests/parfix
        cp usr/tests/exectest.c "$src/usr/tests/"
        cp usr/tests/utiltest.sh usr/tests/compiler.sh usr/tests/buildtools.sh \
            usr/tests/fattest.sh usr/tests/partest.sh usr/tests/signify.sh \
            usr/tests/xbps.sh usr/tests/sysinstall.sh \
            "$src/usr/tests/"
        install_prog pksigtest usr/tests/pksigtest
        mkdir -p "$src/usr/tests/signify"
        cp contrib/openbsd/regress/usr.bin/signify/* "$src/usr/tests/signify/"
        # ksenon-utils' own suite, over a directory of just its 50
        # utilities and their links, as its tests/run.sh expects (../cmd).
        mkdir -p "$src/usr/tests/xn/cmd" "$src/usr/tests/xn/tests"
        cp contrib/ksenon-utils/tests/run.sh "$src/usr/tests/xn/tests/run.sh"
        for prog in "$sys"/xn/*; do
                case ${prog##*/} in *.a) continue ;; esac
                ln "$src/usr/bin/${prog##*/}" "$src/usr/tests/xn/cmd/${prog##*/}"
        done
        for l in cp ln; do
                ln "$src/usr/bin/mv" "$src/usr/tests/xn/cmd/$l"
        done
        ln "$src/usr/bin/chown" "$src/usr/tests/xn/cmd/chgrp"
        ln "$src/usr/bin/test" "$src/usr/tests/xn/cmd/["
        # crypt("belka-test", "$sha1$24680$belkatst$"); boottest logs in
        # with it, so Belka's crypt checks it.
        hash='$sha1$24680$belkatst$XycoewmXxvwRJYfMFY3Jpt0BG5Li'
        echo "test:x:100:100:Boot test:/usr/people/test:/bin/sh" \
            >> "$src/etc/passwd"
        echo "test:$hash:$(($(date +%s) / 86400))::::::" >> "$src/etc/shadow"
        # A second user with the same password, for su's check of one.
        echo "test2:x:101:100:Boot test 2:/usr/people/test:/bin/sh" \
            >> "$src/etc/passwd"
        echo "test2:$hash:$(($(date +%s) / 86400))::::::" >> "$src/etc/shadow"
        # And a third, whose password ageing boottest changes.
        echo "test3:x:102:100:Boot test 3:/usr/people/test:/bin/sh" \
            >> "$src/etc/passwd"
        echo "test3:$hash:$(($(date +%s) / 86400))::::::" >> "$src/etc/shadow"
        # test may run bindroot; test2 may not.
        sed 's/^build:\*:80:$/build:*:80:test/' "$src/etc/group" \
            > "$src/etc/group.new"
        mv "$src/etc/group.new" "$src/etc/group"
        mkdir -p "$src/usr/people/test"
        echo belkatest > "$src/etc/myname"     # the hostname script
        # A static route, which boottest looks for.
        printf '10.77.0.0/16\t10.0.2.2\t# boottest\n' \
            >> "$src/etc/routed/static_route.conf"
        # dnscache's root server: boottest's own, on the loopback.
        echo 127.0.0.53 > "$src/etc/dnscache/roots"
        cat > "$src/etc/rc.local" <<'EOF'
# The boot test: in the background, so that init goes on to multi-user.
/usr/tests/boottest test belka-test 100 /usr/people/test &
EOF
        # The boot and its tests under the shipped S-PF policy.
        printf '\n# The test image: S-PF on (rc.d/spf).\nspf=YES\n' \
            >> "$src/etc/rc.conf"
fi

# Ukiyo-e's fonts alone are some 23M.
image_size=256M
image_inodes=4096
if [ -f build/native-compiler-sdk/assembler.stamp ]; then
        cp -R build/native-compiler-sdk/usr/. "$src/usr/"
fi
if [ -f build/native-compiler-sdk/compiler.stamp ]; then
        cp "$sys/c99" "$src/usr/bin/c99"
        cp usr/bin/c99/c99.1 "$src/usr/share/man/man1/"
        image_size=512M
        image_inodes=32768
fi
if [ -f build/native-libc-sdk/libc.stamp ]; then
        cp -R build/native-libc-sdk/usr/. "$src/usr/"
fi
if [ -f build/native-object-sdk/objects.stamp ]; then
        cp -R build/native-object-sdk/usr/. "$src/usr/"
fi
if [ -f build/native-gcc-source-sdk/gcc-source.stamp ]; then
        cp -R build/native-gcc-source-sdk/usr/. "$src/usr/"
        image_size=8G
        image_inodes=262144
fi

# The base's parts, which xbps shows as installed packages: those that
# are in this image.
mkdir -p "$src/usr/share/xbps.d/base"
base_parts="world kernel ukiyoe compiler xbps"
for part in $base_parts; do
        sed "s/@RELEASE@/$belka_release/" usr/share/xbps.d/base/$part.plist \
            > "$src/usr/share/xbps.d/base/$part.plist"
done
# Without the C++ runtime, world has no libgcc_s or libstdc++.
if [ ! -f "$cxxrt/libstdc++.so.6" ]; then
        sed "/<string>libgcc/d; /<string>libstdc++/d" \
            usr/share/xbps.d/base/world.plist |
            sed "s/@RELEASE@/$belka_release/" \
            > "$src/usr/share/xbps.d/base/world.plist"
fi
# Without GCC, the compiler fileset is the headers, make and the rest.
if [ ! -f build/native-compiler-sdk/compiler.stamp ]; then
        sed "/<string>gcc-/d; /<string>lib/d" \
            usr/share/xbps.d/base/compiler.plist |
            sed "s/@RELEASE@/$belka_release/" \
            > "$src/usr/share/xbps.d/base/compiler.plist"
fi
image_size=${ROOT_SIZE:-$image_size}
if [ "$xfs_seed" -eq 1 ]; then
        install -m 0755 tools/xfs-root-install.sh "$src/usr/tests/xfs-root-install"
        tab=$(printf '\t')
        sed "s,${tab}/${tab}ext2fs${tab}1${tab},${tab}/${tab}xfs${tab}-${tab}," \
            "$src/etc/vfstab" > "$src/etc/vfstab.new"
        mv "$src/etc/vfstab.new" "$src/etc/vfstab"
fi
if [ -n "$rootdev" ]; then
        tab=$(printf '\t')
        sed "s,^/dev/vd0$tab,/dev/$rootdev$tab," "$src/etc/vfstab" \
            > "$src/etc/vfstab.new"
        mv "$src/etc/vfstab.new" "$src/etc/vfstab"
        # The stick's first partition is its EFI system partition
        # (tools/mklive.sh), which sysinstall mounts to change the kernel.
        case $rootdev in
        *p2)    printf '%s\t-\t/stand/efi\tdosfs\t-\tno\t-\n' \
                    "/dev/${rootdev%2}1" >> "$src/etc/vfstab" ;;
        esac
        # A live stick goes on real machines: their Intel LAN too.
        cat >> "$src/etc/rc.conf" <<'EOF'

# A live stick's: the interfaces of real machines too (those absent
# are passed over).
net_interfaces="vionet0 e1000g0"
ifaddr_e1000g0="DHCP"
EOF
fi
# Reserve the IDs in the finished base account lists.
awk -F: 'NF == 7 { print $3 }' "$src/etc/passwd" |
    sort -nu > "$src/etc/uid.history"
awk -F: 'NF == 4 { print $3 }' "$src/etc/group" |
    sort -nu > "$src/etc/gid.history"
# What sysinstall brings a release by: its keys, and the kernel.
mkdir -p "$src/usr/share/sysinstall/keys" "$src/stand/efi" \
    "$src/usr/share/man/man8"
for key in usr/share/sysinstall/keys/*.pub; do
        [ ! -f "$key" ] || cp "$key" "$src/usr/share/sysinstall/keys/"
done
cp usr/sbin/sysinstall/sysinstall.8 "$src/usr/share/man/man8/"
cp etc/sysinstall.conf "$src/etc/sysinstall.conf"
if [ -n "${BELKA_KERNEL:-}" ]; then
        $STRIP --strip-debug -o "$src/stand/belka" "$BELKA_KERNEL"
        cp "$BELKA_LOADER/BOOTX64.EFI" "$src/stand/"
        mkdir -p "$src/usr/share/licenses/limine"
        cp "$BELKA_LOADER/LICENSE" "$src/usr/share/licenses/limine/"
fi
[ -z "$edit" ] || sh "$edit" "$src"

rm -f "$img"
$FAKEROOT sh -c '
        set -e
        src=$1
        chown -R 0:0 "$src"
        chmod 0755 "$src"/sbin/* "$src"/usr/libexec/* \
            "$src"/usr/bin/* "$src"/usr/sbin/* "$src"/etc/rc.d/*
        chmod 4555 "$src/usr/bin/login" "$src/usr/bin/passwd" \
            "$src/usr/bin/su" "$src/usr/bin/chsh" \
            "$src/usr/bin/ping" "$src/usr/bin/traceroute" \
            "$src/usr/bin/crontab" "$src/usr/bin/newgrp"
        chgrp 80 "$src/usr/sbin/bindroot"
        chmod 4750 "$src/usr/sbin/bindroot"
        chmod 0400 "$src/etc/shadow"
        chmod 0600 "$src/etc/uid.history" "$src/etc/gid.history"
        chmod 1777 "$src/tmp" "$src/var/tmp" "$src/var/tmp/vi.recover"
        chmod 0700 "$src/adm"
        chmod 0700 "$src/var/cron" "$src/var/cron/tabs"
        chgrp 45 "$src/var/adm/utmpx" "$src/var/adm/wtmpx"
        chmod 0664 "$src/var/adm/utmpx" "$src/var/adm/wtmpx"
        if [ -d "$src/usr/people/test" ]; then
                chown 100:100 "$src/usr/people/test"
        fi
        chmod 0644 "$src"/stand/[bB]* 2>/dev/null || true
        [ -z "$9" ] || cp -R "$src/." "$9/"
        sh tools/mkfilesets.sh ${6:+-R "$6"} tools/filesets "$src" "$7" "$8"
        "$2" -q -F -t ext2 -b 4096 -N "$5" -L belkaroot -d "$src" "$3" "$4"
' sh "$src" "$MKE2FS" "$img" "$image_size" "$image_inodes" \
    "$releasedir" "$belka_release" \
    "${BELKA_BUILD:-$(date -u +%Y%m%d%H%M%S)}" "${KEEP_TREE:-}"

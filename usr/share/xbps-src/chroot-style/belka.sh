#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-19
# SPDX-License-Identifier: MIT
#
# xbps-src's chroot style for Belka (XBPS_CHROOT_CMD=belka), called as
# the others are:
#
#   belka.sh MASTERDIR DISTDIR HOSTDIR EXTRA_ARGS COMMAND [ARGUMENT ...]
#
# It runs COMMAND with MASTERDIR as its root through bindroot(8). The
# base system in it is the one running: /sbin and what is in /usr are the
# system's, read-only, and /bin is a link into /usr, so a build neither
# installs nor changes any part of the base. /usr/people is left out: a
# build sees nobody's home directory. Beside them are the package tree
# DISTDIR, read-only at /void-packages, HOSTDIR (if given)
# read-write at /host, the system's /dev and /proc read-only (their
# devices and processes still work), and each -b FROM:TO of EXTRA_ARGS
# read-write at TO. There is no /sys, and /tmp is MASTERDIR's own.
# Nothing is mounted inside MASTERDIR itself, so removing it is safe
# even while a build is running. The caller must be in the group build.

MASTERDIR=$1
DISTDIR=$2
HOSTDIR=$3
EXTRA_ARGS=$4
CMD=$5
BINDROOT=${BINDROOT:-/usr/sbin/bindroot}

if [ -z "$MASTERDIR" ] || [ -z "$DISTDIR" ] || [ -z "$CMD" ]; then
	echo "$0: MASTERDIR, DISTDIR and COMMAND are needed" >&2
	exit 1
fi
shift 5
if [ ! -x "$BINDROOT" ]; then
	echo "$0: $BINDROOT cannot be run: is this user in the group build?" >&2
	exit 1
fi

base="-r /sbin:/sbin"
basedirs=
for d in /usr/*; do
	[ -d "$d" ] && [ ! -h "$d" ] && [ "$d" != /usr/people ] || continue
	base="$base -r $d:$d"
	basedirs="$basedirs $d"
done

set -f		# EXTRA_ARGS is split on blanks, as xbps-src gives it
binds=
dirs="/sbin /void-packages /dev /proc"
want=
for word in $EXTRA_ARGS; do
	case $want$word in
	-b)	want=-b ;;
	-b?*)	spec=${word#-b}
		want=
		case $spec in
		?*:/?*)	;;
		*)	echo "$0: -b $spec: want FROM:TO, TO absolute" >&2
			exit 1 ;;
		esac
		binds="$binds -b $spec"
		dirs="$dirs ${spec#*:}" ;;
	*)	echo "$0: $word: only -b FROM:TO is known" >&2
		exit 1 ;;
	esac
done
if [ -n "$want" ]; then
	echo "$0: -b needs FROM:TO" >&2
	exit 1
fi
if [ -n "$HOSTDIR" ]; then
	binds="-b $HOSTDIR:/host $binds"
	dirs="$dirs /host"
fi
for d in $basedirs $dirs; do
	mkdir -p "$MASTERDIR$d" || exit 1
done
[ -h "$MASTERDIR/bin" ] || [ -d "$MASTERDIR/bin" ] ||
    ln -s usr/bin "$MASTERDIR/bin" || exit 1
exec "$BINDROOT" $base -r "$DISTDIR:/void-packages" $binds \
    -r /dev:/dev -r /proc:/proc "$MASTERDIR" "$CMD" "$@"

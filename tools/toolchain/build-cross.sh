#!/bin/sh
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-18
# SPDX-License-Identifier: MIT
set -eu
repo=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
mkdir -p "$repo/build/toolchain-cross-gcc"
rt=$repo/build/toolchain-cross/lib/gcc/x86_64-unknown-belka/14.2.0
mkdir -p "$rt"
# Keep mlibc's array boundaries alongside GCC's exception registration CRT.
gcc -DBELKA_CRT_ARRAYS_ONLY -c "$repo/usr/lib/crt/crtbegin.S" \
    -o "$rt/belka-crtbegin.o.tmp"
gcc -c "$repo/usr/lib/crt/crtend.S" \
    -o "$rt/belka-crtend.o.tmp"
mv "$rt/belka-crtbegin.o.tmp" "$rt/belka-crtbegin.o"
mv "$rt/belka-crtend.o.tmp" "$rt/belka-crtend.o"
cd "$repo/build/toolchain-cross-gcc"
# The target's tools are the host's binutils (illumos ld links). GCC's
# wrappers for them are fixed at configure time, and libgcc's shared
# library needs nm to make its version map.
tools=$repo/build/toolchain-cross/x86_64-unknown-belka/bin
mkdir -p "$tools"
for tool in ar nm ranlib strip objdump; do
        ln -sf "$(command -v $tool)" "$tools/$tool"
done
ln -sf "$(command -v as)" "$tools/as"
ln -sf "$repo/build/tools/illumos-ld/ld" "$tools/ld"
# The target's libraries link with -z ignore: libstdc++ asks for -lm,
# which mlibc keeps in libc, and an empty libm.so is the compiler's alone.
"$repo/build/toolchain-src/gcc-14.2.0/configure" \
    --with-build-time-tools="$tools" \
    --target=x86_64-unknown-belka --prefix="$repo/build/toolchain-cross" \
    --with-sysroot="$repo/build/sysroot-gcc" --with-as="$(command -v as)" \
    --with-ld="$repo/build/tools/illumos-ld/ld" \
    --enable-languages=c,c++ --disable-bootstrap --disable-multilib \
    --enable-shared --enable-symvers=no --disable-nls --disable-lto \
    LDFLAGS_FOR_TARGET=-Wl,-z,ignore \
    --disable-libsanitizer \
    --disable-libquadmath --disable-libgomp --disable-libatomic \
    --disable-libssp --disable-libvtv --disable-libcc1 --without-isl \
    --enable-threads=posix \
    --enable-initfini-array
${MAKE:-make} -j"${JOBS:-8}" all-gcc
${MAKE:-make} install-gcc

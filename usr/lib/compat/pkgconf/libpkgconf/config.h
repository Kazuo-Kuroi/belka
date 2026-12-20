/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 *
 * pkgconf's configuration for Belka, in place of the config.h its meson
 * or configure build makes. mlibc has the BSD string functions, so
 * bsdstubs.c defines nothing; pledge and unveil are OpenBSD's.
 *
 * Packages install under /opt (decisions.md, 2026-12-17), so their
 * pkgconfig directories come first, then the base's. /usr/lib64 and
 * /usr/include are the system directories, which pkgconf leaves out of
 * --libs and --cflags.
 */

#ifndef BELKA_PKGCONF_CONFIG_H
#define BELKA_PKGCONF_CONFIG_H

#define HAVE_STRLCAT 1
#define HAVE_STRLCPY 1
#define HAVE_STRNDUP 1
#define HAVE_REALLOCARRAY 1
#define HAVE_DECL_STRLCAT 1
#define HAVE_DECL_STRLCPY 1
#define HAVE_DECL_STRNDUP 1
#define HAVE_DECL_REALLOCARRAY 1
#define HAVE_DECL_PLEDGE 0
#define HAVE_DECL_UNVEIL 0

#define PACKAGE_NAME "pkgconf"
#define PACKAGE_VERSION "2.5.1"
#define PACKAGE_BUGREPORT "https://todo.sr.ht/~kaniini/pkgconf"

#define PKG_DEFAULT_PATH "/opt/lib/pkgconfig:/opt/share/pkgconfig:" \
        "/usr/lib64/pkgconfig:/usr/share/pkgconfig"
#define SYSTEM_LIBDIR "/usr/lib64"
#define SYSTEM_INCLUDEDIR "/usr/include"
#define PERSONALITY_PATH "/opt/share/pkgconfig/personality.d:" \
        "/usr/share/pkgconfig/personality.d"

#endif /* !BELKA_PKGCONF_CONFIG_H */

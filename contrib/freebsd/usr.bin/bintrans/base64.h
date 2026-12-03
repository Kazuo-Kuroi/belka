/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */
#ifndef BELKA_BINTRANS_BASE64_H
#define BELKA_BINTRANS_BASE64_H

#include <stddef.h>

int b64_ntop(const unsigned char *, size_t, char *, size_t);
int b64_pton(const char *, unsigned char *, size_t);

#endif

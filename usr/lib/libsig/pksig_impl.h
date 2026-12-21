/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/* What libsig's files share: the text around a key or signature. */

#ifndef _PKSIG_IMPL_H_
#define _PKSIG_IMPL_H_

#include <stddef.h>
#include <stdint.h>

/* The largest thing base64 carries here, a secret key's record. */
#define PKSIG_RECORD_MAX        104

#define PKSIG_BASE64_LEN(n)     (((n) + 2) / 3 * 4)

void pksig_base64_encode(char *, const uint8_t *, size_t);
int pksig_base64_decode(uint8_t *, size_t, const char *);
int pksig_text_parse(void *, size_t, const char *, size_t, char *);
int pksig_text_format(const void *, size_t, const char *, char *, size_t);
int pksig_text_read(const char *, char *, size_t, size_t *);

#endif /* _PKSIG_IMPL_H_ */

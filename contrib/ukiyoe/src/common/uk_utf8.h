/* SPDX-License-Identifier: MIT */
#ifndef UKIYOE_UK_UTF8_H
#define UKIYOE_UK_UTF8_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Strict UTF-8 check: rejects overlong forms, surrogates, code points above
 * U+10FFFF, truncated sequences and U+0000. */
bool uk_utf8_valid(const uint8_t *s, size_t len);

#endif /* UKIYOE_UK_UTF8_H */

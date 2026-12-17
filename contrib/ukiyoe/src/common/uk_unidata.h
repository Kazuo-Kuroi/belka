/* SPDX-License-Identifier: MIT */
/*
 * uk_unidata.h - Unicode tables generated at build time by tools/ukunigen
 * from third_party/unicode/UnicodeData.txt.
 */
#ifndef UKIYOE_UK_UNIDATA_H
#define UKIYOE_UK_UNIDATA_H

#include <stdint.h>

typedef struct uk_uni_range {
    uint32_t lo, hi; /* inclusive */
} uk_uni_range;

typedef struct uk_uni_compose {
    uint32_t base, mark, composed;
} uk_uni_compose;

/* Combining marks (general categories Mn, Mc, Me), sorted, merged. */
extern const uk_uni_range uk_uni_marks[];
extern const uint32_t     uk_uni_marks_count;

/* Format characters (general category Cf), sorted, merged. */
extern const uk_uni_range uk_uni_format[];
extern const uint32_t     uk_uni_format_count;

/* Canonical pair compositions (base + mark -> composed), sorted by
 * (base, mark). */
extern const uk_uni_compose uk_uni_compositions[];
extern const uint32_t       uk_uni_compositions_count;

extern const char uk_uni_version[];

#endif /* UKIYOE_UK_UNIDATA_H */

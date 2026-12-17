/* SPDX-License-Identifier: MIT */
/*
 * uk_dl_validate.h - display list validation (server side).
 *
 * Every list is validated once, on submission. The rasterizer assumes a
 * validated list and performs no further format checks.
 */
#ifndef UKIYOE_UK_DL_VALIDATE_H
#define UKIYOE_UK_DL_VALIDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct uk_dl_limits {
    uint32_t max_cmds;  /* commands per list */
    uint32_t max_bytes; /* bytes per list, including header */
    /* Drawing-cost budget, in approximate pixel operations, assuming the
     * list is replayed into an area_w x area_h client area (the largest a
     * window can be). 0 disables the cost check. */
    uint64_t max_cost;
    int32_t  area_w;
    int32_t  area_h;
    /* The font sizes FONT_SIZE may name (besides 0, the default). NULL:
     * any size from 1 to UK_FONT_PX_MAX. */
    const uint32_t *font_sizes;
    uint32_t font_size_count;
    /* The default size, for the cost of text drawn at it; 0 counts it as
     * 16 px (Unifont's). */
    uint32_t default_px;
} uk_dl_limits;

typedef enum uk_dl_status {
    UK_DL_OK = 0,
    UK_DL_E_TOO_SMALL,
    UK_DL_E_TOO_LARGE,
    UK_DL_E_MAGIC,
    UK_DL_E_VERSION,
    UK_DL_E_FLAGS,
    UK_DL_E_SIZE_MISMATCH,
    UK_DL_E_TOO_MANY_CMDS,
    UK_DL_E_CMD_TRUNCATED,
    UK_DL_E_CMD_SIZE,
    UK_DL_E_BAD_OP,
    UK_DL_E_COORD,
    UK_DL_E_DIMENSION,
    UK_DL_E_COLOR,
    UK_DL_E_POINT_COUNT,
    UK_DL_E_TEXT,
    UK_DL_E_HANDLE,
    UK_DL_E_TRAILING,
    UK_DL_E_TOO_COSTLY,
    UK_DL_E_FACE,
    UK_DL_E_FONT_SIZE
} uk_dl_status;

typedef struct uk_dl_error {
    uk_dl_status status;
    uint32_t     offset;    /* byte offset of the offending command */
    uint32_t     cmd_index; /* index of the offending command */
} uk_dl_error;

/* Returns true if the client owns a usable bitmap with this handle, and
 * stores its size (for the drawing cost). */
typedef bool (*uk_dl_handle_fn)(void *ud, uint32_t handle, int32_t *w,
                                int32_t *h);

uk_dl_limits uk_dl_default_limits(void);

/* Approximate replay cost of a validated list (see uk_dl_limits).
 * has_bitmap gives bitmap sizes; NULL charges each BITMAP a full area.
 * Text at the default size is costed as 16 px. */
uint64_t uk_dl_cost(const void *buf, size_t len, int32_t area_w,
                    int32_t area_h, uk_dl_handle_fn has_bitmap, void *ud);

/* Call fn for every BITMAP command's handle in a validated list (once per
 * command, so the same handle may come more than once). */
void uk_dl_for_each_bitmap(const void *buf, size_t len,
                           void (*fn)(void *ud, uint32_t handle), void *ud);

/* Validate a complete list. has_bitmap may be NULL, in which case BITMAP
 * commands are rejected. err may be NULL. */
uk_dl_status uk_dl_validate(const void *buf, size_t len,
                            const uk_dl_limits *limits,
                            uk_dl_handle_fn has_bitmap, void *ud,
                            uk_dl_error *err);

const char *uk_dl_status_str(uk_dl_status s);

#endif /* UKIYOE_UK_DL_VALIDATE_H */

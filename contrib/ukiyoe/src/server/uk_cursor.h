/* SPDX-License-Identifier: MIT */
/*
 * uk_cursor.h - pointer images for hardware cursors: black with a white
 * outline, 32x32 within a UK_CURSOR_SIZE square ARGB8888 buffer (what
 * KMS cursor planes take).
 */
#ifndef UKIYOE_UK_CURSOR_H
#define UKIYOE_UK_CURSOR_H

#include <stdint.h>

#include "uk_backend.h"

#define UK_CURSOR_SIZE 64

/* Fill argb (UK_CURSOR_SIZE^2 pixels, transparent where empty) with the
 * image for `kind`, and return its hotspot. */
void uk_cursor_image(uk_cursor kind, uint32_t *argb, int32_t *hot_x,
                     int32_t *hot_y);

#endif /* UKIYOE_UK_CURSOR_H */

/* SPDX-License-Identifier: MIT */
/*
 * ukd_icons.h - the desktop's icons: original pictures drawn for Ukiyo-e,
 * kept as character bitmaps in ukd_icons.c, at 32 x 32 (icon views) and
 * 16 x 16 (lists and tables). A link badge can be laid over any of them.
 */
#ifndef UKIYOE_UKD_ICONS_H
#define UKIYOE_UKD_ICONS_H

#include <stdbool.h>
#include <stdint.h>

typedef enum ukd_icon {
    UKD_ICON_FOLDER,
    UKD_ICON_DOCUMENT,
    UKD_ICON_TEXT,
    UKD_ICON_IMAGE,
    UKD_ICON_PROGRAM,
    UKD_ICON_ARCHIVE,
    UKD_ICON_TRASH_EMPTY,
    UKD_ICON_TRASH_FULL,
    UKD_ICON_COUNT
} ukd_icon;

/* Names as filetypes' Icon gives them: "folder", "document", "text",
 * "image", "program", "archive", "trash-empty", "trash-full". */
const char *ukd_icon_name(ukd_icon icon);
/* By name; -1 if there is none. */
int         ukd_icon_find(const char *name);

/* Paint icon at size (16 or 32) into px (size * size XRGB) and mask
 * (size rows of size / 8 bytes, MSB first, 1 = drawn), as lkw_image_new
 * takes them; with link, the link badge at the bottom left. False for a
 * bad icon or size. */
bool ukd_icon_paint(ukd_icon icon, int size, bool link, uint32_t *px,
                    uint8_t *mask);

#endif /* UKIYOE_UKD_ICONS_H */

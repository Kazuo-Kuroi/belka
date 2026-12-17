/* SPDX-License-Identifier: MIT */
/*
 * uk_menu.h - server-drawn menus: data model, layout, hit testing,
 * keyboard navigation and drawing. Pure functions; the server owns
 * opening, tracking and acting on them.
 *
 * Menus are data, never client code: a list of items, each a label with
 * an optional mnemonic and accelerator text, a few flags, and optionally
 * a submenu.
 */
#ifndef UKIYOE_UK_MENU_H
#define UKIYOE_UK_MENU_H

#include <stdbool.h>
#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_chrome.h"
#include "uk_raster.h"

#define UK_MENU_DEPTH      4   /* menu plus at most 3 levels of submenus */
#define UK_MENU_ITEM_H     20  /* at the design line height; uk_chrome.item */
#define UK_MENU_SEP_H      8
#define UK_MENU_BORDER     3   /* outline + bevel + gap around the items */
#define UK_MENU_MIN_W      120

enum {
    UK_MENU_SEPARATOR = 1u << 0,  /* a line; not selectable */
    UK_MENU_DISABLED  = 1u << 1,
    UK_MENU_CHECK     = 1u << 2,  /* has a check box */
    UK_MENU_RADIO     = 1u << 3,  /* has a radio mark */
    UK_MENU_CHECKED   = 1u << 4   /* the check box or radio mark is set */
};

typedef struct uk_menu uk_menu;

typedef struct uk_menu_item {
    uint32_t       id;        /* reported when chosen */
    const char    *label;     /* UTF-8 */
    int32_t        mnemonic;  /* byte offset of the mnemonic letter in
                                 label, or -1 */
    const char    *accel;     /* accelerator text shown right, or NULL */
    uint32_t       flags;     /* UK_MENU_* */
    const uk_menu *submenu;   /* or NULL */
} uk_menu_item;

struct uk_menu {
    const uk_menu_item *items;
    uint32_t            count;
};

/* Size a menu would have. */
void uk_menu_size(const uk_menu *m, const uk_fontset *fonts, int32_t *w,
                  int32_t *h);

/* Place a menu with its top-left at (x, y) inside bounds. If it does not
 * fit to the right, it goes to the left of flip_x instead (for submenus:
 * the left edge of the parent menu); if it does not fit below, it moves
 * up. Returns the menu's box. */
uk_box uk_menu_place(const uk_menu *m, const uk_fontset *fonts, int32_t x,
                     int32_t y, int32_t flip_x, uk_box bounds);

/* Box of item i within a menu placed at box. */
uk_box uk_menu_item_box(const uk_menu *m, const uk_fontset *fonts,
                        uk_box box, uint32_t i);
/* Selectable item at (x, y), or -1 (outside, separator, or disabled). */
int    uk_menu_item_at(const uk_menu *m, const uk_fontset *fonts,
                       uk_box box, int32_t x, int32_t y);
/* True if item i can be chosen or highlighted. */
bool   uk_menu_selectable(const uk_menu *m, int i);
/* Next selectable item after `from` in direction dir (+1/-1), wrapping;
 * from = -1 starts at the first (dir > 0) or last item. -1 if none. */
int    uk_menu_next(const uk_menu *m, int from, int dir);
/* Selectable item whose mnemonic is the ASCII letter or digit c
 * (case-insensitive), or -1. */
int    uk_menu_mnemonic(const uk_menu *m, char c);

/* Draw a menu placed at box, with item `hover` highlighted (-1: none).
 * Includes the stippled shadow. */
void uk_menu_draw(const uk_surface *s, const uk_fontset *fonts,
                  const uk_menu *m, uk_box box, int hover);

/* ---- Menu bars --------------------------------------------------------------- */
/* A menu bar is a uk_menu whose items are the titles (each with a
 * submenu), laid out left to right in the decoration's menu bar band. */

uk_box uk_menubar_title_box(const uk_menu *bar, const uk_fontset *fonts,
                            uk_box band, uint32_t i);
/* Title at (x, y), or -1 (outside any title, or disabled). */
int    uk_menubar_title_at(const uk_menu *bar, const uk_fontset *fonts,
                           uk_box band, int32_t x, int32_t y);
/* Draw the titles; `open` is highlighted (-1: none). */
void   uk_menubar_draw(const uk_surface *s, const uk_fontset *fonts,
                       const uk_menu *bar, uk_box band, int open);

/* ---- The toolchest ------------------------------------------------------------ */
/* The shell's toolchest (IRIX-style): a panel on the root window with a
 * "Toolchest" heading and one button per item of the top menu, stacked;
 * a button with a submenu opens it to its right. Separators are etched
 * lines; disabled items are etched and cannot be pressed. */

/* The panel for top, with its top-left at (x, y). */
uk_box uk_toolchest_box(const uk_menu *top, const uk_fontset *fonts,
                        int32_t x, int32_t y);
/* Button i's box in a panel at box. */
uk_box uk_toolchest_title_box(const uk_menu *top, const uk_fontset *fonts,
                              uk_box box, uint32_t i);
/* The selectable button at (x, y), or -1. */
int    uk_toolchest_title_at(const uk_menu *top, const uk_fontset *fonts,
                             uk_box box, int32_t x, int32_t y);
/* Draw it: button `open` has its menu open, `pressed` is held down (-1:
 * none). */
void   uk_toolchest_draw(const uk_surface *s, const uk_fontset *fonts,
                         const uk_menu *top, uk_box box, int open,
                         int pressed);

/* Accelerator text for a key (USB HID usage) and modifiers (UK_MOD_*
 * bits, Shift=1 Ctrl=2 Alt=4 Super=8), e.g. "Ctrl+Shift+N". Writes a NUL
 * terminated string and returns its length (0 if the key has no name). */
size_t uk_accel_text(uint32_t key, uint32_t mods, char *buf, size_t cap);

/* The standard window menu. ids are UK_WMENU_*. */
enum {
    UK_WMENU_RESTORE = 1,
    UK_WMENU_MOVE,
    UK_WMENU_SIZE,
    UK_WMENU_MINIMIZE,
    UK_WMENU_MAXIMIZE,
    UK_WMENU_RAISE,
    UK_WMENU_LOWER,
    UK_WMENU_CLOSE
};
#define UK_WMENU_ITEMS 10
/* Fill items (UK_WMENU_ITEMS of them) for a window in this state: Size
 * needs a sizable window, Maximize a maximizable one. */
void uk_window_menu_build(uk_menu_item *items, bool maximized,
                          bool sizable, bool maximizable);

#endif /* UKIYOE_UK_MENU_H */

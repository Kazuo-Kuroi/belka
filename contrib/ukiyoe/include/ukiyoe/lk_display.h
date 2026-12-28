/* SPDX-License-Identifier: MIT */
/*
 * lk_display.h - connecting to the Ukiyo-e server, windows and events.
 *
 * Typical use:
 *
 *   lk_display *d = lk_connect(NULL, "myapp");
 *   lk_window *w = lk_window_create(d, 320, 200, "Hello", NULL);
 *   lk_ctx *ctx = lk_ctx_create();
 *   for (;;) {
 *       lk_event ev;
 *       if (lk_next_event(d, &ev, -1) <= 0) break;
 *       if (ev.type == LK_EVENT_CONFIGURE) { draw into ctx at ev.width x
 *           ev.height; lk_window_submit(ev.window, ctx, 0); }
 *       if (ev.type == LK_EVENT_CLOSE_REQUEST) break;
 *   }
 *
 * A display is not thread-safe; use it from one thread.
 */
#ifndef UKIYOE_LK_DISPLAY_H
#define UKIYOE_LK_DISPLAY_H

#include <stdint.h>

#include "ukiyoe/lk.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lk_display lk_display;
typedef struct lk_window  lk_window;

/* Further return codes (see lk.h for LK_OK, LK_ENOMEM, LK_EINVAL). */
enum {
    LK_EIO = -10,       /* connection lost */
    LK_EPROTO = -11,    /* the server sent something malformed */
    LK_EREFUSED = -12   /* the server refused the request (see event) */
};

typedef enum lk_event_type {
    LK_EVENT_CONFIGURE = 1,   /* window has a (new) client-area size */
    LK_EVENT_CLOSE_REQUEST,   /* the user asked to close the window */
    LK_EVENT_FRAME_DONE,      /* the last submitted list is on screen;
                               * time_ms is set (also for POINTER, KEY) */
    LK_EVENT_FOCUS,           /* window gained or lost keyboard focus */
    LK_EVENT_ERROR,           /* a request failed; see error fields */
    LK_EVENT_POINTER,         /* pointer motion, button, or leave */
    LK_EVENT_KEY,             /* key press/release (focused window) */
    LK_EVENT_TEXT,            /* committed text input (focused window) */
    LK_EVENT_STATE,           /* minimized/maximized state changed */
    LK_EVENT_MENU,            /* a menu item was chosen: menu_id */
    LK_EVENT_PREEDIT          /* text being composed: text, cursor */
} lk_event_type;

/* LK_EVENT_STATE bits. A minimized window is not drawn; FRAME_DONE for
 * it arrives once it is restored, so animations pause by themselves. */
enum {
    LK_STATE_MINIMIZED = 1u << 0,
    LK_STATE_MAXIMIZED = 1u << 1
};

/* LK_EVENT_POINTER kinds */
enum {
    LK_POINTER_MOTION = 1,
    LK_POINTER_PRESS = 2,
    LK_POINTER_RELEASE = 3,
    LK_POINTER_LEAVE = 4, /* the pointer left the client area */
    LK_POINTER_SCROLL = 5 /* wheel or touchpad: scroll_x, scroll_y */
};

/* Pointer buttons */
enum { LK_BUTTON_LEFT = 1, LK_BUTTON_MIDDLE = 2, LK_BUTTON_RIGHT = 3 };

/* Modifier bits */
enum {
    LK_MOD_SHIFT = 1u << 0,
    LK_MOD_CTRL = 1u << 1,
    LK_MOD_ALT = 1u << 2,
    LK_MOD_SUPER = 1u << 3
};

/* Key codes are USB HID usage IDs (keyboard page 0x07): physical keys,
 * the same on every platform. Text typed goes in LK_EVENT_TEXT. A few: */
enum {
    LK_KEY_A = 0x04,          /* ... LK_KEY_A + 25 = Z */
    LK_KEY_1 = 0x1E,          /* ... 0x26 = 9, 0x27 = 0 */
    LK_KEY_RETURN = 0x28,
    LK_KEY_ESCAPE = 0x29,
    LK_KEY_BACKSPACE = 0x2A,
    LK_KEY_TAB = 0x2B,
    LK_KEY_SPACE = 0x2C,
    LK_KEY_F1 = 0x3A,         /* ... 0x45 = F12 */
    LK_KEY_HOME = 0x4A,
    LK_KEY_PAGE_UP = 0x4B,
    LK_KEY_DELETE = 0x4C,
    LK_KEY_END = 0x4D,
    LK_KEY_PAGE_DOWN = 0x4E,
    LK_KEY_RIGHT = 0x4F,
    LK_KEY_LEFT = 0x50,
    LK_KEY_DOWN = 0x51,
    LK_KEY_UP = 0x52
};

typedef struct lk_event {
    lk_event_type type;
    lk_window    *window;     /* may be NULL for errors */
    int32_t       width;      /* CONFIGURE */
    int32_t       height;
    uint32_t      time_ms;    /* FRAME_DONE: server time of presentation */
    int           focused;    /* FOCUS */
    uint32_t      serial;     /* the request this event answers, or 0 */
    uint32_t      error_code; /* ERROR: LK_ERR_* */
    uint32_t      error_detail;
    uint32_t      error_request;
    uint32_t      pointer;    /* POINTER: LK_POINTER_* */
    int32_t       x, y;       /* POINTER: client-area coordinates */
    uint32_t      button;     /* POINTER: LK_BUTTON_* (press/release) */
    uint32_t      mods;       /* POINTER, KEY: LK_MOD_* */
    uint32_t      key;        /* KEY: LK_KEY_* (USB HID usage) */
    int           pressed;    /* KEY: 1 press (or repeat), 0 release */
    char          text[256];  /* TEXT, PREEDIT: UTF-8, NUL terminated */
    int32_t       cursor;     /* PREEDIT: byte offset in text, -1 none */
    uint32_t      state;      /* STATE: LK_STATE_* bits */
    uint32_t      menu_id;    /* MENU: the chosen item's id */
    /* POINTER with LK_POINTER_SCROLL: in 1/120 of a wheel notch
     * (LK_SCROLL_NOTCH); scroll_y > 0 scrolls down (toward the end),
     * scroll_x > 0 right. Touchpads send smaller amounts more often. */
    int32_t       scroll_x, scroll_y;
} lk_event;

#define LK_SCROLL_NOTCH 120

/* LK_EVENT_ERROR codes */
enum {
    LK_ERR_BAD_WINDOW = 1,
    LK_ERR_BAD_VALUE = 2,
    LK_ERR_BAD_LIST = 3, /* error_detail: why the list was rejected */
    LK_ERR_LIMIT = 4,
    LK_ERR_DENIED = 5   /* not allowed now, e.g. the window lacks focus */
};

/* lk_window_submit flags */
#define LK_SUBMIT_FRAME_DONE 0x1u

/* Connect. name: NULL uses $UKIYOE_DISPLAY, else "ukiyoe-0" in
 * $XDG_RUNTIME_DIR (else in /tmp/ukiyoe-UID); a name containing '/' is a
 * socket path. Returns NULL on failure. */
LK_API lk_display *lk_connect(const char *name, const char *app_name);
/* Destroys all windows and closes the connection. */
LK_API void        lk_disconnect(lk_display *d);
/* A display with no server, for tests and offline layout: text is
 * measured with the font file at font_path (lk_text_width,
 * lk_line_height); every request fails with LK_EIO. Release with
 * lk_disconnect. */
LK_API lk_display *lk_display_offline(const char *font_path);
/* The same with a fallback chain of n fonts, and bold fonts for
 * LK_FACE_BOLD (which also falls back to the regular chain). Its one size
 * is named LK_FONT_SIZE_FALLBACK. */
LK_API lk_display *lk_display_offline_fonts(const char *const *paths,
                                            uint32_t n,
                                            const char *const *bold_paths,
                                            uint32_t nbold);
/* One font size for lk_display_offline_sizes: its name in pixels, its
 * regular chain and its bold fonts, as for lk_display_offline_fonts. */
typedef struct lk_offline_size {
    uint32_t           px;
    const char *const *paths;
    uint32_t           n;
    const char *const *bold_paths;
    uint32_t           nbold;
} lk_offline_size;
/* The same with several sizes (distinct names, at most 8), default_px
 * being one of them. The default size's fonts are loaded at once, the
 * others when first used. */
LK_API lk_display *lk_display_offline_sizes(const lk_offline_size *sizes,
                                            uint32_t n, uint32_t default_px);
/* Descriptor to poll for readability when integrating with another loop;
 * then call lk_next_event(d, &ev, 0). */
LK_API int         lk_display_fd(const lk_display *d);
LK_API void        lk_screen_size(const lk_display *d, int32_t *w, int32_t *h);
/* Height of one line of server text at the default size, in pixels. */
LK_API int         lk_line_height(const lk_display *d);

/* Font sizes. The server offers its fonts in a few sizes, each named by
 * its pixel size, and announces one as the default: the size display
 * lists draw in and lk_text_width / lk_line_height measure. A size's
 * fonts are loaded the first time it is measured. */
#define LK_FONT_SIZE_FALLBACK 13u /* the name of the only size of an
                                     offline display without sizes, or of
                                     a server before protocol 0.13 */
/* The sizes, smallest first: fills px[0..max-1] and returns how many
 * there are. */
LK_API int         lk_font_sizes(const lk_display *d, uint32_t *px, int max);
LK_API uint32_t    lk_default_font_size(const lk_display *d);
/* Line height at size px, or -1 if there is no such size (or its fonts
 * cannot be loaded). */
LK_API int         lk_line_height_sized(lk_display *d, uint32_t px);
/* Width in pixels of UTF-8 text as the server will draw it with lk_text
 * (same fonts, same layout rules). The fonts are loaded on first use.
 * Returns -1 if they cannot be loaded or len exceeds LK_TEXT_MAX. */
LK_API int32_t     lk_text_width(lk_display *d, const char *utf8, size_t len);
/* The same in a face (LK_FACE_*, see lk_font). */
LK_API int32_t     lk_text_width_face(lk_display *d, uint32_t face,
                                      const char *utf8, size_t len);
/* The same at size px; -1 if there is no such size. */
LK_API int32_t     lk_text_width_sized(lk_display *d, uint32_t face,
                                       uint32_t px, const char *utf8,
                                       size_t len);
/* The monospace faces' cell: the width of a narrow character and the
 * line height. Returns 0, or -1 if the server has no monospace faces
 * (before protocol 0.15) or their fonts cannot be loaded. */
LK_API int         lk_mono_cell(lk_display *d, int32_t *w, int32_t *h);
/* Offline displays measure the monospace faces with the default size's
 * regular chain unless given one here. LK_OK, or an error. */
LK_API int         lk_display_offline_mono(lk_display *d,
                                           const char *const *paths,
                                           uint32_t n);
/* Send everything queued. Returns LK_OK or LK_EIO. Requests are flushed
 * automatically by lk_next_event and blocking calls. */
LK_API int         lk_flush(lk_display *d);

/* Create a window with the requested client-area size. Blocks until the
 * server answers; the server may change the size, so read it with
 * lk_window_size or wait for the CONFIGURE event, which is also queued.
 * parent: NULL for a top-level window, or a top-level window of this
 * display (one level only; raised together). Returns NULL on failure.
 * Destroying a parent destroys its children on the server; their handles
 * become inert (submits fail with LK_EINVAL) until lk_window_destroy. */
LK_API lk_window *lk_window_create(lk_display *d, int32_t width,
                                   int32_t height, const char *title,
                                   lk_window *parent);
LK_API void       lk_window_destroy(lk_window *w);
LK_API int        lk_window_set_title(lk_window *w, const char *title);
LK_API void       lk_window_size(const lk_window *w, int32_t *width,
                                 int32_t *height);
LK_API void       lk_window_set_user_data(lk_window *w, void *data);
LK_API void      *lk_window_user_data(const lk_window *w);

/* Replace the window's display list with ctx's. The server validates it;
 * if invalid, an LK_EVENT_ERROR arrives later and the old list stays.
 * Returns LK_OK, or an error if ctx is in an error state or the
 * connection failed. Does not block. */
LK_API int lk_window_submit(lk_window *w, lk_ctx *ctx, uint32_t flags);

/* ---- Menus ----------------------------------------------------------------
 *
 * Menus are data the server draws and runs. Build them with lk_menus,
 * then attach them to a window. Menu 0, created with the set, is the menu
 * bar: each of its items is a title opening a menu (submenu). Choosing an
 * item, or pressing its accelerator while the window has the focus, sends
 * LK_EVENT_MENU with the item's id. F10 and Alt+mnemonic open the bar.
 *
 *   lk_menus *m = lk_menus_create();
 *   int file = lk_menus_add_menu(m);
 *   lk_menus_add_item(m, 0, 0, "&File", 0, file, 0, 0);
 *   lk_menus_add_item(m, file, CMD_QUIT, "&Quit", 0, -1,
 *                     LK_KEY_A + ('q' - 'a'), LK_MOD_CTRL);
 *   lk_window_set_menus(win, m);
 */

typedef struct lk_menus lk_menus;

/* Item flags */
enum {
    LK_MENU_SEPARATOR = 1u << 0,
    LK_MENU_DISABLED = 1u << 1,
    LK_MENU_CHECK = 1u << 2,    /* shows a check box */
    LK_MENU_RADIO = 1u << 3,    /* shows a radio mark */
    LK_MENU_CHECKED = 1u << 4   /* the check box or radio mark is set */
};

/* A new set holding just the (empty) menu bar, index 0. */
LK_API lk_menus *lk_menus_create(void);
LK_API void      lk_menus_destroy(lk_menus *m);
/* An independent copy (NULL src: a new empty set). NULL if out of memory. */
LK_API lk_menus *lk_menus_copy(const lk_menus *src);
/* Add a menu; returns its index (or a negative error). A menu used as a
 * submenu must be added after the menu that contains it. */
LK_API int       lk_menus_add_menu(lk_menus *m);
/* Add an item to menu `menu`. In label, '&' marks the next character as
 * the mnemonic and "&&" is a literal '&'. submenu is a menu index greater
 * than `menu`, or -1. accel_key/accel_mods (LK_KEY_*, LK_MOD_*) set an
 * accelerator; 0 for none. Returns LK_OK or a negative error. */
LK_API int       lk_menus_add_item(lk_menus *m, int menu, uint32_t id,
                                   const char *label, uint32_t flags,
                                   int submenu, uint32_t accel_key,
                                   uint32_t accel_mods);
LK_API int       lk_menus_add_separator(lk_menus *m, int menu);
/* Update the flags of every item with this id: bits in mask take their
 * value from flags (e.g. mask LK_MENU_CHECKED to tick or untick). Send
 * the set again with lk_window_set_menus to show it. */
LK_API void      lk_menus_set_flags(lk_menus *m, uint32_t id, uint32_t flags,
                                    uint32_t mask);
/* The flags of the first item with this id (0 if there is none). */
LK_API uint32_t  lk_menus_flags(const lk_menus *m, uint32_t id);
/* Give a window these menus (a copy is sent; m stays yours). NULL
 * removes the menu bar. The frame grows to hold the bar; the client area
 * keeps its size. A set whose bar has no items shows no bar: its menus
 * are for lk_window_popup_menu only. */
LK_API int       lk_window_set_menus(lk_window *w, const lk_menus *m);
/* Open menu `menu` (>= 1) as a pop-up at client-area (x, y). Works for
 * the focused window, typically in answer to a button press. */
LK_API int       lk_window_popup_menu(lk_window *w, int menu, int32_t x,
                                      int32_t y);

/* ---- Text input ---------------------------------------------------------------
 *
 * A window that edits text turns text input on and keeps the server told
 * where its caret is. Then the input method (when one is installed) can
 * compose text: LK_EVENT_PREEDIT carries what to show at the caret, and
 * the finished text arrives as LK_EVENT_TEXT. An empty preedit means
 * none. Keys the input method uses are not delivered as LK_EVENT_KEY.
 * Windows without text input on still get LK_EVENT_TEXT for plain typing.
 */

/* Turn text input on or off, and give the caret rectangle in client-area
 * coordinates. Call again whenever the caret moves. */
LK_API int lk_window_set_text_input(lk_window *w, int enabled, int32_t x,
                                    int32_t y, int32_t width, int32_t height);

/* ---- Size hints --------------------------------------------------------------
 *
 * The server sizes windows; an application may say what suits its
 * content. Sizes are client-area pixels and 0 means no hint. The server
 * clamps hints (the minimum is at least its decoration minimum, and
 * nothing exceeds the work area), applies them at once (LK_EVENT_CONFIGURE
 * if the size changes) and keeps user resizing within them. Resize steps
 * count from the minimum. A maximum equal to the minimum on both axes
 * makes a fixed-size window: no resizing, no maximizing.
 */
LK_API int lk_window_set_size_hints(lk_window *w, int32_t min_w, int32_t min_h,
                                    int32_t max_w, int32_t max_h,
                                    int32_t inc_w, int32_t inc_h);

/* Make a child window modal (dialogs), or not. While it is shown its
 * parent takes no input: clicking the parent raises and focuses the
 * child, and the parent's client area and menu bar get no pointer or
 * wheel events (it can still be moved, resized and minimized). LK_EINVAL
 * for a top-level window. Protocol 0.10. */
LK_API int lk_window_set_modal(lk_window *w, int modal);

/* Let the window have F10 and Alt with its menu bar's mnemonics as key
 * events, instead of the server opening the menu bar with them (the
 * items' accelerators still work, and the menus open with the mouse).
 * For terminals, whose programs use those keys. Protocol 0.16; with an
 * older server it does nothing and returns LK_OK. */
LK_API int lk_window_set_menu_keys_to_client(lk_window *w, int on);

/* A tooltip region: a client-area rectangle and one line of UTF-8 text
 * (at most LK_TOOLTIP_TEXT_MAX bytes). */
typedef struct lk_tooltip {
    int32_t     x, y, w, h;
    const char *text;
} lk_tooltip;
#define LK_TOOLTIPS_MAX     1024
#define LK_TOOLTIP_TEXT_MAX 256

/* Replace the window's tooltip regions (n = 0 removes them). When the
 * pointer rests in a region (the last listed wins where they overlap),
 * the server shows the text near the pointer, and hides it again on
 * movement, a click, a key or the wheel. LK_EINVAL for more than
 * LK_TOOLTIPS_MAX regions, a negative or oversized rectangle, or text
 * that is too long or not UTF-8. Protocol 0.12. */
LK_API int lk_window_set_tooltips(lk_window *w, const lk_tooltip *tips,
                                  uint32_t n);

/* ---- Bitmaps -----------------------------------------------------------------
 *
 * Upload pixels once, then draw them with lk_bitmap() in any of the
 * display's windows. The server keeps its own copy. Large bitmaps travel
 * through sealed shared memory, small ones in the message.
 */

/* Upload a width x height bitmap (each at most 4096). pixels are XRGB
 * (0x00RRGGBB), stride pixels apart (0 = width). mask, if not NULL, has
 * height rows of (width + 7) / 8 bytes, MSB first; 1 = drawn. On LK_OK,
 * *out is the handle. Problems the server finds (limits: 1024 bitmaps,
 * 64 MiB per client) arrive as LK_EVENT_ERROR. */
LK_API int lk_bitmap_create(lk_display *d, int32_t width, int32_t height,
                            const uint32_t *pixels, int32_t stride,
                            const uint8_t *mask, lk_handle *out);
/* Destroy a bitmap. Windows whose current list draws it keep doing so
 * until they submit a list without it. */
LK_API int lk_bitmap_destroy(lk_display *d, lk_handle bitmap);

/* ---- Clipboard --------------------------------------------------------------
 *
 * Plain UTF-8 text, at most 1 MiB, kept by the server (it survives the
 * application that copied it). Only the focused window may set or read
 * it, so background applications can neither overwrite nor snoop on it.
 */

/* Copy text to the clipboard. If the window does not have the focus,
 * an LK_EVENT_ERROR with LK_ERR_DENIED arrives later. */
LK_API int lk_clipboard_set(lk_window *w, const char *utf8, size_t len);
/* Read the clipboard. Blocks until the server answers. On LK_OK, *text
 * is a NUL-terminated copy (empty if the clipboard is empty) that the
 * caller frees with free(). LK_EREFUSED if the window is not focused. */
LK_API int lk_clipboard_get(lk_window *w, char **text, size_t *len);

/* Wait up to timeout_ms (-1 = forever) for the next event. Returns 1 with
 * *ev filled, 0 on timeout, or a negative error (LK_EIO when the server
 * went away). */
LK_API int lk_next_event(lk_display *d, lk_event *ev, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* UKIYOE_LK_DISPLAY_H */

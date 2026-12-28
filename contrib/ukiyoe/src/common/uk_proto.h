/* SPDX-License-Identifier: MIT */
/*
 * uk_proto.h - Ukiyo-e protocol, version 0.
 *
 * Local only, so all fields are native byte order. Every message is:
 *
 *   u32 size     total bytes including this header; multiple of 4
 *   u16 opcode   UK_REQ_* (client -> server) or UK_EV_* (server -> client)
 *   u16 nfds     file descriptors that belong to this message (<= 4),
 *                taken in order from the descriptors received so far
 *   u32 serial   requests: client-chosen, echoed in replies and errors;
 *                events: the request serial they answer, or 0
 *   payload      u32/i32 fields; strings are u32 length + bytes, zero
 *                padded to a multiple of 4 (no terminating NUL)
 *
 * Protocol violations (malformed messages, unknown opcodes, a request
 * before HELLO) disconnect the client. Semantic errors (unknown window,
 * invalid display list) are reported with UK_EV_ERROR and the request
 * has no effect.
 */
#ifndef UKIYOE_UK_PROTO_H
#define UKIYOE_UK_PROTO_H

#include <stdint.h>

#define UK_PROTO_MAJOR       0
#define UK_PROTO_MINOR       16 /* 0.16: SET_KEYS */

#define UK_MSG_HEADER        12u
#define UK_MSG_MAX_FDS       4u
#define UK_STRING_MAX        1024u
/* Largest clipboard text, in bytes. */
#define UK_CLIPBOARD_MAX     (1u << 20)
/* Largest event the server sends (a full clipboard plus its fields); a
 * client may reject anything larger. */
#define UK_EVENT_MAX         (UK_CLIPBOARD_MAX + 64u)

/* ---- Requests --------------------------------------------------------------- */
enum {
    /* u16 major, u16 minor, string app_name.  Reply: UK_EV_WELCOME. */
    UK_REQ_HELLO = 1,
    /* u32 window, u32 parent (0 = top-level), i32 width, i32 height,
     * string title.  The window id is chosen by the client, non-zero,
     * unique among its live windows. Width/height are the requested client
     * area; the server clamps them and decides placement.
     * Reply: UK_EV_CONFIGURE. */
    UK_REQ_CREATE_WINDOW = 2,
    /* u32 window */
    UK_REQ_DESTROY_WINDOW = 3,
    /* u32 window, string title */
    UK_REQ_SET_TITLE = 4,
    /* u32 window, u32 flags (UK_SUBMIT_*), then the display list bytes
     * filling the rest of the message.  Atomically replaces the window's
     * list if valid. */
    UK_REQ_SUBMIT_LIST = 5,
    /* u32 token (from UK_EV_PING) */
    UK_REQ_PONG = 6,
    /* u32 window, u32 menu_count, then per menu: u32 item_count, then per
     * item: u32 id, u32 flags (UK_MENUF_*), i32 mnemonic (byte offset in
     * label, -1 none), i32 submenu (menu index, -1 none), u32 accel_key
     * (USB HID usage, 0 none), u32 accel_mods (UK_KEYMOD_*), string label.
     *
     * Menu 0 is the menu bar: each of its items is a title with a
     * submenu. Other menus are drop-downs, submenus or pop-ups. A submenu
     * index must be greater than the index of the menu containing it, and
     * menus nest at most UK_MENU_NEST deep. menu_count 0 removes the menu
     * bar. Replaces the window's menus; chosen items arrive as
     * UK_EV_MENU_SELECT, as do accelerators pressed in the window. */
    /* (A set whose menu bar, menu 0, has no items shows no bar.) */
    UK_REQ_SET_MENUS = 7,
    /* u32 window, u32 menu (index >= 1 from SET_MENUS), i32 x, i32 y
     * (client-area coordinates). Opens the menu as a pop-up. Only for
     * the focused window, typically in answer to a button press. */
    UK_REQ_POPUP_MENU = 8,
    /* u32 window, string text (UTF-8, at most UK_CLIPBOARD_MAX bytes,
     * using a u32 length like every string). The server keeps its own
     * copy. Only the focused window may set it (else UK_ERR_DENIED). */
    UK_REQ_SET_CLIPBOARD = 9,
    /* u32 window. Reply: UK_EV_CLIPBOARD with this serial. Only the
     * focused window may read it (else the reply's status is denied). */
    UK_REQ_GET_CLIPBOARD = 10,
    /* u32 handle (client-chosen, non-zero, not in use), i32 width,
     * i32 height (1..UK_BITMAP_DIM_MAX), u32 flags (UK_BITMAP_*).
     * The data is the pixels, XRGB8888, width*height*4 bytes, rows top to
     * bottom; then, with UK_BITMAP_MASK, the mask: height rows of
     * ceil(width/8) bytes, MSB first, 1 = drawn. Inline, the data fills
     * the rest of the message, zero-padded to 4. With UK_BITMAP_SHM, it
     * starts at offset 0 of the one attached descriptor instead, which on
     * Linux must be a memfd sealed against shrinking, growing and
     * writing. The server copies the data; the descriptor is not kept. */
    UK_REQ_CREATE_BITMAP = 11,
    /* u32 handle. A bitmap still drawn by a window's current list lives
     * on until no list uses it; its handle is free again only then. */
    UK_REQ_DESTROY_BITMAP = 12,
    /* u32 window, u32 enabled (0/1), i32 x, i32 y, i32 w, i32 h: the
     * caret rectangle in client-area coordinates. While the focused
     * window has text input on, keys and text pass through the input
     * method, which may compose (UK_EV_PREEDIT) before committing
     * (UK_EV_TEXT). Send again whenever the caret moves. */
    UK_REQ_SET_TEXT_INPUT = 13,
    /* u32 window, i32 min_w, i32 min_h, i32 max_w, i32 max_h, i32 inc_w,
     * i32 inc_h: client-area size hints, 0 = no hint, negative is
     * BAD_VALUE. The server clamps them (the minimum to at least the
     * decoration minimum, everything to the work area), applies them at
     * once with CONFIGURE if the size changes, and from then on keeps the
     * window within them. Resize steps count from the minimum. Maximum
     * equal to minimum on both axes makes a fixed-size window. */
    UK_REQ_SET_SIZE_HINTS = 14,
    /* u32 window, u32 flags (bit 0: modal; others BAD_VALUE). A child
     * window only (a top-level one is BAD_VALUE). While a modal child is
     * shown its parent takes no input: clicks on the parent raise and
     * focus the child instead, and the parent's client area and menu bar
     * get no pointer or wheel events. The parent can still be moved,
     * resized and minimized. */
    UK_REQ_SET_MODAL = 15,
    /* u32 window, u32 count (at most UK_TOOLTIPS_MAX, else LIMIT), then
     * per tip: i32 x, i32 y, i32 w, i32 h (a client-area rectangle; w and
     * h in 0..LK_SIZE_MAX), string text (one line of UTF-8, at most
     * UK_TOOLTIP_TEXT_MAX bytes). Replaces the window's tooltips; count 0
     * removes them. When the pointer rests in a rectangle (the last one
     * listed wins where they overlap), the server shows its text in a
     * tooltip; movement, a click, a key or the wheel hides it. Bad
     * rectangles or text are BAD_VALUE. */
    UK_REQ_SET_TOOLTIPS = 16,
    /* Since 0.16. u32 window, u32 flags (bit 0: UK_KEYS_MENU_KEYS_TO_CLIENT;
     * others BAD_VALUE). With bit 0, F10 and Alt with a menu bar mnemonic
     * go to the window as key events instead of opening its menu bar;
     * the items' accelerators still work. For terminals, whose programs
     * use those keys themselves. */
    UK_REQ_SET_KEYS = 17,
};
#define UK_KEYS_MENU_KEYS_TO_CLIENT 1u
#define UK_TOOLTIPS_MAX      1024
#define UK_TOOLTIP_TEXT_MAX  256

/* CREATE_BITMAP flags */
enum {
    UK_BITMAP_MASK = 1u << 0,
    UK_BITMAP_SHM = 1u << 1,
};
#define UK_BITMAP_DIM_MAX     4096
#define UK_BITMAPS_MAX        1024           /* per client */
#define UK_BITMAP_BYTES_MAX   (64u << 20)    /* per client, all bitmaps */

/* SET_MENUS item flags */
enum {
    UK_MENUF_SEPARATOR = 1u << 0,
    UK_MENUF_DISABLED = 1u << 1,
    UK_MENUF_CHECK = 1u << 2,
    UK_MENUF_RADIO = 1u << 3,
    UK_MENUF_CHECKED = 1u << 4,
};
#define UK_MENUS_MAX      64     /* menus per window */
#define UK_MENU_ITEMS_MAX 1024   /* items per window, all menus */
#define UK_MENU_LABEL_MAX 256    /* bytes */
#define UK_MENU_NEST      4      /* drop-down plus 3 levels of submenus */

/* UK_REQ_SUBMIT_LIST flags */
#define UK_SUBMIT_FRAME_DONE 0x1u /* send UK_EV_FRAME_DONE once presented */

/* ---- Events ----------------------------------------------------------------- */
enum {
    /* u16 major, u16 minor, u32 client_id, i32 screen_w, i32 screen_h,
     * u32 max_list_bytes, u32 max_list_cmds, u32 line_height,
     * u32 font_count, string font_path * font_count,
     * u32 bold_count, string bold_path * bold_count (since 0.11: the bold
     * face is these fonts, then the regular chain).
     * Since 0.13, the font sizes (the fields above are the default
     * size's): u32 default_px, u32 size_count (1..UK_FONT_SIZES_MAX), then
     * per size, smallest first: u32 px, u32 line_height, u32 font_count,
     * string font_path * font_count, u32 bold_count,
     * string bold_path * bold_count.
     * Since 0.15, the monospace chain (LK_FACE_MONO; one size): u32
     * line_height, u32 mono_count, string mono_path * mono_count. */
    UK_EV_WELCOME = 0x8001,
    /* u32 request_opcode, u32 code (UK_ERR_*), u32 detail, u32 window */
    UK_EV_ERROR = 0x8002,
    /* u32 window, i32 width, i32 height: the client area size. Sent after
     * CREATE_WINDOW and whenever the server resizes the window. */
    UK_EV_CONFIGURE = 0x8003,
    /* u32 window: the user asked to close it. */
    UK_EV_CLOSE_REQUEST = 0x8004,
    /* u32 window, u32 time_ms: the list from the submit with this serial
     * is on screen. */
    UK_EV_FRAME_DONE = 0x8005,
    /* u32 token: reply with UK_REQ_PONG. */
    UK_EV_PING = 0x8006,
    /* u32 window, u32 focused (0/1). Keys and text go to the focused
     * window only. */
    UK_EV_FOCUS = 0x8007,
    /* u32 window, u32 key (USB HID usage, keyboard page), u32 mods
     * (UK_KEYMOD_*), u32 pressed (0/1), u32 time_ms. Sent to the focused
     * window. A held key repeats as further presses. */
    UK_EV_KEY = 0x8008,
    /* u32 window, u32 kind (UK_POINTER_*), i32 x, i32 y (client-area
     * coordinates; may lie outside it while a button is held), u32 button
     * (1 left, 2 middle, 3 right; 0 for motion/leave), u32 mods,
     * u32 time_ms. Sent to the window under the pointer, or to the window
     * that received the press until all buttons are released. */
    UK_EV_POINTER = 0x8009,
    /* u32 window, string text (UTF-8, at most UK_TEXT_EVENT_MAX bytes):
     * committed text input, sent to the focused window. */
    UK_EV_TEXT = 0x800A,
    /* u32 window, u32 state (UK_STATE_* bits). Sent when the window is
     * minimized, restored, maximized or unmaximized. A minimized window
     * is not drawn, so FRAME_DONE for it waits until it is restored. */
    UK_EV_STATE = 0x800B,
    /* u32 window, u32 item_id: a menu item was chosen (or its
     * accelerator pressed). */
    UK_EV_MENU_SELECT = 0x800C,
    /* u32 window, u32 status (UK_CLIP_*), string text: the answer to
     * GET_CLIPBOARD. */
    UK_EV_CLIPBOARD = 0x800D,
    /* u32 window, string text (UTF-8, at most UK_PREEDIT_MAX bytes),
     * i32 cursor (byte offset in text, or -1 to hide it): text being
     * composed by the input method, to be shown at the caret. Empty text
     * means there is none (any earlier preedit is gone). */
    UK_EV_PREEDIT = 0x800E,
    /* u32 window, i32 x, i32 y (client-area coordinates), i32 dx, i32 dy,
     * u32 mods, u32 time_ms: the wheel or a touchpad scrolled, in 1/120
     * of a wheel notch (one notch: 120). dy > 0 scrolls down (toward the
     * end), dx > 0 right. Sent to the window whose client area is under
     * the pointer (or that holds the pointer while a button is down),
     * without changing the focus. Since 0.9. */
    UK_EV_SCROLL = 0x800F,
};
#define UK_SCROLL_NOTCH 120
#define UK_PREEDIT_MAX 255u

/* UK_EV_CLIPBOARD status */
enum {
    UK_CLIP_OK = 0,
    UK_CLIP_DENIED = 1, /* the window did not have the focus */
};

/* UK_EV_STATE bits */
enum {
    UK_STATE_MINIMIZED = 1u << 0,
    UK_STATE_MAXIMIZED = 1u << 1,
};

/* UK_EV_POINTER kinds */
enum {
    UK_POINTER_MOTION = 1,
    UK_POINTER_PRESS = 2,
    UK_POINTER_RELEASE = 3,
    UK_POINTER_LEAVE = 4, /* the pointer left the client area */
};

/* Modifier bits in UK_EV_KEY and UK_EV_POINTER */
enum {
    UK_KEYMOD_SHIFT = 1u << 0,
    UK_KEYMOD_CTRL = 1u << 1,
    UK_KEYMOD_ALT = 1u << 2,
    UK_KEYMOD_SUPER = 1u << 3,
};

#define UK_TEXT_EVENT_MAX 255u /* longer text comes as several events */

/* UK_EV_ERROR codes */
enum {
    UK_ERR_BAD_WINDOW = 1,  /* unknown window id, or id already in use */
    UK_ERR_BAD_VALUE = 2,   /* bad title, size or parent */
    UK_ERR_BAD_LIST = 3,    /* display list rejected; detail = uk_dl_status */
    UK_ERR_LIMIT = 4,       /* too many windows */
    UK_ERR_DENIED = 5,      /* not allowed now (e.g. window not focused) */
};

#endif /* UKIYOE_UK_PROTO_H */

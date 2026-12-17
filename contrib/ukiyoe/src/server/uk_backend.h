/* SPDX-License-Identifier: MIT */
/*
 * uk_backend.h - platform backends: display output and input.
 *
 * The server draws every frame into its own render buffer in system RAM
 * and hands the finished image to the backend's present(), which copies
 * it into scanout memory (or a host window) and flips.
 *
 * Input flows the other way: the backend turns platform events into
 * uk_input_event and passes them to the sink the server installed.
 */
#ifndef UKIYOE_UK_BACKEND_H
#define UKIYOE_UK_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

#include "uk_raster.h"

typedef enum uk_input_type {
    UK_INPUT_POINTER_MOTION = 1, /* x, y */
    UK_INPUT_POINTER_BUTTON,     /* x, y, button, pressed */
    UK_INPUT_KEY,                /* key, mods, pressed */
    UK_INPUT_TEXT,               /* text */
    UK_INPUT_EXPOSE,             /* the output lost its contents: redraw */
    UK_INPUT_QUIT,               /* the host asked the server to exit */
    UK_INPUT_POINTER_SCROLL      /* x, y, scroll_dx, scroll_dy */
} uk_input_type;

/* Pointer buttons */
enum { UK_BUTTON_LEFT = 1, UK_BUTTON_MIDDLE = 2, UK_BUTTON_RIGHT = 3 };

/* Modifier bits */
enum {
    UK_MOD_SHIFT = 1u << 0,
    UK_MOD_CTRL  = 1u << 1,
    UK_MOD_ALT   = 1u << 2,
    UK_MOD_SUPER = 1u << 3
};

typedef struct uk_input_event {
    uk_input_type type;
    int32_t       x, y;     /* desktop coordinates */
    uint32_t      button;   /* UK_BUTTON_* */
    bool          pressed;
    /* Physical key as a USB HID usage ID (keyboard page 0x07), which is
     * platform-neutral; keymaps (xkbcommon) are applied later. */
    uint32_t      key;
    uint32_t      mods;     /* UK_MOD_* */
    char          text[32]; /* UK_INPUT_TEXT: UTF-8, NUL terminated */
    /* UK_INPUT_POINTER_SCROLL: 1/120 of a wheel notch; dy > 0 is down
     * (toward the end of a document), dx > 0 right. */
    int32_t       scroll_dx, scroll_dy;
} uk_input_event;

typedef void (*uk_input_sink)(void *ud, const uk_input_event *ev);

/* Pointer shapes the server asks for (hardware cursor). */
typedef enum uk_cursor {
    UK_CURSOR_ARROW = 0,
    UK_CURSOR_MOVE,
    UK_CURSOR_RESIZE_NS,
    UK_CURSOR_RESIZE_EW,
    UK_CURSOR_RESIZE_NWSE,
    UK_CURSOR_RESIZE_NESW,
    UK_CURSOR_COUNT_
} uk_cursor;

typedef struct uk_backend uk_backend;

struct uk_backend {
    const char *name;
    int32_t     width;
    int32_t     height;
    /* Copy the finished frame out and flip. Returns 0 on success. */
    int  (*present)(uk_backend *b, const uk_surface *frame);
    /* Descriptor to poll for backend events, or -1 if none. */
    int  (*fd)(uk_backend *b);
    /* Longest the server may wait before calling dispatch() again, for
     * backends that must be polled; -1 if fd() is enough. */
    int  (*poll_ms)(uk_backend *b);
    /* Process pending platform events, delivering them to the sink.
     * Called when fd() is readable and at least every poll_ms(). */
    void (*dispatch)(uk_backend *b);
    void (*destroy)(uk_backend *b);
    /* Change the pointer shape. May be NULL (no cursor control). */
    void (*set_cursor)(uk_backend *b, uk_cursor c);
    /* Set by the server. */
    uk_input_sink sink;
    void         *sink_ud;
};

/* Headless: no display. present() copies into a front buffer that tests
 * and --dump can read. Input can be injected from any thread. */
uk_backend       *uk_backend_headless_create(int32_t width, int32_t height);
const uk_surface *uk_backend_headless_front(uk_backend *b);
uint64_t          uk_backend_headless_frames(uk_backend *b);
int               uk_backend_headless_inject(uk_backend *b,
                                             const uk_input_event *ev);
uk_cursor         uk_backend_headless_cursor(uk_backend *b);

/* Nested: the desktop in a window on an existing desktop, through SDL2.
 * scale is an integer zoom (1 or more). Returns NULL if SDL2 support was
 * not built or the window cannot be created (reason on stderr). */
uk_backend *uk_backend_sdl_create(int32_t width, int32_t height,
                                  int scale);

/* Linux console: KMS/DRM output, libinput input, xkbcommon keymaps, and
 * logind (or direct) device access. The desktop takes the display's
 * preferred mode. keyboard may be NULL (default layout). Returns NULL if
 * KMS support was not built or no display can be driven (reason on
 * stderr). */
struct uk_keymap_config;
uk_backend *uk_backend_kms_create(const struct uk_keymap_config *keyboard);
/* List GPUs, connectors and modes without taking over any display.
 * Returns the number of GPUs found. */
#include <stdio.h>
int uk_kms_probe(FILE *out);

/* Belka: output through its display driver (libdisplay: the connection
 * $DSP_FD names, else $DSP_SOCKET), input from its evdev devices and the
 * keymap. The desktop takes the display's preferred mode. Returns NULL if
 * Belka support was not built or the driver cannot be used (reason on
 * stderr). */
uk_backend *uk_backend_belka_create(const struct uk_keymap_config *keyboard);

#endif /* UKIYOE_UK_BACKEND_H */

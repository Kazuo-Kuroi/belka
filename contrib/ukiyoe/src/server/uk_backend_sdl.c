/* SPDX-License-Identifier: MIT */
/*
 * uk_backend_sdl.c - nested backend: the Ukiyo-e desktop inside a window
 * on an existing desktop, for development.
 *
 * Output goes through SDL's window surface (a plain CPU framebuffer), so
 * no GPU or 3D API is involved. The host's cursor stands in for the
 * hardware cursor. Input is polled, since SDL2 exposes no descriptor.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

#include "uk_backend.h"

#define SDL_POLL_MS 4 /* input latency bound while idle */

typedef struct {
    uk_backend  base;
    SDL_Window *win;
    int         scale;
    uint32_t   *scaled; /* scale > 1: zoomed copy of the frame */
    SDL_Cursor *cursors[UK_CURSOR_COUNT_];
} sdl_backend;

static void emit(sdl_backend *b, const uk_input_event *ev)
{
    if (b->base.sink)
        b->base.sink(b->base.sink_ud, ev);
}

static int32_t unscale(const sdl_backend *b, int v, int32_t max)
{
    int32_t r = v / b->scale;
    return r < 0 ? 0 : r >= max ? max - 1 : r;
}

static uint32_t mods_from(SDL_Keymod m)
{
    uint32_t r = 0;
    if (m & KMOD_SHIFT)
        r |= UK_MOD_SHIFT;
    if (m & KMOD_CTRL)
        r |= UK_MOD_CTRL;
    if (m & KMOD_ALT)
        r |= UK_MOD_ALT;
    if (m & KMOD_GUI)
        r |= UK_MOD_SUPER;
    return r;
}

static int sdl_present(uk_backend *base, const uk_surface *frame)
{
    sdl_backend *b = (sdl_backend *)base;
    SDL_Surface *dst = SDL_GetWindowSurface(b->win);
    if (!dst)
        return -1;

    const void *src = frame->px;
    int w = frame->width, h = frame->height;
    int pitch = frame->stride * 4;
    if (b->scale > 1) {
        int s = b->scale, sw = w * s;
        for (int y = 0; y < h; y++) {
            const uint32_t *in = frame->px + (size_t)y * (size_t)frame->stride;
            uint32_t *out = b->scaled + (size_t)y * (size_t)s * (size_t)sw;
            for (int x = 0; x < w; x++)
                for (int k = 0; k < s; k++)
                    out[x * s + k] = in[x];
            for (int k = 1; k < s; k++)
                memcpy(out + (size_t)k * (size_t)sw, out, (size_t)sw * 4);
        }
        src = b->scaled;
        w *= s;
        h *= s;
        pitch = w * 4;
    }
    if (dst->w < w || dst->h < h)
        return -1;
    if (SDL_MUSTLOCK(dst) && SDL_LockSurface(dst) < 0)
        return -1;
    /* SDL_PIXELFORMAT_RGB888 is SDL2's name for XRGB8888. */
    int rc = SDL_ConvertPixels(w, h, SDL_PIXELFORMAT_RGB888, src, pitch,
                               dst->format->format, dst->pixels, dst->pitch);
    if (SDL_MUSTLOCK(dst))
        SDL_UnlockSurface(dst);
    if (rc < 0)
        return -1;
    return SDL_UpdateWindowSurface(b->win) < 0 ? -1 : 0;
}

static int sdl_fd(uk_backend *b)
{
    (void)b;
    return -1;
}

static int sdl_poll_ms(uk_backend *b)
{
    (void)b;
    return SDL_POLL_MS;
}

static void sdl_dispatch(uk_backend *base)
{
    sdl_backend *b = (sdl_backend *)base;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        uk_input_event ev;
        memset(&ev, 0, sizeof ev);
        switch (e.type) {
        case SDL_QUIT:
            ev.type = UK_INPUT_QUIT;
            break;
        case SDL_WINDOWEVENT:
            if (e.window.event != SDL_WINDOWEVENT_EXPOSED &&
                e.window.event != SDL_WINDOWEVENT_SIZE_CHANGED &&
                e.window.event != SDL_WINDOWEVENT_RESTORED)
                continue;
            ev.type = UK_INPUT_EXPOSE;
            break;
        case SDL_MOUSEMOTION:
            ev.type = UK_INPUT_POINTER_MOTION;
            ev.x = unscale(b, e.motion.x, base->width);
            ev.y = unscale(b, e.motion.y, base->height);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            if (e.button.button > SDL_BUTTON_RIGHT)
                continue;
            ev.type = UK_INPUT_POINTER_BUTTON;
            ev.x = unscale(b, e.button.x, base->width);
            ev.y = unscale(b, e.button.y, base->height);
            ev.button = e.button.button; /* SDL's 1/2/3 match ours */
            ev.pressed = e.type == SDL_MOUSEBUTTONDOWN;
            break;
        case SDL_MOUSEWHEEL: {
            /* SDL: y > 0 is away from the user (up); ours: dy > 0 down. */
#if SDL_VERSION_ATLEAST(2, 0, 18)
            float fx = e.wheel.preciseX, fy = e.wheel.preciseY;
#else
            float fx = (float)e.wheel.x, fy = (float)e.wheel.y;
#endif
            if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
                fx = -fx;
                fy = -fy;
            }
            int mx, my;
            SDL_GetMouseState(&mx, &my);
            ev.type = UK_INPUT_POINTER_SCROLL;
            ev.x = unscale(b, mx, base->width);
            ev.y = unscale(b, my, base->height);
            ev.scroll_dx = (int32_t)(fx * 120.0f);
            ev.scroll_dy = (int32_t)(-fy * 120.0f);
            if (!ev.scroll_dx && !ev.scroll_dy)
                continue;
            break;
        }
        case SDL_KEYDOWN:
        case SDL_KEYUP:
            /* SDL scancodes 4..231 are USB HID keyboard usage IDs. */
            if (e.key.keysym.scancode < 4 || e.key.keysym.scancode > 231)
                continue;
            ev.type = UK_INPUT_KEY;
            ev.key = (uint32_t)e.key.keysym.scancode;
            ev.mods = mods_from((SDL_Keymod)e.key.keysym.mod);
            ev.pressed = e.type == SDL_KEYDOWN;
            break;
        case SDL_TEXTINPUT:
            ev.type = UK_INPUT_TEXT;
            snprintf(ev.text, sizeof ev.text, "%s", e.text.text);
            break;
        default:
            continue;
        }
        emit(b, &ev);
    }
}

static void sdl_set_cursor(uk_backend *base, uk_cursor c)
{
    static const SDL_SystemCursor map[UK_CURSOR_COUNT_] = {
        SDL_SYSTEM_CURSOR_ARROW,    SDL_SYSTEM_CURSOR_SIZEALL,
        SDL_SYSTEM_CURSOR_SIZENS,   SDL_SYSTEM_CURSOR_SIZEWE,
        SDL_SYSTEM_CURSOR_SIZENWSE, SDL_SYSTEM_CURSOR_SIZENESW,
    };
    sdl_backend *b = (sdl_backend *)base;
    if ((unsigned)c >= UK_CURSOR_COUNT_)
        return;
    if (!b->cursors[c])
        b->cursors[c] = SDL_CreateSystemCursor(map[c]);
    if (b->cursors[c])
        SDL_SetCursor(b->cursors[c]);
}

static void sdl_destroy(uk_backend *base)
{
    sdl_backend *b = (sdl_backend *)base;
    if (!b)
        return;
    for (int i = 0; i < UK_CURSOR_COUNT_; i++)
        if (b->cursors[i])
            SDL_FreeCursor(b->cursors[i]);
    if (b->win)
        SDL_DestroyWindow(b->win);
    free(b->scaled);
    free(b);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    /* Nothing else of SDL in use: release the rest (hints included). */
    if (SDL_WasInit(SDL_INIT_EVERYTHING) == 0)
        SDL_Quit();
}

uk_backend *uk_backend_sdl_create(int32_t width, int32_t height, int scale)
{
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
        scale < 1 || scale > 8)
        return NULL;

    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "ukiyoe: SDL: %s\n", SDL_GetError());
        return NULL;
    }
    sdl_backend *b = calloc(1, sizeof *b);
    if (!b) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return NULL;
    }
    b->scale = scale;
    if (scale > 1) {
        b->scaled = malloc((size_t)width * (size_t)height *
                           (size_t)(scale * scale) * sizeof(uint32_t));
        if (!b->scaled) {
            sdl_destroy(&b->base);
            return NULL;
        }
    }
    b->win = SDL_CreateWindow("Ukiyo-e", SDL_WINDOWPOS_CENTERED,
                              SDL_WINDOWPOS_CENTERED, width * scale,
                              height * scale, 0);
    if (!b->win) {
        fprintf(stderr, "ukiyoe: SDL: %s\n", SDL_GetError());
        sdl_destroy(&b->base);
        return NULL;
    }
    SDL_ShowCursor(SDL_ENABLE);

    b->base.name = "sdl";
    b->base.width = width;
    b->base.height = height;
    b->base.present = sdl_present;
    b->base.fd = sdl_fd;
    b->base.poll_ms = sdl_poll_ms;
    b->base.dispatch = sdl_dispatch;
    b->base.destroy = sdl_destroy;
    b->base.set_cursor = sdl_set_cursor;
    return &b->base;
}

/* SPDX-License-Identifier: MIT */
/*
 * hello - a minimal Ukiyo-e client.
 *
 *   ukiyoe-hello [--display NAME] [--animate] [--frames N]
 *
 * Opens a window and draws into it. With --animate it redraws every frame,
 * paced by FRAME_DONE events. --frames N exits after N frames (for tests).
 * Shows the pointer position and typed text, marks clicks, and closes on
 * Escape or the close button.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ukiyoe/lk.h"
#include "ukiyoe/lk_display.h"

typedef struct {
    int32_t px, py;      /* pointer, -1 when outside */
    int32_t cx, cy;      /* last click */
    int     focused;
    char    typed[48];
} input_state;

static void draw(lk_ctx *ctx, int32_t w, int32_t h, uint32_t frame,
                 int line_h, const input_state *in)
{
    char buf[96];

    lk_ctx_reset(ctx);
    lk_clear(ctx, LK_RGB(232, 228, 216));

    /* A band of colour swatches. */
    static const lk_color sw[] = {
        LK_RGB(192, 48, 48), LK_RGB(224, 160, 32), LK_RGB(64, 144, 64),
        LK_RGB(48, 112, 176), LK_RGB(112, 64, 160), LK_RGB(40, 40, 40),
    };
    for (int i = 0; i < 6; i++)
        lk_fill_rect(ctx, 12 + i * 28, 12, 24, 24, sw[i]);
    lk_rect(ctx, 10, 10, 6 * 28, 28, LK_RGB(0, 0, 0));

    /* A sun over waves, ukiyo-e style. */
    lk_fill_ellipse(ctx, w - 92, 14, 64, 64, LK_RGB(208, 64, 48));
    for (int i = 0; i < 4; i++) {
        int32_t y = h - 18 - i * 14;
        for (int32_t x = -40 + (int32_t)((frame * 2 + (uint32_t)i * 13) % 40);
             x < w; x += 40)
            lk_ellipse(ctx, x, y, 40, 24, LK_RGB(32, 64, 128));
    }

    lk_text(ctx, 12, 48, LK_RGB(0, 0, 0), "Ukiyo-e \xE6\xB5\xAE\xE4\xB8\x96\xE7\xB5\xB5",
            strlen("Ukiyo-e \xE6\xB5\xAE\xE4\xB8\x96\xE7\xB5\xB5"));
    snprintf(buf, sizeof buf, "client area %dx%d, frame %u", (int)w, (int)h,
             frame);
    lk_text(ctx, 12, 48 + line_h, LK_RGB(64, 64, 64), buf, strlen(buf));

    if (in->px >= 0)
        snprintf(buf, sizeof buf, "pointer %d,%d%s", (int)in->px, (int)in->py,
                 in->focused ? "" : "  (not focused)");
    else
        snprintf(buf, sizeof buf, "pointer outside%s",
                 in->focused ? "" : "  (not focused)");
    lk_text(ctx, 12, 48 + 2 * line_h, LK_RGB(64, 64, 64), buf, strlen(buf));
    snprintf(buf, sizeof buf, "typed: %s_", in->typed);
    lk_text(ctx, 12, 48 + 3 * line_h, LK_RGB(0, 0, 128), buf, strlen(buf));

    if (in->cx >= 0) {
        lk_line(ctx, in->cx - 6, in->cy, in->cx + 6, in->cy, LK_RGB(192, 0, 0));
        lk_line(ctx, in->cx, in->cy - 6, in->cx, in->cy + 6, LK_RGB(192, 0, 0));
        lk_ellipse(ctx, in->cx - 4, in->cy - 4, 9, 9, LK_RGB(192, 0, 0));
    }
}

/* Append UTF-8 text, dropping whole characters from the front if full. */
static void append_text(char *dst, size_t cap, const char *t)
{
    size_t n = strlen(dst), add = strlen(t);
    while (n + add + 1 > cap && n > 0) {
        size_t k = 1;
        while (k < n && ((unsigned char)dst[k] & 0xC0) == 0x80)
            k++;
        memmove(dst, dst + k, n - k + 1);
        n -= k;
    }
    if (n + add + 1 <= cap)
        memcpy(dst + n, t, add + 1);
}

static void backspace(char *dst)
{
    size_t n = strlen(dst);
    while (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0x80)
        n--;
    if (n > 0)
        n--;
    dst[n] = '\0';
}

int main(int argc, char **argv)
{
    const char *display = NULL;
    int animate = 0;
    long max_frames = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--display") && i + 1 < argc)
            display = argv[++i];
        else if (!strcmp(argv[i], "--animate"))
            animate = 1;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            max_frames = strtol(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: ukiyoe-hello [--display NAME] "
                            "[--animate] [--frames N]\n");
            return 2;
        }
    }

    lk_display *d = lk_connect(display, "hello");
    if (!d) {
        fprintf(stderr, "ukiyoe-hello: cannot connect to the server\n");
        return 1;
    }
    lk_window *win = lk_window_create(d, 360, 240, "Hello, Ukiyo-e", NULL);
    lk_ctx *ctx = lk_ctx_create();
    if (!win || !ctx) {
        fprintf(stderr, "ukiyoe-hello: cannot create a window\n");
        lk_disconnect(d);
        return 1;
    }

    int32_t w, h;
    uint32_t frame = 0;
    int rc = 0;
    input_state in = { -1, -1, -1, -1, 0, "" };
    for (;;) {
        lk_event ev;
        int r = lk_next_event(d, &ev, -1);
        if (r < 0) {
            fprintf(stderr, "ukiyoe-hello: connection lost\n");
            rc = 1;
            break;
        }
        if (ev.type == LK_EVENT_CLOSE_REQUEST)
            break;
        if (ev.type == LK_EVENT_ERROR) {
            fprintf(stderr, "ukiyoe-hello: request failed (code %u, %u)\n",
                    ev.error_code, ev.error_detail);
            continue;
        }
        if (ev.type == LK_EVENT_FRAME_DONE) {
            if (max_frames >= 0 && (long)frame >= max_frames)
                break;
            if (!animate)
                continue;
            frame++;
        } else if (ev.type == LK_EVENT_POINTER) {
            if (ev.pointer == LK_POINTER_LEAVE) {
                in.px = in.py = -1;
            } else {
                in.px = ev.x;
                in.py = ev.y;
            }
            if (ev.pointer == LK_POINTER_PRESS) {
                in.cx = ev.x;
                in.cy = ev.y;
            }
        } else if (ev.type == LK_EVENT_KEY) {
            if (!ev.pressed)
                continue;
            if (ev.key == LK_KEY_ESCAPE)
                break;
            if (ev.key == LK_KEY_BACKSPACE)
                backspace(in.typed);
            else
                continue;
        } else if (ev.type == LK_EVENT_TEXT) {
            append_text(in.typed, sizeof in.typed, ev.text);
        } else if (ev.type == LK_EVENT_FOCUS) {
            in.focused = ev.focused;
        } else if (ev.type != LK_EVENT_CONFIGURE) {
            continue;
        }
        /* While animating, FRAME_DONE drives redraws; don't flood. */
        if (animate && ev.type != LK_EVENT_FRAME_DONE &&
            ev.type != LK_EVENT_CONFIGURE)
            continue;
        lk_window_size(win, &w, &h);
        draw(ctx, w, h, frame, lk_line_height(d), &in);
        if (lk_window_submit(win, ctx, LK_SUBMIT_FRAME_DONE) != LK_OK) {
            rc = 1;
            break;
        }
    }
    printf("ukiyoe-hello: %u frames\n", frame);
    lk_ctx_destroy(ctx);
    lk_window_destroy(win);
    lk_disconnect(d);
    return rc;
}

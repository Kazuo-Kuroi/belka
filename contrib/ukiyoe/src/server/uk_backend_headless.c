/* SPDX-License-Identifier: MIT */
/*
 * uk_backend_headless.c - no display. Frames are copied into a front
 * buffer; input can be injected from any thread through a pipe, which is
 * how tests drive the window manager.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uk_backend.h"

typedef struct {
    uk_backend base;
    uk_surface front;
    uint64_t   frames;
    int        pipe[2];
    uk_cursor  cursor;
} headless;

static int hl_present(uk_backend *b, const uk_surface *frame)
{
    headless *h = (headless *)b;
    for (int32_t y = 0; y < h->front.height; y++)
        memcpy(h->front.px + (size_t)y * (size_t)h->front.stride,
               frame->px + (size_t)y * (size_t)frame->stride,
               (size_t)h->front.width * sizeof(uint32_t));
    h->frames++;
    return 0;
}

static int hl_fd(uk_backend *b) { return ((headless *)b)->pipe[0]; }

static int hl_poll_ms(uk_backend *b)
{
    (void)b;
    return -1;
}

static void hl_dispatch(uk_backend *b)
{
    headless *h = (headless *)b;
    uk_input_event ev;
    for (;;) {
        ssize_t n = read(h->pipe[0], &ev, sizeof ev);
        if (n != (ssize_t)sizeof ev)
            return; /* EAGAIN; writes of this size are atomic */
        ev.text[sizeof ev.text - 1] = '\0';
        if (b->sink)
            b->sink(b->sink_ud, &ev);
    }
}

static void hl_set_cursor(uk_backend *b, uk_cursor c)
{
    ((headless *)b)->cursor = c;
}

static void hl_destroy(uk_backend *b)
{
    headless *h = (headless *)b;
    if (!h)
        return;
    for (int i = 0; i < 2; i++)
        if (h->pipe[i] >= 0)
            close(h->pipe[i]);
    free(h->front.px);
    free(h);
}

uk_backend *uk_backend_headless_create(int32_t width, int32_t height)
{
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
        return NULL;
    headless *h = calloc(1, sizeof *h);
    if (!h)
        return NULL;
    h->pipe[0] = h->pipe[1] = -1;
    h->front.px = calloc((size_t)width * (size_t)height, sizeof(uint32_t));
    if (!h->front.px || pipe(h->pipe) < 0) {
        hl_destroy(&h->base);
        return NULL;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(h->pipe[i], F_GETFL);
        fcntl(h->pipe[i], F_SETFL, fl | O_NONBLOCK);
        fcntl(h->pipe[i], F_SETFD, FD_CLOEXEC);
    }
    h->front.width = width;
    h->front.height = height;
    h->front.stride = width;
    h->base.name = "headless";
    h->base.width = width;
    h->base.height = height;
    h->base.present = hl_present;
    h->base.fd = hl_fd;
    h->base.poll_ms = hl_poll_ms;
    h->base.dispatch = hl_dispatch;
    h->base.destroy = hl_destroy;
    h->base.set_cursor = hl_set_cursor;
    return &h->base;
}

const uk_surface *uk_backend_headless_front(uk_backend *b)
{
    return &((headless *)b)->front;
}

uint64_t uk_backend_headless_frames(uk_backend *b)
{
    return ((headless *)b)->frames;
}

int uk_backend_headless_inject(uk_backend *b, const uk_input_event *ev)
{
    headless *h = (headless *)b;
    for (;;) {
        ssize_t n = write(h->pipe[1], ev, sizeof *ev);
        if (n == (ssize_t)sizeof *ev)
            return 0;
        if (n < 0 && errno == EINTR)
            continue;
        return -1;
    }
}

uk_cursor uk_backend_headless_cursor(uk_backend *b)
{
    return ((headless *)b)->cursor;
}

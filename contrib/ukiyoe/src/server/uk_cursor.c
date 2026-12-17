/* SPDX-License-Identifier: MIT */
#include "uk_cursor.h"

#include <string.h>

#define N UK_CURSOR_SIZE
#define INK     0xFF000000u
#define OUTLINE 0xFFFFFFFFu

/* The classic arrow, '#' is ink; the outline is added around it. */
static const char *const arrow[] = {
    "#",
    "##",
    "###",
    "####",
    "#####",
    "######",
    "#######",
    "########",
    "#########",
    "##########",
    "######",
    "###.##",
    "##..##",
    "#....##",
    ".....##",
    "......##",
    "......##",
};

static void ink(uint8_t *m, int32_t x, int32_t y)
{
    if (x >= 0 && y >= 0 && x < N && y < N)
        m[y * N + x] = 1;
}

/* A two-pixel stroke from (x0,y0) along (dx,dy) for len steps. */
static void stroke(uint8_t *m, int32_t x0, int32_t y0, int32_t dx, int32_t dy,
                   int32_t len)
{
    for (int32_t i = 0; i <= len; i++) {
        int32_t x = x0 + dx * i, y = y0 + dy * i;
        ink(m, x, y);
        ink(m, x + (dy != 0 ? 1 : 0), y + (dx != 0 && dy == 0 ? 1 : 0));
        if (dx && dy)
            ink(m, x + 1, y);
    }
}

/* An arrowhead at (x, y) pointing along (dx, dy), each unit -1/0/1. */
static void head(uint8_t *m, int32_t x, int32_t y, int32_t dx, int32_t dy)
{
    for (int32_t k = 0; k < 5; k++) {
        /* back from the tip by k, spread sideways by k */
        int32_t bx = x - dx * k, by = y - dy * k;
        int32_t px = -dy, py = dx; /* perpendicular */
        if (dx && dy) {            /* diagonal: spread along both axes */
            for (int32_t j = 0; j <= k; j++) {
                ink(m, bx + j * -dx, by);
                ink(m, bx, by + j * -dy);
            }
            continue;
        }
        for (int32_t j = -k; j <= k; j++)
            ink(m, bx + px * j, by + py * j);
    }
}

/* A double-headed arrow through (16,16) along (dx, dy). */
static void double_arrow(uint8_t *m, int32_t dx, int32_t dy)
{
    int32_t len = (dx && dy) ? 7 : 9;
    stroke(m, 16 - dx * len, 16 - dy * len, dx, dy, 2 * len);
    head(m, 16 + dx * (len + 2), 16 + dy * (len + 2), dx, dy);
    head(m, 16 - dx * (len + 2), 16 - dy * (len + 2), -dx, -dy);
}

void uk_cursor_image(uk_cursor kind, uint32_t *argb, int32_t *hx, int32_t *hy)
{
    static uint8_t m[N * N];
    memset(m, 0, sizeof m);
    *hx = *hy = 16;
    switch (kind) {
    case UK_CURSOR_MOVE:
        double_arrow(m, 1, 0);
        double_arrow(m, 0, 1);
        break;
    case UK_CURSOR_RESIZE_NS:
        double_arrow(m, 0, 1);
        break;
    case UK_CURSOR_RESIZE_EW:
        double_arrow(m, 1, 0);
        break;
    case UK_CURSOR_RESIZE_NWSE:
        double_arrow(m, 1, 1);
        break;
    case UK_CURSOR_RESIZE_NESW:
        double_arrow(m, -1, 1);
        break;
    default:
        for (int32_t y = 0; y < (int32_t)(sizeof arrow / sizeof arrow[0]); y++)
            for (int32_t x = 0; arrow[y][x]; x++)
                if (arrow[y][x] == '#')
                    ink(m, x + 1, y + 1);
        *hx = *hy = 1;
        break;
    }
    /* Ink is black; every empty pixel touching ink becomes white. */
    for (int32_t y = 0; y < N; y++)
        for (int32_t x = 0; x < N; x++) {
            uint32_t c = 0;
            if (m[y * N + x]) {
                c = INK;
            } else {
                for (int32_t j = -1; j <= 1 && !c; j++)
                    for (int32_t i = -1; i <= 1 && !c; i++) {
                        int32_t xx = x + i, yy = y + j;
                        if (xx >= 0 && yy >= 0 && xx < N && yy < N &&
                            m[yy * N + xx])
                            c = OUTLINE;
                    }
            }
            argb[y * N + x] = c;
        }
}

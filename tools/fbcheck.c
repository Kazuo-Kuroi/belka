/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * A host tool: whether a picture of a screen (a binary PPM, as QEMU's
 * screendump writes) shows the kernel console's framebuffer terminal:
 * the size given, nearly all of it the console's background and text
 * colors (sys/dev/fb/fbcons.c), and some text. Exits 0 if so, 1 if
 * not, saying what it counted.
 *
 * usage: fbcheck picture.ppm width height
 */

#include <stdio.h>
#include <stdlib.h>

static int
header_number(FILE *f)
{
        int c, n = 0;

        do {
                c = getc(f);
                if (c == '#')
                        while (c != '\n' && c != EOF)
                                c = getc(f);
        } while (c == ' ' || c == '\t' || c == '\n' || c == '\r');
        if (c < '0' || c > '9')
                return -1;
        while (c >= '0' && c <= '9') {
                n = n * 10 + (c - '0');
                c = getc(f);
        }
        return n;
}

int
main(int argc, char **argv)
{
        FILE *f;
        long w, h, max, bg = 0, fg = 0, all;

        if (argc != 4) {
                fprintf(stderr, "usage: fbcheck picture.ppm width height\n");
                return 2;
        }
        if ((f = fopen(argv[1], "rb")) == NULL) {
                perror(argv[1]);
                return 1;
        }
        if (getc(f) != 'P' || getc(f) != '6') {
                fprintf(stderr, "fbcheck: %s: not a binary PPM\n", argv[1]);
                return 1;
        }
        w = header_number(f);
        h = header_number(f);
        max = header_number(f);
        if (w != atol(argv[2]) || h != atol(argv[3]) || max != 255) {
                fprintf(stderr, "fbcheck: %s: %ldx%ld (max %ld), not %sx%s\n",
                    argv[1], w, h, max, argv[2], argv[3]);
                return 1;
        }
        all = w * h;
        for (long i = 0; i < all; i++) {
                int r = getc(f), g = getc(f), b = getc(f);

                if (b == EOF) {
                        fprintf(stderr, "fbcheck: %s: short\n", argv[1]);
                        return 1;
                }
                bg += r == 0x10 && g == 0x18 && b == 0x20;
                fg += r == 0xd8 && g == 0xe5 && b == 0xf0;
        }
        fclose(f);
        printf("fbcheck: %ld of %ld pixels the console's background, %ld "
            "its text\n", bg, all, fg);
        return bg + fg >= all / 100 * 95 && fg >= 1000 ? 0 : 1;
}

/* SPDX-License-Identifier: MIT */
/* Built when SDL2 is not available. */
#include <stdio.h>

#include "uk_backend.h"

uk_backend *uk_backend_sdl_create(int32_t width, int32_t height, int scale)
{
    (void)width;
    (void)height;
    (void)scale;
    fprintf(stderr, "ukiyoe: built without SDL2; the nested backend is "
                    "unavailable\n");
    return NULL;
}

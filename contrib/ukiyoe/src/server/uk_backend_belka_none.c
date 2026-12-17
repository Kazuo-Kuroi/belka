/* SPDX-License-Identifier: MIT */
/* Built when Belka support (libdisplay, <sys/input.h>) is not. */
#include <stdio.h>

#include "uk_backend.h"

uk_backend *uk_backend_belka_create(const struct uk_keymap_config *keyboard)
{
    (void)keyboard;
    fprintf(stderr, "ukiyoe: built without Belka support\n");
    return NULL;
}

/* SPDX-License-Identifier: MIT */
/* Built when KMS support (libdrm, libinput, libudev, xkbcommon) is not. */
#include <stdio.h>

#include "uk_backend.h"

uk_backend *uk_backend_kms_create(const struct uk_keymap_config *keyboard)
{
    (void)keyboard;
    fprintf(stderr, "ukiyoe: built without KMS support\n");
    return NULL;
}

int uk_kms_probe(FILE *out)
{
    fprintf(out, "built without KMS support\n");
    return 0;
}

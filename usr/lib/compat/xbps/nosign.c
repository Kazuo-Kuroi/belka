/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * xbps-rindex --sign and --sign-pkg, refused until signatures are
 * ed25519 (see nosig.c). In place of bin/xbps-rindex/sign.c.
 */

#include <stdbool.h>
#include <stdlib.h>

#include <xbps.h>
#include "defs.h"

static int
refuse(void)
{
        xbps_error_printf("signing is not supported yet\n");
        return EXIT_FAILURE;
}

int
sign_repo(struct xbps_handle *xhp, const char *repodir, const char *privkey,
    const char *signedby, const char *compression)
{
        (void)xhp;
        (void)repodir;
        (void)privkey;
        (void)signedby;
        (void)compression;
        return refuse();
}

int
sign_pkgs(struct xbps_handle *xhp, int args, int argmax, char **argv,
    const char *privkey, bool force)
{
        (void)xhp;
        (void)args;
        (void)argmax;
        (void)argv;
        (void)privkey;
        (void)force;
        return refuse();
}

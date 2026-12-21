/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/*
 * xbps's signatures, until they are ed25519 (doc/design/decisions.md,
 * "xbps signed with ed25519"): there are none, so nothing is signed
 * and no signature is good. xbps installs a remote repository's
 * package only on a good signature, so it installs none; a local
 * repository's it checks by hash, as it always has.
 *
 * In place of lib/verifysig.c and lib/pubkey2fp.c.
 */

#include <errno.h>
#include <stdio.h>

#include "xbps_api_impl.h"

bool
xbps_verify_signature(struct xbps_repo *repo, const char *sigfile,
    unsigned char *digest)
{
        (void)sigfile;
        (void)digest;
        xbps_dbg_printf("%s: signatures are not supported yet\n", repo->uri);
        return false;
}

bool
xbps_verify_file_signature(struct xbps_repo *repo, const char *fname)
{
        return xbps_verify_signature(repo, fname, NULL);
}

/* No key has a fingerprint, so none is imported. */
char *
xbps_pubkey2fp(xbps_data_t pubkey)
{
        (void)pubkey;
        errno = ENOTSUP;
        return NULL;
}

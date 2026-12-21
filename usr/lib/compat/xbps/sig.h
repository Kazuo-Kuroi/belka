/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 */

/* What a signed index says of itself, in its index-meta. */

#ifndef _COMPAT_XBPS_SIG_H_
#define _COMPAT_XBPS_SIG_H_

/* When it was signed, in seconds since 1970; each later than the last. */
#define SIG_META_TIME   "index-time"
/* The architecture it is the index for. */
#define SIG_META_ARCH   "architecture"

#endif /* _COMPAT_XBPS_SIG_H_ */

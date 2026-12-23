/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

#ifndef _SYS_LOADAVG_H_
#define _SYS_LOADAVG_H_

/*
 * The load averages over one, five and fifteen minutes, as getloadavg
 * (Belka's 284) gives them: fixed point, FSCALE to one.
 */

#define LOADAVG_1MIN    0
#define LOADAVG_5MIN    1
#define LOADAVG_15MIN   2
#define LOADAVG_NSTATS  3

#define FSHIFT          11
#define FSCALE          (1 << FSHIFT)

#ifdef _KERNEL
void loadavg_init(void);
#endif

#endif /* !_SYS_LOADAVG_H_ */

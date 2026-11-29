/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-27
 * SPDX-License-Identifier: MIT
 */

#ifndef _DEV_IC_PCKBDVAR_H_
#define _DEV_IC_PCKBDVAR_H_

/* Called once on an IA-PC with an 8042-compatible controller. */
void pckbd_attach(void (*)(int));

/* The decoder's self-test, on a keyboard of its own; its failures. */
int pckbd_selftest(void);

#endif /* _DEV_IC_PCKBDVAR_H_ */

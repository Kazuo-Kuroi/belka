/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-07
 * SPDX-License-Identifier: MIT
 */

/*
 * The system console. Machine-dependent code installs a polled device
 * and can add an output mirror before secondary CPUs start, or after
 * under cons_locked().
 */

#ifndef _SYS_CONS_H_
#define _SYS_CONS_H_

#include <stddef.h>

struct consdev {
        void    (*cn_putc)(struct consdev *, int);
        void    (*cn_flush)(struct consdev *);  /* may be NULL */
        void    *cn_private;
        const char *cn_name;
        void    (*cn_panic)(struct consdev *);  /* may be NULL */
};

void cninit(struct consdev *);
void cnmirror(struct consdev *);
/*
 * fn(arg) with printf's lock held (subr_prf.c), so that no one is
 * writing to the console meanwhile: to change its mirror.
 */
void cons_locked(void (*)(void *), void *);
void cnputc(int);
void cnflush(void);
/* The system is panicking: each device may put itself on show. */
void cnpanic(void);
void cnputc_raw(int);
void cnwrite(const char *, size_t);
void cons_input(int);
void cons_disconnect(void);

/*
 * Whether the console's cursor keys send application sequences (ESC O A,
 * not ESC [ A): the DECCKM mode the output last set, as the output
 * mirror (the framebuffer) sees it, for the console's own keyboard.
 */
int cons_appcursor(void);
void cons_set_appcursor(int);

struct vnode;
struct vnode *cons_vnode(void);
struct vnode *cons_open_vnode(void);

#endif /* _SYS_CONS_H_ */

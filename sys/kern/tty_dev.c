/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Terminals of device drivers: each a struct tty the driver keeps, with
 * a name that devfs gives it at /dev (fs/devfs/devfs.c). A driver
 * registers its terminal once, at attach, before or after devfs is
 * mounted; registrations last until the system halts.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/spinlock.h>
#include <sys/systm.h>
#include <sys/tty.h>

static struct spinlock ttydev_lock = SPINLOCK_INITIALIZER("ttydev");
static struct tty *ttydev_ttys[TTYDEV_MAX];
static char ttydev_names[TTYDEV_MAX][TTYDEV_NAMELEN];

/* Its unit, or -1: no room, a bad name, or the name taken. */
int
ttydev_register(struct tty *tp, const char *name)
{
        size_t len = strlen(name);
        int unit = -1, s;

        if (len == 0 || len >= TTYDEV_NAMELEN)
                return -1;
        for (size_t i = 0; i < len; i++)
                if (name[i] == '/')
                        return -1;
        s = spin_lock(&ttydev_lock);
        for (int i = 0; i < TTYDEV_MAX; i++) {
                if (ttydev_ttys[i] != NULL &&
                    strcmp(ttydev_names[i], name) == 0) {
                        unit = -1;
                        break;
                }
                if (ttydev_ttys[i] == NULL && unit < 0)
                        unit = i;
        }
        if (unit >= 0) {
                memcpy(ttydev_names[unit], name, len + 1);
                ttydev_ttys[unit] = tp;
        }
        spin_unlock(&ttydev_lock, s);
        return unit;
}

/* Unit n's terminal, or NULL; its name in name (TTYDEV_NAMELEN). */
struct tty *
ttydev_unit(unsigned int n, char *name)
{
        struct tty *tp = NULL;
        int s;

        if (n >= TTYDEV_MAX)
                return NULL;
        s = spin_lock(&ttydev_lock);
        if ((tp = ttydev_ttys[n]) != NULL && name != NULL)
                memcpy(name, ttydev_names[n], TTYDEV_NAMELEN);
        spin_unlock(&ttydev_lock, s);
        return tp;
}

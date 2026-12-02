/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-22
 * SPDX-License-Identifier: MIT
 */

/*
 * The STREAMS modules that may be pushed, and the STREAMS devices: the
 * pseudo-devices below, then those drivers register as they attach.
 * devfs makes a node for each at its mount, and for one registered
 * later as it comes (devfs_strdev_added). A device unregistered stays
 * in the table, gone: hidden and not opened, its streams left as they
 * are, until a device of its name is registered again in its place.
 *
 * The table only grows, and an entry is written before nstrdev counts
 * it, so lookups take no lock; strdev_reglock makes registrations take
 * turns.
 */

#include <stddef.h>

#include <sys/mkdev.h>
#include <sys/stream.h>
#include <sys/strsubr.h>
#include <sys/spinlock.h>
#include <sys/systm.h>

#include <machine/atomic.h>

extern struct streamtab ip6info, ipinfo, loginfo, strloopinfo, strmuxinfo,
    strpassinfo, strupinfo, tcp6info, tcpinfo, udp6info, udpinfo;

static struct fmodsw fmodsw[] = {
        { "strpass", &strpassinfo, SQLVL_QPAIR, NULL },
        { "strup", &strupinfo, SQLVL_MODULE, NULL },
};

struct strdev strdevsw[STRDEV_MAX] = {
        { "strloop", &strloopinfo, SQLVL_QPAIR, DEV_STRLOOP_MAJOR, 0666,
            NULL, 0, 0, NULL, 0 },
        { "strmux", &strmuxinfo, SQLVL_MODULE, DEV_STRMUX_MAJOR, 0666,
            NULL, 0, 0, NULL, 0 },
        { "ip", &ipinfo, SQLVL_MODULE, DEV_IP_MAJOR, 0666, NULL, 0, 0, NULL,
            0 },
        { "ip6", &ip6info, SQLVL_MODULE, DEV_IP6_MAJOR, 0600, NULL, 0, 0, NULL,
            0 },
        { "udp", &udpinfo, SQLVL_MODULE, DEV_UDP_MAJOR, 0666, NULL, 0, 0,
            NULL, 0 },
        { "udp6", &udp6info, SQLVL_MODULE, DEV_UDP6_MAJOR, 0666, NULL, 0, 0,
            NULL, 0 },
        { "tcp", &tcpinfo, SQLVL_MODULE, DEV_TCP_MAJOR, 0666, NULL, 0, 0,
            NULL, 0 },
        { "tcp6", &tcp6info, SQLVL_MODULE, DEV_TCP6_MAJOR, 0666, NULL, 0, 0,
            NULL, 0 },
        { "log", &loginfo, SQLVL_MODULE, DEV_LOG_MAJOR, 0666, NULL, 0, 0,
            NULL, 0 },
        { "conslog", &loginfo, SQLVL_MODULE, DEV_CONSLOG_MAJOR, 0222, NULL,
            0, 0, NULL, 0 },
};
int nstrdev = 10;
static struct spinlock strdev_reglock = SPINLOCK_INITIALIZER("strdev");

struct fmodsw *
fmod_find(const char *name)
{
        for (size_t i = 0; i < sizeof(fmodsw) / sizeof(fmodsw[0]); i++)
                if (strcmp(fmodsw[i].f_name, name) == 0)
                        return &fmodsw[i];
        return NULL;
}

struct strdev *
strdev_find(const char *name)
{
        for (int i = 0; i < nstrdev; i++)
                if (!strdevsw[i].d_gone &&
                    strcmp(strdevsw[i].d_name, name) == 0)
                        return &strdevsw[i];
        return NULL;
}

/*
 * A driver's device: /dev/name, unit (0 to 255) of major, whose open
 * finds priv in d_private (by STR_UNIT of its dev_t). At boot or later;
 * a device of the same name that was unregistered gives its entry. NULL
 * if the table is full.
 */
struct strdev *
strdev_register(const char *name, struct streamtab *st, int sqlvl,
    unsigned int major, unsigned int unit, mode_t mode, void *priv)
{
        struct strdev *d = NULL;
        int s, idx = -1;

        if (unit > 255 || strlen(name) >= sizeof(d->d_name))
                return NULL;
        s = spin_lock(&strdev_reglock);
        for (int i = 0; i < nstrdev; i++) {
                if (strdevsw[i].d_gone &&
                    strcmp(strdevsw[i].d_name, name) == 0) {
                        idx = i;
                        break;
                }
        }
        if (idx < 0) {
                if (nstrdev >= STRDEV_MAX) {
                        spin_unlock(&strdev_reglock, s);
                        return NULL;
                }
                idx = nstrdev;
                memcpy(strdevsw[idx].d_name, name, strlen(name) + 1);
        }
        d = &strdevsw[idx];
        d->d_str = st;
        d->d_sqlvl = sqlvl;
        d->d_major = major;
        d->d_mode = mode;
        d->d_unit = unit;
        d->d_private = priv;
        membar_producer();              /* the entry, then its publication */
        if (idx == nstrdev)
                nstrdev++;
        else
                d->d_gone = 0;
        spin_unlock(&strdev_reglock, s);
        devfs_strdev_added(idx);
        return d;
}

/*
 * The device is gone: hidden and not opened from now on. Its streams
 * open now are its driver's to finish with.
 */
void
strdev_unregister(struct strdev *d)
{
        int s = spin_lock(&strdev_reglock);

        d->d_gone = 1;
        spin_unlock(&strdev_reglock, s);
        devfs_strdev_removed(d->d_name);
}

/* A registered device's priv, by its major and STR_UNIT; NULL if none. */
void *
strdev_priv(dev_t dev)
{
        for (int i = 0; i < nstrdev; i++)
                if (!strdevsw[i].d_gone &&
                    strdevsw[i].d_major == major(dev) &&
                    strdevsw[i].d_unit == STR_UNIT(dev) &&
                    strdevsw[i].d_private != NULL)
                        return strdevsw[i].d_private;
        return NULL;
}

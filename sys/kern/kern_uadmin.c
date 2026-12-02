/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-14
 * SPDX-License-Identifier: MIT
 */

/*
 * uadmin(cmd, fcn, mdep), UnixWare's 55: the superuser stops the
 * system. fcn is AD_HALT, AD_BOOT, AD_IBOOT or AD_POWEROFF.
 *
 *   A_REBOOT    at once, with nothing written back
 *   A_SWAPCTL   swapctl(fcn, mdep), the swap devices: <sys/swap.h>
 *   A_SHUTDOWN  every other process but init gets SIGKILL and a few
 *               seconds to go, the file systems are written back and
 *               left clean (vfs_shutdown), and then the same
 *
 * Either way, the drivers' shutdown hooks then run (newest first), so
 * that devices hear of it (an NVMe controller is shut down), and then
 * the machine stops (mdboot).
 *
 * The caller and init are left as they are: neither runs again.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/swap.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/uadmin.h>
#include <sys/synch.h>
#include <sys/vfs.h>

#include <machine/atomic.h>

#define SHUTDOWN_WAIT   (5 * HZ)        /* for the killed to exit */
#define SHUTDOWN_NHOOKS 16

static struct {
        void    (*sh_fn)(void *);
        void    *sh_arg;
} shutdown_hooks[SHUTDOWN_NHOOKS];
static unsigned int shutdown_nhooks;

int
shutdown_hook_establish(void (*fn)(void *), void *arg)
{
        if (shutdown_nhooks == SHUTDOWN_NHOOKS)
                return -1;
        shutdown_hooks[shutdown_nhooks].sh_fn = fn;
        shutdown_hooks[shutdown_nhooks].sh_arg = arg;
        shutdown_nhooks++;
        return 0;
}

/* Is p one A_SHUTDOWN kills (and waits for)? */
static int
shutdown_victim(const struct proc *p)
{
        return p != curproc && p != initproc &&
            (p->p_flags & P_SYSTEM) == 0 && p->p_stat != SZOMB;
}

struct kill_state {
        int     ks_sig;
        int     ks_left;
};

static void
shutdown_one(struct proc *p, void *arg)
{
        struct kill_state *ks = arg;

        if (!shutdown_victim(p))
                return;
        if (ks->ks_sig != 0)
                psignal(p, ks->ks_sig);
        ks->ks_left++;
}

/* Send sig (if not 0) to the other processes; how many are left. */
static int
shutdown_kill(int sig)
{
        struct kill_state ks = { sig, 0 };

        mutex_lock(&proctree_lock);
        proc_iterate_locked(shutdown_one, &ks);
        mutex_unlock(&proctree_lock);
        return ks.ks_left;
}

static void shutdown_now(int, int);

int
sys_uadmin(const uint64_t *args, uint64_t *rv)
{
        int cmd = (int)args[0], fcn = (int)args[1];

        /* swapctl checks its own privilege: listing needs none. */
        if (cmd == A_SWAPCTL)
                return swapctl(fcn, (void *)(uintptr_t)args[2], rv);
        if (!CRED_ISROOT(CRED()))
                return EPERM;
        if (cmd != A_REBOOT && cmd != A_SHUTDOWN && cmd != A_DUMP)
                return EINVAL;
        if (fcn != AD_HALT && fcn != AD_BOOT && fcn != AD_IBOOT &&
            fcn != AD_POWEROFF)
                return EINVAL;
        if (cmd == A_DUMP)
                panic("uadmin: A_DUMP, by the superuser");
        shutdown_now(cmd, fcn);
        return 0;
}

/*
 * A shutdown asked for by the hardware (the power button), from any
 * context, interrupts included: a thread of its own does what poweroff
 * does. init is told to start no more logins (SIGTSTP), every process
 * is asked to end (SIGTERM) and given two seconds, and then the system
 * stops as A_SHUTDOWN stops it. Only the first request counts.
 */
static struct sema shutdown_sema;
static volatile uint32_t shutdown_fcn;
static volatile uint32_t shutdown_asked;

static void
shutdown_thread(void *arg __unused)
{
        psema(&shutdown_sema);
        printf("uadmin: shutting down at the hardware's request\n");
        if (initproc != NULL)
                psignal(initproc, SIGTSTP);
        (void)shutdown_kill(SIGTERM);
        delay(2 * HZ);
        shutdown_now(A_SHUTDOWN, (int)shutdown_fcn);
}

void
shutdown_init(void)
{
        sema_init(&shutdown_sema, 0, "shutdown");
        (void)kthread_create(shutdown_thread, NULL, PRI_KERNEL, "shutdown");
}

void
shutdown_request(int fcn)
{
        if (atomic_swap_32(&shutdown_asked, 1) != 0)
                return;
        shutdown_fcn = (uint32_t)fcn;
        vsema(&shutdown_sema);
}

/* A_REBOOT or A_SHUTDOWN, then fcn; it does not come back. */
static void
shutdown_now(int cmd, int fcn)
{
        if (cmd == A_SHUTDOWN) {
                printf("uadmin: shutting down\n");
                (void)shutdown_kill(SIGKILL);
                for (int t = 0; t < SHUTDOWN_WAIT; t += HZ / 10) {
                        if (shutdown_kill(0) == 0)
                                break;
                        delay(HZ / 10);
                }
                vfs_shutdown();
        }
        /* The devices, in the reverse of their attachment. */
        for (unsigned int i = shutdown_nhooks; i-- > 0;)
                shutdown_hooks[i].sh_fn(shutdown_hooks[i].sh_arg);
        mdboot(fcn, 0);
}

/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-07
 * SPDX-License-Identifier: MIT
 */

/*
 * Machine-independent kernel startup.
 */

#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/smp.h>
#include <sys/strsubr.h>
#include <sys/swap.h>
#include <sys/trace.h>
#include <sys/systm.h>
#include <sys/uadmin.h>
#include <sys/uether.h>
#include <sys/version.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include <fs/ext2fs/ext2fs.h>
#include <fs/xfs/xfs.h>

#include <machine/bootinfo.h>
#include <machine/intr.h>
#include <machine/param.h>

#include <net/net_profile.h>

#include <vm/anon.h>
#include <vm/as.h>
#include <vm/hat.h>
#include <vm/kva.h>
#include <vm/page.h>
#include <vm/pageout.h>
#include <vm/pvn.h>

#include "dev/audio/audio.h"
#include "dev/pci/pcivar.h"

static const char version[] = "Belka " BELKA_RELEASE "-" BELKA_VERSION;
static const char copyright[] =
    "Copyright (c) 2026 Setsuna Software L.C. All rights reserved.";

#define ROOT_WAIT       (30 * HZ)       /* for a root disk found late */

/*
 * Wait for the disk named for the root to be registered. A disk on USB
 * is found by the controller's own thread, after configure(), and on
 * real hardware can take seconds (port power, reset, the disk spinning
 * up). If it never comes, the disks there are listed.
 */
static void
root_wait(const char *dev)
{
        struct blkdev *bd;

        if (blkdev_lookup(dev) != NULL)
                return;
        printf("init: waiting for the root disk %s\n", dev);
        for (int t = 0; t < ROOT_WAIT; t += HZ / 10) {
                if (blkdev_lookup(dev) != NULL)
                        return;
                delay(HZ / 10);
        }
        printf("init: no %s; the disks are:", dev);
        for (int i = 0; (bd = blkdev_index(i)) != NULL; i++)
                printf(" %s", bd->bd_name);
        printf("\n");
}

/* Identify XFS before handing a legacy root to ext2. */
static int
mount_root_disk(const char *dev)
{
        struct blkdev *bd = blkdev_lookup(dev);
        struct buf *bp;
        uint32_t magic;
        int readonly = boot_option("rootro");
        int error;

        if (bd == NULL)
                return ENODEV;
        error = bread(bd, 0, bd->bd_secsize, &bp);
        if (error != 0)
                return error;
        magic = xfs_be32(bp->b_data);
        brelse(bp);
        if (magic == XFS_SB_BELKA || magic == XFS_SB_MAGIC) {
                struct xfs_args args = {
                        .dev = bd, .rdonly = readonly, .recover = !readonly
                };

                return vfs_mountroot("xfs", &args);
        }
        struct ext2fs_args args = { dev, readonly };

        return vfs_mountroot("ext2fs", &args);
}

/*
 * A normal boot: mount the root disk named by the command line
 * (root=vdN; vd0 if none), then devfs on /dev and procfs on
 * /proc, and /sbin/init (or init=path) runs as process 1, in
 * single-user mode if the command line says "single". Process 1 never
 * exits.
 */
static void
start_init(void)
{
        static char init_name[] = "init", single[] = "-s";
        static char path_env[] = "PATH=/sbin:/bin:/usr/sbin:/usr/bin";
        char dev[16] = "vd0", path[MAXPATHLEN] = "/sbin/init";
        char *argv[] = { init_name, NULL, NULL };
        char *envp[] = { path_env, NULL };
        int code, data, error;
        pid_t pid;

        (void)boot_option_value("root", dev, sizeof(dev));
        (void)boot_option_value("init", path, sizeof(path));
        if (boot_option("single"))
                argv[1] = single;
        root_wait(dev);
        if ((error = mount_root_disk(dev)) != 0)
                panic("cannot mount the root file system from %s: "
                    "error %d", dev, error);
        if ((error = vfs_mount("devfs", "/dev", NULL)) != 0)
                printf("init: cannot mount devfs on /dev: error %d\n",
                    error);
        if ((error = vfs_mount("proc", "/proc", NULL)) != 0)
                printf("init: cannot mount /proc: error %d\n", error);
        if ((error = proc_spawn_init(path, argv, envp, &pid)) != 0)
                panic("cannot start %s: error %d", path, error);
        if (pid != 1)
                panic("%s started as process %d, not 1", path, (int)pid);
        (void)proc_wait(pid, &code, &data);
        panic("%s exited (code %d, status %d)", path, code, data);
}

/*
 * Entered from machine-dependent startup on the bootstrap processor,
 * with the console working and boot information collected.
 *
 * Subsystems are started in dependency order. With "selftest" on the
 * command line the kernel then runs its self-tests on a tmpfs root and
 * halts; otherwise it starts init.
 */
void
main(void)
{
        struct page_stats st;
        int failures;

        printf("\n%s\n%s\n\n", version, copyright);

        page_init();
        page_get_stats(&st);
        printf("pages: %zu managed, %zu free (%ju KB)\n",
            st.ps_managed, st.ps_free,
            (uintmax_t)(ptob(st.ps_free) / 1024));

        hat_init();
        kmem_init();
        kva_init();
        md_cons_init();
        md_stacks_init();
        intr_init();
        rnd_init();
        sched_init();
#ifdef BELKA_NET_PROFILE
        net_profile_enabled = boot_option("netprofile");
#endif
        cpu_boot_secondary_processors();
        bootloader_reclaim();
        spl0();
        str_init();
        shutdown_init();
        blkdev_init();
        configure();
        if (boot_option("audiotest")) {
                failures = audio_test();
                if (failures != 0)
                        panic("%d audio checks failed", failures);
                mdboot(AD_HALT, 0);
        }

        pvn_sysinit();
        vn_sysinit();
        binit();
        vfs_init();
        anon_init();
        swap_init();
        pageout_init();
        trace_init();
        pciu_init();
        uether_init();
        as_init();
        cred_init();
        proc_init();
        if (!boot_option("selftest"))
                start_init();

        if (vfs_mountroot("tmpfs", NULL) != 0)
                panic("cannot mount the root file system");

        failures = selftest_run();
        if (failures != 0)
                panic("%d self-test checks failed", failures);
        printf("self-tests passed\n");

        mdboot(AD_HALT, 0);
}

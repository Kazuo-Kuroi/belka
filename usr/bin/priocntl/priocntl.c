/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * priocntl: show and set processes' scheduling classes and parameters,
 * or run a command in one, through priocntl(2).
 *
 *   priocntl -l
 *   priocntl -d [-i idtype] [idlist]
 *   priocntl -s [-c class] [class options] [-i idtype] [idlist]
 *   priocntl -e [-c class] [class options] command [argument...]
 *
 * idtype is pid (the default), ppid, pgid, sid, class, uid, gid or all;
 * with no idlist, the id is priocntl's own of that type. The class
 * options are, for TS, -m uprilim and -p upri, and for RT, -p pri and
 * -t quantum (with -r resolution, units per second, 1000 by default; or
 * -t inf, never sliced).
 */

#include <sys/priocntl.h>
#include <sys/procfs.h>
#include <sys/rtpriocntl.h>
#include <sys/tspriocntl.h>

#include <sys/ioctl.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PINFO   "/proc/pinfo"

static const char *progname = "priocntl";

static void
usage(void)
{
        fprintf(stderr,
            "usage: priocntl -l\n"
            "       priocntl -d [-i idtype] [idlist]\n"
            "       priocntl -s [-c class] [class options] [-i idtype] "
            "[idlist]\n"
            "       priocntl -e [-c class] [class options] command "
            "[argument...]\n");
        exit(2);
}

static void
fail(const char *what)
{
        fprintf(stderr, "%s: %s: %s\n", progname, what, strerror(errno));
        exit(1);
}

static long
number(const char *s, const char *what)
{
        char *end;
        long n;

        errno = 0;
        n = strtol(s, &end, 10);
        if (*s == '\0' || *end != '\0' || errno != 0) {
                fprintf(stderr, "%s: bad %s: %s\n", progname, what, s);
                exit(2);
        }
        return n;
}

/* A class's id from its name. */
static id_t
class_id(const char *name)
{
        pcinfo_t pi;

        memset(&pi, 0, sizeof(pi));
        strncpy(pi.pc_clname, name, PC_CLNMSZ - 1);
        if (priocntl(P_PID, 0, PC_GETCID, &pi) < 0) {
                fprintf(stderr, "%s: unknown class: %s\n", progname, name);
                exit(2);
        }
        return pi.pc_cid;
}

static idtype_t
id_type(const char *name)
{
        static const struct {
                const char *name;
                idtype_t type;
        } types[] = {
                { "pid", P_PID }, { "ppid", P_PPID }, { "pgid", P_PGID },
                { "sid", P_SID }, { "class", P_CID }, { "uid", P_UID },
                { "gid", P_GID }, { "all", P_ALL },
        };

        for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
                if (strcmp(name, types[i].name) == 0)
                        return types[i].type;
        fprintf(stderr, "%s: unknown id type: %s\n", progname, name);
        exit(2);
}

static void
list(void)
{
        pcinfo_t pi;
        long n;

        memset(&pi, 0, sizeof(pi));
        pi.pc_cid = 0;
        if ((n = priocntl(P_PID, 0, PC_GETCLINFO, &pi)) < 0)
                fail("PC_GETCLINFO");
        printf("CONFIGURED CLASSES\n==================\n\n");
        for (id_t cid = 0; cid < n; cid++) {
                memset(&pi, 0, sizeof(pi));
                pi.pc_cid = cid;
                if (priocntl(P_PID, 0, PC_GETCLINFO, &pi) < 0)
                        fail("PC_GETCLINFO");
                if (strcmp(pi.pc_clname, "TS") == 0) {
                        tsinfo_t ti;

                        memcpy(&ti, pi.pc_clinfo, sizeof(ti));
                        printf("TS (Time Sharing)\n"
                            "\tConfigured TS User Priority Range: "
                            "-%d through %d\n", ti.ts_maxupri, ti.ts_maxupri);
                } else if (strcmp(pi.pc_clname, "RT") == 0) {
                        rtinfo_t ri;

                        memcpy(&ri, pi.pc_clinfo, sizeof(ri));
                        printf("RT (Real Time)\n"
                            "\tMaximum Configured RT Priority: %d\n",
                            ri.rt_maxpri);
                } else {
                        printf("%s (System Class)\n", pi.pc_clname);
                }
        }
}

/* --- -d --- */

/* Whether process ps is one (type, id) names. */
static int
matches(const struct prpsinfo *ps, idtype_t type, long id, id_t tscid,
    id_t rtcid)
{
        switch (type) {
        case P_PID:
                return ps->pr_pid == id;
        case P_PPID:
                return ps->pr_ppid == id;
        case P_PGID:
                return ps->pr_pgrp == id;
        case P_SID:
                return ps->pr_sid == id;
        case P_UID:
                return (long)ps->pr_euid == id;
        case P_GID:
                return (long)ps->pr_egid == id;
        case P_CID:
                return id == (strcmp(ps->pr_clname, "TS") == 0 ? tscid :
                    rtcid);
        case P_ALL:
                return 1;
        default:
                return 0;
        }
}

struct shown {
        pid_t   pid;
        pcparms_t pc;
};

static int
by_pid(const void *a, const void *b)
{
        const struct shown *x = a, *y = b;

        return x->pid < y->pid ? -1 : x->pid > y->pid;
}

static void
display(idtype_t type, long *ids, int nids)
{
        struct shown *found = NULL;
        size_t nfound = 0, cap = 0;
        id_t tscid = class_id("TS"), rtcid = class_id("RT");
        DIR *dir;
        struct dirent *de;

        if ((dir = opendir(PINFO)) == NULL)
                fail(PINFO);
        while ((de = readdir(dir)) != NULL) {
                char path[sizeof(PINFO) + 1 + sizeof(de->d_name)];
                struct prpsinfo ps;
                pcparms_t pc;
                int fd, hit = 0;

                if (de->d_name[0] < '0' || de->d_name[0] > '9')
                        continue;
                snprintf(path, sizeof(path), PINFO "/%s", de->d_name);
                if ((fd = open(path, O_RDONLY)) < 0)
                        continue;
                if (ioctl(fd, PIOCPSINFO, &ps) != 0 || ps.pr_zomb) {
                        close(fd);
                        continue;
                }
                close(fd);
                for (int i = 0; i < nids && !hit; i++)
                        hit = matches(&ps, type, ids[i], tscid, rtcid);
                if (!hit)
                        continue;
                pc.pc_cid = PC_CLNULL;
                if (priocntl(P_PID, ps.pr_pid, PC_GETPARMS, &pc) < 0)
                        continue;
                if (nfound == cap) {
                        cap = cap ? 2 * cap : 64;
                        if ((found = realloc(found, cap * sizeof(*found))) ==
                            NULL)
                                fail("memory");
                }
                found[nfound].pid = ps.pr_pid;
                found[nfound].pc = pc;
                nfound++;
        }
        closedir(dir);
        qsort(found, nfound, sizeof(*found), by_pid);
        for (int pass = 0; pass < 2; pass++) {
                id_t cid = pass == 0 ? tscid : rtcid;
                int any = 0;

                for (size_t i = 0; i < nfound; i++) {
                        if (found[i].pc.pc_cid != cid)
                                continue;
                        if (!any) {
                                if (cid == tscid)
                                        printf("TIME SHARING PROCESSES:\n"
                                            "    PID    TSUPRILIM    "
                                            "TSUPRI\n");
                                else
                                        printf("REAL TIME PROCESSES:\n"
                                            "    PID    RTPRI       "
                                            "TQNTM\n");
                                any = 1;
                        }
                        if (cid == tscid) {
                                tsparms_t tp;

                                memcpy(&tp, found[i].pc.pc_clparms,
                                    sizeof(tp));
                                printf("%7d    %6d       %6d\n",
                                    (int)found[i].pid, tp.ts_uprilim,
                                    tp.ts_upri);
                        } else {
                                rtparms_t rp;

                                memcpy(&rp, found[i].pc.pc_clparms,
                                    sizeof(rp));
                                if (rp.rt_tqnsecs == RT_TQINF)
                                        printf("%7d    %5d    %12s\n",
                                            (int)found[i].pid, rp.rt_pri,
                                            "RT_TQINF");
                                else
                                        printf("%7d    %5d    %12ld\n",
                                            (int)found[i].pid, rp.rt_pri,
                                            (long)rp.rt_tqsecs * 1000 +
                                            rp.rt_tqnsecs / 1000000);
                        }
                }
        }
        free(found);
        if (nfound == 0) {
                fprintf(stderr, "%s: no processes matched\n", progname);
                exit(1);
        }
}

/* --- -s and -e --- */

struct classopts {
        const char *class;
        const char *m, *p, *t, *r;
};

/* The parameters to set, from the class and its options. */
static void
parms(const struct classopts *co, pcparms_t *pc)
{
        const char *class = co->class;

        memset(pc, 0, sizeof(*pc));
        if (class == NULL) {
                /* No class: the caller's own, with the options given. */
                pc->pc_cid = PC_CLNULL;
                if (priocntl(P_PID, P_MYID, PC_GETPARMS, pc) < 0)
                        fail("PC_GETPARMS");
                class = pc->pc_cid == class_id("RT") ? "RT" : "TS";
        }
        pc->pc_cid = class_id(class);
        if (strcmp(class, "TS") == 0) {
                tsparms_t tp = { TS_NOCHANGE, TS_NOCHANGE };

                if (co->t != NULL || co->r != NULL) {
                        fprintf(stderr, "%s: -t and -r are for RT\n",
                            progname);
                        exit(2);
                }
                if (co->m != NULL)
                        tp.ts_uprilim = (pri_t)number(co->m, "uprilim");
                if (co->p != NULL)
                        tp.ts_upri = (pri_t)number(co->p, "upri");
                memcpy(pc->pc_clparms, &tp, sizeof(tp));
        } else if (strcmp(class, "RT") == 0) {
                rtparms_t rp;
                long res = co->r != NULL ? number(co->r, "resolution") : 1000;

                if (co->m != NULL) {
                        fprintf(stderr, "%s: -m is for TS\n", progname);
                        exit(2);
                }
                if (res <= 0 || res > 1000000000) {
                        fprintf(stderr, "%s: bad resolution\n", progname);
                        exit(2);
                }
                rp.rt_pri = co->p != NULL ? (pri_t)number(co->p, "priority") :
                    co->class != NULL ? 0 : RT_NOCHANGE;
                rp.rt_tqsecs = 0;
                if (co->t == NULL) {
                        rp.rt_tqnsecs = co->class != NULL ? RT_TQDEF :
                            RT_NOCHANGE;
                } else if (strcmp(co->t, "inf") == 0) {
                        rp.rt_tqnsecs = RT_TQINF;
                } else {
                        long q = number(co->t, "quantum");
                        long long ns = (long long)q * 1000000000LL / res;

                        if (q <= 0) {
                                fprintf(stderr, "%s: bad quantum\n",
                                    progname);
                                exit(2);
                        }
                        rp.rt_tqsecs = (unsigned int)(ns / 1000000000LL);
                        rp.rt_tqnsecs = (int)(ns % 1000000000LL);
                }
                memcpy(pc->pc_clparms, &rp, sizeof(rp));
        } else {
                fprintf(stderr, "%s: class %s cannot be set\n", progname,
                    class);
                exit(2);
        }
}

int
main(int argc, char **argv)
{
        struct classopts co = { NULL, NULL, NULL, NULL, NULL };
        idtype_t type = P_PID;
        int mode = 0, c, nids, status = 0;
        long *ids, self = P_MYID;
        pcparms_t pc;

        while ((c = getopt(argc, argv, "+ldsec:i:m:p:t:r:")) != -1) {
                switch (c) {
                case 'l':
                case 'd':
                case 's':
                case 'e':
                        if (mode != 0 && mode != c)
                                usage();
                        mode = c;
                        break;
                case 'c':
                        co.class = optarg;
                        break;
                case 'i':
                        type = id_type(optarg);
                        break;
                case 'm':
                        co.m = optarg;
                        break;
                case 'p':
                        co.p = optarg;
                        break;
                case 't':
                        co.t = optarg;
                        break;
                case 'r':
                        co.r = optarg;
                        break;
                default:
                        usage();
                }
        }
        argc -= optind;
        argv += optind;
        if (mode == 'l') {
                if (argc != 0)
                        usage();
                list();
                return 0;
        }
        if (mode == 'e') {
                if (argc == 0)
                        usage();
                parms(&co, &pc);
                if (priocntl(P_PID, P_MYID, PC_SETPARMS, &pc) < 0)
                        fail("PC_SETPARMS");
                execvp(argv[0], argv);
                fprintf(stderr, "%s: %s: %s\n", progname, argv[0],
                    strerror(errno));
                return errno == ENOENT ? 127 : 126;
        }
        if (mode != 'd' && mode != 's')
                usage();

        /* The ids: those given, or our own; a class by its name. */
        nids = argc;
        if ((ids = calloc(nids > 0 ? nids : 1, sizeof(*ids))) == NULL)
                fail("memory");
        for (int i = 0; i < argc; i++)
                ids[i] = type == P_CID ? class_id(argv[i]) :
                    number(argv[i], "id");
        if (nids == 0 && type != P_ALL) {
                switch (type) {
                case P_PID:
                        self = getpid();
                        break;
                case P_PPID:
                        self = getppid();
                        break;
                case P_PGID:
                        self = getpgrp();
                        break;
                case P_SID:
                        self = getsid(0);
                        break;
                case P_UID:
                        self = geteuid();
                        break;
                case P_GID:
                        self = getegid();
                        break;
                default:
                        usage();
                }
                ids[0] = self;
                nids = 1;
        }
        if (type == P_ALL) {
                ids[0] = 0;
                nids = 1;
        }

        if (mode == 'd') {
                display(type, ids, nids);
                return 0;
        }
        parms(&co, &pc);
        for (int i = 0; i < nids; i++) {
                if (priocntl(type, (id_t)ids[i], PC_SETPARMS, &pc) < 0) {
                        fprintf(stderr, "%s: %ld: %s\n", progname, ids[i],
                            strerror(errno));
                        status = 1;
                }
        }
        return status;
}

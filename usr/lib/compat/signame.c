/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-16
 * SPDX-License-Identifier: MIT
 */

/*
 * sys_signame[]: each signal's name without "SIG", by number, as BSD
 * has it, for the imported programs that print them (xargs). The
 * numbers are Belka's (System V's), from <signal.h>; a number with no
 * signal has no name (NULL).
 */

#include <signal.h>
#include <stddef.h>
#include <strings.h>

#define S(name) [SIG##name] = #name

const char *const sys_signame[NSIG] = {
        [0] = "Signal 0",
        S(HUP), S(INT), S(QUIT), S(ILL), S(TRAP), S(ABRT),
#ifdef SIGEMT
        S(EMT),
#endif
        S(FPE), S(KILL), S(BUS), S(SEGV), S(SYS), S(PIPE), S(ALRM),
        S(TERM), S(USR1), S(USR2), S(CHLD),
#ifdef SIGPWR
        S(PWR),
#endif
        S(WINCH), S(URG), S(IO), S(STOP), S(TSTP), S(CONT), S(TTIN),
        S(TTOU), S(VTALRM), S(PROF), S(XCPU), S(XFSZ),
};

/* NetBSD's <signal.h> lookups, over the table above. */
const char *
signalname(int sig)
{
        if (sig <= 0 || sig >= NSIG)
                return NULL;
        return sys_signame[sig];
}

/* A name, with or without "SIG", in either case; 0 if none. */
int
signalnumber(const char *name)
{
        if (strncasecmp(name, "SIG", 3) == 0)
                name += 3;
        for (int sig = 1; sig < NSIG; sig++)
                if (sys_signame[sig] != NULL &&
                    strcasecmp(sys_signame[sig], name) == 0)
                        return sig;
        return 0;
}

/* The next signal with a name after sig (the first after 0); 0 at the end. */
int
signalnext(int sig)
{
        if (sig < 0)
                return -1;
        for (sig++; sig < NSIG; sig++)
                if (sys_signame[sig] != NULL)
                        return sig;
        return 0;
}

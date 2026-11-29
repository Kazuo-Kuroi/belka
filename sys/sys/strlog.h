/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * The STREAMS log driver's interface, as System V has it: a message is
 * a log_ctl in its control part and the text in its data part, written
 * with putmsg to /dev/log (or to /dev/conslog, which makes it a
 * console message) and read with getmsg by the logger that registered
 * for its kind with an I_STR ioctl: I_CONSLOG for console messages
 * (syslogd), I_ERRLOG for errors, I_TRCLOG for traces, chosen by a
 * list of trace_ids. The kernel logs with strlog().
 */

#ifndef _SYS_STRLOG_H_
#define _SYS_STRLOG_H_

#include <stdint.h>

#define LOGCTL          ('L' << 8)
#define I_TRCLOG        (LOGCTL | 1)
#define I_ERRLOG        (LOGCTL | 2)
#define I_CONSLOG       (LOGCTL | 3)

struct log_ctl {
        int16_t         mid;            /* the module's id */
        int16_t         sid;            /* its sub-id (a minor) */
        char            level;          /* for tracing */
        int16_t         flags;          /* SL_* */
        int64_t         ltime;          /* clock ticks since boot */
        int64_t         ttime;          /* seconds since the Epoch */
        int32_t         seq_no;         /* of its kind */
        int32_t         pri;            /* syslog's facility | level */
};

/* Its kinds (flags), and how grave it is. */
#define SL_FATAL        0x01
#define SL_NOTIFY       0x02
#define SL_ERROR        0x04            /* to the error logger */
#define SL_TRACE        0x08            /* to the trace logger */
#define SL_CONSOLE      0x10            /* to the console logger */
#define SL_WARN         0x20
#define SL_NOTE         0x40

/* I_TRCLOG's: the traces wanted; -1 in a field matches any. */
struct trace_ids {
        int16_t         ti_mid;
        int16_t         ti_sid;
        char            ti_level;
};

#define LOGMSGSZ        1024            /* the longest text */

#ifdef _KERNEL
#include <sys/compiler.h>

int strlog(short, short, char, unsigned short, const char *, ...)
    __printflike(5, 6);
#endif

#endif /* _SYS_STRLOG_H_ */

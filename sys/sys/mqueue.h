/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * POSIX message queues, kept by the kernel (kern/sys_mqueue.c). A queue
 * descriptor is a file descriptor, so poll and epoll wait on queues.
 * libc's mq_* calls are thin over the calls below; it turns absolute
 * timeouts into relative ones and struct sigevent into mq_notify's
 * arguments.
 *
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_MQUEUE_H_
#define _SYS_MQUEUE_H_

/* As libc's <mqueue.h> has it. */
struct mq_attr {
        long            mq_flags;       /* O_NONBLOCK, of the descriptor */
        long            mq_maxmsg;
        long            mq_msgsize;
        long            mq_curmsgs;
        long            __pad[4];
};

#define MQ_PRIO_MAX     32
#define MQ_NAME_MAX     255             /* a name, after its leading '/' */
#define MQ_DEF_MAXMSG   10              /* when mq_open is given no attr */
#define MQ_DEF_MSGSIZE  8192
#define MQ_MAX_MAXMSG   256
#define MQ_MAX_MSGSIZE  65536
#define MQ_MAX_QUEUES   256             /* named at once */

/* mq_notify(fd, how, signo, value)'s how. */
#define MQN_REMOVE      0               /* the caller's registration */
#define MQN_NONE        1               /* register, but send nothing */
#define MQN_SIGNAL      2               /* register to be sent signo */

#ifdef _KERNEL
void mqueue_init(void);
#endif

/*
 * The calls (sys/syscall.h):
 *   mq_open(name, oflag, mode, attr)            a descriptor
 *   mq_unlink(name)
 *   mq_timedsend(fd, msg, len, prio, rel)       rel: NULL, or a timespec
 *   mq_timedreceive(fd, msg, len, prio, rel)    the message's length
 *   mq_notify(fd, how, signo, value)
 *   mq_getsetattr(fd, new, old)                 either may be NULL
 */

#endif /* _SYS_MQUEUE_H_ */

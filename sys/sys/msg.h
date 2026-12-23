/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V message queues: messages of a type (a positive long) and
 * some bytes, sent (msgsnd) and received (msgrcv) the oldest first, of
 * any type, of one type, or of the lowest type up to one.
 */

#ifndef _SYS_MSG_H_
#define _SYS_MSG_H_

#include <sys/ipc.h>

typedef unsigned long   msgqnum_t;
typedef unsigned long   msglen_t;

struct msqid_ds {
        struct ipc_perm msg_perm;
        msgqnum_t       msg_qnum;       /* messages queued */
        msglen_t        msg_qbytes;     /* the most bytes it may hold */
        msglen_t        msg_cbytes;     /* bytes queued */
        pid_t           msg_lspid;      /* the last to send */
        pid_t           msg_lrpid;      /* the last to receive */
        time_t          msg_stime;
        time_t          msg_rtime;
        time_t          msg_ctime;      /* the last change by msgctl */
        int64_t         msg_pad[4];
};

#define MSG_NOERROR     0010000         /* msgrcv: cut a long message short */

/* msgsys's operations (System V's). */
#define MSGGET          0
#define MSGCTL          1
#define MSGRCV          2
#define MSGSND          3
#define MSGIDS          4               /* Belka: the ids, for ipcs */

#endif /* !_SYS_MSG_H_ */

/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The ports protocol: what audiod(8) and its clients say on its socket,
 * and the ring a port shares. Clients use libaport, not this.
 *
 * The transport is a local stream socket, AP_SOCKET, open to all;
 * recording is for root and the group AP_GROUP only (EACCES). Each
 * message is a header and a body of h_len bytes (at most AP_MAXBODY). A
 * request carries a sequence number, which its reply echoes with an
 * error (0, or an errno value) and a body if 0. Events (AP_EV_*) have
 * sequence 0 and come between replies. A port's ring comes as a
 * descriptor (SCM_RIGHTS) riding with AP_OPEN's reply.
 *
 * A connection first says AP_HELLO. Then it may open one port (AP_OPEN
 * to play, AP_OPENREC to record) and drive it, and ask about and set
 * the devices (AP_DEVICES, AP_SETDEVICE, AP_DEVVOL).
 *
 * A port: the client's frames, in its format, into a ring the client
 * and the server share (struct ap_ring, then the frames from
 * r_dataoff). The client writes frames at r_write % r_frames and then
 * advances r_write; the server takes them at r_read % r_frames and
 * advances r_read. Both are counts of frames since the open, and only
 * their owner writes each. Between them are the frames filled; the rest
 * of the ring, r_frames - (r_write - r_read), is fillable. While the
 * port plays, the server sends AP_EV_WAKE when the fillable frames
 * reach r_fillpoint, and then not again until the client has written.
 *
 * A port is stopped at its open: the server takes nothing. AP_START
 * starts it; from then on, the server takes the frames as they are to
 * be played, and when there are too few it plays silence for the rest
 * and counts them (r_dropped, AP_EV_DROPOUT): a dropout. The stream
 * goes on; the frames written later play later. AP_DRAIN plays what is
 * there and then stops the port (AP_EV_DRAINED), with no dropout.
 * AP_STOP stops it where it is, keeping the frames; AP_FLUSH, stopped,
 * drops them (r_read becomes r_write).
 *
 * A recording port: the same ring, the other way. The server writes
 * frames at r_read % r_frames and advances r_read; the client reads at
 * r_write % r_frames and advances r_write. Between them are the frames
 * recorded and not yet read. While it records, the server sends
 * AP_EV_WAKE when they reach r_fillpoint, and then not again until the
 * client has read. When the ring is full, frames are lost and counted
 * (r_dropped, AP_EV_DROPOUT): an overrun. AP_START and AP_STOP start
 * and stop it; AP_DRAIN and AP_FLUSH are EINVAL (a client drops frames
 * by reading past them). Frame r_tframe was heard at r_ttime.
 *
 * Timing: frame r_tframe of the stream is (or was) heard at r_ttime
 * (CLOCK_MONOTONIC, nanoseconds), as the server last knew. It updates
 * the pair under r_seq, odd while it writes: read r_seq, the pair, and
 * r_seq again; if they differ or are odd, read again.
 *
 * The server never trusts the ring: it checks r_write against r_read
 * and r_frames each time, and copies the frames out before it uses
 * them. A client that spoils its ring spoils only its own stream.
 */

#ifndef _APORT_PROTO_H_
#define _APORT_PROTO_H_

#include <stdint.h>

#define AP_VERSION      1
#define AP_SOCKET       "/var/run/audiod.sock"
#define AP_GROUP        "audio"         /* who may record */

#define AP_NAMELEN      32
#define AP_MAXDEVICES   8
#define AP_MINFRAMES    256             /* a ring's frames */
#define AP_MAXFRAMES    65536

/* h_type */
#define AP_HELLO        1       /* ap_hello: ap_hello */
#define AP_OPEN         2       /* ap_open: ap_opened, and the ring's fd */
#define AP_START        3       /* -: - */
#define AP_STOP         4       /* -: - */
#define AP_DRAIN        5       /* -: -, then AP_EV_DRAINED */
#define AP_FLUSH        6       /* -: - (stopped only) */
#define AP_SETVOL       7       /* ap_volume: - */
#define AP_DEVICES      8       /* -: ap_devices */
#define AP_SETDEVICE    9       /* ap_unit: - */
#define AP_DEVVOL       10      /* ap_devvol: - */
#define AP_OPENREC      11      /* ap_open: ap_opened, and the ring's fd */
#define AP_EV_WAKE      0x100   /* - */
#define AP_EV_DROPOUT   0x101   /* ap_dropout */
#define AP_EV_DRAINED   0x102   /* - */

struct ap_hdr {
        uint32_t        h_type;
        uint32_t        h_len;          /* bytes of body that follow */
        uint32_t        h_seq;          /* 0: an event */
        int32_t         h_error;        /* a reply's: 0 or errno */
};

struct ap_hello {
        uint32_t        version;        /* AP_VERSION */
        uint32_t        pad;
};

/* Encodings: little-endian, channels interleaved. */
#define AP_S16          1               /* 16-bit signed */
#define AP_S32          2               /* 32-bit signed */
#define AP_F32          3               /* float, -1 to 1 */

struct ap_format {
        uint32_t        encoding;       /* AP_S16, ... */
        uint32_t        rate;           /* 44100 or 48000 */
        uint32_t        channels;       /* 1 or 2 */
};

struct ap_open {
        struct ap_format format;
        uint32_t        frames;         /* the ring's, AP_MINFRAMES to MAX */
        uint32_t        fillpoint;      /* frames; 0: half the ring */
};

struct ap_opened {
        uint32_t        frames;
        uint32_t        framebytes;
        uint64_t        size;           /* bytes to map */
};

/* A level in hundredths of a dB, at most 0, and mute. */
struct ap_volume {
        int32_t         level;
        int32_t         mute;
};

struct ap_unit {
        uint32_t        unit;
};

struct ap_devvol {
        uint32_t        unit;
        struct ap_volume volume;
};

#define AP_DEV_CURRENT  0x1             /* the one playing (or recording) */
#define AP_DEV_HWVOL    0x2             /* its level is the hardware's */
#define AP_DEV_BUSY     0x4             /* another has it open */
#define AP_DEV_CAPTURE  0x8             /* it records */

struct ap_device {
        uint32_t        unit;           /* /dev/audio/N */
        uint32_t        flags;
        char            name[AP_NAMELEN];
        int32_t         volmin, volmax, volstep;
        struct ap_volume volume;
};

struct ap_devices {
        uint32_t        n;
        uint32_t        pad;
        struct ap_device dev[AP_MAXDEVICES];
};

struct ap_dropout {
        uint64_t        total;          /* frames of silence so far */
        uint64_t        frame;          /* the stream's, where it began */
        int64_t         time;           /* when it was heard */
};

#define AP_MAXBODY      (sizeof(struct ap_devices))

#define AP_RING_MAGIC   0x41505254      /* "APRT" */

struct ap_ring {
        uint32_t        r_magic;
        uint32_t        r_version;
        uint32_t        r_frames;
        uint32_t        r_framebytes;
        uint32_t        r_dataoff;      /* bytes from the start */
        uint32_t        r_pad0;
        uint64_t        r_pad1;
        /* The client's. */
        uint64_t        r_write;
        uint32_t        r_fillpoint;
        uint32_t        r_pad2;
        uint64_t        r_pad3[2];
        /* The server's, a cache line of their own. */
        uint64_t        r_read;
        uint64_t        r_dropped;
        uint32_t        r_seq;
        uint32_t        r_pad4;
        uint64_t        r_tframe;
        int64_t         r_ttime;
        uint64_t        r_pad5[3];
};

/* --- Messages, for both sides (ap_msg.c). --- */

/*
 * One message: the header, body and, if fd >= 0, a descriptor with it.
 * With MSG_DONTWAIT in flags, a message that goes only in part fails
 * EAGAIN, and the stream is not to be used again. 0, or -1 with errno.
 */
int ap_send(int s, uint32_t type, uint32_t seq, int32_t error,
    const void *body, size_t len, int fd, int flags);

/*
 * The next message: its header, its body into buf (at most max bytes;
 * EMSGSIZE if longer), and any descriptor with it into *fd (else -1).
 * 0, or -1 with errno (0 when the peer has closed).
 */
int ap_recv(int s, struct ap_hdr *h, void *buf, size_t max, int *fd);

#endif /* _APORT_PROTO_H_ */

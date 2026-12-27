/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-24
 * SPDX-License-Identifier: MIT
 */

/*
 * The Ethernet DLPI provider every Ethernet driver shares (net/dlether.c):
 * DLPI version 2, style 1, connectionless, one stream per open, each
 * bound to an Ethernet type. A driver fills in a struct dlether with its
 * name, station address and transmit routine, registers it, and hands
 * each frame it receives to dlether_input().
 */

#ifndef _SYS_DLETHER_H_
#define _SYS_DLETHER_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/synch.h>

#define ETHER_ADDRLEN   6
#define ETHER_HDRLEN    14
#define ETHER_MTU       1500
#define ETHER_MINFRAME  60              /* without the frame check sequence */
#define ETHER_MAXFRAME  (ETHER_HDRLEN + ETHER_MTU)

struct dlether_stream;
struct msgb;

struct dlether {
        /* Set by the driver before dlether_register(). */
        char            de_name[16];    /* /dev/<name> and the IP name */
        uint8_t         de_addr[ETHER_ADDRLEN];
        /*
         * Send one frame, len bytes (header and data, padded to
         * ETHER_MINFRAME), from any context but an interrupt; it may not
         * wait. 0 if queued, else the frame is dropped.
         */
        int             (*de_output)(struct dlether *, const uint8_t *,
                            size_t);
        /*
         * Optional output from a header and M_DATA chain. The length
         * includes padding to ETHER_MINFRAME. The driver may take the
         * chain on success by clearing the caller's pointer to it.
         * The caller owns the header, which is valid only during the
         * call. The queue and wait rules are those of de_output.
         */
        int             (*de_output_msg)(struct dlether *, const uint8_t *,
                            struct msgb **, size_t);
        /*
         * Optional: take every frame (on) or only the station's and
         * group ones (off), as the first stream turns DL_PROMISC_PHYS on
         * or the last turns it off; from a stream's put or
         * close procedure, with de_lock held, so it may not wait.
         */
        void            (*de_promisc)(struct dlether *, int);
        /*
         * Optional: the group addresses the device is to take (n of them
         * in list), or every group (all), as streams enable and disable
         * them; with de_lock held, so it may not wait. Without it the
         * device must take every group frame (the provider filters).
         */
        void            (*de_multi)(struct dlether *,
                            const uint8_t (*)[ETHER_ADDRLEN], int, int);
        /*
         * Optional: the DL_OFFLOAD_* the driver does with de_output_msg
         * (a datagram's first block says what it wants, b_offload), and
         * the largest datagram it cuts for TSO. 0 for none.
         */
        uint32_t        de_offload;
        uint32_t        de_tso_max;
        void            *de_softc;      /* the driver's */
        void            *de_strdev;     /* its device, registered */
        int             de_gone;        /* unregistered (de_lock) */

        /* The provider's. */
        struct mutex    de_lock;        /* the streams and their state */
        struct dlether_stream *de_streams;
        int             de_nphys;       /* streams with DL_PROMISC_PHYS */
        volatile int    de_lro_ok;      /* every IP stream takes merged ones */
        volatile uint64_t de_ipackets;
        volatile uint64_t de_opackets;
        volatile uint64_t de_drops;
};

/* /dev/<de_name> as unit of major; 0, or -1 if there is no room. */
int dlether_register(struct dlether *, unsigned int major, unsigned int unit);

/* Copy the validated frame and zero its padding in the transmit buffer. */
void dlether_copy_frame(uint8_t *, const uint8_t *, const struct msgb *,
    size_t);

/*
 * A received frame (no frame check sequence), to the streams that want
 * it, from a thread that may take a mutex; it is copied.
 */
void dlether_input(struct dlether *, const uint8_t *, size_t);

/*
 * The same for a frame in n pieces (the first holding at least the
 * Ethernet header), len bytes in all, whose datagram carries offload
 * (MSGO_CKVALID, MSGO_CKPART, MSGO_TSO with mss) up to IP.
 */
struct dlether_seg {
        const uint8_t   *dg_buf;
        size_t          dg_len;
};
void dlether_inputv(struct dlether *, const struct dlether_seg *, int,
    size_t, unsigned int, unsigned int);

/*
 * Receive coalescing, for a driver whose device does not merge TCP
 * segments itself; checksums the device did not check are checked here
 * for the segments that may merge (one it left partial, MSGO_CKPART, as
 * a virtual device does for its host's own frames, is taken as good, as
 * TCP takes it). The driver gives each frame of a
 * batch to dlether_lro_input(); back-to-back segments of one TCP flow
 * go up as one datagram of up to 64 KB (MSGO_TSO, as a device that
 * merges them would send), anything else as it came. A frame stays
 * the driver's, unchanged but for its headers, until the next
 * dlether_lro_flush(), which the driver calls at the end of the batch.
 * One per device, used by one thread at a time. Frames merge only while
 * every stream that would get them has asked what the driver offloads
 * (DL_OFFLOAD_REQ, as IP does): a raw one sees frames as they came.
 */
#define DLETHER_LRO_SEGS        45      /* 1448-byte segments in 64 KB */
struct dlether_lro {
        struct dlether_seg lr_seg[DLETHER_LRO_SEGS];
        int             lr_n;           /* frames held; 0: none */
        size_t          lr_len;         /* bytes, headers included */
        uint8_t         *lr_frame;      /* the first, whose headers go up */
        size_t          lr_hlen;        /* its Ethernet, IP, TCP headers */
        size_t          lr_iphl;        /* IP header (20, or 40) */
        unsigned int    lr_mss;         /* the first's data bytes */
        unsigned int    lr_off;         /* the first's MSGO_*, if alone */
        uint32_t        lr_next;        /* the next sequence number */
        const uint8_t   *lr_last;       /* the last frame merged */
        /* Where datagrams go: NULL for dlether_inputv (the self-test's). */
        void            (*lr_deliver)(struct dlether *,
                            const struct dlether_seg *, int, size_t,
                            unsigned int, unsigned int);
};
void dlether_lro_input(struct dlether *, struct dlether_lro *, uint8_t *,
    size_t, unsigned int);
void dlether_lro_flush(struct dlether *, struct dlether_lro *);

/* Take the device away (detaching): 0, or EBUSY while a stream is open. */
int dlether_unregister(struct dlether *);

#endif /* _SYS_DLETHER_H_ */

/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * libdisplay: the display protocol, which Belka's user-mode display
 * drivers serve (skld first), and a client's side of it. A display
 * server (Ukiyoe) is the client: it finds the outputs and their modes,
 * sets one, has the driver make scanout buffers, which it maps and
 * draws into, and presents them; the driver flips at the vertical
 * blank and says when each is shown.
 *
 * The transport is a local stream socket (DSP_SOCKET, or as the display
 * manager that starts the driver says). Each message is a header and a
 * body of h_len bytes. A request carries a sequence number, which its
 * reply echoes with an error (0, or an errno value) and a body if 0.
 * Events (DSP_EV_*) have sequence 0 and come between replies. A buffer
 * comes as a descriptor (SCM_RIGHTS) riding with its reply's header.
 *
 * One client drives the display at a time: another's DSP_HELLO is
 * answered EBUSY. When the client goes, the driver shows the console
 * again and frees the client's buffers.
 *
 * Buffers: the size of the mode (no scaling), 32 bits a pixel,
 * DSP_FMT_XRGB8888 (blue in the low byte), rows pitch bytes apart.
 * They are the GPU's own memory, mapped by the client from offset 0
 * (MAP_SHARED), cached: the driver writes back the cache lines of the
 * damage a present names before the GPU reads them, so drawing outside
 * the damage may not be seen. A buffer presented is the GPU's until the
 * next one presented has been shown (DSP_EV_PRESENTED); drawing into it
 * meanwhile may tear.
 *
 * The cursor: 64x64 pixels, 8:8:8:8 ARGB, not premultiplied, over
 * everything; its image, hot spot and position the client's.
 */

#ifndef _DISPLAY_H_
#define _DISPLAY_H_

#include <stddef.h>
#include <stdint.h>

#define DSP_VERSION     1
#define DSP_SOCKET      "/var/run/display"
/*
 * A session's display server is handed the display manager's own
 * connection, a descriptor this variable names (ukdm(8)); the driver
 * takes one client at a time, and its socket is root's alone.
 */
#define DSP_FD_ENV      "DSP_FD"

#define DSP_NAMELEN     32
#define DSP_MAXMODES    64      /* an output's, at most */
#define DSP_MAXOUTPUTS  4
#define DSP_MAXRECTS    64      /* damage in one present */
#define DSP_MAXBUFFERS  2
#define DSP_CURSOR_SIZE 64
#define DSP_MAXBODY     (sizeof(struct dsp_cursor_image))

/* h_type */
#define DSP_HELLO               1       /* dsp_hello: dsp_hello */
#define DSP_OUTPUTS             2       /* -: u32 n, n dsp_output + modes */
#define DSP_SETMODE             3       /* dsp_setmode: dsp_size */
#define DSP_CREATE              4       /* dsp_create: dsp_buffer, a fd */
#define DSP_DESTROY             5       /* dsp_id: - */
#define DSP_PRESENT             6       /* dsp_present + rects: - */
#define DSP_CURSOR_IMAGE        7       /* dsp_cursor_image: - */
#define DSP_CURSOR_MOVE         8       /* dsp_cursor_move: - */
#define DSP_STATE               9       /* -: dsp_state */
#define DSP_EV_PRESENTED        0x100   /* dsp_presented */

struct dsp_hdr {
        uint32_t        h_type;
        uint32_t        h_len;          /* bytes of body that follow */
        uint32_t        h_seq;          /* 0: an event */
        int32_t         h_error;        /* a reply's: 0 or errno */
};

struct dsp_hello {
        uint32_t        version;        /* DSP_VERSION */
        uint32_t        noutputs;       /* the reply's */
        char            driver[16];     /* the reply's: "skld" */
};

#define DSP_MODE_PREFERRED      0x1     /* the monitor's */
#define DSP_MODE_CURRENT        0x2

struct dsp_mode {
        uint32_t        width, height;
        uint32_t        mhz;            /* refresh, in mHz */
        uint32_t        khz;            /* pixel clock */
        uint32_t        flags;
};

struct dsp_output {
        uint32_t        id;
        uint32_t        connected;
        uint32_t        mmwidth, mmheight;      /* 0 if not known */
        uint32_t        nmodes;         /* dsp_modes that follow */
        uint32_t        flags;
        char            name[DSP_NAMELEN];      /* "HDMI-B: BenQ RD280U" */
};

struct dsp_setmode {
        uint32_t        output;
        uint32_t        mode;           /* index in its list */
};

struct dsp_size {
        uint32_t        width, height;
};

#define DSP_FMT_XRGB8888        1

struct dsp_create {
        uint32_t        width, height;
        uint32_t        format;
};

struct dsp_buffer {
        uint32_t        id;             /* not 0 */
        uint32_t        pitch;          /* bytes a row */
        uint64_t        size;           /* bytes to map */
};

struct dsp_id {
        uint32_t        id;
};

struct dsp_rect {
        int32_t         x, y;
        uint32_t        w, h;
};

struct dsp_present {
        uint32_t        id;
        uint32_t        nrects;         /* dsp_rects that follow; 0: all */
};

struct dsp_cursor_image {
        int32_t         hotx, hoty;
        uint32_t        pixels[DSP_CURSOR_SIZE * DSP_CURSOR_SIZE];
};

struct dsp_cursor_move {
        int32_t         x, y;           /* the hot spot, on the output */
        uint32_t        visible;
};

struct dsp_state {
        uint32_t        live;           /* the buffer shown; 0: none */
        uint32_t        width, height;
        uint32_t        frame;          /* the output's frame counter */
        int32_t         curx, cury;
        uint32_t        curvisible;
};

struct dsp_presented {
        uint32_t        id;             /* now shown */
        uint32_t        frame;
        uint64_t        usec;           /* CLOCK_MONOTONIC, when seen */
};

/* --- Messages, for both sides (dsp_msg.c). --- */

/*
 * One message: the header, body and, if fd >= 0, a descriptor with it.
 * 0, or -1 with errno.
 */
int dsp_send(int s, uint32_t type, uint32_t seq, int32_t error,
    const void *body, size_t len, int fd);

/*
 * The next message: its header, its body into buf (at most max bytes;
 * EMSGSIZE if longer), and any descriptor with it into *fd (else -1).
 * 0, or -1 with errno (0 when the peer has closed).
 */
int dsp_recv(int s, struct dsp_hdr *h, void *buf, size_t max, int *fd);

/* --- The client (dsp_client.c). --- */

struct dsp;

struct dsp_event {
        uint32_t        type;           /* DSP_EV_* */
        struct dsp_presented presented;
};

/* A buffer made and mapped. */
struct dsp_buf {
        uint32_t        id;
        uint32_t        width, height, pitch;
        size_t          size;
        uint32_t        *pixels;
        int             fd;
};

/*
 * Connected to the driver at path, or NULL. A NULL path is the
 * connection DSP_FD_ENV names if it is set (made close-on-exec), else
 * DSP_SOCKET.
 */
struct dsp *dsp_open(const char *path);
/* The driver on the connection fd, which dsp_close closes; or NULL. */
struct dsp *dsp_open_fd(int fd);
void dsp_close(struct dsp *);
int dsp_fd(const struct dsp *);         /* to poll for events */
const char *dsp_driver(const struct dsp *);

/*
 * The outputs (at most max) and each one's modes (DSP_MAXMODES apart
 * in modes): how many, or -1.
 */
int dsp_outputs(struct dsp *, struct dsp_output *, struct dsp_mode *,
    unsigned int);
int dsp_setmode(struct dsp *, uint32_t, uint32_t, struct dsp_size *);
int dsp_create(struct dsp *, uint32_t, uint32_t, struct dsp_buf *);
int dsp_destroy(struct dsp *, struct dsp_buf *);
int dsp_present(struct dsp *, const struct dsp_buf *,
    const struct dsp_rect *, unsigned int);
int dsp_cursor_image(struct dsp *, const uint32_t *, int, int);
int dsp_cursor_move(struct dsp *, int, int, int);
int dsp_state(struct dsp *, struct dsp_state *);

/*
 * The next event: 1 and it in *ev, 0 if none is waiting and wait is 0,
 * or -1 (the driver gone).
 */
int dsp_event(struct dsp *, struct dsp_event *, int);

#endif /* _DISPLAY_H_ */

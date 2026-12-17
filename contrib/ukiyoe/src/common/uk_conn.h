/* SPDX-License-Identifier: MIT */
/*
 * uk_conn.h - message framing over a transport, shared by client and
 * server: growable buffers, a bounds-checked payload reader, and a
 * connection with input/output queues and file descriptor queues.
 */
#ifndef UKIYOE_UK_CONN_H
#define UKIYOE_UK_CONN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uk_proto.h"

/* ---- Buffer ---------------------------------------------------------------- */

typedef struct uk_buf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    bool     oom; /* sticky: an append failed */
} uk_buf;

void uk_buf_free(uk_buf *b);
void uk_buf_put(uk_buf *b, const void *p, size_t n);
void uk_buf_put_u16(uk_buf *b, uint16_t v);
void uk_buf_put_u32(uk_buf *b, uint32_t v);
void uk_buf_put_i32(uk_buf *b, int32_t v);
/* u32 length, bytes, zero padding to 4. */
void uk_buf_put_string(uk_buf *b, const char *s, size_t n);
/* Drop n bytes from the front. */
void uk_buf_consume(uk_buf *b, size_t n);

/* ---- Payload reader --------------------------------------------------------- */

typedef struct uk_rd {
    const uint8_t *p;
    size_t         len;
    size_t         off;
    bool           err; /* sticky: read past the end or bad string */
} uk_rd;

void     uk_rd_init(uk_rd *r, const uint8_t *p, size_t len);
uint16_t uk_rd_get_u16(uk_rd *r);
uint32_t uk_rd_get_u32(uk_rd *r);
int32_t  uk_rd_get_i32(uk_rd *r);
/* Reads a string of at most max bytes; *s points into the payload and is
 * not NUL terminated. Strings must be valid UTF-8 without NUL. */
void     uk_rd_get_string(uk_rd *r, const char **s, uint32_t *n,
                          uint32_t max);
/* The unread remainder. */
const uint8_t *uk_rd_rest(uk_rd *r, size_t *n);
/* True if everything was read without error. */
bool     uk_rd_done(const uk_rd *r);

/* ---- Connection --------------------------------------------------------------- */

#define UK_CONN_FD_QUEUE 16

typedef struct uk_msg {
    uint32_t       size;
    uint16_t       opcode;
    uint16_t       nfds;
    uint32_t       serial;
    const uint8_t *payload;
    uint32_t       payload_len;
    int            fds[UK_MSG_MAX_FDS];
} uk_msg;

typedef struct uk_conn {
    int      fd;
    uint32_t max_msg; /* largest message accepted from the peer */
    uk_buf   in;
    uk_buf   out;
    int      in_fds[UK_CONN_FD_QUEUE];
    unsigned n_in_fds;
    int      out_fds[UK_CONN_FD_QUEUE];
    unsigned n_out_fds;
} uk_conn;

void uk_conn_init(uk_conn *c, int fd, uint32_t max_msg);
/* Close the socket and any queued descriptors; free buffers. */
void uk_conn_close(uk_conn *c);

/* Read what is available. Returns >0 bytes read, 0 on EOF, -1 on error,
 * -2 if nothing was available (EAGAIN). */
long uk_conn_read(uk_conn *c);
/* Extract the next complete message. Returns 1 and fills m (payload
 * points into the input buffer and fds are moved to m), 0 if incomplete,
 * -1 on a framing violation. Call uk_conn_consume(c, m) when done. */
int  uk_conn_next(uk_conn *c, uk_msg *m);
void uk_conn_consume(uk_conn *c, const uk_msg *m);

/* Start a message in the output queue; returns its offset for
 * uk_conn_end_msg, which patches in the size. */
size_t uk_conn_begin_msg(uk_conn *c, uint16_t opcode, uint32_t serial);
void   uk_conn_end_msg(uk_conn *c, size_t start);
/* Attach descriptors to the message being built (the conn takes a dup). */
bool   uk_conn_attach_fd(uk_conn *c, size_t start, int fd);
/* Send queued output. Returns 1 if everything was sent, 0 if some is left
 * (EAGAIN), -1 on error. */
int    uk_conn_flush(uk_conn *c);

#endif /* UKIYOE_UK_CONN_H */

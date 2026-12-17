/* SPDX-License-Identifier: MIT */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include "uk_conn.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uk_transport.h"
#include "uk_utf8.h"

#define READ_CHUNK 65536u

/* ---- Buffer -------------------------------------------------------------- */

void uk_buf_free(uk_buf *b)
{
    free(b->data);
    memset(b, 0, sizeof *b);
}

static bool reserve(uk_buf *b, size_t extra)
{
    if (b->oom)
        return false;
    if (b->len + extra <= b->cap)
        return true;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra)
        cap *= 2;
    uint8_t *d = realloc(b->data, cap);
    if (!d) {
        b->oom = true;
        return false;
    }
    b->data = d;
    b->cap = cap;
    return true;
}

void uk_buf_put(uk_buf *b, const void *p, size_t n)
{
    if (!n || !reserve(b, n))
        return;
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void uk_buf_put_u16(uk_buf *b, uint16_t v) { uk_buf_put(b, &v, sizeof v); }
void uk_buf_put_u32(uk_buf *b, uint32_t v) { uk_buf_put(b, &v, sizeof v); }
void uk_buf_put_i32(uk_buf *b, int32_t v) { uk_buf_put(b, &v, sizeof v); }

void uk_buf_put_string(uk_buf *b, const char *s, size_t n)
{
    static const uint8_t zero[4] = { 0 };
    uk_buf_put_u32(b, (uint32_t)n);
    uk_buf_put(b, s, n);
    uk_buf_put(b, zero, (4 - (n & 3)) & 3);
}

void uk_buf_consume(uk_buf *b, size_t n)
{
    if (n >= b->len) {
        b->len = 0;
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
}

/* ---- Reader ------------------------------------------------------------------ */

void uk_rd_init(uk_rd *r, const uint8_t *p, size_t len)
{
    r->p = p;
    r->len = len;
    r->off = 0;
    r->err = false;
}

static const uint8_t *take(uk_rd *r, size_t n)
{
    if (r->err || r->len - r->off < n) {
        r->err = true;
        return NULL;
    }
    const uint8_t *p = r->p + r->off;
    r->off += n;
    return p;
}

uint16_t uk_rd_get_u16(uk_rd *r)
{
    uint16_t v = 0;
    const uint8_t *p = take(r, 2);
    if (p)
        memcpy(&v, p, 2);
    return v;
}

uint32_t uk_rd_get_u32(uk_rd *r)
{
    uint32_t v = 0;
    const uint8_t *p = take(r, 4);
    if (p)
        memcpy(&v, p, 4);
    return v;
}

int32_t uk_rd_get_i32(uk_rd *r)
{
    int32_t v = 0;
    const uint8_t *p = take(r, 4);
    if (p)
        memcpy(&v, p, 4);
    return v;
}

void uk_rd_get_string(uk_rd *r, const char **s, uint32_t *n, uint32_t max)
{
    uint32_t len = uk_rd_get_u32(r);
    *s = "";
    *n = 0;
    if (r->err)
        return;
    if (len > max) {
        r->err = true;
        return;
    }
    uint32_t padded = (len + 3u) & ~3u;
    const uint8_t *p = take(r, padded);
    if (!p)
        return;
    for (uint32_t i = len; i < padded; i++)
        if (p[i]) {
            r->err = true;
            return;
        }
    if (!uk_utf8_valid(p, len)) {
        r->err = true;
        return;
    }
    *s = (const char *)p;
    *n = len;
}

const uint8_t *uk_rd_rest(uk_rd *r, size_t *n)
{
    *n = r->err ? 0 : r->len - r->off;
    const uint8_t *p = r->p + r->off;
    if (!r->err)
        r->off = r->len;
    return p;
}

bool uk_rd_done(const uk_rd *r) { return !r->err && r->off == r->len; }

/* ---- Connection ------------------------------------------------------------- */

void uk_conn_init(uk_conn *c, int fd, uint32_t max_msg)
{
    memset(c, 0, sizeof *c);
    c->fd = fd;
    c->max_msg = max_msg;
}

void uk_conn_close(uk_conn *c)
{
    if (c->fd >= 0)
        close(c->fd);
    for (unsigned i = 0; i < c->n_in_fds; i++)
        close(c->in_fds[i]);
    for (unsigned i = 0; i < c->n_out_fds; i++)
        close(c->out_fds[i]);
    uk_buf_free(&c->in);
    uk_buf_free(&c->out);
    c->fd = -1;
    c->n_in_fds = c->n_out_fds = 0;
}

long uk_conn_read(uk_conn *c)
{
    /* Never buffer more than one maximal message plus a chunk. */
    if (c->in.len >= (size_t)c->max_msg + READ_CHUNK)
        return -1;
    if (!reserve(&c->in, READ_CHUNK))
        return -1;
    int fds[UK_CONN_FD_QUEUE];
    unsigned nfds = 0;
    ssize_t n = uk_transport_recv(c->fd, c->in.data + c->in.len, READ_CHUNK,
                                  fds, &nfds,
                                  UK_CONN_FD_QUEUE - c->n_in_fds);
    if (n < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
    for (unsigned i = 0; i < nfds; i++)
        c->in_fds[c->n_in_fds++] = fds[i];
    c->in.len += (size_t)n;
    return (long)n;
}

int uk_conn_next(uk_conn *c, uk_msg *m)
{
    if (c->in.len < UK_MSG_HEADER)
        return 0;
    const uint8_t *h = c->in.data;
    memcpy(&m->size, h, 4);
    memcpy(&m->opcode, h + 4, 2);
    memcpy(&m->nfds, h + 6, 2);
    memcpy(&m->serial, h + 8, 4);
    if (m->size < UK_MSG_HEADER || (m->size & 3u) || m->size > c->max_msg ||
        m->nfds > UK_MSG_MAX_FDS)
        return -1;
    if (c->in.len < m->size)
        return 0;
    /* Descriptors travel with (or before) their message's bytes. */
    if (c->n_in_fds < m->nfds)
        return -1;
    for (unsigned i = 0; i < m->nfds; i++)
        m->fds[i] = c->in_fds[i];
    memmove(c->in_fds, c->in_fds + m->nfds,
            (c->n_in_fds - m->nfds) * sizeof(int));
    c->n_in_fds -= m->nfds;
    m->payload = h + UK_MSG_HEADER;
    m->payload_len = m->size - UK_MSG_HEADER;
    return 1;
}

void uk_conn_consume(uk_conn *c, const uk_msg *m)
{
    uk_buf_consume(&c->in, m->size);
}

size_t uk_conn_begin_msg(uk_conn *c, uint16_t opcode, uint32_t serial)
{
    size_t start = c->out.len;
    uk_buf_put_u32(&c->out, 0);
    uk_buf_put_u16(&c->out, opcode);
    uk_buf_put_u16(&c->out, 0);
    uk_buf_put_u32(&c->out, serial);
    return start;
}

void uk_conn_end_msg(uk_conn *c, size_t start)
{
    if (c->out.oom)
        return;
    uint32_t size = (uint32_t)(c->out.len - start);
    memcpy(c->out.data + start, &size, 4);
}

bool uk_conn_attach_fd(uk_conn *c, size_t start, int fd)
{
    if (c->out.oom || c->n_out_fds >= UK_CONN_FD_QUEUE)
        return false;
    uint16_t n;
    memcpy(&n, c->out.data + start + 6, 2);
    if (n >= UK_MSG_MAX_FDS)
        return false;
    int d = dup(fd);
    if (d < 0)
        return false;
    c->out_fds[c->n_out_fds++] = d;
    n++;
    memcpy(c->out.data + start + 6, &n, 2);
    return true;
}

int uk_conn_flush(uk_conn *c)
{
    if (c->out.oom)
        return -1;
    while (c->out.len > 0) {
        ssize_t n = uk_transport_send(c->fd, c->out.data, c->out.len,
                                      c->out_fds, c->n_out_fds);
        if (n < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        /* Descriptors go with the first bytes sent; drop our copies. */
        for (unsigned i = 0; i < c->n_out_fds; i++)
            close(c->out_fds[i]);
        c->n_out_fds = 0;
        uk_buf_consume(&c->out, (size_t)n);
    }
    return 1;
}

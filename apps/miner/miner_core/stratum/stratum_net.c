// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026, Canaan Creative Co., Ltd.
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * NO WARRANTY. The Software is provided "AS IS", without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability, fitness for a
 * particular purpose and non-infringement. In no event shall the authors or copyright
 * holders be liable for any claim, damages or other liability arising from, out of or in
 * connection with the Software or the use or other dealings in the Software.
 */

#include "stratum_net.h"
#include "sv2.h"
#include "sv2_noise.h"
#include "osif.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <netdb.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <netinet/in.h>

#define SV2_FRAME_IN_MAX (1u << 20) /* largest frame payload taken from a pool */

/* Stratum V2 state of a transport; see stratum_sv2_start(). */
typedef struct {
    sv2_session *s;
    sv2_cipher   tx, rx;  /* tx under tcp_io.tx_lock; rx on the reading thread only */
    int          wake[2]; /* a send that queued SV1 lines wakes a waiting read */
    uint8_t     *in;      /* encrypted bytes read, not yet a whole frame */
    size_t       in_len, in_cap;
    int          have_hdr; /* the next frame's header is decrypted */
    uint16_t     ext;
    uint8_t      type;
    size_t       len;
} sv2_link;

typedef struct {
    int             fd;
    char            rx[STRATUM_LINE_MAX];
    size_t          rx_len;
    int             rx_skip;    /* 1 while discarding an over-long line */
    size_t          rx_skipped; /* bytes discarded of that line */
    pthread_mutex_t tx_lock;
    sv2_link       *sv2; /* NULL: Stratum V1 */
} tcp_io;

static stratum_trace_fn g_trace; /* line trace hook, NULL if none */

void stratum_set_trace(stratum_trace_fn fn)
{
    g_trace = fn;
}

void stratum_trace_line(int tx, const char *line)
{
    if (g_trace && line)
        g_trace(tx, line);
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int send_owned(stratum_transport *t, char *line)
{
    if (!line)
        return -1;
    stratum_trace_line(1, line);
    int rc = t->send_line(t->io, line);
    free(line);
    return rc;
}

const char *stratum_end_str(int reason)
{
    switch (reason) {
    case STRATUM_END_EOF:
        return "pool closed the connection";
    case STRATUM_END_STOPPED:
        return "stopped by the caller";
    case STRATUM_END_ERROR:
        return "socket error";
    case STRATUM_END_TIMEOUT:
        return "pool sent no usable line for the recv timeout";
    case STRATUM_END_SEND:
        return "send failed";
    case STRATUM_END_REFUSED:
        return "pool did not complete the handshake";
    default:
        return "unknown";
    }
}

int stratum_session_established(const sv1_client *c)
{
    return c && c->state >= SV1_AUTHORIZED;
}

int stratum_run(sv1_client *c, stratum_transport *t, const char *user, const char *pass,
        const char *user_agent, stratum_on_event on_event, void *ctx)
{
    if (send_owned(t, sv1_build_configure(c)) != 0)
        return STRATUM_END_SEND;

    char     line[STRATUM_LINE_MAX];
    uint64_t idle_at = mono_ms() + STRATUM_RECV_TIMEOUT_S * 1000u;
    for (;;) {
        int n = t->recv_line(t->io, line, sizeof line);
        if (n == 0)
            return STRATUM_END_EOF;
        if (n < 0)
            return n == -2 ? STRATUM_END_TIMEOUT : STRATUM_END_ERROR;

        stratum_trace_line(0, line);

        sv1_event ev;
        if (sv1_feed_line(c, line, &ev) != 0) {
            if (!stratum_session_established(c))
                return STRATUM_END_REFUSED;
            if (mono_ms() >= idle_at)
                return STRATUM_END_TIMEOUT;
            continue;
        }
        if (ev.type != SV1_EV_ERROR)
            idle_at = mono_ms() + STRATUM_RECV_TIMEOUT_S * 1000u;

        switch (ev.type) {
        case SV1_EV_CONFIGURED:
            if (send_owned(t, sv1_build_subscribe(c, user_agent)) != 0)
                return STRATUM_END_SEND;
            break;
        case SV1_EV_SUBSCRIBED:
            if (send_owned(t, sv1_build_authorize(c, user, pass ? pass : "")) != 0)
                return STRATUM_END_SEND;
            if (c->extranonce_subscribe && send_owned(t, sv1_build_extranonce_subscribe(c)) != 0)
                return STRATUM_END_SEND;
            break;
        case SV1_EV_PING:
            if (send_owned(t, sv1_build_pong(ev.req_id)) != 0)
                return STRATUM_END_SEND;
            break;
        case SV1_EV_GET_VERSION:
            if (send_owned(t, sv1_build_version(ev.req_id, user_agent)) != 0)
                return STRATUM_END_SEND;
            break;
        case SV1_EV_ERROR:
            if (!stratum_session_established(c))
                return STRATUM_END_REFUSED;
            break;
        default:
            break;
        }

        if (on_event && on_event(ctx, c, &ev))
            return STRATUM_END_STOPPED;
        if (mono_ms() >= idle_at)
            return STRATUM_END_TIMEOUT;
    }
}

int stratum_parse_url(const char *url, char *host, size_t host_cap, int *port)
{
    if (!url || !host || !port)
        return -1;
    const char *p     = strstr(url, "://");
    p                 = p ? p + 3 : url;
    const char *colon = strrchr(p, ':');
    if (!colon || colon == p)
        return -1;
    size_t hlen = (size_t)(colon - p);
    if (hlen >= host_cap)
        return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    int pt     = atoi(colon + 1);
    if (pt <= 0 || pt > 65535)
        return -1;
    *port = pt;
    return 0;
}

static int sv2_send(tcp_io *io, const char *line);
static int sv2_recv(tcp_io *io, char *buf, size_t cap);

static int tcp_send(void *io_, const char *line)
{
    tcp_io *io0 = io_;
    if (io0->sv2)
        return sv2_send(io0, line);
    tcp_io      *io     = io_;
    struct iovec iov[2] = {
        { .iov_base = (void *)line, .iov_len = strlen(line) },
        { .iov_base = "\n", .iov_len = 1 },
    };
    struct msghdr msg = { .msg_iov = iov, .msg_iovlen = 2 };
    int           rc  = 0;

    pthread_mutex_lock(&io->tx_lock);
    while (msg.msg_iovlen) {
        ssize_t w = sendmsg(io->fd, &msg, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            rc = -1;
            break;
        }
        while (msg.msg_iovlen && (size_t)w >= msg.msg_iov->iov_len) {
            w -= (ssize_t)msg.msg_iov->iov_len;
            msg.msg_iov++;
            msg.msg_iovlen--;
        }
        if (msg.msg_iovlen) {
            msg.msg_iov->iov_base = (char *)msg.msg_iov->iov_base + w;
            msg.msg_iov->iov_len -= (size_t)w;
        }
    }
    pthread_mutex_unlock(&io->tx_lock);
    return rc;
}

static int tcp_recv(void *io_, char *buf, size_t cap)
{
    if (((tcp_io *)io_)->sv2)
        return sv2_recv(io_, buf, cap);
    tcp_io  *io       = io_;
    uint64_t deadline = mono_ms() + STRATUM_RECV_TIMEOUT_S * 1000u;
    for (;;) {
        char *nl = memchr(io->rx, '\n', io->rx_len);
        if (nl) {
            size_t linelen  = (size_t)(nl - io->rx);
            size_t consumed = linelen + 1;
            size_t copy     = 0;
            int    skipped  = io->rx_skip;
            if (!skipped) {
                copy = linelen < cap - 1 ? linelen : cap - 1;
                memcpy(buf, io->rx, copy);
                buf[copy] = '\0';
            }
            memmove(io->rx, io->rx + consumed, io->rx_len - consumed);
            io->rx_len -= consumed;
            io->rx_skip = 0;
            if (skipped || linelen == 0)
                continue;
            return (int)copy;
        }
        if (!io->rx_skip && io->rx_len >= sizeof io->rx) {
            osif_log(OSIF_LOG_ERR,
                    "pool sent a message longer than %d bytes; "
                    "it is skipped",
                    (int)sizeof io->rx - 1);
            io->rx_skip    = 1;
            io->rx_skipped = 0;
        }
        if (io->rx_skip) {
            io->rx_skipped += io->rx_len;
            io->rx_len = 0;
            if (io->rx_skipped > STRATUM_SKIP_MAX) {
                osif_log(OSIF_LOG_ERR,
                        "pool sent over %d bytes without a line "
                        "break; disconnecting",
                        STRATUM_SKIP_MAX);
                return -1;
            }
        }
        uint64_t now = mono_ms();
        if (now >= deadline)
            return -2;
        struct pollfd pfd = { .fd = io->fd, .events = POLLIN };
        int           pr  = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (pr == 0)
            return -2;
        ssize_t r = read(io->fd, io->rx + io->rx_len, sizeof io->rx - io->rx_len);
        if (r == 0)
            return 0;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return -2;
            return -1;
        }
        io->rx_len += (size_t)r;
    }
}

static int connect_bounded(int fd, const struct sockaddr *sa, socklen_t slen, int budget_ms)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;

    int rc = connect(fd, sa, slen);
    if (rc < 0 && errno == EINPROGRESS) {
        uint64_t      deadline = mono_ms() + (uint64_t)budget_ms;
        struct pollfd pfd      = { .fd = fd, .events = POLLOUT };
        int           pr;
        for (;;) {
            uint64_t now = mono_ms();
            pr           = poll(&pfd, 1, now >= deadline ? 0 : (int)(deadline - now));
            if (pr < 0 && errno == EINTR)
                continue;
            break;
        }
        if (pr == 0) {
            errno = ETIMEDOUT;
            rc    = -1;
        } else if (pr > 0) {
            int       soerr = 0;
            socklen_t sl    = sizeof soerr;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0)
                rc = -1;
            else if (soerr) {
                errno = soerr;
                rc    = -1;
            } else
                rc = 0;
        }
    }

    int keep = errno;
    fcntl(fd, F_SETFL, fl);
    errno = keep;
    return rc;
}

int stratum_tcp_connect(stratum_transport *t, const char *host, int port)
{
    char portstr[8];
    snprintf(portstr, sizeof portstr, "%d", port);

    struct addrinfo  hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res   = NULL;
    if (getaddrinfo(host, portstr, &hints, &res) != 0)
        return STRATUM_CONNECT_RESOLVE;

    uint64_t deadline = mono_ms() + STRATUM_CONNECT_TOTAL_MS;
    int      fd = -1, cerr = 0, timedout = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        uint64_t now = mono_ms();
        if (now >= deadline) {
            cerr     = ETIMEDOUT;
            timedout = 1;
            break;
        }
        uint64_t left   = deadline - now;
        int      budget = left < STRATUM_CONNECT_ADDR_MS ? (int)left : STRATUM_CONNECT_ADDR_MS;
        fd              = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) {
            cerr = errno;
            continue;
        }
        if (connect_bounded(fd, a->ai_addr, a->ai_addrlen, budget) == 0)
            break;
        cerr     = errno;
        timedout = (cerr == ETIMEDOUT);
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        errno = cerr;
        return timedout ? STRATUM_CONNECT_TIMEOUT : STRATUM_CONNECT_ERR;
    }

    struct timeval rto = { .tv_sec = STRATUM_RECV_TIMEOUT_S };
    struct timeval sto = { .tv_sec = STRATUM_SEND_TIMEOUT_S };
    int            ka  = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof rto);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sto, sizeof sto);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof ka);

    tcp_io *io = calloc(1, sizeof *io);
    if (!io) {
        close(fd);
        return -1;
    }
    io->fd = fd;
    pthread_mutex_init(&io->tx_lock, NULL);
    t->send_line = tcp_send;
    t->recv_line = tcp_recv;
    t->io        = io;
    return 0;
}

void stratum_tcp_close(stratum_transport *t)
{
    if (!t || !t->io)
        return;
    tcp_io *io = t->io;
    if (io->sv2) {
        sv2_free(io->sv2->s);
        close(io->sv2->wake[0]);
        close(io->sv2->wake[1]);
        free(io->sv2->in);
        memset(&io->sv2->tx, 0, sizeof io->sv2->tx);
        memset(&io->sv2->rx, 0, sizeof io->sv2->rx);
        free(io->sv2);
        io->sv2 = NULL;
    }
    if (io->fd >= 0)
        close(io->fd);
    pthread_mutex_destroy(&io->tx_lock);
    free(io);
    t->io = NULL;
}

void stratum_tcp_shutdown(stratum_transport *t)
{
    if (!t || !t->io)
        return;
    tcp_io *io = t->io;
    if (io->fd >= 0)
        shutdown(io->fd, SHUT_RDWR);
}

/* ── Stratum V2 ─────────────────────────────────────────────────────────── */

typedef struct {
    int      fd;
    uint64_t deadline; /* mono ms */
} raw_io;

static int raw_write(void *io_, const void *buf, size_t len)
{
    raw_io     *io = io_;
    const char *p  = buf;
    while (len) {
        ssize_t w = send(io->fd, p, len, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

static int raw_read(void *io_, void *buf, size_t len)
{
    raw_io *io = io_;
    char   *p  = buf;
    while (len) {
        uint64_t now = mono_ms();
        if (now >= io->deadline)
            return -1;
        struct pollfd pfd = { .fd = io->fd, .events = POLLIN };
        int           pr  = poll(&pfd, 1, (int)(io->deadline - now));
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            return -1;
        ssize_t r = read(io->fd, p, len);
        if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (r <= 0)
            return -1;
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

/* One whole frame, blocking until io's deadline; payload malloc'd. */
static int raw_read_frame(raw_io *io, sv2_cipher *rx, uint16_t *ext, uint8_t *type,
        uint8_t **payload, size_t *len)
{
    uint8_t enc[SV2_ENC_HDR_LEN], hdr[SV2_FRAME_HDR_LEN];
    if (raw_read(io, enc, sizeof enc) != 0 || sv2_open(rx, enc, sizeof enc, hdr) != 0)
        return -1;
    *ext        = (uint16_t)(hdr[0] | hdr[1] << 8);
    *type       = hdr[2];
    *len        = (size_t)hdr[3] | (size_t)hdr[4] << 8 | (size_t)hdr[5] << 16;
    size_t wire = sv2_frame_wire_len(*len) - SV2_ENC_HDR_LEN;
    if (*len > SV2_FRAME_IN_MAX)
        return -1;
    uint8_t *w = malloc(wire ? wire : 1), *pl = malloc(*len ? *len : 1);
    if (!w || !pl || raw_read(io, w, wire) != 0) {
        free(w);
        free(pl);
        return -1;
    }
    for (size_t in = 0, out = 0; in < wire;) {
        size_t c = wire - in < SV2_CHUNK_MAX ? wire - in : SV2_CHUNK_MAX;
        if (sv2_open(rx, w + in, c, pl + out) != 0) {
            free(w);
            free(pl);
            return -1;
        }
        in += c;
        out += c - SV2_MAC_LEN;
    }
    free(w);
    *payload = pl;
    return 0;
}

int stratum_is_sv2(const stratum_transport *t)
{
    return t && t->io && ((const tcp_io *)t->io)->sv2 != NULL;
}

int stratum_sv2_start(stratum_transport *t, const char *host, int port, const char *user,
        const uint8_t *authority, float hashrate, char *err, size_t err_cap)
{
    if (!t || !t->io)
        return -1;
    tcp_io   *io   = t->io;
    raw_io    raw  = { .fd = io->fd, .deadline = mono_ms() + STRATUM_SV2_HS_TIMEOUT * 1000u };
    sv2_link *link = calloc(1, sizeof *link);
    if (!link) {
        snprintf(err, err_cap, "out of memory");
        return -1;
    }
    link->wake[0] = link->wake[1] = -1;

    if (sv2_handshake(raw_write, raw_read, &raw, authority, (uint32_t)time(NULL), &link->tx,
                &link->rx, err, err_cap) != 0)
        goto fail;

    uint8_t setup[9 + 5 * 256 + 2];
    char    fw[64];
    snprintf(fw, sizeof fw, "%s", "nano3s-forgenx");
    size_t   n    = sv2_setup_connection(setup, sizeof setup, host, (uint16_t)port, "Canaan",
                 "Avalon Nano3s", fw, "");
    uint8_t *wire = n ? malloc(sv2_frame_wire_len(n)) : NULL;
    if (!wire ||
            sv2_frame_seal(&link->tx, SV2_EXT_MINING, SV2_MSG_SETUP_CONNECTION, setup, n, wire) !=
                    0 ||
            raw_write(&raw, wire, sv2_frame_wire_len(n)) != 0) {
        free(wire);
        snprintf(err, err_cap, "could not send SetupConnection");
        goto fail;
    }
    free(wire);

    uint16_t ext;
    uint8_t  type, *pl = NULL;
    size_t   len;
    if (raw_read_frame(&raw, &link->rx, &ext, &type, &pl, &len) != 0) {
        snprintf(err, err_cap, "pool did not answer SetupConnection");
        goto fail;
    }
    int ok = sv2_setup_reply(type, pl, len, err, err_cap);
    free(pl);
    if (ok != 0)
        goto fail;

    if (pipe(link->wake) != 0) {
        snprintf(err, err_cap, "no pipe: %s", strerror(errno));
        goto fail;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(link->wake[i], F_SETFL, fcntl(link->wake[i], F_GETFL, 0) | O_NONBLOCK);
        fcntl(link->wake[i], F_SETFD, FD_CLOEXEC);
    }
    link->s = sv2_new(user, hashrate);
    if (!link->s) {
        snprintf(err, err_cap, "out of memory");
        goto fail;
    }
    pthread_mutex_lock(&io->tx_lock);
    io->sv2 = link;
    pthread_mutex_unlock(&io->tx_lock);
    return 0;

fail:
    if (link->wake[0] >= 0) {
        close(link->wake[0]);
        close(link->wake[1]);
    }
    memset(link, 0, sizeof *link);
    free(link);
    return -1;
}

/* sv2_frame_out: encrypts and sends one frame; the caller holds tx_lock. */
static int sv2_out(void *ctx, uint16_t ext, uint8_t type, const uint8_t *p, size_t n)
{
    tcp_io  *io   = ctx;
    size_t   wl   = sv2_frame_wire_len(n);
    uint8_t *wire = malloc(wl);
    if (!wire || sv2_frame_seal(&io->sv2->tx, ext, type, p, n, wire) != 0) {
        free(wire);
        return -1;
    }
    raw_io raw = { .fd = io->fd };
    int    rc  = raw_write(&raw, wire, wl);
    free(wire);
    return rc;
}

static int sv2_send(tcp_io *io, const char *line)
{
    pthread_mutex_lock(&io->tx_lock);
    int rc = sv2_on_sv1_line(io->sv2->s, line, sv2_out, io);
    pthread_mutex_unlock(&io->tx_lock);
    char    one    = 1;
    ssize_t ignore = write(io->sv2->wake[1], &one, 1); /* a reply may be queued */
    (void)ignore;
    return rc;
}

/* Takes one whole frame from the bytes read: 1 done, 0 needs more, -1 error. */
static int sv2_take_frame(tcp_io *io)
{
    sv2_link *l = io->sv2;
    if (!l->have_hdr) {
        uint8_t hdr[SV2_FRAME_HDR_LEN];
        if (l->in_len < SV2_ENC_HDR_LEN)
            return 0;
        if (sv2_open(&l->rx, l->in, SV2_ENC_HDR_LEN, hdr) != 0) {
            osif_log(OSIF_LOG_ERR, "SV2: a frame from the pool failed to decrypt");
            return -1;
        }
        memmove(l->in, l->in + SV2_ENC_HDR_LEN, l->in_len - SV2_ENC_HDR_LEN);
        l->in_len -= SV2_ENC_HDR_LEN;
        l->ext      = (uint16_t)(hdr[0] | hdr[1] << 8);
        l->type     = hdr[2];
        l->len      = (size_t)hdr[3] | (size_t)hdr[4] << 8 | (size_t)hdr[5] << 16;
        l->have_hdr = 1;
        if (l->len > SV2_FRAME_IN_MAX) {
            osif_log(OSIF_LOG_ERR, "SV2: pool sent a %zu-byte frame (at most %u)", l->len,
                    SV2_FRAME_IN_MAX);
            return -1;
        }
    }
    size_t wire = sv2_frame_wire_len(l->len) - SV2_ENC_HDR_LEN;
    if (l->in_len < wire)
        return 0;
    uint8_t *pl = malloc(l->len ? l->len : 1);
    if (!pl)
        return -1;
    for (size_t in = 0, out = 0; in < wire;) {
        size_t c = wire - in < SV2_CHUNK_MAX ? wire - in : SV2_CHUNK_MAX;
        if (sv2_open(&l->rx, l->in + in, c, pl + out) != 0) {
            free(pl);
            osif_log(OSIF_LOG_ERR, "SV2: a frame from the pool failed to decrypt");
            return -1;
        }
        in += c;
        out += c - SV2_MAC_LEN;
    }
    memmove(l->in, l->in + wire, l->in_len - wire);
    l->in_len -= wire;
    l->have_hdr = 0;

    char why[160] = "";
    int  rc       = sv2_on_frame(l->s, l->ext, l->type, pl, l->len, why, sizeof why);
    free(pl);
    if (rc != 0) {
        osif_log(OSIF_LOG_WARN, "SV2: %s", why[0] ? why : "session ended by the pool");
        return -1;
    }
    return 1;
}

static int sv2_recv(tcp_io *io, char *buf, size_t cap)
{
    sv2_link *l        = io->sv2;
    uint64_t  deadline = mono_ms() + STRATUM_RECV_TIMEOUT_S * 1000u;
    for (;;) {
        int n = sv2_pop_line(l->s, buf, cap);
        if (n > 0)
            return n;
        if (n < 0) {
            osif_log(OSIF_LOG_ERR, "SV2: a message for the miner was over %zu bytes; dropped", cap);
            continue;
        }
        int f = sv2_take_frame(io);
        if (f < 0)
            return -1;
        if (f > 0)
            continue;

        uint64_t now = mono_ms();
        if (now >= deadline)
            return -2;
        struct pollfd pfd[2] = {
            { .fd = io->fd, .events = POLLIN },
            { .fd = l->wake[0], .events = POLLIN },
        };
        int pr = poll(pfd, 2, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (pr == 0)
            return -2;
        if (pfd[1].revents & POLLIN) {
            char drain[64];
            while (read(l->wake[0], drain, sizeof drain) > 0)
                ;
        }
        if (!(pfd[0].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        if (l->in_cap - l->in_len < 65536) {
            size_t   cap2 = l->in_cap ? l->in_cap * 2 : 131072;
            uint8_t *in   = cap2 <= 2 * SV2_FRAME_IN_MAX + 131072 ? realloc(l->in, cap2) : NULL;
            if (!in) {
                osif_log(OSIF_LOG_ERR, "SV2: receive buffer full");
                return -1;
            }
            l->in     = in;
            l->in_cap = cap2;
        }
        ssize_t r = read(io->fd, l->in + l->in_len, l->in_cap - l->in_len);
        if (r == 0)
            return 0;
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return -1;
        }
        l->in_len += (size_t)r;
    }
}

int stratum_pool_connect(stratum_transport *t, const char *url, const char *user, int *xnsub,
        char *host, size_t host_cap, int *port, char *err, size_t err_cap)
{
    char u[512];
    if (err && err_cap)
        err[0] = '\0';
    if (!url || strlen(url) >= sizeof u) {
        snprintf(err, err_cap, "URL missing or too long");
        return STRATUM_CONNECT_URL;
    }
    snprintf(u, sizeof u, "%s", url);

    int   sv2 = !strncasecmp(u, STRATUM_SV2_SCHEME, strlen(STRATUM_SV2_SCHEME));
    char *h   = strchr(u, '#');
    if (xnsub)
        *xnsub = 0;
    if (h) {
        if (xnsub && !sv2)
            *xnsub = !strcmp(h, "#xnsub");
        *h = '\0';
    }

    uint8_t  key[SV2_AUTHORITY_LEN];
    uint8_t *authority = NULL;
    if (sv2) {
        char *slash = strchr(u + strlen(STRATUM_SV2_SCHEME), '/');
        if (slash) {
            *slash = '\0';
            if (slash[1]) {
                if (sv2_authority_decode(slash + 1, key) != 0) {
                    snprintf(err, err_cap,
                            "the authority key after the port isn't a valid "
                            "SV2 key (Base58Check, as the pool shows it)");
                    return STRATUM_CONNECT_URL;
                }
                authority = key;
            }
        }
    }

    if (stratum_parse_url(u, host, host_cap, port) != 0) {
        snprintf(err, err_cap, "expected host:port");
        return STRATUM_CONNECT_URL;
    }
    int rc = stratum_tcp_connect(t, host, *port);
    if (rc != STRATUM_CONNECT_OK || !sv2)
        return rc;
    if (stratum_sv2_start(t, host, *port, user, authority, STRATUM_SV2_HASHRATE, err, err_cap) !=
            0) {
        stratum_tcp_close(t);
        return STRATUM_CONNECT_SV2;
    }
    return STRATUM_CONNECT_OK;
}

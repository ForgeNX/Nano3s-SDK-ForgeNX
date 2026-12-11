// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026, ForgeNX.
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * Stratum V2 extended channel <-> Stratum V1 lines. See sv2.h.
 */

#include "sv2.h"

#include "jread.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JOBS_MAX    16  /* jobs kept for late shares, count */
#define PENDING_MAX 256 /* shares awaiting the pool's answer, count */
#define PREFIX_MAX  32  /* B0_32 */
/* What sv1.c takes: extranonce1 under 33 hex chars, extranonce2 2..16 bytes. */
#define SV1_XN1_MAX  16
#define SV1_XN2_MIN  2
#define SV1_XN2_MAX  16
#define LINE_INITIAL 4096

typedef struct {
    int      used;
    uint64_t age; /* insertion order, for eviction */
    uint32_t id;
    int      future; /* waits for its SetNewPrevHash */
    uint32_t min_ntime;
    uint32_t version;
    int      rolling; /* version_rolling_allowed */
    uint8_t (*merkle)[32];
    size_t   n_merkle;
    uint8_t *prefix;
    size_t   prefix_len;
    uint8_t *suffix;
    size_t   suffix_len;
} job_t;

typedef struct {
    int      used;
    uint32_t seq;
    int      sv1_id;
} pending_t;

struct sv2_session {
    pthread_mutex_t lock;
    char            user[256];
    float           hashrate;

    int      sub_id; /* mining.subscribe's id, 0 = none asked */
    int      open;
    uint32_t channel;
    uint8_t  prefix[PREFIX_MAX];
    size_t   prefix_len;
    uint16_t xn_size;
    /*
     * SV1 needs a non-empty extranonce1. With an empty extranonce_prefix the
     * first extranonce byte is lent to it as 00 and put back on submit.
     */
    int borrow;

    int      have_prev;
    uint8_t  prev[32];
    uint32_t prev_ntime;
    uint32_t nbits;

    job_t    jobs[JOBS_MAX];
    uint64_t age;
    int      rolling_sent; /* -1 none yet, else the rolling flag last told */

    uint32_t  seq;
    pending_t pend[PENDING_MAX];

    char **q; /* SV1 lines for the miner, oldest first */
    size_t qn, qcap;
};

/* ── small helpers ─────────────────────────────────────────────────────── */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
    if (!err || !cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static void hex(char *out, const uint8_t *p, size_t n)
{
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = H[p[i] >> 4];
        out[2 * i + 1] = H[p[i] & 15];
    }
    out[2 * n] = '\0';
}

static int unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = strlen(s);
    if (n % 2 || n / 2 > cap)
        return -1;
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1)
            return -1;
        out[i] = (uint8_t)v;
    }
    return (int)(n / 2);
}

/* STR0_255 / B0_32 at p[*off]; NULL if it runs past n. */
static const uint8_t *rd_b0_255(const uint8_t *p, size_t n, size_t *off, size_t *len)
{
    if (*off >= n || *off + 1 + p[*off] > n)
        return NULL;
    *len               = p[*off];
    const uint8_t *out = p + *off + 1;
    *off += 1 + *len;
    return out;
}

static size_t wr_str(uint8_t *p, const char *s)
{
    size_t n = strlen(s);
    if (n > 255)
        n = 255;
    p[0] = (uint8_t)n;
    memcpy(p + 1, s, n);
    return 1 + n;
}

/* ── the queue of SV1 lines ────────────────────────────────────────────── */

static void push(sv2_session *s, char *line)
{
    if (!line)
        return;
    if (s->qn == s->qcap) {
        size_t cap = s->qcap ? s->qcap * 2 : 16;
        char **q   = realloc(s->q, cap * sizeof *q);
        if (!q) {
            free(line);
            return;
        }
        s->q    = q;
        s->qcap = cap;
    }
    s->q[s->qn++] = line;
}

static char *fmt(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(NULL, 0, f, ap);
    va_end(ap);
    if (n < 0)
        return NULL;
    char *out = malloc((size_t)n + 1);
    if (!out)
        return NULL;
    va_start(ap, f);
    vsnprintf(out, (size_t)n + 1, f, ap);
    va_end(ap);
    return out;
}

static void push_reply(sv2_session *s, int id, int ok, int code, const char *why)
{
    if (ok) {
        push(s, fmt("{\"id\":%d,\"result\":true,\"error\":null}", id));
        return;
    }
    char   safe[128];
    size_t j = 0;
    for (const char *c = why ? why : ""; *c && j + 1 < sizeof safe; c++)
        if (*c >= 0x20 && *c < 0x7f && *c != '"' && *c != '\\')
            safe[j++] = *c;
    safe[j] = '\0';
    push(s, fmt("{\"id\":%d,\"result\":false,\"error\":[%d,\"%s\",null]}", id, code, safe));
}

static void push_difficulty(sv2_session *s, const uint8_t target[32])
{
    /* difficulty = diff1 target (0xffff << 208) / target, target little-endian */
    double t = 0;
    for (int i = 31; i >= 0; i--)
        t = t * 256.0 + target[i];
    if (t <= 0)
        return;
    double d = ldexp(65535.0, 208) / t;
    push(s, fmt("{\"id\":null,\"method\":\"mining.set_difficulty\",\"params\":[%.17g]}", d));
}

/* extranonce1 hex (with a borrowed 00 when the prefix is empty) and size */
static void extranonce_view(const sv2_session *s, char *xn1, int *xn2)
{
    if (s->borrow) {
        strcpy(xn1, "00");
        *xn2 = s->xn_size - 1;
    } else {
        hex(xn1, s->prefix, s->prefix_len);
        *xn2 = s->xn_size;
    }
}

static void push_notify(sv2_session *s, const job_t *j, int clean)
{
    if (s->rolling_sent != j->rolling) {
        push(s,
                fmt("{\"id\":null,\"method\":\"mining.set_version_mask\",\"params\":[\"%08x\"]}",
                        j->rolling ? SV2_VERSION_MASK : 0u));
        s->rolling_sent = j->rolling;
    }

    /* SV1 prevhash: the header's bytes with each 4-byte word reversed */
    uint8_t sw[32];
    for (int w = 0; w < 8; w++)
        for (int i = 0; i < 4; i++)
            sw[w * 4 + i] = s->prev[w * 4 + 3 - i];
    char prev[65];
    hex(prev, sw, 32);

    uint32_t ntime = s->prev_ntime;
    if (!j->future && j->min_ntime > ntime)
        ntime = j->min_ntime;

    size_t len = 256 + 2 * (j->prefix_len + j->suffix_len) + 68 * j->n_merkle;
    char  *out = malloc(len);
    char  *cb1 = malloc(2 * j->prefix_len + 1);
    char  *cb2 = malloc(2 * j->suffix_len + 1);
    if (!out || !cb1 || !cb2) {
        free(out);
        free(cb1);
        free(cb2);
        return;
    }
    hex(cb1, j->prefix, j->prefix_len);
    hex(cb2, j->suffix, j->suffix_len);
    int n = snprintf(out, len,
            "{\"id\":null,\"method\":\"mining.notify\",\"params\":[\"%u\",\"%s\",\"%s\",\"%s\",[",
            j->id, prev, cb1, cb2);
    for (size_t i = 0; i < j->n_merkle; i++) {
        char mk[65];
        hex(mk, j->merkle[i], 32);
        n += snprintf(out + n, len - (size_t)n, "%s\"%s\"", i ? "," : "", mk);
    }
    snprintf(out + n, len - (size_t)n, "],\"%08x\",\"%08x\",\"%08x\",%s]}", j->version, s->nbits,
            ntime, clean ? "true" : "false");
    free(cb1);
    free(cb2);
    push(s, out);
}

/* ── jobs ──────────────────────────────────────────────────────────────── */

static void job_clear(job_t *j)
{
    free(j->merkle);
    free(j->prefix);
    free(j->suffix);
    memset(j, 0, sizeof *j);
}

static job_t *job_find(sv2_session *s, uint32_t id)
{
    for (int i = 0; i < JOBS_MAX; i++)
        if (s->jobs[i].used && s->jobs[i].id == id)
            return &s->jobs[i];
    return NULL;
}

static job_t *job_slot(sv2_session *s, uint32_t id)
{
    job_t *j = job_find(s, id);
    if (!j) {
        j = &s->jobs[0];
        for (int i = 0; i < JOBS_MAX; i++) {
            if (!s->jobs[i].used) {
                j = &s->jobs[i];
                break;
            }
            if (s->jobs[i].age < j->age)
                j = &s->jobs[i];
        }
    }
    job_clear(j);
    return j;
}

static int parse_job(sv2_session *s, const uint8_t *p, size_t n, char *err, size_t cap)
{
    /* channel(4) job(4) min_ntime(OPTION u32) version(4) rolling(1)
     * merkle_path(SEQ0_255[U256]) coinbase_prefix(B0_64K) coinbase_suffix(B0_64K) */
    if (n < 9)
        goto bad;
    uint32_t id  = rd32(p + 4);
    size_t   off = 8;
    int      fut = p[off++] == 0;
    uint32_t mnt = 0;
    if (!fut) {
        if (off + 4 > n)
            goto bad;
        mnt = rd32(p + off);
        off += 4;
    }
    if (off + 6 > n)
        goto bad;
    uint32_t ver = rd32(p + off);
    int      rol = p[off + 4] != 0;
    off += 5;
    size_t nm = p[off++];
    if (off + 32 * nm > n)
        goto bad;
    const uint8_t *mk = p + off;
    off += 32 * nm;
    if (off + 2 > n)
        goto bad;
    size_t pl = rd16(p + off);
    off += 2;
    if (off + pl + 2 > n)
        goto bad;
    const uint8_t *pre = p + off;
    off += pl;
    size_t sl = rd16(p + off);
    off += 2;
    if (off + sl > n)
        goto bad;
    const uint8_t *suf = p + off;

    job_t *j  = job_slot(s, id);
    j->merkle = nm ? malloc(32 * nm) : NULL;
    j->prefix = malloc(pl ? pl : 1);
    j->suffix = malloc(sl ? sl : 1);
    if ((nm && !j->merkle) || !j->prefix || !j->suffix) {
        job_clear(j);
        set_err(err, cap, "out of memory");
        return -1;
    }
    if (nm)
        memcpy(j->merkle, mk, 32 * nm);
    memcpy(j->prefix, pre, pl);
    memcpy(j->suffix, suf, sl);
    j->used       = 1;
    j->age        = ++s->age;
    j->id         = id;
    j->future     = fut;
    j->min_ntime  = mnt;
    j->version    = ver;
    j->rolling    = rol;
    j->n_merkle   = nm;
    j->prefix_len = pl;
    j->suffix_len = sl;
    if (!fut && s->have_prev)
        push_notify(s, j, 0);
    return 0;
bad:
    set_err(err, cap, "malformed NewExtendedMiningJob");
    return -1;
}

/* ── the session ───────────────────────────────────────────────────────── */

sv2_session *sv2_new(const char *user, float hashrate)
{
    sv2_session *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    pthread_mutex_init(&s->lock, NULL);
    snprintf(s->user, sizeof s->user, "%s", user ? user : "");
    s->hashrate     = hashrate;
    s->rolling_sent = -1;
    return s;
}

void sv2_free(sv2_session *s)
{
    if (!s)
        return;
    for (int i = 0; i < JOBS_MAX; i++)
        job_clear(&s->jobs[i]);
    for (size_t i = 0; i < s->qn; i++)
        free(s->q[i]);
    free(s->q);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

size_t sv2_setup_connection(uint8_t *buf, size_t cap, const char *host, uint16_t port,
        const char *vendor, const char *hardware, const char *firmware, const char *device)
{
    const char *str[4] = { vendor, hardware, firmware, device };
    size_t      need   = 9 + 1 + strlen(host ? host : "") + 2;
    for (int i = 0; i < 4; i++)
        need += 1 + strlen(str[i] ? str[i] : "");
    if (need > cap || need > 9 + 5 * 256 + 2)
        return 0;
    size_t off = 0;
    buf[off++] = 0; /* protocol: mining */
    wr16(buf + off, SV2_PROTOCOL_VERSION);
    wr16(buf + off + 2, SV2_PROTOCOL_VERSION);
    wr32(buf + off + 4, SV2_FLAG_REQUIRES_VERSION_ROLLING);
    off += 8;
    off += wr_str(buf + off, host ? host : "");
    wr16(buf + off, port);
    off += 2;
    for (int i = 0; i < 4; i++)
        off += wr_str(buf + off, str[i] ? str[i] : "");
    return off;
}

int sv2_setup_reply(uint8_t type, const uint8_t *p, size_t n, char *err, size_t err_cap)
{
    if (type == SV2_MSG_SETUP_CONNECTION_SUCCESS && n >= 6)
        return 0;
    if (type == SV2_MSG_SETUP_CONNECTION_ERROR && n >= 5) {
        size_t         off = 4, len = 0;
        const uint8_t *code = rd_b0_255(p, n, &off, &len);
        set_err(err, err_cap, "pool refused the connection: %.*s", code ? (int)len : 0,
                code ? (const char *)code : "");
        return -1;
    }
    set_err(err, err_cap, "pool answered SetupConnection with message 0x%02x", type);
    return -1;
}

static int on_submit(sv2_session *s, int id, const json_value *params, sv2_frame_out out, void *ctx)
{
    /* [user, job_id, extranonce2, ntime, nonce, version_bits?] */
    const char *job_s = json_string(json_array_get(params, 1));
    const char *xn2   = json_string(json_array_get(params, 2));
    const char *nt    = json_string(json_array_get(params, 3));
    const char *nc    = json_string(json_array_get(params, 4));
    const char *vb    = json_array_size(params) > 5 ? json_string(json_array_get(params, 5)) : "";
    char       *end   = NULL;
    uint32_t    jid   = (uint32_t)strtoul(job_s ? job_s : "", &end, 10);

    if (!s->open || !job_s || !*job_s || *end || !xn2 || !nt || !nc) {
        push_reply(s, id, 0, 20, "share for no open channel or malformed");
        return 0;
    }
    job_t *j = job_find(s, jid);
    if (!j) {
        push_reply(s, id, 0, 21, "job not found (stale)");
        return 0;
    }

    uint8_t en[PREFIX_MAX + 1];
    size_t  enl = 0;
    if (s->borrow)
        en[enl++] = 0x00;
    int xl = unhex(xn2, en + enl, sizeof en - enl);
    if (xl < 0 || enl + (size_t)xl != s->xn_size) {
        push_reply(s, id, 0, 20, "extranonce2 of the wrong size");
        return 0;
    }
    enl += (size_t)xl;

    uint32_t ntime   = (uint32_t)strtoul(nt, NULL, 16);
    uint32_t nonce   = (uint32_t)strtoul(nc, NULL, 16);
    uint32_t rolled  = (vb && *vb) ? (uint32_t)strtoul(vb, NULL, 16) : 0;
    uint32_t version = (j->version & ~SV2_VERSION_MASK) | (rolled & SV2_VERSION_MASK);
    if (!j->rolling)
        version = j->version;

    pending_t *slot = NULL;
    for (int i = 0; i < PENDING_MAX; i++)
        if (!s->pend[i].used) {
            slot = &s->pend[i];
            break;
        }
    if (!slot) { /* the pool stopped answering: forget the oldest */
        slot = &s->pend[0];
        for (int i = 1; i < PENDING_MAX; i++)
            if ((int32_t)(s->pend[i].seq - slot->seq) < 0)
                slot = &s->pend[i];
    }

    uint8_t b[24 + 1 + PREFIX_MAX + 1];
    wr32(b, s->channel);
    wr32(b + 4, ++s->seq);
    wr32(b + 8, jid);
    wr32(b + 12, nonce);
    wr32(b + 16, ntime);
    wr32(b + 20, version);
    b[24] = (uint8_t)enl;
    memcpy(b + 25, en, enl);

    slot->used   = 1;
    slot->seq    = s->seq;
    slot->sv1_id = id;
    if (out(ctx, SV2_EXT_MINING | SV2_CHANNEL_BIT, SV2_MSG_SUBMIT_EXTENDED, b, 25 + enl) != 0) {
        slot->used = 0;
        return -1;
    }
    return 0;
}

int sv2_on_sv1_line(sv2_session *s, const char *line, sv2_frame_out out, void *ctx)
{
    json_value *v = json_parse(line);
    if (!v)
        return 0;
    const char       *m      = json_string(json_object_get(v, "method"));
    const json_value *jid    = json_object_get(v, "id");
    int               id     = json_is(jid, JSON_NUMBER) ? (int)json_int(jid) : 0;
    const json_value *params = json_object_get(v, "params");
    int               rc     = 0;

    pthread_mutex_lock(&s->lock);
    if (!m) {
        /* replies to the pool (pong, version): SV2 has no such requests */
    } else if (!strcmp(m, "mining.configure")) {
        push(s,
                fmt("{\"id\":%d,\"result\":{\"version-rolling\":true,"
                    "\"version-rolling.mask\":\"%08x\"},\"error\":null}",
                        id, SV2_VERSION_MASK));
    } else if (!strcmp(m, "mining.subscribe")) {
        /* request_id(4) user(STR0_255) nominal_hashrate(f32) max_target(U256)
         * min_extranonce_size(2) */
        uint8_t  b[4 + 256 + 4 + 32 + 2];
        size_t   off = 0;
        uint32_t hr;
        memcpy(&hr, &s->hashrate, 4);
        wr32(b, (uint32_t)id);
        off = 4 + wr_str(b + 4, s->user);
        wr32(b + off, hr);
        off += 4;
        memset(b + off, 0xff, 32);
        off += 32;
        wr16(b + off, SV2_MIN_EXTRANONCE);
        off += 2;
        s->sub_id = id;
        if (out(ctx, SV2_EXT_MINING, SV2_MSG_OPEN_EXTENDED, b, off) != 0)
            rc = -1;
    } else if (!strcmp(m, "mining.authorize") || !strcmp(m, "mining.extranonce.subscribe")) {
        push_reply(s, id, 1, 0, NULL);
    } else if (!strcmp(m, "mining.submit")) {
        rc = on_submit(s, id, params, out, ctx);
    }
    pthread_mutex_unlock(&s->lock);
    json_free(v);
    return rc;
}

static void answer_up_to(sv2_session *s, uint32_t last)
{
    /* Answered in the order sent, as a pool answering one by one would. */
    for (;;) {
        pending_t *low = NULL;
        for (int i = 0; i < PENDING_MAX; i++)
            if (s->pend[i].used && (int32_t)(s->pend[i].seq - last) <= 0 &&
                    (!low || (int32_t)(s->pend[i].seq - low->seq) < 0))
                low = &s->pend[i];
        if (!low)
            return;
        push_reply(s, low->sv1_id, 1, 0, NULL);
        low->used = 0;
    }
}

int sv2_on_frame(sv2_session *s, uint16_t ext, uint8_t type, const uint8_t *p, size_t n, char *err,
        size_t err_cap)
{
    int rc = 0;
    if ((ext & ~SV2_CHANNEL_BIT) != SV2_EXT_MINING)
        return 0; /* an extension we don't speak */

    pthread_mutex_lock(&s->lock);
    switch (type) {
    case SV2_MSG_OPEN_EXTENDED_SUCCESS: {
        /* request_id(4) channel(4) target(32) extranonce_size(2) prefix(B0_32) [group(4)] */
        size_t         off = 42, pl = 0;
        const uint8_t *pre    = n >= 43 ? rd_b0_255(p, n, &off, &pl) : NULL;
        uint16_t       xs     = n >= 42 ? rd16(p + 40) : 0;
        int            borrow = pre && pl == 0;
        int            roll   = (int)xs - borrow; /* extranonce2 bytes the miner rolls */
        if (!pre || pl > SV1_XN1_MAX || roll < SV1_XN2_MIN || roll > SV1_XN2_MAX) {
            set_err(err, err_cap, "pool opened a channel this miner can't use (extranonce %u+%u)",
                    (unsigned)pl, (unsigned)xs);
            rc = -1;
            break;
        }
        s->channel    = rd32(p + 4);
        s->prefix_len = pl;
        memcpy(s->prefix, pre, pl);
        s->xn_size = xs;
        s->borrow  = pl == 0;
        s->open    = 1;
        char xn1[2 * PREFIX_MAX + 1];
        int  xn2;
        extranonce_view(s, xn1, &xn2);
        push(s,
                fmt("{\"id\":%d,\"result\":[[[\"mining.set_difficulty\",\"sv2\"],"
                    "[\"mining.notify\",\"sv2\"]],\"%s\",%d],\"error\":null}",
                        s->sub_id, xn1, xn2));
        push_difficulty(s, p + 8);
        break;
    }
    case SV2_MSG_OPEN_CHANNEL_ERROR: {
        size_t         off = 4, len = 0;
        const uint8_t *code = rd_b0_255(p, n, &off, &len);
        set_err(err, err_cap, "pool refused the channel: %.*s", code ? (int)len : 0,
                code ? (const char *)code : "");
        rc = -1;
        break;
    }
    case SV2_MSG_SET_TARGET:
        if (n >= 36 && s->open && rd32(p) == s->channel)
            push_difficulty(s, p + 4);
        break;
    case SV2_MSG_NEW_EXTENDED_JOB:
        if (n >= 4 && s->open && rd32(p) != s->channel)
            break;
        rc = parse_job(s, p, n, err, err_cap);
        break;
    case SV2_MSG_SET_NEW_PREV_HASH: {
        /* channel(4) job(4) prev_hash(32) min_ntime(4) nbits(4) */
        if (n < 48) {
            set_err(err, err_cap, "malformed SetNewPrevHash");
            rc = -1;
            break;
        }
        memcpy(s->prev, p + 8, 32);
        s->prev_ntime = rd32(p + 40);
        s->nbits      = rd32(p + 44);
        s->have_prev  = 1;
        job_t *j      = job_find(s, rd32(p + 4));
        if (j) {
            j->future = 0;
            push_notify(s, j, 1);
        }
        break;
    }
    case SV2_MSG_SET_EXTRANONCE_PREFIX: {
        size_t         off = 4, pl = 0;
        const uint8_t *pre = n >= 5 ? rd_b0_255(p, n, &off, &pl) : NULL;
        if (!pre || pl > SV1_XN1_MAX || rd32(p) != s->channel ||
                (pl == 0 && s->xn_size - 1 < SV1_XN2_MIN))
            break;
        s->prefix_len = pl;
        memcpy(s->prefix, pre, pl);
        s->borrow = pl == 0;
        char xn1[2 * PREFIX_MAX + 1];
        int  xn2;
        extranonce_view(s, xn1, &xn2);
        push(s,
                fmt("{\"id\":null,\"method\":\"mining.set_extranonce\",\"params\":[\"%s\",%d]}",
                        xn1, xn2));
        break;
    }
    case SV2_MSG_SUBMIT_SUCCESS:
        /* channel(4) last_sequence_number(4) new_submits_accepted_count(4) new_shares_sum(8) */
        if (n >= 12)
            answer_up_to(s, rd32(p + 4));
        break;
    case SV2_MSG_SUBMIT_ERROR: {
        /* channel(4) sequence_number(4) error_code(STR0_255) */
        if (n < 9)
            break;
        uint32_t       seq = rd32(p + 4);
        size_t         off = 8, len = 0;
        const uint8_t *code = rd_b0_255(p, n, &off, &len);
        char           why[64];
        snprintf(why, sizeof why, "%.*s", code ? (int)len : 0, code ? (const char *)code : "");
        for (int i = 0; i < PENDING_MAX; i++)
            if (s->pend[i].used && s->pend[i].seq == seq) {
                push_reply(s, s->pend[i].sv1_id, 0, 23, why);
                s->pend[i].used = 0;
                break;
            }
        break;
    }
    case SV2_MSG_CLOSE_CHANNEL:
        set_err(err, err_cap, "pool closed the channel");
        rc = -1;
        break;
    case SV2_MSG_RECONNECT:
        set_err(err, err_cap, "pool asked the miner to reconnect");
        rc = -1;
        break;
    default:
        break; /* nothing a miner needs to act on */
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int sv2_pop_line(sv2_session *s, char *buf, size_t cap)
{
    pthread_mutex_lock(&s->lock);
    if (!s->qn) {
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    char *line = s->q[0];
    memmove(s->q, s->q + 1, (s->qn - 1) * sizeof *s->q);
    s->qn--;
    pthread_mutex_unlock(&s->lock);

    size_t n  = strlen(line);
    int    rc = -1;
    if (n < cap) {
        memcpy(buf, line, n + 1);
        rc = (int)n;
    }
    free(line);
    return rc;
}

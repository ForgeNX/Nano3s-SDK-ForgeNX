// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026, ForgeNX.
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * Stratum V2 extended channel <-> SV1 lines (sv2.c), the authority key format
 * and the encrypted frame format (sv2_noise.c). The handshake itself is
 * exercised against a real SV2 pool, outside these host tests.
 */

#include "jread.h"
#include "sv2.h"
#include "sv2_noise.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "  FAIL: %s\n", msg); \
            fails++; \
        } else \
            printf("  ok: %s\n", msg); \
    } while (0)

/* The last frame sent */
static uint16_t f_ext;
static uint8_t  f_type;
static uint8_t  f_p[1024];
static size_t   f_n;
static int      f_count;

static int out(void *ctx, uint16_t ext, uint8_t type, const uint8_t *p, size_t n)
{
    (void)ctx;
    f_ext  = ext;
    f_type = type;
    f_n    = n < sizeof f_p ? n : sizeof f_p;
    memcpy(f_p, p, f_n);
    f_count++;
    return 0;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static char line[8192];

static json_value *pop(sv2_session *s)
{
    if (sv2_pop_line(s, line, sizeof line) <= 0)
        return NULL;
    return json_parse(line);
}

static int frame(sv2_session *s, uint8_t type, const uint8_t *p, size_t n)
{
    char err[160];
    return sv2_on_frame(s, 0, type, p, n, err, sizeof err);
}

static void feed_open(sv2_session *s, const uint8_t *prefix, size_t pl, uint16_t xn)
{
    uint8_t b[64] = { 0 };
    wr32(b, 2);     /* request_id */
    wr32(b + 4, 5); /* channel */
    b[8 + 30] = 1;  /* target = 2^240, little-endian */
    b[40]     = (uint8_t)xn;
    b[41]     = (uint8_t)(xn >> 8);
    b[42]     = (uint8_t)pl;
    if (pl)
        memcpy(b + 43, prefix, pl);
    frame(s, SV2_MSG_OPEN_EXTENDED_SUCCESS, b, 43 + pl + 4);
}

static void feed_job(sv2_session *s, uint32_t id, int future, uint32_t min_ntime)
{
    uint8_t b[256];
    size_t  o = 0;
    wr32(b, 5);
    wr32(b + 4, id);
    o = 8;
    if (future) {
        b[o++] = 0;
    } else {
        b[o++] = 1;
        wr32(b + o, min_ntime);
        o += 4;
    }
    wr32(b + o, 0x20000000);
    o += 4;
    b[o++] = 1; /* version rolling allowed */
    b[o++] = 1; /* one merkle branch */
    memset(b + o, 0x77, 32);
    o += 32;
    b[o++] = 3; /* prefix 01 02 03 */
    b[o++] = 0;
    b[o++] = 1;
    b[o++] = 2;
    b[o++] = 3;
    b[o++] = 2; /* suffix fe ff */
    b[o++] = 0;
    b[o++] = 0xfe;
    b[o++] = 0xff;
    frame(s, SV2_MSG_NEW_EXTENDED_JOB, b, o);
}

static void feed_prev(sv2_session *s, uint32_t job)
{
    uint8_t b[48];
    wr32(b, 5);
    wr32(b + 4, job);
    for (int i = 0; i < 32; i++)
        b[8 + i] = (uint8_t)i;
    wr32(b + 40, 0x5f000000);
    wr32(b + 44, 0x1d00ffff);
    frame(s, SV2_MSG_SET_NEW_PREV_HASH, b, sizeof b);
}

static int is_reply(json_value *v, int id, int ok)
{
    return v && json_int(json_object_get(v, "id")) == id &&
            json_is(json_object_get(v, "result"), JSON_BOOL) &&
            json_bool(json_object_get(v, "result")) == ok;
}

static void test_authority(void)
{
    uint8_t key[32];
    int     rc = sv2_authority_decode("9ae1uY3ChjejaQoGooB5DA762XQ2yncAKLYEjqqNrPxXMUyX3KA", key);
    int     ok = rc == 0;
    for (int i = 0; ok && i < 32; i++)
        ok = key[i] == i + 1;
    CHECK(ok, "Base58Check authority key decodes to its 32 bytes");
    CHECK(sv2_authority_decode("9ae1uY3ChjejaQoGooB5DA762XQ2yncAKLYEjqqNrPxXMUyX3KB", key) != 0,
            "a mistyped authority key fails its checksum");
    CHECK(sv2_authority_decode("9ae1uY3Chj0", key) != 0, "a non-Base58 character is refused");
    CHECK(sv2_authority_decode("", key) != 0, "an empty key is refused");
}

static void test_frames(void)
{
    sv2_cipher a = { .n = 0 }, b = { .n = 0 };
    memset(a.key, 0x11, 32);
    memset(b.key, 0x11, 32);
    size_t   n = 70000; /* two chunks */
    uint8_t *p = malloc(n), *w = malloc(sv2_frame_wire_len(n)), *q = malloc(n);
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(i * 31);
    CHECK(sv2_frame_wire_len(n) == 22 + n + 2 * 16,
            "a 70000-byte frame is a header and two chunks");
    CHECK(sv2_frame_seal(&a, 0x8000, 0x1f, p, n, w) == 0, "frame encrypts");
    uint8_t hdr[6];
    int ok = sv2_open(&b, w, 22, hdr) == 0 && hdr[0] == 0x00 && hdr[1] == 0x80 && hdr[2] == 0x1f &&
            (hdr[3] | hdr[4] << 8 | hdr[5] << 16) == (int)n;
    ok = ok && sv2_open(&b, w + 22, 65535, q) == 0 &&
            sv2_open(&b, w + 22 + 65535, n - 65519 + 16, q + 65519) == 0 && !memcmp(p, q, n);
    CHECK(ok, "header and both chunks decrypt in order, payload intact");
    w[30] ^= 1;
    sv2_cipher c = { .n = 1 };
    memset(c.key, 0x11, 32);
    CHECK(sv2_open(&c, w + 22, 65535, q) != 0, "a changed byte fails authentication");
    free(p);
    free(w);
    free(q);
}

static void test_setup(void)
{
    uint8_t b[512];
    size_t  n = sv2_setup_connection(b, sizeof b, "10.0.0.2", 4333, "Canaan", "Avalon Nano3s", "fw",
             "");
    CHECK(n > 0 && b[0] == 0 && b[1] == 2 && b[3] == 2 && rd32(b + 5) == 4,
            "SetupConnection: mining protocol, version 2, requires version rolling");
    CHECK(b[9] == 8 && !memcmp(b + 10, "10.0.0.2", 8) && b[18] == (4333 & 0xff),
            "SetupConnection carries the endpoint host and port");
    uint8_t ok[6] = { 2, 0, 0, 0, 0, 0 };
    char    err[160];
    CHECK(sv2_setup_reply(SV2_MSG_SETUP_CONNECTION_SUCCESS, ok, 6, err, sizeof err) == 0,
            "SetupConnection.Success is accepted");
    uint8_t bad[] = { 0, 0, 0, 0, 5, 'n', 'o', '-', 'v', '2' };
    CHECK(sv2_setup_reply(SV2_MSG_SETUP_CONNECTION_ERROR, bad, sizeof bad, err, sizeof err) != 0 &&
                    strstr(err, "no-v2"),
            "SetupConnection.Error is refused with the pool's code");
}

static void test_session(void)
{
    sv2_session *s = sv2_new("w.1", 6e12f);
    json_value  *v;

    sv2_on_sv1_line(s, "{\"id\":1,\"method\":\"mining.configure\",\"params\":[]}", out, NULL);
    v = pop(s);
    CHECK(v &&
                    !strcmp(json_string(json_object_get(json_object_get(v, "result"),
                                    "version-rolling.mask")),
                            "1fffe000"),
            "mining.configure is answered with the BIP-320 mask");
    json_free(v);

    sv2_on_sv1_line(s, "{\"id\":2,\"method\":\"mining.subscribe\",\"params\":[\"x\"]}", out, NULL);
    CHECK(f_type == SV2_MSG_OPEN_EXTENDED && f_ext == 0 && rd32(f_p) == 2 && f_p[4] == 3 &&
                    !memcmp(f_p + 5, "w.1", 3) && f_p[8 + 4 + 32] == SV2_MIN_EXTRANONCE,
            "mining.subscribe opens an extended channel for the worker");
    CHECK(sv2_pop_line(s, line, sizeof line) == 0, "...and waits for the pool's answer");

    uint8_t prefix[4] = { 0xab, 0xcd, 0xef, 0x01 };
    feed_open(s, prefix, 4, 8);
    v                     = pop(s);
    const json_value *res = json_object_get(v, "result");
    CHECK(v && json_int(json_object_get(v, "id")) == 2 &&
                    !strcmp(json_string(json_array_get(res, 1)), "abcdef01") &&
                    json_int(json_array_get(res, 2)) == 8,
            "the channel answers subscribe: extranonce1 = prefix, extranonce2 = 8 bytes");
    json_free(v);
    v        = pop(s);
    double d = json_number(json_array_get(json_object_get(v, "params"), 0));
    CHECK(v && !strcmp(json_string(json_object_get(v, "method")), "mining.set_difficulty") &&
                    d > 1.5258e-5 && d < 1.5259e-5,
            "the channel's target 2^240 becomes difficulty 65535/2^32");
    json_free(v);

    sv2_on_sv1_line(s, "{\"id\":3,\"method\":\"mining.authorize\",\"params\":[\"w.1\",\"x\"]}", out,
            NULL);
    v = pop(s);
    CHECK(is_reply(v, 3, 1), "mining.authorize is answered true");
    json_free(v);

    feed_job(s, 9, 1, 0);
    CHECK(sv2_pop_line(s, line, sizeof line) == 0, "a future job waits for its SetNewPrevHash");
    feed_prev(s, 9);
    v = pop(s);
    CHECK(v && !strcmp(json_string(json_object_get(v, "method")), "mining.set_version_mask") &&
                    !strcmp(json_string(json_array_get(json_object_get(v, "params"), 0)),
                            "1fffe000"),
            "version rolling allowed: the mask is announced");
    json_free(v);
    v                   = pop(s);
    const json_value *p = json_object_get(v, "params");
    CHECK(v && !strcmp(json_string(json_object_get(v, "method")), "mining.notify") &&
                    !strcmp(json_string(json_array_get(p, 0)), "9") &&
                    !strncmp(json_string(json_array_get(p, 1)), "0302010007060504", 16) &&
                    !strcmp(json_string(json_array_get(p, 2)), "010203") &&
                    !strcmp(json_string(json_array_get(p, 3)), "feff") &&
                    json_array_size(json_array_get(p, 4)) == 1 &&
                    !strcmp(json_string(json_array_get(p, 5)), "20000000") &&
                    !strcmp(json_string(json_array_get(p, 6)), "1d00ffff") &&
                    !strcmp(json_string(json_array_get(p, 7)), "5f000000") &&
                    json_bool(json_array_get(p, 8)) == 1,
            "SetNewPrevHash activates the job as a clean notify (prevhash words reversed)");
    json_free(v);

    feed_job(s, 10, 0, 0x5f000010);
    v = pop(s);
    p = json_object_get(v, "params");
    CHECK(v && !strcmp(json_string(json_array_get(p, 0)), "10") &&
                    !strcmp(json_string(json_array_get(p, 7)), "5f000010") &&
                    json_bool(json_array_get(p, 8)) == 0,
            "a job for the current block is a non-clean notify at its min_ntime");
    json_free(v);

    f_count = 0;
    sv2_on_sv1_line(s,
            "{\"id\":42,\"method\":\"mining.submit\",\"params\":[\"w.1\",\"9\","
            "\"0000000000000001\",\"5f000000\",\"12345678\",\"00006000\"]}",
            out, NULL);
    CHECK(f_count == 1 && f_type == SV2_MSG_SUBMIT_EXTENDED && f_ext == SV2_CHANNEL_BIT &&
                    rd32(f_p) == 5 && rd32(f_p + 4) == 1 && rd32(f_p + 8) == 9 &&
                    rd32(f_p + 12) == 0x12345678 && rd32(f_p + 16) == 0x5f000000 &&
                    rd32(f_p + 20) == 0x20006000 && f_p[24] == 8 && f_p[32] == 1,
            "mining.submit becomes SubmitSharesExtended (rolled version, extranonce)");
    sv2_on_sv1_line(s,
            "{\"id\":43,\"method\":\"mining.submit\",\"params\":[\"w.1\",\"10\","
            "\"0000000000000002\",\"5f000010\",\"00000001\"]}",
            out, NULL);
    CHECK(rd32(f_p + 4) == 2 && rd32(f_p + 20) == 0x20000000, "no version bits: the job's version");
    sv2_on_sv1_line(s,
            "{\"id\":44,\"method\":\"mining.submit\",\"params\":[\"w.1\",\"10\","
            "\"0000000000000003\",\"5f000010\",\"00000002\"]}",
            out, NULL);

    uint8_t er[] = { 5, 0, 0, 0, 2, 0, 0, 0, 5, 's', 't', 'a', 'l', 'e' };
    frame(s, SV2_MSG_SUBMIT_ERROR, er, sizeof er);
    v = pop(s);
    CHECK(is_reply(v, 43, 0) && strstr(line, "stale"), "SubmitShares.Error rejects that share");
    json_free(v);
    uint8_t okm[20] = { 5, 0, 0, 0, 3, 0, 0, 0, 2 };
    frame(s, SV2_MSG_SUBMIT_SUCCESS, okm, sizeof okm);
    v = pop(s);
    CHECK(is_reply(v, 42, 1), "SubmitShares.Success up to 3 accepts share 1...");
    json_free(v);
    v = pop(s);
    CHECK(is_reply(v, 44, 1), "...and share 3, in order");
    json_free(v);
    CHECK(sv2_pop_line(s, line, sizeof line) == 0, "...and nothing else");

    f_count = 0;
    sv2_on_sv1_line(s,
            "{\"id\":45,\"method\":\"mining.submit\",\"params\":[\"w.1\",\"77\","
            "\"0000000000000004\",\"5f000010\",\"00000003\"]}",
            out, NULL);
    v = pop(s);
    CHECK(f_count == 0 && is_reply(v, 45, 0), "a share for an unknown job is refused here");
    json_free(v);
    sv2_on_sv1_line(s,
            "{\"id\":46,\"method\":\"mining.submit\",\"params\":[\"w.1\",\"10\","
            "\"00\",\"5f000010\",\"00000003\"]}",
            out, NULL);
    v = pop(s);
    CHECK(f_count == 0 && is_reply(v, 46, 0), "a wrong-sized extranonce2 is refused here");
    json_free(v);

    uint8_t xp[] = { 5, 0, 0, 0, 2, 0x11, 0x22 };
    frame(s, SV2_MSG_SET_EXTRANONCE_PREFIX, xp, sizeof xp);
    v = pop(s);
    p = json_object_get(v, "params");
    CHECK(v && !strcmp(json_string(json_object_get(v, "method")), "mining.set_extranonce") &&
                    !strcmp(json_string(json_array_get(p, 0)), "1122") &&
                    json_int(json_array_get(p, 1)) == 8,
            "SetExtranoncePrefix becomes mining.set_extranonce");
    json_free(v);

    char    err[160];
    uint8_t cl[] = { 5, 0, 0, 0, 3, 'b', 'y', 'e' };
    CHECK(sv2_on_frame(s, 0, SV2_MSG_CLOSE_CHANNEL, cl, sizeof cl, err, sizeof err) != 0 &&
                    strstr(err, "closed"),
            "CloseChannel ends the session");
    sv2_free(s);
}

static void test_borrow(void)
{
    sv2_session *s = sv2_new("w.2", 6e12f);
    json_value  *v;
    sv2_on_sv1_line(s, "{\"id\":2,\"method\":\"mining.subscribe\",\"params\":[]}", out, NULL);
    feed_open(s, NULL, 0, 8);
    v                     = pop(s);
    const json_value *res = json_object_get(v, "result");
    CHECK(v && !strcmp(json_string(json_array_get(res, 1)), "00") &&
                    json_int(json_array_get(res, 2)) == 7,
            "an empty extranonce_prefix lends extranonce1 one byte (00, size 7)");
    json_free(v);
    json_free(pop(s));
    feed_job(s, 1, 1, 0);
    feed_prev(s, 1);
    sv2_on_sv1_line(s,
            "{\"id\":9,\"method\":\"mining.submit\",\"params\":[\"w.2\",\"1\","
            "\"0102030405060a\",\"5f000000\",\"00000001\"]}",
            out, NULL);
    CHECK(f_type == SV2_MSG_SUBMIT_EXTENDED && f_p[24] == 8 && f_p[25] == 0 && f_p[26] == 1 &&
                    f_p[32] == 0x0a,
            "...and puts it back in front of the extranonce on submit");
    sv2_free(s);

    s = sv2_new("w.3", 6e12f);
    sv2_on_sv1_line(s, "{\"id\":2,\"method\":\"mining.subscribe\",\"params\":[]}", out, NULL);
    uint8_t ee[] = { 2, 0, 0, 0, 12, 'u', 'n', 'k', 'n', 'o', 'w', 'n', '-', 'u', 's', 'e', 'r' };
    char    err[160];
    CHECK(sv2_on_frame(s, 0, SV2_MSG_OPEN_CHANNEL_ERROR, ee, sizeof ee, err, sizeof err) != 0 &&
                    strstr(err, "unknown-user"),
            "a refused channel ends the session with the pool's code");
    sv2_free(s);
}

int main(void)
{
    printf("authority key\n");
    test_authority();
    printf("frames\n");
    test_frames();
    printf("setup\n");
    test_setup();
    printf("session\n");
    test_session();
    printf("borrowed byte, refused channel\n");
    test_borrow();
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}

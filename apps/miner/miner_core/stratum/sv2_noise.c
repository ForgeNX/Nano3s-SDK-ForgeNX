// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026, ForgeNX.
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * The SV2 Noise_NX handshake, initiator side, step for step as the Stratum
 * Reference Implementation's noise-sv2 (initiator.rs, handshake.rs) does it:
 *
 *   -> e                              (64-byte EllSwift ephemeral key)
 *   <- e, ee, s, es, SIGNATURE        (64 + 80 + 90 = 234 bytes)
 *
 * then (k1, k2) = HKDF(ck, ""): k1 encrypts what the miner sends, k2 what it
 * receives. ECDH is BIP-324's EllSwift x-only ECDH with its tagged hash.
 */

#include "sv2_noise.h"

#include <secp256k1.h>
#include <secp256k1_ellswift.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <stdio.h>
#include <string.h>

/* SHA256("Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256") */
static const char PROTOCOL_NAME[] = "Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256";

typedef struct {
    uint8_t    h[32];
    uint8_t    ck[32];
    int        has_key;
    sv2_cipher c;
} hs_state;

static void sha256(const void *a, size_t alen, const void *b, size_t blen, uint8_t out[32])
{
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    unsigned    n  = 32;
    EVP_DigestInit_ex(md, EVP_sha256(), NULL);
    if (alen)
        EVP_DigestUpdate(md, a, alen);
    if (blen)
        EVP_DigestUpdate(md, b, blen);
    EVP_DigestFinal_ex(md, out, &n);
    EVP_MD_CTX_free(md);
}

static void hmac256(const uint8_t key[32], const void *data, size_t len, uint8_t out[32])
{
    unsigned n = 32;
    HMAC(EVP_sha256(), key, 32, data, len, out, &n);
}

/* Noise HKDF with two outputs. */
static void hkdf2(const uint8_t ck[32], const uint8_t *ikm, size_t ikm_len, uint8_t o1[32],
        uint8_t o2[32])
{
    uint8_t temp[32], buf[33];
    hmac256(ck, ikm, ikm_len, temp);
    uint8_t one = 0x01;
    hmac256(temp, &one, 1, o1);
    memcpy(buf, o1, 32);
    buf[32] = 0x02;
    hmac256(temp, buf, 33, o2);
}

static void nonce12(uint64_t n, uint8_t out[12])
{
    memset(out, 0, 4);
    for (int i = 0; i < 8; i++)
        out[4 + i] = (uint8_t)(n >> (8 * i));
}

static int aead(int enc, sv2_cipher *c, const uint8_t *ad, size_t ad_len, const uint8_t *in,
        size_t len, uint8_t *out)
{
    uint8_t         iv[12];
    int             ok = 0, n = 0;
    EVP_CIPHER_CTX *x = EVP_CIPHER_CTX_new();
    if (!x)
        return -1;
    nonce12(c->n, iv);
    if (enc) {
        ok = EVP_EncryptInit_ex(x, EVP_chacha20_poly1305(), NULL, c->key, iv) == 1 &&
                (!ad_len || EVP_EncryptUpdate(x, NULL, &n, ad, (int)ad_len) == 1) &&
                (!len || EVP_EncryptUpdate(x, out, &n, in, (int)len) == 1) &&
                EVP_EncryptFinal_ex(x, out + len, &n) == 1 &&
                EVP_CIPHER_CTX_ctrl(x, EVP_CTRL_AEAD_GET_TAG, SV2_MAC_LEN, out + len) == 1;
    } else if (len >= SV2_MAC_LEN) {
        size_t pl = len - SV2_MAC_LEN;
        ok        = EVP_DecryptInit_ex(x, EVP_chacha20_poly1305(), NULL, c->key, iv) == 1 &&
                EVP_CIPHER_CTX_ctrl(x, EVP_CTRL_AEAD_SET_TAG, SV2_MAC_LEN, (void *)(in + pl)) ==
                        1 &&
                (!ad_len || EVP_DecryptUpdate(x, NULL, &n, ad, (int)ad_len) == 1) &&
                (!pl || EVP_DecryptUpdate(x, out, &n, in, (int)pl) == 1) &&
                EVP_DecryptFinal_ex(x, out + pl, &n) == 1;
    }
    EVP_CIPHER_CTX_free(x);
    if (!ok)
        return -1;
    c->n++;
    return 0;
}

int sv2_seal(sv2_cipher *c, const uint8_t *in, size_t len, uint8_t *out)
{
    return aead(1, c, NULL, 0, in, len, out);
}

int sv2_open(sv2_cipher *c, const uint8_t *in, size_t len, uint8_t *out)
{
    return aead(0, c, NULL, 0, in, len, out);
}

static void mix_hash(hs_state *s, const void *data, size_t len)
{
    uint8_t h[32];
    sha256(s->h, 32, data, len, h);
    memcpy(s->h, h, 32);
}

static void mix_key(hs_state *s, const uint8_t ikm[32])
{
    uint8_t ck[32], k[32];
    hkdf2(s->ck, ikm, 32, ck, k);
    memcpy(s->ck, ck, 32);
    memcpy(s->c.key, k, 32);
    s->c.n     = 0;
    s->has_key = 1;
}

/* DecryptAndHash: open with AD = h, then mix the ciphertext into h. */
static int decrypt_and_hash(hs_state *s, const uint8_t *in, size_t len, uint8_t *out)
{
    if (!s->has_key || aead(0, &s->c, s->h, 32, in, len, out) != 0)
        return -1;
    mix_hash(s, in, len);
    return 0;
}

static void fail(char *err, size_t cap, const char *why)
{
    if (err && cap)
        snprintf(err, cap, "%s", why);
}

int sv2_handshake(sv2_write_fn wr, sv2_read_fn rd, void *io, const uint8_t *authority, uint32_t now,
        sv2_cipher *send, sv2_cipher *recv, char *err, size_t err_cap)
{
    int                rc  = -1;
    secp256k1_context *ctx = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
    uint8_t            seed[32], sk[32], aux[32], e[SV2_ELLSWIFT_LEN];
    uint8_t            msg[SV2_HS_REPLY_LEN], rs[SV2_ELLSWIFT_LEN], cert[SV2_CERT_LEN], dh[32];
    hs_state           s;

    memset(&s, 0, sizeof s);
    if (!ctx) {
        fail(err, err_cap, "no secp256k1 context");
        return -1;
    }
    if (RAND_bytes(seed, 32) != 1 || !secp256k1_context_randomize(ctx, seed)) {
        fail(err, err_cap, "no randomness");
        goto out;
    }

    /* ck = SHA256(protocol name), h = SHA256(ck) */
    sha256(PROTOCOL_NAME, strlen(PROTOCOL_NAME), NULL, 0, s.ck);
    sha256(s.ck, 32, NULL, 0, s.h);

    /* -> e: MixHash(e), EncryptAndHash([]) with no key yet: MixHash([]) */
    do {
        if (RAND_bytes(sk, 32) != 1 || RAND_bytes(aux, 32) != 1) {
            fail(err, err_cap, "no randomness");
            goto out;
        }
    } while (!secp256k1_ellswift_create(ctx, e, sk, aux));
    mix_hash(&s, e, sizeof e);
    mix_hash(&s, NULL, 0);
    if (wr(io, e, sizeof e) != 0) {
        fail(err, err_cap, "could not send the handshake");
        goto out;
    }

    if (rd(io, msg, sizeof msg) != 0) {
        fail(err, err_cap, "pool did not answer the handshake (is it an SV2 port?)");
        goto out;
    }
    const uint8_t *re = msg;

    /* <- e, ee */
    mix_hash(&s, re, SV2_ELLSWIFT_LEN);
    if (!secp256k1_ellswift_xdh(ctx, dh, e, re, sk, 0, secp256k1_ellswift_xdh_hash_function_bip324,
                NULL)) {
        fail(err, err_cap, "handshake key exchange failed");
        goto out;
    }
    mix_key(&s, dh);

    /* s, es */
    if (decrypt_and_hash(&s, msg + SV2_ELLSWIFT_LEN, SV2_ELLSWIFT_LEN + SV2_MAC_LEN, rs) != 0) {
        fail(err, err_cap, "could not decrypt the pool's key (not an SV2 pool?)");
        goto out;
    }
    if (!secp256k1_ellswift_xdh(ctx, dh, e, rs, sk, 0, secp256k1_ellswift_xdh_hash_function_bip324,
                NULL)) {
        fail(err, err_cap, "handshake key exchange failed");
        goto out;
    }
    mix_key(&s, dh);

    /* SIGNATURE: the pool's certificate */
    if (decrypt_and_hash(&s, msg + 2 * SV2_ELLSWIFT_LEN + SV2_MAC_LEN, SV2_CERT_LEN + SV2_MAC_LEN,
                cert) != 0) {
        fail(err, err_cap, "could not decrypt the pool's certificate");
        goto out;
    }
    if (authority) {
        secp256k1_pubkey       spk;
        secp256k1_xonly_pubkey sx, auth;
        uint8_t                sx32[32], digest[32];
        uint32_t valid_from = (uint32_t)cert[2] | (uint32_t)cert[3] << 8 | (uint32_t)cert[4] << 16 |
                (uint32_t)cert[5] << 24;
        uint32_t not_after = (uint32_t)cert[6] | (uint32_t)cert[7] << 8 | (uint32_t)cert[8] << 16 |
                (uint32_t)cert[9] << 24;
        if (!secp256k1_ellswift_decode(ctx, &spk, rs) ||
                !secp256k1_xonly_pubkey_from_pubkey(ctx, &sx, NULL, &spk) ||
                !secp256k1_xonly_pubkey_serialize(ctx, sx32, &sx) ||
                !secp256k1_xonly_pubkey_parse(ctx, &auth, authority)) {
            fail(err, err_cap, "bad pool key or authority key");
            goto out;
        }
        sha256(cert, 10, sx32, 32, digest);
        if (!secp256k1_schnorrsig_verify(ctx, cert + 10, digest, 32, &auth)) {
            fail(err, err_cap, "pool's certificate is not signed by the authority key in the URL");
            goto out;
        }
        /* A clock that's still at 1970 (no time yet) can't judge the window. */
        if (now > 1600000000u &&
                ((uint64_t)now + SV2_CERT_GRACE_S < valid_from ||
                        (uint64_t)now > (uint64_t)not_after + SV2_CERT_GRACE_S)) {
            fail(err, err_cap, "pool's certificate is out of date (check the miner's clock)");
            goto out;
        }
    }

    uint8_t k1[32], k2[32];
    hkdf2(s.ck, NULL, 0, k1, k2);
    memcpy(send->key, k1, 32);
    send->n = 0;
    memcpy(recv->key, k2, 32);
    recv->n = 0;
    rc      = 0;

out:
    memset(sk, 0, sizeof sk);
    memset(&s, 0, sizeof s);
    secp256k1_context_destroy(ctx);
    return rc;
}

size_t sv2_frame_wire_len(size_t len)
{
    size_t chunks = (len + SV2_CHUNK_PLAIN - 1) / SV2_CHUNK_PLAIN;
    return SV2_ENC_HDR_LEN + len + chunks * SV2_MAC_LEN;
}

int sv2_frame_seal(sv2_cipher *c, uint16_t ext, uint8_t type, const uint8_t *payload, size_t len,
        uint8_t *out)
{
    uint8_t hdr[SV2_FRAME_HDR_LEN] = {
        (uint8_t)ext,
        (uint8_t)(ext >> 8),
        type,
        (uint8_t)len,
        (uint8_t)(len >> 8),
        (uint8_t)(len >> 16),
    };
    if (len > 0xffffff || sv2_seal(c, hdr, sizeof hdr, out) != 0)
        return -1;
    out += SV2_ENC_HDR_LEN;
    for (size_t off = 0; off < len;) {
        size_t n = len - off < SV2_CHUNK_PLAIN ? len - off : SV2_CHUNK_PLAIN;
        if (sv2_seal(c, payload + off, n, out) != 0)
            return -1;
        out += n + SV2_MAC_LEN;
        off += n;
    }
    return 0;
}

int sv2_authority_decode(const char *b58, uint8_t key[SV2_AUTHORITY_LEN])
{
    static const char ALPHA[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    uint8_t           bin[64];
    size_t            n = 0; /* bytes used in bin, big-endian */

    if (!b58 || !*b58 || strlen(b58) > 80)
        return -1;
    memset(bin, 0, sizeof bin);
    for (const char *p = b58; *p; p++) {
        const char *at = strchr(ALPHA, *p);
        if (!at || !*p)
            return -1;
        unsigned carry = (unsigned)(at - ALPHA);
        for (size_t i = 0; i < n; i++) {
            carry += (unsigned)bin[sizeof bin - 1 - i] * 58u;
            bin[sizeof bin - 1 - i] = (uint8_t)carry;
            carry >>= 8;
        }
        while (carry) {
            if (n == sizeof bin)
                return -1;
            bin[sizeof bin - 1 - n++] = (uint8_t)carry;
            carry >>= 8;
        }
    }
    for (const char *p = b58; *p == '1'; p++)
        n++; /* leading '1's are leading zero bytes */
    /* 0x01 0x00 || key(32) || checksum(4) */
    if (n != 38)
        return -1;
    const uint8_t *d = bin + sizeof bin - 38;
    uint8_t        h1[32], h2[32];
    sha256(d, 34, NULL, 0, h1);
    sha256(h1, 32, NULL, 0, h2);
    if (d[0] != 0x01 || d[1] != 0x00 || memcmp(h2, d + 34, 4) != 0)
        return -1;
    memcpy(key, d + 2, SV2_AUTHORITY_LEN);
    return 0;
}

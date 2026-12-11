/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2026, ForgeNX.
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * Stratum V2 transport security: the Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256
 * handshake (sv2-spec 04-Protocol-Security.md) from the miner's side, and the
 * encrypted frame format that follows it. Crypto: secp256k1 (EllSwift, BIP-340)
 * from third_party/secp256k1, ChaCha20-Poly1305 / SHA-256 / HMAC from OpenSSL.
 */

#ifndef SV2_NOISE_H
#define SV2_NOISE_H

#include <stddef.h>
#include <stdint.h>

#define SV2_MAC_LEN      16
#define SV2_ELLSWIFT_LEN 64
#define SV2_CERT_LEN     74 /* version(2) valid_from(4) not_valid_after(4) signature(64) */
#define SV2_HS_REPLY_LEN \
    (SV2_ELLSWIFT_LEN + SV2_ELLSWIFT_LEN + SV2_MAC_LEN + SV2_CERT_LEN + SV2_MAC_LEN)
#define SV2_FRAME_HDR_LEN 6
#define SV2_ENC_HDR_LEN   (SV2_FRAME_HDR_LEN + SV2_MAC_LEN) /* 22 */
#define SV2_CHUNK_MAX     65535                             /* encrypted chunk, MAC included */
#define SV2_CHUNK_PLAIN   (SV2_CHUNK_MAX - SV2_MAC_LEN)     /* 65519 */
#define SV2_AUTHORITY_LEN 32                                /* x-only public key */
#define SV2_CERT_GRACE_S  60 /* clock slack either side of the certificate's window */

/* One direction of ChaCha20-Poly1305; the nonce counts messages. */
typedef struct {
    uint8_t  key[32];
    uint64_t n;
} sv2_cipher;

/* Raw byte I/O for the handshake: both return 0 once all len bytes moved. */
typedef int (*sv2_write_fn)(void *io, const void *buf, size_t len);
typedef int (*sv2_read_fn)(void *io, void *buf, size_t len);

/*
 * Runs the handshake as the initiator. With authority non-NULL the pool's
 * certificate must be signed by that x-only key and valid at now (unix
 * seconds); with NULL it is decrypted but not checked. On success fills the
 * two transport ciphers and returns 0; on failure writes why to err.
 */
int sv2_handshake(sv2_write_fn wr, sv2_read_fn rd, void *io, const uint8_t *authority, uint32_t now,
        sv2_cipher *send, sv2_cipher *recv, char *err, size_t err_cap);

/* AEAD with this cipher's next nonce; out holds len + SV2_MAC_LEN bytes. */
int sv2_seal(sv2_cipher *c, const uint8_t *in, size_t len, uint8_t *out);
/* Opens len bytes (MAC included) into out (len - SV2_MAC_LEN bytes). */
int sv2_open(sv2_cipher *c, const uint8_t *in, size_t len, uint8_t *out);

/* Bytes on the wire for a frame payload of len bytes, header included. */
size_t sv2_frame_wire_len(size_t len);
/* Encrypts one frame into out (sv2_frame_wire_len(len) bytes). */
int sv2_frame_seal(sv2_cipher *c, uint16_t ext, uint8_t type, const uint8_t *payload, size_t len,
        uint8_t *out);

/*
 * Pool authority keys come as Base58Check(0x01 0x00 || 32-byte x-only key),
 * e.g. a Bitaxe's sv2_auth_pk. Returns 0 and the key, or -1.
 */
int sv2_authority_decode(const char *b58, uint8_t key[SV2_AUTHORITY_LEN]);

#endif /* SV2_NOISE_H */

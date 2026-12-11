/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2026, ForgeNX.
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * Stratum V2 Mining Protocol on an extended channel, presented to the rest of
 * the miner as Stratum V1. The SV1 client (sv1.c) sends its usual JSON lines;
 * this turns them into SV2 messages, and turns the pool's SV2 messages back
 * into the SV1 lines sv1_feed_line() already understands:
 *
 *   mining.configure           answered here (BIP-320 bits 13..28)
 *   mining.subscribe           OpenExtendedMiningChannel; its Success answers it
 *                              (extranonce_prefix = extranonce1, extranonce_size
 *                              = extranonce2 size) and its target becomes
 *                              mining.set_difficulty
 *   mining.authorize           answered here (the channel carries the worker)
 *   mining.extranonce.subscribe  answered here (SV2 always has it)
 *   mining.submit              SubmitSharesExtended; SubmitShares.Success/Error
 *                              answer it
 *   NewExtendedMiningJob + SetNewPrevHash  -> mining.notify
 *   SetTarget -> mining.set_difficulty, SetExtranoncePrefix -> mining.set_extranonce
 *
 * An extended channel's coinbase is prefix || extranonce_prefix || extranonce
 * || suffix, which is SV1's coinb1 || extranonce1 || extranonce2 || coinb2, and
 * its merkle path, version, nbits and ntime map one to one, so the miner's
 * work, share and header code runs unchanged.
 *
 * Thread safety: sv2_on_sv1_line (the mining thread's submits) and
 * sv2_on_frame / sv2_pop_line (the stratum thread) may run at the same time.
 */

#ifndef SV2_H
#define SV2_H

#include <stddef.h>
#include <stdint.h>

#define SV2_PROTOCOL_VERSION 2
#define SV2_EXT_MINING       0x0000
#define SV2_CHANNEL_BIT      0x8000

#define SV2_MSG_SETUP_CONNECTION         0x00
#define SV2_MSG_SETUP_CONNECTION_SUCCESS 0x01
#define SV2_MSG_SETUP_CONNECTION_ERROR   0x02
#define SV2_MSG_CHANNEL_ENDPOINT_CHANGED 0x03
#define SV2_MSG_RECONNECT                0x04
#define SV2_MSG_OPEN_CHANNEL_ERROR       0x12
#define SV2_MSG_OPEN_EXTENDED            0x13
#define SV2_MSG_OPEN_EXTENDED_SUCCESS    0x14
#define SV2_MSG_CLOSE_CHANNEL            0x18
#define SV2_MSG_SET_EXTRANONCE_PREFIX    0x19
#define SV2_MSG_SUBMIT_EXTENDED          0x1B
#define SV2_MSG_SUBMIT_SUCCESS           0x1C
#define SV2_MSG_SUBMIT_ERROR             0x1D
#define SV2_MSG_NEW_EXTENDED_JOB         0x1F
#define SV2_MSG_SET_NEW_PREV_HASH        0x20
#define SV2_MSG_SET_TARGET               0x21

#define SV2_FLAG_REQUIRES_VERSION_ROLLING (1u << 2)
#define SV2_VERSION_MASK                  0x1fffe000u /* BIP-320, as sv1.h */
#define SV2_MIN_EXTRANONCE                4           /* extranonce2 bytes asked for */

typedef struct sv2_session sv2_session;

/* Sends one SV2 frame; returns 0 on success. */
typedef int (*sv2_frame_out)(void *ctx, uint16_t ext, uint8_t type, const uint8_t *p, size_t n);

/* user is the worker (pool user); hashrate the nominal H/s the channel asks for. */
sv2_session *sv2_new(const char *user, float hashrate);
void         sv2_free(sv2_session *s);

/* SetupConnection payload into buf; returns its length, or 0 if it doesn't fit. */
size_t sv2_setup_connection(uint8_t *buf, size_t cap, const char *host, uint16_t port,
        const char *vendor, const char *hardware, const char *firmware, const char *device);
/*
 * Reads the pool's answer to SetupConnection: 0 on Success, -1 on Error or
 * anything else (why in err).
 */
int sv2_setup_reply(uint8_t type, const uint8_t *p, size_t n, char *err, size_t err_cap);

/* One outgoing SV1 line; frames go out through out. 0, or -1 if a send failed. */
int sv2_on_sv1_line(sv2_session *s, const char *line, sv2_frame_out out, void *ctx);
/*
 * One frame from the pool. 0, or -1 when the session must end (the pool
 * refused the channel, closed it or asked for a reconnect; why in err).
 */
int sv2_on_frame(sv2_session *s, uint16_t ext, uint8_t type, const uint8_t *p, size_t n, char *err,
        size_t err_cap);
/*
 * The next SV1 line for the miner: its length, 0 when there is none, or -1
 * when it doesn't fit in cap (it is dropped).
 */
int sv2_pop_line(sv2_session *s, char *buf, size_t cap);

#endif /* SV2_H */

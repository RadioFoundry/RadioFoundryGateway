// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A P25, NXDN or D-STAR repeater with no network, on an MMDVM modem in that mode: each frame the modem hears goes
 * back to it to send, as heard. The input's NAC or RAN, its status symbols and any bit errors pass through; nothing is
 * decoded but the P25 NID's NAC and DUID and the D-STAR header. On one frequency (a simplex modem), a D-STAR parrot:
 * the call is held and played back once it ends. No I/O. Rust only (rust/src/mrelay.rs): there with RDOF_RUST.
 */
#ifndef RDOF_MRELAY_H
#define RDOF_MRELAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDOF_P25_DUID_HDU 0x0
#define RDOF_P25_DUID_TDU 0x3
#define RDOF_P25_DUID_LDU1 0x5
#define RDOF_P25_DUID_TSDU 0x7
#define RDOF_P25_DUID_LDU2 0xA
#define RDOF_P25_DUID_PDU 0xC
#define RDOF_P25_DUID_TDULC 0xF

/* A D-STAR header's and voice frame's bytes, as the modem passes them (rdof/mmdvm.h). */
#define RDOF_DSTAR_HEADER_BYTES 41
#define RDOF_DSTAR_FRAME_BYTES 12
/* The parrot's playback: it starts this long after the call ends (the radio back on receive), a voice frame every
 * 20 ms, handed to the modem up to RDOF_MRELAY_LEAD_S ahead. */
#define RDOF_MRELAY_PARROT_DELAY_S 1.0
#define RDOF_MRELAY_LEAD_S 0.2

typedef struct {
    int mode;     /* RDOF_MODE_P25, RDOF_MODE_NXDN or RDOF_MODE_DSTAR (rdof/mmdvm.h) */
    bool in_call; /* frames heard since the last end */
    int64_t frames, lost, calls;
    /* a D-STAR parrot (rdof_mrelay_init_parrot): the call's frames as {command, length, bytes} in store */
    uint8_t *store;    /* NULL: a relay */
    size_t cap, used;  /* store's bytes, and those holding the call */
    size_t play;       /* the next frame to play back (an offset into store) */
    int64_t play_k;    /* frames played back of this call */
    double play_t0;    /* when the playback starts (the caller's clock); 0: not set yet */
    bool pending;      /* a held call waits to be played back */
    bool playing;
    int64_t played;    /* frames played back, all calls */
    int64_t dropped;   /* frames that didn't fit in store */
} rdof_mrelay_t;

/* What one frame from the modem was, or what to send. */
typedef struct {
    int duid;   /* P25: the NID's DUID; -1: none (NXDN, D-STAR, a loss) */
    int nac;    /* P25: the NID's NAC as heard (no error correction); -1: none */
    int rssi;   /* the modem's raw RSSI; -1: none */
    bool lost;  /* the modem lost the signal */
    bool start; /* the first frame relayed since the last end: the transmitter keys */
    bool end;   /* a terminator (P25 TDU, TDULC; D-STAR EOT) or a loss ended a call */
    bool send;  /* hand the frame written to the modem (a D-STAR EOT has no payload) */
} rdof_mrelay_heard_t;

/* A D-STAR header's fields. The callsigns as sent (space padded), printable ASCII ('?' for anything else, '"' and
 * '\\' included), NUL terminated. */
typedef struct {
    uint8_t flags[3];
    char rpt2[9], rpt1[9], ur[9], my[9], sfx[5];
    uint16_t crc;   /* as sent */
    bool crc_ok;    /* CRC-CCITT over the first 39 bytes, as the header's own */
} rdof_dstar_header_t;

void rdof_mrelay_init(rdof_mrelay_t *r, int mode);
/* A D-STAR parrot on one frequency: store (cap bytes, the caller's, kept until it's done) holds a call. */
void rdof_mrelay_init_parrot(rdof_mrelay_t *r, uint8_t *store, size_t cap);

/* A frame the modem heard: its command and payload (rdof_modem_t.on_frame). Writes the frame to hand back to the
 * modem, *out_cmd and out (*out_len bytes; cap 256 is enough) when h->send, and what it was. A parrot sends nothing
 * here (rdof_mrelay_next plays it back). False: not a frame of this relay's mode, or too short (nothing written). */
bool rdof_mrelay_heard(rdof_mrelay_t *r, uint8_t cmd, const uint8_t *p, size_t len, uint8_t *out_cmd, uint8_t *out,
                       size_t cap, size_t *out_len, rdof_mrelay_heard_t *h);

/* A parrot's playback at now (seconds, any steady clock): true with the next frame due (as rdof_mrelay_heard writes
 * one; h->start at the first, h->end at the closing EOT); false: none due. Call it until false. */
bool rdof_mrelay_next(rdof_mrelay_t *r, double now, uint8_t *out_cmd, uint8_t *out, size_t cap, size_t *out_len,
                      rdof_mrelay_heard_t *h);

/* A D-STAR header (RDOF_MMDVM_DSTAR_HEADER's payload, at least 41 bytes): false when too short. */
bool rdof_dstar_header(const uint8_t *p, size_t len, rdof_dstar_header_t *h);

#ifdef __cplusplus
}
#endif

#endif

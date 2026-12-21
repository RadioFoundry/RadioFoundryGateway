// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A P25, NXDN, D-STAR or YSF repeater with no network, on an MMDVM modem in that mode: each frame the modem hears
 * goes back to it to send, as heard. The modem's own firmware demodulates and modulates; the input's NAC or RAN, its
 * status symbols and any bit errors pass through; nothing is decoded but the P25 NID's NAC and DUID and the D-STAR
 * header. On one frequency (a simplex modem), a parrot: the call is held and played back once it ends. No I/O. Rust
 * only (rust/src/mrelay.rs): there with RDOF_RUST.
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
/* The parrot's playback: it starts this long after the call ends (the radio back on receive), a frame each frame's
 * air time (D-STAR 20 ms, YSF 100 ms, NXDN 80 ms, P25 180 ms), handed to the modem up to RDOF_MRELAY_LEAD_S ahead. */
#define RDOF_MRELAY_PARROT_DELAY_S 1.0
#define RDOF_MRELAY_LEAD_S 0.2

typedef struct {
    int mode;     /* RDOF_MODE_P25, _NXDN, _DSTAR or _YSF (rdof/mmdvm.h) */
    bool in_call; /* frames heard since the last end */
    int64_t frames, lost, calls;
    /* a parrot (rdof_mrelay_init_parrot): the call's frames as {command, length, bytes} in store */
    uint8_t *store;    /* NULL: a relay */
    size_t cap, used;  /* store's bytes, and those holding the call */
    size_t play;       /* the next frame to play back (an offset into store) */
    int64_t play_k;    /* frames played back of this call */
    double play_t0;    /* when the playback starts (the caller's clock); 0: not set yet */
    bool pending;      /* a held call waits to be played back */
    bool playing;
    int64_t played;    /* frames played back, all calls */
    int64_t dropped;   /* frames that didn't fit in store */
    int32_t repeat;    /* times more a loaded sequence plays, in the same key-up (rdof_mrelay_load) */
    double play_air;   /* the playback's air time before its last frame handed over (s) */
    double last_air;   /* that last frame's air time */
    double play_end;   /* when the last playback's last frame ends on the air (the caller's clock; 0: none yet) */
} rdof_mrelay_t;

/* What one frame from the modem was, or what to send. */
typedef struct {
    int duid;   /* P25: the NID's DUID; -1: none (NXDN, D-STAR, a loss) */
    int nac;    /* P25: the NID's NAC as heard (no error correction); -1: none */
    int rssi;   /* the modem's raw RSSI; -1: none */
    bool lost;  /* the modem lost the signal */
    bool start; /* the first frame relayed since the last end: the transmitter keys */
    bool end;   /* a terminator (P25 TDU, TDULC; D-STAR EOT) or a loss ended a call; a playback's end */
    bool send;  /* hand the frame written to the modem (a D-STAR EOT has no payload; a YSF playback's end: nothing) */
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
/* A parrot in mode on one frequency: store (cap bytes, the caller's, kept until it's done) holds a call. */
void rdof_mrelay_init_parrot(rdof_mrelay_t *r, int mode, uint8_t *store, size_t cap);

/* A frame the modem heard: its command and payload (rdof_modem_t.on_frame). Writes the frame to hand back to the
 * modem, *out_cmd and out (*out_len bytes; cap 256 is enough) when h->send, and what it was. A parrot sends nothing
 * here (rdof_mrelay_next plays it back). False: not a frame of this relay's mode, or too short (nothing written). */
bool rdof_mrelay_heard(rdof_mrelay_t *r, uint8_t cmd, const uint8_t *p, size_t len, uint8_t *out_cmd, uint8_t *out,
                       size_t cap, size_t *out_len, rdof_mrelay_heard_t *h);

/* A parrot's playback at now (seconds, any steady clock): true with the next frame due (as rdof_mrelay_heard writes
 * one, h->send; h->start at the first, h->end at the end: D-STAR's EOT to send, or nothing); false: none due. Call
 * it until false. */
bool rdof_mrelay_next(rdof_mrelay_t *r, double now, uint8_t *out_cmd, uint8_t *out, size_t cap, size_t *out_len,
                      rdof_mrelay_heard_t *h);

/* Whole frames of mode's air (RDOF_MODE_YSF, _P25 or _NXDN) back to back in b, sync included: YSF 120 bytes from
 * the sync d471c9634d, NXDN 48 from cdf59, P25 from 5575f5ff77ff by its NID's DUID (HDU 99, LDU1 and LDU2 216, TDU
 * 18, TDULC 54, TSDU 45; no PDU). How many, *seconds their air time once through; -1 with why (which frame, where). */
int rdof_mrelay_check(int mode, const uint8_t *b, size_t n, double *seconds, char *why, size_t cap);
/* A parrot (rdof_mrelay_init_parrot) plays b's frames (as rdof_mrelay_check takes them) from now, then repeat more
 * times through in the same key-up, each frame as the one before it starts on the air: rdof_mrelay_next hands them
 * out, and its end sets play_end. How many frames; -1: not whole frames, or more than the store holds. */
int rdof_mrelay_load(rdof_mrelay_t *r, const uint8_t *b, size_t n, int repeat, double now);

/* A D-STAR header (RDOF_MMDVM_DSTAR_HEADER's payload, at least 41 bytes): false when too short. */
bool rdof_dstar_header(const uint8_t *p, size_t len, rdof_dstar_header_t *h);

#ifdef __cplusplus
}
#endif

#endif

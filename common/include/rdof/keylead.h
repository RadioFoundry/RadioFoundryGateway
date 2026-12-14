// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A voice key-up's lead (docs/spec/bench-api.md 14.3, bench_tx voice's lead and lead_ms): how long the SDR modem's
 * carrier is up before the call's first header, and what it carries. carrier: an unmodulated carrier. idle: idle
 * bursts in the job's framing (BS: both slots every 30 ms with the CACH, as an outbound sends; MS, TS1, TS2: one in
 * the call's slot every 60 ms, each keyed on its own). The header follows the lead's last segment with no gap.
 *
 * Times are in symbols (4800 a second) from the header's symbol 0; a segment's start is where its symbol 0 peaks
 * (rdof/sdr/mod.h). The lead as sent runs from the lead's keyed start to the header's: lead_ms rounded to a symbol
 * (carrier), a 30 ms slot (BS idle) or 60 ms (idle in one slot). rust/src/keylead.rs; Rust only.
 */
#ifndef RDOF_KEYLEAD_H
#define RDOF_KEYLEAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { RDOF_LEAD_NONE = 0, RDOF_LEAD_CARRIER, RDOF_LEAD_IDLE };

typedef struct {
    int kind;                   /* RDOF_LEAD_* */
    int family;                 /* rdof_family_t: the idle bursts' framing */
    int cc;
    int symbols;                /* the lead as sent */
    int nseg;                   /* segments before the header */
    int hdr_k;                  /* BS idle: the header's CACH slot count (TS1), -1 none */
} rdof_keylead_t;

typedef struct {
    int at;                     /* its symbol 0, symbols from the header's symbol 0 (negative) */
    int count;                  /* symbols: a carrier's (zeros), or 132 for a burst */
    bool burst;                 /* an idle burst (rdof_keylead_idle), else a carrier */
    int cach_k;                 /* its CACH's slot count in front (rdof_sdrmodem_cach), -1 none */
    unsigned flags;             /* RDOF_MOD_RAMP_* */
} rdof_keylead_seg_t;

/* A voice job's lead and lead_ms (a jsonp document's object obj) into l for its family and cc; neither there: kind
 * RDOF_LEAD_NONE. false with why: a bad request. */
bool rdof_keylead_parse(const void *d, int obj, int family, int cc, rdof_keylead_t *l, char *why, size_t cap);
/* The lead as sent (ms). */
double rdof_keylead_ms(const rdof_keylead_t *l);
/* "carrier", "idle", "none". */
const char *rdof_keylead_name(const rdof_keylead_t *l);
/* Segment i (0 .. nseg - 1); false past the last. */
bool rdof_keylead_seg(const rdof_keylead_t *l, int i, rdof_keylead_seg_t *out);
/* The header's ramp flags after the lead, and its CACH's slot count in *cach_k (-1 none). */
unsigned rdof_keylead_header(const rdof_keylead_t *l, int *cach_k);
/* The modeled time (s) from the key-up (the start of a ramp ramp symbols long) to the first header's sync center. */
double rdof_keylead_key_to_sync_s(const rdof_keylead_t *l, double ramp);
/* The lead's idle burst: the idle message, the job's cc, its family's data sync. */
void rdof_keylead_idle(const rdof_keylead_t *l, uint8_t out[33]);

#ifdef __cplusplus
}
#endif

#endif

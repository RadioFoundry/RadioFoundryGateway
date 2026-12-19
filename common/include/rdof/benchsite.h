// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The bench's test site (docs/spec/bench-api.md 14.13; Rust only, rust/src/benchsite.rs, the tier3 feature): the
 * site op's request made into the settings the gateway restarts with. The gateway's own settings keep everything but
 * their frequencies, apps, networks and defaults; their first SDR device sends every carrier.
 */
#ifndef RDOF_BENCHSITE_H
#define RDOF_BENCHSITE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double seconds;     /* how long the site runs: the request's, 1800 by default, 10 to 14400 */
    int air_ms;         /* simulated MSs beside the air (rdofradio's --air-ms), 0 to 64 */
    uint32_t air_id;    /* the first one's ID (1000001) */
    uint32_t air_tg;    /* their talkgroup (1) */
    int ncar;           /* carriers, 1 to 4 */
    double out_mhz[4];  /* each carrier's out */
} rdof_benchsite_t;

/* The settings document for the site req (the request line, rlen bytes) from the gateway's settings base (JSON with
 * comments, blen bytes), NUL terminated into out; work is scratch for both parses (blen + rlen + 160 KB is plenty).
 * Returns its length, or 0 with err the reason. */
size_t rdof_benchsite_config(const char *base, size_t blen, const char *req, size_t rlen, void *work, size_t wcap,
                             char *out, size_t cap, rdof_benchsite_t *s, char *err, size_t ecap);

/* The request's air_ambe_hex (the air MSs' voice: AMBE+2 frames of 9 octets) into out; the octets, 0 with none. */
size_t rdof_benchsite_ambe(const char *req, size_t rlen, void *work, size_t wcap, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif

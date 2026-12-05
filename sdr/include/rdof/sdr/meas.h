// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The bench's measure op (docs/spec/bench-api.md 14.12): a plan of raw captures (or a channel's samples: a channel
 * step), each measured on the board, only the results out. The platform holds its receiver for the plan's raw captures
 * and makes the captures this asks for, one at a time
 * (rdof_meas_next, then rdof_meas_feed); this parses the plan and writes the records, JSON lines. rust/src/meas.rs;
 * Rust only, in the build with RDOF_MEAS (CMake RDOF_MEAS full or basic: rust's meas_full or meas features).
 *
 * One plan at a time: the calibration table (rdof_meas_cal_*) is the board's, shared.
 */
#ifndef RDOF_MEAS_H
#define RDOF_MEAS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The platform's FFT: n complex points (I, Q interleaved) forward, unnormalized, in place; 0 when done. */
typedef int (*rdof_meas_fft_fn)(void *ctx, int n, float *iq);

/* The capture to make next */
typedef struct {
    double center_hz, rate, gain_db; /* gain_db NAN: the receiver's own (port 1) */
    int rx_port;
    long n;      /* samples, the settling ones included */
    long settle; /* the first ones, left out */
    int step, pass, sub; /* sub 0: the step's own; a harmonic's or a sweep hop's from 1 */
    int channel;         /* 1: a channel step ("source": "channel"): the samples of the channel at center_hz on rx_port,
                            48 kS/s, the receiver left running; gain_db NAN (the port's own) */
} rdof_meas_cap_t;

/* The capture made */
typedef struct {
    double t0;        /* its first sample's UTC */
    double fs, center_hz;
    double gain_db;   /* as the chip took it; NAN: not known (the one asked stands) */
    int rx_port;
    double full_scale; /* counts */
} rdof_meas_got_t;

typedef struct Meas rdof_meas_t;

/* A plan from the measure request's text (the whole request, "plan" in it); NULL with why in err. fft is called from
 * rdof_meas_feed. */
rdof_meas_t *rdof_meas_new(const char *text, size_t len, rdof_meas_fft_fn fft, void *fft_ctx, char *err, size_t cap);
void rdof_meas_free(rdof_meas_t *m);
/* Its captures' samples go to the client too ("keep_iq") */
bool rdof_meas_keep_iq(const rdof_meas_t *m);
/* The board's RX LO range (NAN: not known): a sweep's hops stay in it, its span cut to what they see, and its
 * record names the range */
void rdof_meas_range(rdof_meas_t *m, double lo_hz, double hi_hz);
/* The next capture into *c: 1, or 0 when the plan is done (never with "repeat": 0) */
int rdof_meas_next(rdof_meas_t *m, rdof_meas_cap_t *c);
/* The capture c asked for, made: n samples (int16 I, Q) from its start, the settling ones included. Its lines (a sweep's
 * hop, a step's record once its last capture is in; maybe none) into out, their length back. */
size_t rdof_meas_feed(rdof_meas_t *m, const int16_t *iq, long n, const rdof_meas_cap_t *c, const rdof_meas_got_t *g,
                      char *out, size_t cap);
/* The capture couldn't be made: the step's record says why, the plan goes on with the next step. Its line into out. */
size_t rdof_meas_fail(rdof_meas_t *m, const char *why, char *out, size_t cap);
/* The analyses this build has, a JSON list ("power", "fm", "cal"; with meas_full "acp", "spurs", "harmonics", "sweep",
 * "ramp") */
size_t rdof_meas_analyses(char *out, size_t cap);
/* The board's C(f) (dBm = dBFS - gain + C): from its file's text [[hz, dB], ...] (the points, -1 not such a list), and
 * back as that text (0: too long for cap); *changed: a cal analysis stored a point since the last call (cleared). */
int rdof_meas_cal_load(const char *text, size_t len);
size_t rdof_meas_cal_text(char *out, size_t cap, bool *changed);

#ifdef __cplusplus
}
#endif

#endif

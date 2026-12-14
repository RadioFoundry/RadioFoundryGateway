// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * Two receive ports on the FPGA channelizer's design (rdofradio --fpga-chz, docs/spec/bench-api.md 14.11): its block
 * stopped, both ports' plain samples in its place, and its work done on the ARM by the float channelizer
 * (rdof/sdr/channelizer.h) on port 1. These are the pieces between the two: each channel's correction from the
 * block's NCO step, the channelizer's outputs as the block's frames, and the samples read waiting for the loop's
 * turns, both ports in step. rust/src/dualport.rs; Rust only.
 */
#ifndef RDOF_DUALPORT_H
#define RDOF_DUALPORT_H

#include <stdint.h>

#include "rdof/sdr/chzfx.h" /* rdof_iq16_t */
#include "rdof/sdr/fft.h"   /* rdof_cf_t */

#ifdef __cplusplus
extern "C" {
#endif

/* The samples read and not yet a turn's: a ring of cap samples a port, in the caller's memory. */
typedef struct {
    rdof_cf_t *p1, *p2; /* cap each */
    long cap;
    long r, n;          /* the oldest's place, how many */
    long long dropped;  /* samples a full ring let go (the oldest), per port */
} rdof_dualport_fifo_t;

/* Each channel of the float channelizer mixed as the block's NCO does with step inc[c] at rate (2^32 a turn, signed):
 * base[c] where its bins are (rdof_chz_set_offset), corr[c] its correction_hz on top. A channel whose step went over
 * limit_hz from its base (or with no base yet: NAN) gets the step's offset as its base; set those again. Returns the
 * channels that moved, a bit each (channels 1..32). */
uint32_t rdof_dualport_steer(double rate, const uint32_t *inc, double *base, double *corr, int channels,
                             double limit_hz);

/* The channelizer's m outputs a channel (channel c's at y + c * stride, full scale 1.0) as m output instants of the
 * block's: channels samples each, in its units (RDOF_CHZFX_OUT_SCALE a step), to out. Returns the samples clipped
 * to int16. */
long rdof_dualport_frames(const rdof_cf_t *y, int stride, int channels, int m, rdof_iq16_t *out);

/* n samples of each port in (the oldest let go when it's full). */
void rdof_dualport_put(rdof_dualport_fifo_t *f, const rdof_cf_t *x1, const rdof_cf_t *x2, int n);

/* A turn's n samples of each port out, the oldest first: those there are, then zeros. Returns how many were. */
int rdof_dualport_take(rdof_dualport_fifo_t *f, rdof_cf_t *x1, rdof_cf_t *x2, int n);

#ifdef __cplusplus
}
#endif
#endif

// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The rate to run an SDR at when it only takes a few (rdofradio, docs/reference.md "Device rates"). The receiver and
 * the modulator run at a multiple of 48 kS/s; a device with none of its own is resampled by a ratio of small whole
 * numbers (rdof/sdr/resample.h): 600 kS/s is 576 by 24 / 25. rust/src/devrate.rs; Rust only.
 */
#ifndef RDOF_DEVRATE_H
#define RDOF_DEVRATE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDOF_DEVRATE_MIN 96000 /* the least receive rate: under it no channel is clear of the DC at the center */

/* Rates a device takes: from min to max, step apart (0: any between them); min == max: that one. */
typedef struct {
    double min, max, step;
} rdof_devrate_range_t;

/* A way to run it: the device at dev S/s, the receiver at rx (a multiple of 48000, rx <= dev). dev == rx: no
 * resampler. */
typedef struct {
    double dev, rx;
} rdof_devrate_t;

/* Whether rate (within 2 S/s) is one of the ranges'. */
bool rdof_devrate_takes(const rdof_devrate_range_t *r, int n, double rate);

/* The ways to run a device with these rates, the best first: the widest receive rate up to most, then the device's
 * own rate over a resampled one, then the slowest device rate; device rates past most come after, the slowest first.
 * A range gives its multiples of 48000 and its ends. Returns how many (cap at most: the best). */
int rdof_devrate_list(const rdof_devrate_range_t *r, int n, double most, rdof_devrate_t *out, int cap);

/* Taps a phase (rdof_resamp_init's K) for a resampler between dev and rx: enough that a channel at 0.4 of rx either
 * side of the center passes whole and what would alias onto it is 80 dB down. 32 to 128, a multiple of 8. */
int rdof_devrate_taps(double dev, double rx);

#ifdef __cplusplus
}
#endif
#endif

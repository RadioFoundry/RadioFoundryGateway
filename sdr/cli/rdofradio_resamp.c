// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A device whose rate isn't a multiple of 48 kS/s, as one that is (rdofradio_dev.h): its receive samples brought down
 * to the receiver's rate and the transmit samples up to its own (rdof/sdr/resample.h, L / M and M / L). All of
 * rdofradio stays on the far side: it counts, times and paces samples at this device's rate, which is the inner one's
 * times L / M exactly, so nothing drifts.
 *
 * Both filters' delay is taken out of the count (rdof_resamp_align): sample k here is the inner stream's instant
 * k M / L, receive and transmit, so a burst's position, the slot timing and the measured delays are what they'd be
 * without a resampler. What's left is a wait: a sample comes, or goes, once the half filter after it is in (27 us
 * each way at 600 kS/s).
 *
 * The second ports, the transmit guard's blocks and the raw captures aren't passed on: SoapySDR's device has none.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/sdr/devrate.h"
#include "rdof/sdr/resample.h"
#include "rdofradio_dev.h"

#if RDOFRADIO_RESAMP

#define RS_IN 32768 /* most samples a block into either resampler */

typedef struct {
    rdofradio_dev_t d;
    rdofradio_dev_t *in;
    rdof_resamp_t rx, tx;
    rdof_cf_t *rbuf; /* the inner stream's samples of one read */
    rdof_cf_t *tbuf; /* resampled, the inner stream still to take [tat, tn) */
    int tat, tn;
} rs_t;

static rdofradio_dev_t *inner(rdofradio_dev_t *d) { return ((rs_t *)d)->in; }

static int took(rdofradio_dev_t *d, int r) /* the inner call's result, its error with it */
{
    if (r)
        memcpy(d->error, inner(d)->error, sizeof d->error);
    return r;
}
static int r_rx(rdofradio_dev_t *d, double hz) { return took(d, inner(d)->set_rx_freq(inner(d), hz)); }
static int r_tx(rdofradio_dev_t *d, double hz) { return took(d, inner(d)->set_tx_freq(inner(d), hz)); }
static int r_txg(rdofradio_dev_t *d, double db) { return took(d, inner(d)->set_tx_gain(inner(d), db)); }
static int r_rxg(rdofradio_dev_t *d, double db) { return took(d, inner(d)->set_rx_gain(inner(d), db)); }
static double r_gain(rdofradio_dev_t *d) { return inner(d)->rx_gain(inner(d)); }
static double r_bw(rdofradio_dev_t *d) { return inner(d)->bandwidth(inner(d)); }
static int r_start(rdofradio_dev_t *d) { return took(d, inner(d)->start(inner(d))); }
static void r_stop_tx(rdofradio_dev_t *d) { inner(d)->stop_tx(inner(d)); }

static int r_read(rdofradio_dev_t *d, rdof_cf_t *x, int n, long timeout_us)
{
    rs_t *s = (rs_t *)d;
    const int most = (int)((long)RS_IN * s->rx.L / s->rx.M) - s->rx.K; /* need() of it is under RS_IN */
    if (n > most)
        n = most;
    for (;;) {
        const int k = s->in->read(s->in, s->rbuf, rdof_resamp_need(&s->rx, n), timeout_us);
        if (k == RDOF_DEV_ERROR)
            took(d, k);
        if (k <= 0)
            return k; /* nothing, or samples lost: what comes next goes on from what the filter holds */
        const int got = rdof_resamp_run(&s->rx, s->rbuf, k, x); /* n at most (need) */
        if (got)
            return got;
    }
}

/* the resampled samples waiting, to the inner stream: 1 when it has them all, else its answer */
static int flush(rs_t *s, long timeout_us)
{
    while (s->tat < s->tn) {
        const int k = s->in->write(s->in, s->tbuf + s->tat, s->tn - s->tat, timeout_us);
        if (k <= 0)
            return k ? k : RDOF_DEV_TIMEOUT;
        s->tat += k;
    }
    return 1;
}

static int r_write(rdofradio_dev_t *d, const rdof_cf_t *x, int n, long timeout_us)
{
    rs_t *s = (rs_t *)d;
    const int r = flush(s, timeout_us); /* what the last write left: none of x is taken before it's gone */
    if (r < 0)
        return r;
    if (n > RS_IN)
        n = RS_IN;
    s->tat = 0;
    s->tn = rdof_resamp_run(&s->tx, x, n, s->tbuf);
    flush(s, timeout_us); /* what's left goes first next time */
    return n;
}

static void r_close(rdofradio_dev_t *d)
{
    rs_t *s = (rs_t *)d;
    if (s->in)
        s->in->close(s->in);
    rdof_resamp_free(&s->rx);
    rdof_resamp_free(&s->tx);
    free(s->rbuf);
    free(s->tbuf);
    free(s);
}

rdofradio_dev_t *rdofradio_resamp_open(rdofradio_dev_t *in, double dev_rate, double rate, char *err, size_t cap)
{
    if (!in)
        return NULL; /* err has why */
    if (fabs(in->rate - dev_rate) > 2.0) {
        snprintf(err, cap, "%s: it runs at %.1f S/s, not %.0f: -r with that rate", in->name, in->rate, dev_rate);
        in->close(in);
        return NULL;
    }
    rs_t *s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, cap, "out of memory");
        in->close(in);
        return NULL;
    }
    s->in = in;
    const int K = rdof_devrate_taps(dev_rate, rate);
    const long fd = lround(dev_rate), fr = lround(rate);
    /* 0.8: the channelizer's share of the window; either way the cutoff is half the receiver's rate */
    if (rdof_resamp_init(&s->rx, fd, fr, K, 0.8, RS_IN) || rdof_resamp_init(&s->tx, fr, fd, K, 0.8, RS_IN) ||
        !(s->rbuf = malloc(sizeof *s->rbuf * RS_IN)) ||
        !(s->tbuf = malloc(sizeof *s->tbuf * (size_t)rdof_resamp_max_out(&s->tx, RS_IN)))) {
        snprintf(err, cap, "no resampler from %.0f to %.0f S/s", dev_rate, rate);
        r_close(&s->d);
        return NULL;
    }
    rdof_resamp_align(&s->rx);
    rdof_resamp_align(&s->tx);
    rdofradio_dev_t *d = &s->d;
    snprintf(d->name, sizeof d->name, "%s", in->name);
    d->rate = in->rate * s->rx.L / s->rx.M;
    d->tx_rate = in->tx_rate * s->rx.L / s->rx.M;
    d->tx_gain_min = in->tx_gain_min, d->tx_gain_max = in->tx_gain_max;
    d->lo_min_hz = in->lo_min_hz, d->lo_max_hz = in->lo_max_hz;
    d->no_agc = in->no_agc;
    d->iq_scale = in->iq_scale;
    d->set_rx_freq = r_rx;
    d->rx_gain = r_gain;
    d->set_rx_gain = in->set_rx_gain ? r_rxg : NULL;
    d->bandwidth = r_bw;
    d->start = r_start;
    d->read = r_read;
    d->set_tx_freq = in->set_tx_freq ? r_tx : NULL;
    d->set_tx_gain = in->set_tx_gain ? r_txg : NULL;
    d->write = in->write ? r_write : NULL;
    d->stop_tx = in->stop_tx ? r_stop_tx : NULL;
    d->close = r_close;
    return d;
}

#endif

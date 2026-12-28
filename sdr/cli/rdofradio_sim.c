// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * rdofradio's device for no-RF tests (rdofradio_dev.h): --sim-sdr, a receiver paced by the wall clock, the
 * receive-only device beside an MMDVM modem or a split's radio. It lets rdofradio's receiver, bench line and modem
 * path run on a machine with no SDR (the host tests, with fakemodem).
 *
 * What it hears: quiet noise, or --sim-iq FILE:MHZ, a cu8 recording at the device's rate centered on MHZ, looped,
 * mixed to wherever the RX LO is (a channel in the recording shows where it would on the air). --sim-iq2 FILE:MHZ
 * gives it a second receive port, an AD936x's RX2 in its two-receiver mode: both stream at once (read2), on the one LO.
 *
 * With --fpga-chz it is a PlutoSDR's FPGA channelizer too (rdof/sdr/chzhw.h): rdofradio_sim_chz gives the block's
 * registers, as the HLS block answers them (ID and CAPS once AP_CTRL runs, ENABLE resets it, APPLY's toggle takes the
 * new steps), and read_words hands over its DMA frames: the samples, at 12 bits, through the bit-exact model
 * (rdof/sdr/chzfx.h). Before ENABLE the DMA holds the stock design's samples, one a word. A reader late by more
 * than SIM_LATE_S loses samples, as the DMA does (STATUS's DMA_OVF, gaps in the frames' numbers). For the FPGA
 * path's tests: rdofradio's probe, start, parser, AFC and raw capture, with no Pluto. --sim-chz-ports makes it the
 * two-input block (CAPS2): both ports' samples go in, and the PORTS register picks each channel's.
 *
 * It transmits too (not beside a modem or a split's radio): the stream is paced by the wall clock, at most
 * SIM_TX_AHEAD_S ahead of it as a device's buffers hold it, and --sim-tx FILE keeps it (cf32 at the stream's rate,
 * zeros where nothing was written in time). With --fpga-duc, rdofradio_sim_duc is the TX interpolator's registers
 * (RTX1, a PlutoSDR's CAPS) and the stream is rate / R, as the board's DMA takes it; a writer behind the clock
 * while it's on sets STATUS's UNDERFLOW, as the block does.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rdof/sdr/iq.h"
#include "rdofradio_dev.h"

#define SIM_GAIN 20.0
#define SIM_2PI 6.283185307179586
#define SIM_BUF_S 0.02  /* a DMA buffer's input: 20 ms */
#define SIM_LATE_S 0.5  /* a reader this late loses the samples past it */
#define SIM_CHANNELS 16 /* CAPS: a 7020's block (a 7010's has fewer; rdofradio reads them) */
#define SIM_LANES 8
#define SIM_MAX_DECIM 60
#define SIM_MAX_CIC 64
#define SIM_TAPS 1024
#define SIM_HIST 1024
#define SIM_TX_AHEAD_S 0.05 /* the transmit buffers: a writer this far ahead waits */
#define SIM_DUC_CAPS (32u << 24 | 24u << 16 | 12u << 8 | 3u) /* the Pluto's: order 3, R to 4095, R 17 and up */

/* ── the block ─────────── */

static struct {
    pthread_mutex_t mu;
    bool made;
    uint32_t ap_ctrl, ctrl;
    uint32_t reg[RDOF_CHZHW_SPAN / 4]; /* what was written, by word */
    rdof_chzfx_t *m;                   /* ENABLE on: the model */
    uint32_t status;
    bool two; /* --sim-chz-ports: a block with both receivers' samples (CAPS2), a port bit per channel */
} B = {.mu = PTHREAD_MUTEX_INITIALIZER};

static uint32_t reg(uint32_t off) { return B.reg[(off & (RDOF_CHZHW_SPAN - 1)) / 4]; }

static void enable(void)
{
    static rdof_chzfx_cfg_t c;
    memset(&c, 0, sizeof c);
    c.decim = (int)reg(RDOF_CHZHW_DECIM);
    c.taps = (int)reg(RDOF_CHZHW_TAPS);
    c.channels = (int)reg(RDOF_CHZHW_CHANNELS);
    c.out_shift = (int)reg(RDOF_CHZHW_OUT_SHIFT);
    c.cic_r = (int)reg(RDOF_CHZHW_CIC_R);
    c.cic_shift = (int)reg(RDOF_CHZHW_CIC_SHIFT);
    for (int i = 0; i < c.taps && i < RDOF_CHZFX_MAX_TAPS; i++)
        c.coef[i] = (int32_t)reg(RDOF_CHZHW_COEF + 4u * (uint32_t)i);
    for (int k = 0; k < c.channels && k < RDOF_CHZFX_MAX_CH; k++)
        c.inc[k] = reg(RDOF_CHZHW_INC + 4u * (uint32_t)k), c.phase0[k] = reg(RDOF_CHZHW_PHASE0 + 4u * (uint32_t)k);
    c.port2 = B.two ? reg(RDOF_CHZHW_PORTS) : 0;
    rdof_chzfx_free(B.m);
    /* a configuration past the model's: the block runs nothing (rdofradio checks before, as chzhw does) */
    B.m = rdof_chzfx_check(&c) ? NULL : rdof_chzfx_new(&c);
    B.status = B.m ? RDOF_CHZHW_STATUS_RUNNING : 0;
}

static uint32_t b_rd(void *ctx, uint32_t off)
{
    (void)ctx;
    pthread_mutex_lock(&B.mu);
    const bool on = B.ap_ctrl & 0x80; /* the HLS block answers once started */
    uint32_t v = 0;
    switch (off) {
    case RDOF_CHZHW_AP_CTRL: v = B.ap_ctrl; break;
    case RDOF_CHZHW_CTRL: v = B.ctrl; break;
    case RDOF_CHZHW_ID: v = on ? RDOF_CHZHW_ID_RCH1 : 0; break;
    case RDOF_CHZHW_CAPS0:
        v = on ? (uint32_t)SIM_MAX_CIC << 24 | (uint32_t)SIM_MAX_DECIM << 16 | SIM_LANES << 8 | SIM_CHANNELS : 0;
        break;
    case RDOF_CHZHW_CAPS1: v = on ? (uint32_t)SIM_HIST << 16 | SIM_TAPS : 0; break;
    case RDOF_CHZHW_CAPS2: v = on && B.two ? RDOF_CHZHW_CAPS2_PORTS : 0; break;
    case RDOF_CHZHW_STATUS: v = B.status; break;
    case RDOF_CHZHW_FRAMES: v = B.m ? B.m->seq : 0; break;
    default: v = reg(off);
    }
    pthread_mutex_unlock(&B.mu);
    return v;
}

static void b_wr(void *ctx, uint32_t off, uint32_t v)
{
    (void)ctx;
    pthread_mutex_lock(&B.mu);
    if (off == RDOF_CHZHW_AP_CTRL) {
        B.ap_ctrl = v;
    } else if (off == RDOF_CHZHW_CTRL) {
        const uint32_t was = B.ctrl;
        B.ctrl = v;
        if ((v & RDOF_CHZHW_CTRL_ENABLE) && !(was & RDOF_CHZHW_CTRL_ENABLE)) {
            enable();
        } else if (!(v & RDOF_CHZHW_CTRL_ENABLE)) {
            rdof_chzfx_free(B.m);
            B.m = NULL;
            B.status = 0;
        } else if (((v ^ was) & RDOF_CHZHW_CTRL_APPLY) && B.m) {
            for (int c = 0; c < B.m->cfg.channels; c++)
                rdof_chzfx_set_inc(B.m, c, reg(RDOF_CHZHW_INC + 4u * (uint32_t)c));
            if (B.two)
                rdof_chzfx_set_port2(B.m, reg(RDOF_CHZHW_PORTS));
        }
    } else if (off < RDOF_CHZHW_SPAN && off != RDOF_CHZHW_ID && off != RDOF_CHZHW_CAPS0 && off != RDOF_CHZHW_CAPS1 &&
               off != RDOF_CHZHW_CAPS2 && off != RDOF_CHZHW_STATUS && off != RDOF_CHZHW_FRAMES) {
        B.reg[off / 4] = v;
    }
    pthread_mutex_unlock(&B.mu);
}

void rdofradio_sim_chz(rdof_chzhw_io_t *io)
{
    B.made = true;
    io->rd = b_rd, io->wr = b_wr, io->ctx = NULL;
}

void rdofradio_sim_chz_ports(void) { B.two = true; }

/* ── the TX interpolator ─────────── */

static char tx2_path[512]; /* --sim-tx2: a second transmit port, and the interpolator's TX2 lane and NCOs (CAPS2) */

static struct {
    bool made;
    uint32_t reg[RDOF_CHZHW_DUC_SPAN / 4];
    uint32_t status; /* UNDERFLOW, since on */
} X;

static uint32_t x_rd(void *ctx, uint32_t off)
{
    (void)ctx;
    off &= RDOF_CHZHW_DUC_SPAN - 4;
    if (off == RDOF_CHZHW_DUC_ID)
        return RDOF_CHZHW_DUC_ID_RTX1;
    if (off == RDOF_CHZHW_DUC_CAPS)
        return SIM_DUC_CAPS;
    if (off == RDOF_CHZHW_DUC_CAPS2)
        return tx2_path[0] ? RDOF_CHZHW_DUC_CAPS2_TX2 | RDOF_CHZHW_DUC_CAPS2_NCO : 0;
    if (off == RDOF_CHZHW_DUC_STATUS)
        return (X.reg[RDOF_CHZHW_DUC_CTRL / 4] & 1u ? RDOF_CHZHW_DUC_STATUS_ON : 0u) | X.status;
    return X.reg[off / 4];
}

static void x_wr(void *ctx, uint32_t off, uint32_t v)
{
    (void)ctx;
    off &= RDOF_CHZHW_DUC_SPAN - 4;
    if (off == RDOF_CHZHW_DUC_CTRL && (v & 1u) && !(X.reg[off / 4] & 1u))
        X.status = 0; /* on: the flags anew */
    if (off != RDOF_CHZHW_DUC_ID && off != RDOF_CHZHW_DUC_CAPS && off != RDOF_CHZHW_DUC_CAPS2 &&
        off != RDOF_CHZHW_DUC_STATUS)
        X.reg[off / 4] = v;
}

void rdofradio_sim_duc(rdof_chzhw_io_t *io)
{
    X.made = true;
    io->rd = x_rd, io->wr = x_wr, io->ctx = NULL;
}

/* ── the source ─────────── */

static char src_path[2][512], tx_path[512];
static double src_hz[2];

int rdofradio_sim_tx(const char *path, char *err, size_t cap)
{
    if (!*path || strlen(path) >= sizeof tx_path) {
        snprintf(err, cap, "--sim-tx FILE (what the simulated SDR transmits, cf32)");
        return -1;
    }
    snprintf(tx_path, sizeof tx_path, "%s", path);
    return 0;
}

int rdofradio_sim_tx2(const char *path, char *err, size_t cap)
{
    if (!*path || strlen(path) >= sizeof tx2_path) {
        snprintf(err, cap, "--sim-tx2 FILE (what the simulated SDR's second transmit port sends, cf32)");
        return -1;
    }
    snprintf(tx2_path, sizeof tx2_path, "%s", path);
    return 0;
}

/* --sim-tx-stall AT_S:MS: the device's write blocks MS once, AT_S into the stream (a Pluto's DMA stall) */
static double stall_at = -1, stall_s;

int rdofradio_sim_tx_stall(const char *spec, char *err, size_t cap)
{
    double at, ms;
    if (sscanf(spec, "%lf:%lf", &at, &ms) != 2 || at < 0 || ms <= 0 || ms > 10000) {
        snprintf(err, cap, "--sim-tx-stall AT_S:MS (the transmit stream's write blocks MS once, AT_S in)");
        return -1;
    }
    stall_at = at, stall_s = ms / 1000;
    return 0;
}

static rdof_devrate_range_t sim_rate[16];
static int sim_nrate;

int rdofradio_sim_rates(const char *spec, char *err, size_t cap)
{
    const char *p = spec;
    for (sim_nrate = 0; sim_nrate < 16; p++) {
        char *e;
        const double r = strtod(p, &e);
        if (e == p || r <= 0 || (*e && *e != ','))
            break;
        sim_rate[sim_nrate++] = (rdof_devrate_range_t){r, r, 0};
        p = e;
        if (!*e)
            return 0;
    }
    snprintf(err, cap, "--sim-rates A,B,... (the only rates the simulated SDR takes, S/s, 16 at most)");
    return -1;
}

int rdofradio_sim_rates_get(rdof_devrate_range_t *r, int cap)
{
    const int n = sim_nrate < cap ? sim_nrate : cap;
    memcpy(r, sim_rate, sizeof *r * (size_t)n);
    return n;
}

static int sim_source(int port, const char *spec, char *err, size_t cap)
{
    const char *colon = strrchr(spec, ':');
    char *e = NULL;
    const double mhz = colon ? strtod(colon + 1, &e) : 0;
    if (!colon || colon == spec || e == colon + 1 || *e || mhz <= 0 || (size_t)(colon - spec) >= sizeof src_path[0]) {
        snprintf(err, cap, "--sim-iq%s FILE:MHZ (a cu8 recording at -r, centered on MHZ)", port ? "2" : "");
        return -1;
    }
    memcpy(src_path[port], spec, (size_t)(colon - spec));
    src_path[port][colon - spec] = 0;
    src_hz[port] = mhz * 1e6;
    return 0;
}
int rdofradio_sim_source(const char *spec, char *err, size_t cap) { return sim_source(0, spec, err, cap); }
int rdofradio_sim_source2(const char *spec, char *err, size_t cap) { return sim_source(1, spec, err, cap); }

/* A receive port's antenna: noise, or a recording looped and mixed to the LO */
typedef struct {
    uint32_t noise; /* xorshift */
    rdof_cf_t *iq;  /* --sim-iq, --sim-iq2 */
    size_t niq, pos;
    double ph;      /* the mix to the LO, radians */
    double hz;      /* the recording's center */
} src_t;

typedef struct {
    rdofradio_dev_t d;
    uint64_t written;
    struct timespec t0;
    double gain, gain2; /* the ports' */
    double lo, lo_was; /* the RX LO; raw_tune's before */
    bool tuned;        /* raw_tune has lo_was */
    int raw_from;      /* raw_port: 2 the second port's, else the receiver's */
    src_t src[2];      /* port 1's, port 2's */
    /* read_words */
    bool words, paused;
    bool dual;         /* rx_dual: both ports' plain samples (read2) in place of the block's frames */
    rdof_cf_t *x, *x2;      /* x2, in2: port 2's, for a block with both (B.two) */
    rdof_iq16_t *in, *in2, *out;
    uint64_t *w;
    int nbuf, nw_cap;
    /* the transmit stream: d.tx_rate samples a second since t0 */
    bool tx;
    FILE *txf;          /* --sim-tx */
    FILE *txf2;         /* --sim-tx2: a second transmit port, what it sends (zeros while port 1 has the samples) */
    int txport;         /* the port the samples go out of (set_tx_port) */
    uint64_t tx_pos;    /* samples written, zeros for the gaps included */
    double tx_t0;       /* elapsed() its sample 0 is due at: the first write's (the stream starts with it) */
    bool tx_on;
    long dry, dry_samples; /* the times the stream ran dry, the zeros sent for them */
    double tx_gain;
} sim_t;

/* n samples of what port p's antenna has */
static void source_on(sim_t *s, src_t *p, rdof_cf_t *x, int n)
{
    /* a recording off the tuning (a raw capture tuned elsewhere): noise, not its alias */
    if (!p->iq || fabs(p->hz - s->lo) > 0.5 * s->d.rate) {
        uint32_t r = p->noise;
        for (int i = 0; i < n; i++) { /* quiet noise, a few cs8 counts */
            r ^= r << 13, r ^= r >> 17, r ^= r << 5;
            x[i].re = (float)((int)(r & 15) - 8) / 256.0f;
            r ^= r << 13, r ^= r >> 17, r ^= r << 5;
            x[i].im = (float)((int)(r & 15) - 8) / 256.0f;
        }
        p->noise = r ? r : 1u;
        return;
    }
    const double dph = SIM_2PI * (p->hz - s->lo) / s->d.rate;
    for (int i = 0; i < n; i++) {
        const rdof_cf_t v = p->iq[p->pos];
        p->pos = p->pos + 1 < p->niq ? p->pos + 1 : 0;
        const float c = (float)cos(p->ph), sn = (float)sin(p->ph);
        x[i].re = v.re * c - v.im * sn, x[i].im = v.re * sn + v.im * c;
        p->ph = fmod(p->ph + dph, SIM_2PI);
    }
}
static void source(sim_t *s, rdof_cf_t *x, int n) { source_on(s, &s->src[0], x, n); }

static int16_t to12(float v)
{
    const long q = lrintf(v * 2048.0f);
    return (int16_t)(q > 2047 ? 2047 : q < -2048 ? -2048 : q);
}

static int s_rx(rdofradio_dev_t *d, double hz)
{
    ((sim_t *)d)->lo = hz;
    return 0;
}
static double s_gain(rdofradio_dev_t *d) { return ((sim_t *)d)->gain; }
static double s_bw(rdofradio_dev_t *d) { return d->rate; }
static int s_gain_set(rdofradio_dev_t *d, double db)
{
    ((sim_t *)d)->gain = db == db ? db : SIM_GAIN; /* NAN: the "AGC" */
    return 0;
}
static double s_gain2(rdofradio_dev_t *d) { return ((sim_t *)d)->gain2; }
static int s_gain2_set(rdofradio_dev_t *d, double db)
{
    ((sim_t *)d)->gain2 = db == db ? db : SIM_GAIN;
    return 0;
}
static int s_start(rdofradio_dev_t *d)
{
    sim_t *s = (sim_t *)d;
    clock_gettime(CLOCK_MONOTONIC, &s->t0);
    s->written = 0;
    s->tx_pos = 0, s->tx_on = false;
    return 0;
}

static double elapsed(const sim_t *s)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - s->t0.tv_sec) + 1e-9 * (double)(now.tv_nsec - s->t0.tv_nsec);
}

static void nap(double w)
{
    if (w > 0) {
        const struct timespec ts = {(time_t)w, (long)((w - (double)(time_t)w) * 1e9)};
        nanosleep(&ts, NULL);
    }
}

/* the transmit samples due by now */
static uint64_t tx_due(const sim_t *s)
{
    const double t = elapsed(s) - s->tx_t0;
    return t > 0 ? (uint64_t)(t * s->d.tx_rate) : 0;
}

static void tx_zeros(sim_t *s, uint64_t n)
{
    static const rdof_cf_t zero[1024];
    for (; n; ) {
        const size_t k = n < 1024 ? (size_t)n : 1024;
        if (s->txf)
            fwrite(zero, sizeof *zero, k, s->txf);
        if (s->txf2)
            fwrite(zero, sizeof *zero, k, s->txf2);
        s->tx_pos += k, n -= k;
    }
}

static int s_write(rdofradio_dev_t *d, const rdof_cf_t *x, int n, long timeout_us)
{
    (void)timeout_us;
    sim_t *s = (sim_t *)d;
    const bool first = !s->tx_on; /* the clock starts at it: not late */
    if (first)
        s->tx_on = true, s->tx_t0 = elapsed(s);
    const uint64_t ahead = (uint64_t)(SIM_TX_AHEAD_S * d->tx_rate);
    if (stall_at >= 0 && (double)s->tx_pos >= stall_at * d->tx_rate) {
        fprintf(stderr, "sim: the transmit write blocks %.0f ms\n", 1e3 * stall_s);
        nap(stall_s);
        stall_at = -1;
    }
    uint64_t due;
    while (s->tx_pos > (due = tx_due(s)) + ahead)
        nap((double)(s->tx_pos - due - ahead) / d->tx_rate);
    if (!first && s->tx_pos < due) { /* the buffers ran dry: the DAC sent zeros meanwhile */
        if (X.reg[RDOF_CHZHW_DUC_CTRL / 4] & 1u)
            X.status |= RDOF_CHZHW_DUC_STATUS_UNDERFLOW;
        if (s->dry++ < 5 || s->txf) /* every one when kept: a test of the file excuses what each one cost */
            fprintf(stderr, "sim: the transmit stream ran dry at %.3f s: %.1f ms of zeros\n",
                    (double)s->tx_pos / d->tx_rate, 1e3 * (double)(due - s->tx_pos) / d->tx_rate);
        s->dry_samples += (long)(due - s->tx_pos);
        tx_zeros(s, due - s->tx_pos);
    }
    if (s->txf2) { /* the port's file the samples, the other's zeros */
        static const rdof_cf_t zero[1024];
        for (int at = 0; at < n; at += 1024) {
            const size_t k = n - at < 1024 ? (size_t)(n - at) : 1024;
            fwrite(s->txport == 2 ? zero : x + at, sizeof *x, k, s->txf);
            fwrite(s->txport == 2 ? x + at : zero, sizeof *x, k, s->txf2);
        }
    } else if (s->txf) {
        fwrite(x, sizeof *x, (size_t)n, s->txf);
    }
    s->tx_pos += (uint64_t)n;
    return n;
}

static int s_tx_port(rdofradio_dev_t *d, int port)
{
    sim_t *s = (sim_t *)d;
    if (port != 1 && port != 2)
        return -1;
    if (port != s->txport)
        fprintf(stderr, "sim: transmit port %d from %.3f s\n", port, (double)s->tx_pos / d->tx_rate);
    s->txport = port;
    return 0;
}

static int s_tx_freq(rdofradio_dev_t *d, double hz)
{
    (void)d, (void)hz;
    return 0;
}
static int s_tx_gain(rdofradio_dev_t *d, double db)
{
    ((sim_t *)d)->tx_gain = db;
    return 0;
}
static void s_stop_tx(rdofradio_dev_t *d)
{
    sim_t *s = (sim_t *)d;
    if (s->txf)
        fflush(s->txf);
    if (s->txf2)
        fflush(s->txf2);
}
/* a raw capture's rate change: the transmit buffer anew, its stream from now */
static int s_tx_restart(rdofradio_dev_t *d)
{
    sim_t *s = (sim_t *)d;
    const uint64_t due = tx_due(s);
    if (s->tx_pos < due)
        tx_zeros(s, due - s->tx_pos); /* the file keeps the wall clock */
    return 0;
}

/* until sample at is due */
static void pace(sim_t *s, uint64_t at)
{
    const double w = (double)at / s->d.rate - elapsed(s);
    if (w > 0) {
        const struct timespec ts = {(time_t)w, (long)((w - (double)(time_t)w) * 1e9)};
        nanosleep(&ts, NULL);
    }
}

static int s_read(rdofradio_dev_t *d, rdof_cf_t *x, int n, long timeout_us)
{
    (void)timeout_us;
    sim_t *s = (sim_t *)d;
    pace(s, s->written + (uint64_t)n);
    source(s, x, n);
    s->written += (uint64_t)n;
    return n;
}

static int s_read2(rdofradio_dev_t *d, rdof_cf_t *x1, rdof_cf_t *x2, int n, long timeout_us)
{
    (void)timeout_us;
    sim_t *s = (sim_t *)d;
    if (s->words && (s->paused || !s->dual))
        return RDOF_DEV_ERROR;
    pace(s, s->written + (uint64_t)n);
    source_on(s, &s->src[0], x1, n);
    source_on(s, &s->src[1], x2, n);
    s->written += (uint64_t)n;
    return n;
}

static int s_read_words(rdofradio_dev_t *d, const uint64_t **w, long timeout_us)
{
    (void)timeout_us;
    sim_t *s = (sim_t *)d;
    if (s->paused || s->dual)
        return RDOF_DEV_ERROR;
    /* late past SIM_LATE_S: the DMA had no buffer for those (the block ran on: its frames' numbers jump) */
    const uint64_t now_at = (uint64_t)(elapsed(s) * d->rate);
    if (now_at > s->written + (uint64_t)(SIM_LATE_S * d->rate)) {
        const uint64_t skip = now_at - s->written - (uint64_t)s->nbuf;
        pthread_mutex_lock(&B.mu);
        if (B.m) {
            const int step = rdof_chzfx_step(&B.m->cfg);
            B.m->seq += (uint32_t)(skip / (uint64_t)step);
            B.status |= RDOF_CHZHW_STATUS_DMA_OVF;
        }
        pthread_mutex_unlock(&B.mu);
        s->written += skip;
        for (int p = 0; p < 2; p++)
            if (s->src[p].iq)
                s->src[p].pos = (size_t)((s->src[p].pos + skip) % s->src[p].niq);
    }
    pace(s, s->written + (uint64_t)s->nbuf);
    source(s, s->x, s->nbuf);
    s->written += (uint64_t)s->nbuf;
    for (int i = 0; i < s->nbuf; i++)
        s->in[i] = (rdof_iq16_t){to12(s->x[i].re), to12(s->x[i].im)};
    if (s->in2) {
        source_on(s, &s->src[1], s->x2, s->nbuf);
        for (int i = 0; i < s->nbuf; i++)
            s->in2[i] = (rdof_iq16_t){to12(s->x2[i].re), to12(s->x2[i].im)};
    }
    size_t nw = 0;
    pthread_mutex_lock(&B.mu);
    if (B.m) {
        const int C = B.m->cfg.channels;
        const uint32_t seq0 = B.m->seq;
        const int got = rdof_chzfx_process2(B.m, s->in, s->in2, s->nbuf, s->out);
        for (int j = 0; j < got && nw + rdof_chzfx_frame_words(C) <= (size_t)s->nw_cap; j++)
            nw += rdof_chzfx_frame(RDOF_CHZFX_FRAME_CH, seq0 + (uint32_t)j, s->out + (size_t)j * C, C, s->w + nw);
    } else { /* the stock design: voltage0..3 a word, RX2 off */
        for (int i = 0; i < s->nbuf && nw < (size_t)s->nw_cap; i++)
            s->w[nw++] = (uint16_t)s->in[i].i | (uint64_t)(uint16_t)s->in[i].q << 16;
    }
    pthread_mutex_unlock(&B.mu);
    *w = s->w;
    return (int)nw;
}

/* the next resume's stream: both ports' plain samples, or the block's frames */
static int s_rx_dual(rdofradio_dev_t *d, bool on)
{
    ((sim_t *)d)->dual = on;
    return 0;
}

/* a raw capture: the stream stops, the ADC's own samples, the stream again */
static void s_pause(rdofradio_dev_t *d) { ((sim_t *)d)->paused = true; }
static int s_resume(rdofradio_dev_t *d)
{
    sim_t *s = (sim_t *)d;
    s->paused = false;
    s->written = (uint64_t)(elapsed(s) * d->rate); /* the stream starts now: nothing owed */
    return 0;
}
static int s_raw_fill(rdofradio_dev_t *d, long n, double rate, int16_t *out, long *after, char *err, size_t cap)
{
    sim_t *s = (sim_t *)d;
    if (rate != d->rate) {
        snprintf(err, cap, "the simulated SDR runs at %.0f S/s only", d->rate);
        return -1;
    }
    rdof_cf_t x[1024];
    if (d->raw_flowing)
        d->raw_flowing(0);
    long k = 0;
    while (k < n && !(d->raw_cut && d->raw_cut())) {
        const int m = n - k < 1024 ? (int)(n - k) : 1024;
        pace(s, s->written + (uint64_t)m);
        source_on(s, &s->src[s->raw_from == 2 ? 1 : 0], x, m);
        s->written += (uint64_t)m;
        for (int i = 0; i < m; i++)
            out[2 * (k + i)] = to12(x[i].re), out[2 * (k + i) + 1] = to12(x[i].im);
        k += m;
    }
    d->raw_got = k;
    *after = 0;
    return 0;
}
static int s_raw_tune(rdofradio_dev_t *d, double rate, double lo_hz, double *got, char *err, size_t cap)
{
    sim_t *s = (sim_t *)d;
    if (rate && rate != d->rate) {
        snprintf(err, cap, "the simulated SDR runs at %.0f S/s only", d->rate);
        return -1;
    }
    if (!s->tuned) /* a plan's captures tune again and again: back to the first's */
        s->lo_was = s->lo, s->tuned = true;
    if (lo_hz)
        s->lo = lo_hz;
    *got = d->rate;
    return 0;
}
static int s_raw_untune(rdofradio_dev_t *d)
{
    sim_t *s = (sim_t *)d;
    if (s->tuned)
        s->lo = s->lo_was, s->tuned = false;
    return 0;
}
/* the second port (--sim-iq2) for the raw captures that follow, its gain as asked; 1 the receiver's again */
static int s_raw_port(rdofradio_dev_t *d, int port, double gain_db, double *got_db, char *err, size_t cap)
{
    sim_t *s = (sim_t *)d;
    (void)err, (void)cap;
    s->raw_from = port;
    if (port == 2)
        s->gain2 = gain_db;
    if (got_db)
        *got_db = port == 2 ? gain_db : s->gain;
    return 0;
}

static void s_close(rdofradio_dev_t *d)
{
    sim_t *s = (sim_t *)d;
    if (s->tx)
        fprintf(stderr, "sim: the transmit stream ran dry %ld times, %.1f ms of zeros in all\n", s->dry,
                1e3 * (double)s->dry_samples / d->tx_rate);
    if (s->txf)
        fclose(s->txf);
    if (s->txf2)
        fclose(s->txf2);
    free(s->src[0].iq), free(s->src[1].iq), free(s->x), free(s->in), free(s->out), free(s->w);
    free(s->x2), free(s->in2);
    free(s);
}

static rdof_cf_t *load_cu8(const char *path, size_t *n, char *err, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, cap, "--sim-iq %s: cannot open", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = size >= 2 ? malloc((size_t)size) : NULL;
    rdof_cf_t *x = raw ? malloc(sizeof *x * (size_t)(size / 2)) : NULL;
    const bool ok = x && fread(raw, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!ok) {
        snprintf(err, cap, "--sim-iq %s: unreadable or empty", path);
        free(raw), free(x);
        return NULL;
    }
    *n = (size_t)size / 2;
    rdof_iq_from_cu8(raw, *n, x);
    free(raw);
    return x;
}

rdofradio_dev_t *rdofradio_sim_open(const rdofradio_dev_setup_t *su, char *err, size_t cap)
{
    if (su->tx_interp > 1 && !(X.made && (X.reg[RDOF_CHZHW_DUC_CTRL / 4] & 1u))) {
        snprintf(err, cap, "--sim-sdr: a transmit stream at rate / %d with no TX interpolator on", su->tx_interp);
        return NULL;
    }
    bool has = !sim_nrate;
    for (int i = 0; i < sim_nrate; i++)
        has |= sim_rate[i].min == su->rate;
    if (!has) {
        snprintf(err, cap, "--sim-sdr: %.0f S/s isn't one of --sim-rates", su->rate);
        return NULL;
    }
    if (tx_path[0] && su->rx_only) {
        snprintf(err, cap, "--sim-tx: this run doesn't transmit on the SDR");
        return NULL;
    }
    if (su->words_rate > 0 && !B.made) {
        snprintf(err, cap, "--sim-sdr: the DMA's words with no channelizer block (rdofradio_sim_chz)");
        return NULL;
    }
    sim_t *s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, cap, "no memory");
        return NULL;
    }
    snprintf(s->d.name, sizeof s->d.name, su->words_rate > 0 ? "simulated SDR, FPGA channelizer" : "simulated SDR");
    s->d.rate = su->rate;
    s->d.tx_rate = su->rate;
    s->d.iq_scale = su->words_rate > 0 ? 16.0f : 1.0f; /* the block's input is an AD9361's 12 bits */
    s->src[0].noise = 0x12345678u, s->src[1].noise = 0x9e3779b9u;
    s->gain = s->gain2 = SIM_GAIN;
    s->lo = s->lo_was = su->rx_hz;
    s->d.set_rx_freq = s_rx;
    s->d.rx_gain = s_gain;
    s->d.set_rx_gain = s_gain_set;
    s->d.bandwidth = s_bw;
    s->d.start = s_start;
    s->d.read = s_read;
    s->d.close = s_close;
    if (!su->rx_only) {
        s->tx = true;
        s->d.tx_rate = su->tx_interp > 1 ? su->rate / su->tx_interp : su->rate;
        s->d.tx_gain_min = 0, s->d.tx_gain_max = 89; /* a PlutoSDR's */
        s->d.set_tx_freq = s_tx_freq;
        s->d.set_tx_gain = s_tx_gain;
        s->d.write = s_write;
        s->d.stop_tx = s_stop_tx;
        s->d.tx_restart = s_tx_restart;
        s->txport = 1;
        if (tx2_path[0] && su->tx_ports >= 2) { /* --sim-tx2: two transmit ports */
            if (!tx_path[0] || !(s->txf2 = fopen(tx2_path, "wb"))) {
                snprintf(err, cap, "--sim-tx2 %s: %s", tx2_path, tx_path[0] ? "can't write it" : "needs --sim-tx too");
                free(s);
                return NULL;
            }
            s->d.tx_ports = 2, s->d.set_tx_port = s_tx_port;
        }
        if (tx_path[0] && !(s->txf = fopen(tx_path, "wb"))) {
            snprintf(err, cap, "--sim-tx %s: can't write it", tx_path);
            free(s);
            return NULL;
        }
    }
    for (int p = 0; p < 2; p++) {
        s->src[p].hz = src_hz[p];
        if (src_path[p][0] && !(s->src[p].iq = load_cu8(src_path[p], &s->src[p].niq, err, cap))) {
            s_close(&s->d);
            return NULL;
        }
    }
    if (src_path[1][0] && su->words_rate <= 0) { /* --sim-iq2: both ports stream (not through the FPGA's block) */
        s->d.rx_streams = 2;
        s->d.read2 = s_read2;
        s->d.rx_gain2 = s_gain2;
        s->d.set_rx_gain2 = s_gain2_set;
    }
    if (su->words_rate > 0) {
        s->words = true;
        s->nbuf = (int)(su->rate * SIM_BUF_S);
        s->nw_cap = s->nbuf + (int)(su->words_rate * SIM_BUF_S) + 64;
        s->x = malloc(sizeof *s->x * (size_t)s->nbuf);
        s->in = malloc(sizeof *s->in * (size_t)s->nbuf);
        s->out = malloc(sizeof *s->out * (size_t)s->nbuf * RDOF_CHZFX_MAX_CH);
        s->w = malloc(sizeof *s->w * (size_t)s->nw_cap);
        if (B.two)
            s->x2 = malloc(sizeof *s->x2 * (size_t)s->nbuf), s->in2 = malloc(sizeof *s->in2 * (size_t)s->nbuf);
        if (!s->x || !s->in || !s->out || !s->w || (B.two && (!s->x2 || !s->in2))) {
            snprintf(err, cap, "no memory");
            s_close(&s->d);
            return NULL;
        }
        s->d.read = NULL;
        s->d.read_words = s_read_words;
        s->d.rx_pause = s_pause;
        s->d.rx_resume = s_resume;
        s->d.raw_fill = s_raw_fill;
        s->d.raw_tune = s_raw_tune;
        s->d.raw_untune = s_raw_untune;
        s->d.lo_min_hz = 70e6, s->d.lo_max_hz = 6e9; /* an AD9363 set up as an AD9364, as the Pluto's */
        if (src_path[1][0] || B.two) { /* --sim-iq2: both ports when the block stops for them (rx_dual), a raw capture's
                                         * too; --sim-chz-ports: both inside the block's frames */
            s->d.rx_ports = 2;
            s->d.raw_port = s_raw_port;
            s->d.read2 = s_read2;
            s->d.rx_dual = s_rx_dual;
            s->d.rx_gain2 = s_gain2;
            s->d.set_rx_gain2 = s_gain2_set;
        }
    }
    return &s->d;
}

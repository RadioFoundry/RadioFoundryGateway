// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
#include "rdof/sdr/chzhw.h"

#if RDOF_FEATURE_SDR

#include <stdio.h>
#include <string.h>

#define PROBE_READS 10000 /* the read-only registers read 0 until the block's first call after ap_start */

static uint32_t rd(const rdof_chzhw_t *h, uint32_t off)
{
    return h->io.rd(h->io.ctx, off);
}

static void wr(const rdof_chzhw_t *h, uint32_t off, uint32_t v)
{
    h->io.wr(h->io.ctx, off, v);
}

int rdof_chzhw_probe(rdof_chzhw_t *h, const rdof_chzhw_io_t *io, char *err, size_t cap)
{
    memset(h, 0, sizeof *h);
    h->io = *io;
    wr(h, RDOF_CHZHW_CTRL, 0);
    if ((rd(h, RDOF_CHZHW_AP_CTRL) & 0x80) == 0) /* not on auto-restart: never started */
        wr(h, RDOF_CHZHW_AP_CTRL, RDOF_CHZHW_AP_RUN);
    uint32_t id = 0;
    for (int i = 0; i < PROBE_READS && id != RDOF_CHZHW_ID_RCH1; i++)
        id = rd(h, RDOF_CHZHW_ID);
    if (id != RDOF_CHZHW_ID_RCH1) {
        snprintf(err, cap, "the channelizer's ID is 0x%08x, not 0x%08x", (unsigned)id, RDOF_CHZHW_ID_RCH1);
        return -1;
    }
    const uint32_t c0 = rd(h, RDOF_CHZHW_CAPS0), c1 = rd(h, RDOF_CHZHW_CAPS1);
    h->channels = (int)(c0 & 0xFF);
    h->lanes = (int)(c0 >> 8 & 0xFF);
    h->max_decim = (int)(c0 >> 16 & 0xFF);
    h->max_cic = (int)(c0 >> 24);
    h->max_taps = (int)(c1 & 0xFFFF);
    h->hist = (int)(c1 >> 16 & 0x7FFF);
    h->raw = !(c1 & RDOF_CHZHW_CAPS1_NO_RAW);
    h->ports = !!(rd(h, RDOF_CHZHW_CAPS2) & RDOF_CHZHW_CAPS2_PORTS);
    if (h->channels < 1 || h->max_decim < 1 || h->max_taps < 1 || h->hist < 2) {
        snprintf(err, cap, "the channelizer's CAPS make no sense: 0x%08x 0x%08x", (unsigned)c0, (unsigned)c1);
        return -1;
    }
    return 0;
}

int rdof_chzhw_start(rdof_chzhw_t *h, const rdof_chzfx_cfg_t *cfg, int snap_period, int snap_len, char *err,
                     size_t cap)
{
    if (rdof_chzfx_check(cfg)) {
        snprintf(err, cap, "a channelizer configuration the model refuses");
        return -1;
    }
    if (cfg->channels > h->channels || cfg->decim > h->max_decim || cfg->taps > h->max_taps ||
        cfg->taps + cfg->decim > h->hist) {
        snprintf(err, cap, "%d channels, D %d, %d taps: the block takes %d, %d, %d (history %d)", cfg->channels,
                 cfg->decim, cfg->taps, h->channels, h->max_decim, h->max_taps, h->hist);
        return -1;
    }
    const int R = cfg->cic_r > 1 ? cfg->cic_r : 1;
    if (R > 1 && R > h->max_cic) {
        snprintf(err, cap, "a CIC of %d: the block takes %d", R, h->max_cic);
        return -1;
    }
    if (snap_period < 0 || snap_len < 0 || (snap_len && snap_len > snap_period) || (snap_len && R > 1) ||
        (snap_len && !h->raw)) {
        snprintf(err, cap, "RAW frames: %d every %d%s", snap_len, snap_period,
                 R > 1 ? ", with a CIC" : !h->raw ? ", from a block without them" : "");
        return -1;
    }
    if (cfg->port2 && !h->ports) {
        snprintf(err, cap, "channels on the second receiver: this channelizer has one input");
        return -1;
    }
    h->ctrl = 0;
    wr(h, RDOF_CHZHW_CTRL, h->ctrl);
    if (h->ports)
        wr(h, RDOF_CHZHW_PORTS, cfg->port2);
    h->port2 = cfg->port2;
    wr(h, RDOF_CHZHW_DECIM, (uint32_t)cfg->decim);
    wr(h, RDOF_CHZHW_TAPS, (uint32_t)cfg->taps);
    wr(h, RDOF_CHZHW_CHANNELS, (uint32_t)cfg->channels);
    wr(h, RDOF_CHZHW_OUT_SHIFT, (uint32_t)cfg->out_shift);
    wr(h, RDOF_CHZHW_SNAP_PERIOD, (uint32_t)snap_period);
    wr(h, RDOF_CHZHW_SNAP_LEN, (uint32_t)snap_len);
    if (h->max_cic) {
        wr(h, RDOF_CHZHW_CIC_R, (uint32_t)R);
        wr(h, RDOF_CHZHW_CIC_SHIFT, (uint32_t)cfg->cic_shift);
    }
    for (int i = 0; i < cfg->taps; i++)
        wr(h, RDOF_CHZHW_COEF + 4u * (uint32_t)i, (uint32_t)cfg->coef[i]);
    for (int c = 0; c < cfg->channels; c++) {
        wr(h, RDOF_CHZHW_INC + 4u * (uint32_t)c, cfg->inc[c]);
        wr(h, RDOF_CHZHW_PHASE0 + 4u * (uint32_t)c, cfg->phase0[c]);
    }
    h->nch = cfg->channels;
    h->ctrl = RDOF_CHZHW_CTRL_ENABLE;
    wr(h, RDOF_CHZHW_CTRL, h->ctrl);
    return 0;
}

void rdof_chzhw_set_inc(rdof_chzhw_t *h, const uint32_t *inc)
{
    rdof_chzhw_set_steps(h, inc, h->port2);
}

int rdof_chzhw_set_steps(rdof_chzhw_t *h, const uint32_t *inc, uint32_t port2)
{
    if (port2 && !h->ports)
        return -1;
    if (inc)
        for (int c = 0; c < h->nch; c++)
            wr(h, RDOF_CHZHW_INC + 4u * (uint32_t)c, inc[c]);
    if (h->ports)
        wr(h, RDOF_CHZHW_PORTS, port2);
    h->port2 = port2;
    h->ctrl ^= RDOF_CHZHW_CTRL_APPLY;
    wr(h, RDOF_CHZHW_CTRL, h->ctrl);
    return 0;
}

uint32_t rdof_chzhw_status(const rdof_chzhw_t *h)
{
    return rd(h, RDOF_CHZHW_STATUS);
}

uint32_t rdof_chzhw_frames(const rdof_chzhw_t *h)
{
    return rd(h, RDOF_CHZHW_FRAMES);
}

void rdof_chzhw_stop(rdof_chzhw_t *h)
{
    h->ctrl = 0;
    wr(h, RDOF_CHZHW_CTRL, 0);
}

/* ── the frames ── */

void rdof_chzhw_rx_init(rdof_chzhw_rx_t *r, int channels,
                        void (*on_ch)(void *ctx, uint32_t seq, const rdof_iq16_t *x, int n),
                        void (*on_raw)(void *ctx, uint32_t seq, const rdof_iq16_t *x, int n), void *ctx)
{
    memset(r, 0, sizeof *r);
    r->channels = channels;
    r->on_ch = on_ch;
    r->on_raw = on_raw;
    r->ctx = ctx;
}

/* The words the frame headed by w takes, or 0 if w isn't a header this stream can have. */
static size_t frame_len(const rdof_chzhw_rx_t *r, uint64_t w)
{
    if ((w >> 48) != RDOF_CHZFX_MAGIC)
        return 0;
    const int type = (int)(w >> 44 & 0xF), n = (int)(w >> 32 & 0xFFF);
    if (!(type == RDOF_CHZFX_FRAME_CH && n == r->channels) &&
        !(type == RDOF_CHZFX_FRAME_RAW && n >= 1 && n <= RDOF_CHZFX_MAX_DECIM))
        return 0;
    const size_t words = rdof_chzfx_frame_words(n);
    return words <= RDOF_CHZHW_RX_WORDS ? words : 0;
}

static void deliver(rdof_chzhw_rx_t *r, const uint64_t *w, size_t words)
{
    rdof_chzfx_frame_t f;
    if (rdof_chzfx_unframe(w, words, &f) <= 0)
        return;
    rdof_iq16_t x[2 * RDOF_CHZHW_RX_WORDS];
    for (int k = 0; k < f.n; k++)
        x[k] = rdof_chzfx_frame_sample(&f, k);
    if (f.type == RDOF_CHZFX_FRAME_RAW) {
        r->raw_frames++;
        if (r->on_raw)
            r->on_raw(r->ctx, f.seq, x, f.n);
        return;
    }
    if (r->have_seq && f.seq != r->next_seq) {
        const uint32_t gap = f.seq - r->next_seq;
        if (gap < 0x80000000u)
            r->lost += gap;
    }
    r->have_seq = 1;
    r->next_seq = f.seq + 1;
    r->ch_frames++;
    if (r->on_ch)
        r->on_ch(r->ctx, f.seq, x, f.n);
}

void rdof_chzhw_rx_feed(rdof_chzhw_rx_t *r, const uint64_t *w, size_t n)
{
    size_t i = 0;
    if (r->npart) { /* a frame begun in the last buffer */
        const size_t need = frame_len(r, r->part[0]), take = need - r->npart < n ? need - r->npart : n;
        memcpy(r->part + r->npart, w, take * sizeof *w);
        r->npart += take;
        i = take;
        if (r->npart < need)
            return;
        deliver(r, r->part, need);
        r->npart = 0;
    }
    while (i < n) {
        const size_t len = frame_len(r, w[i]);
        if (!len) {
            r->junk++;
            i++;
        } else if (i + len <= n) {
            deliver(r, w + i, len);
            i += len;
        } else {
            memcpy(r->part, w + i, (n - i) * sizeof *w);
            r->npart = n - i;
            i = n;
        }
    }
}

/* ── the TX interpolator ── */

/* GAIN for R: 2^shift / R^(order - 1), or 0 if it doesn't fit GAIN's bits */
static uint64_t duc_gain(const rdof_chzhw_duc_t *d, int r)
{
    uint64_t p = 1;
    for (int k = 1; k < d->order; k++)
        p *= (uint64_t)r;
    const uint64_t g = (UINT64_C(1) << d->shift) / p;
    return g >= 1 && g < UINT64_C(1) << d->gain_bits ? g : 0;
}

int rdof_chzhw_duc_probe(rdof_chzhw_duc_t *d, const rdof_chzhw_io_t *io, char *err, size_t cap)
{
    memset(d, 0, sizeof *d);
    d->io = *io;
    const uint32_t id = d->io.rd(d->io.ctx, RDOF_CHZHW_DUC_ID);
    if (id != RDOF_CHZHW_DUC_ID_RTX1) {
        snprintf(err, cap, "the TX interpolator's ID is 0x%08x, not 0x%08x", (unsigned)id, RDOF_CHZHW_DUC_ID_RTX1);
        return -1;
    }
    const uint32_t c = d->io.rd(d->io.ctx, RDOF_CHZHW_DUC_CAPS);
    d->order = (int)(c & 0xFF);
    d->r_bits = (int)(c >> 8 & 0xFF);
    d->gain_bits = (int)(c >> 16 & 0xFF);
    d->shift = (int)(c >> 24);
    if (d->order < 1 || d->order > 4 || d->r_bits < 2 || d->r_bits > 16 || d->gain_bits < 1 || d->gain_bits > 31 ||
        d->shift > 62 || rdof_chzhw_duc_min_r(d) > rdof_chzhw_duc_max_r(d)) {
        snprintf(err, cap, "the TX interpolator's CAPS make no sense: 0x%08x", (unsigned)c);
        return -1;
    }
    const uint32_t c2 = d->io.rd(d->io.ctx, RDOF_CHZHW_DUC_CAPS2);
    d->tx2 = !!(c2 & RDOF_CHZHW_DUC_CAPS2_TX2);
    d->nco = !!(c2 & RDOF_CHZHW_DUC_CAPS2_NCO);
    rdof_chzhw_duc_stop(d);
    return 0;
}

int rdof_chzhw_duc_min_r(const rdof_chzhw_duc_t *d)
{
    int r = 2;
    while (r <= rdof_chzhw_duc_max_r(d) && !duc_gain(d, r))
        r++;
    return r;
}

int rdof_chzhw_duc_max_r(const rdof_chzhw_duc_t *d)
{
    return (1 << d->r_bits) - 1;
}

static uint32_t duc_ctrl(unsigned lanes)
{
    return RDOF_CHZHW_DUC_CTRL_ON | (lanes & 2u ? RDOF_CHZHW_DUC_CTRL_TX2 : 0) |
           (lanes & 1u ? 0 : RDOF_CHZHW_DUC_CTRL_TX1_OFF);
}

int rdof_chzhw_duc_start(rdof_chzhw_duc_t *d, int r, char *err, size_t cap)
{
    return rdof_chzhw_duc_start_lanes(d, r, 1u, err, cap);
}

int rdof_chzhw_duc_start_lanes(rdof_chzhw_duc_t *d, int r, unsigned lanes, char *err, size_t cap)
{
    if ((lanes & 2u) && !d->tx2) {
        snprintf(err, cap, "TX2 through the TX interpolator: this one has TX1's lane only");
        return -1;
    }
    if (r < rdof_chzhw_duc_min_r(d) || r > rdof_chzhw_duc_max_r(d)) {
        snprintf(err, cap, "an interpolation of %d: the TX interpolator takes %d to %d", r, rdof_chzhw_duc_min_r(d),
                 rdof_chzhw_duc_max_r(d));
        return -1;
    }
    rdof_chzhw_duc_stop(d);
    d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_INTERP, (uint32_t)r);
    d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_GAIN, (uint32_t)duc_gain(d, r));
    if (d->nco) {
        d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_INC0, 0);
        d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_INC1, 0);
    }
    d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_CTRL, d->tx2 ? duc_ctrl(lanes) : RDOF_CHZHW_DUC_CTRL_ON);
    d->r = r;
    d->lanes = d->tx2 ? lanes & 3u : 1u;
    return 0;
}

int rdof_chzhw_duc_set_lanes(rdof_chzhw_duc_t *d, unsigned lanes)
{
    if ((lanes & 2u) && !d->tx2)
        return -1;
    if (!d->tx2) /* an older one: TX1 always */
        return lanes & 1u ? 0 : -1;
    d->lanes = lanes & 3u;
    if (d->r)
        d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_CTRL, duc_ctrl(d->lanes));
    return 0;
}

int rdof_chzhw_duc_set_nco(rdof_chzhw_duc_t *d, int tx, uint32_t inc)
{
    if (!d->nco)
        return inc ? -1 : 0;
    d->io.wr(d->io.ctx, tx ? RDOF_CHZHW_DUC_INC1 : RDOF_CHZHW_DUC_INC0, inc);
    return 0;
}

uint32_t rdof_chzhw_duc_status(const rdof_chzhw_duc_t *d)
{
    return d->io.rd(d->io.ctx, RDOF_CHZHW_DUC_STATUS);
}

void rdof_chzhw_duc_stop(rdof_chzhw_duc_t *d)
{
    d->io.wr(d->io.ctx, RDOF_CHZHW_DUC_CTRL, 0);
    d->r = 0;
    d->lanes = 0;
}

#endif

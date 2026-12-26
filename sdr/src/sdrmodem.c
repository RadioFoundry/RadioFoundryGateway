// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The SDR as an MMDVM modem (rdof/sdr/sdrmodem.h). Written from the MMDVM
 * modem protocol as RadioFoundry's docs/spec/mmdvm-protocol.md writes it
 * down (MIT, commit 1ce780d1): protocol 1 replies, status layout, NAK reasons,
 * a simplex modem's 60 ms burst spacing and DMR_LOST.
 */
#include "rdof/sdr/sdrmodem.h"

#if RDOF_FEATURE_SDR

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "rdof/duplex.h"
#include "rdof/layer2.h"
#include "rdof/pdu.h"
#if RDOF_SDRMODEM_NOISE
#include "rdof/signoise.h"
#endif

#define LEAD_SYMBOLS 24  /* how far ahead of the pull position a burst is queued: 5 ms */
#define MUTE_48K 720     /* half a slot: a heard burst this close to one sent is ours */
#define CACH_SYMBOLS 12
#define DATA_BUSY_48K 17280 /* 360 ms: an inbound slot stays busy this long after a data burst */
#define DC_STALE_48K 48000  /* DCDM: a slot timing nothing has used for 1 s is dropped */

enum { NAK_UNKNOWN = 1, NAK_WRONG_MODE = 2, NAK_INVALID = 4, NAK_NO_SPACE = 5 };

#define ODR_SPLIT 0xD6
#define ROLE_TX 1
#define ROLE_RX 2
#define AT_HOLD_48K (2 * 48000)    /* SET_AT's mask falls back to idle this long after the last one */
#define PREBUFFER 3                /* SET_ROLE's defaults (split-duplex.md 3.2) */
#define POWER_CAP 64
#define MAX_KEY_S 180
#define COOLDOWN_S 20
#define LEASE_S 10                 /* SET_ROLE's default */
#define EPOCH_VALID_48K (120 * 48000) /* an epoch older than this labels nothing (split-duplex.md 7) */
#define TAIL_48K 48000             /* radios stay on the slot timing this long after an unkey (repeater.md R2.6): 1 s */
#define SLOT_GUARD_US 1250         /* an inbound burst starts this long after its slot (30 ms less 27.5, halved) */

#define RX_DELAY_48K(m) (40 + ((m)->rx_fs > 48000 ? 8 : 0)) /* the receiver reports a burst this late */
#define GUARD_MS 40                /* TX_SCHED: a burst due sooner than this is late (INFO byte 12) */
#define HORIZON 32                 /* TX_SCHED: slots ahead it takes (INFO byte 13) */

static void send(rdof_sdrmodem_t *m, uint8_t cmd, const uint8_t *p, size_t len)
{
    uint8_t f[300];
    size_t n = rdof_mmdvm_frame(cmd, p, len, f, sizeof f);
    if (n && m->io.reply)
        m->io.reply(m->io.ctx, f, n);
}

static void ack(rdof_sdrmodem_t *m, uint8_t cmd) { send(m, RDOF_MMDVM_ACK, &cmd, 1); }

static void nak(rdof_sdrmodem_t *m, uint8_t cmd, int why, const char *text)
{
    uint8_t p[2] = {cmd, (uint8_t)why};
    m->refused++;
    snprintf(m->error, sizeof m->error, "%s", text);
    send(m, RDOF_MMDVM_NAK, p, 2);
}

static int space(const rdof_sdrmodem_t *m, int s) { return RDOF_SDRMODEM_QUEUE - m->qn[s]; }

bool rdof_sdrmodem_transmitting(const rdof_sdrmodem_t *m)
{
    return m->keyed || m->sx_on || m->qn[0] || m->qn[1] || (m->mod_ok && !rdof_mod_idle(&m->mod));
}

/* Where the receiver reports a burst whose symbol 0 the modulator put at tx sample s. */
static int64_t heard_at(const rdof_sdrmodem_t *m, int64_t s)
{
    return s * 48000 / (int64_t)m->tx_fs + RX_DELAY_48K(m) + m->tx_late48;
}

/* Where the modulator would have put symbol 0 of a burst the receiver reports at 48 kS/s position p (heard_at's
 * inverse). */
static int64_t tx_at(const rdof_sdrmodem_t *m, int64_t p)
{
    return (p - RX_DELAY_48K(m) - m->tx_late48) * (int64_t)m->tx_fs / 48000;
}

static void remember(rdof_sdrmodem_t *m, int64_t start, const uint8_t *b)
{
    memcpy(m->sent_b[m->nsent % RDOF_SDRMODEM_SENT], b, RDOF_BURST_BYTES);
    m->sent48[m->nsent++ % RDOF_SDRMODEM_SENT] = heard_at(m, start);
}

bool rdof_sdrmodem_muted_at(const rdof_sdrmodem_t *m, int64_t p)
{
    if (m->duplex)
        return false;
    for (int i = 0; i < RDOF_SDRMODEM_SENT && i < m->nsent; i++)
        if (p > m->sent48[i] - MUTE_48K && p < m->sent48[i] + MUTE_48K)
            return true;
    return false;
}

int rdof_sdrmodem_sent_bits(const rdof_sdrmodem_t *m, int64_t p, int64_t within48, const uint8_t *b)
{
    int best = -1;
    for (int i = 0; i < RDOF_SDRMODEM_SENT && i < m->nsent; i++) {
        if (p <= m->sent48[i] - within48 || p >= m->sent48[i] + within48)
            continue;
        int d = 0;
        for (int k = 0; k < RDOF_BURST_BYTES; k++)
            d += __builtin_popcount((unsigned)(m->sent_b[i][k] ^ b[k]));
        if (best < 0 || d < best)
            best = d;
    }
    return best;
}

int rdof_sdrmodem_init(rdof_sdrmodem_t *m, const rdof_sdrmodem_io_t *io, uint32_t rx_fs, uint32_t tx_fs, bool can_full)
{
    memset(m, 0, sizeof *m);
    m->io = *io;
    m->rx_fs = rx_fs;
    m->tx_fs = tx_fs;
    m->can_full = can_full;
    m->channel = -1;
    m->dc_last = INT64_MIN;
    m->key_k = -1;
    m->rf_level = 255;
    m->at_override = -1;
#if RDOF_SDRMODEM_LEAD
    m->lead_i = -1;
#endif
#if RDOF_FEATURE_REPEATER
    const uint8_t null5[5] = {0};
    uint8_t sl9[9];
    rdof_short_lc(null5, sl9);
    rdof_short_lc_rows(sl9, m->slc);
    memcpy(m->slc_next, m->slc, sizeof m->slc);
#endif
    rdof_mmdvm_reader_init(&m->reader);
    if (rx_fs < 48000 || rx_fs % 48000 || rdof_mod_init(&m->mod, tx_fs, 0.0, 4.0, 1.0f, 4, 0) != 0) {
        rdof_mod_free(&m->mod);
        snprintf(m->error, sizeof m->error, "the modulator won't run at %lu S/s", (unsigned long)tx_fs);
        return -1;
    }
    m->mod_ok = true;
    return 0;
}

void rdof_sdrmodem_free(rdof_sdrmodem_t *m)
{
#if RDOF_SDRMODEM_NOISE
    rdof_sdrmodem_noise(m, NULL);
#endif
    if (m->mod_ok)
        rdof_mod_free(&m->mod);
    m->mod_ok = false;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ── UTC slot timing ──────────────────────────────────────────────────────── */

void rdof_sdrmodem_grid(rdof_sdrmodem_t *m, bool on, int offset_us)
{
    if (on != m->grid || offset_us != m->grid_offset_us)
        m->grid_placed = false;
    m->grid = on;
    m->grid_offset_us = offset_us;
}

void rdof_sdrmodem_grid_map(rdof_sdrmodem_t *m, bool ok, int64_t i0, int64_t t0_ns, double rate)
{
    m->grid_ok = ok && rate > 0;
    if (m->grid_ok)
        m->grid_i0 = i0, m->grid_t0 = t0_ns, m->grid_rate = rate;
}

/* The modulator's offset for a carrier at hz, off Hz from the TX LO: the LO and the sample clock both run
 * carrier_ppm fast, so what's sent comes out at (LO + offset) (1 + ppm); asked for hz / (1 + ppm). */
static double carrier_off(const rdof_sdrmodem_t *m, double hz, double off)
{
    const double e = m->carrier_ppm * 1e-6;
    return off - hz * e / (1.0 + e);
}

static void retune_carrier(rdof_sdrmodem_t *m)
{
    if (m->mod_ok)
        rdof_mod_set_offset(&m->mod, carrier_off(m, (double)m->tx_hz, m->tune_off_hz));
}

void rdof_sdrmodem_carrier_ppm(rdof_sdrmodem_t *m, double ppm)
{
    m->carrier_ppm = ppm;
    retune_carrier(m);
}

static void key_up(rdof_sdrmodem_t *m)
{
    if (m->keyed) { /* the unkey still waits for its last slot: called off, the carrier and its time limit run on */
        m->unkey = false;
        return;
    }
    m->key_hz = m->tx_hz;
    m->keyed = true;
    m->unkey = false;
    m->ramp_up = true;
    m->key_k = -1;
    m->keyed_at48 = m->now48;
    if (m->role != ROLE_TX)
        m->slot_k = -1; /* placed at the next pull; the TX half's slot clock runs on */
}

void rdof_sdrmodem_preempt(rdof_sdrmodem_t *m)
{
    m->qn[0] = m->qn[1] = 0;
    m->sx_on = false;
    if (m->keyed)
        m->unkey = true;
}

void rdof_sdrmodem_simplex_hold(rdof_sdrmodem_t *m, bool on)
{
    m->sx_hold = on;
    if (!on)
        m->sx_on = false;
}

void rdof_sdrmodem_set_transmit(rdof_sdrmodem_t *m, bool transmit)
{
    m->stopped = !transmit;
    if (m->stopped && m->keyed)
        m->unkey = true;
    else if (!m->stopped && m->hold && m->duplex && (!m->keyed || m->unkey))
        key_up(m);
}

void rdof_sdrmodem_set_source(rdof_sdrmodem_t *m, const rdof_sdrmodem_source_t *src)
{
    memset(&m->src, 0, sizeof m->src);
    if (src)
        m->src = *src;
    m->src_has = false;
}

bool rdof_sdrmodem_hold_key(rdof_sdrmodem_t *m, bool on)
{
    if (!m->duplex)
        return false;
    m->hold = on;
    if (on && !m->stopped && (!m->keyed || m->unkey))
        key_up(m);
    else if (!on && m->keyed)
        m->unkey = true;
    return true;
}

static bool mapped(const rdof_sdrmodem_t *m) { return m->grid && m->grid_ok; }

/* UTC ns of 48 kS/s position p48 (mapped only). */
static int64_t utc_of(const rdof_sdrmodem_t *m, double p48)
{
    return m->grid_t0 + (int64_t)llround((p48 - (double)m->grid_i0) * 1e9 / m->grid_rate);
}


bool rdof_sdrmodem_utc_slot(const rdof_sdrmodem_t *m, int64_t pos48, int64_t *n, int *ts, int64_t *utc_ns)
{
    if (!mapped(m))
        return false;
    int64_t start = utc_of(m, (double)(pos48 - RX_DELAY_48K(m))), err;
    *n = rdof_grid_inbound(start, m->grid_offset_us, ts, &err);
    if (utc_ns)
        *utc_ns = start;
    return true;
}

#if RDOF_FEATURE_REPEATER
/* The modulator sample at UTC u ns (mapped only). */
static double tx_of(const rdof_sdrmodem_t *m, int64_t u)
{
    return ((double)m->grid_i0 + (double)(u - m->grid_t0) * m->grid_rate / 1e9) * (double)m->tx_fs / 48000.0;
}

/* Where slot k should start (its CACH's first symbol), in modulator samples: the host's ALIGN, else the UTC grid. */
static bool target_of(const rdof_sdrmodem_t *m, int64_t k, double *t)
{
    if (m->align_target) {
        *t = m->align_pos + (double)(k - m->align_k) * m->slot_p;
        return true;
    }
    if (mapped(m) && m->grid_placed) {
        *t = tx_of(m, rdof_grid_boundary(m->grid_n0 + k, m->grid_offset_us));
        return true;
    }
    return false;
}

/* Unkeyed (or a key-up's first slot): the slot clock snapped to its target, slot_k the first slot at or after
 * sample from. False with nothing to snap to. */
static bool place(rdof_sdrmodem_t *m, int64_t from, int64_t slot)
{
    int64_t k;
    if (m->align_target) {
        k = m->align_k + (int64_t)ceil(((double)from - m->align_pos) / m->slot_p);
    } else if (mapped(m)) {
        int64_t b, n = rdof_grid_next_boundary(utc_of(m, (double)from * 48000.0 / (double)m->tx_fs), m->grid_offset_us, &b);
        if (!m->grid_placed) {
            m->grid_n0 = n & ~(int64_t)3; /* TS1 on even n; the short LC's 4-slot cycle on n mod 4 */
            m->grid_placed = true;
        }
        k = n - m->grid_n0;
        if (!m->aligned)
            m->counter_base = (uint32_t)(uint64_t)m->grid_n0;
    } else {
        return false;
    }
    double t;
    target_of(m, k, &t);
    if (t < (double)from) /* rounding: the next one */
        target_of(m, ++k, &t);
    int64_t base = llround(t) - k * slot;
    if (m->clock_running && base != m->base)
        m->grid_snaps++;
    m->base = base;
    m->slot_k = (long)k;
    m->grid_err_ns = 0;
    return true;
}

/* Keyed: slot slot_k's start against its target, steered a sample at most (slipped or inserted before it). */
static void steer(rdof_sdrmodem_t *m, int64_t slot)
{
    double t;
    if (!target_of(m, m->slot_k, &t))
        return;
    double err = (double)(m->base + (int64_t)m->slot_k * slot) - t;
    m->grid_err_ns = (int64_t)llround(err * 1e9 / (double)m->tx_fs);
    int64_t step = llround(err);
    step = step > 1 ? 1 : step < -1 ? -1 : step;
    if (step) {
        m->base -= step;
        m->grid_slips++;
    }
}
#endif

/* ── split duplex ─────────────────────────────────────────────────────────── */
#if RDOF_FEATURE_REPEATER

static void put_le(uint8_t *p, uint32_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* The modem clock: the 48 kS/s sample counter in µs (wraps as a u32). */
static uint32_t us_at(int64_t p48) { return (uint32_t)(uint64_t)(p48 * 125 / 6); }

static int64_t clock48(const rdof_sdrmodem_t *m)
{
    int64_t t = m->io.now48 ? m->io.now48(m->io.ctx) : m->now48;
    return t > m->now48 ? t : m->now48;
}

static bool epoch_valid(const rdof_sdrmodem_t *m, int64_t now)
{
    return m->role == ROLE_RX && m->has_epoch && now - m->epoch_at48 <= EPOCH_VALID_48K;
}

/* It can be the TX half: the modulator runs and the front end has a transmitter (tx_tune). */
static bool can_tx(const rdof_sdrmodem_t *m) { return m->mod_ok && m->io.tx_tune; }

/* What a role had, dropped (a role change or its end). */
static void drop_role(rdof_sdrmodem_t *m)
{
    m->has_epoch = false;
    m->keyed = m->unkey = false;
    m->qn[0] = m->qn[1] = 0;
    m->slot_k = -1;
    m->tail_k = 0;
    m->sx_on = false;
    m->clock_running = false;
    m->has_at = false;
    m->at_mask = m->at_mode = 0;
    m->cool_until48 = 0;
    for (int s = 0; s < 2; s++)
        m->streaming[s] = m->tx_active[s] = m->last_term[s] = false;
    m->stream_mode = 0;
    m->aligned = m->align_target = false;
    m->align_flags = 0;
    m->counter_base = 0;
    m->grid_placed = false;
    memset(m->sched, 0, sizeof m->sched);
}

/* The role ends when no 0xD6 request has come for its lease. */
static void check_lease(rdof_sdrmodem_t *m, int64_t now)
{
    if (m->role && now - m->role_at48 > (int64_t)m->lease_s * 48000) {
        m->role = 0;
        drop_role(m);
        m->lease_expiries++;
    }
}

int rdof_sdrmodem_at(const rdof_sdrmodem_t *m)
{
    if (m->role != ROLE_TX)
        return rdof_sdrmodem_busy(m);
    int mask = m->has_at && m->now48 - m->at_at48 <= AT_HOLD_48K ? m->at_mask : 0;
    if (m->at_mode == 0)
        mask |= (m->tx_active[0] ? 1 : 0) | (m->tx_active[1] ? 2 : 0);
    return mask;
}

/* µs on the modem clock at modulator sample s. */
static uint32_t us_tx(const rdof_sdrmodem_t *m, int64_t s) { return (uint32_t)(uint64_t)(s * 1000000 / (int64_t)m->tx_fs); }

static int flags_of(const rdof_sdrmodem_t *m, int64_t now)
{
    return (epoch_valid(m, now) ? 0x01 : 0) | (m->role == ROLE_TX && m->keyed ? 0x02 : 0) |
           (m->role == ROLE_TX && now < m->cool_until48 ? 0x04 : 0) |
           (m->role == ROLE_TX && m->clock_running ? 0x08 : 0);
}

/* Outbound slot n after the epoch holds a burst whose slot started at t: TS1 when n is even, TS2 when odd (aligned
 * timing, ETSI TS 102 361-1 5.1.1 table 5.1: a radio's TSx burst is under outbound TSx, as an MMDVM labels it); 0
 * without a valid epoch. */
static int label_of(rdof_sdrmodem_t *m, int64_t pos48)
{
    if (!epoch_valid(m, m->now48))
        return 0;
    int64_t dt_ns = (int64_t)(int32_t)(us_at(pos48) - SLOT_GUARD_US - m->epoch_us) * 1000;
    int64_t p = m->period_ns;
    int64_t n = dt_ns >= 0 ? (dt_ns + p / 2) / p : -((-dt_ns + p / 2) / p);
    m->residual_us = (int32_t)((dt_ns - n * p) / 1000);
    return (n & 1) == 0 ? 1 : 2;
}

int rdof_sdrmodem_label(rdof_sdrmodem_t *m, int64_t pos48) { return label_of(m, pos48); }

static void split_reply(rdof_sdrmodem_t *m, uint8_t sub, uint8_t result, const uint8_t *d, size_t n)
{
    uint8_t b[2 + RDOF_OPS_STATUS_LEN] = {sub, result};
    if (n)
        memcpy(b + 2, d, n);
    send(m, ODR_SPLIT, b, 2 + n);
}

static size_t split_info(const rdof_sdrmodem_t *m, int64_t now, uint8_t b[16])
{
    b[0] = 1;                                 /* extension version */
    b[1] = (uint8_t)(0x02 | (can_tx(m) ? 0x01 : 0)); /* roles offered: RX always, TX when it can send */
    b[2] = (uint8_t)m->role;
    b[3] = can_tx(m) ? RDOF_SDRMODEM_QUEUE : 0; /* TX buffer per slot */
    b[4] = can_tx(m) ? 1 : 0;                 /* our CACH bits on air */
    put_le(b + 5, us_at(now), 4);
    b[9] = (uint8_t)flags_of(m, now);
    const unsigned caps = can_tx(m) ? RDOF_OPS_SCHEDULE | RDOF_OPS_ALIGN : 0; /* RadioFoundry's UTC additions (rdof/splitops.h) */
    put_le(b + RDOF_OPS_CAPS_AT, caps, 2);
    b[RDOF_OPS_GUARD_AT] = GUARD_MS;
    b[RDOF_OPS_HORIZON_AT] = HORIZON;
    put_le(b + RDOF_OPS_AIR_DELAY_AT, 0, 2); /* unknown: the front end's own latency after the sample position */
    return RDOF_OPS_INFO_LEN;
}

static void split_status(rdof_sdrmodem_t *m, int64_t now)
{
    uint8_t b[RDOF_OPS_STATUS_LEN] = {0};
    b[0] = (uint8_t)m->role;
    b[1] = (uint8_t)flags_of(m, now);
    b[2] = (uint8_t)(m->role == ROLE_TX ? 0 : rdof_sdrmodem_busy(m));
    if (m->role == ROLE_TX) {
        b[3] = (uint8_t)rdof_sdrmodem_at(m);
        b[4] = (uint8_t)m->qn[0];
        b[5] = (uint8_t)m->qn[1];
        put_le(b + 6, m->underruns[0], 2);
        put_le(b + 8, m->underruns[1], 2);
        put_le(b + 10, m->idle_bursts, 2);
        put_le(b + 12, m->cach_bursts, 2);
        put_le(b + 14, m->short_lcs, 2);
        put_le(b + 26, (uint32_t)(m->keyed ? (now - m->keyed_at48) / 48000 : 0), 2);
        put_le(b + 28, m->bad_short_lcs, 2);
    }
    put_le(b + 16, m->labeled[0], 2);
    put_le(b + 18, m->labeled[1], 2);
    put_le(b + 20, m->unlabeled, 2);
    put_le(b + 22, (uint32_t)(int16_t)(m->residual_us < -32768 ? -32768 : m->residual_us > 32767 ? 32767
                                                                                                   : m->residual_us),
           2);
    int64_t age = m->has_epoch ? (now - m->epoch_at48) / 48000 : 65535;
    put_le(b + 24, (uint32_t)(age > 65535 ? 65535 : age), 2);
    put_le(b + 30, m->lease_expiries, 2);
    const rdof_ops_status_t st = {(uint16_t)m->sched_sent,     (uint16_t)m->sched_late,    (uint16_t)m->sched_early_full,
                                (uint16_t)m->sched_replaced, (uint16_t)m->sched_cooling, m->align_phase_us,
                                m->align_flags};
    rdof_ops_put_status_ext(b, &st);
    split_reply(m, 6, 0, b, sizeof b);
}

/* ALIGN (rdof/splitops.h): slot `counter` starts at modem µs t_us. Unkeyed the slot clock snaps there, at once (the
 * reply says 04 as RadioFoundry's does; STATUS 46 already shows it done); keyed only the counter is taken, if the slot clock
 * is within 1 ms of it on the same parity, else result 0 with flag 10. Either stream mode. */
static void split_align(rdof_sdrmodem_t *m, const uint8_t *d, size_t n, int64_t now)
{
    const uint8_t sub = RDOF_OPS_SUB_ALIGN;
    uint8_t b[5];
    if (m->role != ROLE_TX) {
        split_reply(m, sub, 2, NULL, 0);
        return;
    }
    const uint32_t t_us = n >= 12 ? le32(d) : 0, period = n >= 12 ? le32(d + 4) : 0, c = n >= 12 ? le32(d + 8) : 0;
    if (n < 12 || (period && (period < 29990000u || period > 30010000u))) {
        split_reply(m, sub, 4, NULL, 0);
        return;
    }
    const int64_t slot = rdof_mod_slot_samples(&m->mod), now_tx = now * (int64_t)m->tx_fs / 48000;
    const double target = (double)now_tx + (double)(int32_t)(t_us - us_tx(m, now_tx)) * m->tx_fs / 1e6;
    int64_t j = 0;
    double phase = 0;
    if (m->clock_running) { /* the slot clock's boundary nearest the target */
        j = llround((target - (double)m->base) / (double)slot);
        phase = ((double)(m->base + j * slot) - target) * 1e6 / m->tx_fs;
    }
    int flags;
    if (!m->keyed) {
        double per = period ? period / 30e6 : m->align_target ? m->slot_p / (double)slot : 1.0;
        m->align_target = true;
        m->align_pos = target;
        m->align_k = c & 3; /* slot k's parity and 4-slot cycle are its counter's */
        m->slot_p = (double)slot * per;
        m->counter_base = c - (uint32_t)m->align_k;
        if (m->clock_running) /* numbered from it now, not at the next pull */
            place(m, m->mod.pos + rdof_mod_samples(&m->mod, LEAD_SYMBOLS), slot);
        /* 08 too: unlike RadioFoundry's, this slot clock keeps the period (slot_p) */
        flags = RDOF_OPS_SNAPPING | RDOF_OPS_ALIGNED | (period ? RDOF_OPS_PERIOD_APPLIED : 0);
    } else if (fabs(phase) < RDOF_OPS_ALIGNED_US && (((m->counter_base + (uint32_t)j) - c) & 1) == 0) {
        m->counter_base = c - (uint32_t)j;
        flags = RDOF_OPS_ALIGNED;
    } else { /* result 0: the phase tells how far a key-up drifted; nothing changes */
        put_le(b, (uint32_t)(int32_t)lrint(phase), 4);
        b[4] = RDOF_OPS_NOT_APPLIED;
        split_reply(m, sub, 0, b, 5);
        return;
    }
    m->aligned = true;
    m->align_phase_us = (int32_t)lrint(phase);
    m->align_flags = RDOF_OPS_ALIGNED | RDOF_OPS_COUNTER_BASE; /* STATUS 46: done */
    put_le(b, (uint32_t)m->align_phase_us, 4);
    b[4] = (uint8_t)flags;
    split_reply(m, sub, 0, b, 5);
}

static int64_t slot_of(const rdof_sdrmodem_t *m, uint32_t c) { return (int64_t)(int32_t)(c - m->counter_base); }

/* TX_SCHED: a burst for the slot with counter c, in stream mode 1 with a counter base (an ALIGN, snapped back after
 * any retune). */
static void split_sched(rdof_sdrmodem_t *m, const uint8_t *d, size_t n, int64_t now)
{
    const uint8_t sub = RDOF_OPS_SUB_TX_SCHED;
    uint8_t b[5];
    if (n < 6 + RDOF_BURST_BYTES) {
        split_reply(m, sub, 4, NULL, 0);
        return;
    }
    const uint32_t c = le32(d);
    const int slot_no = d[4];
    if (m->role != ROLE_TX || m->stream_mode != RDOF_OPS_STREAM_SCHEDULED || !m->aligned || m->stopped) {
        split_reply(m, sub, 2, NULL, 0);
        return;
    }
    put_le(b, c, 4);
    if (now < m->cool_until48) { /* the cool-down: result 0, outcome 4 */
        m->sched_cooling++;
        b[4] = RDOF_SCHED_FULL;
        split_reply(m, sub, 0, b, 5);
        return;
    }
    if ((slot_no != 1 && slot_no != 2) || (slot_no == 1) != ((c & 1) == 0)) {
        split_reply(m, sub, 4, NULL, 0);
        return;
    }
    const int64_t slot = rdof_mod_slot_samples(&m->mod), now_tx = now * (int64_t)m->tx_fs / 48000;
    const int64_t k = slot_of(m, c), k_now = (now_tx - m->base) >= 0 ? (now_tx - m->base) / slot : -1;
    double start = (double)(m->base + k * slot);
    target_of(m, k, &start);
    int at = -1, used = 0, free_i = -1;
    for (int i = 0; i < RDOF_SDRMODEM_SCHED; i++) {
        if (m->sched[i].used) {
            used++;
            if (m->sched[i].counter == c)
                at = i;
        } else if (free_i < 0) {
            free_i = i;
        }
    }
    const uint8_t control = d[5];
    if (control == (RDOF_SYNC_DATA | RDOF_DT_IDLE) ||
        (control == (RDOF_SYNC_DATA | RDOF_DT_TERMINATOR_WITH_LC) && at >= 0 && m->sched[at].control == control)) {
        if (at >= 0) /* an idle burst or a repeated terminator: "nothing", the place cleared */
            m->sched[at].used = false;
        b[4] = RDOF_SCHED_QUEUED;
        split_reply(m, sub, 0, b, 5);
        return;
    }
    int outcome;
    if (start - (double)now_tx < GUARD_MS * (double)m->tx_fs / 1000) {
        m->sched_late++;
        outcome = RDOF_SCHED_LATE;
    } else if (k - k_now > HORIZON) {
        m->sched_early_full++;
        outcome = RDOF_SCHED_EARLY;
    } else if (at >= 0) {
        m->sched_replaced++;
        outcome = RDOF_SCHED_REPLACED;
    } else if (free_i < 0) {
        m->sched_early_full++;
        outcome = RDOF_SCHED_FULL;
    } else {
        outcome = RDOF_SCHED_QUEUED;
        at = free_i;
    }
    (void)used;
    if (outcome == RDOF_SCHED_QUEUED || outcome == RDOF_SCHED_REPLACED) {
        m->sched[at].used = true;
        m->sched[at].counter = c;
        m->sched[at].control = control;
        memcpy(m->sched[at].burst, d + 6, RDOF_BURST_BYTES);
    }
    b[4] = (uint8_t)outcome;
    split_reply(m, sub, 0, b, 5);
}

static void split_cmd(rdof_sdrmodem_t *m, const uint8_t *p, size_t len)
{
    if (!len) {
        nak(m, ODR_SPLIT, NAK_INVALID, "0xD6 without a sub-command");
        return;
    }
    const int64_t now = clock48(m);
    check_lease(m, now);
    m->role_at48 = now;
    const uint8_t sub = p[0], *d = p + 1;
    const size_t n = len - 1;
    uint8_t b[16];
    switch (sub) {
    case 0: /* INFO */
        split_reply(m, sub, 0, b, split_info(m, now, b));
        break;
    case 1: /* SET_ROLE */
        if (!n || d[0] > 2) {
            split_reply(m, sub, 4, NULL, 0);
            break;
        }
        if (d[0] == ROLE_TX && !can_tx(m)) { /* no transmitter */
            split_reply(m, sub, 2, NULL, 0);
            break;
        }
        const int stream_mode = n > RDOF_OPS_STREAM_MODE_AT ? d[RDOF_OPS_STREAM_MODE_AT] : RDOF_OPS_STREAM_FIFO;
        if (stream_mode > RDOF_OPS_STREAM_SCHEDULED || (stream_mode && d[0] != ROLE_TX)) {
            split_reply(m, sub, 4, NULL, 0);
            break;
        }
        if (d[0] != m->role)
            drop_role(m);
        if (stream_mode != m->stream_mode)
            memset(m->sched, 0, sizeof m->sched);
        m->stream_mode = stream_mode;
        m->role = d[0];
        m->lease_s = n > 1 && d[1] ? d[1] : LEASE_S;
        m->power_cap = n > 2 && d[2] ? d[2] : POWER_CAP;
        m->prebuffer = n > 3 && d[3] ? d[3] : PREBUFFER;
        m->max_key48 = (int64_t)(n > 4 && d[4] ? d[4] * 10 : MAX_KEY_S) * 48000;
        m->cooldown48 = (int64_t)(n > 5 && d[5] ? d[5] : COOLDOWN_S) * 48000;
        split_reply(m, sub, 0, b, split_info(m, now, b));
        break;
    case 2: /* TIME */
        if (n < 8) {
            split_reply(m, sub, 4, NULL, 0);
            break;
        }
        memcpy(b, d, 8);
        put_le(b + 8, us_at(now), 4);
        put_le(b + 12, us_at(clock48(m)), 4);
        split_reply(m, sub, 0, b, 16);
        break;
    case 4: { /* SET_EPOCH */
        if (m->role != ROLE_RX) {
            split_reply(m, sub, 2, NULL, 0);
            break;
        }
        uint32_t period = n >= 8 ? le32(d + 4) : 0;
        if (!period)
            period = 30000000u;
        if (n < 4 || period < 29990000u || period > 30010000u) {
            split_reply(m, sub, 4, NULL, 0);
            break;
        }
        m->has_epoch = true;
        m->epoch_us = le32(d);
        m->period_ns = period;
        m->epoch_at48 = now;
        split_reply(m, sub, 0, NULL, 0);
        break;
    }
    case 6: /* STATUS */
        split_status(m, now);
        break;
    case 3: { /* GET_EPOCH: the latest outbound slot start, on the modem clock */
        if (m->role != ROLE_TX || !m->clock_running) {
            split_reply(m, sub, 2, NULL, 0);
            break;
        }
        const int64_t slot = rdof_mod_slot_samples(&m->mod), now_tx = now * (int64_t)m->tx_fs / 48000;
        int64_t k = now_tx - m->base;
        k = k >= 0 ? k / slot : -((-k + slot - 1) / slot);
        put_le(b, m->counter_base + (uint32_t)k, 4);
        put_le(b + 4, us_tx(m, m->base + k * slot), 4);
        b[8] = (uint8_t)((k & 1) ? 2 : 1); /* slot 1 first */
        b[9] = (uint8_t)((m->keyed ? 0x01 : 0) | 0x02);
        split_reply(m, sub, 0, b, 10);
        break;
    }
    case 5: /* SET_AT */
        if (m->role != ROLE_TX) {
            split_reply(m, sub, 2, NULL, 0);
            break;
        }
        if (!n || d[0] > 3 || (n > 1 && d[1] > 1)) {
            split_reply(m, sub, 4, NULL, 0);
            break;
        }
        m->at_mask = d[0];
        m->at_mode = n > 1 ? d[1] : 0;
        m->has_at = true;
        m->at_at48 = now;
        b[0] = (uint8_t)rdof_sdrmodem_at(m);
        split_reply(m, sub, 0, b, 1);
        break;
    case RDOF_OPS_SUB_ALIGN:
        if (!can_tx(m)) {
            split_reply(m, sub, 1, NULL, 0);
            break;
        }
        split_align(m, d, n, now);
        break;
    case RDOF_OPS_SUB_TX_SCHED:
        if (!can_tx(m)) {
            split_reply(m, sub, 1, NULL, 0);
            break;
        }
        split_sched(m, d, n, now);
        break;
    default:
        split_reply(m, sub, 1, NULL, 0);
    }
}

#else

int rdof_sdrmodem_label(rdof_sdrmodem_t *m, int64_t pos48) { return 0; }
int rdof_sdrmodem_at(const rdof_sdrmodem_t *m) { return rdof_sdrmodem_busy(m); }

#endif /* RDOF_FEATURE_REPEATER */

static void status(rdof_sdrmodem_t *m)
{
    uint8_t p[10] = {0};
    p[0] = RDOF_DMR_ENABLED;
    p[1] = (uint8_t)m->mode;
    p[2] = (uint8_t)((rdof_sdrmodem_transmitting(m) ? 0x01 : 0) |
                     (m->in_call[0] || m->in_call[1] || m->now48 - m->last48[0] < 4800 ||
                              m->now48 - m->last48[1] < 4800
                          ? 0x40
                          : 0));
    p[4] = (uint8_t)(m->role == ROLE_RX ? 0 : m->duplex || m->dcdm ? space(m, 0) : 10);
    p[5] = (uint8_t)(m->role == ROLE_RX ? 0 : space(m, 1));
    send(m, RDOF_MMDVM_GET_STATUS, p, sizeof p);
}

static void on_frame(void *ctx, uint8_t cmd, const uint8_t *p, size_t len)
{
    rdof_sdrmodem_t *m = ctx;
#if RDOF_FEATURE_REPEATER
    if (cmd == ODR_SPLIT) {
        split_cmd(m, p, len);
        return;
    }
    if (m->role == ROLE_RX) { /* receive only (split-duplex.md 4.2) */
        check_lease(m, clock48(m));
        if (cmd == RDOF_MMDVM_DMR_DATA1 || cmd == RDOF_MMDVM_DMR_DATA2) {
            nak(m, cmd, NAK_WRONG_MODE, "DMR data to the RX half");
            return;
        }
        if (cmd == RDOF_MMDVM_DMR_START || cmd == RDOF_MMDVM_DMR_SHORTLC || cmd == RDOF_MMDVM_DMR_ABORT) {
            ack(m, cmd);
            return;
        }
    }
#endif
    switch (cmd) {
    case RDOF_MMDVM_GET_VERSION: {
        uint8_t v[1 + sizeof RDOF_SDRMODEM_DESC] = {1};
        memcpy(v + 1, RDOF_SDRMODEM_DESC, sizeof RDOF_SDRMODEM_DESC - 1);
        send(m, cmd, v, sizeof v - 1);
        break;
    }
    case RDOF_MMDVM_GET_STATUS:
        status(m);
        break;
    case RDOF_MMDVM_SET_CONFIG:
        if (len < 7) {
            nak(m, cmd, NAK_INVALID, "SET_CONFIG too short");
            break;
        }
        if (!(p[0] & RDOF_MMDVM_SIMPLEX) && !m->can_full && !m->role) {
            nak(m, cmd, NAK_INVALID, "duplex asked for, but this front end is half duplex");
            break;
        }
        if (m->duplex != !(p[0] & RDOF_MMDVM_SIMPLEX))
            m->sx_on = false; /* a held simplex key ends with simplex */
        if (m->duplex && (p[0] & RDOF_MMDVM_SIMPLEX) && !m->role) {
            /* duplex to simplex: only the duplex queue ends a key (unkey), so a key left up stayed up for good and
             * the modem said it was transmitting with nothing on the air (a split repeater job ending keyed) */
            m->keyed = m->unkey = false;
            m->slot_k = -1;
            m->tail_k = 0;
            m->tx_active[0] = m->tx_active[1] = false;
        }
        m->duplex = !(p[0] & RDOF_MMDVM_SIMPLEX);
        if (m->dcdm != (!m->duplex && (p[0] & RDOF_MMDVM_DCDM) && !m->role))
            m->dc_timed = false;
        m->dcdm = !m->duplex && (p[0] & RDOF_MMDVM_DCDM) && !m->role;
        m->mode = p[3];
        m->cc = p[6] & 0x0F;
        ack(m, cmd);
        break;
    case RDOF_MMDVM_SET_MODE:
        if (len < 1 || (p[0] != RDOF_MODE_IDLE && p[0] != RDOF_MODE_DMR)) {
            nak(m, cmd, NAK_INVALID, "a mode other than idle or DMR");
            break;
        }
        m->mode = p[0];
        if (m->mode == RDOF_MODE_IDLE)
            m->qn[0] = m->qn[1] = 0; /* what's queued goes with the mode, as on an MMDVM: a host's abort counts on it */
        ack(m, cmd);
        break;
    case RDOF_MMDVM_SET_FREQ: {
        if (len < 9) {
            nak(m, cmd, NAK_INVALID, "SET_FREQ too short");
            break;
        }
        uint32_t rx = le32(p + 1), tx = le32(p + 5);
        int ch = m->io.rx_channel ? m->io.rx_channel(m->io.ctx, rx) : -1;
        double off = 0;
        if (ch == RDOF_SDRMODEM_NOT_HEARD)
            ch = -1; /* transmit only: nothing is heard there */
        else if (ch < 0 && m->role != ROLE_TX) {
            char e[64];
            snprintf(e, sizeof e, "%.5f MHz isn't one of the SDR's channels", rx / 1e6);
            nak(m, cmd, NAK_INVALID, e);
            break;
        }
        if (m->role != ROLE_RX && (!m->io.tx_tune || !m->io.tx_tune(m->io.ctx, tx, &off))) {
            char e[64];
            snprintf(e, sizeof e, "the front end can't transmit on %.5f MHz", tx / 1e6);
            nak(m, cmd, NAK_INVALID, e);
            break;
        }
        m->channel = m->role == ROLE_TX ? -1 : ch;
        m->rx_hz = rx;
        m->tx_hz = tx;
        m->tuned = true;
        m->tune_off_hz = off;
        m->rf_level = len > 9 ? p[9] : 255;
        if (m->role != ROLE_RX && m->io.tx_level)
            m->io.tx_level(m->io.ctx, m->rf_level);
        m->dc_timed = false; /* another channel, its own timing */
        retune_carrier(m);
        if (m->role == ROLE_TX) { /* a retune restarts the slot clock (split-duplex.md 3.4): ALIGN again */
            m->slot_k = -1;
            m->clock_running = false;
            m->aligned = false; /* snapped back onto the last ALIGN's target at the next pull */
            m->align_flags = m->align_target ? RDOF_OPS_SNAPPING : 0;
        }
        ack(m, cmd);
        break;
    }
    case RDOF_MMDVM_SEND_CWID:
        ack(m, cmd); /* taken, not sent: no CW keyer here */
        break;
    case RDOF_MMDVM_DMR_DATA1:
    case RDOF_MMDVM_DMR_DATA2: {
        int s = cmd == RDOF_MMDVM_DMR_DATA1 ? 0 : 1;
        if (len < 1 + RDOF_BURST_BYTES) {
            nak(m, cmd, NAK_INVALID, "DMR data too short");
            break;
        }
        if (s == 0 && !m->duplex && !m->dcdm) {
            nak(m, cmd, NAK_WRONG_MODE, "slot 1 data on a simplex modem");
            break;
        }
        if (m->mode != RDOF_MODE_DMR || !m->tuned) {
            nak(m, cmd, NAK_WRONG_MODE, "not in DMR mode, or not tuned");
            break;
        }
        if (m->stopped || (m->role == ROLE_TX && m->stream_mode == RDOF_OPS_STREAM_SCHEDULED)) {
            nak(m, cmd, NAK_WRONG_MODE, m->stopped ? "the slot timing gate stopped transmitting"
                                                   : "DMR data in the scheduled stream mode");
            break;
        }
        if (!space(m, s)) {
            nak(m, cmd, NAK_NO_SPACE, "transmit queue full");
            break;
        }
        if (!m->qn[s])
            m->wait48[s] = m->now48;
        while (m->off_n > 0 && m->off_q[0].from <= m->data_in) { /* the sweep's next step starts here */
            m->off_now = m->off_q[0].hz;
            memmove(m->off_q, m->off_q + 1, sizeof m->off_q[0] * (size_t)--m->off_n);
        }
        m->data_in++;
        rdof_sdrmodem_burst_t *q = &m->q[s][(m->qh[s] + m->qn[s]) % RDOF_SDRMODEM_QUEUE];
        memcpy(q->b, p + 1, RDOF_BURST_BYTES);
        q->off_hz = m->off_now;
        q->lead = false;
#if RDOF_SDRMODEM_LEAD
        if (m->lead_wait && m->lead_from + 1 == m->data_in) /* data_in already counts this one */
            q->lead = true, m->lead_wait = false;
#endif
        m->qn[s]++;
        break;
    }
    case RDOF_MMDVM_DMR_START:
        if (!m->duplex) {
            nak(m, cmd, NAK_WRONG_MODE, "DMR_START on a simplex modem");
            break;
        }
        if (len >= 1 && p[0]) {
            m->queue_keyed = false;
            if ((!m->keyed || m->unkey) && !m->stopped && !(m->role == ROLE_TX && m->now48 < m->cool_until48))
                key_up(m);
        } else if (m->keyed && !m->hold) {
            m->unkey = true;
        }
        break;
    case RDOF_MMDVM_DMR_ABORT:
        if (len >= 1 && (p[0] == 1 || p[0] == 2))
            m->qn[p[0] - 1] = 0;
        break;
    case RDOF_MMDVM_DMR_SHORTLC: {
#if RDOF_FEATURE_REPEATER
        uint8_t sl9[9];
        if (len < 9 || !rdof_short_lc_accept(p, sl9)) {
            m->bad_short_lcs++; /* the previous one stays */
            break;
        }
        rdof_short_lc_rows(sl9, m->slc_next);
        m->short_lcs++;
#endif
        break;
    }
    default:
        nak(m, cmd, NAK_UNKNOWN, "unknown command");
    }
}

void rdof_sdrmodem_write(rdof_sdrmodem_t *m, const uint8_t *data, size_t len)
{
    if (m->in_write) { /* from a reply's handler, inside on_frame: after this write */
        const size_t room = sizeof m->pending - m->npending, take = len < room ? len : room;
        memcpy(m->pending + m->npending, data, take);
        m->npending += take;
        m->pending_lost += (uint32_t)(len - take);
        return;
    }
    m->in_write = true;
    rdof_mmdvm_reader_feed(&m->reader, data, len, on_frame, m);
    while (m->npending) { /* from pending itself: what its frames' handlers write goes after them */
        const size_t k = m->npending;
        rdof_mmdvm_reader_feed(&m->reader, m->pending, k, on_frame, m);
        m->npending -= k;
        memmove(m->pending, m->pending + k, m->npending);
    }
    m->in_write = false;
}

static void check_lost(rdof_sdrmodem_t *m)
{
    for (int i = 0; i < 2; i++)
        if (m->in_call[i] && m->now48 - m->last48[i] > (int64_t)(RDOF_SDRMODEM_LOST_S * 48000)) {
            m->in_call[i] = m->voice[i] = false;
            m->lost++;
            send(m, i == 0 ? RDOF_MMDVM_DMR_LOST1 : RDOF_MMDVM_DMR_LOST2, NULL, 0);
        }
}

int rdof_sdrmodem_busy(const rdof_sdrmodem_t *m)
{
    int mask = 0;
    for (int i = 0; i < 2; i++)
        if (m->voice[i] || m->now48 < m->data48[i])
            mask |= 1 << i;
    return mask;
}

int64_t rdof_sdrmodem_tx_frontier48(const rdof_sdrmodem_t *m)
{
    return heard_at(m, m->mod.pos + rdof_mod_samples(&m->mod, LEAD_SYMBOLS));
}

bool rdof_sdrmodem_place48(rdof_sdrmodem_t *m, int64_t at48, const uint8_t burst[RDOF_BURST_BYTES], int64_t *placed48)
{
    if (!m->mod_ok)
        return false;
    const int64_t s = tx_at(m, at48);
    if (s < m->mod.pos + rdof_mod_samples(&m->mod, LEAD_SYMBOLS))
        return false; /* too late: the modulator is past there */
    if (rdof_mod_queue_burst(&m->mod, s, burst, NULL, RDOF_MOD_RAMPS) != 0)
        return false; /* before what's queued, or the queue is full */
    m->tx_bursts++;
    remember(m, s, burst);
    if (placed48)
        *placed48 = heard_at(m, s);
    return true;
}

/* DCDM: a TS1 (i 0) or TS2 (i 1) burst heard at p. The channel's slot timing, unless ours is in use: a burst of ours
 * queued or sent within 60 ms before it (the other station keeps to ours then, and moving would cost a slot). */
static void dc_heard(rdof_sdrmodem_t *m, int i, int64_t p)
{
    const int64_t slot = rdof_mod_slot_samples(&m->mod), start = tx_at(m, p);
    if (m->dc_last != INT64_MIN && m->dc_last + 2 * slot >= start) {
        if (start > m->dc_seen)
            m->dc_seen = start;
        return;
    }
    m->dc_t0 = start - (i ? slot : 0);
    m->dc_timed = true;
    m->dc_timings++;
    if (start > m->dc_seen)
        m->dc_seen = start;
}

/* A data packet has no terminator: its header says how many blocks follow, and the last one ends the call (no
 * carrier and no DMR_LOST after it; a host replying at once, an ACK, finds the channel clear). A header with no
 * blocks (a response) is over at once; a header while blocks are due starts the next packet (a chain). */
static bool data_over(rdof_sdrmodem_t *m, int i, const rdof_burst_t *b)
{
    if (b->dt == RDOF_DT_DATA_HEADER) {
        rdof_data_header_t h;
        rdof_decode_data_header(b->burst, &h);
        if (!h.crc_ok) {
            m->data_left[i] = 0;
            return false;
        }
        if (h.dpf == RDOF_DPF_PROPRIETARY && m->data_left[i] > 0) /* a second header: one of the blocks */
            return --m->data_left[i] == 0;
        m->data_left[i] = h.blocks > 0 ? h.blocks : 0;
        return m->data_left[i] == 0;
    }
    if (b->dt == RDOF_DT_RATE_12 || b->dt == RDOF_DT_RATE_34 || b->dt == RDOF_DT_RATE_1)
        return m->data_left[i] > 0 && --m->data_left[i] == 0;
    m->data_left[i] = 0;
    return false;
}

#if RDOF_FEATURE_REPEATER
/* Duplex, not a role: at modulator sample at the radios still have the last key's timing, tail_base (R2.6). Not where
 * UTC or the host's ALIGN sets the slots. */
static bool tail_at(const rdof_sdrmodem_t *m, int64_t at)
{
    return m->tail_k > 0 && m->tail_hz == m->tx_hz && !m->align_target && !mapped(m) && at >= m->tail_from &&
           at <= m->tail_to;
}
#endif

void rdof_sdrmodem_tx_moved(rdof_sdrmodem_t *m, int64_t n)
{
    m->tail_base -= n;
    m->tail_from -= n;
    m->tail_to -= n;
}

/* Duplex, keyed or just unkeyed (R2.6): a handheld's burst (MS sync, no CACH) is in the inbound slot its timing
 * against our outbound says: a duplex repeater's inbound TSx is under its outbound TSx, as an MMDVM labels it
 * (measured with a handheld on a 5 MHz split). The 1-2 crossover is a single frequency repeater's only. */
bool rdof_sdrmodem_inbound_k(rdof_sdrmodem_t *m, const rdof_sdr_burst_t *sb, int64_t *k_out)
{
    *k_out = 0;
#if RDOF_FEATURE_REPEATER
    if (!m->duplex || m->role || sb->b.family != RDOF_FAMILY_MS)
        return false;
    const bool on = m->keyed && m->slot_k >= 0;
    if (!on && !tail_at(m, tx_at(m, sb->position)))
        return false;
    const double slot48 = (double)rdof_mod_slot_samples(&m->mod) * 48000 / m->tx_fs;
    const double dt = (double)(sb->position - heard_at(m, on ? m->base : m->tail_base)) - SLOT_GUARD_US * 48 / 1000;
    const int64_t k = (int64_t)floor(dt / slot48 + 0.5); /* outbound slot k: even TS1; -1 and less before base */
    m->inbound_off = dt / slot48 - (double)k;
    if (!on) {
        const int64_t to = tx_at(m, sb->position + TAIL_48K); /* its call goes on by the same timing */
        m->tail_to = to > m->tail_to ? to : m->tail_to;
    }
    *k_out = m->grid_placed ? m->grid_n0 + k : k;
    return true;
#else
    (void)m, (void)sb;
    return false;
#endif
}

int rdof_sdrmodem_inbound(rdof_sdrmodem_t *m, const rdof_sdr_burst_t *sb)
{
    int64_t k;
    return rdof_sdrmodem_inbound_k(m, sb, &k) ? (int)(k & 1) + 1 : 0;
}

void rdof_sdrmodem_heard(rdof_sdrmodem_t *m, int channel, const rdof_sdr_burst_t *sb)
{
    const rdof_burst_t *b = &sb->b;
    if (sb->position > m->now48)
        m->now48 = sb->position;
    if (channel != m->channel || m->channel < 0 || m->mode != RDOF_MODE_DMR || b->dt == RDOF_DT_IDLE)
        return;
    if (rdof_sdrmodem_muted_at(m, sb->position)) {
        m->muted++;
        return;
    }
    uint8_t p[1 + RDOF_BURST_BYTES];
    if (b->dt == RDOF_DT_VOICE_SYNC)
        p[0] = RDOF_SYNC_AUDIO;
    else if (b->dt == RDOF_DT_VOICE)
        p[0] = (uint8_t)(b->n & 0x0F);
    else
        p[0] = (uint8_t)(RDOF_SYNC_DATA | (b->dt & 0x0F));
    memcpy(p + 1, b->burst, RDOF_BURST_BYTES);
    /* Duplex with the transmitter off: a BS_Dwn_Act (a handheld's wakeup) goes up marked idle, as an MMDVM's idle
     * receiver sends it, so a repeater takes it as its wakeup (repeater.md R3.1). The rest goes up as heard. */
    if (m->duplex && !m->role && !m->keyed && b->dt == RDOF_DT_CSBK) {
        rdof_csbk_t c;
        rdof_decode_csbk(b->burst, &c);
        if (c.crc_ok && c.opcode == RDOF_CSBK_BS_DWN_ACT)
            p[0] |= RDOF_CONTROL_IDLE;
    }
    int i = m->duplex && b->slot == 1 ? 0 : 1;
    const int inbound = rdof_sdrmodem_inbound(m, sb); /* a handheld's burst under our outbound: by its timing */
    if (inbound)
        i = inbound - 1;
    if (m->dcdm) { /* by its sync: TS1 is slot 1; TS2, and MS (plain direct mode), slot 2 */
        i = b->family == RDOF_FAMILY_TS1 ? 0 : 1;
        if (b->family == RDOF_FAMILY_TS1 || b->family == RDOF_FAMILY_TS2)
            dc_heard(m, i, sb->position);
    }
#if RDOF_FEATURE_REPEATER
    check_lease(m, m->now48);
    int64_t gn;
    int gts = 0;
    if (rdof_sdrmodem_utc_slot(m, sb->position, &gn, &gts, NULL)) { /* UTC timed: the grid labels it */
        m->grid_labeled++;
        if (m->duplex && !m->role)
            i = gts == 1 ? 0 : 1;
    }
    if (m->role) {
        int label = gts ? gts : label_of(m, sb->position);
        if (label)
            m->labeled[label - 1]++;
        else
            m->unlabeled++; /* no epoch: up as DMR_DATA2 */
        i = label == 1 ? 0 : 1;
    }
#endif
    m->rx_bursts++;
    m->last48[i] = sb->position;
    m->in_call[i] = b->dt != RDOF_DT_TERMINATOR_WITH_LC && !data_over(m, i, b);
    if (b->dt == RDOF_DT_TERMINATOR_WITH_LC)
        m->voice[i] = false;
    else if (b->dt == RDOF_DT_VOICE_LC_HEADER || b->dt == RDOF_DT_VOICE_SYNC || b->dt == RDOF_DT_VOICE)
        m->voice[i] = true;
    else
        m->data48[i] = sb->position + DATA_BUSY_48K;
    send(m, i == 0 ? RDOF_MMDVM_DMR_DATA1 : RDOF_MMDVM_DMR_DATA2, p, sizeof p);
}

#if RDOF_SDRMODEM_LEAD
/* Simplex: the burst at the queue's head with its lead (rdof/keylead.h) before it, the lead's segments as they come
 * due. 1: the burst went (the lead's done), 0: not yet. */
static int queue_lead(rdof_sdrmodem_t *m, int64_t pos, int n)
{
    const double sps = (double)m->mod.P / m->mod.Q;
    const int64_t two = 2 * rdof_mod_slot_samples(&m->mod);
    const rdof_keylead_t *l = &m->lead;
    if (m->lead_i < 0) { /* begin: the header as soon as the whole lead fits before it */
        const int64_t soon = pos + (int64_t)ceil((LEAD_SYMBOLS + l->symbols + 12 + RDOF_MOD_MAX_RAMP + 1) * sps);
        m->lead_hdr = m->next_start > soon ? m->next_start : soon;
        m->lead_i = 0;
    }
    rdof_keylead_seg_t g;
    while (rdof_keylead_seg(l, m->lead_i, &g)) {
        const int64_t at = m->lead_hdr + llround(g.at * sps);
        if (at > pos + n + two)
            return 0; /* not due yet */
        int r;
        if (g.burst) {
            uint8_t b[RDOF_BURST_BYTES], c3[3];
            rdof_keylead_idle(l, b);
            if (g.cach_k >= 0)
                rdof_sdrmodem_cach(m, g.cach_k, c3);
            r = rdof_mod_queue_burst(&m->mod, at, b, g.cach_k >= 0 ? c3 : NULL, g.flags);
        } else {
            static const int8_t zeros[RDOF_MOD_MAX_SYMBOLS];
            r = rdof_mod_queue(&m->mod, at, zeros, 0, g.count, g.flags);
        }
        if (r != 0)
            return 0; /* the modulator's queue is full */
        if (m->lead_i == 0)
            m->lead_key = rdof_mod_key_on(&m->mod, at, g.cach_k >= 0 ? -12 : 0);
        m->lead_i++;
    }
    if (m->lead_hdr > pos + n + two)
        return 0;
    int cach_k;
    unsigned flags = rdof_keylead_header(l, &cach_k);
    if (m->sx_hold)
        flags &= ~(unsigned)RDOF_MOD_RAMP_DOWN; /* the held key goes on from the header's end, no gap */
    uint8_t c3[3];
    if (cach_k >= 0)
        rdof_sdrmodem_cach(m, cach_k, c3);
    const uint8_t *b = m->q[1][m->qh[1]].b;
    m->mod.next_off_hz = m->q[1][m->qh[1]].off_hz;
    const int r = rdof_mod_queue_burst(&m->mod, m->lead_hdr, b, cach_k >= 0 ? c3 : NULL, flags);
    m->mod.next_off_hz = 0.0f;
    if (r != 0)
        return 0;
    if (!l->nseg)
        m->lead_key = rdof_mod_key_on(&m->mod, m->lead_hdr, 0);
    m->lead_sync = m->lead_hdr + llround(65.5 * sps);
    m->leads++;
    remember(m, m->lead_hdr, b);
    m->q[1][m->qh[1]].lead = false;
    m->qh[1] = (m->qh[1] + 1) % RDOF_SDRMODEM_QUEUE;
    m->qn[1]--;
    m->next_start = m->lead_hdr + two;
    m->tx_bursts++;
    m->lead_i = -1;
    m->lead.kind = RDOF_LEAD_NONE;
    if (m->sx_hold) { /* the header is the held call's slot 0 */
        const int64_t cach = rdof_mod_samples(&m->mod, CACH_SYMBOLS);
        m->sx_base = m->lead_hdr - cach, m->sx_k = 1, m->sx_last = 0, m->sx_on = true;
    }
    return 1;
}
#endif

/* Simplex: the next queued burst, 60 ms after the last or as soon as it can go. */
/* Simplex, held (sx_hold): the filler of a slot with no burst and of the CACH's place, fixed pseudo-random bits
 * (xorshift32): symbols for a receiver's clock, no sync of any family (host-tests/test_sdrmodem.c checks) */
static void sx_filler(uint8_t b[RDOF_BURST_BYTES], uint8_t c3[3])
{
    uint32_t x = 0x2545F491u;
    for (int i = 0; i < RDOF_BURST_BYTES + 3; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        if (i < RDOF_BURST_BYTES)
            b[i] = (uint8_t)x;
        else
            c3[i - RDOF_BURST_BYTES] = (uint8_t)x;
    }
}

#define SX_HANG_SLOTS 4 /* the key held this many slots past a call's last burst (120 ms) */

/* Simplex, held: slot after slot from a call's first burst, each with its CACH's place; the call's bursts on the even
 * slots, 60 ms apart, the filler elsewhere. A burst goes up to two slots ahead, the filler only just in time (so a
 * burst a little late still gets its slot). */
static bool queue_simplex_held(rdof_sdrmodem_t *m, int64_t pos, int n)
{
    const int64_t lead = rdof_mod_samples(&m->mod, LEAD_SYMBOLS), slot = rdof_mod_slot_samples(&m->mod),
                  cach = rdof_mod_samples(&m->mod, CACH_SYMBOLS);
    if (!m->sx_on) {
        if (!m->qn[1])
            return true;
        const int64_t start = m->next_start > pos + lead + cach ? m->next_start : pos + lead + cach;
        if (start > pos + n + 2 * slot)
            return true; /* not due yet */
        m->sx_base = start - cach, m->sx_k = 0, m->sx_last = 0, m->sx_on = true;
    }
    for (;;) {
        const int64_t at = m->sx_base + m->sx_k * slot;
        const bool real = !(m->sx_k & 1) && m->qn[1];
        if (real ? at + cach > pos + n + 2 * slot : at > pos + n + lead)
            break;
        uint8_t fill[RDOF_BURST_BYTES], c3[3];
        sx_filler(fill, c3);
        const bool last = !real && m->sx_k - m->sx_last >= SX_HANG_SLOTS;
        const unsigned flags = (m->sx_k == 0 ? RDOF_MOD_RAMP_UP : 0) | (last ? RDOF_MOD_RAMP_DOWN : 0);
        const uint8_t *b = real ? m->q[1][m->qh[1]].b : fill;
        m->mod.next_off_hz = real ? m->q[1][m->qh[1]].off_hz : m->off_now;
        const int r = rdof_mod_queue_burst(&m->mod, at + cach, b, c3, flags);
        m->mod.next_off_hz = 0.0f;
        if (r != 0)
            break; /* the modulator's queue is full */
        if (real) {
            remember(m, at + cach, b);
            m->qh[1] = (m->qh[1] + 1) % RDOF_SDRMODEM_QUEUE;
            m->qn[1]--;
            m->tx_bursts++;
            m->sx_last = m->sx_k;
        }
        m->sx_k++;
        if (last) {
            m->sx_on = false;
            m->next_start = at + slot + cach; /* the next call: no sooner than after this ramp down */
            break;
        }
    }
    return true;
}

static void queue_simplex(rdof_sdrmodem_t *m, int64_t pos, int n)
{
    const int64_t lead = rdof_mod_samples(&m->mod, LEAD_SYMBOLS), two = 2 * rdof_mod_slot_samples(&m->mod);
#if RDOF_SDRMODEM_LEAD
    if (m->lead_i >= 0 && (!m->qn[1] || !m->q[1][m->qh[1]].lead)) /* its burst was dropped (an abort) */
        m->lead_i = -1, m->lead.kind = RDOF_LEAD_NONE;
#endif
    if (m->sx_hold && (m->sx_on || !m->qn[1]
#if RDOF_SDRMODEM_LEAD
                       || !m->q[1][m->qh[1]].lead
#endif
                       )) {
        queue_simplex_held(m, pos, n);
        return;
    }
    while (m->qn[1]) {
#if RDOF_SDRMODEM_LEAD
        if (m->q[1][m->qh[1]].lead) {
            if (!queue_lead(m, pos, n))
                break;
            if (m->sx_on) {
                queue_simplex_held(m, pos, n);
                return;
            }
            continue;
        }
#endif
        int64_t start = m->next_start > pos + lead ? m->next_start : pos + lead;
        if (start > pos + n + two)
            break; /* not due yet */
        const uint8_t *b = m->q[1][m->qh[1]].b;
        m->mod.next_off_hz = m->q[1][m->qh[1]].off_hz;
        const int r = rdof_mod_queue_burst(&m->mod, start, b, NULL, RDOF_MOD_RAMPS);
        m->mod.next_off_hz = 0.0f;
        if (r != 0)
            break; /* the modulator's queue is full */
        m->qh[1] = (m->qh[1] + 1) % RDOF_SDRMODEM_QUEUE;
        m->qn[1]--;
        m->next_start = start + two;
        m->tx_bursts++;
        remember(m, start, b);
    }
}

/* DCDM: each slot's next queued burst in its own slot of the timing, 60 ms after its last, the earliest first (the
 * modulator takes them in order). With no timing, or one unused for DC_STALE_48K, the first burst sets it. */
static void queue_dcdm(rdof_sdrmodem_t *m, int64_t pos, int n)
{
    const int64_t lead = rdof_mod_samples(&m->mod, LEAD_SYMBOLS), slot = rdof_mod_slot_samples(&m->mod), two = 2 * slot;
    const int64_t stale = (int64_t)DC_STALE_48K * (int64_t)m->tx_fs / 48000;
    for (;;) {
        int best = -1;
        int64_t at = 0;
        for (int s = 0; s < 2; s++) {
            if (!m->qn[s])
                continue;
            int64_t from = pos + lead;
            if (m->dc_next[s] > from)
                from = m->dc_next[s];
            if (m->dc_last != INT64_MIN && m->dc_last >= from)
                from = m->dc_last + 1;
            if (!m->dc_timed || from - m->dc_seen > stale) {
                m->dc_t0 = from - (s ? slot : 0);
                m->dc_timed = true;
                m->dc_seen = from;
            }
            const int64_t base = m->dc_t0 + (s ? slot : 0), d = from - base;
            const int64_t t = base + (d > 0 ? (d + two - 1) / two : -(-d / two)) * two;
            if (best < 0 || t < at)
                best = s, at = t;
        }
        if (best < 0 || at > pos + n + slot)
            break; /* nothing queued, or not due yet */
        const uint8_t *b = m->q[best][m->qh[best]].b;
        m->mod.next_off_hz = m->q[best][m->qh[best]].off_hz;
        const int r = rdof_mod_queue_burst(&m->mod, at, b, NULL, RDOF_MOD_RAMPS);
        m->mod.next_off_hz = 0.0f;
        if (r != 0)
            break; /* the modulator's queue is full */
        m->qh[best] = (m->qh[best] + 1) % RDOF_SDRMODEM_QUEUE;
        m->qn[best]--;
        m->dc_next[best] = at + two;
        m->dc_last = at;
        if (at > m->dc_seen)
            m->dc_seen = at;
        m->tx_bursts++;
        remember(m, at, b);
    }
}

void rdof_sdrmodem_cach(rdof_sdrmodem_t *m, long k, uint8_t out3[3])
{
#if RDOF_FEATURE_REPEATER
    static const int lcss[4] = {1, 3, 3, 2}; /* first, continuation, continuation, last */
    const int s = (int)(k & 1), q = (int)(k % 4);
    if (q == 0)
        memcpy(m->slc, m->slc_next, sizeof m->slc); /* a new short LC starts on a multiple of 4 */
    uint8_t bits[24];
    /* the AT bit speaks for the inbound slot that starts a slot later (ETSI TS 102 361-1 4.5 figure 4.8): with aligned
     * timing, the radios on the other channel, as an MMDVM sends it */
    const int at = m->at_override >= 0 ? m->at_override & 1 : (rdof_sdrmodem_at(m) >> (s ^ 1)) & 1;
    rdof_encode_cach_lc(s + 1, at, lcss[q], m->slc[q], bits);
    memset(out3, 0, 3);
    for (int i = 0; i < 24; i++)
        out3[i / 8] |= (uint8_t)((bits[i] & 1) << (7 - i % 8));
#else
    (void)m, (void)k;
    memset(out3, 0, 3);
#endif
}

size_t rdof_sdrmodem_outbound_frames(uint32_t hz, int cc, int rf_level, int lease_s, int max_key_s, uint8_t *out,
                                     size_t cap)
{
    uint8_t role[7] = {1, ROLE_TX, (uint8_t)(lease_s < 1 ? 1 : lease_s > 255 ? 255 : lease_s), 0, 1,
                       (uint8_t)((max_key_s + 9) / 10 < 1 ? 1 : (max_key_s + 9) / 10 > 255 ? 255 : (max_key_s + 9) / 10),
                       1};
    uint8_t config[23] = {0}; /* protocol 1's layout, duplex (no simplex flag) */
    config[1] = RDOF_DMR_ENABLED;
    config[3] = RDOF_MODE_DMR;
    config[6] = (uint8_t)(cc & 0x0F);
    uint8_t freq[14];
    const size_t fl = rdof_mmdvm_set_freq_payload(hz, hz, rf_level, freq);
    const uint8_t mode = RDOF_MODE_DMR, on = 1;
    size_t n = 0, k;
#define FRAME(cmd, p, len)                                                     \
    do {                                                                       \
        if (!(k = rdof_mmdvm_frame((cmd), (p), (len), out + n, cap - n)))     \
            return 0;                                                          \
        n += k;                                                                \
    } while (0)
    FRAME(ODR_SPLIT, role, sizeof role); /* first: the role takes the duplex flag on a half duplex front end */
    FRAME(RDOF_MMDVM_SET_CONFIG, config, sizeof config);
    FRAME(RDOF_MMDVM_SET_FREQ, freq, fl);
    FRAME(RDOF_MMDVM_SET_MODE, &mode, 1);
    FRAME(RDOF_MMDVM_DMR_START, &on, 1);
#undef FRAME
    return n;
}

#if RDOF_FEATURE_REPEATER
static bool sched_pending(const rdof_sdrmodem_t *m)
{
    for (int i = 0; i < RDOF_SDRMODEM_SCHED; i++)
        if (m->sched[i].used)
            return true;
    return false;
}

/* Slot counter c's scheduled burst, taken; the ones before it, gone by, dropped as late. */
static bool sched_take(rdof_sdrmodem_t *m, uint32_t c, uint8_t burst[RDOF_BURST_BYTES])
{
    bool found = false;
    for (int i = 0; i < RDOF_SDRMODEM_SCHED; i++) {
        if (!m->sched[i].used)
            continue;
        int32_t d = (int32_t)(m->sched[i].counter - c);
        if (d == 0) {
            memcpy(burst, m->sched[i].burst, RDOF_BURST_BYTES);
            m->sched[i].used = false;
            m->sched_sent++;
            m->sched_last48 = m->now48;
            found = true;
        } else if (d < 0) {
            m->sched[i].used = false;
            m->sched_late++;
        }
    }
    return found;
}

static void sched_put_back(rdof_sdrmodem_t *m, uint32_t c, const uint8_t burst[RDOF_BURST_BYTES])
{
    for (int i = 0; i < RDOF_SDRMODEM_SCHED; i++)
        if (!m->sched[i].used) {
            m->sched[i].used = true;
            m->sched[i].counter = c;
            memcpy(m->sched[i].burst, burst, RDOF_BURST_BYTES);
            return;
        }
}

/* The slot source's burst for the slot being queued (asked once a slot: kept if the modulator had no room), its AT
 * for the CACH, and a new short LC for the next 4-slot cycle. */
static bool source_slot(rdof_sdrmodem_t *m, uint8_t burst[RDOF_BURST_BYTES])
{
    const int64_t k = m->grid_placed ? m->grid_n0 + m->slot_k : m->slot_k;
    if (!m->src_has || m->src_k != k) {
        int at = -1;
        int32_t slc = -1;
        m->src_got = m->src.slot(m->src.ctx, k, m->src_burst, &at, &slc);
        m->src_at = at;
        m->src_has = true;
        m->src_k = k;
        if (slc >= 0) {
            uint8_t lc5[5] = {(uint8_t)(slc >> 24 & 0x0F), (uint8_t)(slc >> 16), (uint8_t)(slc >> 8), (uint8_t)slc, 0};
            uint8_t sl9[9];
            rdof_short_lc(lc5, sl9);
            rdof_short_lc_rows(sl9, m->slc_next);
        }
    }
    m->at_override = m->src_at;
    if (m->src_got)
        memcpy(burst, m->src_burst, RDOF_BURST_BYTES);
    return m->src_got;
}
#endif

/* Duplex: slot after slot while keyed, each with its CACH. */
static void queue_duplex(rdof_sdrmodem_t *m, int64_t pos, int n)
{
#if RDOF_FEATURE_REPEATER
    const int64_t lead = rdof_mod_samples(&m->mod, LEAD_SYMBOLS), slot = rdof_mod_slot_samples(&m->mod),
                  cach = rdof_mod_samples(&m->mod, CACH_SYMBOLS);
    const bool tx_half = m->role == ROLE_TX;
    if ((!m->keyed || m->slot_k < 0) && place(m, pos + lead, slot)) {
        m->tail_k = 0;
        m->clock_running = tx_half; /* on its target (UTC or the host's ALIGN): snapped while unkeyed */
        if (tx_half && m->align_target && !m->aligned) { /* back on the last ALIGN's grid after a retune */
            m->aligned = true;
            m->align_flags = RDOF_OPS_ALIGNED | RDOF_OPS_COUNTER_BASE;
        }
    } else if (m->slot_k < 0) {
        const bool tail = !tx_half && tail_at(m, pos + lead);
        if (!tail)
            m->grid_placed = false; /* off the UTC grid: its slot numbers are over */
        m->base = tail ? m->tail_base : pos + lead;
        m->slot_k = tail ? m->tail_k : 0; /* keyed again: the slots run on as the radios have them */
        if (tail && m->base + m->slot_k * slot < pos + lead)
            m->slot_k = (long)((pos + lead - m->base + slot - 1) / slot);
        m->clock_running = tx_half;
    } else if (m->base + m->slot_k * slot < pos + lead) {
        if (tx_half) { /* unkeyed, or fell behind: the slot clock runs on */
            const long from = m->slot_k;
            m->slot_k = (long)((pos + lead - m->base + slot - 1) / slot);
            if (m->keyed) {
                m->ramp_up = true;
                if (m->key_k >= 0) { /* slots lost mid key-up */
                    m->slot_skips++;
                    m->skip_from = from;
                    m->skip_to = m->slot_k;
                }
            }
        } else { /* fell behind (a skip): carry on at the next slot */
            m->slot_k = (long)((pos + lead - m->base + slot - 1) / slot);
            m->ramp_up = true;
        }
    }
    if (tx_half && m->keyed && m->now48 - m->keyed_at48 > m->max_key48) { /* keyed too long: the cool-down */
        m->unkey = true;
        m->cool_until48 = m->now48 + m->cooldown48;
    }
    const bool scheduled = tx_half && m->stream_mode == RDOF_OPS_STREAM_SCHEDULED;
    if (scheduled && !m->keyed && !m->stopped && m->now48 >= m->cool_until48 && m->slot_k >= 0) {
        /* a queued burst keys up ~150 ms before its slot (split-duplex.md 3.9) */
        for (int i = 0; i < RDOF_SDRMODEM_SCHED; i++) {
            const int64_t k = m->sched[i].used ? slot_of(m, m->sched[i].counter) : -1;
            double t = (double)(m->base + k * slot);
            if (k >= 0)
                target_of(m, k, &t);
            if (k >= 0 && t - (double)pos <= RDOF_OPS_QUEUE_KEY_MS * (double)m->tx_fs / 1000) {
                m->keyed = m->ramp_up = m->queue_keyed = true;
                m->unkey = false;
                m->keyed_at48 = m->sched_last48 = m->now48;
                break;
            }
        }
    }
    if (scheduled && m->keyed && m->queue_keyed && !sched_pending(m) &&
        m->now48 - m->sched_last48 > (int64_t)(RDOF_OPS_QUEUE_UNKEY_S * 48000))
        m->unkey = true; /* the queue keyed it: 1 s after the last scheduled burst */
    while (m->keyed) {
        int64_t at = m->base + m->slot_k * slot;
        if (at > pos + n + slot)
            break;
        if (!m->ramp_up) { /* keyed: steered toward the target a sample a slot */
            steer(m, slot);
            at = m->base + m->slot_k * slot;
        }
        const int s = (int)(m->slot_k & 1); /* slot 1 first */
        uint8_t burst[RDOF_BURST_BYTES], c3[3];
        if (scheduled) { /* TX_SCHED's burst for this slot's counter, else idle */
            bool found = sched_take(m, m->counter_base + (uint32_t)m->slot_k, burst);
            if (!found)
                rdof_duplex_idle(m->cc, burst);
            m->tx_active[s] = found;
            rdof_sdrmodem_cach(m, m->slot_k, c3);
            unsigned flags = (m->ramp_up ? RDOF_MOD_RAMP_UP : 0) | (m->unkey ? RDOF_MOD_RAMP_DOWN : 0);
            if (rdof_mod_queue_burst(&m->mod, at + cach, burst, c3, flags) != 0) {
                if (found)
                    m->sched_sent--, sched_put_back(m, m->counter_base + (uint32_t)m->slot_k, burst);
                break;
            }
            m->ramp_up = false;
            m->cach_bursts++;
            remember(m, at + cach, burst);
            if (found)
                m->tx_bursts++;
            else
                m->idle_bursts++;
            m->slot_k++;
            if (m->unkey) {
                m->keyed = m->unkey = false;
                m->tx_active[0] = m->tx_active[1] = false;
            }
            continue;
        }
        if (tx_half && !m->streaming[s] && m->qn[s] &&
            (m->qn[s] >= m->prebuffer || m->now48 - m->wait48[s] >= (int64_t)m->prebuffer * 2880))
            m->streaming[s] = true; /* the prebuffer's in (or its time, 60 ms a burst, is up) */
        if (tx_half && m->streaming[s] && !m->qn[s]) {
            m->streaming[s] = false;
            if (!m->last_term[s])
                m->underruns[s]++;
        }
        const bool from_src = !tx_half && m->src.slot && source_slot(m, burst);
        bool idle = !from_src && (!m->qn[s] || (tx_half && !m->streaming[s]));
        if (idle)
            rdof_duplex_idle(m->cc, burst);
        else if (!from_src)
            memcpy(burst, m->q[s][m->qh[s]].b, RDOF_BURST_BYTES);
        m->tx_active[s] = !idle;
        rdof_sdrmodem_cach(m, m->slot_k, c3);
        m->at_override = -1;
        unsigned flags = (m->ramp_up ? RDOF_MOD_RAMP_UP : 0) | (m->unkey ? RDOF_MOD_RAMP_DOWN : 0);
        m->mod.next_off_hz = idle ? m->off_now : m->q[s][m->qh[s]].off_hz; /* idle fill: the offset in force */
        const int r = rdof_mod_queue_burst(&m->mod, at + cach, burst, c3, flags);
        m->mod.next_off_hz = 0.0f;
        if (r != 0)
            break;
        m->src_has = false; /* sent: the next slot asks again */
        if (m->key_k < 0)
            m->key_k = m->slot_k;
        if (!m->unkey)
            m->key_hz = m->tx_hz; /* retuned while keyed: the slots go on there */
        m->ramp_up = false;
        m->cach_bursts++;
        remember(m, at + cach, burst);
        if (from_src) {
            m->tx_bursts++;
            m->src_bursts++;
        } else if (!idle) {
            int cc, dt, e;
            m->last_term[s] = rdof_sync_errors(burst, rdof_data_sync(RDOF_BS_VOICE)) <= 4 &&
                              rdof_decode_slot_type(burst, &cc, &dt, &e) && dt == RDOF_DT_TERMINATOR_WITH_LC;
            m->qh[s] = (m->qh[s] + 1) % RDOF_SDRMODEM_QUEUE;
            m->qn[s]--;
            m->tx_bursts++;
        } else {
            m->idle_bursts++;
        }
        m->slot_k++;
        if (m->unkey) {
            m->keyed = m->unkey = false;
            m->tx_active[0] = m->tx_active[1] = false;
            if (!tx_half) {
                const int64_t end = m->base + m->slot_k * slot, hold = TAIL_48K * (int64_t)m->tx_fs / 48000;
                m->tail_base = m->base;
                m->tail_from = end - hold; /* earlier: the front end's sample count began again */
                m->tail_to = end + hold;
                m->tail_hz = m->key_hz;
                m->tail_k = m->slot_k;
                m->slot_k = -1;
            }
        }
    }
#else
    m->keyed = false;
#endif
}

static void advance(rdof_sdrmodem_t *m, int64_t pos, int n)
{
    if (pos > m->mod.pos) { /* the front end skipped samples: let the modulator's clock catch up */
        rdof_mod_skip(&m->mod, pos); /* idle: at once (a front end starting hours into the stream) */
        rdof_cf_t junk[16]; /* small: this runs deep in a front end reader's stack */
        while (m->mod.pos < pos) {
            int64_t k = pos - m->mod.pos;
            rdof_mod_iq(&m->mod, junk, k < 16 ? (int)k : 16);
        }
    }
    pos = m->mod.pos;
#if RDOF_FEATURE_REPEATER
    check_lease(m, clock48(m));
#endif
    if (m->duplex || m->role == ROLE_TX) /* the TX half's slot clock runs from SET_ROLE */
        queue_duplex(m, pos, n);
    else if (m->dcdm)
        queue_dcdm(m, pos, n);
    else
        queue_simplex(m, pos, n);
    int64_t t = (pos + n) * 48000 / (int64_t)m->tx_fs;
    if (t > m->now48)
        m->now48 = t;
    check_lost(m);
}

static bool keyed_in(const rdof_sdrmodem_t *m, const float *env, const rdof_cf_t *iq, int n)
{
    for (int i = 0; i < n; i++)
        if ((env && env[i] > 0) || (iq && (iq[i].re != 0 || iq[i].im != 0)))
            return true;
    return false;
}

/* ── a signal mode's transmission ── */

void rdof_sdrmodem_tune_back(rdof_sdrmodem_t *m)
{
    if (m->tuned && m->io.tx_tune) { /* back where DMR was */
        double off = 0;
        if (m->io.tx_tune(m->io.ctx, m->tx_hz, &off))
            rdof_mod_set_offset(&m->mod, carrier_off(m, (double)m->tx_hz, off));
    }
}

void rdof_sdrmodem_signal_end(rdof_sdrmodem_t *m) { m->sig_on = false; }

bool rdof_sdrmodem_signal(rdof_sdrmodem_t *m, uint32_t hz, const rdof_sig_src_t *src, char *why, size_t cap)
{
    if (!src) {
        if (m->sig_on)
            rdof_sdrmodem_tune_back(m);
        m->sig_on = false;
        return true;
    }
    const char *no = !m->mod_ok                  ? "the modulator isn't running"
                   : m->duplex || m->role        ? "the modem runs a duplex or split role"
                   : rdof_sdrmodem_transmitting(m) ? "the modem is sending DMR"
                   : !src->freq && !src->iq      ? "the source renders nothing"
                                                 : NULL;
    /* a rate of the source's own: the stream's divided by a whole number, so each of its samples spreads evenly */
    char rate_no[128];
    if (!no && src->rate > 0) { /* (the stream's own rate within 0.1 %: a front end's rate, rounded) */
        const double d = round((double)m->tx_fs / src->rate);
        if (d < 1 || fabs((double)m->tx_fs / d - src->rate) > (d > 1 ? 1e-6 : 1e-3) * src->rate) {
            snprintf(rate_no, sizeof rate_no, "the source's %.0f S/s isn't the transmit stream's %u S/s divided by a "
                     "whole number", src->rate, (unsigned)m->tx_fs);
            no = rate_no;
        }
    }
    const bool span = src->span_lo_hz != 0 || src->span_hi_hz != 0;
    double off = 0;
    if (!no && span && !m->io.tx_place)
        no = "this transmitter sends one carrier at a time";
    else if (!no && span && !m->io.tx_place(m->io.ctx, hz, src->span_lo_hz, src->span_hi_hz, &off))
        no = "the transmitter can't reach all of the carriers at once (too far apart)";
    else if (!no && !span && (!m->io.tx_tune || !m->io.tx_tune(m->io.ctx, hz, &off)))
        no = "the transmitter can't tune there";
    if (no) {
        snprintf(why, cap, "%s", no);
        return false;
    }
    m->sig = *src;
    m->sig_on = true;
    m->sig_off_hz = carrier_off(m, (double)hz, off);
    m->sig_phase = 0;
    m->sig_done_at = -1;
    m->sig_d = src->rate > 0 && src->rate < m->tx_fs ? (int)lround(m->tx_fs / src->rate) : 1;
    m->sig_k = 0;
    m->sig_h0 = m->sig_h1 = m->sig_e0 = m->sig_e1 = 0;
    m->sig_x0 = m->sig_x1 = (rdof_cf_t){0, 0};
    return true;
}

int rdof_sdrmodem_signal_state(const rdof_sdrmodem_t *m)
{
    if (!m->sig_on)
        return 0;
    return m->sig_done_at >= 0 && m->pos >= m->sig_done_at + m->tx_fs / 4 ? 2 : 1;
}

bool rdof_sdrmodem_signal_iq(const rdof_sdrmodem_t *m) { return m->sig_on && m->sig.iq && !m->sig.freq; }

/* A fast stream divided down to about 48 kS/s (a PlutoSDR's 864 kS/s: 18), where a source renders for a fraction of
 * the time. */
double rdof_sdrmodem_signal_rate(const rdof_sdrmodem_t *m)
{
    return m->tx_fs >= 96000 ? m->tx_fs / (double)lround(m->tx_fs / 48000.0) : (double)m->tx_fs;
}

/* The next count source samples into h and e (frequency from the carrier, envelope) or x (I/Q): zeros past its end,
 * where sig_done_at is set (at stream sample `at` for the first missing one). Whether any is keyed. */
static bool sig_fetch(rdof_sdrmodem_t *m, bool iq, float *h, float *e, rdof_cf_t *x, int count, int64_t at, int d)
{
    int got = 0;
    if (m->sig_done_at < 0 && iq && m->sig.iq) {
        got = m->sig.iq(m->sig.ctx, (float *)x, count);
        for (int i = 0; i < got; i++)
            h[i] = 0, e[i] = 1;
    } else if (m->sig_done_at < 0 && m->sig.freq)
        got = m->sig.freq(m->sig.ctx, h, e, count);
    if (got < 0)
        got = 0;
    if (got < count && m->sig_done_at < 0 && m->sig.done && m->sig.done(m->sig.ctx))
        m->sig_done_at = at + (int64_t)got * d;
    for (int i = got; i < count; i++) {
        h[i] = 0, e[i] = 0;
        x[i] = (rdof_cf_t){0, 0};
    }
    if (iq && !m->sig.iq) /* the frequency as the phase's step a stream sample, 2^32 a turn */
        for (int i = 0; i < count; i++)
            h[i] = (float)(((double)h[i] + m->sig_off_hz) * (4294967296.0 / m->tx_fs));
    return got > 0;
}

/* n samples of the source from pos: frequency (Hz, the offset in) and envelope, or I/Q. Whether any is keyed. The
 * source runs at tx_fs / d (its rate): the stream's sample j is source sample j / d's interval, linear from the one
 * before ((j % d + 1) / d of the way: with d 1, the source's sample itself). The phase goes through the modulator's
 * table (rdof_mod_expj). */
static bool sig_pull(rdof_sdrmodem_t *m, int64_t pos, rdof_cf_t *iq, float *hz, float *env, int n)
{
    enum { B = 64 };
    const int d = m->sig_d;
    const float inv_d = 1.0f / (float)d, amp = m->mod.amplitude;
    const uint32_t off_step = (uint32_t)(int64_t)llround(m->sig_off_hz * (4294967296.0 / m->tx_fs));
    float sh[B], se[B];
    rdof_cf_t sx[B];
    int have = 0, next = 0; /* fetched source samples, the next one to take */
    bool keyed = m->sig_e1 > 0 || m->sig_x1.re != 0 || m->sig_x1.im != 0;
    for (int i = 0; i < n; i++) {
        if (m->sig_k == 0) { /* a new interval: from where the last ended to the next source sample */
            if (next == have) {
                int left = 1 + (n - 1 - i) / d; /* intervals starting in this pull */
                have = left < B ? left : B, next = 0;
                keyed |= sig_fetch(m, iq != NULL, sh, se, sx, have, pos + i, d);
            }
            m->sig_h0 = m->sig_h1, m->sig_e0 = m->sig_e1, m->sig_x0 = m->sig_x1;
            m->sig_h1 = sh[next], m->sig_e1 = se[next], m->sig_x1 = sx[next];
            next++;
        }
        const float w = (float)(m->sig_k + 1) * inv_d;
        if (++m->sig_k == d)
            m->sig_k = 0;
        const float e = m->sig_e0 + (m->sig_e1 - m->sig_e0) * w;
        if (iq && m->sig.iq) { /* I/Q, to the carrier's offset */
            const rdof_cf_t x = {m->sig_x0.re + (m->sig_x1.re - m->sig_x0.re) * w,
                                 m->sig_x0.im + (m->sig_x1.im - m->sig_x0.im) * w};
            const rdof_cf_t r = rdof_mod_expj(m->mod.lut, m->sig_phase);
            iq[i] = (rdof_cf_t){x.re * r.re - x.im * r.im, x.re * r.im + x.im * r.re};
            m->sig_phase += off_step;
        } else if (iq) {
            const float step = m->sig_h0 + (m->sig_h1 - m->sig_h0) * w;
            m->sig_phase += (uint32_t)(int32_t)(step + (step >= 0 ? 0.5f : -0.5f));
            const rdof_cf_t r = rdof_mod_expj(m->mod.lut, m->sig_phase);
            iq[i] = (rdof_cf_t){r.re * amp * e, r.im * amp * e};
        } else {
            hz[i] = m->sig_h0 + (m->sig_h1 - m->sig_h0) * w + (float)m->sig_off_hz;
            env[i] = e;
        }
    }
    rdof_mod_skip(&m->mod, pos + n); /* the DMR clock goes on with the stream */
    m->pos = pos + n;
    return keyed;
}

#if RDOF_SDRMODEM_NOISE
bool rdof_sdrmodem_noise(rdof_sdrmodem_t *m, const rdof_bench_noise_t *nz)
{
    rdof_signoise_free(m->noise);
    m->noise = nz && nz->bw_hz > 0 ? rdof_signoise_new(nz, (double)m->tx_fs) : NULL;
    return !nz || nz->bw_hz <= 0 || m->noise;
}
#endif

bool rdof_sdrmodem_pull_iq(rdof_sdrmodem_t *m, int64_t pos, rdof_cf_t *iq, int n)
{
    if (!m->mod_ok)
        return false;
    if (m->sig_on) {
        bool keyed = sig_pull(m, pos, iq, NULL, NULL, n);
#if RDOF_SDRMODEM_NOISE
        /* the noise until the source is done (the noise mode's source is all zeros) */
        const int64_t k = m->sig_done_at < 0 ? n : m->sig_done_at - pos;
        if (m->noise && k > 0) {
            rdof_signoise_add(m->noise, (float *)iq, k < n ? (int)k : n, m->sig_off_hz);
            keyed = true;
        }
#endif
        return keyed;
    }
    advance(m, pos, n);
    const bool idle = rdof_mod_idle(&m->mod); /* nothing queued reaches past here: zeros, unkeyed */
    rdof_mod_iq(&m->mod, iq, n);
    m->pos = m->mod.pos;
#if RDOF_SDRMODEM_NOISE
    if (m->noise && !idle) {
        rdof_signoise_add(m->noise, (float *)iq, n, m->mod.offset_hz + m->mod.pulled_off_hz);
        return true;
    }
#endif
    return !idle && keyed_in(m, NULL, iq, n);
}

float rdof_sdrmodem_pulled_off(const rdof_sdrmodem_t *m) { return m->mod_ok && !m->sig_on ? m->mod.pulled_off_hz : 0.0f; }

bool rdof_sdrmodem_offset_from(rdof_sdrmodem_t *m, uint32_t from, double hz)
{
    if (m->off_n == RDOF_SDRMODEM_OFFSETS)
        return false;
    if (from <= m->data_in && !m->off_n) {
        m->off_now = (float)hz;
        return true;
    }
    m->off_q[m->off_n].from = from;
    m->off_q[m->off_n++].hz = (float)hz;
    return true;
}

#if RDOF_SDRMODEM_LEAD
bool rdof_sdrmodem_lead_from(rdof_sdrmodem_t *m, uint32_t from, const rdof_keylead_t *l)
{
    if (m->duplex || m->dcdm || m->lead_i >= 0)
        return false;
    m->lead = *l;
    m->lead_from = from;
    m->lead_wait = l->kind != RDOF_LEAD_NONE;
    if (m->lead_wait && from < m->data_in) { /* taken already: the queued one, if it's still waiting */
        m->lead_wait = false;
        const uint32_t back = m->data_in - from;
        if (back > (uint32_t)m->qn[1])
            return false;
        m->q[1][(m->qh[1] + m->qn[1] - (int)back) % RDOF_SDRMODEM_QUEUE].lead = true;
    }
    return true;
}
#endif

bool rdof_sdrmodem_pull_freq(rdof_sdrmodem_t *m, int64_t pos, float *hz, float *env, int n)
{
    if (!m->mod_ok)
        return false;
    if (m->sig_on)
        return sig_pull(m, pos, NULL, hz, env, n);
    advance(m, pos, n);
    rdof_mod_freq(&m->mod, hz, env, n);
    m->pos = m->mod.pos;
    return keyed_in(m, env, NULL, n);
}

bool rdof_sdrmodem_pull_mixw(rdof_sdrmodem_t *m, int64_t pos, rdof_cf_t *iq, rdof_cf_t *scratch, int n, float w)
{
    const bool keyed = rdof_sdrmodem_pull_iq(m, pos, scratch, n);
    const float v = 1.0f - w;
    for (int i = 0; i < n; i++)
        iq[i].re = v * iq[i].re + w * scratch[i].re, iq[i].im = v * iq[i].im + w * scratch[i].im;
    return keyed;
}

bool rdof_sdrmodem_pull_mix(rdof_sdrmodem_t *m, int64_t pos, rdof_cf_t *iq, rdof_cf_t *scratch, int n)
{
    return rdof_sdrmodem_pull_mixw(m, pos, iq, scratch, n, 0.5f);
}

#endif /* RDOF_FEATURE_SDR */

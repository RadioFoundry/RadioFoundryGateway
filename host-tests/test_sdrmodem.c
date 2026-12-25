// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* sdr's SDR modem on the host: the duplex CACH (short LC and AT), split duplex pairs of radios and SDR modems
 * in every combination (rdof/split.h between them), each role on its own, and the half and full duplex loopbacks
 * (rdof_sdrmodem_loopback). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fake_radio.h"
#include "rdof/split.h"

#include "rdof/duplex.h"
#include "rdof/layer2.h"
#include "rdof/pdu.h"
#include "rdof/sdr/sdrmodem.h"
#include "rdof/sdr/sdrsplit.h"
#if RDOF_RUST_T3
#include "rdof/t3rf.h"
#endif

static int fails;

#define CHECK(cond, ...)                                                                                           \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            fails++;                                                                                               \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                                 \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

#if RDOF_FEATURE_REPEATER

static void no_reply(void *ctx, const uint8_t *f, size_t n) { (void)ctx, (void)f, (void)n; }

static void cach_bits(const uint8_t c3[3], uint8_t bits[24])
{
    for (int i = 0; i < 24; i++)
        bits[i] = (uint8_t)((c3[i / 8] >> (7 - i % 8)) & 1);
}

/* The short LC read back from four CACHes from slot k (a multiple of 4); false if they don't make one. */
static bool read_short_lc(rdof_sdrmodem_t *m, long k, uint8_t lc5[5])
{
    static const int want[4] = {1, 3, 3, 2};
    uint32_t rows[4];
    for (int q = 0; q < 4; q++) {
        uint8_t c3[3], bits[24];
        int lcss;
        rdof_sdrmodem_cach(m, k + q, c3);
        cach_bits(c3, bits);
        rows[q] = rdof_decode_cach_payload(bits, &lcss);
        if (lcss != want[q] || rdof_decode_cach_slot(bits) != (int)((k + q) & 1) + 1)
            return false;
    }
    uint8_t sl9[9];
    rdof_short_lc_join(rows, sl9);
    return rdof_decode_short_lc(sl9, lc5);
}

static void shortlc_frame(rdof_sdrmodem_t *m, const uint8_t p9[9])
{
    uint8_t f[16];
    size_t n = rdof_mmdvm_frame(RDOF_MMDVM_DMR_SHORTLC, p9, 9, f, sizeof f);
    rdof_sdrmodem_write(m, f, n);
}

static void heard(rdof_sdrmodem_t *m, int slot, int dt, int64_t pos)
{
    rdof_sdr_burst_t b;
    memset(&b, 0, sizeof b);
    b.b.slot = slot;
    b.b.dt = dt;
    b.position = pos;
    rdof_sdrmodem_heard(m, 0, &b);
}

static int at_bit(rdof_sdrmodem_t *m, long k)
{
    uint8_t c3[3], bits[24];
    rdof_sdrmodem_cach(m, k, c3);
    cach_bits(c3, bits);
    return bits[0]; /* AT is the first bit on air */
}

/* The bench's carrier offsets: from the from-th DMR_DATA accepted on, each burst queued with the one in force. */
static void test_offsets(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, NULL, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, 48000, 48000, false) == 0, "init: %s", m.error);
    m.mode = RDOF_MODE_DMR;
    m.tuned = true;
    CHECK(rdof_sdrmodem_offset_from(&m, 0, -200) && m.off_now == -200.0f && !m.off_n, "from now: at once");
    CHECK(rdof_sdrmodem_offset_from(&m, 2, 300) && rdof_sdrmodem_offset_from(&m, 4, 0) && m.off_n == 2,
          "later ones wait");
    uint8_t p[34] = {RDOF_SYNC_AUDIO}, f[64];
    for (int i = 0; i < 5; i++)
        rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA2, p, sizeof p, f, sizeof f));
    const float want[5] = {-200, -200, 300, 300, 0};
    CHECK(m.qn[1] == 5 && m.data_in == 5, "5 queued (%d), 5 counted (%u)", m.qn[1], (unsigned)m.data_in);
    for (int i = 0; i < 5 && i < m.qn[1]; i++)
        CHECK(m.q[1][(m.qh[1] + i) % RDOF_SDRMODEM_QUEUE].off_hz == want[i], "burst %d at %g Hz, not %g", i,
              m.q[1][(m.qh[1] + i) % RDOF_SDRMODEM_QUEUE].off_hz, want[i]);
    CHECK(!m.off_n && m.off_now == 0, "the schedule's done");
    for (int i = 0; i < RDOF_SDRMODEM_OFFSETS; i++)
        rdof_sdrmodem_offset_from(&m, 100 + (uint32_t)i, i);
    CHECK(!rdof_sdrmodem_offset_from(&m, 200, 1), "a full schedule refuses");
    rdof_sdrmodem_free(&m);
}

/* SET_MODE idle drops what's queued on both slots, as an MMDVM's buffer goes with its mode: a host that aborts and
 * starts again has the whole queue. */
static void test_idle_drops_queue(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, NULL, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, 48000, 48000, false) == 0, "init: %s", m.error);
    m.mode = RDOF_MODE_DMR;
    m.tuned = true;
    uint8_t p[34] = {RDOF_SYNC_AUDIO}, f[64];
    const uint8_t idle = RDOF_MODE_IDLE, dmr = RDOF_MODE_DMR;
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 5; i++)
            rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA2, p, sizeof p, f, sizeof f));
        CHECK(m.qn[1] == 5, "round %d: %d queued", round, m.qn[1]);
        rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_MODE, &dmr, 1, f, sizeof f));
        CHECK(m.qn[1] == 5, "DMR again keeps them: %d", m.qn[1]);
        rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_MODE, &idle, 1, f, sizeof f));
        CHECK(!m.qn[0] && !m.qn[1] && !rdof_sdrmodem_transmitting(&m), "idle drops them: %d", m.qn[1]);
        rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_MODE, &dmr, 1, f, sizeof f));
    }
    rdof_sdrmodem_free(&m);
}

static void test_cach(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, NULL, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, 48000, 48000, true) == 0, "init: %s", m.error);
    uint8_t lc5[5];
    CHECK(read_short_lc(&m, 0, lc5) && !memcmp(lc5, (uint8_t[5]){0}, 4), "the Null short LC before any DMR_SHORTLC");

    /* the encoded form, as the repeater sends it */
    const rdof_activity_t voice = {RDOF_ACT_VOICE, 9990003, true}, idle = {RDOF_ACT_NONE, 0, false};
    uint8_t sl9[9], want5[5];
    rdof_activity_lc(&voice, &idle, false, sl9);
    CHECK(rdof_decode_short_lc(sl9, want5), "rdof_activity_lc decodes");
    shortlc_frame(&m, sl9);
    CHECK(read_short_lc(&m, 2, lc5) == false, "not from the middle of a 4-slot cycle");
    CHECK(read_short_lc(&m, 4, lc5) && !memcmp(lc5, want5, 5), "Act_Updt on air from the next multiple of 4");

    /* the 5-byte form; then a frame that's neither: the previous one stays */
    const uint8_t null5[9] = {0x00, 0x00, 0x00, 0x00, 0x00};
    uint8_t five[9] = {0};
    rdof_short_lc(null5, sl9);
    CHECK(rdof_decode_short_lc(sl9, five), "null decodes");
    shortlc_frame(&m, five);
    CHECK(read_short_lc(&m, 8, lc5) && (lc5[0] & 0x0F) == 0 && !lc5[1] && !lc5[2] && !lc5[3], "the 5-byte form");
    uint8_t junk[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    shortlc_frame(&m, junk);
    CHECK(m.bad_short_lcs == 1 && read_short_lc(&m, 12, lc5) && !lc5[0] && !lc5[3], "a bad one dropped");
    CHECK(m.short_lcs == 2, "%u taken", (unsigned)m.short_lcs);

    /* AT: a channel's busy state, in the CACH before the other outbound slot (the inbound slot a slot later; aligned
     * timing, as an MMDVM sends it) */
    m.duplex = true;
    m.mode = RDOF_MODE_DMR;
    m.channel = 0;
    CHECK(at_bit(&m, 0) == 0 && at_bit(&m, 1) == 0, "idle inbound");
    heard(&m, 2, RDOF_DT_VOICE_LC_HEADER, 1000);
    CHECK(at_bit(&m, 0) == 1 && at_bit(&m, 1) == 0 && rdof_sdrmodem_busy(&m) == 2, "TS2 voice busy: before outbound TS1");
    heard(&m, 2, RDOF_DT_TERMINATOR_WITH_LC, 2000);
    CHECK(rdof_sdrmodem_busy(&m) == 0, "a terminator ends it");
    heard(&m, 1, RDOF_DT_CSBK, 3000);
    CHECK(at_bit(&m, 1) == 1 && rdof_sdrmodem_busy(&m) == 1, "TS1 data busy: before outbound TS2");
    m.now48 = 3000 + 17280;
    CHECK(rdof_sdrmodem_busy(&m) == 0, "for 360 ms");
    rdof_sdrmodem_free(&m);
}

/* ── the split matrix: any RX-capable half with any TX-capable half ─────────────
 *
 * Each half is a radio (fake_radio's odr_split) or an SDR modem with its own sample clock,
 * and rdof_split between them and the repeater. Every pairing is brought up, given the repeater's
 * settings, then fed inbound bursts on the TX half's outbound slot grid for 90 s: each must go up on its own slot,
 * and the RX half's epoch must sit on the TX half's real slot starts. The SDR TX half also keys up, sends what the
 * repeater queues, carries the AT bits the split sends, and drops its role when the host goes quiet. */

#define RXF 438062500u
#define TXF 438037500u

enum { RADIO = 0, SDR = 1 };

struct pair;
typedef struct {
    struct pair *p;
    int which, kind;
    fake_radio_t f;
    rdof_sdrmodem_t m;
    double rate, off; /* an SDR's 48 kS/s sample clock against the host's */
    int64_t pulled;   /* an SDR's transmit samples pulled */
} half_t;

typedef struct pair {
    double clock; /* the host's, s */
    half_t h[2];
    rdof_split_t s;
    uint8_t up[16384];
    size_t up_len;
} pair_t;

static int64_t pos_at(const half_t *h, double t) { return (int64_t)llround(t * 48000.0 * (1 + h->rate) + h->off); }
static double host_of(const half_t *h, double pos) { return (pos - h->off) / (48000.0 * (1 + h->rate)); }
static int64_t io_now48(void *ctx) { return pos_at(ctx, ((half_t *)ctx)->p->clock); }
static int io_channel(void *ctx, uint32_t hz) { return hz == RXF ? 0 : -1; }
static bool io_tx_tune(void *ctx, uint32_t hz, double *off)
{
    *off = 0;
    return hz == TXF;
}
static void io_reply(void *ctx, const uint8_t *f, size_t n)
{
    half_t *h = ctx;
    rdof_split_from_half(&h->p->s, h->which, f, n, h->p->clock);
}

static void pump(pair_t *p)
{
    uint8_t buf[4096];
    size_t n;
    bool moved = true;
    while (moved) {
        moved = false;
        for (int i = 0; i < 2; i++) {
            half_t *h = &p->h[i];
            if ((n = rdof_split_take(&p->s, i, buf, sizeof buf)) > 0) {
                if (h->kind == RADIO)
                    fake_write(&h->f, buf, n);
                else
                    rdof_sdrmodem_write(&h->m, buf, n); /* its replies come back through io_reply */
                moved = true;
            }
            while (h->kind == RADIO && (n = fake_take(&h->f, buf, sizeof buf)) > 0) {
                rdof_split_from_half(&p->s, i, buf, n, p->clock);
                moved = true;
            }
        }
    }
    p->up_len += rdof_split_take(&p->s, -1, p->up + p->up_len, sizeof p->up - p->up_len);
}

/* The SDRs' front ends pull their transmit samples up to now, as the board's would. */
static void pull(pair_t *p)
{
    static rdof_cf_t iq[256];
    for (int i = 0; i < 2; i++) {
        half_t *h = &p->h[i];
        if (h->kind != SDR)
            continue;
        const int64_t to = pos_at(h, p->clock);
        while (h->pulled < to) {
            int n = to - h->pulled < 256 ? (int)(to - h->pulled) : 256;
            rdof_sdrmodem_pull_iq(&h->m, h->pulled, iq, n);
            h->pulled += n;
        }
    }
}

static void step(pair_t *p, double t, bool host)
{
    p->clock = t;
    pull(p);
    if (host) {
        rdof_split_tick(&p->s, p->clock);
        pump(p);
    }
}

static void run_to(pair_t *p, double until)
{
    while (p->clock + 0.02 <= until)
        step(p, p->clock + 0.02, true);
    step(p, until, true);
}

static void upstream(pair_t *p, uint8_t cmd, const uint8_t *d, size_t n)
{
    uint8_t f[64];
    size_t len = rdof_mmdvm_frame(cmd, d, n, f, sizeof f);
    rdof_split_upstream(&p->s, f, len, p->clock);
    pump(p);
}

typedef struct {
    int n, cmds[64];
} frames_t;

static void on_up(void *ctx, uint8_t cmd, const uint8_t *d, size_t n)
{
    frames_t *f = ctx;
    if (f->n < 64)
        f->cmds[f->n++] = cmd == RDOF_MMDVM_ACK && n ? 0x100 | d[0] : cmd;
}

static frames_t take_up(pair_t *p)
{
    frames_t f = {0};
    rdof_mmdvm_reader_t r;
    rdof_mmdvm_reader_init(&r);
    rdof_mmdvm_reader_feed(&r, p->up, p->up_len, on_up, &f);
    p->up_len = 0;
    return f;
}

/* The TX half's real outbound grid: a TS1 start (host time) and the slot length. */
static void tx_grid(const pair_t *p, double *e, double *slot_s)
{
    const half_t *t = &p->h[RDOF_SPLIT_TX];
    if (t->kind == RADIO) { /* the fake's slot clock: its latest TS1 boundary (an even counter) */
        double b;
        long k = fake_slot_boundary(&t->f, fake_modem_f(&t->f), &b);
        if ((t->f.counter_base + (uint32_t)k) % 2)
            b -= t->f.slot_period_us;
        *e = (b - t->f.clock_offset_us) / (1 + t->f.clock_rate) / 1e6;
        *slot_s = t->f.slot_period_us / 1e6 / (1 + t->f.clock_rate);
    } else {
        *e = host_of(t, (double)t->m.base);
        *slot_s = rdof_mod_slot_samples(&t->m.mod) / (48000.0 * (1 + t->rate));
    }
}

/* Where the RX half's epoch puts a TS1 start against the TX half's real ones, µs. */
static double epoch_error_us(const pair_t *p)
{
    const half_t *r = &p->h[RDOF_SPLIT_RX];
    uint32_t t_us;
    double rate, off_us;
    if (r->kind == RADIO) {
        t_us = r->f.epoch_t_us, rate = r->f.clock_rate, off_us = r->f.clock_offset_us;
    } else {
        t_us = r->m.epoch_us, rate = r->rate, off_us = r->off * 125.0 / 6.0;
    }
    const double now_us = p->clock * 1e6 * (1 + rate) + off_us;
    const double h_e = p->clock + (int32_t)(t_us - (uint32_t)(uint64_t)llround(now_us)) / (1e6 * (1 + rate));
    double e, slot_s;
    tx_grid(p, &e, &slot_s);
    double k = (h_e - e) / (2 * slot_s);
    return (k - round(k)) * 2 * slot_s * 1e6;
}

/* The start (host time) of the first inbound burst on slot at least ahead s from now, on the TX half's grid: TS1 under
 * outbound TS1 (aligned timing). */
static double slot_time(const pair_t *p, int slot, double ahead, double *e)
{
    double slot_s;
    tx_grid(p, e, &slot_s);
    double m = ceil((p->clock + ahead - *e) / (2 * slot_s));
    return *e + (2 * m + (slot == 2)) * slot_s + 0.00125;
}

static void inject(pair_t *p, int slot, int dt, double t)
{
    run_to(p, t);
    half_t *r = &p->h[RDOF_SPLIT_RX];
    if (r->kind == RADIO) {
        uint8_t burst[RDOF_BURST_BYTES] = {0};
        fake_hear(&r->f, (uint8_t)(RDOF_SYNC_DATA | dt), burst, 100, slot);
    } else {
        rdof_sdr_burst_t b;
        memset(&b, 0, sizeof b);
        b.b.slot = 1; /* the demod's guess: the RX half labels it itself */
        b.b.dt = dt;
        b.position = pos_at(r, t);
        rdof_sdrmodem_heard(&r->m, 0, &b);
    }
    pump(p);
}

static const char *const KIND_NAMES[2] = {"radio", "SDR"};

static void half_init(pair_t *p, int which, int kind, bool can_tx)
{
    half_t *h = &p->h[which];
    h->p = p, h->which = which, h->kind = kind;
    if (kind == RADIO) {
        fake_init(&h->f, "odr_split");
        h->f.clock = &p->clock;
        h->f.clock_offset_us = which ? 4000000000.0 : 1234567;
        h->f.clock_rate = which ? -15e-6 : 20e-6;
        return;
    }
    h->rate = which ? 80e-6 : -35e-6; /* an RTL-SDR without its ppm learned; a TCXO transmitter */
    h->off = which ? 123456789.0 : 987654.0;
    const rdof_sdrmodem_io_t io = {io_reply, io_channel, can_tx ? io_tx_tune : NULL, h, io_now48};
    CHECK(rdof_sdrmodem_init(&h->m, &io, 48000, 48000, false) == 0, "init: %s", h->m.error);
    h->pulled = pos_at(h, p->clock);
}

static void pair_init(pair_t *p, int tx_kind, int rx_kind, bool sdr_can_tx)
{
    memset(p, 0, sizeof *p);
    p->clock = 1000.0;
    half_init(p, RDOF_SPLIT_TX, tx_kind, sdr_can_tx);
    half_init(p, RDOF_SPLIT_RX, rx_kind, sdr_can_tx);
    rdof_split_init(&p->s, p->clock, NULL);
    pump(p);
    run_to(p, p->clock + 0.2);
}

static void pair_free(pair_t *p)
{
    for (int i = 0; i < 2; i++)
        if (p->h[i].kind != RADIO)
            rdof_sdrmodem_free(&p->h[i].m);
}

static int role_of(const half_t *h) { return h->kind == RADIO ? h->f.role : h->m.role; }

static void test_pair(int tx_kind, int rx_kind)
{
    static pair_t p;
    char name[32];
    snprintf(name, sizeof name, "%s TX + %s RX", KIND_NAMES[tx_kind], KIND_NAMES[rx_kind]);
    pair_init(&p, tx_kind, rx_kind, true);
    CHECK(p.s.ready && p.s.epoch_ok, "%s: bring-up: %s", name, p.s.failed);
    CHECK(role_of(&p.h[0]) == 1 && role_of(&p.h[1]) == 2, "%s: roles %d %d", name, role_of(&p.h[0]),
          role_of(&p.h[1]));

    /* the repeater's settings, to both halves: duplex on half duplex front ends, a frequency each doesn't use */
    uint8_t cfg[20] = {0};
    cfg[3] = RDOF_MODE_DMR;
    cfg[6] = 1;
    upstream(&p, RDOF_MMDVM_SET_CONFIG, cfg, sizeof cfg);
    const uint8_t mode = RDOF_MODE_DMR;
    upstream(&p, RDOF_MMDVM_SET_MODE, &mode, 1);
    uint8_t fq[10] = {0};
    for (int i = 0; i < 4; i++)
        fq[1 + i] = (uint8_t)(RXF >> (8 * i)), fq[5 + i] = (uint8_t)(TXF >> (8 * i));
    fq[9] = 100;
    upstream(&p, RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
    run_to(&p, p.clock + 0.5); /* a retune: the SDR TX half's slot clock starts again, so a new epoch */
    frames_t f = take_up(&p);
    CHECK(f.n == 3 && f.cmds[0] == (0x100 | RDOF_MMDVM_SET_CONFIG) && f.cmds[1] == (0x100 | RDOF_MMDVM_SET_MODE) &&
              f.cmds[2] == (0x100 | RDOF_MMDVM_SET_FREQ),
          "%s: %d replies: %x %x %x (%s %s)", name, f.n, f.cmds[0], f.cmds[1], f.cmds[2], p.h[0].m.error,
          p.h[1].m.error);

    /* inbound bursts on the TX half's grid for 90 s: each up on its slot; the epoch on the real slot starts */
    int wrong = 0, far = 0, sent = 0;
    double worst = 0;
    const double start = p.clock;
    for (int k = 0; p.clock < start + 90; k++) {
        const int slot = k % 2 ? 1 : 2;
        double e, slot_s, t = slot_time(&p, slot, 0.4, &e);
        run_to(&p, t - 0.001);
        double e2, s2;
        tx_grid(&p, &e2, &s2);
        (void)slot_s;
        if (fabs(e2 - e) > 1e-4 && fmod(fabs(e2 - e) + 1e-4, 2 * s2) > 2e-4)
            continue; /* the grid moved (a retune restarts the SDR's): pick the slot from the new one */
        inject(&p, slot, RDOF_DT_CSBK, t);
        f = take_up(&p);
        int want = slot == 1 ? RDOF_MMDVM_DMR_DATA1 : RDOF_MMDVM_DMR_DATA2, got = 0;
        for (int i = 0; i < f.n; i++)
            if (f.cmds[i] == RDOF_MMDVM_DMR_DATA1 || f.cmds[i] == RDOF_MMDVM_DMR_DATA2)
                got = f.cmds[i];
        sent++;
        wrong += got != want;
        if (p.clock > start + 15) { /* once the clock fit has a rate (split-duplex.md 6) */
            double err = fabs(epoch_error_us(&p));
            far += err > 100;
            worst = err > worst ? err : worst;
        }
    }
    CHECK(!wrong && !far && sent > 100, "%s: %d of %d bursts on the wrong slot, %d epochs > 100 us off (worst %.0f)",
          name, wrong, sent, far, worst);
    if (rx_kind == SDR)
        CHECK(p.h[1].m.labeled[0] + p.h[1].m.labeled[1] == (uint32_t)sent && !p.h[1].m.unlabeled,
              "%s: labeled %u %u, unlabeled %u", name, (unsigned)p.h[1].m.labeled[0], (unsigned)p.h[1].m.labeled[1],
              (unsigned)p.h[1].m.unlabeled);
    CHECK(!p.s.failed[0] && p.s.dropped == 0, "%s: %s; %u dropped", name, p.s.failed, (unsigned)p.s.dropped);
    printf("%s: %d bursts labeled, epoch within %.0f us of the TX half's slots\n", name, sent, worst);

    if (tx_kind != SDR) {
        pair_free(&p);
        return;
    }
    rdof_sdrmodem_t *tx = &p.h[0].m;
    /* AT: an inbound call on TS1 (voice header) is busy on air until its terminator, through the split's SET_AT */
    double e;
    run_to(&p, p.clock + 0.5); /* the last data burst's 360 ms */
    inject(&p, 1, RDOF_DT_VOICE_LC_HEADER, slot_time(&p, 1, 0.1, &e));
    run_to(&p, p.clock + 0.1);
    CHECK((rdof_sdrmodem_at(tx) & 1) && tx->has_at, "%s: AT for TS1 %d", name, rdof_sdrmodem_at(tx));
    inject(&p, 1, RDOF_DT_TERMINATOR_WITH_LC, slot_time(&p, 1, 0.1, &e));
    run_to(&p, p.clock + 0.1);
    CHECK(rdof_sdrmodem_at(tx) == 0, "%s: AT after the terminator %d", name, rdof_sdrmodem_at(tx));

    /* the downlink: keyed, the repeater's bursts sent once the prebuffer's in, idle bursts around them */
    const uint8_t on = 1, off = 0;
    upstream(&p, RDOF_MMDVM_DMR_START, &on, 1);
    uint8_t b[1 + RDOF_BURST_BYTES] = {RDOF_SYNC_DATA | RDOF_DT_CSBK};
    const uint32_t sent_before = tx->tx_bursts;
    for (int i = 0; i < 4; i++)
        upstream(&p, RDOF_MMDVM_DMR_DATA2, b, sizeof b);
    run_to(&p, p.clock + 1.0);
    CHECK(tx->keyed && tx->tx_bursts - sent_before == 4 && tx->idle_bursts > 20 && tx->underruns[1] == 1,
          "%s: keyed %d, %u sent, %u idle, %u underruns", name, tx->keyed, (unsigned)(tx->tx_bursts - sent_before),
          (unsigned)tx->idle_bursts, (unsigned)tx->underruns[1]);
    CHECK(rdof_sdrmodem_at(tx) == 0, "%s: no AT once the slot is idle again: %d", name, rdof_sdrmodem_at(tx));
    upstream(&p, RDOF_MMDVM_DMR_START, &off, 1);
    run_to(&p, p.clock + 0.2);
    CHECK(!tx->keyed && tx->clock_running, "%s: unkeyed, the slot clock runs on", name);

    /* the host goes quiet: the role ends with the lease */
    upstream(&p, RDOF_MMDVM_DMR_START, &on, 1);
    const double quiet = p.clock;
    while (p.clock < quiet + 11)
        step(&p, p.clock + 0.02, false);
    CHECK(tx->role == 0 && !tx->keyed && tx->lease_expiries == 1, "%s: role %d keyed %d after the lease", name,
          tx->role, tx->keyed);
    pair_free(&p);
}

/* Pairings that can't work are refused with why: an SDR with no transmitter as the TX half, a radio without the
 * extension as either half. */
static void test_pair_refusals(void)
{
    static pair_t p;
    pair_init(&p, SDR, RADIO, false);
    CHECK(!p.s.ready && strstr(p.s.failed, "TX half") && strstr(p.s.failed, "can't take that role"), "no TX: %s",
          p.s.failed);
    pair_free(&p);
    pair_init(&p, SDR, RADIO, true);
    fake_init(&p.h[1].f, "odr");
    p.h[1].f.clock = &p.clock;
    rdof_split_init(&p.s, p.clock, NULL);
    pump(&p);
    CHECK(!p.s.ready && strstr(p.s.failed, "RX half") && strstr(p.s.failed, "SPLIT1"), "plain hotspot: %s",
          p.s.failed);
    pair_free(&p);
}

static void test_split_matrix(void)
{
    for (int tx = RADIO; tx <= SDR; tx++)
        for (int rx = RADIO; rx <= SDR; rx++)
            test_pair(tx, rx);
    test_pair_refusals();
}

/* Eight split repeaters on one receiver (rdof/sdr/sdrsplit.h): each RX half an SDR modem on its own channel, each TX
 * half a radio with its own clock. Every split comes up; inbound bursts on each channel, on that radio's slot grid,
 * go up on their own repeater only, on their slot; the epochs sit on each radio's real slot starts. */
#define NSPLIT RDOF_SDRSPLITS_MAX
static struct {
    double clock;
    double rate, off; /* the receiver's 48 kS/s sample clock against the host's */
    fake_radio_t f[NSPLIT];
    uint8_t up[NSPLIT][4096];
    size_t up_len[NSPLIT];
} SP;

static uint32_t sp_rx(int i) { return RXF + 25000u * (uint32_t)i; }
static uint32_t sp_tx(int i) { return TXF + 25000u * (uint32_t)i; }
static int64_t sp_pos(double t) { return (int64_t)llround(t * 48000.0 * (1 + SP.rate) + SP.off); }
static void sp_to_radio(void *ctx, int i, const uint8_t *d, size_t n) { fake_write(&SP.f[i], d, n); }
static void sp_to_host(void *ctx, int i, const uint8_t *d, size_t n)
{
    if (SP.up_len[i] + n <= sizeof SP.up[i]) {
        memcpy(SP.up[i] + SP.up_len[i], d, n);
        SP.up_len[i] += n;
    }
}
static int sp_channel(void *ctx, uint32_t hz)
{
    for (int i = 0; i < NSPLIT; i++)
        if (hz == sp_rx(i))
            return i;
    return -1;
}
static int64_t sp_now48(void *ctx) { return sp_pos(SP.clock); }

static void sp_pump(rdof_sdrsplits_t *set)
{
    uint8_t buf[4096];
    size_t n;
    for (int i = 0; i < set->n; i++)
        while ((n = fake_take(&SP.f[i], buf, sizeof buf)) > 0)
            rdof_sdrsplits_from_radio(set, i, buf, n, SP.clock);
}

static void sp_run_to(rdof_sdrsplits_t *set, double until)
{
    while (SP.clock < until) {
        SP.clock = fmin(until, SP.clock + 0.02);
        rdof_sdrsplits_tick(set, SP.clock);
        sp_pump(set);
    }
}

static void sp_upstream(rdof_sdrsplits_t *set, int i, uint8_t cmd, const uint8_t *d, size_t n)
{
    uint8_t f[64];
    const size_t len = rdof_mmdvm_frame(cmd, d, n, f, sizeof f);
    rdof_sdrsplits_upstream(set, i, f, len, SP.clock);
    sp_pump(set);
}

static frames_t sp_take_up(int i)
{
    frames_t f = {0};
    rdof_mmdvm_reader_t r;
    rdof_mmdvm_reader_init(&r);
    rdof_mmdvm_reader_feed(&r, SP.up[i], SP.up_len[i], on_up, &f);
    SP.up_len[i] = 0;
    return f;
}

/* The start (host time) of the first inbound burst on slot at least ahead s from now on radio i's outbound grid. */
static double sp_slot_time(int i, int slot, double ahead)
{
    const fake_radio_t *t = &SP.f[i];
    double b;
    const long k = fake_slot_boundary(t, fake_modem_f(t), &b);
    if ((t->counter_base + (uint32_t)k) % 2)
        b -= t->slot_period_us;
    const double e = (b - t->clock_offset_us) / (1 + t->clock_rate) / 1e6;
    const double slot_s = t->slot_period_us / 1e6 / (1 + t->clock_rate);
    const double m = ceil((SP.clock + ahead - e) / (2 * slot_s));
    return e + (2 * m + (slot == 2)) * slot_s + 0.00125;
}

static void test_sdrsplits(void)
{
    memset(&SP, 0, sizeof SP);
    SP.clock = 1000.0;
    SP.rate = 31e-6, SP.off = 4242424.0; /* a Pluto's crystal, unlearned */
    for (int i = 0; i < NSPLIT; i++) {
        fake_init(&SP.f[i], "odr_split");
        SP.f[i].clock = &SP.clock;
        SP.f[i].clock_offset_us = 1e6 * (i + 1) + 777.0 * i;
        SP.f[i].clock_rate = (i - 3.5) * 6e-6;
    }
    static rdof_sdrsplits_t set;
    const rdof_sdrsplits_io_t io = {sp_to_radio, sp_to_host, sp_channel, sp_now48, NULL};
    rdof_sdrsplits_init(&set, &io, 1632000);
    for (int i = 0; i < NSPLIT; i++)
        CHECK(rdof_sdrsplits_add(&set, NULL, SP.clock) == i, "add %d: %s", i, set.error);
    CHECK(rdof_sdrsplits_add(&set, NULL, SP.clock) == -1 && strstr(set.error, "at most"), "a ninth: %s", set.error);
    sp_pump(&set);
    sp_run_to(&set, SP.clock + 0.5);
    CHECK(rdof_sdrsplits_ready(&set) && rdof_sdrsplits_failed(&set) < 0, "bring-up: ready %d, failed %d",
          rdof_sdrsplits_ready(&set), rdof_sdrsplits_failed(&set));

    /* each repeater's settings to its split: its own frequencies */
    for (int i = 0; i < NSPLIT; i++) {
        uint8_t cfg[20] = {0};
        cfg[3] = RDOF_MODE_DMR;
        cfg[6] = 1;
        sp_upstream(&set, i, RDOF_MMDVM_SET_CONFIG, cfg, sizeof cfg);
        const uint8_t mode = RDOF_MODE_DMR;
        sp_upstream(&set, i, RDOF_MMDVM_SET_MODE, &mode, 1);
        uint8_t fq[10] = {0};
        for (int k = 0; k < 4; k++)
            fq[1 + k] = (uint8_t)(sp_rx(i) >> (8 * k)), fq[5 + k] = (uint8_t)(sp_tx(i) >> (8 * k));
        fq[9] = 100;
        sp_upstream(&set, i, RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
    }
    sp_run_to(&set, SP.clock + 0.5);
    for (int i = 0; i < NSPLIT; i++) {
        const frames_t f = sp_take_up(i);
        CHECK(f.n == 3 && f.cmds[2] == (0x100 | RDOF_MMDVM_SET_FREQ) && rdof_sdrsplits_modem(&set, i)->channel == i &&
                  SP.f[i].freq == sp_rx(i) && SP.f[i].tx_freq == sp_tx(i),
              "split %d: %d replies, channel %d, the radio on %u / %u", i, f.n, rdof_sdrsplits_modem(&set, i)->channel,
              (unsigned)SP.f[i].freq, (unsigned)SP.f[i].tx_freq);
    }

    /* 60 s of inbound bursts, a channel at a time in turn: each up on its own repeater only, on its slot */
    int sent = 0, wrong = 0, stray = 0;
    const double start = SP.clock;
    for (int k = 0; SP.clock < start + 60; k++) {
        const int i = k % NSPLIT, slot = (k / NSPLIT) % 2 ? 2 : 1;
        const double t = sp_slot_time(i, slot, 0.05);
        sp_run_to(&set, t);
        rdof_sdr_burst_t b;
        memset(&b, 0, sizeof b);
        b.b.slot = 1;
        b.b.dt = RDOF_DT_CSBK;
        b.position = sp_pos(t);
        rdof_sdrsplits_heard(&set, i, &b);
        for (int j = 0; j < NSPLIT; j++) {
            const frames_t f = sp_take_up(j);
            int got = 0;
            for (int m = 0; m < f.n; m++)
                if (f.cmds[m] == RDOF_MMDVM_DMR_DATA1 || f.cmds[m] == RDOF_MMDVM_DMR_DATA2)
                    got = f.cmds[m];
            if (j != i)
                stray += got != 0;
            else
                wrong += got != (slot == 1 ? RDOF_MMDVM_DMR_DATA1 : RDOF_MMDVM_DMR_DATA2);
        }
        sent++;
    }
    uint32_t labeled = 0, unlabeled = 0;
    for (int i = 0; i < NSPLIT; i++) {
        const rdof_sdrmodem_t *m = rdof_sdrsplits_modem(&set, i);
        labeled += m->labeled[0] + m->labeled[1], unlabeled += m->unlabeled;
        CHECK(!rdof_sdrsplits_split(&set, i)->failed[0] && !rdof_sdrsplits_split(&set, i)->dropped, "split %d: %s", i,
              rdof_sdrsplits_split(&set, i)->failed);
    }
    CHECK(sent > 400 && !wrong && !stray && labeled == (uint32_t)sent && !unlabeled,
          "%d bursts: %d on the wrong slot, %d on another repeater; %u labeled, %u not", sent, wrong, stray,
          (unsigned)labeled, (unsigned)unlabeled);
    printf("%d splits on one receiver: %d bursts, each up on its own repeater and slot\n", NSPLIT, sent);
    rdof_sdrsplits_free(&set);
}

/* Without a split host: no epoch (DMR_DATA2, counted), the lease running out, the TX role refused. */
static int64_t solo_now;
static int64_t solo_now48(void *ctx) { return solo_now; }
static int solo_replies, solo_last_result;
static void solo_reply(void *ctx, const uint8_t *f, size_t n)
{
    solo_replies++;
    if (n >= 5 && f[2] == 0xD6)
        solo_last_result = f[4];
}

static void d6(rdof_sdrmodem_t *m, const uint8_t *d, size_t n)
{
    uint8_t f[64];
    size_t len = rdof_mmdvm_frame(0xD6, d, n, f, sizeof f);
    rdof_sdrmodem_write(m, f, len);
}

static void test_split_rx_solo(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {solo_reply, NULL, NULL, NULL, solo_now48};
    CHECK(rdof_sdrmodem_init(&m, &io, 48000, 48000, false) == 0, "init");
    d6(&m, (uint8_t[]){1, 1}, 2);
    CHECK(solo_last_result == 2 && m.role == 0, "the TX role refused (%d)", solo_last_result);
    d6(&m, (uint8_t[]){1, 2, 3}, 3); /* RX half, a 3 s lease */
    CHECK(solo_last_result == 0 && m.role == 2 && m.lease_s == 3, "the RX role");
    d6(&m, (uint8_t[]){4, 0, 0, 0, 0, 0x80, 0xC3, 0xC9, 0x01}, 9); /* period 30 000 000 */
    CHECK(solo_last_result == 0 && m.has_epoch, "SET_EPOCH");
    d6(&m, (uint8_t[]){4, 0, 0, 0, 0, 0x00, 0x00, 0x00, 0x02}, 9);
    CHECK(solo_last_result == 4, "a period 11 %% off refused");
    CHECK(rdof_sdrmodem_label(&m, 48 * 30 * 2 + 60) == 1 && rdof_sdrmodem_label(&m, 48 * 30 * 3 + 60) == 2,
          "even slot TS1, odd TS2 (aligned)");
    solo_now = 4 * 48000; /* past the lease */
    m.mode = RDOF_MODE_DMR, m.channel = 0;
    heard(&m, 1, RDOF_DT_CSBK, solo_now);
    CHECK(m.role == 0 && m.lease_expiries == 1 && !m.has_epoch, "the lease ran out");
    d6(&m, (uint8_t[]){1, 2}, 2);
    heard(&m, 1, RDOF_DT_CSBK, solo_now + 100);
    CHECK(m.unlabeled == 1, "no epoch: unlabeled %u", (unsigned)m.unlabeled);
    d6(&m, (uint8_t[]){9}, 1);
    CHECK(solo_last_result == 1, "unknown sub-command");
    rdof_sdrmodem_free(&m);
}

/* The TX half on its own: the slot clock and GET_EPOCH, SET_AT's modes and its 2 s hold, the key-up limit. */
static uint8_t solo_d6[48];
static size_t solo_d6_len;
static void solo_tx_reply(void *ctx, const uint8_t *f, size_t n)
{
    if (n >= 5 && f[2] == 0xD6) {
        solo_last_result = f[4];
        solo_d6_len = n - 5 < sizeof solo_d6 ? n - 5 : sizeof solo_d6;
        memcpy(solo_d6, f + 5, solo_d6_len);
    }
}
static bool solo_tune(void *ctx, uint32_t hz, double *off)
{
    *off = 0;
    return true;
}

static void solo_pull(rdof_sdrmodem_t *m, int64_t to)
{
    static rdof_cf_t iq[256];
    while (m->pos < to) {
        int n = to - m->pos < 256 ? (int)(to - m->pos) : 256;
        rdof_sdrmodem_pull_iq(m, m->pos, iq, n);
    }
    solo_now = to;
}

static void test_split_tx_solo(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {solo_tx_reply, NULL, solo_tune, NULL, solo_now48};
    solo_now = 0;
    CHECK(rdof_sdrmodem_init(&m, &io, 48000, 48000, false) == 0, "init");
    d6(&m, (uint8_t[]){0}, 1);
    CHECK(solo_last_result == 0 && solo_d6[1] == 0x03 && solo_d6[3] == RDOF_SDRMODEM_QUEUE && solo_d6[4] == 1,
          "INFO offers both roles: %02x", solo_d6[1]);
    d6(&m, (uint8_t[]){1, 1, 0, 0, 2, 1, 1}, 7); /* TX half: prebuffer 2, 10 s key-up, 1 s cool-down */
    CHECK(solo_last_result == 0 && m.role == 1 && m.prebuffer == 2, "the TX role");
    d6(&m, (uint8_t[]){3}, 1);
    CHECK(solo_last_result == 2, "no slot clock before the first pull");
    solo_pull(&m, 48000);
    d6(&m, (uint8_t[]){3}, 1);
    uint32_t t = solo_d6[4] | solo_d6[5] << 8 | solo_d6[6] << 16 | (uint32_t)solo_d6[7] << 24;
    uint32_t k = solo_d6[0] | solo_d6[1] << 8 | solo_d6[2] << 16 | (uint32_t)solo_d6[3] << 24;
    CHECK(solo_last_result == 0 && (int64_t)t * 48 / 1000 == m.base + (int64_t)k * 1440 && t <= 1000000 &&
              t > 1000000 - 30000 && solo_d6[8] == (k & 1 ? 2 : 1) && (solo_d6[9] & 0x02),
          "GET_EPOCH: slot %u at %u us, TS%d", (unsigned)k, (unsigned)t, solo_d6[8]);
    /* SET_AT: the mask, held 2 s; mode 1 the mask alone, mode 0 ORed with what's sent */
    d6(&m, (uint8_t[]){5, 2}, 2);
    CHECK(solo_last_result == 0 && solo_d6[0] == 2 && rdof_sdrmodem_at(&m) == 2, "SET_AT 2");
    solo_pull(&m, 48000 * 4);
    CHECK(rdof_sdrmodem_at(&m) == 0, "idle 2 s after SET_AT");
    d6(&m, (uint8_t[]){5, 4}, 2);
    CHECK(solo_last_result == 4, "a mask above 3 refused");
    m.duplex = true, m.mode = RDOF_MODE_DMR, m.tuned = true;
    rdof_sdrmodem_write(&m, (uint8_t[]){0xE0, 0x04, RDOF_MMDVM_DMR_START, 1}, 4);
    uint8_t f[48];
    uint8_t b[1 + RDOF_BURST_BYTES] = {RDOF_SYNC_DATA | RDOF_DT_CSBK};
    size_t fn = rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA1, b, sizeof b, f, sizeof f);
    for (int i = 0; i < 3; i++)
        rdof_sdrmodem_write(&m, f, fn);
    solo_pull(&m, solo_now + 48 * 70);
    CHECK(m.tx_active[0] && rdof_sdrmodem_at(&m) == 1, "mode 0: TS1 sent marks TS1 busy: %d", rdof_sdrmodem_at(&m));
    d6(&m, (uint8_t[]){5, 0, 1}, 3);
    CHECK(rdof_sdrmodem_at(&m) == 0, "mode 1: the mask alone");
    /* the key-up limit, then the cool-down refuses DMR_START */
    const int64_t keyed_at = m.keyed_at48;
    for (int s = 0; s < 60 && m.keyed; s++) {
        d6(&m, (uint8_t[]){2, 0, 0, 0, 0, 0, 0, 0, 0}, 9); /* TIME keeps the lease */
        solo_pull(&m, solo_now + 12000);
    }
    CHECK(!m.keyed && m.cool_until48 > 0 && llabs(solo_now - keyed_at - 10 * 48000) <= 12000 + 48 * 60,
          "unkeyed after 10 s: %.2f s", (solo_now - keyed_at) / 48000.0);
    rdof_sdrmodem_write(&m, (uint8_t[]){0xE0, 0x04, RDOF_MMDVM_DMR_START, 1}, 4);
    CHECK(!m.keyed, "not keyed in the cool-down");
    solo_pull(&m, m.cool_until48 + 48);
    rdof_sdrmodem_write(&m, (uint8_t[]){0xE0, 0x04, RDOF_MMDVM_DMR_START, 1}, 4);
    CHECK(m.keyed, "keyed again after it");
    /* a handheld's burst by its timing: off the UTC grid a burst just before slot 0 is k -1, TS2 (as an MMDVM labels
     * it), not "no slot" */
    {
        rdof_sdr_burst_t ib = {0};
        ib.b.family = RDOF_FAMILY_MS;
        ib.position = solo_now;
        const int role = m.role;
        m.role = 0; /* a duplex repeater's, not a split TX half's */
        int64_t k0 = 0, k;
        const bool in0 = rdof_sdrmodem_inbound_k(&m, &ib, &k0);
        CHECK(!m.grid_placed && m.slot_k >= 0 && in0 && k0 >= 0, "inbound k %lld", (long long)k0);
        ib.position -= (k0 + 1) * 1440;
        CHECK(rdof_sdrmodem_inbound_k(&m, &ib, &k) && k == -1 && rdof_sdrmodem_inbound(&m, &ib) == 2,
              "just before slot 0: k %lld, TS%d", (long long)k, rdof_sdrmodem_inbound(&m, &ib));
        ib.b.family = RDOF_FAMILY_BS;
        CHECK(!rdof_sdrmodem_inbound_k(&m, &ib, &k) && rdof_sdrmodem_inbound(&m, &ib) == 0, "not a handheld's: none");
        m.role = role;
    }
    /* a retune restarts the slot clock */
    uint8_t fq[9] = {0};
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_FREQ, fq, sizeof fq, f, sizeof f));
    CHECK(!m.clock_running && m.slot_k < 0, "SET_FREQ restarts the slot clock");
    rdof_sdrmodem_free(&m);
}

/* ── UTC slot timing ────────────────────────────────────────────────────────────
 *
 * A duplex SDR modem whose front end's crystal runs 25 ppm fast, mapped to UTC by a sample clock fed jittery
 * arrival stamps (0-2 ms late, with no ppm learned): keyed, every slot's CACH starts on the UTC grid, steered a
 * sample a slot at most, also out of a map 2 ms wrong at key-up. On the grid here is within 120 µs: the map's own
 * error (the earliest arrival in a window, 20-70 µs with this jitter, as the sample clock's err_ns says) and a sample. Then the gate: stop, free (no map), and the grid
 * labeling heard bursts. */
#define UTC0_NS 1790000000000000000LL

typedef struct {
    double t; /* true UTC s since UTC0 */
    double ppm;
    int64_t off;
    rdof_sdrmodem_t m;
    rdof_sample_clock_t sc;
    int64_t map_bias_ns;
    bool map;
    unsigned seed;
    int last_cmd, last_nak;
} utc_t;

static utc_t U;

static int64_t utc_pos(const utc_t *u, double t) { return (int64_t)llround(t * 48000.0 * (1 + u->ppm * 1e-6)) + u->off; }
static double utc_true_s(const utc_t *u, double pos) { return (pos - (double)u->off) / (48000.0 * (1 + u->ppm * 1e-6)); }
static int64_t utc_now48(void *ctx) { return utc_pos(&U, U.t); }
static void utc_reply(void *ctx, const uint8_t *f, size_t n)
{
    if (n >= 3)
        U.last_cmd = f[2];
    if (n >= 5 && f[2] == RDOF_MMDVM_NAK)
        U.last_nak = f[4];
}
static int utc_channel(void *ctx, uint32_t hz) { return 0; }

static void utc_cmd(uint8_t cmd, const uint8_t *d, size_t n)
{
    uint8_t f[64];
    rdof_sdrmodem_write(&U.m, f, rdof_mmdvm_frame(cmd, d, n, f, sizeof f));
}

/* 20 ms on: the front end pulls its samples, the platform stamps their arrival and maps them. */
static void utc_step(void)
{
    static rdof_cf_t iq[256];
    U.t += 0.02;
    const int64_t to = utc_pos(&U, U.t);
    while (U.m.pos < to) {
        int n = to - U.m.pos < 256 ? (int)(to - U.m.pos) : 256;
        rdof_sdrmodem_pull_iq(&U.m, U.m.pos, iq, n);
    }
    U.seed = U.seed * 1103515245u + 12345u;
    int64_t late = (int64_t)((U.seed >> 8) % 2000000u); /* 0-2 ms */
    rdof_sample_clock_add(&U.sc, to, UTC0_NS + (int64_t)llround(U.t * 1e9) + late);
    if (U.map)
        rdof_sdrmodem_grid_map(&U.m, true, U.sc.i0, U.sc.t0 + U.map_bias_ns, rdof_sample_clock_rate(&U.sc));
}

/* The last queued slot's start against UTC: error µs, and its n. */
static double utc_slot_err(int64_t *n)
{
    const int64_t slot = rdof_mod_slot_samples(&U.m.mod), k = U.m.slot_k - 1;
    const double at = (double)(U.m.base + k * slot);
    *n = U.m.grid_n0 + k;
    return (UTC0_NS + utc_true_s(&U, at) * 1e9 - (double)rdof_grid_boundary(*n, U.m.grid_offset_us)) / 1000.0;
}

static void utc_init(int offset_us)
{
    memset(&U, 0, sizeof U);
    U.ppm = 25, U.off = 777777, U.seed = 1, U.map = true;
    const rdof_sdrmodem_io_t io = {utc_reply, utc_channel, solo_tune, NULL, utc_now48};
    CHECK(rdof_sdrmodem_init(&U.m, &io, 48000, 48000, true) == 0, "init");
    rdof_sample_clock_init(&U.sc, 48000, 2.0, false);
    rdof_sdrmodem_grid(&U.m, true, offset_us);
    U.m.pos = utc_pos(&U, 0);
    uint8_t cfg[20] = {0};
    cfg[3] = RDOF_MODE_DMR;
    utc_cmd(RDOF_MMDVM_SET_CONFIG, cfg, sizeof cfg);
    uint8_t mode = RDOF_MODE_DMR;
    utc_cmd(RDOF_MMDVM_SET_MODE, &mode, 1);
    uint8_t fq[9] = {0};
    utc_cmd(RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
}

/* Keyed for secs: the worst slot error after settle s, the largest step between slots (samples), slots seen. */
static int utc_keyed(double secs, double settle, double *worst, int64_t *max_step)
{
    const int64_t slot = rdof_mod_slot_samples(&U.m.mod);
    const double until = U.t + secs, from = U.t + settle;
    long last_k = U.m.slot_k;
    int64_t last_base = U.m.base;
    int slots = 0;
    *worst = 0, *max_step = 0;
    while (U.t < until) {
        utc_step();
        if (U.m.slot_k <= last_k || !U.m.keyed)
            continue;
        int64_t n, d = llabs(U.m.base - last_base), k = U.m.slot_k - last_k;
        if (d > *max_step * k)
            *max_step = (d + k - 1) / k;
        last_k = U.m.slot_k, last_base = U.m.base;
        double e = utc_slot_err(&n);
        CHECK((n & 1) == ((U.m.slot_k - 1) & 1) && U.m.grid_n0 % 4 == 0, "TS1 on even n");
        if (U.t >= from) {
            worst = fabs(e) > *worst ? (*worst = fabs(e), worst) : worst;
            slots++;
        }
    }
    (void)slot;
    return slots;
}

/* A handheld's burst under outbound slot k of the key with this base: the slot it goes up as. */
static int rekey_label(int64_t base, long k)
{
    rdof_sdr_burst_t b;
    memset(&b, 0, sizeof b);
    b.b.family = RDOF_FAMILY_MS, b.b.slot = 2, b.b.dt = RDOF_DT_VOICE_LC_HEADER;
    b.position = base + k * rdof_mod_slot_samples(&U.m.mod) + 100; /* 40 the receiver's delay, 60 the guard */
    U.last_cmd = 0;
    rdof_sdrmodem_heard(&U.m, 0, &b);
    return U.last_cmd == RDOF_MMDVM_DMR_DATA1 ? 1 : U.last_cmd == RDOF_MMDVM_DMR_DATA2 ? 2 : 0;
}

/* repeater.md R2.6: a repeater that unkeys and keys again keeps its slots for the radios that still have its timing.
 * gap: 20 ms steps between the unkey and the key-up */
static void test_rekey_slots(void)
{
    static const int gaps[] = {0, 1, 2, 5, 8, 13, 27, 45, 75};
    const uint8_t on = 1, off = 0;
    for (int g = 0; g < (int)(sizeof gaps / sizeof gaps[0]); g++) {
        for (int odd = 0; odd < 2; odd++) { /* the last slot on air: either */
            const bool kept = gaps[g] <= 45;
            utc_init(0);
            U.map = false;
            rdof_sdrmodem_grid(&U.m, false, 0);
            for (int i = 0; i < 5; i++)
                utc_step();
            utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
            for (int i = 0; i < 50 || (U.m.slot_k & 1) != odd; i++)
                utc_step();
            const int64_t slot = rdof_mod_slot_samples(&U.m.mod), base = U.m.base;
            utc_cmd(RDOF_MMDVM_DMR_START, &off, 1);
            for (int i = 0; i < gaps[g]; i++) {
                utc_step();
                const long k = (long)((U.m.pos - base) / slot);
                for (long j = k - 1; j <= k && kept; j++)
                    CHECK(rekey_label(base, j) == (int)(j & 1) + 1, "gap %d step %d: slot %ld labeled %d", gaps[g], i,
                          j, rekey_label(base, j));
            }
            const unsigned sent = (unsigned)U.m.cach_bursts;
            utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
            CHECK(U.m.keyed && !U.m.unkey, "gap %d: keyed again", gaps[g]);
            for (int i = 0; i < 20; i++)
                utc_step();
            const int64_t d = U.m.base + U.m.slot_k * slot - base; /* the next slot, by the first key's timing */
            const bool same = d % slot == 0 && ((d / slot ^ U.m.slot_k) & 1) == 0;
            CHECK(U.m.keyed && U.m.cach_bursts - sent >= 12, "gap %d: %u slots sent", gaps[g],
                  (unsigned)U.m.cach_bursts - sent);
            CHECK(same || !kept, "gap %d, odd %d: the slots changed (%lld samples on, next slot %ld)", gaps[g], odd,
                  (long long)d, U.m.slot_k);
            CHECK(kept || (U.m.base != base && U.m.slot_k < 20), "gap %d: new slots, from TS1", gaps[g]);
            CHECK(!kept || rekey_label(base, (long)(d / slot) - 2) == (int)((d / slot) & 1) + 1, "labels go on");

            /* samples skipped while keyed: the slots after them are the same ones */
            const int64_t base2 = U.m.base;
            U.t += 0.25, U.m.pos = utc_pos(&U, U.t);
            for (int i = 0; i < 10; i++)
                utc_step();
            const int64_t d2 = U.m.base + U.m.slot_k * slot - base2;
            CHECK(d2 % slot == 0 && ((d2 / slot ^ U.m.slot_k) & 1) == 0, "after a skip: %lld samples on", (long long)d2);

            /* another frequency: nobody there has the timing */
            utc_cmd(RDOF_MMDVM_DMR_START, &off, 1);
            for (int i = 0; i < 5; i++)
                utc_step();
            uint8_t fq[9] = {0};
            fq[5] = 1;
            utc_cmd(RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
            CHECK(rekey_label(base2, 101) == 2 && rekey_label(base2, 100) == 2, "after a retune: as the receiver has it");
            rdof_sdrmodem_free(&U.m);
        }
    }
}

/* Keyed on the modem's own timing for 1 s, then DMR_START 0 and steps of 20 ms. The key's base. */
static int64_t rekey_tail(int steps)
{
    const uint8_t on = 1, off = 0;
    utc_init(0);
    U.map = false;
    rdof_sdrmodem_grid(&U.m, false, 0);
    for (int i = 0; i < 5; i++)
        utc_step();
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    for (int i = 0; i < 50; i++)
        utc_step();
    const int64_t base = U.m.base;
    utc_cmd(RDOF_MMDVM_DMR_START, &off, 1);
    for (int i = 0; i < steps; i++)
        utc_step();
    return base;
}

/* R2.6's edges: a call through the 1 s, a retune before the last slot went out, UTC slots
 * from then on, and a retune while keyed */
static void test_rekey_edges(void)
{
    const uint8_t on = 1;
    int64_t base = rekey_tail(40);
    const int64_t slot = rdof_mod_slot_samples(&U.m.mod);
    int wrong = 0;
    long k = 0;
    for (int i = 0; i < 100; i++) { /* a TS1 call from 0.8 s after the unkey on, 2 s of it */
        utc_step();
        for (k = k ? k : (long)(U.m.pos / slot - base / slot) & ~1l; base + k * slot < U.m.pos; k += 2)
            wrong += rekey_label(base, k) != 1;
    }
    CHECK(!wrong, "a call through the 1 s: %d bursts labeled TS2", wrong);
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_step();
    CHECK(U.m.base == base && U.m.slot_k > 100, "keyed for it: the same slots");
    rdof_sdrmodem_free(&U.m);

    uint8_t fq[9] = {0};
    fq[5] = 1;
    base = rekey_tail(0);
    utc_cmd(RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
    for (int i = 0; i < 5; i++)
        utc_step();
    k = (long)((U.m.pos - base) / slot) & ~1l;
    CHECK(!U.m.keyed && rekey_label(base, k) == 2, "retuned before the last slot was queued: no timing kept");
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_step();
    CHECK(U.m.base != base && U.m.slot_k < 5, "and new slots");
    rdof_sdrmodem_free(&U.m);

    base = rekey_tail(8);
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_step();
    /* retuned while keyed: the slots went on there, and its radios have them */
    utc_cmd(RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
    for (int i = 0; i < 20; i++)
        utc_step();
    base = U.m.base;
    const uint8_t off = 0;
    utc_cmd(RDOF_MMDVM_DMR_START, &off, 1);
    for (int i = 0; i < 8; i++)
        utc_step();
    k = (long)((U.m.pos - base) / slot) & ~1l;
    CHECK(rekey_label(base, k) == 1, "retuned while keyed: labeled by the timing there");
    rdof_sdrmodem_free(&U.m);

    base = rekey_tail(8);
    k = (long)((U.m.pos - base) / slot) & ~1l;
    U.map = true;
    rdof_sdrmodem_grid(&U.m, true, 0);
    for (int i = 0; i < 3; i++)
        utc_step();
    rdof_sdr_burst_t b;
    memset(&b, 0, sizeof b);
    b.b.family = RDOF_FAMILY_MS, b.position = base + (k + 4) * slot + 100;
    int64_t n;
    CHECK(U.m.grid_placed && !rdof_sdrmodem_inbound_k(&U.m, &b, &n), "UTC slots now: the old count is gone");

    /* the map lost while keyed, and new slots a long time after */
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    for (int i = 0; i < 10; i++)
        utc_step();
    U.map = false;
    rdof_sdrmodem_grid_map(&U.m, false, 0, 0, 0);
    utc_cmd(RDOF_MMDVM_DMR_START, &off, 1);
    for (int i = 0; i < 75; i++)
        utc_step();
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_step();
    CHECK(U.m.slot_k < 5 && !U.m.grid_placed, "off the grid: no UTC slot numbers");
    rdof_sdrmodem_free(&U.m);

    /* the transmit path 20 ms shorter after the unkey: on air, the slots stay where the radios have them */
    base = rekey_tail(0);
    U.m.tx_late48 += 960;
    for (int i = 0; i < 5; i++)
        utc_step();
    U.m.tx_late48 -= 960;
    k = (long)((U.m.pos - base) / slot) & ~1l;
    b.position = base + k * slot + 100 + 960; /* heard under the old key's TS1 */
    CHECK(rdof_sdrmodem_inbound(&U.m, &b) == 1, "a shorter path: labeled by the slots on air");
    b.position += slot / 2;
    CHECK(rdof_sdrmodem_inbound(&U.m, &b) == 0, "half a slot off: not on that timing");
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_step();
    CHECK(U.m.base == base + 960 && U.m.slot_k > 3, "keyed again: 960 samples on, in step on air");
    rdof_sdrmodem_free(&U.m);
}

/* A duplex key still up when the host sets simplex (a split repeater job's end): the key drops, and the modem stops
 * saying it transmits once what was queued has played out */
static void test_duplex_to_simplex_unkeys(void)
{
    utc_init(0);
    for (int i = 0; i < 50; i++)
        utc_step();
    const uint8_t on = 1;
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    for (int i = 0; i < 50; i++)
        utc_step();
    CHECK(U.m.keyed && rdof_sdrmodem_transmitting(&U.m), "keyed duplex");
    uint8_t cfg[20] = {0};
    cfg[0] = RDOF_MMDVM_SIMPLEX, cfg[3] = RDOF_MODE_DMR;
    utc_cmd(RDOF_MMDVM_SET_CONFIG, cfg, sizeof cfg);
    for (int i = 0; i < 50; i++)
        utc_step();
    CHECK(!U.m.keyed && !rdof_sdrmodem_transmitting(&U.m), "simplex after a duplex key: keyed %d, transmitting %d",
          U.m.keyed, rdof_sdrmodem_transmitting(&U.m));
    rdof_sdrmodem_free(&U.m);
}

/* Simplex with the key held (a hotspot's way): a call's bursts 60 ms apart on one carrier, the gaps filled, the key
 * dropped 4 slots after the last; held off, each burst keyed on its own */
static int simplex_gaps(bool hold, int bursts, double *keyed_s, int *zero_runs)
{
    utc_init(0);
    rdof_sdrmodem_simplex_hold(&U.m, hold);
    uint8_t cfg[20] = {0};
    cfg[0] = RDOF_MMDVM_SIMPLEX, cfg[3] = RDOF_MODE_DMR;
    utc_cmd(RDOF_MMDVM_SET_CONFIG, cfg, sizeof cfg);
    for (int i = 0; i < 5; i++)
        utc_step();
    uint8_t b[1 + RDOF_BURST_BYTES];
    rdof_duplex_idle(1, b + 1);
    b[0] = RDOF_SYNC_DATA | RDOF_DT_IDLE;
    for (int i = 0; i < bursts; i++)
        utc_cmd(RDOF_MMDVM_DMR_DATA2, b, sizeof b);
    static rdof_cf_t iq[48];
    int64_t first = -1, last = -1, zero_from = -1;
    *zero_runs = 0;
    for (int k = 0; k < 2000; k++) { /* 2 s, a millisecond a pull */
        const int64_t p = U.m.pos;
        rdof_sdrmodem_pull_iq(&U.m, p, iq, 48);
        for (int i = 0; i < 48; i++) {
            const bool on = iq[i].re != 0 || iq[i].im != 0;
            if (on) {
                if (first < 0)
                    first = p + i;
                if (zero_from >= 0 && p + i - zero_from > 48)
                    (*zero_runs)++; /* off more than a millisecond inside the call */
                zero_from = -1, last = p + i;
            } else if (first >= 0 && zero_from < 0) {
                zero_from = p + i;
            }
        }
    }
    *keyed_s = first < 0 ? 0 : (double)(last - first) / 48000.0;
    const bool idle = !rdof_sdrmodem_transmitting(&U.m);
    rdof_sdrmodem_free(&U.m);
    return idle;
}

static void test_simplex_hold(void)
{
    double keyed;
    int gaps;
    int idle = simplex_gaps(true, 8, &keyed, &gaps);
    /* 8 bursts: 7 x 60 ms + a burst, then 4 slots of hang (with the CACH places): about 0.57 s */
    CHECK(idle && gaps == 0 && keyed > 0.54 && keyed < 0.60, "held: one carrier %.3f s, %d gaps, idle after %d", keyed,
          gaps, idle);
    printf("simplex held: 8 bursts on one carrier, %.3f s\n", keyed);
    idle = simplex_gaps(false, 8, &keyed, &gaps);
    CHECK(idle && gaps == 7, "not held: each burst on its own: %d gaps", gaps);
    /* the filler: no sync of any family where a burst's sync goes */
    uint8_t f[RDOF_BURST_BYTES + 3];
    uint32_t x = 0x2545F491u;
    for (int i = 0; i < (int)sizeof f; i++)
        x ^= x << 13, x ^= x >> 17, x ^= x << 5, f[i] = (uint8_t)x;
    int worst = 99;
    for (int fam = 0; fam < RDOF_FAMILY_COUNT; fam++) {
        const uint64_t v = rdof_family_voice_sync((rdof_family_t)fam);
        const int ev = rdof_sync_errors(f, v), ed = rdof_sync_errors(f, rdof_data_sync(v));
        worst = ev < worst ? ev : worst, worst = ed < worst ? ed : worst;
    }
    CHECK(worst >= 12, "the filler's sync field is no sync: %d bits from the nearest", worst);
}

static void test_utc_tx(void)
{
    double worst;
    int64_t step;
    utc_init(0);
    for (int i = 0; i < 150; i++) /* 3 s for the sample clock */
        utc_step();
    const uint8_t on = 1, off = 0;
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    int slots = utc_keyed(30, 1, &worst, &step);
    CHECK(slots > 900 && worst < 120 && step <= 1, "keyed 30 s on a 25 ppm fast front end: %d slots, worst %.1f us, "
          "step %lld", slots, worst, (long long)step);
    printf("UTC TX: %d slots within %.1f us of the grid, %u slipped or inserted\n", slots, worst,
           (unsigned)U.m.grid_slips);

    /* out of a map 2 ms off at key-up: steered back a sample a slot, no jump */
    utc_cmd(RDOF_MMDVM_DMR_START, &off, 1);
    U.map_bias_ns = 2000000;
    for (int i = 0; i < 10; i++)
        utc_step();
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_keyed(0.5, 0, &worst, &step);
    CHECK(worst > 1900, "keyed 2 ms off: %.0f us", worst);
    U.map_bias_ns = 0;
    utc_keyed(5, 4, &worst, &step);
    CHECK(worst < 120 && step <= 1, "converged in 4 s: worst %.1f us, step %lld", worst, (long long)step);

    /* the gate: stop unkeys, refuses data and key-up */
    rdof_sdrmodem_set_transmit(&U.m, false);
    utc_step();
    uint8_t b[1 + RDOF_BURST_BYTES] = {RDOF_SYNC_DATA | RDOF_DT_CSBK};
    U.last_nak = 0;
    utc_cmd(RDOF_MMDVM_DMR_DATA2, b, sizeof b);
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_step();
    CHECK(!U.m.keyed && U.last_nak == 2, "stopped: keyed %d, NAK %d", U.m.keyed, U.last_nak);
    rdof_sdrmodem_set_transmit(&U.m, true);
    utc_cmd(RDOF_MMDVM_DMR_START, &on, 1);
    utc_keyed(1, 0, &worst, &step);
    CHECK(U.m.keyed && worst < 120, "transmitting again, on the grid from its first slot: %.1f us", worst);

    /* free (no map): the slot clock runs on, unsteered */
    U.map = false;
    rdof_sdrmodem_grid_map(&U.m, false, 0, 0, 0);
    const uint32_t slips = U.m.grid_slips;
    const int64_t base = U.m.base;
    utc_keyed(2, 0, &worst, &step);
    CHECK(U.m.keyed && U.m.grid_slips == slips && U.m.base == base, "no map: unsteered");
    U.map = true;
    rdof_sdrmodem_free(&U.m);
}

/* Heard bursts labeled from the grid: an inbound burst starts 1.25 ms into its slot, TS1 when n is even (aligned timing). */
static void test_utc_rx(void)
{
    for (int offset = 0; offset <= 7000; offset += 7000) {
        utc_init(offset);
        for (int i = 0; i < 150; i++)
            utc_step();
        int wrong = 0;
        for (int64_t j = 0; j < 40; j++) {
            const double t0 = U.t + 0.1;
            const int64_t n = (int64_t)ceil(((UTC0_NS + t0 * 1e9) - offset * 1000.0) / 30e6) + j;
            const double t = ((double)(rdof_grid_boundary(n, offset) - UTC0_NS) + 1.25e6) / 1e9;
            int64_t pos = utc_pos(&U, t) + 40;
            int64_t gn;
            int ts;
            bool ok = rdof_sdrmodem_utc_slot(&U.m, pos, &gn, &ts, NULL);
            rdof_sdr_burst_t sb;
            memset(&sb, 0, sizeof sb);
            sb.b.slot = 1, sb.b.dt = RDOF_DT_CSBK, sb.position = pos;
            rdof_sdrmodem_heard(&U.m, 0, &sb);
            const int want = (n & 1) ? RDOF_MMDVM_DMR_DATA2 : RDOF_MMDVM_DMR_DATA1;
            wrong += !ok || gn != n || ts != ((n & 1) ? 2 : 1) || U.last_cmd != want;
        }
        CHECK(!wrong && U.m.grid_labeled == 40, "offset %d: %d of 40 labeled wrong", offset, wrong);
        rdof_sdrmodem_free(&U.m);
    }
}

/* The TX half's draft UTC additions on its own: INFO, ALIGN, TX_SCHED, the stream mode. */
static void solo_sched(rdof_sdrmodem_t *m, uint32_t c, int fill)
{
    uint8_t b[64] = {RDOF_OPS_SUB_TX_SCHED}, burst[RDOF_BURST_BYTES];
    memset(burst, fill, sizeof burst);
    rdof_ops_schedule(b + 1, c, (c & 1) ? 2 : 1, 0x41, burst);
    d6(m, b, 40);
}

static void solo_align(rdof_sdrmodem_t *m, uint32_t t_us, uint32_t period, uint32_t c)
{
    uint8_t b[16] = {RDOF_OPS_SUB_ALIGN};
    rdof_ops_align(b + 1, t_us, period, c, -1);
    d6(m, b, 13);
}

static uint32_t solo_u32(int at) { return solo_d6[at] | solo_d6[at + 1] << 8 | solo_d6[at + 2] << 16 | (uint32_t)solo_d6[at + 3] << 24; }

static void test_split_tx_utc(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {solo_tx_reply, NULL, solo_tune, NULL, solo_now48};
    solo_now = 0;
    CHECK(rdof_sdrmodem_init(&m, &io, 48000, 48000, false) == 0, "init");
    d6(&m, (uint8_t[]){0}, 1);
    CHECK(solo_d6_len == RDOF_OPS_INFO_LEN && rdof_ops_caps(solo_d6, solo_d6_len) == (RDOF_OPS_SCHEDULE | RDOF_OPS_ALIGN) &&
              rdof_ops_guard_ms(solo_d6, solo_d6_len) == 40 && rdof_ops_horizon(solo_d6, solo_d6_len) == 32 &&
              rdof_ops_air_delay_us(solo_d6, solo_d6_len) == 0,
          "INFO: ALIGN and TX_SCHED, 40 ms, 32 slots, air delay unknown");
    d6(&m, (uint8_t[]){1, 2, 0, 0, 0, 0, 0, 1}, 8);
    CHECK(solo_last_result == 4, "the scheduled mode is the TX half's");
    d6(&m, (uint8_t[]){1, 1, 0, 0, 0, 0, 0, 1}, 8);
    CHECK(solo_last_result == 0 && m.role == 1 && m.stream_mode == 1, "TX half, scheduled");
    m.duplex = true, m.mode = RDOF_MODE_DMR, m.tuned = true;
    solo_pull(&m, 48000);
    solo_sched(&m, 1000, 1);
    CHECK(solo_last_result == 2, "TX_SCHED before an ALIGN: result 2");

    /* unkeyed: snapped, counter 1001 at the target */
    const int64_t tpos = solo_now + 5000;
    solo_align(&m, (uint32_t)(tpos * 125 / 6), 30000000, 1001);
    CHECK(solo_last_result == 0 && solo_d6[4] == (RDOF_OPS_SNAPPING | RDOF_OPS_ALIGNED | RDOF_OPS_PERIOD_APPLIED),
          "ALIGN unkeyed: %d flags %02x", solo_last_result, solo_d6[4]);
    solo_pull(&m, solo_now + 4800);
    d6(&m, (uint8_t[]){3}, 1);
    uint32_t c_now = solo_u32(0), t_now = solo_u32(4);
    CHECK(llabs((int64_t)t_now * 48 / 1000 - (tpos + (int64_t)(int32_t)(c_now - 1001) * 1440)) <= 1 &&
              solo_d6[8] == ((c_now & 1) ? 2 : 1),
          "GET_EPOCH: counter %u at %u us", (unsigned)c_now, (unsigned)t_now);

    /* the outcomes */
    solo_sched(&m, c_now + 1, 1);
    CHECK(solo_last_result == 0 && solo_d6[4] == RDOF_SCHED_LATE, "late %d", solo_d6[4]);
    solo_sched(&m, c_now + 40, 1);
    CHECK(solo_d6[4] == RDOF_SCHED_EARLY, "early %d", solo_d6[4]);
    solo_sched(&m, c_now + 5, 1);
    CHECK(solo_d6[4] == RDOF_SCHED_QUEUED && solo_u32(0) == c_now + 5, "queued");
    solo_sched(&m, c_now + 5, 2);
    CHECK(solo_d6[4] == RDOF_SCHED_REPLACED, "replaced");
    for (uint32_t c = c_now + 6; c < c_now + 21; c++)
        solo_sched(&m, c, 3);
    CHECK(solo_d6[4] == RDOF_SCHED_QUEUED, "16 held");
    solo_sched(&m, c_now + 21, 1);
    CHECK(solo_d6[4] == RDOF_SCHED_FULL, "full");
    uint8_t bad[64] = {RDOF_OPS_SUB_TX_SCHED}, burst[RDOF_BURST_BYTES] = {0};
    rdof_ops_schedule(bad + 1, c_now + 22, 1, 0x41, burst);
    bad[5] = (c_now + 22) & 1 ? 1 : 2;
    d6(&m, bad, 40);
    CHECK(solo_last_result == 4, "the wrong slot for its counter: result 4");
    const uint32_t refused = m.refused;
    uint8_t f[48], b[1 + RDOF_BURST_BYTES] = {RDOF_SYNC_DATA | RDOF_DT_CSBK};
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA2, b, sizeof b, f, sizeof f));
    CHECK(m.refused == refused + 1, "DMR_DATA in the scheduled mode: NAK");

    /* keyed by DMR_START as the FIFO mode is: on air in their slots, idle between */
    rdof_sdrmodem_write(&m, (uint8_t[]){0xE0, 0x04, RDOF_MMDVM_DMR_START, 1}, 4);
    solo_pull(&m, solo_now + 48 * 30 * 30);
    CHECK(m.keyed && m.sched_sent == 16 && m.sched_late == 1 && m.idle_bursts > 0, "sent %u late %u idle %u",
          (unsigned)m.sched_sent, (unsigned)m.sched_late, (unsigned)m.idle_bursts);
    d6(&m, (uint8_t[]){6}, 1);
    rdof_ops_status_t st;
    CHECK(solo_d6_len == RDOF_OPS_STATUS_LEN && rdof_ops_status_ext(solo_d6, solo_d6_len, &st) && st.sent == 16 &&
              st.late == 1 && st.early_full == 2 && st.replaced == 1 &&
              st.flags == (RDOF_OPS_ALIGNED | RDOF_OPS_COUNTER_BASE),
          "STATUS: sent, late, early or full, replaced, the ALIGN flags");

    /* keyed: the counter only within 1 ms; beyond, refused either way RadioFoundry answers (2) */
    d6(&m, (uint8_t[]){3}, 1);
    c_now = solo_u32(0), t_now = solo_u32(4);
    solo_align(&m, t_now + 300 + 30000 * 3, 0, c_now + 1003);
    CHECK(solo_last_result == 0 && solo_d6[4] == RDOF_OPS_ALIGNED && abs((int32_t)solo_u32(0) + 300) <= 21 &&
              m.counter_base + (uint32_t)(m.slot_k) - (c_now + 1000) < 40,
          "keyed 0.3 ms: flags %02x phase %d", solo_d6[4], (int)solo_u32(0));
    solo_align(&m, t_now + 2000, 0, c_now);
    CHECK(solo_last_result == 0 && solo_d6[4] == RDOF_OPS_NOT_APPLIED && abs((int32_t)solo_u32(0) + 2000) <= 21,
          "keyed 2 ms: result 0, flag 10, the phase (%d)", (int)solo_u32(0));

    /* a queued burst keys it up ~150 ms ahead; a key-up the queue made ends 1 s after the last */
    rdof_sdrmodem_write(&m, (uint8_t[]){0xE0, 0x04, RDOF_MMDVM_DMR_START, 0}, 4);
    solo_pull(&m, solo_now + 4800);
    CHECK(!m.keyed, "unkeyed by DMR_START 00");
    d6(&m, (uint8_t[]){3}, 1);
    c_now = solo_u32(0);
    solo_sched(&m, c_now + 10, 9);
    solo_pull(&m, solo_now + 480);
    CHECK(!m.keyed, "300 ms ahead: not yet");
    solo_pull(&m, solo_now + 48 * 160);
    CHECK(m.keyed && m.queue_keyed, "keyed by the queue");
    solo_pull(&m, solo_now + 48000 / 2);
    CHECK(m.keyed, "still keyed 0.5 s on");
    for (int i = 0; i < 10; i++) {
        d6(&m, (uint8_t[]){2, 0, 0, 0, 0, 0, 0, 0, 0}, 9);
        solo_pull(&m, solo_now + 4800);
    }
    CHECK(!m.keyed, "unkeyed 1 s after the last");

    /* a retune: snapped back onto the last ALIGN's grid by itself at the next pull */
    const double pos0 = m.align_pos;
    uint8_t fq[9] = {0};
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_FREQ, fq, sizeof fq, f, sizeof f));
    solo_sched(&m, c_now + 400, 1);
    d6(&m, (uint8_t[]){6}, 1);
    CHECK(rdof_ops_status_ext(solo_d6, solo_d6_len, &st) && st.flags == RDOF_OPS_SNAPPING && !m.aligned,
          "retuned: snapping back (0x%02x)", st.flags);
    solo_pull(&m, solo_now + 4800);
    d6(&m, (uint8_t[]){6}, 1);
    CHECK(m.aligned && m.align_pos == pos0 && rdof_ops_status_ext(solo_d6, solo_d6_len, &st) &&
              st.flags == (RDOF_OPS_ALIGNED | RDOF_OPS_COUNTER_BASE),
          "snapped back (0x%02x)", st.flags);
    rdof_sdrmodem_free(&m);
}

/* The split matrix's UTC rows: an SDR TX half aligned by the host (rdof_split_set_utc) over its ALIGN, with either RX
 * half; its slots on the UTC grid unkeyed and keyed, and the RX half's epoch following. */
#define UTC_MINUS_HOST_US (1790000000000000.0 - 1000000000.0)

static void test_pair_utc(int rx_kind)
{
    static pair_t p;
    char name[40];
    snprintf(name, sizeof name, "UTC: SDR TX + %s RX", KIND_NAMES[rx_kind]);
    pair_init(&p, SDR, rx_kind, true);
    rdof_split_set_utc(&p.s, true, UTC_MINUS_HOST_US, 10, 0, true, p.clock);
    uint8_t cfg[20] = {0};
    cfg[3] = RDOF_MODE_DMR;
    cfg[6] = 1;
    upstream(&p, RDOF_MMDVM_SET_CONFIG, cfg, sizeof cfg);
    uint8_t fq[10] = {0};
    for (int i = 0; i < 4; i++)
        fq[1 + i] = (uint8_t)(RXF >> (8 * i)), fq[5 + i] = (uint8_t)(TXF >> (8 * i));
    upstream(&p, RDOF_MMDVM_SET_FREQ, fq, sizeof fq);
    run_to(&p, p.clock + 30);
    rdof_sdrmodem_t *tx = &p.h[0].m;
    const int64_t slot = rdof_mod_slot_samples(&tx->mod);
    double worst = 0;
    int bad_n = 0;
    for (int keyed = 0; keyed < 2; keyed++) {
        if (keyed) {
            const uint8_t on = 1;
            upstream(&p, RDOF_MMDVM_DMR_START, &on, 1);
        }
        for (int i = 0; i < 100; i++) {
            run_to(&p, p.clock + 0.02);
            const long k = tx->slot_k - (tx->keyed ? 1 : 0);
            const double u = host_of(&p.h[0], (double)(tx->base + k * slot)) * 1e6 + UTC_MINUS_HOST_US;
            const double ph = fmod(u, 30000);
            const double e = ph > 15000 ? ph - 30000 : ph;
            worst = fabs(e) > worst ? fabs(e) : worst;
            bad_n += tx->counter_base + (uint32_t)k != rdof_slot_counter(llround(u / 30000));
        }
    }
    CHECK(p.s.align_state == RDOF_ALIGN_LOCKED && tx->keyed && worst < 60 && !bad_n && p.s.epoch_ok,
          "%s: %s, worst %.1f us, %d slots numbered wrong", name, rdof_align_state_name(p.s.align_state), worst, bad_n);
    printf("%s: slots within %.1f us of UTC, unkeyed and keyed\n", name, worst);
    double e;
    int wrong = 0;
    for (int i = 0; i < 20; i++) {
        const int sl = i % 2 ? 1 : 2;
        inject(&p, sl, RDOF_DT_CSBK, slot_time(&p, sl, 0.1, &e));
        frames_t f = take_up(&p);
        int got = 0;
        for (int j = 0; j < f.n; j++)
            if (f.cmds[j] == RDOF_MMDVM_DMR_DATA1 || f.cmds[j] == RDOF_MMDVM_DMR_DATA2)
                got = f.cmds[j];
        wrong += got != (sl == 1 ? RDOF_MMDVM_DMR_DATA1 : RDOF_MMDVM_DMR_DATA2);
    }
    CHECK(!wrong, "%s: %d of 20 inbound on the wrong slot", name, wrong);
    pair_free(&p);
}

#endif

/* ── dual capacity direct mode: two simplex calls on one frequency, one a slot ────────────────────────────────
 *
 * Bursts are built with the TS1 / TS2 direct mode syncs (ETSI TS 102 361-1 9.1.1) and put on air by modulators at
 * the TDMA direct mode timing: one burst a slot every 60 ms, TS2 30 ms after TS1. The SDR receive path must keep the
 * two calls apart; the SDR modem in DCDM, under the repeater's dcdm mode, must send network calls on either slot
 * framed and timed for the channel while it hears the other slot. */

#if RDOF_FEATURE_REPEATER && RDOF_FEATURE_SDR_RECEIVER

#include "rdof/bits.h"
#include "rdof/hblink.h"
#include "rdof/fec.h"
#include "rdof/mssim.h"
#include "rdof/repeater.h"
#include "rdof/sdr/receiver.h"

#define DC_FS 288000
#define DC_CENTER 438025000.0
#define DC_CH 438062500u
#define DC_CHUNK 4608
#define DC_CC 1

static uint64_t ts_voice(int ts) { return ts == 1 ? RDOF_TS1_VOICE : ts == 2 ? RDOF_TS2_VOICE : RDOF_MS_VOICE; }

/* A voice call's bursts on slot ts, direct mode framed (ts 0: a radio to a repeater, MS framed, no slot on the air):
 * `headers` LC headers, nvoice voice bursts, a terminator.
 * Returns the count; controls[] gets each one's DMR_DATA control byte. */
static int dc_call(int ts, uint32_t src, uint32_t dst, int headers, int nvoice, uint8_t (*out)[RDOF_BURST_BYTES],
                   uint8_t *controls)
{
    uint8_t lc9[9], raw[128];
    rdof_group_lc(src, dst, true, 0, lc9);
    rdof_embedded_lc_encode(lc9, raw);
    int n = 0;
    for (int i = 0; i < headers; i++, n++) {
        rdof_lc_burst(lc9, RDOF_DT_VOICE_LC_HEADER, DC_CC, rdof_data_sync(ts_voice(ts)), out[n]);
        controls[n] = RDOF_SYNC_DATA | RDOF_DT_VOICE_LC_HEADER;
    }
    for (int i = 0; i < nvoice; i++, n++) {
        int p = i % 6;
        controls[n] = rdof_silence_burst(p, DC_CC, false, p >= 1 && p <= 4 ? raw + 32 * (p - 1) : NULL, out[n]);
        if (p == 0)
            rdof_set_field(out[n], 108, 48, ts_voice(ts));
    }
    rdof_lc_burst(lc9, RDOF_DT_TERMINATOR_WITH_LC, DC_CC, rdof_data_sync(ts_voice(ts)), out[n]);
    controls[n++] = RDOF_SYNC_DATA | RDOF_DT_TERMINATOR_WITH_LC;
    return n;
}

/* A station: its bursts every 60 ms from first (modulator samples, symbol 0), on the channel. */
static void dc_station(rdof_mod_t *m, int64_t first, uint8_t (*b)[RDOF_BURST_BYTES], int n)
{
    rdof_mod_init(m, DC_FS, (double)DC_CH - DC_CENTER, 4.0, 1.0f, 64, 0);
    const int64_t two = 2 * rdof_mod_slot_samples(m);
    for (int k = 0; k < n; k++)
        rdof_mod_queue_burst(m, first + k * two, b[k], NULL, RDOF_MOD_RAMPS);
}

static uint32_t dc_rng = 777;
static float dc_noise(void)
{
    float s = 0;
    for (int i = 0; i < 4; i++) {
        dc_rng = dc_rng * 1664525u + 1013904223u;
        s += (float)(dc_rng >> 8) / 16777216.0f - 0.5f;
    }
    return s * 1.732f;
}

/* The SDR receive path (an sdr box's channel): two DCDM calls at once, from two radios, as two calls, each with
 * its own HBlink4 stream on its slot. */
typedef struct {
    int starts[3], ends[3], json_other;
    int dmrd[3], voice[3];
    uint32_t stream[3];
    bool stream_mixed;
    int family[3][RDOF_FAMILY_COUNT];
} dcrx_t;

static void dcrx_json(void *ctx, const char *ch, const char *json)
{
    dcrx_t *d = ctx;
    int slot = strstr(json, "\"slot\":1") ? 1 : strstr(json, "\"slot\":2") ? 2 : 0;
    if (strstr(json, "\"action\":\"start\""))
        d->starts[slot]++;
    else if (strstr(json, "\"action\":\"end\""))
        d->ends[slot]++;
    else if (strstr(json, "\"action\":\"lost\"") || strstr(json, "late_entry"))
        d->json_other++;
}

static void dcrx_send(void *ctx, const uint8_t *p, size_t n)
{
    dcrx_t *d = ctx;
    if (n != RDOF_DMRD_LEN || memcmp(p, "DMRD", 4))
        return;
    int slot = p[15] & 0x80 ? 2 : 1;
    uint32_t sid = (uint32_t)p[16] << 24 | (uint32_t)p[17] << 16 | (uint32_t)p[18] << 8 | p[19];
    if (d->dmrd[slot] && d->stream[slot] != sid)
        d->stream_mixed = true;
    d->stream[slot] = sid;
    d->dmrd[slot]++;
    if ((p[15] & 0x30) != 0x20)
        d->voice[slot]++;
}

static uint32_t dcrx_rand(void *ctx)
{
    static uint32_t x = 1;
    return x += 0x9E3779B9u;
}

static void dcrx_burst(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    dcrx_t *d = ctx;
    if (b->b.dt != RDOF_DT_IDLE && b->b.slot >= 1 && b->b.slot <= 2)
        d->family[b->b.slot][b->b.family]++;
}

static void test_dcdm_receive(void)
{
    static dcrx_t d;
    static rdof_sdr_rx_t rx;
    static rdof_hb_sink_t hb;
    memset(&d, 0, sizeof d);
    rdof_hb_sink_init(&hb, 4242);
    hb.send = dcrx_send;
    hb.rand32 = dcrx_rand;
    hb.ctx = &d;
    const rdof_sink_t js = {.on_json = dcrx_json, .ctx = &d};
    const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
    const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 2};
    CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, &js, 0) == 0, "receiver");
    rdof_sink_t hs = rdof_hb_sink_as_sink(&hb);
    CHECK(rdof_sdr_rx_add_sink(&rx, 0, &hs), "hb sink");
    rx.on_burst = dcrx_burst;
    rx.burst_ctx = &d;

    static uint8_t a[40][RDOF_BURST_BYTES], b[40][RDOF_BURST_BYTES], ca[40], cb[40];
    const int na = dc_call(1, 9990011, 91, 3, 18, a, ca), nb = dc_call(2, 9990012, 92, 3, 12, b, cb);
    static rdof_mod_t ma, mb;
    const int64_t slot = DC_FS * 30 / 1000;
    dc_station(&ma, DC_FS / 10, a, na);                    /* TS1 from 0.1 s */
    dc_station(&mb, DC_FS / 10 + slot + 4 * 2 * slot, b, nb); /* TS2 30 ms off it, four bursts later */
    static rdof_cf_t ia[DC_CHUNK], ib[DC_CHUNK];
    for (int c = 0; c < (int)(2.5 * DC_FS / DC_CHUNK); c++) {
        rdof_mod_iq(&ma, ia, DC_CHUNK);
        rdof_mod_iq(&mb, ib, DC_CHUNK);
        for (int i = 0; i < DC_CHUNK; i++) {
            ia[i].re = 0.5f * ia[i].re + 0.3f * ib[i].re + 0.02f * dc_noise(); /* the other radio 4 dB weaker */
            ia[i].im = 0.5f * ia[i].im + 0.3f * ib[i].im + 0.02f * dc_noise();
        }
        rdof_sdr_rx_process(&rx, ia, DC_CHUNK);
    }
    CHECK(d.starts[1] == 1 && d.ends[1] == 1 && d.starts[2] == 1 && d.ends[2] == 1 && !d.starts[0] && !d.json_other,
          "two calls, one a slot: starts %d %d, ends %d %d, other %d", d.starts[1], d.starts[2], d.ends[1], d.ends[2],
          d.json_other);
    CHECK(d.family[1][RDOF_FAMILY_TS1] == na && d.family[2][RDOF_FAMILY_TS2] == nb && !d.family[1][RDOF_FAMILY_TS2] &&
              !d.family[2][RDOF_FAMILY_TS1],
          "every burst on its slot: TS1 %d of %d, TS2 %d of %d", d.family[1][RDOF_FAMILY_TS1], na,
          d.family[2][RDOF_FAMILY_TS2], nb);
    CHECK(d.voice[1] == 18 && d.voice[2] == 12 && d.dmrd[1] >= na && d.dmrd[2] >= nb && !d.stream_mixed &&
              d.stream[1] != d.stream[2],
          "HBlink4: %d / %d DMRD, %d / %d voice, own streams %d", d.dmrd[1], d.dmrd[2], d.voice[1], d.voice[2],
          !d.stream_mixed);
    rdof_mod_free(&ma);
    rdof_mod_free(&mb);
    rdof_sdr_rx_free(&rx);
}

/* A repeater's inbound (MS framed: no slot on the air) from two radios at once, one 22 dB under the other and each
 * timed from the outbound its own way: the weaker one's bursts a little off the other's grid (a DB25-D came 0.5 ms
 * early, and 3.2 ms off was seen). Its syncs go on the other slot by their timing, not the frequency's slot, where
 * the stronger call would drop them as a leak. */
static void test_ms_two_radios(void)
{
    static const double off_ms[] = {-0.6, 3.2};
    for (int o = 0; o < 2; o++) {
        static dcrx_t d;
        static rdof_sdr_rx_t rx;
        memset(&d, 0, sizeof d);
        const rdof_sink_t js = {.on_json = dcrx_json, .ctx = &d};
        const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
        const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 1};
        CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, &js, 0) == 0, "receiver");
        rx.on_burst = dcrx_burst;
        rx.burst_ctx = &d;
        static uint8_t a[40][RDOF_BURST_BYTES], b[40][RDOF_BURST_BYTES], ca[40], cb[40];
        const int na = dc_call(0, 9990011, 91, 3, 24, a, ca), nb = dc_call(0, 9990012, 92, 3, 12, b, cb);
        static rdof_mod_t ma, mb;
        const int64_t slot = DC_FS * 30 / 1000;
        dc_station(&ma, DC_FS / 10, a, na);
        dc_station(&mb, DC_FS / 10 + slot + llround(off_ms[o] * DC_FS / 1000) + 4 * 2 * slot, b, nb);
        static rdof_cf_t ia[DC_CHUNK], ib[DC_CHUNK];
        dc_rng = 777;
        for (int c = 0; c < (int)(2.5 * DC_FS / DC_CHUNK); c++) {
            rdof_mod_iq(&ma, ia, DC_CHUNK);
            rdof_mod_iq(&mb, ib, DC_CHUNK);
            for (int i = 0; i < DC_CHUNK; i++) {
                ia[i].re = 0.5f * ia[i].re + 0.04f * ib[i].re + 0.004f * dc_noise(); /* 22 dB weaker */
                ia[i].im = 0.5f * ia[i].im + 0.04f * ib[i].im + 0.004f * dc_noise();
            }
            rdof_sdr_rx_process(&rx, ia, DC_CHUNK);
        }
        CHECK(d.starts[1] == 1 && d.ends[1] == 1 && d.starts[2] == 1 && d.ends[2] == 1 && !d.json_other,
              "%+.1f ms: two calls, one a slot: starts %d %d, ends %d %d, other %d", off_ms[o], d.starts[1], d.starts[2],
              d.ends[1], d.ends[2], d.json_other);
        CHECK(d.family[1][RDOF_FAMILY_MS] == na && d.family[2][RDOF_FAMILY_MS] == nb,
              "%+.1f ms: every burst on its slot: %d of %d, %d of %d", off_ms[o], d.family[1][RDOF_FAMILY_MS], na,
              d.family[2][RDOF_FAMILY_MS], nb);
        rdof_mod_free(&ma);
        rdof_mod_free(&mb);
        rdof_sdr_rx_free(&rx);
    }
}

/* The SDR modem on its own: DCDM asked for and offered, both slots' space, slot 1 data taken. */
typedef struct {
    rdof_sdrmodem_t m;
    rdof_modem_t client;
    rdof_radio_t radio;
    double t;
    int naks;
} dcm_t;

static void dcm_reply(void *ctx, const uint8_t *f, size_t n) { rdof_modem_feed(&((dcm_t *)ctx)->client, f, n); }
static int dcm_channel(void *ctx, uint32_t hz) { return hz == DC_CH ? 0 : -1; }
static bool dcm_tune(void *ctx, uint32_t hz, double *off)
{
    *off = (double)hz - DC_CENTER;
    return fabs(*off) < DC_FS * 0.4;
}
static bool dcm_write(void *ctx, const uint8_t *d, size_t n)
{
    rdof_sdrmodem_write(&((dcm_t *)ctx)->m, d, n);
    return true;
}
static bool dcm_wait(void *ctx, int ms) { return ((dcm_t *)ctx)->client.reply_ready; }
static double dcm_clock(void *ctx) { return ((dcm_t *)ctx)->t; }
static void dcm_sleep(void *ctx, int ms) { ((dcm_t *)ctx)->t += ms / 1e3; }
static void dcm_nak(void *ctx, uint8_t cmd, int err) { ((dcm_t *)ctx)->naks++; }

static void dcm_init(dcm_t *x)
{
    memset(x, 0, sizeof *x);
    const rdof_sdrmodem_io_t io = {dcm_reply, dcm_channel, dcm_tune, x, NULL};
    CHECK(rdof_sdrmodem_init(&x->m, &io, DC_FS, DC_FS, false) == 0, "init");
    const rdof_modem_port_t port = {dcm_write, dcm_wait, NULL, dcm_clock, dcm_sleep, x};
    rdof_modem_init(&x->client, &port);
    x->client.on_nak = dcm_nak;
    x->client.cb_ctx = x;
    CHECK(rdof_modem_start(&x->client, 1), "version");
    rdof_radio_init(&x->radio, &x->client, rdof_radio_detect(x->client.version));
}

/* The confirmed-data responder (rdof/mssim.h) on the modem's own clock: a station's confirmed packet (header, two
 * blocks), the answer placed one slot after the last block (rdof_sdrmodem_place48) and heard there, back to the
 * sample, in the other phase of the channel; then a SACK two slots after, its block 60 ms behind it. */
static struct {
    rdof_sdrmodem_t *m;
    rdof_mssim_t s;
    int n;
    int64_t pos[8];
    int dt[8], cls[8];
} MA;

static void ma_burst(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    rdof_sdrmodem_heard(MA.m, c, b);
    rdof_mssim_heard(&MA.s, &b->b, b->position);
    if (b->b.dt == RDOF_DT_IDLE || MA.n >= 8)
        return;
    rdof_data_header_t h;
    rdof_decode_data_header(b->b.burst, &h);
    MA.cls[MA.n] = b->b.dt == RDOF_DT_DATA_HEADER && h.dpf == RDOF_DPF_RESPONSE ? h.response_class : -1;
    MA.dt[MA.n] = b->b.dt;
    MA.pos[MA.n++] = b->position;
}

static bool ma_send(void *ctx, int64_t at48, const uint8_t burst[33], int64_t *placed)
{
    return rdof_sdrmodem_place48(MA.m, at48, burst, placed);
}

static void ma_packet(uint8_t (*b)[RDOF_BURST_BYTES])
{
    const uint64_t sync = rdof_data_sync(RDOF_MS_VOICE);
    uint8_t d[12] = {0x40 | RDOF_DPF_CONFIRMED, 4 << 4};
    rdof_put_be24(d + 2, 7654321);
    rdof_put_be24(d + 5, 1234567);
    d[8] = 0x80 | 2;
    d[9] = 3 << 4;
    const uint16_t crc = rdof_crc16_ccitt(d, 10) ^ RDOF_MASK_DATA_HEADER;
    d[10] = (uint8_t)(crc >> 8), d[11] = (uint8_t)crc;
    rdof_data_burst(d, RDOF_DT_DATA_HEADER, DC_CC, sync, b[0]);
    for (int k = 0; k < 2; k++) {
        uint8_t e[12];
        for (int i = 0; i < 12; i++)
            e[i] = (uint8_t)(0x11 * (i + k));
        e[0] = (uint8_t)(k << 1);
        rdof_data_burst(e, RDOF_DT_RATE_12, DC_CC, sync, b[1 + k]);
    }
}

static int64_t ma_late; /* the modem's tx_late48: this simulation's transmit path is on time, so an answer lands that early */

static void ma_run(const char *profile, int64_t *end48)
{
    static dcm_t x;
    static rdof_sdr_rx_t rx;
    static rdof_mod_t st;
    static uint8_t b[3][RDOF_BURST_BYTES];
    static rdof_cf_t iq[DC_CHUNK], o[DC_CHUNK];
    dcm_init(&x);
    CHECK(rdof_radio_tune(&x.radio, DC_CH, DC_CC, 100) && !x.m.dcdm, "simplex");
    x.m.tx_late48 = ma_late;
    memset(&MA, 0, sizeof MA);
    MA.m = &x.m;
    rdof_mssim_profile_t p;
    char err[96];
    CHECK(rdof_mssim_parse(profile, strlen(profile), &p, err, sizeof err), "profile: %s", err);
    rdof_mssim_init(&MA.s, ma_send, NULL);
    rdof_mssim_arm(&MA.s, &p);
    const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
    const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 1};
    CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, NULL, 0) == 0, "receiver");
    rx.on_burst = ma_burst;
    ma_packet(b);
    dc_station(&st, DC_FS / 5, b, 3);
    dc_rng = 778;
    for (int c = 0; c < (int)(1.0 * DC_FS / DC_CHUNK); c++) {
        rdof_mssim_poll(&MA.s, rdof_sdrmodem_tx_frontier48(&x.m), 1440);
        rdof_sdrmodem_pull_iq(&x.m, rx.samples, iq, DC_CHUNK);
        rdof_mod_iq(&st, o, DC_CHUNK);
        for (int i = 0; i < DC_CHUNK; i++) {
            iq[i].re = 0.5f * iq[i].re + 0.4f * o[i].re + 0.02f * dc_noise();
            iq[i].im = 0.5f * iq[i].im + 0.4f * o[i].im + 0.02f * dc_noise();
        }
        rdof_sdr_rx_process(&rx, iq, DC_CHUNK);
    }
    *end48 = MA.n >= 3 ? MA.pos[2] : -1;
    rdof_mod_free(&st);
    rdof_sdr_rx_free(&rx);
    rdof_sdrmodem_free(&x.m);
}

static void test_mssim_air(void)
{
    int64_t end;
    ma_run("{\"answer\":\"ack\",\"slots\":1}", &end);
    CHECK(MA.n == 4 && MA.cls[3] == 0, "the packet and an ACK heard: %d bursts", MA.n);
    if (MA.n == 4) {
        CHECK(MA.pos[1] - MA.pos[0] == 2880 && MA.pos[2] - MA.pos[1] == 2880, "the station's bursts 60 ms apart");
        CHECK(llabs(MA.pos[3] - (end + 1440)) <= 2, "ACK one slot after the last block: %lld",
              (long long)(MA.pos[3] - end));
        CHECK(MA.s.log[0].sent && llabs(MA.s.log[0].placed48 - MA.pos[3]) <= 2, "heard where placed: %lld",
              (long long)(MA.s.log[0].placed48 - MA.pos[3]));
        printf("responder on air: ACK heard %lld samples after the last block, %lld from its place\n",
               (long long)(MA.pos[3] - end), (long long)(MA.pos[3] - MA.s.log[0].placed48));
    }
    ma_run("{\"answer\":\"sack\",\"slots\":2,\"resend\":[1]}", &end);
    CHECK(MA.n == 5 && MA.cls[3] == 2 && MA.dt[4] == RDOF_DT_RATE_12, "the packet and a SACK heard: %d bursts", MA.n);
    if (MA.n == 5)
        CHECK(llabs(MA.pos[3] - (end + 2880)) <= 2 && MA.pos[4] - MA.pos[3] == 2880, "SACK two slots after: %lld",
              (long long)(MA.pos[3] - end));
    ma_late = 33; /* a front end's known path delay: the answer leaves that much sooner */
    ma_run("{\"answer\":\"ack\",\"slots\":1}", &end);
    ma_late = 0;
    CHECK(MA.n == 4 && llabs(MA.pos[3] - (end + 1440 - 33)) <= 2, "ACK 33 samples sooner: %d bursts, %lld", MA.n,
          (long long)(MA.pos[3] - end));
}

static void test_dcdm_modem(void)
{
    static dcm_t x;
    dcm_init(&x);
    CHECK(rdof_dcdm_capable(x.client.version) && rdof_radio_detect(x.client.version) == RDOF_RADIO_MMDVM_HS,
          "offered: %s", x.client.version);
    uint8_t b[RDOF_BURST_BYTES] = {0};
    /* plain simplex: no slot 1 */
    CHECK(rdof_radio_tune(&x.radio, DC_CH, DC_CC, 100) && !x.m.dcdm, "simplex");
    rdof_modem_write_dmr(&x.client, RDOF_SYNC_DATA | RDOF_DT_CSBK, b, 1);
    CHECK(x.naks == 1 && x.m.qn[0] == 0, "slot 1 refused in plain simplex");
    rdof_mmdvm_status_t st;
    CHECK(rdof_modem_status(&x.client, &st) && st.space1 == 10, "slot 1 space the constant: %d", st.space1);
    /* DCDM */
    CHECK(rdof_radio_tune_dcdm(&x.radio, DC_CH, DC_CC, 100) && x.m.dcdm && !x.m.duplex, "dcdm: %s", x.client.error);
    rdof_modem_write_dmr(&x.client, RDOF_SYNC_DATA | RDOF_DT_CSBK, b, 1);
    rdof_modem_write_dmr(&x.client, RDOF_SYNC_DATA | RDOF_DT_CSBK, b, 1);
    rdof_modem_write_dmr(&x.client, RDOF_SYNC_DATA | RDOF_DT_CSBK, b, 2);
    CHECK(x.naks == 1 && x.m.qn[0] == 2 && x.m.qn[1] == 1, "both slots taken: %d %d", x.m.qn[0], x.m.qn[1]);
    CHECK(rdof_modem_status(&x.client, &st) && st.space1 == RDOF_SDRMODEM_QUEUE - 2 &&
              st.space == RDOF_SDRMODEM_QUEUE - 1 && st.transmitting,
          "both slots' space: %d %d", st.space1, st.space);
    rdof_modem_dmr_abort(&x.client, 1);
    CHECK(x.m.qn[0] == 0 && x.m.qn[1] == 1, "DMR_ABORT 1 drops slot 1 only");
    /* heard: labeled by sync */
    rdof_sdr_burst_t h;
    memset(&h, 0, sizeof h);
    h.b.dt = RDOF_DT_CSBK;
    const rdof_family_t fams[3] = {RDOF_FAMILY_TS1, RDOF_FAMILY_TS2, RDOF_FAMILY_MS};
    for (int k = 0; k < 3; k++) {
        h.b.family = fams[k];
        h.b.slot = k == 0 ? 1 : 2;
        h.position = 100000 + 2880 * k;
        uint32_t before = x.m.rx_bursts;
        int i = k == 0 ? 0 : 1;
        int64_t last = x.m.last48[i];
        rdof_sdrmodem_heard(&x.m, 0, &h);
        CHECK(x.m.rx_bursts == before + 1 && x.m.last48[i] != last, "%s up on slot %d", rdof_family_name(fams[k]),
              i + 1);
    }
    CHECK(x.m.dc_timed && x.m.dc_timings == 2, "timing from TS1 / TS2 bursts, not MS: %u", (unsigned)x.m.dc_timings);
    /* back to plain simplex: slot 1 refused again */
    CHECK(rdof_radio_tune(&x.radio, DC_CH, DC_CC, 100) && !x.m.dcdm, "simplex again");
    rdof_modem_write_dmr(&x.client, RDOF_SYNC_DATA | RDOF_DT_CSBK, b, 1);
    CHECK(x.naks == 2, "slot 1 refused");
    rdof_sdrmodem_free(&x.m);
}

/* End to end: the repeater in dcdm mode over the SDR modem; what it sends goes on air into the receiver with other
 * radios' DCDM calls, and what the receiver hears goes back to the modem. */
typedef struct {
    dcm_t x;
    rdof_repeater_t r;
    rdof_sdr_rx_t rx;
    int up[3], up_bursts[3][64];
    uint8_t up_b[3][64][RDOF_BURST_BYTES];
    int64_t on_air[3][64]; /* positions the receiver heard, by the slot it said */
    int n_air[3], fam_air[3][RDOF_FAMILY_COUNT];
    int tx_starts, tx_ends;
} dce_t;

static void dce_rx(void *ctx, int slot, uint8_t control, const uint8_t *burst, int rssi)
{
    rdof_repeater_heard(&((dce_t *)ctx)->r, slot, control, burst, rssi);
}
static void dce_lost(void *ctx, int slot) { rdof_repeater_lost(&((dce_t *)ctx)->r, slot); }
static void dce_nak(void *ctx, uint8_t cmd, int err) { rdof_repeater_nak(&((dce_t *)ctx)->r, cmd, err); }
static void dce_hear(void *ctx, int slot, uint8_t control, const uint8_t *burst, double dbm, int cc, uint32_t freq)
{
    dce_t *e = ctx;
    if (slot >= 1 && slot <= 2 && e->up[slot] < 64)
        memcpy(e->up_b[slot][e->up[slot]], burst, RDOF_BURST_BYTES);
    if (slot >= 0 && slot <= 2)
        e->up[slot]++;
}
static void dce_on_tx(void *ctx, const char *action, const rdof_tx_call_info_t *c, double d)
{
    dce_t *e = ctx;
    if (!strcmp(action, "start"))
        e->tx_starts++;
    else
        e->tx_ends++;
}
static double dce_clock(void *ctx) { return ((dce_t *)ctx)->x.t; }
static void dce_burst(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    dce_t *e = ctx;
    rdof_sdrmodem_heard(&e->x.m, c, b);
    if (b->b.dt == RDOF_DT_IDLE || b->b.slot < 1 || b->b.slot > 2)
        return;
    if (e->n_air[b->b.slot] < 64)
        e->on_air[b->b.slot][e->n_air[b->b.slot]] = b->position;
    e->n_air[b->b.slot]++;
    e->fam_air[b->b.slot][b->b.family]++;
}
static bool dce_muted(void *ctx, int64_t p) { return rdof_sdrmodem_muted_at(&((dce_t *)ctx)->x.m, p); }

static void dce_net_call(dce_t *e, uint32_t sid, int slot, uint32_t src, uint32_t dst, int nvoice)
{
    static uint8_t b[40][RDOF_BURST_BYTES], c[40];
    int n = dc_call(slot, src, dst, 1, nvoice, b, c); /* as HBlink4 relays it: one header */
    for (int i = 0; i < n; i++) {
        rdof_net_burst_t nb = {.control = c[i], .terminator = i == n - 1, .src = src, .dst = dst, .group = true,
                               .slot = slot, .seq = (uint8_t)i};
        nb.stream_id[0] = (uint8_t)(sid >> 24), nb.stream_id[1] = (uint8_t)(sid >> 16);
        nb.stream_id[2] = (uint8_t)(sid >> 8), nb.stream_id[3] = (uint8_t)sid;
        memcpy(nb.burst, b[i], RDOF_BURST_BYTES);
        rdof_repeater_on_burst(&e->r, &nb);
    }
}

static dce_t *dce_new(void)
{
    static dce_t e;
    memset(&e, 0, sizeof e);
    dcm_init(&e.x);
    e.x.client.on_rx = dce_rx;
    e.x.client.on_lost = dce_lost;
    e.x.client.on_nak = dce_nak;
    e.x.client.cb_ctx = &e;
    rdof_repeater_init(&e.r, &e.x.radio, 4243, DC_CH, DC_CH, DC_CC);
    rdof_repeater_set_dcdm(&e.r);
    e.r.clock = dce_clock;
    e.r.on_tx = dce_on_tx;
    e.r.receiver.hear = dce_hear;
    e.r.receiver.ctx = &e;
    e.r.ctx = &e;
    const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
    const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 2};
    CHECK(rdof_sdr_rx_init(&e.rx, &rc, &ch, 1, NULL, 0) == 0, "receiver");
    e.rx.on_burst = dce_burst;
    e.rx.muted = dce_muted;
    e.rx.burst_ctx = &e;
    CHECK(rdof_repeater_start(&e.r) && e.x.m.dcdm, "start: %s", e.x.client.error);
    return &e;
}

/* Runs s seconds: the repeater polled every chunk (16 ms), the modem's and the stations' signals into the receiver.
 * net_at: when to call net(e) (once), -1 never. */
static void dce_run(dce_t *e, rdof_mod_t *st, int nst, double s, double net_at, void (*net)(dce_t *))
{
    static rdof_cf_t iq[DC_CHUNK], o[DC_CHUNK];
    const int chunks = (int)(s * DC_FS / DC_CHUNK);
    for (int c = 0; c < chunks; c++) {
        if (net && net_at >= 0 && e->x.t >= net_at) {
            net(e);
            net_at = -1;
        }
        CHECK(rdof_repeater_poll(&e->r), "poll");
        rdof_sdrmodem_pull_iq(&e->x.m, e->rx.samples, iq, DC_CHUNK);
        for (int i = 0; i < DC_CHUNK; i++)
            iq[i].re *= 0.5f, iq[i].im *= 0.5f;
        for (int k = 0; k < nst; k++) {
            rdof_mod_iq(&st[k], o, DC_CHUNK);
            for (int i = 0; i < DC_CHUNK; i++)
                iq[i].re += 0.4f * o[i].re, iq[i].im += 0.4f * o[i].im;
        }
        for (int i = 0; i < DC_CHUNK; i++)
            iq[i].re += 0.02f * dc_noise(), iq[i].im += 0.02f * dc_noise();
        rdof_sdr_rx_process(&e->rx, iq, DC_CHUNK);
        e->x.t += (double)DC_CHUNK / DC_FS;
    }
}

static void dce_free(dce_t *e)
{
    rdof_sdr_rx_free(&e->rx);
    rdof_sdrmodem_free(&e->x.m);
}

static int dce_count(dce_t *e, int slot, const uint8_t (*b)[RDOF_BURST_BYTES], int n)
{
    int k = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < e->up[slot] && j < 64; j++)
            if (!memcmp(e->up_b[slot][j], b[i], RDOF_BURST_BYTES)) {
                k++;
                break;
            }
    return k;
}

/* Every position in a (slot sa) is 30 ms (1440 at 48 kS/s) off one in b, within 2 samples, mod 60 ms. */
static bool interleaved(const int64_t *a, int na, const int64_t *b, int nb)
{
    if (!na || !nb)
        return false;
    for (int i = 0; i < na; i++) {
        int64_t d = ((a[i] - b[0]) % 2880 + 2880) % 2880;
        if (llabs(d - 1440) > 2)
            return false;
    }
    return true;
}

static void net_ts1(dce_t *e) { dce_net_call(e, 0xDC01, 1, 9990021, 93, 12); }
static void net_both(dce_t *e)
{
    dce_net_call(e, 0xDC02, 1, 9990022, 94, 12);
    dce_net_call(e, 0xDC03, 2, 9990023, 95, 12);
}

static void test_dcdm_e2e(void)
{
    /* 1. A radio on TS2 (RF up) while the network sends on TS1 (down), on its timing */
    dce_t *e = dce_new();
    static uint8_t b[40][RDOF_BURST_BYTES], c[40];
    const int nb = dc_call(2, 9990031, 96, 3, 30, b, c);
    rdof_mod_t st[2];
    dc_station(&st[0], DC_FS / 20 + 1234, b, nb); /* from 50 ms, on a timing of its own */
    dce_run(e, st, 1, 3.4, 0.3, net_ts1);
    CHECK(dce_count(e, 2, (const uint8_t(*)[RDOF_BURST_BYTES])b, nb) == nb && e->up[1] == 0 && e->up[0] == 0,
          "RF up: %d of %d bursts on slot 2, %d on slot 1", dce_count(e, 2, (const uint8_t(*)[RDOF_BURST_BYTES])b, nb),
          nb, e->up[1]);
    CHECK(e->fam_air[1][RDOF_FAMILY_TS1] == 8 + 12 + 3 && e->fam_air[1][RDOF_FAMILY_TS2] == 0,
          "network down on TS1: %d bursts (headers 8, voice 12, terminators 3)", e->fam_air[1][RDOF_FAMILY_TS1]);
    CHECK(e->x.m.muted == (uint32_t)e->fam_air[1][RDOF_FAMILY_TS1], "ours muted: %u", (unsigned)e->x.m.muted);
    CHECK(interleaved(e->on_air[1], e->n_air[1] < 64 ? e->n_air[1] : 64, e->on_air[2], 1),
          "TS1 30 ms off the radio's TS2");
    CHECK(e->tx_starts == 1 && e->tx_ends == 1 && e->x.m.dc_timings >= 1, "one TX call, timing heard");
    rdof_mod_free(&st[0]);
    dce_free(e);

    /* 2. The network on both slots at once, nothing on RF: both on air, 30 ms apart */
    e = dce_new();
    dce_run(e, NULL, 0, 2.0, 0.1, net_both);
    CHECK(e->fam_air[1][RDOF_FAMILY_TS1] == 23 && e->fam_air[2][RDOF_FAMILY_TS2] == 23 && !e->up[1] && !e->up[2],
          "both down: TS1 %d, TS2 %d, up %d %d", e->fam_air[1][RDOF_FAMILY_TS1], e->fam_air[2][RDOF_FAMILY_TS2], e->up[1],
          e->up[2]);
    CHECK(interleaved(e->on_air[1], e->n_air[1] < 64 ? e->n_air[1] : 64, e->on_air[2], 1), "TS1 and TS2 30 ms apart");
    CHECK(e->tx_starts == 2 && e->tx_ends == 2, "two TX calls: %d %d", e->tx_starts, e->tx_ends);
    dce_free(e);

    /* 3. Two radios, one a slot: both up on their own slots; the network refused both slots meanwhile (R8.2) */
    e = dce_new();
    static uint8_t a[40][RDOF_BURST_BYTES], ca[40];
    const int na = dc_call(1, 9990041, 97, 3, 24, a, ca);
    const int64_t slot = DC_FS * 30 / 1000;
    dc_station(&st[0], DC_FS / 20, a, na);
    dc_station(&st[1], DC_FS / 20 + 3 * slot, b, nb);
    dce_run(e, st, 2, 3.4, 0.6, net_both);
    CHECK(dce_count(e, 1, (const uint8_t(*)[RDOF_BURST_BYTES])a, na) == na &&
              dce_count(e, 2, (const uint8_t(*)[RDOF_BURST_BYTES])b, nb) == nb,
          "both up: %d of %d, %d of %d", dce_count(e, 1, (const uint8_t(*)[RDOF_BURST_BYTES])a, na), na,
          dce_count(e, 2, (const uint8_t(*)[RDOF_BURST_BYTES])b, nb), nb);
    CHECK(e->tx_starts == 0 && e->x.m.tx_bursts == 0, "nothing sent over them: %d calls, %u bursts", e->tx_starts,
          (unsigned)e->x.m.tx_bursts);
    printf("dcdm: two radios up on TS1 and TS2 (%d and %d bursts), the network down on TS1 beside RF TS2 and on both "
           "slots at once, 30 ms apart, ours muted\n",
           dce_count(e, 1, (const uint8_t(*)[RDOF_BURST_BYTES])a, na),
           dce_count(e, 2, (const uint8_t(*)[RDOF_BURST_BYTES])b, nb));
    rdof_mod_free(&st[0]);
    rdof_mod_free(&st[1]);
    dce_free(e);
}

/* bench_tx outbound (bench_tx.c): the TX half keyed by rdof_sdrmodem_outbound_frames, its signal into the receiver.
 * BS idle bursts on both slots every 30 ms (1440 samples at 48 kS/s), the slot from the CACH alternating from the
 * key-up's first slot, AT 0, the slot clock steady (no skips); DMR_START 00 unkeys; a front end that skips samples
 * mid key-up is a skip, counted with the slots lost. */
static struct {
    int n;
    int64_t pos[256];
    int slot[256], dt[256], cc[256], fam[256];
} obr;

static void ob_burst(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    if (obr.n < 256) {
        obr.pos[obr.n] = b->position, obr.slot[obr.n] = b->b.slot, obr.dt[obr.n] = b->b.dt;
        obr.cc[obr.n] = b->b.cc, obr.fam[obr.n] = b->b.family;
    }
    obr.n++;
}

static void ob_run(rdof_sdrmodem_t *m, rdof_sdr_rx_t *rx, double s, int64_t jump)
{
    static rdof_cf_t iq[DC_CHUNK];
    for (int c = 0; c < (int)(s * DC_FS / DC_CHUNK); c++) {
        rdof_sdrmodem_pull_iq(m, rx->samples + (c >= 10 ? jump : 0), iq, DC_CHUNK);
        for (int i = 0; i < DC_CHUNK; i++)
            iq[i].re = 0.5f * iq[i].re + 0.02f * dc_noise(), iq[i].im = 0.5f * iq[i].im + 0.02f * dc_noise();
        rdof_sdr_rx_process(rx, iq, DC_CHUNK);
    }
}

static void test_outbound(void)
{
    static rdof_sdrmodem_t m;
    static rdof_sdr_rx_t rx;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, dcm_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, DC_FS, DC_FS, false) == 0, "init");
    const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
    const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 2};
    CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, NULL, 0) == 0, "receiver");
    rx.on_burst = ob_burst;
    memset(&obr, 0, sizeof obr);
    uint8_t f[160];
    const size_t n = rdof_sdrmodem_outbound_frames(DC_CH, DC_CC, 0, 25, 15, f, sizeof f);
    CHECK(n > 0 && rdof_sdrmodem_outbound_frames(DC_CH, DC_CC, 0, 25, 15, f, 20) == 0, "the frames: %zu bytes", n);
    rdof_sdrmodem_write(&m, f, n);
    CHECK(m.role == 1 && m.duplex && m.keyed && m.tuned && m.mode == RDOF_MODE_DMR && m.cc == DC_CC &&
              m.lease_s == 25 && m.max_key48 == 20 * 48000, "a keyed TX half: role %d duplex %d keyed %d lease %d",
          m.role, m.duplex, m.keyed, m.lease_s);
    ob_run(&m, &rx, 2.0, 0);
    bool idle = obr.n >= 60, steady = true, alternate = true;
    for (int i = 0; i < obr.n && i < 256; i++) {
        idle &= obr.dt[i] == RDOF_DT_IDLE && obr.cc[i] == DC_CC && obr.fam[i] == RDOF_FAMILY_BS;
        if (i) {
            steady &= llabs(obr.pos[i] - obr.pos[i - 1] - 1440) <= 1;
            alternate &= obr.slot[i] == 3 - obr.slot[i - 1];
        }
    }
    CHECK(idle, "%d bursts heard, every one a BS idle burst on cc %d", obr.n, DC_CC);
    CHECK(steady && alternate, "30 ms apart (%lld), the slot alternating from the CACH",
          obr.n > 1 ? (long long)(obr.pos[1] - obr.pos[0]) : 0LL);
    CHECK(m.key_k >= 0 && obr.n && obr.slot[0] == (int)(m.key_k & 1) + 1 && m.slot_skips == 0 &&
              rdof_sdrmodem_at(&m) == 0, "the first slot %ld (TS%d heard first), %u skips, AT %d", m.key_k,
          obr.n ? obr.slot[0] : 0, (unsigned)m.slot_skips, rdof_sdrmodem_at(&m));
    /* slot k's burst has its sync center at base + k * slot + 120 + 655 at 48 kS/s (bench_tx.c's records); the
     * receiver's position is symbol 0's peak plus the FM filter's delay and the channel filter's (8 samples here) */
    const int64_t k0 = m.key_k, at0 = (m.base + k0 * rdof_mod_slot_samples(&m.mod)) * 48000 / DC_FS + 120;
    CHECK(obr.n && obr.pos[0] - at0 - RDOF_FM_DELAY >= 0 && obr.pos[0] - at0 - RDOF_FM_DELAY <= 12,
          "the first burst heard at %lld, queued at %lld", (long long)obr.pos[0], (long long)at0);
    /* unkeyed: nothing more */
    const uint8_t off = 0;
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_START, &off, 1, f, sizeof f));
    ob_run(&m, &rx, 0.3, 0);
    const int heard = obr.n;
    ob_run(&m, &rx, 0.5, 0);
    CHECK(!m.keyed && obr.n == heard, "DMR_START 00 unkeys: %d then %d", heard, obr.n);
    /* keyed again, the front end skipping 10 slots' samples: a skip, from the slot it would have queued */
    const uint8_t on = 1;
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_START, &on, 1, f, sizeof f));
    ob_run(&m, &rx, 1.0, 10 * 1440 * (DC_FS / 48000));
    CHECK(m.slot_skips == 1 && m.skip_to - m.skip_from >= 9 && m.skip_to - m.skip_from <= 11 && m.keyed,
          "a skip: %u, slots %ld to %ld", (unsigned)m.slot_skips, m.skip_from, m.skip_to);
    rdof_sdr_rx_free(&rx);
    rdof_sdrmodem_free(&m);
    printf("outbound: %d BS idle bursts 1440 samples apart, TS%d first, a skip counted\n", heard,
           heard ? obr.slot[0] : 0);
}

/* rdofradio's outbound (bench_ob_poll): the transceiver's modem, full duplex capable (a PlutoSDR), taken from a
 * simplex client for the job and given back. Keyed by the outbound frames (the replies the job's: no NAK), unkeyed
 * by DMR_START 00 (the slot clock's key_k stays: the engine's state 2), the role dropped by SET_ROLE 0 (0xD6 1 0);
 * then the client's start and tune (rdof_txvr_start's) leave a simplex modem whose bursts go out MS, not BS. */
static int obk_job, obk_naks; /* replies to the job (1) or the client (0); NAKs the job saw */

static void obk_reply(void *ctx, const uint8_t *f, size_t n)
{
    if (!obk_job) {
        rdof_modem_feed(&((dcm_t *)ctx)->client, f, n);
        return;
    }
    obk_naks += n >= 5 && f[2] == RDOF_MMDVM_NAK;
}

static void test_outbound_back(void)
{
    static dcm_t x;
    static rdof_sdr_rx_t rx;
    memset(&x, 0, sizeof x);
    const rdof_sdrmodem_io_t io = {obk_reply, dcm_channel, dcm_tune, &x, NULL};
    CHECK(rdof_sdrmodem_init(&x.m, &io, DC_FS, DC_FS, true) == 0, "init");
    const rdof_modem_port_t port = {dcm_write, dcm_wait, NULL, dcm_clock, dcm_sleep, &x};
    rdof_modem_init(&x.client, &port);
    obk_job = obk_naks = 0;
    CHECK(rdof_modem_start(&x.client, 1), "version");
    rdof_radio_init(&x.radio, &x.client, rdof_radio_detect(x.client.version));
    CHECK(rdof_radio_tune(&x.radio, DC_CH, DC_CC, 100) && !x.m.duplex && !x.m.role, "the transceiver's: simplex");
    const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
    const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 2};
    CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, NULL, 0) == 0, "receiver");
    rx.on_burst = ob_burst;
    memset(&obr, 0, sizeof obr);
    /* the job's */
    obk_job = 1;
    uint8_t f[160];
    rdof_sdrmodem_write(&x.m, f, rdof_sdrmodem_outbound_frames(DC_CH, DC_CC, 255, 16, 11, f, sizeof f));
    CHECK(!obk_naks && x.m.role == 1 && x.m.duplex && x.m.keyed, "keyed: %d NAKs, role %d", obk_naks, x.m.role);
    ob_run(&x.m, &rx, 1.0, 0);
    const int keyed_n = obr.n;
    bool bs = keyed_n >= 25;
    for (int i = 0; i < keyed_n && i < 256; i++)
        bs &= obr.fam[i] == RDOF_FAMILY_BS && obr.dt[i] == RDOF_DT_IDLE;
    CHECK(bs && x.m.key_k >= 0 && x.m.slot_k > x.m.key_k, "%d BS idle bursts, slots %ld to %ld", keyed_n, x.m.key_k,
          x.m.slot_k);
    const uint8_t off = 0, none[2] = {1, 0};
    rdof_sdrmodem_write(&x.m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_START, &off, 1, f, sizeof f));
    ob_run(&x.m, &rx, 0.3, 0);
    CHECK(!x.m.keyed && x.m.key_k >= 0, "unkeyed, the first slot kept (state 2)");
    rdof_sdrmodem_write(&x.m, f, rdof_mmdvm_frame(0xD6, none, sizeof none, f, sizeof f));
    CHECK(!obk_naks && x.m.role == 0 && x.m.slot_k == -1 && !x.m.clock_running, "SET_ROLE 0: role %d, %d NAKs",
          x.m.role, obk_naks);
    /* back to the transceiver */
    obk_job = 0;
    CHECK(rdof_modem_start(&x.client, 1) && rdof_modem_set_mode(&x.client, RDOF_MODE_DMR) &&
              rdof_radio_tune(&x.radio, DC_CH, DC_CC, 100) && !x.m.duplex && !x.m.role,
          "simplex again: %s", x.client.error);
    const int before = obr.n;
    uint8_t b[RDOF_BURST_BYTES], p12[12] = {0x3D, 0x80}; /* a CSBK on DC_CC, MS sync */
    rdof_data_burst(p12, RDOF_DT_CSBK, DC_CC, RDOF_MS_VOICE ^ RDOF_DATA_XOR, b);
    rdof_modem_write_dmr(&x.client, RDOF_SYNC_DATA | RDOF_DT_CSBK, b, 2);
    ob_run(&x.m, &rx, 0.5, 0);
    bool ms = obr.n == before + 1;
    for (int i = before; i < obr.n && i < 256; i++)
        ms &= obr.fam[i] == RDOF_FAMILY_MS;
    CHECK(ms && !x.m.keyed, "the transceiver's burst: %d heard, MS", obr.n - before);
    rdof_sdr_rx_free(&rx);
    rdof_sdrmodem_free(&x.m);
    printf("outbound and back: %d BS idle bursts, unkeyed, role dropped, a simplex MS burst after\n", keyed_n);
}

#if RDOF_RUST_T3 /* the radio layer is Rust only (the tier3 feature) */
/* A trunked site's control carrier (docs/spec/fw/tier3.md 9.1): a duplex modem held keyed with no host traffic, a
 * slot source giving a CSBK in every TS1 slot (TS2 left to the modem: idle), the AT and a short LC from it. The
 * source is asked once per slot, k after k; the receiver hears our blocks on TS1 and idles on TS2; the short LC goes
 * on air; DMR_START 00 doesn't unkey a held key-up, hold_key false does. Without a source the modem is as before. */
static const uint8_t SRC_PDU[10] = {0x80 | 25, 0x00, 0x00, 0x2C, 0x00, 0x00, 0xFF, 0xFF, 0xFE, 0x00};
#define SRC_SLC 0x2ABCDEFu

static struct {
    int calls, gaps;
    int64_t last;
} srcr;

static bool src_slot(void *ctx, int64_t k, uint8_t burst[RDOF_BURST_BYTES], int *at, int32_t *slc28)
{
    srcr.gaps += srcr.calls && k != srcr.last + 1;
    srcr.calls++, srcr.last = k;
    *at = 1;
    if (k % 4 == 0)
        *slc28 = (int32_t)SRC_SLC;
    return !(k & 1) && rdof_t3rf_pdu_burst(RDOF_DT_CSBK, SRC_PDU, DC_CC, RDOF_FAMILY_BS, burst);
}

static struct {
    int n, ours, idles, other;
} srch;

static void src_heard(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    uint8_t pdu[10];
    int dt, cc;
    srch.n++;
    if (rdof_t3rf_burst_pdu(b->b.burst, &dt, &cc, pdu) == RDOF_T3RF_PDU_OK && dt == RDOF_DT_CSBK &&
        !memcmp(pdu, SRC_PDU, 10) && b->b.slot == 1)
        srch.ours++;
    else if (b->b.dt == RDOF_DT_IDLE && b->b.slot == 2)
        srch.idles++;
    else
        srch.other++;
}

static void test_slot_source(void)
{
    static rdof_sdrmodem_t m;
    static rdof_sdr_rx_t rx;
    const rdof_sdrmodem_io_t io = {no_reply, dcm_channel, dcm_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, DC_FS, DC_FS, true) == 0, "init");
    const rdof_sdr_rx_config_t rc = {DC_FS, DC_CENTER, 0, 0, true, DC_CHUNK};
    const rdof_sdr_channel_t ch = {"A", DC_CH, DC_CC, 2};
    CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, NULL, 0) == 0, "receiver");
    rx.on_burst = src_heard;
    memset(&srcr, 0, sizeof srcr);
    memset(&srch, 0, sizeof srch);
    /* the repeater's settings on a full duplex front end: the outbound frames without the TX role or DMR_START */
    uint8_t f[160];
    size_t n = rdof_sdrmodem_outbound_frames(DC_CH, DC_CC, 0, 25, 15, f, sizeof f);
    const size_t role = f[1];
    rdof_sdrmodem_write(&m, f + role, n - role - 4);
    CHECK(m.role == 0 && m.duplex && m.tuned && !m.keyed && m.mode == RDOF_MODE_DMR, "a duplex repeater modem, unkeyed");
    const rdof_sdrmodem_source_t src = {src_slot, NULL};
    rdof_sdrmodem_set_source(&m, &src);
    CHECK(rdof_sdrmodem_hold_key(&m, true) && m.keyed, "held keyed");
    ob_run(&m, &rx, 1.5, 0);
    CHECK(srcr.calls >= 48 && !srcr.gaps && m.src_bursts == (uint32_t)(srcr.calls + 1) / 2,
          "the source asked every slot: %d, %d gaps, %u bursts", srcr.calls, srcr.gaps, (unsigned)m.src_bursts);
    CHECK(srch.ours >= 22 && srch.idles >= 22 && !srch.other, "heard: %d CSBKs on TS1, %d idles on TS2, %d other",
          srch.ours, srch.idles, srch.other);
    uint8_t lc5[5] = {(uint8_t)(SRC_SLC >> 24), (uint8_t)(SRC_SLC >> 16), (uint8_t)(SRC_SLC >> 8), (uint8_t)SRC_SLC,
                      0},
            sl9[9];
    uint32_t rows[4];
    rdof_short_lc(lc5, sl9);
    rdof_short_lc_rows(sl9, rows);
    CHECK(!memcmp(m.slc, rows, sizeof rows), "the source's short LC on air");

    /* DMR_START 00 leaves a held key-up; hold_key false ends it */
    const uint8_t off = 0;
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_START, &off, 1, f, sizeof f));
    ob_run(&m, &rx, 0.3, 0);
    CHECK(m.keyed && !m.unkey, "DMR_START 00: still keyed");
    CHECK(rdof_sdrmodem_hold_key(&m, false), "released");
    ob_run(&m, &rx, 0.3, 0);
    const int heard = srch.n;
    ob_run(&m, &rx, 0.3, 0);
    CHECK(!m.keyed && srch.n == heard, "unkeyed: %d then %d", heard, srch.n);

    /* no source: DMR_START keys, the modem's idles on both slots */
    rdof_sdrmodem_set_source(&m, NULL);
    const int ours = srch.ours;
    memset(&srch, 0, sizeof srch);
    const int calls = srcr.calls;
    const uint8_t on = 1;
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_START, &on, 1, f, sizeof f));
    ob_run(&m, &rx, 0.6, 0);
    CHECK(srcr.calls == calls && !srch.ours && srch.n >= 15, "no source: %d bursts, none ours", srch.n);
    rdof_sdr_rx_free(&rx);
    rdof_sdrmodem_free(&m);
    printf("slot source: %d slots asked, %d CSBKs heard on TS1, the short LC on air, held through DMR_START 00\n",
           calls, ours);
}

/* A trunked site's two carriers out of one SDR (docs/spec/fw/tier3.md 9.4): two duplex modems, each with a slot source,
 * keyed together and pulled for the same positions, the second summed in with rdof_sdrmodem_pull_mix (each at half
 * amplitude), 62.5 kHz either side of a TX LO that stays put. The stream never passes full scale; a receiver hears both
 * carriers, each 6 dB under one alone, with their own blocks on the same slots at the same sample; an inbound burst
 * maps to the same slot k on either modem. And the time a pull takes, either modem, at 192 and 384 kS/s. */
#define TC_LO 438687500.0
#define TC_A 438750000u
#define TC_B 438625000u
#define TC_CHUNK 4096
static const uint8_t TC_PDU_B[10] = {0x80 | 25, 0x00, 0x00, 0x2C, 0x00, 0x00, 0xFF, 0xFF, 0xFD, 0x00};

static struct {
    int calls[2], gaps[2];
    int64_t last[2];
} tcr;

static bool tc_slot(int c, int64_t k, uint8_t burst[RDOF_BURST_BYTES], int *at)
{
    tcr.gaps[c] += tcr.calls[c] && k != tcr.last[c] + 1;
    tcr.calls[c]++, tcr.last[c] = k;
    *at = 1;
    return rdof_t3rf_pdu_burst(RDOF_DT_CSBK, c ? TC_PDU_B : SRC_PDU, DC_CC, RDOF_FAMILY_BS, burst);
}
static bool tc_slot_a(void *ctx, int64_t k, uint8_t b[RDOF_BURST_BYTES], int *at, int32_t *slc28)
{
    return tc_slot(0, k, b, at);
}
static bool tc_slot_b(void *ctx, int64_t k, uint8_t b[RDOF_BURST_BYTES], int *at, int32_t *slc28)
{
    return tc_slot(1, k, b, at);
}
static int tc_channel(void *ctx, uint32_t hz) { return hz == TC_A - 500000 ? 0 : hz == TC_B - 250000 ? 1 : -1; }
static bool tc_tune(void *ctx, uint32_t hz, double *off)
{
    *off = (double)hz - TC_LO;
    return fabs(*off) < 70e3;
}

#define TC_MAX 512
static struct {
    int n[2];
    int64_t pos[2][TC_MAX];
    int slot[2][TC_MAX], ours[2], other[2];
    double power[2];
} tch;

static void tc_heard(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    uint8_t pdu[10];
    int dt, cc;
    const bool ok = rdof_t3rf_burst_pdu(b->b.burst, &dt, &cc, pdu) == RDOF_T3RF_PDU_OK && dt == RDOF_DT_CSBK &&
                    cc == DC_CC && !memcmp(pdu, c ? TC_PDU_B : SRC_PDU, 10);
    ok ? tch.ours[c]++ : tch.other[c]++;
    if (tch.n[c] < TC_MAX)
        tch.pos[c][tch.n[c]] = b->position, tch.slot[c][tch.n[c]] = b->b.slot;
    tch.n[c]++;
    tch.power[c] += b->b.power_dbfs;
}

static void tc_modem(rdof_sdrmodem_t *m, int fs, uint32_t rx, uint32_t tx, bool (*slot)(void *, int64_t, uint8_t *, int *, int32_t *))
{
    const rdof_sdrmodem_io_t io = {no_reply, tc_channel, tc_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(m, &io, fs, fs, true) == 0, "init");
    uint8_t config[23] = {0}, freq[14], f[64];
    config[1] = RDOF_DMR_ENABLED, config[3] = RDOF_MODE_DMR, config[6] = DC_CC;
    const uint8_t mode = RDOF_MODE_DMR;
    rdof_sdrmodem_write(m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_CONFIG, config, sizeof config, f, sizeof f));
    rdof_sdrmodem_write(m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_FREQ, freq, rdof_mmdvm_set_freq_payload(rx, tx, 255, freq),
                                               f, sizeof f));
    rdof_sdrmodem_write(m, f, rdof_mmdvm_frame(RDOF_MMDVM_SET_MODE, &mode, 1, f, sizeof f));
    CHECK(m->duplex && m->tuned && m->mode == RDOF_MODE_DMR && !m->role, "a duplex modem, tuned");
    const rdof_sdrmodem_source_t src = {slot, NULL};
    rdof_sdrmodem_set_source(m, &src);
}

static double tc_now(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* both (or the first alone) for s seconds through the receiver; the peak |x|^2 */
static double tc_run(rdof_sdrmodem_t *a, rdof_sdrmodem_t *b, int fs, rdof_sdr_rx_t *rx, double s)
{
    static rdof_cf_t iq[TC_CHUNK], scratch[TC_CHUNK];
    double peak = 0;
    for (int c = 0; c < (int)(s * fs / TC_CHUNK); c++) {
        rdof_sdrmodem_pull_iq(a, rx ? rx->samples : (int64_t)c * TC_CHUNK, iq, TC_CHUNK);
        if (b)
            rdof_sdrmodem_pull_mix(b, rx ? rx->samples : (int64_t)c * TC_CHUNK, iq, scratch, TC_CHUNK);
        for (int i = 0; i < TC_CHUNK; i++)
            peak = fmax(peak, (double)iq[i].re * iq[i].re + (double)iq[i].im * iq[i].im);
        if (rx)
            rdof_sdr_rx_process(rx, iq, TC_CHUNK);
    }
    return peak;
}

static void test_two_carriers(void)
{
    static rdof_sdrmodem_t m1, m2;
    static rdof_sdr_rx_t rx;
    const int fs = 384000;
    const rdof_sdr_rx_config_t rc = {fs, TC_LO, 0, 0, true, TC_CHUNK};
    const rdof_sdr_channel_t ch[2] = {{"A", TC_A, DC_CC, 2}, {"B", TC_B, DC_CC, 2}};
    double one = 0, peak1 = 0;
    for (int pass = 0; pass < 2; pass++) { /* carrier 1 alone, then both */
        memset(&tcr, 0, sizeof tcr);
        memset(&tch, 0, sizeof tch);
        CHECK(rdof_sdr_rx_init(&rx, &rc, ch, 2, NULL, 0) == 0, "receiver");
        rx.on_burst = tc_heard;
        tc_modem(&m1, fs, TC_A - 500000, TC_A, tc_slot_a);
        if (pass)
            tc_modem(&m2, fs, TC_B - 250000, TC_B, tc_slot_b);
        CHECK(rdof_sdrmodem_hold_key(&m1, true) && (!pass || rdof_sdrmodem_hold_key(&m2, true)), "keyed together");
        const double peak = tc_run(&m1, pass ? &m2 : NULL, fs, &rx, 1.5);
        if (!pass) {
            one = tch.n[0] ? tch.power[0] / tch.n[0] : 0, peak1 = peak;
            CHECK(tch.ours[0] >= 40 && !tch.other[0] && !tch.n[1], "alone: %d ours, %d other on A, %d on B",
                  tch.ours[0], tch.other[0], tch.n[1]);
        } else {
            CHECK(peak <= 1.0 + 1e-5 && peak > 0.5, "the sum's peak |x|^2 %.6f: within full scale", peak);
            CHECK(tch.ours[0] >= 40 && tch.ours[1] >= 40 && !tch.other[0] && !tch.other[1],
                  "both heard: A %d ours %d other, B %d ours %d other", tch.ours[0], tch.other[0], tch.ours[1],
                  tch.other[1]);
            for (int c = 0; c < 2; c++) {
                const double level = tch.power[c] / tch.n[c] - one;
                CHECK(fabs(level + 6.02) < 0.5, "carrier %d at %.2f dB to one alone, not -6.02", c + 1, level);
            }
            CHECK(tcr.calls[0] == tcr.calls[1] && tcr.last[0] == tcr.last[1] && !tcr.gaps[0] && !tcr.gaps[1],
                  "the sources asked for the same slots: %d to %lld, %d to %lld", tcr.calls[0],
                  (long long)tcr.last[0], tcr.calls[1], (long long)tcr.last[1]);
            int same = 0;
            for (int i = 0; i < tch.n[1] && i < TC_MAX; i++)
                for (int j = 0; j < tch.n[0] && j < TC_MAX; j++)
                    same += llabs(tch.pos[1][i] - tch.pos[0][j]) <= 1 && tch.slot[1][i] == tch.slot[0][j];
            CHECK(same >= tch.n[1] - 1, "%d of carrier 2's %d bursts on carrier 1's slots", same, tch.n[1]);
            /* an inbound (MS) burst under either outbound: the same slot k */
            rdof_sdr_burst_t ib = {0};
            ib.b.family = RDOF_FAMILY_MS;
            int agree = 0;
            for (int i = 0; i < 8; i++) {
                ib.position = rx.samples * 48000 / fs - 20000 + i * 1440;
                int64_t k1, k2;
                agree += rdof_sdrmodem_inbound_k(&m1, &ib, &k1) && rdof_sdrmodem_inbound_k(&m2, &ib, &k2) && k1 == k2;
            }
            CHECK(agree == 8, "inbound bursts: %d of 8 on the same k", agree);
            printf("two carriers: %d and %d blocks, each at %.2f / %.2f dB to one alone, peak |x|^2 %.4f (one alone %.4f)\n",
                   tch.ours[0], tch.ours[1], tch.power[0] / tch.n[0] - one, tch.power[1] / tch.n[1] - one, peak,
                   peak1);
            rdof_sdrmodem_free(&m2);
        }
        rdof_sdrmodem_free(&m1);
        rdof_sdr_rx_free(&rx);
    }
    /* the time a pull takes: carrier 1's (pull_iq), carrier 2's (pull_mix), TC_CHUNK samples */
    for (int r = 0; r < 2; r++) {
        const int rate = r ? 384000 : 192000;
        tc_modem(&m1, rate, TC_A - 500000, TC_A, tc_slot_a);
        tc_modem(&m2, rate, TC_B - 250000, TC_B, tc_slot_b);
        rdof_sdrmodem_hold_key(&m1, true), rdof_sdrmodem_hold_key(&m2, true);
        static rdof_cf_t iq[TC_CHUNK], scratch[TC_CHUNK];
        const int pulls = (int)(4.0 * rate / TC_CHUNK);
        double t1 = 0, t2 = 0;
        for (int c = 0; c < pulls; c++) {
            const double a = tc_now();
            rdof_sdrmodem_pull_iq(&m1, (int64_t)c * TC_CHUNK, iq, TC_CHUNK);
            const double b = tc_now();
            rdof_sdrmodem_pull_mix(&m2, (int64_t)c * TC_CHUNK, iq, scratch, TC_CHUNK);
            t1 += b - a, t2 += tc_now() - b;
        }
        printf("two carriers at %d S/s: a pull of %d samples %.1f us (carrier 1), %.1f us (carrier 2, with the sum); "
               "%.2f%% and %.2f%% of real time\n", rate, TC_CHUNK, 1e6 * t1 / pulls, 1e6 * t2 / pulls,
               100 * t1 / ((double)pulls * TC_CHUNK / rate), 100 * t2 / ((double)pulls * TC_CHUNK / rate));
        rdof_sdrmodem_free(&m1);
        rdof_sdrmodem_free(&m2);
    }
}
#endif

#endif

/* A signal mode's source on a fast stream (a PlutoSDR's 864 kS/s, the carrier 100 kHz from its center): rendered at
 * rdof_sdrmodem_signal_rate's 48 kS/s, spread over 18 stream samples each, linearly (a 1 kHz tone's deviation is
 * then within 5.4 Hz of the curve: the straight line's error); or at the stream's own rate, exact. */
#define SG_FS 864000
#define SG_OFF (-100000.0)
#define SG_N 24000 /* 0.5 s at 48 kS/s */

static bool sg_tune(void *ctx, uint32_t hz, double *off)
{
    *off = SG_OFF;
    return true;
}

typedef struct {
    double rate;
    long n, sent;
} sg_src_t;

static double sg_dev(double t) { return 2500.0 * sin(2 * M_PI * 1000.0 * t); }

static int sg_freq(void *ctx, float *hz, float *env, int n)
{
    sg_src_t *s = ctx;
    int k = 0;
    for (; k < n && s->sent < s->n; k++, s->sent++)
        hz[k] = (float)sg_dev((double)s->sent / s->rate), env[k] = 1;
    for (int i = k; i < n; i++)
        hz[i] = 0, env[i] = 0;
    return k;
}

static bool sg_done(void *ctx) { return ((sg_src_t *)ctx)->sent >= ((sg_src_t *)ctx)->n; }

/* A host that writes from inside a reply's handler (rdofradio's bench job unkeys on a NAK and sends SET_MODE): what it
 * writes is taken after what's being parsed, never inside it. Written there, it was parsed inside the frame that
 * was being answered, and a job that sent a frame on each NAK recursed until the stack ran out. */
typedef struct {
    rdof_sdrmodem_t m;
    int depth, max_depth, naks, retries, n;
    uint8_t cmds[16];
} reentry_t;

static void reentry_frame(void *ctx, uint8_t cmd, const uint8_t *d, size_t n)
{
    reentry_t *r = ctx;
    if (r->n < 16)
        r->cmds[r->n++] = cmd == RDOF_MMDVM_NAK && n ? d[0] : cmd;
}

static void reentry_reply(void *ctx, const uint8_t *f, size_t n)
{
    reentry_t *r = ctx;
    if (++r->depth > r->max_depth)
        r->max_depth = r->depth;
    rdof_mmdvm_reader_t rd;
    rdof_mmdvm_reader_init(&rd);
    rdof_mmdvm_reader_feed(&rd, f, n, reentry_frame, r);
    if (n > 2 && f[2] == RDOF_MMDVM_NAK) {
        r->naks++;
        uint8_t b[16];
        size_t k;
        if (r->retries > 0) { /* each NAK earns another bad frame */
            r->retries--;
            k = rdof_mmdvm_frame(RDOF_MMDVM_SET_CONFIG, (const uint8_t[]){0}, 1, b, sizeof b);
        } else {
            k = rdof_mmdvm_frame(RDOF_MMDVM_GET_STATUS, NULL, 0, b, sizeof b);
        }
        rdof_sdrmodem_write(&r->m, b, k);
    }
    r->depth--;
}

static void test_write_from_reply(void)
{
    static reentry_t r;
    memset(&r, 0, sizeof r);
    const rdof_sdrmodem_io_t io = {reentry_reply, io_channel, io_tx_tune, &r, NULL};
    CHECK(rdof_sdrmodem_init(&r.m, &io, 48000, 48000, false) == 0, "init: %s", r.m.error);
    /* one write: a short SET_CONFIG (NAK), then GET_VERSION; the NAK's handler writes GET_STATUS */
    uint8_t b[32];
    size_t k = rdof_mmdvm_frame(RDOF_MMDVM_SET_CONFIG, (const uint8_t[]){0}, 1, b, sizeof b);
    k += rdof_mmdvm_frame(RDOF_MMDVM_GET_VERSION, NULL, 0, b + k, sizeof b - k);
    rdof_sdrmodem_write(&r.m, b, k);
    CHECK(r.n == 3 && r.cmds[0] == RDOF_MMDVM_SET_CONFIG && r.cmds[1] == RDOF_MMDVM_GET_VERSION &&
              r.cmds[2] == RDOF_MMDVM_GET_STATUS,
          "the replies in order: NAK, the version, then the handler's status: %d replies, %02x %02x %02x", r.n,
          r.cmds[0], r.cmds[1], r.cmds[2]);
    CHECK(r.max_depth == 1, "a reply's handler re-entered %d deep", r.max_depth);
    /* a NAK that earns a bad frame, 100000 times over: no deeper, all answered */
    r.n = r.naks = r.max_depth = 0;
    r.retries = 100000;
    k = rdof_mmdvm_frame(RDOF_MMDVM_SET_CONFIG, (const uint8_t[]){0}, 1, b, sizeof b);
    rdof_sdrmodem_write(&r.m, b, k);
    CHECK(r.naks == 100001 && r.retries == 0 && r.max_depth == 1 && r.m.npending == 0 && !r.m.in_write &&
              r.m.pending_lost == 0,
          "a NAK loop: %d NAKs, %d left, %d deep, %zu pending, %u lost", r.naks, r.retries, r.max_depth, r.m.npending,
          (unsigned)r.m.pending_lost);
    rdof_sdrmodem_free(&r.m);
    printf("sdrmodem: a write from a reply's handler waits for the frame it answers\n");
}

static void test_signal(bool slow)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, sg_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, SG_FS, SG_FS, false) == 0, "init");
    const double rate = slow ? rdof_sdrmodem_signal_rate(&m) : SG_FS;
    CHECK(!slow || rate == 48000.0, "the source's rate at 864 kS/s: %.1f", rate);
    const int d = (int)lround(SG_FS / rate);
    sg_src_t s = {rate, slow ? SG_N : SG_N * 18, 0};
    const rdof_sig_src_t src = {.freq = sg_freq, .done = sg_done, .peak_hz = 2500, .rate = slow ? rate : 0, .ctx = &s};
    char why[96];
    CHECK(rdof_sdrmodem_signal(&m, 438487500, &src, why, sizeof why), "signal: %s", why);
    const long cap = SG_FS; /* a second: the signal, the quarter second after, room */
    rdof_cf_t *x = calloc((size_t)cap, sizeof *x);
    long got = 0;
    int64_t pos = 1000;
    while (got + 1000 <= cap && rdof_sdrmodem_signal_state(&m) == 1) {
        rdof_sdrmodem_pull_iq(&m, pos, x + got, 1000);
        pos += 1000, got += 1000;
    }
    CHECK(rdof_sdrmodem_signal_state(&m) == 2, "the signal's end after %ld samples", got);
    long keyed = 0, worst_i = 0;
    double amp_err = 0, sum_e2 = 0, worst = 0, cfo = 0;
    const double a = m.mod.amplitude;
    for (long j = 0; j < got; j++)
        if (x[j].re != 0 || x[j].im != 0) {
            keyed++;
            if (j >= d && j < (long)SG_N * 18 - d) /* past the first interval's rise (from nothing) */
                amp_err = fmax(amp_err, fabs(hypot(x[j].re, x[j].im) - a));
        }
    long n = 0;
    for (long j = d; j + 1 < (long)SG_N * 18 - d; j++) { /* the step into j + 1: source sample (j + 1) / d - 1 + ... */
        const double ph = atan2(x[j + 1].im * x[j].re - x[j + 1].re * x[j].im, x[j + 1].re * x[j].re + x[j + 1].im * x[j].im);
        const double f = ph * SG_FS / (2 * M_PI) - SG_OFF;
        const long jj = j + 1;
        const double src_t = slow ? ((double)(jj / d) - 1 + (double)(jj % d + 1) / d) / rate : (double)jj / SG_FS;
        const double e = f - sg_dev(src_t);
        cfo += f, n++;
        sum_e2 += e * e;
        if (fabs(e) > worst)
            worst = fabs(e), worst_i = j;
    }
    const double rms = sqrt(sum_e2 / (double)n);
    CHECK(keyed >= (long)SG_N * 18 && keyed <= (long)SG_N * 18 + d, "keyed %ld samples, not %d", keyed, SG_N * 18);
    CHECK(amp_err < 2e-3 * a, "the envelope off by %.4f of %.3f", amp_err, a);
    CHECK(fabs(cfo / (double)n) < 1.0 && rms < 4.0 && worst < 6.0,
          "the frequency: mean %.2f Hz off the tone, %.2f Hz rms from it, %.1f Hz at worst (sample %ld)", cfo / n, rms,
          worst, worst_i);
    printf("signal at %.0f S/s on a %d S/s stream: %ld keyed, %.2f Hz rms off the tone (%.1f worst), |x| within %.4f\n",
           rate, SG_FS, keyed, rms, worst, amp_err);
    rdof_sdrmodem_signal(&m, 0, NULL, why, sizeof why);
    free(x);
    rdof_sdrmodem_free(&m);
}

/* A signal's end tunes back to SET_FREQ's frequency; rdof_sdrmodem_signal_end leaves the transmitter where the signal
 * put it (a bench's next job), until rdof_sdrmodem_tune_back. */
static uint32_t tb_last;
static int tb_n;
static bool tb_tune(void *ctx, uint32_t hz, double *off)
{
    tb_last = hz, tb_n++;
    *off = SG_OFF;
    return true;
}
static void test_signal_tune_back(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, tb_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, SG_FS, SG_FS, false) == 0, "init");
    m.tuned = true, m.tx_hz = 461087500; /* as SET_FREQ leaves it */
    sg_src_t s = {SG_FS, SG_N * 18, 0};
    const rdof_sig_src_t src = {.freq = sg_freq, .done = sg_done, .peak_hz = 2500, .ctx = &s};
    char why[96];
    tb_n = 0;
    CHECK(rdof_sdrmodem_signal(&m, 155100000, &src, why, sizeof why) && tb_n == 1 && tb_last == 155100000,
          "the signal tunes: %d, %u", tb_n, (unsigned)tb_last);
    rdof_sdrmodem_signal_end(&m);
    CHECK(tb_n == 1 && rdof_sdrmodem_signal_state(&m) == 0, "signal_end ends it with no tune: %d", tb_n);
    rdof_sdrmodem_tune_back(&m);
    CHECK(tb_n == 2 && tb_last == 461087500, "tune_back: SET_FREQ's frequency, %u", (unsigned)tb_last);
    CHECK(rdof_sdrmodem_signal(&m, 155100000, &src, why, sizeof why), "signal: %s", why);
    rdof_sdrmodem_signal(&m, 0, NULL, why, sizeof why);
    CHECK(tb_n == 4 && tb_last == 461087500, "ending with src NULL tunes back: %d, %u", tb_n, (unsigned)tb_last);
    rdof_sdrmodem_free(&m);
}

/* A crystal 2 ppm fast: the signal mode's carrier asked for f / (1 + 2 ppm), as DMR's (rdof_sdrmodem_carrier_ppm) */
static void test_signal_ppm(void)
{
    static rdof_sdrmodem_t m;
    const rdof_sdrmodem_io_t io = {no_reply, NULL, sg_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, SG_FS, SG_FS, false) == 0, "init");
    rdof_sdrmodem_carrier_ppm(&m, 2.0);
    sg_src_t s = {SG_FS, SG_N * 18, 0};
    const rdof_sig_src_t src = {.freq = sg_freq, .done = sg_done, .peak_hz = 2500, .ctx = &s};
    char why[96];
    CHECK(rdof_sdrmodem_signal(&m, 438487500, &src, why, sizeof why), "signal: %s", why);
    rdof_cf_t *x = calloc(SG_FS, sizeof *x);
    long got = 0;
    for (int64_t pos = 1000; got + 1000 <= SG_FS && rdof_sdrmodem_signal_state(&m) == 1; pos += 1000, got += 1000)
        rdof_sdrmodem_pull_iq(&m, pos, x + got, 1000);
    double sum = 0;
    long n = 0;
    for (long j = 1; j + 1 < (long)SG_N * 18 - 1; j++, n++) /* the tone's mean is 0 over whole cycles: the carrier */
        sum += atan2(x[j + 1].im * x[j].re - x[j + 1].re * x[j].im, x[j + 1].re * x[j].re + x[j + 1].im * x[j].im) *
               SG_FS / (2 * M_PI);
    const double want = SG_OFF - 438487500.0 * 2e-6 / (1 + 2e-6);
    CHECK(fabs(sum / n - want) < 1.0, "the carrier at %.2f Hz from the TX LO, not %.2f", sum / n, want);
    rdof_sdrmodem_signal(&m, 0, NULL, why, sizeof why);
    free(x);
    rdof_sdrmodem_free(&m);
}

/* A source of its own rate and span (the bench's iq): a rate the stream's doesn't divide is refused, as is a span on a
 * transmitter with no tx_place; with one, the LO goes where it says and the I/Q comes out at the offset it gives. */
static double sp_lo, sp_hi;
static bool sp_place(void *ctx, uint32_t hz, double lo, double hi, double *off)
{
    sp_lo = lo, sp_hi = hi;
    *off = -20000;
    return true;
}
typedef struct {
    long n, sent;
} sp_src_t;
static int sp_iq(void *ctx, float *iq, int n)
{
    sp_src_t *s = ctx;
    int k = 0;
    for (; k < n && s->sent < s->n; k++, s->sent++)
        iq[2 * k] = 0.5f, iq[2 * k + 1] = 0;
    return k;
}
static bool sp_done(void *ctx) { return ((sp_src_t *)ctx)->sent >= ((sp_src_t *)ctx)->n; }

static void test_signal_span(void)
{
    static rdof_sdrmodem_t m;
    char why[160];
    sp_src_t s = {9600, 0};
    rdof_sig_src_t src = {.iq = sp_iq, .done = sp_done, .rate = 100000, .ctx = &s};
    const rdof_sdrmodem_io_t one = {no_reply, NULL, sg_tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &one, SG_FS, SG_FS, false) == 0, "init");
    CHECK(!rdof_sdrmodem_signal(&m, 438487500, &src, why, sizeof why) && strstr(why, "whole number"),
          "100 kS/s on 864 kS/s: %s", why);
    src.rate = 96000, src.span_lo_hz = -6250, src.span_hi_hz = 56250;
    CHECK(!rdof_sdrmodem_signal(&m, 438487500, &src, why, sizeof why) && strstr(why, "one carrier"),
          "a span with no tx_place: %s", why);
    rdof_sdrmodem_free(&m);
    const rdof_sdrmodem_io_t place = {no_reply, NULL, sg_tune, NULL, NULL, NULL, sp_place};
    CHECK(rdof_sdrmodem_init(&m, &place, SG_FS, SG_FS, false) == 0, "init");
    CHECK(rdof_sdrmodem_signal(&m, 438487500, &src, why, sizeof why), "signal: %s", why);
    CHECK(sp_lo == -6250 && sp_hi == 56250, "placed for %.0f to %.0f", sp_lo, sp_hi);
    static rdof_cf_t x[SG_FS / 4];
    long got = 0;
    for (int64_t pos = 1000; got + 1000 <= SG_FS / 4 && rdof_sdrmodem_signal_state(&m) == 1; pos += 1000, got += 1000)
        rdof_sdrmodem_pull_iq(&m, pos, x + got, 1000);
    double sum = 0;
    long n = 0;
    for (long j = 20; j + 1 < 9600 * 9 - 20; j++, n++)
        sum += atan2(x[j + 1].im * x[j].re - x[j + 1].re * x[j].im, x[j + 1].re * x[j].re + x[j + 1].im * x[j].im) *
               SG_FS / (2 * M_PI);
    CHECK(fabs(sum / n + 20000) < 1.0 && fabs(hypot(x[100].re, x[100].im) - 0.5) < 1e-3,
          "the I/Q at %.2f Hz (not -20000), |x| %.4f", sum / n, hypot(x[100].re, x[100].im));
    rdof_sdrmodem_signal(&m, 0, NULL, why, sizeof why);
    rdof_sdrmodem_free(&m);
}

int main(void)
{
    char report[1024];
#if RDOF_FEATURE_REPEATER
    test_cach();
    test_offsets();
    test_idle_drops_queue();
    test_split_matrix();
    test_sdrsplits();
    test_split_rx_solo();
    test_split_tx_solo();
    test_split_tx_utc();
    test_utc_tx();
    test_duplex_to_simplex_unkeys();
    test_rekey_slots();
    test_rekey_edges();
    test_simplex_hold();
    test_utc_rx();
    test_pair_utc(RADIO);
    test_pair_utc(SDR);
#endif
#if RDOF_FEATURE_REPEATER && RDOF_FEATURE_SDR_RECEIVER
    test_dcdm_receive();
    test_ms_two_radios();
    test_dcdm_modem();
    test_mssim_air();
    test_dcdm_e2e();
    test_outbound();
    test_outbound_back();
#if RDOF_RUST_T3
    test_slot_source();
    test_two_carriers();
#endif
#endif
    test_write_from_reply();
    test_signal(true);
    test_signal_ppm();
    test_signal_tune_back();
    test_signal_span();
    test_signal(false);
    for (int full = 0; full < 2; full++) {
        int f = rdof_sdrmodem_loopback(full, report, sizeof report);
        printf("%s%s\n", f ? "FAIL " : "", report);
        fails += f;
    }
    return fails ? 1 : 0;
}

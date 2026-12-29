// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* The bench's line protocol (rdof/benchline.h, rdof/benchnet.h) against a fake receiver: the ops through the engine
 * directly, then a session, a claim and a capture over a real TCP connection. */
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "rdof/benchjob.h"
#include "rdof/benchtx.h"
#include "rdof/bits.h"
#include "rdof/benchline.h"
#include "fake_chs.h"
#include "rdof/benchnet.h"
#include "rdof/duplex.h"
#include "rdof/ipgw.h"
#include "rdof/jsonp.h"
#include "rdof/layer2.h"
#include "rdof/mmdvm.h"
#include "rdof/pdu.h"

/* D-STAR's header CRC (CRC-16/X-25), for a test header */
static uint16_t dstar_crc(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
    }
    return (uint16_t)~crc;
}

static int checks, failures;

#define CHECK(cond, ...)                                                                                     \
    do {                                                                                                     \
        checks++;                                                                                            \
        if (!(cond)) {                                                                                       \
            failures++;                                                                                      \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                           \
            printf(__VA_ARGS__);                                                                             \
            printf("\n");                                                                                    \
        }                                                                                                    \
    } while (0)

/* ── the fake receiver: 4 channels in a 768 kS/s window, a TX frequency, a history ring ── */

static rdof_bl_ring_t ring;
static bool can_tx = true;

static void f_device(void *ctx, char *k, size_t kc, char *n, size_t nc, char *v, size_t vc)
{
    snprintf(k, kc, "test");
    snprintf(n, nc, "bench \"one\"");
    snprintf(v, vc, "1.0");
}
/* the fake receiver's tune (test_tune): a center (NAN: the settings', 438.225 MHz) and its taps, the only channels
 * then */
static struct {
    double center, gain, taps[RDOF_BL_TAPS];
    int ntaps;
    rdof_bl_tune_t asked;
    int kind, polls;   /* asked: 1 a tune, 2 an untune; polls before it applies */
    bool refuse;       /* the next tune is refused when it applies */
    const char *busy;  /* tune refuses at once with this code */
    int tunes, untunes;
    int restart, down; /* window reads after a tune applies that say the receiver isn't running yet */
    char who[16];
    double lo_ppm, fs_ppm; /* the crystal's error left in the samples (test_xtal) */
    bool trusted;          /* the window says so, with a die temperature (test_track) */
    bool unsettled;        /* the die temperature hasn't settled yet (test_track) */
    int holds;             /* ticks that asked for the correction to be held */
    rdof_bl_t *probe;      /* test_burst_lock: a burst handed in from another thread during a window read */
    volatile int probe_done;
} ft = {.center = NAN, .gain = NAN};
static void *probe_burst(void *arg)
{
    const rdof_bl_burst_t b = {.ch = 1, .t = 1.8e9, .dt = RDOF_BL_VOICE_SYNC, .slot = 1, .family = 1, .cc = 1};
    rdof_bl_burst(arg, &b);
    ft.probe_done = 1;
    return NULL;
}
static void f_window(void *ctx, rdof_bl_window_t *w)
{
    if (ft.probe) { /* the engine's lock is held here: the DSP's burst mustn't wait for it */
        rdof_bl_t *pb = ft.probe;
        ft.probe = NULL;
        pthread_t th;
        pthread_create(&th, NULL, probe_burst, pb);
        for (int i = 0; i < 1000 && !ft.probe_done; i++)
            usleep(1000);
        CHECK(ft.probe_done, "a burst handed in while the engine's lock is held went in at once");
        pthread_detach(th); /* stuck until the lock goes, when it does wait: test_burst_lock waits for it after */
    }
    const double c = isnan(ft.center) ? 438.225e6 : ft.center;
    const bool running = ft.down <= 0;
    if (!running)
        ft.down--;
    *w = (rdof_bl_window_t){.running = running, .center_hz = c, .fs = 768000, .lo_hz = c - 0.3e6,
                            .hi_hz = c + 0.3e6, .gain_db = isnan(ft.gain) ? 20 : ft.gain, .dc_guard_hz = 25e3,
                            .tx_lo_hz = c - 1e6, .tx_hi_hz = c + 1e6, .ppm = ft.lo_ppm, .lo_ppm = ft.lo_ppm,
                            .fs_ppm = ft.fs_ppm, .ppm_source = ft.lo_ppm ? "clock" : NULL,
                            .ppm_tol = ft.lo_ppm ? 0.05 : 0, .ppm_ref = ft.lo_ppm ? "pps" : NULL,
                            .ppm_trusted = ft.trusted, .die_known = ft.trusted, .die_c = 41.5,
                            .ppm_settled = ft.trusted && !ft.unsettled, .ppm_held = ft.holds > 0};
}
static void f_ppm_hold(void *ctx) { ft.holds++; }
static int f_freqs(void *ctx, rdof_bl_freq_t *out, int max)
{
    static const double f[] = {438.0625e6, 438.1125e6, 438.1625e6, 438.2125e6};
    int n = 0;
    if (!isnan(ft.center)) {
        for (int i = 0; i < ft.ntaps && n < max; i++, n++) {
            out[n] = (rdof_bl_freq_t){.freq_hz = ft.taps[i], .ch = i,
                                      .caps = RDOF_BL_CAP_RX | RDOF_BL_CAP_DMR | RDOF_BL_CAP_IQ};
            snprintf(out[n].id, sizeof out[n].id, "T%d", i + 1);
        }
        return n;
    }
    for (int i = 0; i < 4 && n < max; i++, n++) {
        out[n] = (rdof_bl_freq_t){.freq_hz = f[i], .ch = i,
                                  .caps = RDOF_BL_CAP_RX | RDOF_BL_CAP_DMR | RDOF_BL_CAP_IQ | (i == 1 ? RDOF_BL_CAP_TX : 0)};
        snprintf(out[n].id, sizeof out[n].id, "CH%d", i + 1);
    }
    if (n < max)
        out[n++] = (rdof_bl_freq_t){.freq_hz = 438.6e6, .ch = -1, .caps = RDOF_BL_CAP_TX};
    return n;
}
static int f_tx_bands(void *ctx, double (*out)[2], int max)
{
    out[0][0] = 144e6, out[0][1] = 148e6;
    return 1;
}
static rdof_bl_ring_t ring2; /* port 2's history (test_dual) */
static long f_iq_read(void *ctx, int rx_port, uint64_t sc, int8_t *out, long n, uint64_t *oldest, uint64_t *next)
{
    return rdof_bl_ring_read(rx_port == 2 ? &ring2 : &ring, sc, out, n, oldest, next);
}
static long f_iq_filled(void *ctx, int rx_port, uint64_t sc, long n)
{
    return rdof_bl_ring_filled(rx_port == 2 ? &ring2 : &ring, sc, n);
}
static double f_utc(void *ctx) { return 1.8e9; }
static const char *f_tune(void *ctx, const rdof_bl_tune_t *t, const char *who, char *why, size_t cap)
{
    if (ft.busy) {
        snprintf(why, cap, "the HTTP API's session s-1234 holds the SDR");
        return ft.busy;
    }
    if (t->ntaps > 4) {
        snprintf(why, cap, "4 taps at most");
        return "bad_request";
    }
    ft.asked = *t, ft.kind = 1, ft.polls = 2, ft.tunes++;
    snprintf(ft.who, sizeof ft.who, "%s", who);
    return NULL;
}
static int f_tune_state(void *ctx, int rx_port, char *why, size_t cap)
{
    if (ft.polls > 0) {
        ft.polls--;
        return 0;
    }
    if (ft.kind == 1 && ft.refuse) {
        ft.refuse = false, ft.kind = 0;
        snprintf(why, cap, "a tap outside the window");
        return -1;
    }
    if (ft.kind == 1) {
        const rdof_bl_tune_t *t = &ft.asked;
        ft.down = ft.restart;
        ft.center = t->center_hz == 0 ? NAN : isnan(t->center_hz) ? ft.center : t->center_hz;
        ft.gain = t->gain_db == RDOF_BL_TUNE_AUTO ? NAN : isnan(t->gain_db) ? ft.gain : t->gain_db;
        if (t->ntaps >= 0) {
            ft.ntaps = t->ntaps;
            memcpy(ft.taps, t->taps_hz, sizeof ft.taps);
        }
    } else if (ft.kind == 2) {
        ft.down = ft.restart;
        ft.center = ft.gain = NAN, ft.ntaps = 0;
    }
    ft.kind = 0;
    return 1;
}
static void f_untune(void *ctx, int rx_port) { ft.kind = 2, ft.polls = 1, ft.untunes++; }
static double f_sc_utc(void *ctx, uint64_t sc) { return 1.8e9 + (double)sc / 768000; }
static const char *f_can_tx(void *ctx) { return can_tx ? NULL : "no bench.tx"; }

static pthread_mutex_t txmu = PTHREAD_MUTEX_INITIALIZER; /* serve: the server's thread and the loop */
/* The fake transmitter: a 4-burst queue that airs a burst every 60 ms of the test's clock (tx_air). */
static struct {
    bool open, unkeyed, as_built;
    uint32_t freq;
    int cc, power;
    double power_dbm, dev_scale;
    uint8_t q[4][34];
    int qn;
    double next;
    uint8_t aired[600][34];
    int naired, keyups;
    int held;           /* tx_hold: -1 not asked */
    bool refuse_at_end; /* all in, then refused (a routed call's transceiver that found the channel busy) */
} tx;
static bool f_tx_open(void *ctx, uint32_t f, int cc, rdof_bench_power_t power, bool as_built, char *why, size_t cap)
{
    if (tx.open) {
        snprintf(why, cap, "already open");
        return false;
    }
    tx.open = true, tx.freq = f, tx.cc = cc, tx.power = power.level, tx.power_dbm = power.dbm, tx.qn = 0;
    tx.dev_scale = rdof_bench_dev_scale(power);
    tx.unkeyed = false, tx.as_built = as_built, tx.held = -1;
    if (isnan(power.dbm))
        snprintf(why, cap, "power %d noted", power.level);
    else
        snprintf(why, cap, "power_dbm %.1f noted", power.dbm);
    return true;
}
static void f_tx_hold(void *ctx, bool held) { tx.held = held; }
static int f_tx_space(void *ctx, char *why, size_t cap)
{
    pthread_mutex_lock(&txmu);
    int n = 4 - tx.qn;
    if (tx.refuse_at_end && !tx.qn && tx.unkeyed) {
        snprintf(why, cap, "the transmitter refused the call");
        n = -1;
    }
    pthread_mutex_unlock(&txmu);
    return n;
}
/* The carrier offsets asked for: at which push (of the bench's life), how far. */
static struct {
    int n, pushes, at[64];
    double hz[64];
    const char *refuse;
} offs;
static const char *f_tx_offset(void *ctx, double hz)
{
    if (offs.refuse)
        return offs.refuse;
    if (offs.n < 64)
        offs.at[offs.n] = offs.pushes, offs.hz[offs.n++] = hz;
    return NULL;
}
static void f_tx_push(void *ctx, uint8_t control, const uint8_t b[33])
{
    pthread_mutex_lock(&txmu);
    offs.pushes++;
    if (tx.qn == 0 && tx.unkeyed)
        tx.keyups++;
    tx.unkeyed = false;
    tx.q[tx.qn][0] = control;
    memcpy(tx.q[tx.qn++] + 1, b, 33);
    pthread_mutex_unlock(&txmu);
}
static void f_tx_unkey(void *ctx) { tx.unkeyed = true; }
static bool f_tx_idle(void *ctx)
{
    pthread_mutex_lock(&txmu);
    const bool idle = tx.qn == 0 && tx.unkeyed;
    pthread_mutex_unlock(&txmu);
    return idle;
}
static void f_tx_close(void *ctx) { tx.open = false; }
/* Air what's due by now (outside the engine's lock): the bursts, back to the engine as heard on channel ch. */
static void tx_air(rdof_bl_t *bl, double now, int ch)
{
    for (;;) {
        pthread_mutex_lock(&txmu);
        if (!tx.qn || now < tx.next) {
            pthread_mutex_unlock(&txmu);
            return;
        }
        uint8_t q[34];
        memcpy(q, tx.q[0], 34);
        if (tx.naired < 600)
            memcpy(tx.aired[tx.naired++], q, 34);
        memmove(tx.q[0], tx.q[1], sizeof tx.q[0] * 3);
        tx.qn--;
        tx.next = now + 0.06;
        const int cc = tx.cc;
        pthread_mutex_unlock(&txmu);
        rdof_bl_burst_t b = {.t = 1.8e9 + now, .ch = ch, .cc = (int8_t)cc, .family = 0};
        const uint8_t control = q[0];
        if (control & 0x40) {
            b.dt = control & 0x0F;
        } else if (control & 0x20) {
            b.dt = RDOF_BL_VOICE_SYNC;
        } else {
            b.dt = RDOF_BL_VOICE;
            b.n = (int8_t)(control & 0x0F);
        }
        memcpy(b.raw, q + 1, 33);
        if (ch >= 0)
            rdof_bl_burst(bl, &b);
    }
}

/* the repeater jobs: a fake repeater whose events the test queues */
static struct {
    bool open, closed;
    rdof_bl_rpt_cfg_t cfg;
    int polls, wakes;
    uint8_t wake_control;
    rdof_bl_rpt_ev_t ev[64];
    int nev;
} rp;
static bool f_rpt_open(void *ctx, const rdof_bl_rpt_cfg_t *cfg, char *why, size_t cap)
{
    rp.open = true, rp.closed = false, rp.cfg = *cfg, rp.polls = 0;
    return true;
}
static int f_rpt_state(void *ctx, char *why, size_t cap) { return ++rp.polls > 2 ? 1 : 0; }
static bool f_rpt_event(void *ctx, rdof_bl_rpt_ev_t *ev)
{
    if (!rp.nev)
        return false;
    *ev = rp.ev[0];
    memmove(rp.ev, rp.ev + 1, sizeof rp.ev[0] * (size_t)--rp.nev);
    return true;
}
static void f_rpt_wake(void *ctx, uint8_t control, const uint8_t b[33])
{
    rp.wakes++, rp.wake_control = control;
    rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_HEARD, .slot = 1, .control = control, .rssi = -60};
    memcpy(rp.ev[rp.nev - 1].burst, b, 33);
}
static void f_rpt_close(void *ctx) { rp.open = false, rp.closed = true; }

/* a path that frames the bursts again (the router's): only MS bursts go as built */
static bool routed;
static const char *f_why_family(void *ctx, int family)
{
    return routed && family != RDOF_FAMILY_MS ? "the router's transmitter frames the bursts with MS sync" : NULL;
}

/* the outbound jobs: a fake slot clock, a slot every 30 ms of the test's time from the key-up */
static struct {
    bool open, closed, unkeyed;
    rdof_bl_ob_cfg_t cfg;
    int polls;
    double now, t_key;
    long first, stop, skip_at;
    int skip_n;
    /* the voice: a duplex modem's queue a slot (prebuffer one), and what went out in each slot from the first */
    struct {
        uint8_t control, burst[33];
    } q[2][8];
    int qn[2], pushes, overflow;
    long queued;            /* the next slot the fake modem takes from its queue */
    bool has[2048];
    uint8_t control[2048], burst[2048][33];
} ob;
#define OB_BASE 1000000
static bool f_ob_open(void *ctx, const rdof_bl_ob_cfg_t *cfg, char *why, size_t cap)
{
    ob.open = true, ob.closed = ob.unkeyed = false, ob.cfg = *cfg, ob.polls = 0, ob.stop = -1;
    ob.qn[0] = ob.qn[1] = ob.pushes = ob.overflow = 0, ob.queued = -1;
    memset(ob.has, 0, sizeof ob.has);
    return true;
}
static void f_ob_push(void *ctx, int slot, uint8_t control, const uint8_t burst[33])
{
    const int s = slot - 1;
    ob.pushes++;
    if (ob.qn[s] == 8) {
        ob.overflow++;
        return;
    }
    ob.q[s][ob.qn[s]].control = control;
    memcpy(ob.q[s][ob.qn[s]].burst, burst, 33);
    ob.qn[s]++;
}
/* The fake modem queues slots [queued, next): each takes the head of its slot's queue, else an idle */
static void f_ob_take(long next)
{
    if (ob.queued < 0)
        ob.queued = ob.first;
    for (; ob.queued < next; ob.queued++) {
        const int s = (int)(ob.queued & 1);
        const long i = ob.queued - ob.first;
        if (!ob.qn[s] || i < 0 || i >= 2048)
            continue;
        ob.has[i] = true;
        ob.control[i] = ob.q[s][0].control;
        memcpy(ob.burst[i], ob.q[s][0].burst, 33);
        memmove(&ob.q[s][0], &ob.q[s][1], sizeof ob.q[s][0] * 7);
        ob.qn[s]--;
    }
}
static int f_ob_state(void *ctx, rdof_bl_ob_state_t *s, char *why, size_t cap)
{
    memset(s, 0, sizeof *s);
    s->base = OB_BASE, s->slot = 1440, s->rate = 48000, s->sync_off = 120 + 655, s->first = -1;
    s->ppm = -28;
    if (++ob.polls < 3)
        return 0;
    if (ob.polls == 3)
        ob.t_key = ob.now;
    s->keyed = s->on_air = true;
    s->first = ob.first;
    s->map_pos = OB_BASE, s->map_t = 1.9e9;
    s->next = ob.first + 2 + (long)((ob.now - ob.t_key) / 0.030); /* two slots queued ahead */
    if (ob.skip_n && s->next > ob.skip_at) { /* the clock fell behind once */
        s->skips = 1, s->last_from = ob.skip_at, s->last_to = ob.skip_at + ob.skip_n;
        s->next += ob.skip_n;
    }
    if (ob.stop >= 0 && s->next > ob.stop + 1) {
        s->next = ob.stop + 1;
        f_ob_take(s->next);
        return 2;
    }
    f_ob_take(s->next);
    return 1;
}
static void f_ob_unkey(void *ctx)
{
    rdof_bl_ob_state_t s;
    char why[8];
    ob.polls--; /* this poll doesn't count */
    f_ob_state(ctx, &s, why, sizeof why);
    ob.unkeyed = true, ob.stop = s.next;
}
static void f_ob_close(void *ctx) { ob.open = false, ob.closed = true; }
static void f_tx_limits(void *ctx, double *max_key_s, double *max_dbm, int *power)
{
    *max_key_s = 20, *max_dbm = 7, *power = -1;
}

static const rdof_bl_platform_t PLAT = {.device = f_device, .window = f_window, .freqs = f_freqs, .tx_bands = f_tx_bands,
                                        .iq_read = f_iq_read, .iq_filled = f_iq_filled, .utc = f_utc,
                                        .ppm_hold = f_ppm_hold, .sc_utc = f_sc_utc, .can_tx = f_can_tx, .tx_open = f_tx_open, .tx_space = f_tx_space,
                                        .tx_hold = f_tx_hold,
                                        .tx_push = f_tx_push, .tx_unkey = f_tx_unkey, .tx_idle = f_tx_idle,
                                        .tx_close = f_tx_close, .rpt_open = f_rpt_open, .rpt_state = f_rpt_state,
                                        .rpt_event = f_rpt_event, .rpt_wake = f_rpt_wake, .rpt_close = f_rpt_close,
                                        .tx_why_family = f_why_family, .ob_open = f_ob_open, .ob_state = f_ob_state,
                                        .ob_unkey = f_ob_unkey, .ob_close = f_ob_close, .ob_push = f_ob_push};

/* The same bench, one whose transmitter moves its carrier */
static rdof_bl_platform_t plat_offset(void)
{
    rdof_bl_platform_t p = PLAT;
    p.tx_offset = f_tx_offset;
    return p;
}

#if defined(RDOF_RUST) && RDOF_RUST
/* The same bench, one whose transmitter sends a lead before a voice call */
static struct {
    int n, at[8], kind[8], symbols[8];
    const char *refuse;
} leads;
static const char *f_tx_lead(void *ctx, const rdof_keylead_t *l, double *ks)
{
    if (leads.refuse)
        return leads.refuse;
    if (leads.n < 8)
        leads.at[leads.n] = offs.pushes, leads.kind[leads.n] = l->kind, leads.symbols[leads.n++] = l->symbols;
    *ks = rdof_keylead_key_to_sync_s(l, 4.0);
    return NULL;
}
static rdof_bl_platform_t plat_lead(void)
{
    rdof_bl_platform_t p = PLAT;
    p.tx_lead = f_tx_lead;
    return p;
}
#endif

/* ── helpers ── */

/* Everything c has to send, as text (binary payloads kept, NULs and all). */
static size_t drain(rdof_bl_t *bl, int c, char *out, size_t cap)
{
    size_t n = 0, k;
    while (n + 1 < cap && (k = rdof_bl_output(bl, c, (uint8_t *)out + n, cap - 1 - n)) > 0)
        n += k;
    out[n] = 0;
    return n;
}

static int ask(rdof_bl_t *bl, const char *req, double now)
{
    const int c = rdof_bl_open(bl, now);
    static char line[8192];
    snprintf(line, sizeof line, "%s\n", req);
    rdof_bl_input(bl, c, line, strlen(line), now);
    return c;
}

/* The value of "key":"..." or "key":N in text, as text. */
static bool field(const char *text, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(text, pat);
    if (!p)
        return false;
    p += strlen(pat);
    size_t k = 0;
    if (*p == '"') {
        for (p++; *p && *p != '"' && k + 1 < cap; p++)
            out[k++] = *p;
    } else {
        for (; *p && *p != ',' && *p != '}' && k + 1 < cap; p++)
            out[k++] = *p;
    }
    out[k] = 0;
    return true;
}

static bool is_json_lines(const char *text)
{
    static rdof_jnode_t nodes[2048];
    static char sb[65536];
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e)
            return false;
        rdof_jdoc_t d = {.nodes = nodes, .max = 2048, .buf = sb, .cap = sizeof sb};
        if (rdof_jparse(&d, p, (size_t)(e - p)) < 0) {
            printf("not JSON (%s): %.*s\n", d.error, (int)(e - p), p);
            return false;
        }
        p = e + 1;
    }
    return true;
}

static void test_ops(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    char out[65536], v[64];
    double now = 100;

    /* info: the window, the channels with their caps, the modem */
    int c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(is_json_lines(out) && strstr(out, "\"center\":438.225000") && strstr(out, "\"fs\":768000.0") &&
              strstr(out, "\"tx_lo\":437.225000,\"tx_hi\":439.225000") &&
              strstr(out, "\"tx\":null,\"tx_bands\":[[144.000000,148.000000]]"),
          "info: %s", out);
    CHECK(strstr(out, "{\"freq\":438.112500,\"ch\":1,\"id\":\"CH2\",\"in_window\":true,\"listed\":true,"
                      "\"caps\":[\"rx\",\"dmr\",\"iq\",\"mmdvm_tx\",\"sdr_tx\"],\"claimed_by\":null,\"rx_port\":1}") &&
              strstr(out, "{\"freq\":438.600000,\"ch\":null,\"id\":\"\",\"in_window\":false"),
          "info's channels: %s", out);
    CHECK(strstr(out, "\"name\":\"bench \\\"one\\\"\"") && strstr(out, "\"kind\":\"sdrmodem\"") &&
              strstr(out, "\"tx\":true"),
          "info's device and modem: %s", out);
    CHECK(rdof_bl_finished(bl, c), "info is one line");
    rdof_bl_closed(bl, c, now);

    /* a session, held by its connection; a second one */
    const int s1 = ask(bl, "{\"op\": \"session\", \"label\": \"hil-a\", \"max_s\": 60}", now);
    drain(bl, s1, out, sizeof out);
    char id1[16] = "", id2[16] = "";
    CHECK(field(out, "session", id1, sizeof id1) && !rdof_bl_finished(bl, s1), "session: %s", out);
    const int s2 = ask(bl, "{\"op\": \"session\", \"label\": \"hil-b\"}", now);
    drain(bl, s2, out, sizeof out);
    field(out, "session", id2, sizeof id2);
    CHECK(strcmp(id1, id2), "two sessions, two ids: %s %s", id1, id2);

    /* claims: a listed frequency, then the other session waits for it */
    char req[256];
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [438.1125]}", id1);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"claimed\":[438.112500],\"rx_port\":1,\"window\":{\"enabled\":true") && rdof_bl_finished(bl, c),
          "claim: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [438.1125], \"wait_max\": 5}", id2);
    const int w = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, w, out, sizeof out);
    CHECK(strstr(out, "\"state\":\"queued\",\"kind\":\"channel\"") && strstr(out, "\"label\":\"hil-a\"") &&
              !rdof_bl_finished(bl, w),
          "the second claim waits: %s", out);
    c = ask(bl, "{\"op\": \"status\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(is_json_lines(out) && strstr(out, "\"kind\":\"claim\"") && strstr(out, "\"waiting\":[{"), "status: %s", out);
    rdof_bl_closed(bl, c, now);
    /* not listed, and a cap it lacks */
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [439.525]}", id1);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "an unlisted frequency: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [438.0625], \"caps\": [\"mmdvm_tx\"]}",
             id1);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "no TX cap there: %s", out);
    rdof_bl_closed(bl, c, now);
    /* a frequency no channel lists but in a TX band (bench.tx.bands_hz): a transmit frequency, nothing more */
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [146.535], \"caps\": [\"tx\"]}",
             id1);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"claimed\":[146.535000]"), "a TX band frequency: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [146.52], \"caps\": [\"rx\"]}",
             id1);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "no receiver there, only the TX band: %s", out);
    rdof_bl_closed(bl, c, now);
    /* the first session releases: the wait is granted */
    snprintf(req, sizeof req, "{\"op\": \"release\", \"session\": \"%s\", \"freqs\": [438.1125]}", id1);
    c = ask(bl, req, now + 1);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"released\":[438.112500]"), "release: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_tick(bl, now + 1);
    drain(bl, w, out, sizeof out);
    CHECK(strstr(out, "\"state\":\"granted\"") && strstr(out, "\"claimed\":[438.112500]"), "granted: %s", out);
    rdof_bl_closed(bl, w, now);

    /* the modem: a hold, then the other session waits for it and times out */
    CHECK(rdof_bl_modem_wanted(bl) == 0, "nobody wants the modem yet");
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"hold\":true"), "info says a hold keeps the transmitter: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"hold\", \"session\": \"%s\", \"expect_s\": 20}", id2);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(field(out, "held", v, sizeof v) && atoi(v) > 0, "hold: %s", out);
    CHECK(rdof_bl_modem_wanted(bl) == 1, "a hold wants the modem (its owner stays paused)");
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"hold\", \"session\": \"%s\", \"wait_max\": 2}", id1);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"kind\":\"modem\"") && strstr(out, "\"eta_s\":20.0"), "the modem is held: %s", out);
    rdof_bl_tick(bl, now + 3);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"timeout\"") && rdof_bl_finished(bl, c), "the wait times out: %s", out);
    rdof_bl_closed(bl, c, now);

    /* the session's connection closes: its claims and hold go */
    rdof_bl_closed(bl, s2, now + 4);
    CHECK(rdof_bl_modem_wanted(bl) == 0, "the hold went with its session");
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(!strstr(out, "hil-b"), "the session's claims went with it: %s", out);
    rdof_bl_closed(bl, c, now);
    /* max_s ends a session */
    rdof_bl_tick(bl, now + 61);
    drain(bl, s1, out, sizeof out);
    CHECK(strstr(out, "{\"ended\":\"max_s\"}") && rdof_bl_finished(bl, s1), "max_s: %s", out);
    rdof_bl_closed(bl, s1, now);

    /* bursts: records for the channel's bursts, idle ones too (a repeater's hang); until_end */
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.1125, \"seconds\": 10, \"until_end\": true}", now);
    CHECK(rdof_bl_wants_bursts(bl), "bursts are wanted");
    for (int i = 0; i < 4; i++) {
        rdof_bl_burst_t b = {.ch = i < 3 ? 1 : 2, .t = 1.8e9 + 0.06 * i, .pos48 = 2880 * i + 40, .lag48 = 40,
                             .cfo_hz = 10.0f * i, .level_dbfs = -40,
                             .dt = i == 0 ? 1 : RDOF_BL_VOICE_SYNC, .n = 0, .slot = 1, .family = 1, .cc = 2};
        b.raw[0] = (uint8_t)i;
        rdof_bl_burst(bl, &b);
    }
    rdof_bl_burst_t idle = {.ch = 1, .t = 1.8e9 + 0.3, .dt = 9, .family = 1};
    rdof_bl_burst(bl, &idle);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(is_json_lines(out) && strstr(out, "{\"ready\":1800000000.000}") &&
              strstr(out, "\"kind\":\"VLC_HDR\"") && strstr(out, "\"kind\":\"VLC_HDR\",\"dt\":1") && strstr(out, "\"sync\":\"MS_DATA\",") && strstr(out, "\"sync\":\"MS_VOICE\",") &&
              strstr(out, "\"dt_prev_ms\":60.000,\"grid_n\":2,\"grid_err_ms\":0.000,\"slot_ab\":\"A\"") &&
              strstr(out, "\"kind\":\"IDLE\"") && !strstr(out, "\"t_rel_ms\":180") &&
              strstr(out, "\"cfo_hz\":10.0,\"cfo_tol_hz\":null,"),
          "burst records: %s", out);
    /* t and sc at the sync's center: 655 samples (48 kS/s) past the first symbol, the demodulator's lag (40) taken
     * off its position and time; sc in the 768 kS/s window's count */
    CHECK(strstr(out, "\"t\":1800000000.012813,\"sc\":10480,") &&
              strstr(out, "\"t\":1800000000.072813,\"sc\":56560,"), "sync centers: %s", out);
    rdof_bl_tick(bl, now + 0.5);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"done\":{\"bursts\":4,\"reason\":\"ended\"") &&
              strstr(out, "\"kinds\":{\"VLC_HDR\":1,\"IDLE\":1,\"VOICE_A\":2}") && strstr(out, "\"MS_DATA\":2"),
          "the summary: %s", out);
    rdof_bl_closed(bl, c, now);
    CHECK(!rdof_bl_wants_bursts(bl), "no bursts wanted once it's done");
    /* a BS burst's CACH and TACT, the sync's own bit errors, what the receiver lost */
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.1125, \"seconds\": 1}", now);
    {
        rdof_bl_burst_t b = {.ch = 1, .t = 1.8e9 + 1, .dt = 9, .slot = 2, .family = RDOF_FAMILY_BS, .cc = 1,
                             .sync_errors = 5 /* the demod's: sync and slot type together */};
        const uint8_t payload[12] = {0};
        rdof_data_burst(payload, 9, 1, rdof_data_sync(rdof_family_voice_sync(RDOF_FAMILY_BS)), b.raw);
        b.raw[14] ^= 0x10; /* one bit of the sync field (bits 108-155): bit 115 */
        uint8_t c24[24];
        rdof_encode_cach(2, 1, 3, c24);
        c24[0] ^= 1; /* a TACT bit: Hamming(7,4) corrects it */
        rdof_bits_to_bytes(c24, 24, b.cach);
        b.has_cach = true;
        rdof_bl_burst(bl, &b);
        rdof_bl_burst_t m = {.ch = 1, .t = 1.8e9 + 1.06, .dt = 3, .slot = 1, .family = RDOF_FAMILY_MS, .cc = 1};
        rdof_bl_burst(bl, &m);
    }
    rdof_bl_tick(bl, now);
    rdof_bl_tick(bl, now + 1.5);
    drain(bl, c, out, sizeof out);
    char hx[8];
    {
        uint8_t c24[24], c3[3];
        rdof_encode_cach(2, 1, 3, c24);
        c24[0] ^= 1;
        rdof_bits_to_bytes(c24, 24, c3);
        snprintf(hx, sizeof hx, "%02x%02x%02x", c3[0], c3[1], c3[2]);
    }
    char want[160];
    snprintf(want, sizeof want, "\"cach\":\"%s\",\"cach_at\":1,\"cach_tc\":1,\"cach_lcss\":3,\"cach_tact_errors\":1", hx);
    CHECK(strstr(out, want) && strstr(out, "\"sync\":\"BS_DATA\",\"sync_errors\":1,"), "a BS burst's CACH: %s", out);
    CHECK(strstr(out, "\"kind\":\"CSBK\"") && strstr(out, "\"cach\":null"), "no CACH on an MS burst: %s", out);
    CHECK(strstr(out, "\"lost\":{\"overflows\":0,\"dsp_skipped\":0,\"decode_dropped\":0,\"queue_drops\":0},"
                      "\"complete\":true"), "nothing lost: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"features\":{\"hold\":true,\"bursts_cach\":true,\"bursts_lost\":true,\"bursts_envelope\":true,\"bursts_ramp\":true,\"bursts_trace\":true,\"capture_raw\":false,\"bursts_raw\":false,\"dev_scale\":true,\"noise\":false,\"lead\":false,\"rx_port\":false,\"rx_port_stream\":false,\"measure\":false,\"tx_port\":false},\"rx_ports\":1,"), "info names the features: %.300s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.6}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "no receiver channel there: %s", out);
    rdof_bl_closed(bl, c, now);

    /* a capture: pre-roll from the ring, then what comes, cs8 frames, the metadata */
    rdof_bl_ring_init(&ring, 768000);
    float iq[2 * 1000];
    long clipped = 0;
    for (int k = 0; k < 2000; k++)
        iq[k] = k == 0 ? 2.0f : 0.5f;
    for (int k = 0; k < 77; k++) /* 77000 samples: 0.1 s */
        rdof_bl_ring_put(&ring, iq, 1000, &clipped);
    CHECK(clipped == 77, "the clipped samples counted: %ld", clipped);
    c = ask(bl, "{\"op\": \"capture\", \"freq\": 438.1125, \"seconds\": 0.05, \"pre_s\": 0.05}", now);
    rdof_bl_tick(bl, now);
    size_t n = drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"ready\":1800000000.05026") && strstr(out, "\"pre_s\":0.050"), "capture ready: %.200s", out);
    CHECK(rdof_bl_wants_iq(bl), "I/Q wanted");
    static char all[300000];
    size_t total = n;
    memcpy(all, out, n);
    for (int k = 0; k < 40; k++)
        rdof_bl_ring_put(&ring, iq, 1000, &clipped);
    rdof_bl_tick(bl, now + 0.1);
    total += drain(bl, c, all + total, sizeof all - total);
    all[total] = 0;
    /* parse it: lines and payloads */
    long samples = 0, frames = 0;
    bool bad = false;
    char *p = all, *done = NULL;
    while (p < all + total) {
        char *e = memchr(p, '\n', (size_t)(all + total - p));
        if (!e)
            break;
        *e = 0;
        char b[32];
        if (field(p, "bytes", b, sizeof b)) {
            const long nb = atol(b);
            char *pl = e + 1;
            for (long i = 0; i < nb; i++)
                bad |= pl[i] != 64 && pl[i] != 127;
            samples += nb / 2, frames++;
            p = pl + nb;
        } else {
            if (strstr(p, "\"done\""))
                done = p;
            p = e + 1;
        }
    }
    CHECK(samples == 76800 && frames >= 10 && !bad, "%ld samples in %ld frames (bad %d)", samples, frames, bad);
    CHECK(done && strstr(done, "\"fmt\":\"cs8\"") && strstr(done, "\"samples\":76800") &&
              strstr(done, "\"fs\":768000.0") && strstr(done, "\"t0\":1800000000.050260"),
          "the metadata: %s", done ? done : "(none)");
    CHECK(rdof_bl_finished(bl, c), "the capture is over");
    rdof_bl_closed(bl, c, now);
    CHECK(!rdof_bl_wants_iq(bl), "no I/Q wanted after it");
    c = ask(bl, "{\"op\": \"capture\", \"freq\": 438.6, \"seconds\": 1}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "outside the window: %s", out);
    rdof_bl_closed(bl, c, now);

    /* a session's capture grows by the time a request of the same session waited on another session */
    {
        char ida[16] = "", idb[16] = "", rq[160];
        const int sa = ask(bl, "{\"op\": \"session\", \"label\": \"cap\"}", now);
        drain(bl, sa, out, sizeof out);
        field(out, "session", ida, sizeof ida);
        const int sb = ask(bl, "{\"op\": \"session\", \"label\": \"other\"}", now);
        drain(bl, sb, out, sizeof out);
        field(out, "session", idb, sizeof idb);
        snprintf(rq, sizeof rq, "{\"op\": \"hold\", \"session\": \"%s\"}", idb);
        const int hb = ask(bl, rq, now);
        rdof_bl_tick(bl, now);
        drain(bl, hb, out, sizeof out);
        CHECK(strstr(out, "\"held\""), "the other session holds the modem: %s", out);
        snprintf(rq, sizeof rq, "{\"op\": \"capture\", \"session\": \"%s\", \"freq\": 438.1125, \"seconds\": 0.02, "
                                "\"pre_s\": 0}", ida);
        const int cap = ask(bl, rq, now);
        static char grown[300000];
        size_t got = drain(bl, cap, grown, sizeof grown);
        snprintf(rq, sizeof rq, "{\"op\": \"hold\", \"session\": \"%s\", \"wait_max\": 60}", ida);
        const int ha = ask(bl, rq, now);
        rdof_bl_tick(bl, now);
        drain(bl, ha, out, sizeof out);
        CHECK(strstr(out, "\"state\":\"queued\"") != NULL, "the same session's hold waits: %s", out);
        for (int k = 0; k < 30; k++) /* 30000 samples: past the 15360 asked for */
            rdof_bl_ring_put(&ring, iq, 1000, &clipped);
        for (int k = 0; k < 10; k++) {
            rdof_bl_tick(bl, now + 0.05);
            got += drain(bl, cap, grown + got, sizeof grown - got);
        }
        CHECK(!rdof_bl_finished(bl, cap), "the capture goes on while the request waits");
        rdof_bl_closed(bl, sb, now + 0.05); /* its hold goes with it */
        rdof_bl_closed(bl, hb, now + 0.05);
        rdof_bl_tick(bl, now + 0.05);
        drain(bl, ha, out, sizeof out);
        CHECK(strstr(out, "\"state\":\"granted\"") && strstr(out, "\"extended\":1"), "granted: %s", out);
        for (int k = 0; k < 30; k++)
            rdof_bl_ring_put(&ring, iq, 1000, &clipped);
        for (int k = 0; k < 10; k++) {
            rdof_bl_tick(bl, now + 0.1);
            got += drain(bl, cap, grown + got, sizeof grown - got);
        }
        grown[got] = 0;
        char *last = grown + got;
        while (last > grown && last[-2] != '\n')
            last--;
        CHECK(rdof_bl_finished(bl, cap) && strstr(last, "\"done\"") && field(last, "samples", v, sizeof v) &&
                  labs(atol(v) - 53760) < 16,
              "15360 samples and the 38400 of the wait: %s", last);
        rdof_bl_closed(bl, cap, now + 0.1);
        rdof_bl_closed(bl, ha, now + 0.1);
        rdof_bl_closed(bl, sa, now + 0.1);
    }

    /* what isn't here yet, and nonsense */
    c = ask(bl, "{\"op\": \"bridge\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\""), "bridge: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": ", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\""), "a broken request: %s", out);
    rdof_bl_closed(bl, c, now);
    /* an empty line, on a fresh bench and on one whose connection has had a request */
    rdof_bl_t *fresh = rdof_bl_new(&PLAT);
    c = rdof_bl_open(fresh, now);
    rdof_bl_input(fresh, c, "\n", 1, now);
    drain(fresh, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\"") && rdof_bl_finished(fresh, c), "an empty line, first: %s", out);
    rdof_bl_closed(fresh, c, now);
    rdof_bl_free(fresh);
    c = ask(bl, "", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\""), "an empty line: %s", out);
    rdof_bl_closed(bl, c, now);
    /* all connections in use */
    int cs[RDOF_BL_CONNS];
    for (int k = 0; k < RDOF_BL_CONNS; k++)
        cs[k] = rdof_bl_open(bl, now);
    CHECK(rdof_bl_open(bl, now) < 0, "one connection too many is refused");
    for (int k = 0; k < RDOF_BL_CONNS; k++)
        rdof_bl_closed(bl, cs[k], now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── run: bench_tx jobs on the fake transmitter, heard back by a listen job ── */

/* ── trigger: a channel cut from the history, a level trigger on it ── */

static uint32_t rng = 1;
static float noise(void)
{
    rng = rng * 1664525u + 1013904223u;
    return ((float)(rng >> 8) / 16777216.0f - 0.5f) * 0.04f; /* about +-2.5 LSB of cs8 */
}

/* fs = 768 kS/s from 438.225 MHz: `ms` of noise, plus a tone at off_hz from center (amplitude amp, 0 none). */
static void put_tone(double ms, double off_hz, float amp)
{
    static uint64_t n_all;
    float iq[2 * 768];
    for (int b = 0; b < (int)(ms + 0.5); b++) {
        for (int i = 0; i < 768; i++, n_all++) {
            const double ph = 2 * M_PI * off_hz * (double)n_all / 768000;
            iq[2 * i] = noise() + amp * (float)cos(ph);
            iq[2 * i + 1] = noise() + amp * (float)sin(ph);
        }
        rdof_bl_ring_put(&ring, iq, 768, NULL);
    }
}

/* Ticks and drains c while `ms` of signal goes in, 10 ms at a time. */
static size_t trig_run(rdof_bl_t *bl, int c, double *now, double ms, double off_hz, float amp, char *all,
                       size_t total, size_t cap)
{
    for (double t = 0; t < ms; t += 10) {
        put_tone(10, off_hz, amp);
        *now += 0.01;
        rdof_bl_tick(bl, *now);
        total += drain(bl, c, all + total, cap - total);
    }
    rdof_bl_tick(bl, *now);
    total += drain(bl, c, all + total, cap - total);
    all[total] = 0;
    return total;
}

/* A floor over a band the channelizer quantizes to exact zeros (the Pluto's, quiet at VHF): those blocks left out,
 * not a -150 dB floor every carrier is over (nor one no rise ever passes) */
static double armed_floor(double zero_ms, double noise_ms, int reps)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 2000;
    static char all[1 << 18];
    rdof_bl_ring_init(&ring, 768000);
    static float z[2 * 768];
    for (int r = 0; r < reps; r++) {
        for (int k = 0; k < (int)zero_ms; k++)
            rdof_bl_ring_put(&ring, z, 768, NULL);
        put_tone(noise_ms, 0, 0);
    }
    int c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"bw\":12500,\"pre_s\":0.05,\"post_s\":0.1,"
                    "\"threshold_db\":10,\"min_ms\":5,\"floor_s\":0.2,\"timeout_s\":5,\"fmt\":\"cf32\"}", now);
    for (int i = 0; i < 4; i++)
        rdof_bl_tick(bl, now += 0.01);
    drain(bl, c, all, sizeof all);
    char v[32] = "";
    const char *a = strstr(all, "{\"armed\":");
    const double f = a && field(a, "floor_db", v, sizeof v) ? atof(v) : NAN;
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
    rdof_bl_ring_free(&ring);
    return f;
}

static void test_zero_floor(void)
{
    const double noise = armed_floor(0, 300, 1), zeros = armed_floor(300, 0, 1), mixed = armed_floor(15, 10, 12);
    CHECK(isfinite(noise) && zeros == -100.0, "all zeros: under the last bit (%.1f), not -150", zeros);
    CHECK(fabs(mixed - noise) < 4, "60 %% zero blocks: the noise's floor (%.1f), not theirs (noise alone %.1f)", mixed,
          noise);
}

static void test_trigger(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 2000;
    static char all[1 << 20];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(300, 0, 0); /* 0.3 s of noise in the history: the floor */
    int c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"bw\":12500,\"pre_s\":0.05,\"post_s\":0.1,"
                    "\"threshold_db\":10,\"min_ms\":5,\"floor_s\":0.2,\"timeout_s\":5,\"fmt\":\"cf32\"}", now);
    /* a strong tone 50 kHz away first (another channel): it mustn't fire */
    size_t total = trig_run(bl, c, &now, 200, 438.1625e6 - 438.225e6, 0.3f, all, 0, sizeof all);
    CHECK(strstr(all, "{\"armed\":{\"floor_db\":") && !strstr(all, "\"iq\"") && !strstr(all, "\"error\""),
          "armed from the history, a neighbor ignored: %.300s", all);
    CHECK(rdof_bl_wants_iq(bl), "a trigger wants I/Q");
    /* then the channel's own: 1 kHz up, 0.3 s */
    total = trig_run(bl, c, &now, 300, 438.1125e6 + 1000 - 438.225e6, 0.3f, all, total, sizeof all);
    total = trig_run(bl, c, &now, 100, 0, 0, all, total, sizeof all);
    long samples = 0, frames = 0, next_idx = 0;
    bool order = true;
    double p_pre = 0, p_sig = 0;
    long n_pre = 0, n_sig = 0;
    char *p = all, *done = NULL;
    while (p < all + total) {
        char *e = memchr(p, '\n', (size_t)(all + total - p));
        if (!e)
            break;
        *e = 0;
        char b[32], sc[32];
        if (field(p, "bytes", b, sizeof b) && field(p, "sc", sc, sizeof sc)) {
            const long nb = atol(b), idx = atol(sc);
            order &= idx == next_idx;
            const float *y = (const float *)(e + 1);
            for (long i = 0; i < nb / 8; i++) {
                float v[2];
                memcpy(v, (const char *)y + 8 * i, 8);
                const double pw = (double)v[0] * v[0] + (double)v[1] * v[1];
                if (idx + i < 2000)
                    p_pre += pw, n_pre++;
                else if (idx + i > 2600 && idx + i < 6000)
                    p_sig += pw, n_sig++;
            }
            samples += nb / 8, frames++;
            next_idx = idx + nb / 8;
            p = e + 1 + nb;
        } else {
            if (strstr(p, "\"done\""))
                done = p;
            p = e + 1;
        }
    }
    char v[32];
    CHECK(done && field(done, "samples", v, sizeof v) && atol(v) == samples && samples > 7000 && samples < 7400 &&
              order, "%ld samples in %ld frames, in order %d: %s", samples, frames, order, done ? done : "(none)");
    CHECK(done && field(done, "signal_start_sample", v, sizeof v) && labs(atol(v) - 2400) < 60,
          "the rise 50 ms in: %s", v);
    CHECK(done && field(done, "snr_db", v, sizeof v) && atof(v) > 25 && strstr(done, "\"rate\":48000.000") &&
              strstr(done, "\"fmt\":\"cf32\""), "the metadata: %s", done ? done : "(none)");
    const double db = 10 * log10((p_sig / n_sig) / (p_pre / n_pre + 1e-30));
    CHECK(n_pre && n_sig && db > 25, "the tone in the samples, not before: %.1f dB", db);
    rdof_bl_tick(bl, now);
    CHECK(rdof_bl_finished(bl, c) && !rdof_bl_wants_iq(bl), "the trigger is over");
    rdof_bl_closed(bl, c, now);

    /* until_end and cs16: it runs while the signal lasts, then post_s more */
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"pre_s\":0,\"post_s\":0.05,\"min_ms\":5,\"floor_db\":-50,"
                "\"until_end\":true,\"max_s\":5,\"timeout_s\":5,\"fmt\":\"cs16\"}", now);
    total = trig_run(bl, c, &now, 50, 0, 0, all, 0, sizeof all);
    CHECK(strstr(all, "\"armed\":{\"floor_db\":-50.0"), "a given floor arms at once: %s", all);
    total = trig_run(bl, c, &now, 400, 438.1125e6 - 438.225e6, 0.3f, all, total, sizeof all);
    total = trig_run(bl, c, &now, 200, 0, 0, all, total, sizeof all);
    done = NULL;
    for (size_t i = 0; i + 7 < total && !done; i++)
        if (!memcmp(all + i, "{\"done\"", 7))
            done = all + i;
    CHECK(done && field(done, "samples", v, sizeof v) && labs(atol(v) - 21600) < 300 &&
              strstr(done, "\"fmt\":\"cs16\""), "0.4 s of signal and 50 ms after: %s", done ? done : "(none)");
    rdof_bl_closed(bl, c, now);

    /* nothing comes */
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"floor_db\":-50,\"timeout_s\":0.1}", now);
    trig_run(bl, c, &now, 200, 0, 0, all, 0, sizeof all);
    CHECK(strstr(all, "\"code\":\"no_signal\""), "no_signal: %s", all);
    CHECK(strstr(all, "the loudest 1 ms") && strstr(all, "fell behind the history 0 times"), "why no signal: %s", all);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.6}", now);
    drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "\"code\":\"refused\""), "outside the window: %s", all);
    rdof_bl_closed(bl, c, now);
    CHECK(!rdof_bl_wants_iq(bl), "no I/Q wanted after them");
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── no wideband history: the channels' own outputs (an FPGA channelizer's, fake_chs.h) ── */

/* The mean frequency (Hz) of cf32 outputs [a, b) of a trigger's or capture's frames in all */
static double iq_hz(char *all, size_t total, long a, long b, long *n_out)
{
    double sum = 0;
    long n = 0;
    float pi = 0, pq = 0;
    bool have = false;
    char *p = all;
    while (p < all + total) {
        char *e = memchr(p, '\n', (size_t)(all + total - p));
        if (!e)
            break;
        char bs[32], sc[32];
        if (strncmp(p, "{\"iq\"", 5) || !field(p, "bytes", bs, sizeof bs) || !field(p, "sc", sc, sizeof sc)) {
            p = e + 1;
            continue;
        }
        const long nb = atol(bs), idx = atol(sc);
        for (long i = 0; i < nb / 8; i++) {
            float v[2];
            memcpy(v, e + 1 + 8 * i, 8);
            if (idx + i >= a && idx + i < b && have)
                sum += atan2(v[1] * pi - v[0] * pq, v[0] * pi + v[1] * pq), n++;
            pi = v[0], pq = v[1], have = true;
        }
        p = e + 1 + nb;
    }
    if (n_out)
        *n_out = n;
    return n ? sum / n * 48000 / (2 * M_PI) : NAN;
}

static size_t track_run(rdof_bl_t *bl, int c, double *now, double ms, double off_hz, bool fsk, bool on, char *all,
                        size_t total, size_t cap);

/* run: read as even runs (ch_read_run, the W12's) */
static void test_chan(bool run)
{
    rdof_bl_platform_t pl = PLAT;
    pl.iq_read = NULL, pl.iq_filled = NULL;
    pl.ch_open = fchs_open, pl.ch_read = fchs_read, pl.ch_close = fchs_close;
    pl.ch_read_run = run ? fchs_read_run : NULL;
    rdof_bl_t *bl = rdof_bl_new(&pl);
    double now = 2500;
    static char all[1 << 21];
    char v[32];
    rdof_bl_ring_init(&ring, 768000);
    const double chans[] = {438.1125e6, 438.1625e6};
    fchs_init(&ring, 768000, 438.225e6, chans, 2);
    const double on = 438.1125e6 + 1000 - 438.225e6; /* the carrier, 1 kHz up */

    int c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "\"iq\":\"channels\""), "info says the channels' I/Q: %.300s", all);
    rdof_bl_closed(bl, c, now);

    /* trigger: the floor learned from the channel, the rise, the AFC moving the NCO 400 Hz mid-signal */
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"pre_s\":0.05,\"post_s\":0.2,\"threshold_db\":10,"
                "\"min_ms\":5,\"floor_s\":0.2,\"timeout_s\":5,\"fmt\":\"cf32\"}", now);
    size_t total = trig_run(bl, c, &now, 300, 0, 0, all, 0, sizeof all);
    CHECK(fchs.opened == 1 && strstr(all, "{\"armed\":{\"floor_db\":") && !strstr(all, "\"error\""),
          "armed from the channel's own floor: %.300s", all);
    fchs.step_hz[0] = 400, fchs.step_sc[0] = ring.w + 76800; /* 100 ms into the signal */
    total = trig_run(bl, c, &now, 300, on, 0.3f, all, total, sizeof all);
    total = trig_run(bl, c, &now, 100, 0, 0, all, total, sizeof all);
    const char *done = memmem(all, total, "{\"done\"", 7);
    long n1 = 0, n2 = 0;
    const double f1 = iq_hz(all, total, 2600, 6900, &n1), f2 = iq_hz(all, total, 7500, 12000, &n2);
    CHECK(done && field(done, "samples", v, sizeof v) && labs(atol(v) - 12000) < 60, "pre_s and post_s: %s",
          done ? done : all);
    CHECK(done && field(done, "signal_start_sample", v, sizeof v) && labs(atol(v) - 2400) < 60, "the rise 50 ms in: %s",
          v);
    CHECK(done && field(done, "snr_db", v, sizeof v) && atof(v) > 20 && strstr(done, "\"gap_samples\":0,"),
          "the level: %s", done ? done : "(none)");
    CHECK(n1 > 4000 && n2 > 4000 && fabs(f1 - 1000) < 15 && fabs(f2 - 1000) < 15,
          "1 kHz up before the NCO step and after it: %.1f, %.1f Hz", f1, f2);
    rdof_bl_tick(bl, now);
    rdof_bl_closed(bl, c, now);
    CHECK(fchs.closed == 1, "the channel closed with the trigger: %d", fchs.closed);

    /* capture: from now, cs16 and cf32 at 48 kS/s centered on freq, the filler counted */
    fchs.step_sc[0] = UINT64_MAX;
    c = ask(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.3,\"pre_s\":0,\"fmt\":\"cf32\"}", now);
    total = drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "{\"ready\":") && strstr(all, "\"fs\":48000.000,\"fmt\":\"cf32\",\"sc0\":0,\"channel\":true"),
          "ready: %s", all);
    for (int k = 0; k < 40; k++) {
        put_tone(10, on, 0.3f);
        if (k == 20)
            rdof_bl_ring_mark_filler(&ring, 1600); /* 100 instants lost */
        now += 0.01;
        rdof_bl_tick(bl, now);
        total += drain(bl, c, all + total, sizeof all - total);
    }
    all[total] = 0;
    done = memmem(all, total, "{\"done\"", 7);
    const double fc = iq_hz(all, total, 100, 9000, &n1);
    CHECK(done && field(done, "samples", v, sizeof v) && labs(atol(v) - 14400) < 20 && strstr(done, "\"channel\":true") &&
              strstr(done, "\"center\":438112500.0") && field(done, "gap_samples", v, sizeof v) && labs(atol(v) - 100) < 3,
          "0.3 s of the channel, 100 filler: %s", done ? done : all);
    CHECK(fabs(fc - 1000) < 15, "the carrier 1 kHz up: %.1f Hz", fc);
    rdof_bl_closed(bl, c, now);

    /* a capture's pre-roll from the channel's history, as from the wideband ring */
    c = ask(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.2,\"pre_s\":0.5}", now);
    total = drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "\"pre_s\":0.500,\"fs\":48000.000,\"fmt\":\"cs16\""), "ready, 0.5 s back: %s", all);
    for (int k = 0; k < 30; k++) {
        put_tone(10, on, 0.3f);
        now += 0.01;
        rdof_bl_tick(bl, now);
        total += drain(bl, c, all + total, sizeof all - total);
    }
    done = memmem(all, total, "{\"done\"", 7);
    CHECK(done && field(done, "samples", v, sizeof v) && labs(atol(v) - 33600) < 20 && strstr(done, "\"pre_s\":0.500,") &&
              strstr(done, "\"fmt\":\"cs16\""),
          "0.7 s, 0.5 of it from before: %s", done ? done : all);
    rdof_bl_closed(bl, c, now);

    /* track: the carrier followed through the NCO's step, its floor from the channel's history (quiet first) */
    for (int k = 0; k < 30; k++) {
        put_tone(10, 0, 0);
        now += 0.01;
        rdof_bl_tick(bl, now);
    }
    c = ask(bl, "{\"op\":\"track\",\"freq\":438.1125,\"floor_s\":0.2,\"drift_s\":1.5,\"timeout_s\":5}", now);
    total = track_run(bl, c, &now, 300, 0, false, false, all, 0, sizeof all);
    fchs.step_hz[0] = -300, fchs.step_sc[0] = ring.w + 768000;
    total = track_run(bl, c, &now, 2000, on - 850, false, true, all, total, sizeof all); /* 150 Hz up */
    total = track_run(bl, c, &now, 800, 0, false, false, all, total, sizeof all);
    done = memmem(all, total, "{\"done\"", 7);
    int lines = 0, off_lines = 0;
    for (char *p = all; (p = strstr(p, "{\"track\"")); p++, lines++)
        if (field(p, "hz", v, sizeof v) && fabs(atof(v) - 150) > 25 &&
            !(strstr(p, "\"transient\":true") && strstr(p, "\"transient\":true") < strchr(p, '\n')))
            off_lines++;
    CHECK(done && field(done, "settled_hz", v, sizeof v) && fabs(atof(v) - 150) < 10 && lines >= 18 && !off_lines,
          "settled on 150 Hz through the step, %d lines, %d off: %.600s", lines, off_lines, done ? done : all);
    rdof_bl_closed(bl, c, now);

    /* refused: no channel there */
    c = ask(bl, "{\"op\":\"capture\",\"freq\":438.275,\"seconds\":1}", now);
    drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "\"code\":\"unsupported\"") && strstr(all, "isn't in one of the receiver's channels"),
          "not a channel: %s", all);
    rdof_bl_closed(bl, c, now);
    CHECK(fchs.opened == fchs.closed, "no channel left open: %d %d", fchs.opened, fchs.closed);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── a bursts stream's envelope: segments with their edges, tied to their bursts ── */

static int env_tick_ms = 10; /* a tick every this many ms of signal */
static size_t env_run(rdof_bl_t *bl, int c, double *now, double ms, float amp, char *all, size_t total, size_t cap)
{
    static long put_ms; /* across calls: a tick interval longer than a call's signal spans calls */
    for (double t = 0; t < ms - 0.5; t += 1) {
        put_tone(1, -112500, amp);
        if (++put_ms % env_tick_ms == 0) {
            *now += env_tick_ms / 1000.0;
            rdof_bl_tick(bl, *now);
            total += drain(bl, c, all + total, cap - total);
        }
    }
    all[total] = 0;
    return total;
}

static void env_burst_at(rdof_bl_t *bl, uint64_t start_sc, double t)
{
    rdof_bl_burst_t b = {.ch = 1, .t = t, .pos48 = (int64_t)(start_sc / 16), .level_dbfs = -10, .dt = 1, .family = 1,
                         .cc = 2};
    rdof_bl_burst(bl, &b);
}

/* A W12's envelope: a 2 s history, the floor from 1 s back, a 1.5 s key-up of bursts with --ramp, a tick every
 * tick_ms. It keeps up: no gap in its outputs. A W12's line ticks came up to 0.6 s apart, and at 0.5 s of input a
 * tick its envelope fell behind the history 0.8 s into a key-up (2026-11-30) */
static void test_envelope_keyup(int tick_ms)
{
    const uint32_t rng0 = rng; /* the noise after it as without it: a later test's thresholds were set on that */
    env_tick_ms = tick_ms;
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 2600;
    static char all[1 << 20];
    rdof_bl_ring_init(&ring, 2 * 768000);
    put_tone(2000, 0, 0);
    int c = ask(bl, "{\"op\":\"bursts\",\"freq\":438.1125,\"seconds\":5,\"envelope\":true,\"ramp\":true}", now);
    size_t total = drain(bl, c, all, sizeof all);
    total = env_run(bl, c, &now, 1700, 0, all, total, sizeof all);
    for (int k = 0; k < 25; k++) {
        const uint64_t s = ring.w;
        total = env_run(bl, c, &now, 28, 0.3f, all, total, sizeof all);
        env_burst_at(bl, s, 1.8e9 + 0.06 * k);
        total = env_run(bl, c, &now, 32, 0, all, total, sizeof all);
    }
    total = env_run(bl, c, &now, 1000, 0, all, total, sizeof all);
    for (int i = 0; i < 400 && !strstr(all, "{\"done\""); i++) {
        now += 0.01;
        put_tone(10, 0, 0);
        rdof_bl_tick(bl, now);
        total += drain(bl, c, all + total, sizeof all - total);
    }
    const char *done = strstr(all, "{\"done\"");
    char v[64];
    CHECK(done && field(done, "gap_samples", v, sizeof v) && atol(v) == 0, "no gap: %.1500s", done ? done : all);
    CHECK(done && strstr(done, "\"reader\":{\"out_waits\":0,") && field(done, "slack_min_ms", v, sizeof v) &&
              atof(v) > 100, "ticks %d ms apart: the reader kept ahead: %.1500s", tick_ms, done ? done : all);
    int n = 0;
    for (const char *p = all; (p = strstr(p, "{\"segment\"")); p++)
        n += !!strstr(p, "\"open_start\":false") && strstr(p, "\"open_start\":false") < strchr(p, '\n');
    CHECK(n == 25, "ticks %d ms apart: 25 whole segments, got %d", tick_ms, n);
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
    env_tick_ms = 10;
    rng = rng0;
}

/* A burst from the DSP doesn't wait for a tick: a tick holds the engine's lock through a trigger's work (an
 * envelope's 0.5 s of input on a W12, its DSP stalled and its input ring overflowed) */
static void test_burst_lock(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    const double now = 1000;
    int c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.1125, \"seconds\": 10}", now);
    /* a burst queued: the tick reads the window for it under the lock, and another comes in from the probe then */
    const rdof_bl_burst_t b = {.ch = 1, .t = 1.8e9 - 0.06, .dt = RDOF_BL_VOICE_SYNC, .slot = 1, .family = 1, .cc = 1};
    rdof_bl_burst(bl, &b);
    ft.probe_done = 0;
    ft.probe = bl;
    rdof_bl_tick(bl, now);
    for (int i = 0; i < 1000 && !ft.probe_done; i++)
        usleep(1000);
    CHECK(!ft.probe && ft.probe_done, "the probe ran");
    ft.probe = NULL;
    rdof_bl_tick(bl, now + 0.1);
    static char out[1 << 14];
    drain(bl, c, out, sizeof out);
    int n = 0;
    for (const char *q = out; (q = strstr(q, "\"sync\":\"MS_VOICE\"")); q++)
        n++;
    CHECK(n == 2, "both bursts came out: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}

static void test_envelope(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 2500;
    static char all[1 << 18];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(300, 0, 0);
    int c = ask(bl, "{\"op\":\"bursts\",\"freq\":438.1125,\"seconds\":2,\"envelope\":true,\"floor_s\":0.2}", now);
    size_t total = drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "{\"ready\"") && rdof_bl_wants_iq(bl), "ready, the history kept warm: %s", all);
    total = env_run(bl, c, &now, 100, 0, all, total, sizeof all);
    const uint64_t s1 = ring.w;
    total = env_run(bl, c, &now, 28, 0.3f, all, total, sizeof all);
    env_burst_at(bl, s1, 1.8e9);
    env_burst_at(bl, s1 + 768 * 10, 1.8e9 + 0.01); /* 10 ms after: an overlap */
    total = env_run(bl, c, &now, 32, 0, all, total, sizeof all);
    const uint64_t s2 = ring.w;
    total = env_run(bl, c, &now, 28, 0.3f, all, total, sizeof all);
    env_burst_at(bl, s2, 1.8e9 + 0.06);
    total = env_run(bl, c, &now, 32, 0, all, total, sizeof all);
    total = env_run(bl, c, &now, 40, 0.3f, all, total, sizeof all); /* carrier with no burst */
    total = env_run(bl, c, &now, 300, 0, all, total, sizeof all);
    rdof_bl_tick(bl, now + 2.5);
    total += drain(bl, c, all + total, sizeof all - total);
    all[total] = 0;
    CHECK(is_json_lines(all), "not JSON lines: %.2000s", all);
    int n = 0;
    char v[64];
    for (char *p = all; (p = strstr(p, "{\"segment\"")); p++, n++) {
        char *e = strchr(p, '\n');
        if (e)
            *e = 0;
        const double on = field(p, "on_ms", v, sizeof v) ? atof(v) : -1;
        const double ru = field(p, "ramp_up_ms", v, sizeof v) ? atof(v) : -1;
        const double rd = field(p, "ramp_down_ms", v, sizeof v) ? atof(v) : -1;
        const int nb = field(p, "bursts", v, sizeof v) ? atoi(v) : -1;
        const double lv = field(p, "level_dbfs", v, sizeof v) ? atof(v) : 0;
        const double un = field(p, "unexplained_ms", v, sizeof v) ? atof(v) : -1;
        if (n < 2) {
            CHECK(fabs(on - 28) < 0.3 && ru > 0 && ru < 0.5 && rd > 0 && rd < 0.5 && nb == (n ? 1 : 2) &&
                      fabs(lv + 10.5) < 1 && un >= 0 && un < 1 && strstr(p, "\"clip_pct\":0.000"),
                  "segment %d: on %.3f ramps %.2f/%.2f bursts %d level %.1f unexplained %.1f: %s", n, on, ru, rd, nb,
                  lv, un, p);
        } else if (n == 2) {
            CHECK(fabs(on - 40) < 0.3 && nb == 0 && fabs(un - 40) < 0.3, "no burst in it: %s", p);
        }
        if (e)
            *e = '\n';
    }
    CHECK(n == 3, "%d segments: %.3000s", n, all);
    char *done = strstr(all, "{\"done\"");
    CHECK(done && strstr(done, "\"envelope\":{") && strstr(done, "\"segments\":3,") && strstr(done, "\"overlaps\":1,") &&
              strstr(done, "\"power_steps\":0,") && field(done, "noise_dbfs", v, sizeof v) && atof(v) < -30 &&
              strstr(done, "\"unexplained_carrier\":[[") && field(done, "unexplained_ms", v, sizeof v) &&
              fabs(atof(v) - 40) < 0.5,
          "the summary: %s", done ? done : all);
    rdof_bl_closed(bl, c, now);
    CHECK(!rdof_bl_wants_iq(bl) && !rdof_bl_wants_bursts(bl), "nothing wanted once closed");
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── a bursts stream's PA ramps: each burst measured on the channel, from its symbols ── */

static void put_fsk_burst(const uint8_t raw[33], double off_hz, float amp, double over_db)
{
    static double ph;
    float iq[2 * 768];
    const int total = 132 * 160;
    for (int n = 0; n < total;) {
        const int len = total - n < 768 ? total - n : 768;
        for (int i = 0; i < len; i++, n++) {
            const int k = n / 160, dib = (raw[k / 4] >> (6 - 2 * (k % 4))) & 3;
            const double f = off_hz + (dib == 1 ? 3 : dib == 0 ? 1 : dib == 2 ? -1 : -3) * 648.0;
            const float a = amp * (float)pow(10, over_db * exp(-(n / 768.0) / 0.8) / 20);
            ph += 2 * M_PI * f / 768000;
            iq[2 * i] = noise() + a * (float)cos(ph);
            iq[2 * i + 1] = noise() + a * (float)sin(ph);
        }
        rdof_bl_ring_put(&ring, iq, (size_t)len, NULL);
    }
}

/* A record's "trace" or "tail": its t0_ms, dt_ms and points; false when it isn't an object */
static bool trace_of(const char *rec, const char *name, double *t0, double *dt, float *db, int cap, int *n)
{
    char pat[32], v[64];
    snprintf(pat, sizeof pat, "\"%s\":{", name);
    const char *p = strstr(rec, pat);
    if (!p || !field(p, "t0_ms", v, sizeof v))
        return false;
    *t0 = atof(v);
    *dt = field(p, "dt_ms", v, sizeof v) ? atof(v) : 0;
    p = strstr(p, "\"db\":[");
    if (!p)
        return false;
    p += 6;
    for (*n = 0; *p && *p != ']' && *n < cap; (*n)++) {
        char *e;
        db[*n] = strtof(p, &e);
        if (e == p)
            return false;
        p = *e == ',' ? e + 1 : e;
    }
    return *p == ']';
}

/* Where a trace first (up) or last (down: first going under) crosses level, in ms; NAN none */
static double trace_cross(double t0, double dt, const float *db, int n, double level, bool up)
{
    for (int i = 0; i + 1 < n; i++)
        if (up ? db[i] < level && db[i + 1] >= level : db[i] >= level && db[i + 1] < level)
            return t0 + dt * (i + (level - db[i]) / (db[i + 1] - db[i]));
    return NAN;
}

static void test_ramp(bool trace)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 2600;
    static char all[1 << 18];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(300, 0, 0);
    int c = ask(bl, trace ? "{\"op\":\"bursts\",\"freq\":438.1125,\"seconds\":2,\"ramp\":true,\"trace\":true,\"floor_s\":0.2,\"env_bw\":20000}"
                          : "{\"op\":\"bursts\",\"freq\":438.1125,\"seconds\":2,\"ramp\":true,\"floor_s\":0.2,\"env_bw\":20000}", now);
    size_t total = drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "{\"ready\""), "ready: %s", all);
    total = env_run(bl, c, &now, 100, 0, all, total, sizeof all);
    uint8_t raw[33];
    for (int i = 0; i < 33; i++)
        raw[i] = (uint8_t)(i * 37 + 11);
    for (int b = 0; b < 3; b++) {
        const uint64_t s = ring.w;
        put_fsk_burst(raw, -112500, 0.3f, 6);
        rdof_bl_burst_t x = {.ch = 1, .t = 1.8e9 + b * 0.06, .pos48 = (int64_t)(s / 16) + 5, .level_dbfs = -10, .dt = 1,
                             .family = 1, .cc = 2, .slot = 1};
        memcpy(x.raw, raw, 33);
        rdof_bl_burst(bl, &x);
        total = env_run(bl, c, &now, 32.5, 0, all, total, sizeof all);
    }
    total = env_run(bl, c, &now, 100, 0, all, total, sizeof all);
    rdof_bl_tick(bl, now + 2.5);
    total += drain(bl, c, all + total, sizeof all - total);
    all[total] = 0;
    CHECK(is_json_lines(all), "not JSON lines: %.2000s", all);
    int n = 0;
    char v[64];
    for (char *p = all; (p = strstr(p, "{\"ramp\"")); p++, n++) {
        char *e = strchr(p, '\n');
        if (e)
            *e = 0;
        const double settled = field(p, "settled_db", v, sizeof v) ? atof(v) : 99;
        const double over = field(p, "overshoot_db", v, sizeof v) ? atof(v) : 99;
        const double r3 = field(p, "-3", v, sizeof v) ? atof(v) : 99;
        const double align = field(p, "align_ms", v, sizeof v) ? atof(v) : 99;
        const double dev = field(p, "dev3_hz", v, sizeof v) ? atof(v) : 0;
        CHECK(fabs(settled + 10.5) < 1 && over > 3.5 && over < 7 && fabs(r3) < 0.25 && fabs(align) < 0.1 &&
                  fabs(dev - 1944) < 200 && strstr(p, "\"slot\":1") && strstr(p, "\"pre_db\":["),
              "burst %d: settled %.2f overshoot %.2f -3 dB at %.3f align %.3f dev %.0f: %s", n, settled, over, r3, align, dev, p);
        CHECK(strstr(p, n ? "\"first\":false" : "\"first\":true"), "the first of the run: %s", p);
        if (trace) { /* the envelope about each edge, on the figures' own clock: 768 kS/s over 16 is 48 kS/s */
            static float db[400];
            double t0 = 0, dt = 0;
            int m = 0;
            const double f3 = field(strstr(p, "\"fall_ms\""), "-3", v, sizeof v) ? atof(v) : 99;
            CHECK(trace_of(p, "trace", &t0, &dt, db, 400, &m), "a trace: %.300s", p);
            CHECK(fabs(dt - 1 / 48.0) < 1e-6 && t0 >= -4.0 && t0 < -4.0 + dt + 1e-4 && m >= 288 && m <= 289 &&
                      t0 + dt * (m - 1) <= 2.0 + 1e-4 && t0 + dt * m > 2.0,
                  "burst %d trace: -4 to +2 ms at 48 kS/s: t0 %.4f dt %.6f n %d", n, t0, dt, m);
            float lo = 0, pk = -99;
            for (int i = 0; i < m; i++) {
                lo = db[i] < lo ? db[i] : lo;
                pk = db[i] > pk ? db[i] : pk;
            }
            const double x3 = trace_cross(t0, dt, db, m, -3, true);
            CHECK(db[0] < -25 && lo >= -60 && fabs(pk - over) < 0.11 && fabs(x3 - r3) < 0.06,
                  "burst %d trace: quiet before (%.1f, least %.1f), the overshoot's peak (%.1f, %.2f), -3 dB where rise_ms has it (%.3f, %.3f)",
                  n, (double)db[0], (double)lo, (double)pk, over, x3, r3);
            CHECK(trace_of(p, "tail", &t0, &dt, db, 400, &m), "a tail: %.300s", p);
            const double y3 = trace_cross(t0, dt, db, m, -3, false);
            CHECK(fabs(dt - 1 / 48.0) < 1e-6 && t0 >= -2.0 && t0 < -2.0 + dt + 1e-4 && m >= 288 && m <= 289 &&
                      fabs(db[0]) < 1.5 && db[m - 1] < -25 && fabs(y3 - f3) < 0.06,
                  "burst %d tail: -2 to +4 ms: t0 %.4f dt %.6f n %d, on %.1f, off %.1f, -3 dB at %.3f (fall_ms %.3f)", n, t0, dt, m,
                  (double)db[0], (double)db[m - 1], y3, f3);
        } else {
            CHECK(!strstr(p, "\"trace\"") && !strstr(p, "\"tail\""), "no trace unless asked: %.300s", p);
        }
        if (e)
            *e = '\n';
    }
    CHECK(n == 3, "%d ramp records: %.3000s", n, all);
    char *done = strstr(all, "{\"done\"");
    CHECK(done && strstr(done, "\"ramp\":{\"measured\":3,\"lost\":0,\"dropped\":0,"), "the summary: %s", done ? done : all);
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── a raw capture: the ADC's own samples, made in the background, one at a time ── */

static struct { int starts, polls, closes, ready_after, fail, tone, flow; long n; } raw_f;

static double raw_f_fs, raw_f_center;

static double raw_f_gain;

/* the fake's receive ports, the port the last capture asked, and what it says back (0 and NAN: nothing) */
static int raw_f_ports = 1, raw_f_port, raw_f_port_back;
static double raw_f_gain_back = NAN;
static long raw_f_peak;

static int f_raw_ports(void *ctx) { return raw_f_ports; }

static int f_raw_start(void *ctx, double seconds, double fs, double center, double gain, int rx_port, char *err,
                       size_t cap)
{
    raw_f_gain = gain, raw_f_port = rx_port;
    if (raw_f.fail) {
        snprintf(err, cap, "no room");
        return -1;
    }
    raw_f.starts++, raw_f.polls = 0;
    raw_f_fs = fs, raw_f_center = center;
    return 0;
}

static int f_raw_state(void *ctx, rdof_bl_raw_t *o, char *err, size_t cap)
{
    if (++raw_f.polls < raw_f.ready_after) {
        if (raw_f.flow && raw_f.polls >= raw_f.flow) /* its samples being taken */
            *o = (rdof_bl_raw_t){.fs = raw_f_fs > 0 ? raw_f_fs : 19872000, .t0 = 1.8e9 - 0.5, .full_scale = 2048,
                                  .center_hz = isfinite(raw_f_center) ? raw_f_center : 438e6, .gain_db = NAN};
        return 0;
    }
    *o = (rdof_bl_raw_t){.n = raw_f.n ? raw_f.n : 50000, .clipped = 1000, .fs = raw_f_fs > 0 ? raw_f_fs : 19872000, .t0 = 1.8e9, .full_scale = 2048, .bits = 12,
                          .center_hz = isfinite(raw_f_center) ? raw_f_center : 438e6,
                          .rx_port = raw_f_port_back, .gain_db = raw_f_gain_back, .peak = raw_f_peak};
    return 1;
}

/* tone: a carrier at 445.0 MHz (the capture tuned to 445.24) keyed 1 s in, 1000 counts; a count of noise before */
static void f_raw_fsk(long at, int16_t *out, long n);

static void f_raw_read(void *ctx, long at, int16_t *out, long n)
{
    if (raw_f.tone == 2) {
        f_raw_fsk(at, out, n);
        return;
    }
    if (raw_f.tone) {
        for (long i = 0; i < n; i++) {
            const long j = at + i;
            const double ph = 2 * M_PI * -240e3 * (double)j / raw_f_fs;
            const bool on = j >= (long)raw_f_fs;
            out[2 * i] = (int16_t)(on ? lround(1000 * cos(ph)) : (j & 1) * 2 - 1);
            out[2 * i + 1] = (int16_t)(on ? lround(1000 * sin(ph)) : (j & 2) - 1);
        }
        return;
    }
    for (long i = 0; i < n; i++)
        out[2 * i] = (int16_t)((at + i) % 2048), out[2 * i + 1] = (int16_t)-((at + i) % 2048);
}

static void f_raw_close(void *ctx) { raw_f.closes++; }

/* the raw bursts stream's decoder: what it was fed, and one burst 100 ms after the key-up */
static struct { int resets, flushes; long fed, on_n; double on_sum, off_max; bool sent; } dm;

/* tone 2: two 4FSK bursts on 445.0 MHz in a capture at raw_f_fs, their first symbols' leading edges FSK_AT48[] outputs
 * (48 kS/s) in, 1000 counts, keyed over 0.5 ms (linear in dB from -60) ending 0.25 ms before the first symbol and off
 * the same way from 0.25 ms after the last; a count of noise elsewhere */
static const long FSK_AT48[2] = {14400, 17280};
static uint8_t fsk_raw[33];
static int fsk_sent;

static void f_raw_fsk(long at, int16_t *out, long n)
{
    static double cum[133];
    static bool made;
    const double sps = raw_f_fs / 4800, off = 445.0e6 - raw_f_center;
    if (!made) {
        made = true;
        for (int i = 0; i < 33; i++)
            fsk_raw[i] = (uint8_t)(i * 37 + 11);
        for (int k = 0; k < 132; k++) {
            const int dib = (fsk_raw[k / 4] >> (6 - 2 * (k % 4))) & 3;
            cum[k + 1] = cum[k] + 2 * M_PI * (dib == 1 ? 3 : dib == 0 ? 1 : dib == 2 ? -1 : -3) * 648.0 / 4800;
        }
    }
    for (long i = 0; i < n; i++) {
        const long j = at + i;
        double a = 0, ph = 2 * M_PI * off * (double)j / raw_f_fs;
        for (int b = 0; b < 2; b++) {
            const double u = ((double)j - (double)FSK_AT48[b] * raw_f_fs / 48000) / sps; /* in symbols */
            const double ms = u / 4.8, end = 132 / 4.8;
            if (ms < -0.75 || ms >= end + 0.75)
                continue;
            const double db = ms < -0.25 ? -60 * (-0.25 - ms) / 0.5 : ms > end + 0.25 ? -60 * (ms - end - 0.25) / 0.5 : 0;
            const int k = u < 0 ? 0 : u >= 132 ? 131 : (int)u;
            a = 1000 * pow(10, db / 20);
            ph += u < 0 ? 0 : u >= 132 ? cum[132] : cum[k] + (cum[k + 1] - cum[k]) * (u - k);
        }
        out[2 * i] = (int16_t)(lround(a * cos(ph)) + (j & 1) * 2 - 1);
        out[2 * i + 1] = (int16_t)(lround(a * sin(ph)) + (j & 2) - 1);
    }
}

/* and its decoder: each burst once its samples are in, at its first symbol's center */
static int f_fsk_demod(int n, rdof_bl_burst_t *out, int cap)
{
    int nb = 0;
    dm.fed += n;
    while (fsk_sent < 2 && nb < cap && dm.fed > FSK_AT48[fsk_sent] + 1320 + 100) {
        out[nb] = (rdof_bl_burst_t){.pos48 = FSK_AT48[fsk_sent] + 5, .dt = 1, .n = 0, .slot = 1 + fsk_sent, .family = 0,
                                    .cc = 1, .level_dbfs = -6.3f};
        memcpy(out[nb].raw, fsk_raw, 33);
        nb++, fsk_sent++;
    }
    return nb;
}

static int f_raw_demod(void *ctx, bool reset, int cc, const float *iq, int n, rdof_bl_burst_t *out, int cap)
{
    if (reset)
        dm.resets++, dm.fed = 0;
    if (!n) {
        dm.flushes++;
        return 0;
    }
    if (raw_f.tone == 2)
        return f_fsk_demod(n, out, cap);
    for (int i = 0; i < n; i++) {
        const long k = dm.fed + i;
        const double m = hypot(iq[2 * i], iq[2 * i + 1]);
        if (k > 48000 + 100)
            dm.on_sum += m, dm.on_n++;
        else if (k < 48000 - 100 && k > 100 && m > dm.off_max)
            dm.off_max = m;
    }
    dm.fed += n;
    if (!dm.sent && dm.fed > 48000 + 4800 + 3000 && cap > 0) {
        dm.sent = true;
        out[0] = (rdof_bl_burst_t){.pos48 = 48000 + 4800, .dt = 1, .n = 0, .slot = 1, .family = 0, .cc = 1,
                                   .cfo_hz = 12.5f, .level_dbfs = -6.3f};
        return 1;
    }
    return 0;
}

static void test_raw_bursts(void)
{
    rdof_bl_platform_t p = PLAT;
    p.raw_start = f_raw_start, p.raw_state = f_raw_state, p.raw_read = f_raw_read, p.raw_close = f_raw_close;
    rdof_bl_t *bl = rdof_bl_new(&p);
    double now = 2900;
    static char all[1 << 20];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(10, 0, 0);
    memset(&raw_f, 0, sizeof raw_f);
    memset(&dm, 0, sizeof dm);
    int c = ask(bl, "{\"op\":\"bursts\",\"freq\":445.0,\"seconds\":2,\"raw\":true,\"ramp\":true}", now);
    rdof_bl_tick(bl, now += 0.01);
    size_t total = drain(bl, c, all, sizeof all - 1);
    all[total] = 0;
    CHECK(strstr(all, "unsupported"), "no decoder, no raw bursts: %.200s", all);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
    p.raw_demod = f_raw_demod;
    bl = rdof_bl_new(&p);
    raw_f.tone = 1, raw_f.n = 2 * 2400000, raw_f.ready_after = 3;
    c = ask(bl, "{\"op\":\"bursts\",\"freq\":445.0,\"seconds\":2,\"raw\":true,\"ramp\":true,\"rate\":2.41e6,\"gain\":40}", now);
    total = 0;
    for (int i = 0; i < 200 && !strstr(all, "{\"done\""); i++) {
        rdof_bl_tick(bl, now += 0.01);
        total += drain(bl, c, all + total, sizeof all - total - 1);
        all[total] = 0;
    }
    CHECK(raw_f_gain == 40, "its gain to the receiver: %.1f", raw_f_gain);
    CHECK(raw_f_port == 1, "the receiver's own port when none is asked: %d", raw_f_port);
    CHECK(strstr(all, "\"seconds\":2.000,\"rx_port\":1,\"gain\":40.0}"), "the ready names the port and gain: %.300s", all);
    CHECK(strstr(all, "\"bits\":12,\"rx_port\":1,\"gain\":40.0,\"peak_dbfs\":null}}"),
          "captured: the port and gain asked where the receiver says nothing, no peak: %.400s", all);
    CHECK(raw_f.starts == 1 && raw_f_fs == 2400000 && fabs(raw_f_center - 445.24e6) < 1,
          "a capture at 2.4 MS/s (a multiple of 48 kS/s) tuned above: %d %.0f %.0f", raw_f.starts, raw_f_fs, raw_f_center);
    CHECK(strstr(all, "\"ready\"") && strstr(all, "\"raw\":true,\"fs\":2400000.0,\"center\":445.240000"), "ready: %.300s", all);
    CHECK(strstr(all, "{\"captured\":{\"t0\":1800000000.000000,\"samples\":4800000,\"fs\":2400000.0"), "captured: %.400s", all);
    CHECK(dm.resets == 1 && dm.flushes == 1 && dm.fed == 96000 - 4, "the decoder fed 2 s at 48 kS/s (less the 4 outputs the filter needs past the end), once: %d %d %ld",
          dm.resets, dm.flushes, dm.fed);
    const double on = dm.on_n ? dm.on_sum / (double)dm.on_n : 0;
    CHECK(fabs(on - 1000.0 / 2048) < 0.01 && dm.off_max < 0.01, "the carrier mixed to the channel: %.4f, quiet %.4f", on,
          dm.off_max);
    const char *b = strstr(all, "{\"burst\":");
    char v[64];
    /* the sync's center: 65.5 symbols (655 outputs at 48 kS/s, 50 inputs each) past the burst's start */
    CHECK(b && field(b, "sc", v, sizeof v) && atol(v) == (48000 + 4800 + 655) * 50L, "the burst's sc: %.300s", b ? b : all);
    CHECK(b && field(b, "t", v, sizeof v) && fabs(atof(v) - (1.8e9 + (48000 + 4800 + 655) / 48000.0)) < 1e-5, "its t: %s", v);
    CHECK(strstr(all, "{\"segment\"") || strstr(all, "\"seg\""), "the envelope's segments: %.600s", all);
    const char *done = strstr(all, "{\"done\"");
    CHECK(done && strstr(done, "\"bursts\":1,\"reason\":\"time\"") && strstr(done, "\"complete\":true") &&
              strstr(done, "\"ramp\":{\"measured\":") && strstr(done, "\"rate\":48000.0"),
          "done: %s", done ? done : all);
    CHECK(done && strstr(done, ",\"rx_port\":1,\"gain\":40.0"), "done names the port and gain: %s", done ? done : all);
    CHECK(raw_f.closes == 1, "the capture's memory back at once: %d", raw_f.closes);
    rdof_bl_closed(bl, c, now);
    CHECK(raw_f.closes == 1, "and not again: %d", raw_f.closes);
    CHECK(!strstr(all, "\"trace\""), "no trace unless asked: %.300s", all);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* "trace" on a raw capture at 1.2 MS/s: each ramp record carries the envelope about the burst's start and its end */
static void test_raw_trace(void)
{
    rdof_bl_platform_t p = PLAT;
    p.raw_start = f_raw_start, p.raw_state = f_raw_state, p.raw_read = f_raw_read, p.raw_close = f_raw_close;
    p.raw_demod = f_raw_demod;
    rdof_bl_t *bl = rdof_bl_new(&p);
    double now = 3000;
    static char all[1 << 20];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(10, 0, 0);
    memset(&raw_f, 0, sizeof raw_f);
    memset(&dm, 0, sizeof dm);
    fsk_sent = 0;
    raw_f.tone = 2, raw_f.n = 600000, raw_f.ready_after = 2;
    int c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "\"bursts_trace\":true"), "info names it: %.400s", all);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"bursts\",\"freq\":445.0,\"seconds\":0.5,\"raw\":true,\"ramp\":true,\"trace\":true,\"rate\":1200000,"
                "\"floor_s\":0.2}", now);
    size_t total = 0;
    all[0] = 0;
    for (int i = 0; i < 200 && !strstr(all, "{\"done\""); i++) {
        rdof_bl_tick(bl, now += 0.01);
        total += drain(bl, c, all + total, sizeof all - total - 1);
        all[total] = 0;
    }
    CHECK(raw_f_fs == 1200000, "the capture's rate: %.0f", raw_f_fs);
    CHECK(is_json_lines(all), "not JSON lines: %.2000s", all);
    const char *done = strstr(all, "{\"done\"");
    CHECK(done && strstr(done, "\"ramp\":{\"measured\":2,\"lost\":0,\"dropped\":0,"), "both measured: %.600s", done ? done : all);
    int n = 0;
    char v[64];
    for (char *q = all; (q = strstr(q, "{\"ramp\"")); q++, n++) {
        char *e = strchr(q, '\n');
        if (e)
            *e = 0;
        static float db[400];
        double t0 = 0, dt = 0;
        int m = 0;
        const size_t len = strlen(q);
        const double r3 = field(q, "-3", v, sizeof v) ? atof(v) : 99, r30 = field(q, "-30", v, sizeof v) ? atof(v) : 99;
        const double f3 = field(strstr(q, "\"fall_ms\""), "-3", v, sizeof v) ? atof(v) : 99;
        CHECK(len > 3000 && len < 7168, "burst %d: a record of %zu bytes", n, len);
        CHECK(trace_of(q, "trace", &t0, &dt, db, 400, &m) && strstr(q, "\"dt_ms\":0.020833,"), "a trace at 48 kS/s: %.300s", q);
        CHECK(t0 >= -4.0 && t0 < -4.0 + dt + 1e-4 && m >= 288 && m <= 289, "burst %d trace: t0 %.4f n %d", n, t0, m);
        const double x3 = trace_cross(t0, dt, db, m, -3, true), x30 = trace_cross(t0, dt, db, m, -30, true);
        /* keyed over 0.5 ms to 0.25 ms before the first symbol: -3 dB 0.275 ms before it, -30 dB 0.5 ms */
        CHECK(fabs(x3 + 0.275) < 0.08 && fabs(x3 - r3) < 0.06 && fabs(x30 + 0.5) < 0.08 && fabs(x30 - r30) < 0.06,
              "burst %d trace: -3 dB at %.3f (rise_ms %.3f), -30 dB at %.3f (rise_ms %.3f)", n, x3, r3, x30, r30);
        CHECK(db[0] < -40 && db[0] >= -60 && fabs(db[m - 1]) < 1.0, "burst %d trace: off %.1f, on %.1f", n, (double)db[0],
              (double)db[m - 1]);
        CHECK(trace_of(q, "tail", &t0, &dt, db, 400, &m), "a tail: %.300s", q);
        const double y3 = trace_cross(t0, dt, db, m, -3, false);
        CHECK(t0 >= -2.0 && t0 < -2.0 + dt + 1e-4 && m >= 288 && m <= 289 && fabs(y3 - 0.275) < 0.08 && fabs(y3 - f3) < 0.06 &&
                  fabs(db[0]) < 1.0 && db[m - 1] < -40,
              "burst %d tail: t0 %.4f n %d, -3 dB at %.3f (fall_ms %.3f), on %.1f, off %.1f", n, t0, m, y3, f3, (double)db[0],
              (double)db[m - 1]);
        if (e)
            *e = '\n';
    }
    CHECK(n == 2, "%d ramp records: %.3000s", n, all);
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* A raw capture's ready waits until its samples are being taken (a rate change restarts the receiver first), with the
 * first one's t0; a receiver that never says so: ready when it's in, ahead of the samples */
static void test_raw_ready_late(void)
{
    rdof_bl_platform_t p = PLAT;
    p.raw_start = f_raw_start, p.raw_state = f_raw_state, p.raw_read = f_raw_read, p.raw_close = f_raw_close;
    p.raw_demod = f_raw_demod;
    rdof_bl_t *bl = rdof_bl_new(&p);
    double now = 5000;
    static char all[1 << 20];
    for (int flow = 6; flow >= 0; flow -= 6) {
        memset(&raw_f, 0, sizeof raw_f);
        raw_f.n = 1000, raw_f.ready_after = 12, raw_f.flow = flow;
        const int c = ask(bl, "{\"op\":\"capture\",\"freq\":445.0,\"seconds\":0.001,\"raw\":true,\"rate\":520834}", now);
        size_t total = 0;
        all[0] = 0;
        int said = -1;
        for (int i = 0; i < 100 && !strstr(all, "{\"done\""); i++) {
            rdof_bl_tick(bl, now += 0.01);
            total += drain(bl, c, all + total, sizeof all - total - 1);
            all[total] = 0;
            if (said < 0 && strstr(all, "\"ready\""))
                said = raw_f.polls;
        }
        const char *r = strstr(all, "{\"ready\"");
        if (flow) {
            CHECK(said == flow, "ready at poll %d, the samples taken from %d: %.300s", said, flow, all);
            CHECK(r && !strncmp(r, "{\"ready\":1799999999.500000,", 27) && strstr(r, "\"fs\":520834.000"), "its t0: %.200s", r);
        } else {
            CHECK(said == 12, "ready at poll %d: when it's in, 12", said);
            CHECK(r && !strncmp(r, "{\"ready\":1800000000.000000,", 27), "the capture's t0: %.200s", r);
        }
        CHECK(r == all, "the ready first: %.200s", all);
        rdof_bl_closed(bl, c, now);
    }
    rdof_bl_free(bl);
}

/* one request, ticked until it's done or refused: all it sent, text */
static const char *raw_run(rdof_bl_t *bl, const char *req, double *now, char *all, size_t cap)
{
    const int c = ask(bl, req, *now);
    size_t total = 0;
    all[0] = 0;
    for (int i = 0; i < 400 && !strstr(all, "{\"done\"") && !strstr(all, "\"error\""); i++) {
        rdof_bl_tick(bl, *now += 0.01);
        total += drain(bl, c, all + total, cap - total - 1);
        all[total] = 0;
        for (size_t k = 0; k < total; k++) /* a capture's samples hold zero bytes: text is looked for past them */
            if (!all[k])
                all[k] = ' ';
    }
    rdof_bl_closed(bl, c, *now);
    return all;
}

/* "rx_port": a raw capture from the front end's second receive port, at a fixed gain */
static void test_raw_rx_port(void)
{
    rdof_bl_platform_t p = PLAT;
    p.raw_start = f_raw_start, p.raw_state = f_raw_state, p.raw_read = f_raw_read, p.raw_close = f_raw_close;
    p.raw_demod = f_raw_demod;
    double now = 3100;
    static char all[1 << 20];
    char info[4096];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(10, 0, 0);
    memset(&raw_f, 0, sizeof raw_f);
    raw_f.ready_after = 2, raw_f.n = 4800;
    /* a front end with one port (no raw_ports, or 1): port 1 is the receiver's own, port 2 isn't there */
    rdof_bl_t *bl = rdof_bl_new(&p);
    int c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, info, sizeof info);
    CHECK(strstr(info, "\"capture_raw\":true,\"bursts_raw\":true,") && strstr(info, "\"rx_port\":false,\"rx_port_stream\":false,\"measure\":false,\"tx_port\":false},\"rx_ports\":1,"),
          "one port: %.300s",
          strstr(info, "\"features\"") ? strstr(info, "\"features\"") : info);
    rdof_bl_closed(bl, c, now);
    raw_run(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":2,\"gain\":10}", &now, all,
            sizeof all);
    CHECK(strstr(all, "\"unsupported\"") && strstr(all, "one receive port") && raw_f.starts == 0,
          "a capture from a port that isn't there: %.300s", all);
    raw_run(bl, "{\"op\":\"bursts\",\"freq\":445.0,\"seconds\":1,\"raw\":true,\"rx_port\":2,\"gain\":10}", &now, all,
            sizeof all);
    CHECK(strstr(all, "\"unsupported\"") && raw_f.starts == 0, "a bursts stream from one: %.300s", all);
    raw_run(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":1}", &now, all, sizeof all);
    CHECK(raw_f.starts == 1 && raw_f_port == 1 && strstr(all, "\"raw\":true,\"rx_port\":1,\"gain\":"),
          "port 1 is the receiver's own: %d %d %.300s", raw_f.starts, raw_f_port, all);
    rdof_bl_free(bl);
    /* two ports */
    p.raw_ports = f_raw_ports, raw_f_ports = 2;
    bl = rdof_bl_new(&p);
    c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, info, sizeof info);
    CHECK(strstr(info, "\"bursts_raw\":true,") && strstr(info, "\"rx_port\":true,\"rx_port_stream\":false,\"measure\":false,\"tx_port\":false},\"rx_ports\":2,"), "two ports: %.300s",
          strstr(info, "\"features\"") ? strstr(info, "\"features\"") : info);
    rdof_bl_closed(bl, c, now);
    raw_f.starts = 0;
    static const char *const bad[][2] = {
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":3,\"gain\":10}", "bad_request"},
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":0,\"gain\":10}", "bad_request"},
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":1.5,\"gain\":10}", "bad_request"},
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":\"2\",\"gain\":10}", "bad_request"},
        /* the second port runs at a fixed gain: none given, or the settings' "auto", is refused */
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":2}", "bad_request"},
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":2,\"gain\":\"auto\"}", "bad_request"},
        {"{\"op\":\"bursts\",\"freq\":445.0,\"seconds\":1,\"raw\":true,\"rx_port\":2}", "bad_request"},
        /* the receiver's own stream is its own port's */
        {"{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"rx_port\":2,\"gain\":10}", "unsupported"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        raw_run(bl, bad[i][0], &now, all, sizeof all);
        CHECK(strstr(all, "\"error\"") && strstr(all, bad[i][1]) && raw_f.starts == 0, "%s: %s, not %.200s", bad[i][0],
              bad[i][1], all);
    }
    /* a capture from port 2: the port and gain to the receiver, and back as the receiver says it made it */
    raw_f_port_back = 2, raw_f_gain_back = 9.0, raw_f_peak = 1024;
    raw_run(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.001,\"raw\":true,\"rx_port\":2,\"gain\":10}", &now, all,
            sizeof all);
    CHECK(raw_f.starts == 1 && raw_f_port == 2 && raw_f_gain == 10, "port 2 at 10 dB to the receiver: %d %d %.1f",
          raw_f.starts, raw_f_port, raw_f_gain);
    CHECK(strstr(all, "\"raw\":true,\"rx_port\":2,\"gain\":9.0}"), "the ready: the gain the chip took: %.300s", all);
    const char *done = strstr(all, "{\"done\"");
    char v[64];
    CHECK(done && field(done, "rx_port", v, sizeof v) && atoi(v) == 2 && field(done, "gain", v, sizeof v) &&
              fabs(atof(v) - 9.0) < 0.01 && field(done, "peak_dbfs", v, sizeof v) && fabs(atof(v) + 6.02) < 0.01 &&
              field(done, "clip_pct", v, sizeof v),
          "done: the port, the gain the chip took and the peak (half scale): %s", done ? done : all);
    /* the same for a bursts stream: ready, captured and done */
    memset(&dm, 0, sizeof dm);
    raw_f.tone = 1, raw_f.n = 2400000;
    raw_run(bl, "{\"op\":\"bursts\",\"freq\":445.0,\"seconds\":1,\"raw\":true,\"rx_port\":2,\"gain\":12.5}", &now, all,
            sizeof all);
    CHECK(raw_f.starts == 2 && raw_f_port == 2 && raw_f_gain == 12.5, "bursts: port 2 at 12.5 dB: %d %d %.1f", raw_f.starts,
          raw_f_port, raw_f_gain);
    CHECK(strstr(all, "\"seconds\":1.000,\"rx_port\":2,\"gain\":9.0}"), "its ready: %.300s", all);
    CHECK(strstr(all, "\"bits\":12,\"rx_port\":2,\"gain\":9.0,\"peak_dbfs\":-6.02}}"), "its captured: %.500s", all);
    done = strstr(all, "{\"done\"");
    CHECK(done && strstr(done, ",\"rx_port\":2,\"gain\":9.0"), "its done: %s", done ? done : all);
    raw_f_ports = 1, raw_f_port_back = 0, raw_f_gain_back = NAN, raw_f_peak = 0;
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

static void test_raw_capture(void)
{
    rdof_bl_platform_t p = PLAT;
    p.raw_start = f_raw_start, p.raw_state = f_raw_state, p.raw_read = f_raw_read, p.raw_close = f_raw_close;
    rdof_bl_t *bl = rdof_bl_new(&p);
    double now = 2700;
    static char all[1 << 20];
    rdof_bl_ring_init(&ring, 768000);
    put_tone(10, 0, 0);
    memset(&raw_f, 0, sizeof raw_f);
    raw_f.ready_after = 3;
    int c = ask(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.0025,\"raw\":true}", now);
    size_t total = 0;
    for (int i = 0; i < 400; i++) {
        rdof_bl_tick(bl, now += 0.01);
        total += drain(bl, c, all + total, sizeof all - total - 1);
        all[total] = 0;
    }
    CHECK(raw_f.starts == 1, "started once: %d", raw_f.starts);
    CHECK(isnan(raw_f_gain), "no gain asked: the receiver's (%.1f)", raw_f_gain);
    CHECK(strstr(all, "\"raw\":true") && strstr(all, "\"fmt\":\"cs16\""), "the ready names it: %.300s", all);
    long n = 0, frames = 0, bad = 0;
    char *after = all; /* the samples hold zero bytes: text is looked for between them */
    for (char *h = all; (h = strstr(h, "{\"iq\":{")) && h < all + total;) {
        long fn = atol(strstr(h, "\"n\":") + 4), sc = atol(strstr(h, "\"sc\":") + 5), by = atol(strstr(h, "\"bytes\":") + 8);
        char *d = strchr(h, '\n') + 1;
        int16_t a[2];
        memcpy(a, d, sizeof a);
        if (sc != n || by != 4 * fn || a[0] != (int16_t)(n % 2048) || a[1] != -a[0])
            bad++;
        n += fn, frames++;
        after = h = d + by;
    }
    CHECK(n == 50000 && !bad && frames > 1, "%ld samples in %ld frames, %ld wrong", n, frames, bad);
    char *done = strstr(after, "{\"done\"");
    char v[64];
    CHECK(done && strstr(done, "\"fmt\":\"cs16\"") && strstr(done, "\"bits\":12") && strstr(done, "\"full_scale\":2048") &&
              field(done, "clip_pct", v, sizeof v) && fabs(atof(v) - 1.0) < 0.001 && field(done, "scale_db", v, sizeof v) &&
              fabs(atof(v) + 24.08) < 0.01 && field(done, "samples", v, sizeof v) && atol(v) == 50000,
          "the summary: %s", done ? done : "none");
    CHECK(raw_f.closes == 1, "closed once: %d", raw_f.closes);
    rdof_bl_closed(bl, c, now);
    CHECK(raw_f.closes == 1, "and not again: %d", raw_f.closes);
    CHECK(raw_f_fs == 0 && isnan(raw_f_center), "the receiver's rate and tuning: %.0f %.0f", raw_f_fs, raw_f_center);
    /* a rate of its own: tuned near the frequency, 10 % of the rate above it, when that's off the receiver's window */
    c = ask(bl, "{\"op\":\"capture\",\"freq\":445.0,\"seconds\":0.001,\"raw\":true,\"rate\":2400000}", now);
    total = 0;
    for (int i = 0; i < 400; i++) {
        rdof_bl_tick(bl, now += 0.01);
        total += drain(bl, c, all + total, sizeof all - total - 1);
        all[total] = 0;
    }
    CHECK(raw_f_fs == 2400000 && fabs(raw_f_center - 445.24e6) < 1, "rate %.0f, center %.0f", raw_f_fs, raw_f_center);
    CHECK(strstr(all, "\"center\":445.240000") && strstr(all, "\"fs\":2400000.000"), "the ready says so: %.300s", all);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"capture\",\"freq\":445.0,\"seconds\":0.001,\"raw\":true,\"rate\":100000}", now);
    rdof_bl_tick(bl, now += 0.01);
    total = drain(bl, c, all, sizeof all - 1);
    all[total] = 0;
    CHECK(strstr(all, "bad_request"), "a rate the chip can't: %.200s", all);
    rdof_bl_closed(bl, c, now);
    raw_f.fail = 1;
    c = ask(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":0.1,\"raw\":true}", now);
    rdof_bl_tick(bl, now += 0.01);
    total = drain(bl, c, all, sizeof all - 1);
    all[total] = 0;
    CHECK(strstr(all, "no room") && strstr(all, "\"error\""), "the reason comes back: %.300s", all);
    rdof_bl_closed(bl, c, now);
    /* {"op":"end"} while a raw capture is taken, on a bench that can't end one early: noted, it goes on */
    raw_f.fail = 0, raw_f.ready_after = 1000;
    c = ask(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":10,\"raw\":true}", now);
    rdof_bl_tick(bl, now += 0.01);
    rdof_bl_input(bl, c, "{\"op\":\"end\"}\n", 13, now);
    rdof_bl_tick(bl, now += 0.01);
    total = drain(bl, c, all, sizeof all - 1);
    all[total] = 0;
    CHECK(strstr(all, "not ended: this bench can't end a raw capture") && !rdof_bl_finished(bl, c), "noted: %.300s", all);
    rdof_bl_closed(bl, c, now);
    /* a plain capture ended: the samples sent so far, then its done saying as many */
    put_tone(20, 0, 0);
    c = ask(bl, "{\"op\":\"capture\",\"freq\":438.1125,\"seconds\":5}", now);
    total = 0;
    for (int i = 0; i < 5; i++) {
        put_tone(10, 0, 0);
        rdof_bl_tick(bl, now += 0.01);
        total += drain(bl, c, all + total, sizeof all - total - 1);
    }
    rdof_bl_input(bl, c, "{\"op\":\"end\"}\n", 13, now);
    for (int i = 0; i < 5 && !rdof_bl_finished(bl, c); i++) {
        put_tone(10, 0, 0);
        rdof_bl_tick(bl, now += 0.01);
        total += drain(bl, c, all + total, sizeof all - total - 1);
    }
    all[total] = 0;
    n = 0;
    after = all;
    for (char *h = all; (h = strstr(h, "{\"iq\":{")) && h < all + total;) {
        n += atol(strstr(h, "\"n\":") + 4);
        after = h = strchr(h, '\n') + 1 + atol(strstr(h, "\"bytes\":") + 8);
    }
    done = strstr(after, "{\"done\"");
    CHECK(rdof_bl_finished(bl, c) && n > 0 && n < 5 * 768000 && done && field(done, "samples", v, sizeof v) &&
              atol(v) == n,
          "ended with %ld samples: %.300s", n, done ? done : "no done");
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── the crystal: a trigger tunes where a carrier truly on its frequency shows ── */

static void test_xtal(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 3000;
    static char all[1 << 20];
    char info[4096];
    rdof_bl_ring_init(&ring, 768000);
    ft.lo_ppm = ft.fs_ppm = 10; /* 4.4 kHz at 439 MHz: past the trigger's 2 kHz */
    int c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, info, sizeof info);
    CHECK(strstr(info, "\"ppm\":10.000,\"ppm_source\":\"clock\",\"ppm_tol\":0.050,\"ppm_ref\":\"pps\","
                       "\"lo_ppm\":10.000,\"fs_ppm\":10.000,"),
          "info's window says the correction: %.600s", info);
    rdof_bl_closed(bl, c, now);
    put_tone(300, 0, 0);
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"bw\":2000,\"pre_s\":0,\"post_s\":0.05,\"threshold_db\":10,"
                "\"min_ms\":5,\"floor_s\":0.2,\"timeout_s\":2,\"fmt\":\"cf32\"}", now);
    /* the carrier truly on 438.1125 MHz, where the crystal puts it: (f - center (1 + lo)) / (1 + fs) */
    const double seen = (438.1125e6 - 438.225e6 * (1 + 10e-6)) / (1 + 10e-6);
    size_t total = trig_run(bl, c, &now, 200, seen, 0.3f, all, 0, sizeof all);
    total = trig_run(bl, c, &now, 100, 0, 0, all, total, sizeof all);
    const char *done = NULL;
    for (size_t i = 0; i + 7 < total && !done; i++)
        if (!memcmp(all + i, "{\"done\"", 7))
            done = all + i;
    char v[32];
    CHECK(done && field(done, "corr_hz", v, sizeof v) && fabs(atof(v) - (seen - (438.1125e6 - 438.225e6))) < 0.01 &&
              strstr(done, "\"ppm_source\":\"clock\"") && strstr(done, "\"freq_tol_hz\":21.9") &&
              field(done, "snr_db", v, sizeof v) && atof(v) > 20,
          "fired on the carrier, tuned %.1f Hz for the crystal: %.500s", seen - (438.1125e6 - 438.225e6),
          done ? done : all);
    rdof_bl_closed(bl, c, now);
    /* a burst's cfo with the tolerance at its frequency, and the summary's */
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.1125, \"seconds\": 10, \"max_bursts\": 1}", now);
    rdof_bl_burst_t b = {.ch = 1, .t = 1.8e9, .cfo_hz = 151.0f, .level_dbfs = -40, .dt = 1, .family = 1, .cc = 1};
    rdof_bl_burst(bl, &b);
    rdof_bl_tick(bl, now);
    drain(bl, c, all, sizeof all);
    CHECK(strstr(all, "\"cfo_hz\":151.0,\"cfo_tol_hz\":21.9,") && strstr(all, "\"max\":151.0,\"tol\":21.9}"),
          "the burst's tolerance, 0.05 ppm at 439 MHz: %.800s", all);
    rdof_bl_closed(bl, c, now);
    /* the same carrier with the correction unsaid: the channel at the nominal offset doesn't hear it */
    ft.lo_ppm = ft.fs_ppm = 0;
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"bw\":2000,\"pre_s\":0,\"post_s\":0.05,\"threshold_db\":10,"
                "\"min_ms\":5,\"floor_s\":0.2,\"timeout_s\":0.5,\"fmt\":\"cf32\"}", now);
    trig_run(bl, c, &now, 200, 0, 0, all, 0, sizeof all);
    trig_run(bl, c, &now, 600, seen, 0.3f, all, 0, sizeof all);
    CHECK(strstr(all, "\"code\":\"no_signal\""), "uncorrected, 4.6 kHz off: %.300s", all);
    c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, info, sizeof info);
    CHECK(strstr(info, "\"ppm_tol\":null,\"ppm_ref\":null"), "no tolerance known: null, %.600s", info);
    rdof_bl_closed(bl, c, now);
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── track: an FM carrier and a lopsided 4FSK one, followed ─────────────── */

/* ms of a carrier off_hz from the window's center: FM, a 1 kHz tone at 3 kHz deviation; 4FSK (fsk), 4800 symbols a
 * second, +3 (1944 Hz) seven times in ten, so its mean is far from its center */
static void put_mod(double ms, double off_hz, bool fsk)
{
    static double ph;
    static uint64_t n;
    static int sym;
    float iq[2 * 768];
    for (int b = 0; b < (int)(ms + 0.5); b++) {
        for (int i = 0; i < 768; i++, n++) {
            double dev;
            if (fsk) {
                if (n % 160 == 0) {
                    const int r = rand() % 10;
                    sym = r < 7 ? 3 : r == 7 ? 1 : r == 8 ? -1 : -3;
                }
                dev = 648.0 * sym;
            } else {
                dev = 3000 * sin(2 * M_PI * 1000 * (double)n / 768000);
            }
            ph = fmod(ph + 2 * M_PI * (off_hz + dev) / 768000, 2 * M_PI);
            iq[2 * i] = noise() + 0.3f * (float)cos(ph);
            iq[2 * i + 1] = noise() + 0.3f * (float)sin(ph);
        }
        rdof_bl_ring_put(&ring, iq, 768, NULL);
    }
}

static size_t track_run(rdof_bl_t *bl, int c, double *now, double ms, double off_hz, bool fsk, bool on, char *all,
                        size_t total, size_t cap)
{
    for (double t = 0; t < ms; t += 10) {
        if (on)
            put_mod(10, off_hz, fsk);
        else
            put_tone(10, 0, 0);
        *now += 0.01;
        rdof_bl_tick(bl, *now);
        total += drain(bl, c, all + total, cap - total);
    }
    all[total] = 0;
    return total;
}

static void test_track(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 4000;
    static char all[1 << 18];
    rdof_bl_ring_init(&ring, 768000);
    ft.lo_ppm = ft.fs_ppm = 10, ft.trusted = true;
    const double seen = (438.1125e6 - 438.225e6 * (1 + 10e-6)) / (1 + 10e-6);
    for (int fsk = 0; fsk < 2; fsk++) {
        const double off = fsk ? -300 : 150; /* the carrier from 438.1125 MHz */
        put_tone(300, 0, 0);
        int c = ask(bl, fsk ? "{\"op\":\"track\",\"freq\":438.1125,\"mode\":\"4fsk\",\"floor_s\":0.2,\"drift_s\":1.5,"
                              "\"timeout_s\":5}"
                            : "{\"op\":\"track\",\"freq\":438.1125,\"floor_s\":0.2,\"drift_s\":1.5,\"timeout_s\":5}",
                    now);
        size_t total = track_run(bl, c, &now, 100, 0, false, false, all, 0, sizeof all);
        total = track_run(bl, c, &now, 2000, seen + off * (1 + 10e-6) / (1 + 10e-6), fsk, true, all, total,
                          sizeof all);
        total = track_run(bl, c, &now, 800, 0, false, false, all, total, sizeof all);
        char v[32];
        int lines = 0, off_lines = 0, transient = 0;
        char *p = all, *done = strstr(all, "{\"done\""), *bad = all;
        while ((p = strstr(p, "{\"track\""))) {
            lines++;
            if (field(p, "hz", v, sizeof v) && fabs(atof(v) - off) > 25 &&
                !(strstr(p, "\"transient\":true") && strstr(p, "\"transient\":true") < strchr(p, '\n')))
                off_lines++, bad = p;
            transient += strstr(p, "\"transient\":true") && strstr(p, "\"transient\":true") < strchr(p, '\n');
            p++;
        }
        /* the first interval too, transient as it is: nothing but the carrier in it */
        const char *first = strstr(all, "{\"track\"");
        CHECK(first && field(first, "hz", v, sizeof v) && fabs(atof(v) - off) < 60, "%s: the first line: %.200s",
              fsk ? "4fsk" : "fm", first ? first : all);
        CHECK(lines >= 18 && lines <= 21 && !off_lines && transient == 3 &&
                  strstr(all, "\"ppm_source\":\"clock\",\"trusted\":true,\"tol_hz\":21.9,\"die_c\":41.5"),
              "%s: %d lines of 100 ms, %d off by more than 25 Hz, %d transient: %.700s", fsk ? "4fsk" : "fm", lines,
              off_lines, transient, bad);
        CHECK(done && field(done, "settled_hz", v, sizeof v) && fabs(atof(v) - off) < 10 &&
                  field(done, "drift_hz", v, sizeof v) && fabs(atof(v)) < 10 &&
                  strstr(done, "\"trusted_throughout\":true,\"settled_throughout\":true,\"gap_ms\":0,"
                               "\"warnings\":[],") &&
                  strstr(done, "\"ppm_moved\":0.000") && strstr(done, "\"freq_tol_hz\":21.9") &&
                  strstr(done, "\"ppm_held\":true"),
              "%s: settled on %.0f Hz: %.900s", fsk ? "4fsk" : "fm", off, done ? done : "(no done)");
        if (fsk)
            CHECK(strstr(all, "\"dev_hz\":19"), "4fsk: the outer deviation near 1944 Hz: %.300s", all);
        else
            CHECK(!strstr(all, "\"dev_hz\""), "fm: no deviation: %.300s", all);
        rdof_bl_closed(bl, c, now);
    }
    /* 4fsk in one TDMA slot, 30 ms bursts 60 ms apart: an interval of 100 ms holds 30-60 ms, too few symbols for four
     * levels; each line pools intervals until it has line_ms (80) on the air */
    {
        const double off = -300;
        put_tone(300, 0, 0);
        int c = ask(bl, "{\"op\":\"track\",\"freq\":438.1125,\"mode\":\"4fsk\",\"floor_s\":0.2,\"timeout_s\":5}", now);
        size_t total = track_run(bl, c, &now, 100, 0, false, false, all, 0, sizeof all);
        for (int b = 0; b < 40; b++) {
            total = track_run(bl, c, &now, 30, seen + off, true, true, all, total, sizeof all);
            total = track_run(bl, c, &now, 30, 0, false, false, all, total, sizeof all);
        }
        total = track_run(bl, c, &now, 800, 0, false, false, all, total, sizeof all);
        int lines = 0, bad = 0, thin = 0;
        const char *badp = all;
        for (const char *p = all; (p = strstr(p, "{\"track\"")); p++) {
            char v[32];
            lines++;
            if (field(p, "ms", v, sizeof v) && atof(v) < 80)
                thin++, badp = p;
            if (field(p, "t", v, sizeof v) && atof(v) >= 0.3 && field(p, "hz", v, sizeof v) && fabs(atof(v) - off) > 25)
                bad++, badp = p;
        }
        const char *done = strstr(all, "{\"done\"");
        char v[32];
        CHECK(lines >= 8 && lines <= 13 && !bad && !thin && strstr(all, "\"span_ms\":200") &&
                  strstr(all, "\"symbols\":") && done && field(done, "std_hz", v, sizeof v) && atof(v) < 10,
              "4fsk in TDMA bursts: %d lines, %d thin, %d off by more than 25 Hz: %.300s", lines, thin, bad, badp);
        rdof_bl_closed(bl, c, now);
    }
    /* the chip moves 1 ppm while the engine is behind: no line is corrected with a window its samples weren't
     * written under. The 0.5 s backlog went in between two ticks, so it could be under either: left out (on a
     * board, ticks 10 ms apart, a change costs about that) */
    put_tone(300, 0, 0);
    int c = ask(bl, "{\"op\":\"track\",\"freq\":438.1125,\"floor_s\":0.2,\"timeout_s\":5}", now);
    const double off = 150, seen_new = (438.1125e6 - 438.225e6 * (1 + 11e-6)) / (1 + 10e-6);
    size_t total = track_run(bl, c, &now, 100, 0, false, false, all, 0, sizeof all);
    total = track_run(bl, c, &now, 600, seen + off, false, true, all, total, sizeof all);
    put_mod(500, seen + off, false); /* the backlog */
    ft.lo_ppm = 11;
    total = track_run(bl, c, &now, 1000, seen_new + off, false, true, all, total, sizeof all);
    total = track_run(bl, c, &now, 800, 0, false, false, all, total, sizeof all);
    int lines = 0, bad = 0;
    const char *badp = all;
    for (const char *p = all; (p = strstr(p, "{\"track\"")); p++) {
        char v[32];
        lines++;
        if (field(p, "hz", v, sizeof v) && fabs(atof(v) - off) > 25)
            bad++, badp = p;
    }
    CHECK(lines >= 14 && lines <= 17 && !bad && strstr(all, "\"ppm_moved\":1.000"),
          "the correction moved 461 Hz mid-track, %d lines, %d off: %.300s", lines, bad, badp);
    CHECK(strstr(all, "\"warnings\":[\"ppm_moved\"]"), "a move said: %.300s", strstr(all, "{\"done\"") ?: all);
    rdof_bl_closed(bl, c, now);
    /* warming and not yet on the trusted clock: measured, and said; the hold asked for each tick while open */
    ft.lo_ppm = 10, ft.unsettled = true;
    put_tone(300, 0, 0);
    ft.holds = 0;
    c = ask(bl, "{\"op\":\"track\",\"freq\":438.1125,\"floor_s\":0.2,\"timeout_s\":5}", now);
    total = track_run(bl, c, &now, 100, 0, false, false, all, 0, sizeof all);
    total = track_run(bl, c, &now, 1000, seen + off, false, true, all, total, sizeof all);
    total = track_run(bl, c, &now, 800, 0, false, false, all, total, sizeof all);
    const int held = ft.holds;
    rdof_bl_closed(bl, c, now);
    rdof_bl_tick(bl, now += 0.01);
    CHECK(strstr(all, "\"settled_throughout\":false") && strstr(all, "\"warnings\":[\"not_settled\"]") &&
              held > 100 && ft.holds == held,
          "not settled said, %d holds then %d: %.300s", held, ft.holds, strstr(all, "{\"done\"") ?: all);
    ft.unsettled = false;
    ft.lo_ppm = ft.fs_ppm = 0, ft.trusted = false;
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* ── I/Q formats: a channel's weak signal in cs8 at the wideband's gain ── */

static void test_iq_formats(void)
{
    /* an LR2021 channel's idle noise: about 1.4 of cs16's 32767 rms, a few counts at most */
    float iq[2 * 1000];
    double p = 0;
    for (int i = 0; i < 2000; i++) {
        iq[i] = (float)(2.0 * sin(0.37 * i) / 32767.0);
        p += (double)iq[i] * iq[i];
    }
    uint8_t out[4 * 1000];
    long nz = 0;
    rdof_bl_iq_convert(iq, 1000, RDOF_BL_IQ_CS8, 1.0f, out);
    for (int i = 0; i < 2000; i++)
        nz += out[i] != 0;
    CHECK(nz == 0, "at the ADC's full scale cs8 rounds it to nothing: %ld nonzero", nz);
    const int clipped = rdof_bl_iq_convert(iq, 1000, RDOF_BL_IQ_CS8, 128.0f, out);
    double q = 0;
    nz = 0;
    for (int i = 0; i < 2000; i++) {
        const int v = (int8_t)out[i];
        nz += v != 0;
        q += (double)v * v;
    }
    CHECK(nz > 1000 && clipped == 0, "at k 128 it's there: %ld of 2000 nonzero, %d clipped", nz, clipped);
    /* the gain, on a signal well over a count (rounding adds to a weak one's power) */
    float loud[2 * 1000];
    p = q = 0;
    for (int i = 0; i < 2000; i++) {
        loud[i] = 10 * iq[i];
        p += (double)loud[i] * loud[i];
    }
    rdof_bl_iq_convert(loud, 1000, RDOF_BL_IQ_CS8, 128.0f, out);
    for (int i = 0; i < 2000; i++)
        q += (double)(int8_t)out[i] * (int8_t)out[i];
    const double db = 10 * log10(q / 2000) - 10 * log10(p / 2000);
    CHECK(fabs(db - (20 * log10(127.0) + rdof_bl_iq_scale_db(RDOF_BL_IQ_CS8, 128.0f))) < 0.2,
          "its level less scale_db is the ADC's: %.2f dB", db);
    CHECK(fabs(rdof_bl_iq_scale_db(RDOF_BL_IQ_CS8, 128.0f) - 42.14) < 0.01 &&
              fabs(rdof_bl_iq_scale_db(RDOF_BL_IQ_CU8, 128.0f) - 42.14) < 0.01 &&
              rdof_bl_iq_scale_db(RDOF_BL_IQ_CS16, 128.0f) == 0 && rdof_bl_iq_scale_db(RDOF_BL_IQ_CF32, 128.0f) == 0,
          "scale_db for every format");
    rdof_bl_iq_convert(iq, 1000, RDOF_BL_IQ_CU8, 128.0f, out);
    CHECK(out[0] == 128 && out[2] != 128, "cu8 about 128: %u %u", out[0], out[2]);
    rdof_bl_iq_convert(iq, 1000, RDOF_BL_IQ_CS16, 128.0f, out);
    CHECK((int16_t)(out[2] | out[3] << 8) == (int16_t)lrintf(iq[1] * 32767.0f), "cs16 at full scale, little-endian");
    const float big[4] = {2.0f, -2.0f, 0.5f, -0.5f};
    CHECK(rdof_bl_iq_convert(big, 2, RDOF_BL_IQ_CS16, 1.0f, out) == 2 && (int16_t)(out[0] | out[1] << 8) == 32767 &&
              (int16_t)(out[2] | out[3] << 8) == -32767, "cs16 clips at its full scale");
    /* rounded as lrintf rounds (ties to even), its call left out: every value, halves and their neighbors too */
    int bad = 0;
    for (int i = -70000; i <= 70000 && !bad; i++) {
        const float x[6] = {i / 2.0f, i / 2.0f + 1e-3f, i / 2.0f - 1e-3f, i / 7.3f, i * 0.4999f, i * 0.5001f};
        for (int j = 0; j < 6; j++) {
            const float v[2] = {x[j] / 32767.0f, x[j] / 127.0f / 128.0f};
            uint8_t o16[4], o8[2];
            rdof_bl_iq_convert(v, 1, RDOF_BL_IQ_CS16, 1.0f, o16);
            rdof_bl_iq_convert(v, 1, RDOF_BL_IQ_CS8, 128.0f, o8);
            float a = v[0] * 32767.0f, b = v[1] * 127.0f * 128.0f;
            a = a > 32767 ? 32767 : a < -32767 ? -32767 : a;
            b = b > 127 ? 127 : b < -127 ? -127 : b;
            bad += (int16_t)(o16[0] | o16[1] << 8) != (int16_t)lrintf(a) || (int8_t)o8[1] != (int8_t)lrintf(b);
        }
    }
    CHECK(!bad, "rounds as lrintf does");
}

/* n samples of filler (zeros where the front end lost samples) into the history */
static void put_filler(long n)
{
    static const float z[2 * 768];
    for (long k = 0; k < n; k += 768)
        rdof_bl_ring_put(&ring, z, n - k < 768 ? n - k : 768, NULL);
    rdof_bl_ring_mark_filler(&ring, n);
}

/* ── filler: the history's record of it, a capture's and a trigger's gap_samples ── */

static void test_filler(void)
{
    /* the record: runs merge when they follow, counts by overlap, the oldest goes when it's full */
    rdof_bl_fills_t f;
    rdof_bl_fills_reset(&f);
    rdof_bl_fills_note(&f, 100, 50);
    rdof_bl_fills_note(&f, 150, 10); /* follows: one run, [100, 160) */
    rdof_bl_fills_note(&f, 400, 20);
    CHECK(f.count == 2 && rdof_bl_fills_count(&f, 0, 1000) == 80, "two runs, 80 samples: %d, %ld", f.count,
          rdof_bl_fills_count(&f, 0, 1000));
    CHECK(rdof_bl_fills_count(&f, 90, 20) == 10 && rdof_bl_fills_count(&f, 155, 250) == 10 &&
              rdof_bl_fills_count(&f, 160, 240) == 0 && rdof_bl_fills_count(&f, 410, 1) == 1,
          "counted by overlap");
    for (int k = 0; k < RDOF_BL_FILLS; k++)
        rdof_bl_fills_note(&f, 1000 + 10 * (uint64_t)k, 5);
    CHECK(f.count == RDOF_BL_FILLS && rdof_bl_fills_count(&f, 0, 1000) == 0 &&
              rdof_bl_fills_count(&f, 1000, 10 * RDOF_BL_FILLS) == 5 * RDOF_BL_FILLS,
          "full: the oldest went (%ld before 1000)", rdof_bl_fills_count(&f, 0, 1000));

    /* skip: counted as filler, nothing written, the zeros init gave it read back */
    {
        rdof_bl_ring_t r;
        CHECK(rdof_bl_ring_init(&r, 1000), "a ring");
        rdof_bl_ring_skip(&r, 600);
        rdof_bl_ring_skip(&r, 700);
        int8_t out[2 * 500];
        memset(out, 1, sizeof out);
        uint64_t oldest = 0, next = 0;
        const long k = rdof_bl_ring_read(&r, 800, out, 500, &oldest, &next);
        int nz = 0;
        for (long i = 0; i < 2 * k; i++)
            nz += out[i] != 0;
        CHECK(r.w == 1300 && next == 1300 && k == 500 && !nz, "skip: 1300 counted, 500 zeros read: %llu, %ld, %d",
              (unsigned long long)r.w, k, nz);
        CHECK(rdof_bl_ring_filled(&r, 800, 500) == 500, "skip: filler: %ld", rdof_bl_ring_filled(&r, 800, 500));
        rdof_bl_ring_free(&r);
    }

    /* a capture over filler: gap_samples counts what's in it (not what's before), the frame says gap */
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 3000;
    static char all[300000];
    char out[4096];
    rdof_bl_ring_init(&ring, 768000);
    float iq[2 * 1000];
    for (int k = 0; k < 2000; k++)
        iq[k] = 0.5f;
    for (int k = 0; k < 10; k++)
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
    put_filler(1000); /* [10000, 11000): before the capture */
    for (int k = 0; k < 66; k++)
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
    CHECK(ring.w == 77000, "the history: %llu", (unsigned long long)ring.w);
    int c = ask(bl, "{\"op\": \"capture\", \"freq\": 438.1125, \"seconds\": 0.05, \"pre_s\": 0.05}", now);
    size_t total = drain(bl, c, out, sizeof out); /* sc0 38600, to 115400 */
    memcpy(all, out, total);
    for (int k = 0; k < 10; k++)
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
    put_filler(1500); /* [87000, 88500): in it */
    for (int k = 0; k < 30; k++)
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
    rdof_bl_tick(bl, now + 0.1);
    total += drain(bl, c, all + total, sizeof all - total);
    all[total] = 0;
    long samples = 0, zeros = 0, flagged = 0;
    char *p = all, *done = NULL;
    while (p < all + total) {
        char *e = memchr(p, '\n', (size_t)(all + total - p));
        if (!e)
            break;
        *e = 0;
        char b[32], fl[16];
        if (field(p, "bytes", b, sizeof b)) {
            const long nb = atol(b);
            if (field(p, "flags", fl, sizeof fl) && atoi(fl) & 1)
                flagged++;
            for (long i = 0; i < nb; i += 2)
                zeros += !e[1 + i] && !e[2 + i];
            samples += nb / 2;
            p = e + 1 + nb;
        } else {
            if (strstr(p, "\"done\""))
                done = p;
            p = e + 1;
        }
    }
    /* frames of 8192 from 38600: the filler is in two of them */
    CHECK(samples == 76800 && zeros == 1500 && flagged == 2, "%ld samples, %ld zeros, %ld frames flagged", samples,
          zeros, flagged);
    CHECK(done && strstr(done, "\"gap_samples\":1500,") && strstr(done, "\"overflows\":1,"),
          "the filler in gap_samples: %s", done ? done : "(none)");
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);

    /* a trigger: the filler in what it sends, in the channel's samples (16 wideband ones each) */
    rdof_bl_ring_init(&ring, 768000);
    put_tone(100, 0, 0);
    c = ask(bl, "{\"op\":\"trigger\",\"freq\":438.1125,\"pre_s\":0.02,\"post_s\":0.2,\"min_ms\":5,"
                "\"floor_db\":-50,\"timeout_s\":5,\"fmt\":\"cs16\"}", now);
    total = trig_run(bl, c, &now, 20, 0, 0, all, 0, sizeof all);
    total = trig_run(bl, c, &now, 50, 438.1125e6 - 438.225e6, 0.3f, all, total, sizeof all);
    put_filler(7680); /* 10 ms: 480 of the channel's samples */
    total = trig_run(bl, c, &now, 300, 438.1125e6 - 438.225e6, 0.3f, all, total, sizeof all);
    done = NULL;
    for (size_t i = 0; i + 7 < total && !done; i++)
        if (!memcmp(all + i, "{\"done\"", 7))
            done = all + i;
    CHECK(done && strstr(done, "\"gap_samples\":480,") && strstr(done, "\"overflows\":1,"),
          "the trigger's gap_samples: %s", done ? done : "(none)");
    rdof_bl_closed(bl, c, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

static size_t drain_all(rdof_bl_t *bl, int c, char *out, size_t cap, size_t have)
{
    size_t k;
    while (have + 1 < cap && (k = rdof_bl_output(bl, c, (uint8_t *)out + have, cap - 1 - have)) > 0)
        have += k;
    out[have] = 0;
    return have;
}

static int count(const char *text, const char *needle)
{
    int n = 0;
    for (const char *p = text; (p = strstr(p, needle)) != NULL; p += strlen(needle))
        n++;
    return n;
}

/* dmr-bursts records' decode: a voice call and CSBKs built by the job code, clean and with bit errors. */
static void decode_job(const char *json, rdof_bj_burst_t *out, int *n)
{
    static rdof_jnode_t nodes[64];
    static char sb[4096];
    static uint8_t ambe[RDOF_BJ_RAW_MAX * 33]; /* raw's bursts too */
    rdof_jdoc_t d = {.nodes = nodes, .max = 64, .buf = sb, .cap = sizeof sb};
    rdof_bj_job_t j;
    char e[200], note[200], done[200];
    const int root = rdof_jparse(&d, json, strlen(json));
    e[0] = 0;
    CHECK(root >= 0 && rdof_bj_parse(&d, root, &j, ambe, sizeof ambe, e, sizeof e), "job parses (%d): %s", root, e);
    *n = rdof_bj_build(&j, 0, out, 64, note, done, sizeof note, e, sizeof e);
    CHECK(*n > 0, "job builds: %s", e);
}

static rdof_bl_burst_t heard(const rdof_bj_burst_t *q)
{
    rdof_bl_burst_t b = {.cc = 2};
    b.dt = q->control & 0x40 ? q->control & 0x0F : q->control & 0x20 ? RDOF_BL_VOICE_SYNC : RDOF_BL_VOICE;
    b.n = (int8_t)(b.dt == RDOF_BL_VOICE ? q->control & 0x0F : 0);
    memcpy(b.raw, q->burst, 33);
    return b;
}

/* A data job's --udp-payload goes out byte for byte: the packet's index is stamped on filler (--octets) only. It
   was stamped on a given payload too, so a request starting 05 07 reached the radio as 00 00. */
static void test_udp_payload_kept(void)
{
    static rdof_bj_burst_t a[64], b[64], f0[64], f1[64];
    int na = 0, nb = 0, n0 = 0, n1 = 0;
#define UDPJ "{\"tool\":\"bench_tx\",\"cmd\":\"data\",\"freq\":438.1125,\"cc\":2,\"src\":9990301,\"dst\":9990199," \
             "\"private\":true,\"udp_port\":4001,"
    decode_job(UDPJ "\"udp_payload\":\"050722040098968151\"}", a, &na);
    decode_job(UDPJ "\"udp_payload\":\"000022040098968151\"}", b, &nb);
    CHECK(na == nb && na > 0 && memcmp(a, b, (size_t)na * sizeof a[0]) != 0,
          "a payload's first two octets are the caller's (%d and %d bursts)", na, nb);
    decode_job(UDPJ "\"octets\":9}", f0, &n0);
    decode_job(UDPJ "\"octets\":9}", f1, &n1);
    CHECK(n0 == n1 && n0 > 0 && !memcmp(f0, f1, (size_t)n0 * sizeof f0[0]), "filler builds alike");
#undef UDPJ
}

static void test_decode(void)
{
    rdof_bj_burst_t q[64];
    int n = 0;
    char out[1200];
    decode_job("{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"cc\":2,\"src\":9990301,\"dst\":215,\"superframes\":1}", q, &n);
    rdof_bj_emb_t emb = {0};
    int lcs = 0, ok = 0;
    for (int i = 0; i < n; i++) {
        rdof_bl_burst_t b = heard(&q[i]);
        if (i == 0)
            b.raw[5] ^= 0x10; /* one bit in the header's BPTC */
        rdof_bj_burst_decode(&emb, &b, out, sizeof out);
        ok += strstr(out, "\"fec_ok\":true") != NULL;
        if (i == 0)
            CHECK(strstr(out, "\"bptc_corrected\":1") && strstr(out, "\"rs129_ok\":true") &&
                      strstr(out, "\"bit_err_est\":1") && strstr(out, "\"type\":\"grp_voice\"") &&
                      strstr(out, "\"src\":9990301,\"dst\":215"),
                  "the header's decode: %s", out);
        if (b.dt == RDOF_BL_VOICE && b.n == 4) {
            lcs++;
            CHECK(strstr(out, "\"lc\":{\"type\":\"grp_voice\"") && strstr(out, "\"emb_flco\":0") &&
                      strstr(out, "\"emb_corrected\":0"),
                  "voice E's embedded LC: %s", out);
        } else if (b.dt == RDOF_BL_VOICE || b.dt == RDOF_BL_VOICE_SYNC) {
            CHECK(strstr(out, "\"lc\":null") && strstr(out, "\"ambe_corrected\":[0,0,0]"), "voice: %s", out);
        }
    }
    CHECK(lcs == 1 && ok == n, "one embedded LC (%d), every burst's FEC ok (%d of %d)", lcs, ok, n);
    decode_job("{\"tool\":\"bench_tx\",\"cmd\":\"csbk\",\"freq\":438.1125,\"cc\":2,\"count\":1}", q, &n);
    rdof_bl_burst_t b = heard(&q[0]);
    rdof_bj_burst_decode(&emb, &b, out, sizeof out);
    CHECK(strstr(out, "\"crc_ok\":true") && strstr(out, "\"lc\":{\"type\":\"csbk\",\"csbko\":"), "csbk: %s", out);
    memset(b.raw, 0x55, 12); /* past what the BPTC corrects */
    rdof_bj_burst_decode(&emb, &b, out, sizeof out);
    CHECK(strstr(out, "\"fec_ok\":false"), "a ruined csbk: %s", out);
}

/* bench_tx raw: the client's own bursts go out byte for byte, as built, the control byte from each one's sync */
static void test_raw(void)
{
    static rdof_bj_burst_t ref[64], got[64];
    int nref = 0, n = 0;
    decode_job("{\"tool\":\"bench_tx\",\"cmd\":\"csbk\",\"freq\":438.1125,\"cc\":2,\"count\":2}", ref, &nref);
    static char job[4096], list[2048];
    list[0] = 0;
    for (int i = 0; i < nref; i++) {
        char *p = list + strlen(list);
        *p++ = i ? ',' : '"';
        for (int k = 0; k < 33; k++)
            p += snprintf(p, 3, "%02X", ref[i].burst[k]);
    }
    strcat(list, "\"");
    /* one string with commas */
    snprintf(job, sizeof job, "{\"tool\":\"bench_tx\",\"cmd\":\"raw\",\"freq\":438.1125,\"cc\":2,\"bursts\":%s}", list);
    decode_job(job, got, &n);
    bool same = n == nref;
    for (int i = 0; same && i < n; i++)
        same = got[i].control == ref[i].control && !memcmp(got[i].burst, ref[i].burst, 33);
    CHECK(same, "raw: %d bursts as given (%d)", n, nref);
    /* an array of strings */
    char arr[2048] = "[";
    for (int i = 0; i < nref; i++) {
        char *p = arr + strlen(arr);
        p += snprintf(p, 3, "%s\"", i ? "," : "");
        for (int k = 0; k < 33; k++)
            p += snprintf(p, 3, "%02x", ref[i].burst[k]);
        strcpy(p, "\"");
    }
    strcat(arr, "]");
    snprintf(job, sizeof job, "{\"tool\":\"bench_tx\",\"cmd\":\"raw\",\"freq\":438.1125,\"cc\":2,\"bursts\":%s}", arr);
    decode_job(job, got, &n);
    CHECK(n == nref && !memcmp(got[n - 1].burst, ref[n - 1].burst, 33), "raw as an array: %d", n);
    /* keyed as its first burst with a sync: a radio's each on its own, a base station's (or with none) on a carrier */
    rdof_bj_job_t raw = {.cmd = RDOF_BJ_RAW, .family = RDOF_FAMILY_MS};
    rdof_bj_burst_t two[2] = {{0}, got[0]};
    CHECK(!rdof_bj_held(&raw, two, 2) && rdof_bj_held(&raw, two, 1), "raw: an MS burst after one with no sync");
    rdof_duplex_idle(2, two[1].burst);
    CHECK(rdof_bj_held(&raw, two, 2), "raw: a BS burst");

    /* refused: none, short, no sync */
    static rdof_jnode_t nodes[64];
    static char sb[4096];
    static uint8_t buf[RDOF_BJ_RAW_MAX * 33];
    /* a burst with no sync whose EMB doesn't decode either */
    uint8_t junk[33];
    int vn = -1, v = 0;
    do {
        for (int k = 0; k < 33; k++)
            junk[k] = (uint8_t)(v * 37 + k * 11);
        vn = -1;
    } while (rdof_benchtx_control(junk, -1, &vn) >= 0 && ++v < 256);
    char nosync[200];
    int w = snprintf(nosync, sizeof nosync, "{\"tool\":\"bench_tx\",\"cmd\":\"raw\",\"freq\":438.1125,\"bursts\":[\"");
    for (int k = 0; k < 33; k++)
        w += snprintf(nosync + w, sizeof nosync - (size_t)w, "%02x", junk[k]);
    snprintf(nosync + w, sizeof nosync - (size_t)w, "\"]}");
    const char *const BAD[] = {
        "{\"tool\":\"bench_tx\",\"cmd\":\"raw\",\"freq\":438.1125}",
        "{\"tool\":\"bench_tx\",\"cmd\":\"raw\",\"freq\":438.1125,\"bursts\":\"00ff\"}", nosync};
    static const char *const WHY[] = {"raw needs --bursts", "isn't 66 hex digits", "has no sync"};
    for (int i = 0; i < 3; i++) {
        rdof_jdoc_t d = {.nodes = nodes, .max = 64, .buf = sb, .cap = sizeof sb};
        rdof_bj_job_t j;
        char e[200] = "";
        const int root = rdof_jparse(&d, BAD[i], strlen(BAD[i]));
        CHECK(!rdof_bj_parse(&d, root, &j, buf, sizeof buf, e, sizeof e) && strstr(e, WHY[i]), "raw %d: %s", i, e);
    }

    /* on the engine: as built (a router's path would frame them again), every burst pushed */
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 5000;
    memset(&tx, 0, sizeof tx);
    routed = true;
    snprintf(job, sizeof job, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"raw\",\"freq\":438.1125,\"cc\":2,"
                              "\"bursts\":%s}}", list);
    const int c = ask(bl, job, now);
    for (int i = 0; i < 40; i++) {
        now += 0.02;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
    }
    CHECK(tx.as_built && tx.naired == nref && !memcmp(tx.aired[0] + 1, ref[0].burst, 33) && tx.aired[0][0] == ref[0].control,
          "raw on the air: as built %d, %d of %d", tx.as_built, tx.naired, nref);
    routed = false;
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}

static void no_emit(void *ctx, const char *line) { (void)ctx, (void)line; }

/* A late entry (--late K): no header, the call's first K bursts left out, each burst at its own position; the
 * listener takes it as one call, "late entry", its addresses from the embedded LC, ended by its terminators. */
static void test_late(void)
{
    rdof_bj_burst_t q[64];
    int n = 0;
    decode_job("{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"cc\":2,\"src\":9990301,\"dst\":215,"
               "\"superframes\":6,\"late\":8,\"terminators\":3}", q, &n);
    CHECK(n == 36 - 8 + 3, "28 voice bursts and 3 terminators: %d", n);
    int headers = 0, misplaced = 0;
    for (int i = 0; i < n; i++) {
        headers += q[i].control == (RDOF_SYNC_DATA | RDOF_DT_VOICE_LC_HEADER);
        if (i < 28) {
            const int pos = (8 + i) % 6, got = q[i].control == RDOF_SYNC_AUDIO ? 0 : q[i].control;
            misplaced += got != pos;
        }
    }
    CHECK(headers == 0 && misplaced == 0 && q[28].control == (RDOF_SYNC_DATA | RDOF_DT_TERMINATOR_WITH_LC),
          "no header (%d), from voice C on at each position (%d misplaced), then the terminator", headers, misplaced);
    static rdof_bj_listener_t l;
    rdof_bj_listen_init(&l, true, false);
    for (int i = 0; i < n; i++) {
        rdof_bl_burst_t b = heard(&q[i]);
        b.t = 100.0 + 0.06 * i;
        rdof_bj_listen_burst(&l, &b, no_emit, NULL);
    }
    const rdof_bj_call_t *c = &l.calls[0];
    CHECK(l.ncalls == 1 && c->start && !strcmp(c->start, "late entry") && c->headers == 0 && c->voice == 28,
          "one late entry call, 28 voice bursts: %d %s %d", l.ncalls, c->start ? c->start : "-", c->voice);
    CHECK(c->has_src && c->src == 9990301 && c->dst == 215 && c->terminators == 3 && c->ended_by &&
              !strcmp(c->ended_by, "terminator"),
          "its addresses from the embedded LC, ended by its terminators: %d %u %u %d", c->has_src, (unsigned)c->src,
          (unsigned)c->dst, c->terminators);
    rdof_bj_listen_free(&l);
    /* --late 0: no header, the whole call from its first A */
    decode_job("{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"cc\":2,\"superframes\":2,\"late\":0}", q, &n);
    CHECK(n >= 12 && q[0].control == RDOF_SYNC_AUDIO, "late 0: from A, no header (%d bursts, first %02x)", n,
          q[0].control);
}

static void test_run(void)
{
    static char out[1 << 20], lis[1 << 20];
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 2000;
    memset(&tx, 0, sizeof tx);

    /* refused: not a TX frequency, no job, an option it can't read */
    int c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.0625}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "not a TX frequency: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"argv\":[\"ls\"]}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\""), "no job: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                "\"family\":\"xx\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--family"), "a bad option: %s", out);
    rdof_bl_closed(bl, c, now);

    /* a listen job on the TX frequency's channel (1), then two voice calls with a talker alias heard by it */
    const int cl = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"listen\",\"freq\":438.1125,"
                           "\"seconds\":5,\"json\":true}}", now);
    const int ct = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"cc\":2,"
                           "\"power\":32,\"src\":9990301,\"dst\":9990199,\"private\":true,\"superframes\":2,"
                           "\"calls\":2,\"talker_alias\":\"BENCH\"}}", now);
    /* a second voice job waits for the first */
    const int cw = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"csbk\",\"freq\":438.1125,"
                           "\"count\":3,\"power_dbm\":-3.5}}", now);
    size_t no = 0, nl = 0, nw = 0;
    static char ow[65536];
    bool overlap = false;
    for (int i = 0; i < 700 && !(rdof_bl_finished(bl, ct) && rdof_bl_finished(bl, cw) && rdof_bl_finished(bl, cl)); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, 1);
        no = drain_all(bl, ct, out, sizeof out, no);
        nl = drain_all(bl, cl, lis, sizeof lis, nl);
        nw = drain_all(bl, cw, ow, sizeof ow, nw);
        overlap |= strstr(ow, "\"started\"") && !strstr(out, "\"exit\"");
    }
    CHECK(is_json_lines(out) && strstr(out, "\"started\"") && strstr(out, "\"exit\":0"), "the voice job: %.300s", out);
    CHECK(strstr(out, "voice on 438.1125 MHz cc 2") && strstr(out, "power 32 noted"), "its log: %.600s", out);
    CHECK(count(out, "call from ") == 2 && strstr(out, "call 2 from 9990302 done"), "two calls: %.900s", out);
    CHECK(tx.cc == 2 && tx.freq == 438112500 && tx.power == 255 && tx.power_dbm == -3.5,
          "the last job opened at %u cc %d power %d, %.1f dBm", tx.freq, tx.cc, tx.power, tx.power_dbm);
    CHECK(strstr(ow, "power_dbm -3.5 noted"), "the csbk job's power in dBm: %.600s", ow);
    CHECK(strstr(ow, "\"state\":\"queued\"") && strstr(ow, "\"exit\":0") && !overlap, "the csbk job waited: %s", ow);
    CHECK(strstr(ow, "csbk: 3 burst(s) sent"), "the csbk job's log: %s", ow);
    CHECK(!tx.open, "the transmitter is given back");
    CHECK(is_json_lines(lis) && strstr(lis, "\"exit\":0"), "the listen job: %.300s", lis);
    CHECK(strstr(lis, "\\\"src\\\": 9990301") || strstr(lis, "9990301"), "heard the first call: %.600s", lis);
    CHECK(strstr(lis, "9990302") && strstr(lis, "BENCH"), "heard the second call and its alias: %.2000s",
          lis + (nl > 2000 ? nl - 2000 : 0));
    CHECK(!rdof_bl_wants_bursts(bl), "no bursts wanted after the jobs");
    rdof_bl_closed(bl, cl, now);
    rdof_bl_closed(bl, ct, now);
    rdof_bl_closed(bl, cw, now);

    /* {"op":"end"} on a 60 s listen's own connection: it ends at once with its records, as its timer would */
    {
        const int l2 = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"listen\",\"freq\":438.1125,"
                               "\"seconds\":60,\"json\":true}}", now);
        const int t2 = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                               "\"cc\":2,\"src\":9990303,\"dst\":9990199,\"private\":true,\"superframes\":2}}", now);
        nl = no = 0;
        lis[0] = 0;
        for (int i = 0; i < 700 && !rdof_bl_finished(bl, t2); i++) {
            rdof_bl_tick(bl, now += 0.01);
            tx_air(bl, now, 1);
            no = drain_all(bl, t2, out, sizeof out, no);
            nl = drain_all(bl, l2, lis, sizeof lis, nl);
        }
        for (int i = 0; i < 50; i++) /* the call's end heard */
            rdof_bl_tick(bl, now += 0.01), nl = drain_all(bl, l2, lis, sizeof lis, nl);
        CHECK(!strstr(lis, "\"exit\"") && strstr(lis, "9990303"), "the listen runs on, the call heard: %.300s", lis);
        const char *junk = "{\"op\":\"info\"}\n";
        rdof_bl_input(bl, l2, junk, strlen(junk), now);
        rdof_bl_tick(bl, now += 0.01);
        nl = drain_all(bl, l2, lis, sizeof lis, nl);
        CHECK(strstr(lis, "only {\\\"op\\\":\\\"end\\\"} is read") && !strstr(lis, "\"exit\""),
              "another line is noted, the job goes on: %.300s", lis + (nl > 300 ? nl - 300 : 0));
        const double t_end = now;
        const char *end = "{\"op\":\"end\"}\n";
        rdof_bl_input(bl, l2, end, strlen(end), now);
        for (int i = 0; i < 5 && !rdof_bl_finished(bl, l2); i++)
            rdof_bl_tick(bl, now += 0.01), nl = drain_all(bl, l2, lis, sizeof lis, nl);
        CHECK(rdof_bl_finished(bl, l2) && now - t_end < 0.1 && strstr(lis, "stopped by the client") &&
                  strstr(lis, "\"exit\":0") && count(lis, "9990303") >= 2,
              "ended now, its call summary out, exit 0: %.600s", lis + (nl > 600 ? nl - 600 : 0));
        rdof_bl_closed(bl, l2, now);
        rdof_bl_closed(bl, t2, now);
    }
    /* end during a TX job's key-up: the key-up goes out whole, its listen_after doesn't run */
    {
        const int t4 = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                               "\"cc\":2,\"superframes\":2,\"listen_after\":30}}", now);
        no = 0;
        for (int i = 0; i < 20; i++)
            rdof_bl_tick(bl, now += 0.01), tx_air(bl, now, 1), no = drain_all(bl, t4, out, sizeof out, no);
        const char *end = "{\"op\":\"end\"}\n";
        rdof_bl_input(bl, t4, end, strlen(end), now);
        for (int i = 0; i < 700 && !rdof_bl_finished(bl, t4); i++)
            rdof_bl_tick(bl, now += 0.01), tx_air(bl, now, 1), no = drain_all(bl, t4, out, sizeof out, no);
        CHECK(strstr(out, "sent ") && strstr(out, "\"exit\":0") && !strstr(out, "listening on") && !tx.open,
              "the key-up whole, no listen_after: %.600s", out + (no > 600 ? no - 600 : 0));
        rdof_bl_closed(bl, t4, now);
    }
    /* {"op":"stop","job":ID} from another connection; a job that isn't there */
    {
        const int l3 = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"listen\",\"freq\":438.1125,"
                               "\"seconds\":60,\"json\":true}}", now);
        rdof_bl_tick(bl, now += 0.01);
        nl = drain_all(bl, l3, lis, sizeof lis, 0);
        char id[24] = "", req[96];
        CHECK(field(lis, "started", id, sizeof id), "a listen says its job: %s", lis);
        snprintf(req, sizeof req, "{\"op\":\"stop\",\"job\":%s}", id);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "{\"stopped\":"), "stopped: %s", out);
        rdof_bl_closed(bl, c, now);
        for (int i = 0; i < 5 && !rdof_bl_finished(bl, l3); i++)
            rdof_bl_tick(bl, now += 0.01), nl = drain_all(bl, l3, lis, sizeof lis, nl);
        CHECK(rdof_bl_finished(bl, l3) && strstr(lis, "\"exit\":0"), "the job ended, exit 0: %s", lis);
        rdof_bl_closed(bl, l3, now);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"bad_request\"") && strstr(out, "no running job"), "gone: %s", out);
        rdof_bl_closed(bl, c, now);
    }

    /* closing the connection mid-call unkeys */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"superframes\":5}}",
            now);
    for (int i = 0; i < 50; i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
    }
    CHECK(tx.open && !tx.as_built, "keyed (%d), may be framed on the way (%d)", tx.open, tx.as_built);
    rdof_bl_closed(bl, c, now);
    CHECK(!tx.open, "closing gives the transmitter back");

    /* a frequency in one of the bench's TX bands, listed nowhere, is a transmit frequency; one past the band isn't */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":144.95,\"superframes\":5}}",
            now);
    for (int i = 0; i < 50; i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
    }
    CHECK(tx.open && tx.freq == 144950000, "keyed in a band (%d) at %u", tx.open, tx.freq);
    rdof_bl_closed(bl, c, now);
    CHECK(!tx.open, "the band's job gives the transmitter back");
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":148.0125}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\"") && strstr(out, "isn't a transmit frequency"), "past the band: %s", out);
    rdof_bl_closed(bl, c, now);
    /* headers, terminators or late entry: the bursts as built */
    static const char *const BUILT[] = {"\"headers\":0", "\"terminators\":2", "\"late\":2"};
    for (int k = 0; k < 3; k++) {
        char req[200];
        snprintf(req, sizeof req, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,%s}}",
                 BUILT[k]);
        c = ask(bl, req, now);
        for (int i = 0; i < 20; i++) {
            now += 0.01;
            rdof_bl_tick(bl, now);
            tx_air(bl, now, -1);
        }
        CHECK(tx.open && tx.as_built, "%s: as built (%d %d)", BUILT[k], tx.open, tx.as_built);
        rdof_bl_closed(bl, c, now);
    }
    /* max_s ends a job */
    c = ask(bl, "{\"op\":\"run\",\"max_s\":0.5,\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                "\"superframes\":5}}", now);
    no = 0;
    for (int i = 0; i < 100; i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    CHECK(strstr(out, "\"exit\":-9") && strstr(out, "max_s") && !tx.open, "max_s: %.400s", out);
    rdof_bl_closed(bl, c, now);
    /* all sent, then refused before it went out: the job fails, it doesn't exit 0 */
    tx.refuse_at_end = true;
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"csbk\",\"freq\":438.1125,\"count\":2}}",
            now);
    no = 0;
    for (int i = 0; i < 100; i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    tx.refuse_at_end = false;
    CHECK(strstr(out, "\"exit\":1") && strstr(out, "transmit failed: the transmitter refused the call") && !tx.open,
          "refused at the end: %.400s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}

/* ── bench_tx outbound and --family ── */

/* Each `"key": N` in the tool's out lines (JSON escaped in JSON) after p, into v (up to max): how many. */
static int out_values(const char *p, const char *key, double *v, int max)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\\\"%s\\\": ", key);
    int n = 0;
    for (; (p = strstr(p, pat)) != NULL && n < max; p += strlen(pat))
        v[n++] = atof(p + strlen(pat));
    return n;
}

static int run_ob(rdof_bl_t *bl, const char *req, double *now, char *out, size_t cap)
{
    const int c = ask(bl, req, *now);
    size_t n = 0;
    for (int i = 0; i < 300 && !rdof_bl_finished(bl, c); i++) {
        *now += 0.01;
        ob.now = *now;
        rdof_bl_tick(bl, *now);
        n = drain_all(bl, c, out, cap, n);
    }
    return c;
}

/* bench_tx --offset-hz and --offset-sweep: refused where the carrier can't move or the job's wrong; a sweep's steps
 * set before their first burst, each with a step record; a constant offset for every call. */
#if defined(RDOF_RUST) && RDOF_RUST
/* A voice job's lead (bench-api.md 14.3): unsupported without the hook, its refusals, each call's before its first
 * burst, its records. */
static void test_lead(void)
{
    static char out[1 << 18];
    double now = 7000;
    memset(&tx, 0, sizeof tx);
    memset(&offs, 0, sizeof offs);
    memset(&leads, 0, sizeof leads);
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    int c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                    "\"lead_ms\":100}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "sends no lead"), "no tx_lead: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);

    const rdof_bl_platform_t pl = plat_lead();
    bl = rdof_bl_new(&pl);
    c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"noise\":false,\"lead\":true,"), "info: features.lead: %.200s", strstr(out, "features"));
    rdof_bl_closed(bl, c, now);
    static const char *const BAD[][3] = {
        {"voice", "\"lead_ms\":2001", "0-2000"},
        {"voice", "\"lead_ms\":-1", "0-2000"},
        {"voice", "\"lead_ms\":\"100\"", "0-2000"},
        {"voice", "\"lead\":\"idle\"", "needs lead_ms"},
        {"voice", "\"lead\":\"tone\",\"lead_ms\":100", "carrier or idle"},
        {"csbk", "\"lead_ms\":100", "voice jobs only"},
    };
    for (size_t k = 0; k < sizeof BAD / sizeof BAD[0]; k++) {
        char req[300];
        snprintf(req, sizeof req,
                 "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"%s\",\"freq\":438.1125,%s}}", BAD[k][0],
                 BAD[k][1]);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"bad_request\"") && strstr(out, BAD[k][2]), "%s: %s", BAD[k][1], out);
        rdof_bl_closed(bl, c, now);
    }

    /* two calls, an idle lead of 600 ms each (MS: ten bursts a slot apart), handed over before each first burst */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"superframes\":1,"
                "\"calls\":2,\"lead\":\"idle\",\"lead_ms\":600}}", now);
    size_t no = 0;
    for (int i = 0; i < 900 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    CHECK(strstr(out, "\"exit\":0") && leads.n == 2 && leads.at[0] == 0 && leads.at[1] > 0 &&
              leads.kind[0] == RDOF_LEAD_IDLE && leads.symbols[0] == 2880 && leads.symbols[1] == 2880,
          "two calls, each with its lead (%d at %d, %d): %.600s", leads.n, leads.at[0], leads.at[1], out);
    CHECK(strstr(out, "voice on 438.1125 MHz cc 2, an idle lead 600.0 ms") &&
              strstr(out, "lead: idle for 600.0 ms before the first header, the key-up 614.6 ms before its sync"),
          "the log names it: %.800s", out);
    CHECK(count(out, "\\\"type\\\":\\\"lead\\\"") == 2 &&
              strstr(out, "\\\"call\\\":2,\\\"lead\\\":\\\"idle\\\",\\\"lead_ms\\\":600.0,") &&
              strstr(out, "\\\"key_to_sync_ms\\\":614.58}"),
          "a lead record a call: %.1500s", out);
    rdof_bl_closed(bl, c, now);

    /* refused by the transmitter: the job fails before anything keys */
    leads.refuse = "busy with another";
    const int pushed = offs.pushes;
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"superframes\":1,"
                "\"lead_ms\":10}}", now);
    no = 0;
    for (int i = 0; i < 300 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    CHECK(strstr(out, "\"exit\":1") && strstr(out, "can't send the lead: busy with another") && offs.pushes == pushed,
          "refused: %.600s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}
#endif

static void test_offset(void)
{
    static char out[1 << 18];
    double now = 5000;
    memset(&tx, 0, sizeof tx);
    memset(&offs, 0, sizeof offs);
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    int c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                    "\"offset_hz\":500}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "can't move its carrier"), "no tx_offset: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);

    const rdof_bl_platform_t po = plat_offset();
    bl = rdof_bl_new(&po);
    static const char *const BAD[][2] = {
        {"\"offset_hz\":2600", "at most +-2500"},
        {"\"offset_sweep\":\"-3000:0:500\"", "within +-2500"},
        {"\"offset_sweep\":\"-500:500:0\"", "FROM:TO:STEP"},
        {"\"offset_sweep\":\"500:-500:250\"", "FROM:TO:STEP"},
        {"\"offset_sweep\":\"-500:500:250\",\"calls\":2", "one voice call"},
        {"\"offset_sweep\":\"-500:500:250\",\"offset_hz\":100", "one voice call"},
        {"\"offset_sweep\":\"-500:500:250\",\"superframes\":3", "leave it out"},
        {"\"offset_sweep\":\"-2000:2000:100\",\"superframes_per_step\":5", "200 at most"},
        {"\"offset_sweep\":\"-2000:2000:10\"", "200 steps at most"},
        {"\"superframes_per_step\":2", "goes with --offset-sweep"},
    };
    for (size_t k = 0; k < sizeof BAD / sizeof BAD[0]; k++) {
        char req[300];
        snprintf(req, sizeof req, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,%s}}",
                 BAD[k][0]);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, BAD[k][1]), "%s: %s", BAD[k][0], out);
        rdof_bl_closed(bl, c, now);
    }

    /* a sweep: 3 headers, 3 steps of 2 superframes (12 voice bursts each), 3 terminators */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"headers\":3,"
                "\"terminators\":3,\"offset_sweep\":\"-500:500:500\",\"superframes_per_step\":2}}", now);
    size_t no = 0;
    for (int i = 0; i < 600 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    CHECK(strstr(out, "\"exit\":0") && tx.as_built, "the sweep ran, as built (%d): %.400s", tx.as_built, out);
    CHECK(offs.n == 3 && offs.at[0] == 0 && offs.at[1] == 15 && offs.at[2] == 27, "steps set at %d, %d, %d (%d)",
          offs.at[0], offs.at[1], offs.at[2], offs.n);
    CHECK(offs.hz[0] == -500 && offs.hz[1] == 0 && offs.hz[2] == 500, "steps %g %g %g", offs.hz[0], offs.hz[1],
          offs.hz[2]);
    CHECK(count(out, "\\\"type\\\":\\\"step\\\"") == 3, "3 step records: %.1500s", out);
    CHECK(strstr(out, "\\\"step\\\":2,\\\"steps\\\":3,\\\"offset_hz\\\":500.0") &&
              strstr(out, "\\\"superframes\\\":[4,5],\\\"bursts\\\":[27,41]"),
          "the last step's record: %.1500s", out);
    CHECK(strstr(out, "\\\"superframes\\\":[0,1],\\\"bursts\\\":[0,14]"), "the first step has the headers: %.1500s",
          out);
    rdof_bl_closed(bl, c, now);

    /* a constant offset: each call's first burst; refused by the transmitter: the job fails */
    memset(&offs, 0, sizeof offs);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"superframes\":1,"
                "\"calls\":2,\"offset_hz\":-1250}}", now);
    no = 0;
    for (int i = 0; i < 600 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    CHECK(strstr(out, "\"exit\":0") && offs.n == 2 && offs.hz[0] == -1250 && offs.hz[1] == -1250 && offs.at[0] == 0 &&
              offs.at[1] > 0 && strstr(out, "the carrier -1250 Hz from 438.1125 MHz"),
          "two calls at -1250 Hz (%d): %.600s", offs.n, out);
    rdof_bl_closed(bl, c, now);
    offs.refuse = "no";
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"offset_hz\":100}}",
            now);
    no = 0;
    for (int i = 0; i < 100 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, -1);
        no = drain_all(bl, c, out, sizeof out, no);
    }
    CHECK(strstr(out, "\"exit\":1") && strstr(out, "can't move the carrier: no"), "refused: %.600s", out);
    rdof_bl_closed(bl, c, now);
    offs.refuse = NULL;
    rdof_bl_free(bl);
}

static void test_outbound(void)
{
    static char out[1 << 18];
    static double sc[200], slot[200], nn[200];
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 4000;
    memset(&ob, 0, sizeof ob);
    memset(&tx, 0, sizeof tx);

    /* a family the routed path would frame again goes as built (the raw modem), not refused */
    routed = true;
    static const char *const FAM[] = {"{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                                      "\"family\":\"bs\"}}",
                                      "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"csbk\",\"freq\":438.1125,"
                                      "\"family\":\"ts2\"}}"};
    int c = -1;
    for (int k = 0; k < 2; k++) {
        c = ask(bl, FAM[k], now);
        for (int i = 0; i < 20; i++) {
            now += 0.01;
            rdof_bl_tick(bl, now);
            tx_air(bl, now, -1);
        }
        CHECK(tx.open && tx.as_built, "%s: as built (%d %d)", FAM[k], tx.open, tx.as_built);
        CHECK(tx.held == (k == 0), "%s: one carrier for a base station's only (%d)", FAM[k], tx.held);
        rdof_bl_closed(bl, c, now);
    }
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"data\",\"freq\":438.1125,"
                "\"family\":\"ms\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(!strstr(out, "\"error\""), "MS goes through the router: %s", out);
    rdof_bl_closed(bl, c, now);
    routed = false;
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                "\"voice_slot\":1}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--voice-slot"), "--voice-slot: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                "\"family\":\"ms\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--family ms"), "an MS outbound: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                "\"seconds\":61}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--seconds 0.5-60"), "61 s: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.0625}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "not a TX frequency: %s", out);
    rdof_bl_closed(bl, c, now);
    {
        /* the key-up limit: in info's "tx", and an outbound longer than it refused before "started" */
        rdof_bl_platform_t lp = PLAT;
        lp.tx_limits = f_tx_limits;
        rdof_bl_t *lb = rdof_bl_new(&lp);
        int k = ask(lb, "{\"op\": \"info\"}", now);
        drain(lb, k, out, sizeof out);
        CHECK(strstr(out, "\"tx\":{\"max_key_s\":20.0,\"max_dbm\":7.0,\"power\":null}"), "info tx: %s", out);
        rdof_bl_closed(lb, k, now);
        k = ask(lb, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                    "\"seconds\":30}}", now);
        drain(lb, k, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"refused\"") && strstr(out, "max_key_s 20.0") && !strstr(out, "started") && !ob.open,
              "30 s over a 20 s limit: %s", out);
        rdof_bl_closed(lb, k, now);
        /* a voice call the same, by its bursts: 3 headers, 6 a superframe and 8 terminators. 53 superframes: 19.74 s,
         * 54: 20.10 s */
        static const struct {
            const char *job;
            bool fits;
        } KEY[] = {{"\"cmd\":\"voice\",\"superframes\":53", true},
                   {"\"cmd\":\"voice\",\"superframes\":54", false},
                   {"\"cmd\":\"voice\",\"superframes\":200", false},
                   {"\"cmd\":\"voice\",\"superframes\":30,\"calls\":3", true}, /* each call a key-up of its own */
                   {"\"cmd\":\"csbk\",\"count\":20", true}};
        for (size_t i = 0; i < sizeof KEY / sizeof KEY[0]; i++) {
            char req[256];
            snprintf(req, sizeof req, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"freq\":438.1125,\"cc\":2,%s}}",
                     KEY[i].job);
            k = ask(lb, req, now);
            for (int t = 0; t < 5; t++)
                rdof_bl_tick(lb, now += 0.01);
            drain(lb, k, out, sizeof out);
            const bool refused = strstr(out, "\"code\":\"refused\"") && strstr(out, "max_key_s 20.0");
            CHECK(KEY[i].fits ? !refused && strstr(out, "started") : refused && !strstr(out, "started"),
                  "%s with a 20 s limit: %.300s", KEY[i].job, out);
            rdof_bl_closed(lb, k, now);
        }
        rdof_bl_free(lb);
    }
    rdof_bl_closed(bl, c, now);
    CHECK(!ob.open && !ob.polls, "nothing keyed");

    /* 1 s from TS1: 33 slots, a record each, 30 ms (1440 samples) apart, the slots alternating */
    ob.first = 8;
    c = run_ob(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                   "\"cc\":1,\"seconds\":1,\"power\":10}}", &now, out, sizeof out);
    CHECK(ob.cfg.freq_hz == 438112500 && ob.cfg.cc == 1 && ob.cfg.power.level == 10 && isnan(ob.cfg.power.dbm) &&
              ob.cfg.seconds == 1,
          "its setup: %u cc %d power %d %.1f s", ob.cfg.freq_hz, ob.cfg.cc, ob.cfg.power.level, ob.cfg.seconds);
    CHECK(is_json_lines(out) && strstr(out, "\"started\"") && strstr(out, "\"exit\":0") && ob.closed && !ob.open &&
              ob.unkeyed, "the job: %.400s", out);
    CHECK(strstr(out, "outbound on 438.1125 MHz cc 1: BS idle bursts with the CACH on both slots, 33 slots"),
          "its log: %.800s", out);
    const char *st = strstr(out, "\\\"start\\\"");
    CHECK(st && strstr(st, "\\\"first_slot\\\": 1") && strstr(st, "\\\"period_samples\\\": 1440.0") &&
              strstr(st, "\\\"sc0\\\": 1012295") && strstr(st, "\\\"t0\\\": 1900000000.256146") &&
              strstr(st, "\\\"ppm\\\": -28.00"), "the start record: %.400s", st ? st : out);
    const char *recs = st ? strstr(st, "\n") : out;
    const int k = out_values(recs, "sc", sc, 200);
    out_values(recs, "slot", slot, 200);
    out_values(recs, "n", nn, 200);
    bool steady = k >= 33;
    for (int i = 1; i < 33; i++)
        steady &= sc[i] - sc[i - 1] == 1440 && nn[i] == i && slot[i] == (i % 2 ? 2 : 1);
    CHECK(steady && sc[0] == OB_BASE + 8 * 1440 + 775, "%d records, 1440 samples apart, TS1 first: %.0f %.0f", k, sc[0],
          sc[1]);
    const int idles = count(out, "\\\"kind\\\": \\\"IDLE\\\"");
    CHECK(idles >= 33 && idles <= 35 && count(out, "\\\"sync\\\": \\\"BS_DATA\\\"") == idles, "an idle burst each: %d",
          idles);
    const char *sum = strstr(out, "\\\"summary\\\"");
    CHECK(sum && strstr(sum, "\\\"skips\\\": 0") && strstr(sum, "\\\"sc0\\\": 1012295"), "the summary: %.300s",
          sum ? sum : "(none)");
    rdof_bl_closed(bl, c, now);

    /* TS2 only, the slot clock jumping 3 slots once: TS2's records, and the skip */
    ob.first = 7, ob.skip_at = 20, ob.skip_n = 3;
    c = run_ob(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                   "\"seconds\":1,\"slots\":\"2\"}}", &now, out, sizeof out);
    st = strstr(out, "\\\"start\\\"");
    const int k2 = out_values(st ? st : out, "slot", slot, 200);
    bool ts2 = k2 > 10;
    for (int i = 0; i < k2; i++)
        ts2 &= slot[i] == 2;
    CHECK(ts2 && st && strstr(st, "\\\"first_slot\\\": 2"), "TS2 only: %d records", k2);
    CHECK(strstr(out, "\\\"skip\\\": {\\\"from_n\\\": 13, \\\"to_n\\\": 16, \\\"slots\\\": 3") &&
              strstr(out, "\\\"skips\\\": 1"), "the skip: %.3000s", out);
    CHECK(strstr(out, "\"exit\":0") && ob.closed, "the TS2 job: %.300s", out);
    rdof_bl_closed(bl, c, now);

    /* closing mid-job gives the modem back */
    ob.skip_n = 0;
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                "\"seconds\":15}}", now);
    for (int i = 0; i < 20; i++) {
        ob.now = now += 0.01;
        rdof_bl_tick(bl, now);
    }
    CHECK(ob.open, "running");
    rdof_bl_closed(bl, c, now);
    CHECK(ob.closed && !ob.open, "closing ends the outbound");
    rdof_bl_free(bl);
}


/* ── bench_tx outbound with voice in its slots ── */

/* The embedded LC of a call's voice bursts B-E from slot i on (i a VOICE_B): true with lc9. */
static bool ob_emb_lc(long i, uint8_t lc9[9])
{
    uint8_t raw[128];
    for (int f = 0; f < 4; f++) {
        if (!ob.has[i + 2 * f])
            return false;
        const uint64_t mid = rdof_middle_field(ob.burst[i + 2 * f]);
        for (int b = 0; b < 32; b++)
            raw[32 * f + b] = (uint8_t)((mid >> (47 - 8 - b)) & 1);
    }
    return rdof_embedded_lc_decode(raw, lc9);
}

static int run_ob_long(rdof_bl_t *bl, const char *req, double *now, char *out, size_t cap)
{
    const int c = ask(bl, req, *now);
    size_t n = 0;
    for (int i = 0; i < 1000 && !rdof_bl_finished(bl, c); i++) {
        *now += 0.01;
        ob.now = *now;
        rdof_bl_tick(bl, *now);
        n = drain_all(bl, c, out, cap, n);
    }
    return c;
}

/* An outbound with a voice call in each slot, against the fake duplex modem's queues: what went out in each slot */
static void test_outbound_voice(void)
{
    static char out[1 << 19];
    double now = 5000;
    memset(&ob, 0, sizeof ob);

    /* refused before anything keys */
    rdof_bl_platform_t idle_only = PLAT;
    idle_only.ob_push = NULL;
    rdof_bl_t *bl = rdof_bl_new(&idle_only);
    int c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                    "\"seconds\":3,\"voice\":[{\"slot\":1}]}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "idle bursts only"), "no ob_push: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
    bl = rdof_bl_new(&PLAT);
    static const struct {
        const char *voice, *why;
    } REFUSE[] = {
        {"[{\"slot\":3}]", "slot 1 or 2"},
        {"[]", "a list of 1-8 calls"},
        {"{\"slot\":1}", "a list of 1-8 calls"},
        {"[{\"slot\":1,\"superframes\":10}]", "past --seconds"},
        {"[{\"slot\":2,\"late\":2,\"headers\":2}]", "a late entry has no headers"},
        {"[{\"slot\":1},{\"slot\":2},{\"slot\":1,\"start_s\":0.5}]", "calls 1 and 3 overlap on slot 1"},
        {"[{\"slot\":1,\"ambe_hex\":\"zz\"}]", "ambe_hex"},
    };
    for (size_t r = 0; r < sizeof REFUSE / sizeof REFUSE[0]; r++) {
        char req[400];
        snprintf(req, sizeof req, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\","
                                  "\"freq\":438.1125,\"seconds\":3,\"voice\":%s}}", REFUSE[r].voice);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, REFUSE[r].why), "%s: %s", REFUSE[r].voice, out);
        rdof_bl_closed(bl, c, now);
    }
    CHECK(!ob.open && !ob.pushes, "nothing keyed");

    /* TS1 from 0.2 s (2 headers, 2 superframes, 2 terminators: 16 bursts, to 1.16 s); TS2 a late entry from 0.8 s,
     * while TS1 talks, from voice burst C (2 superframes less 2, 1 terminator: 11 bursts, to 1.46 s): TS1 ends while
     * TS2 goes on */
    ob.first = 8;
    c = run_ob_long(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                        "\"cc\":3,\"seconds\":2,\"voice\":["
                        "{\"slot\":1,\"src\":9990301,\"dst\":91,\"start_s\":0.2,\"superframes\":2,\"headers\":2,"
                        "\"terminators\":2},"
                        "{\"slot\":2,\"src\":9990302,\"dst\":92,\"group\":false,\"start_s\":0.8,\"superframes\":2,"
                        "\"late\":2,\"terminators\":1}]}}", &now, out, sizeof out);
    CHECK(is_json_lines(out) && strstr(out, "\"exit\":0") && ob.closed && !ob.overflow, "the job: %.600s", out);
    CHECK(ob.pushes == 27, "27 bursts pushed: %d", ob.pushes);
    /* slot index i (from the first, TS1): TS1 even, TS2 odd */
    const long k1 = 7, k2 = 27; /* round(0.2 / 0.03) = 7 -> 8 (TS1: even); round(0.8 / 0.03) = 27 (TS2: odd) */
    int n1 = 0, n2 = 0, stray = 0, bad = 0;
    for (long i = 0; i < 2048; i++) {
        if (!ob.has[i])
            continue;
        int cc, dt, e;
        const bool data = rdof_sync_errors(ob.burst[i], rdof_data_sync(RDOF_BS_VOICE)) == 0;
        const bool voice = rdof_sync_errors(ob.burst[i], RDOF_BS_VOICE) == 0;
        if (i % 2 == 0 && i >= k1 + 1 && i < k1 + 1 + 32) {
            const long b = (i - k1 - 1) / 2;
            n1++;
            if (b < 2)
                bad += !(data && rdof_decode_slot_type(ob.burst[i], &cc, &dt, &e) && cc == 3 &&
                         dt == RDOF_DT_VOICE_LC_HEADER && ob.control[i] == (RDOF_SYNC_DATA | RDOF_DT_VOICE_LC_HEADER));
            else if (b < 14)
                bad += ((b - 2) % 6 == 0) != voice || ob.control[i] != ((b - 2) % 6 == 0 ? RDOF_SYNC_AUDIO : (b - 2) % 6);
            else
                bad += !(data && rdof_decode_slot_type(ob.burst[i], &cc, &dt, &e) && cc == 3 &&
                         dt == RDOF_DT_TERMINATOR_WITH_LC);
        } else if (i % 2 == 1 && i >= k2 && i < k2 + 22) {
            const long b = (i - k2) / 2;
            n2++;
            if (b < 10) { /* C D E F, then A-F */
                const int v = (int)((b + 2) % 6);
                bad += (v == 0) != voice || ob.control[i] != (v == 0 ? RDOF_SYNC_AUDIO : v);
                if (v != 0) {
                    int pi, lcss;
                    bad += !(rdof_decode_emb(ob.burst[i], &cc, &pi, &lcss, &e) && cc == 3);
                }
            } else {
                bad += !(data && rdof_decode_slot_type(ob.burst[i], &cc, &dt, &e) && dt == RDOF_DT_TERMINATOR_WITH_LC);
            }
        } else {
            stray++;
        }
    }
    CHECK(n1 == 16 && n2 == 11 && !stray && !bad, "TS1 %d of 16 at slots %ld.., TS2 %d of 11 at %ld.., %d stray, %d bad",
          n1, k1 + 1, n2, k2, stray, bad);
    CHECK(!ob.has[k2 - 2] && ob.has[k2] && ob.has[k1 + 1 + 30] && ob.has[k2 + 20] && !ob.has[k2 + 22],
          "TS2 starts mid TS1 call, TS1 ends first, idle after");
    /* the embedded LC: each call's own */
    uint8_t lc[9];
    CHECK(ob_emb_lc(k1 + 1 + 2 * 3, lc) && lc[0] == RDOF_FLCO_GROUP && lc[5] == 91 &&
              ((uint32_t)lc[6] << 16 | lc[7] << 8 | lc[8]) == 9990301, "TS1's LC: %02x .. %u", lc[0], lc[5]);
    CHECK(ob_emb_lc(k2 + 2 * 5, lc) && lc[0] == RDOF_FLCO_PRIVATE && lc[5] == 92 &&
              ((uint32_t)lc[6] << 16 | lc[7] << 8 | lc[8]) == 9990302, "TS2's LC (its second superframe's B): %02x %u",
          lc[0], lc[5]);
    /* the records: a voice burst's in its slot, each call's summary, the voice counts */
    CHECK(count(out, "\\\"kind\\\": \\\"VLC_HDR\\\"") == 2 && count(out, "\\\"kind\\\": \\\"TERM_LC\\\"") == 3 &&
              count(out, "\\\"kind\\\": \\\"VOICE_A\\\"") == 3 && count(out, "\\\"kind\\\": \\\"VOICE_C\\\"") == 4,
          "the bursts' records: %.2000s", out);
    char want[160];
    snprintf(want, sizeof want, "\\\"n\\\": %ld, \\\"slot\\\": 2, \\\"sync\\\": \\\"EMB\\\", \\\"kind\\\": \\\"VOICE_C\\\", "
                                "\\\"cc\\\": 3, \\\"call\\\": 2, \\\"src\\\": 9990302, \\\"dst\\\": 92, \\\"burst\\\": 0", k2);
    CHECK(strstr(out, want), "TS2's first record: %s", want);
    CHECK(strstr(out, "\\\"call\\\": {\\\"index\\\": 1, \\\"slot\\\": 1, \\\"src\\\": 9990301, \\\"dst\\\": 91, "
                      "\\\"group\\\": true, \\\"first_n\\\": 8, \\\"last_n\\\": 38, \\\"bursts\\\": 16, \\\"late\\\": 0, "
                      "\\\"late_entry\\\": false}") &&
              strstr(out, "\\\"late_entry\\\": true"), "the calls' records: %.3000s", out);
    CHECK(strstr(out, "\\\"voice\\\": {\\\"calls\\\": 2, \\\"ts1\\\": 16, \\\"ts2\\\": 11, \\\"late\\\": 0}"),
          "the summary: %.300s", strstr(out, "summary") ? strstr(out, "summary") : out);
    CHECK(strstr(out, "call 2 on TS2 from 9990302 to ID 92: 11 bursts from slot n=27 (0.810 s), late entry"),
          "the log: %.2000s", out);
    rdof_bl_closed(bl, c, now);

    /* from 0 s: the first slot still to be queued, not one already gone */
    ob.first = 9;
    c = run_ob_long(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
                        "\"seconds\":1,\"voice\":[{\"slot\":1,\"superframes\":1,\"headers\":0,\"terminators\":0}]}}",
                    &now, out, sizeof out);
    int first = -1, nv = 0;
    for (long i = 0; i < 2048; i++)
        if (ob.has[i]) {
            nv++;
            if (first < 0)
                first = (int)i;
        }
    CHECK(strstr(out, "\"exit\":0") && nv == 6 && first == 3 && ob.control[first] == RDOF_SYNC_AUDIO,
          "a late entry from 0 s: %d bursts from slot %d (TS1 = odd here)", nv, first);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}

/* ── over TCP ── */

/* ── bench_repeater jobs ── */

static void test_repeater(void)
{
    static char out[1 << 16];
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 3000;
    memset(&rp, 0, sizeof rp);
    /* refused: the input isn't a receiver channel, an option it can't honor, one frequency */
    int c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.6,\"tx\":438.1125}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\"") && strstr(out, "input"), "no receiver at the input: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,"
                "\"rx_offset\":120}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--rx-offset"), "an offset: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.1125,\"tx\":438.1125}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "separate RX and TX"), "one frequency: %s", out);
    rdof_bl_closed(bl, c, now);

    /* a repeater with beacons: a radio wakes it and calls through it */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,\"cc\":3,"
                "\"seconds\":3,\"json\":true,\"hang\":4,\"call_hang\":2,\"slots\":\"1,2\",\"beacon\":1.5,"
                "\"beacon_len\":0.5,\"beacon_phase\":0.2}}", now);
    size_t n = 0;
    bool heard = false;
    for (int i = 0; i < 500 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        if (rp.open && rp.polls > 2 && !heard && now > 3000.5) { /* a radio: BS_Dwn_Act, the key, a voice header */
            heard = true;
            rdof_bl_rpt_ev_t *e = &rp.ev[rp.nev++];
            *e = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_HEARD, .slot = 2, .rssi = -70};
            e->control = rdof_bj_rpt_wake_burst(3, e->burst);
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_KEY, .keyed = true};
            rdof_bj_job_t j = {.cmd = RDOF_BJ_VOICE, .cc = 3, .burst_cc = 3, .src = 9990301, .dst = 91,
                               .family = RDOF_FAMILY_MS, .superframes = 1, .calls = 1, .headers = 1,
                               .terminators = 1};
            rdof_bj_burst_t b[64];
            char note[200], done[200], err[200];
            const int nb = rdof_bj_build(&j, 0, b, 64, note, done, sizeof note, err, sizeof err);
            for (int k = 0; k < nb && rp.nev < 60; k++) {
                rp.ev[rp.nev] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_HEARD, .slot = 2, .control = b[k].control};
                memcpy(rp.ev[rp.nev++].burst, b[k].burst, 33);
            }
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_LOST, .slot = 2};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_KEY, .keyed = false};
        }
        n = drain_all(bl, c, out, sizeof out, n);
    }
    CHECK(rp.cfg.rx_hz == 438062500 && rp.cfg.tx_hz == 438112500 && rp.cfg.cc == 3 && rp.cfg.slots == 6 &&
              rp.cfg.hang_s == 0.5 && rp.cfg.call_hang_s == 2, "its setup: %u %u cc %d slots %u hang %.1f %.1f",
          rp.cfg.rx_hz, rp.cfg.tx_hz, rp.cfg.cc, rp.cfg.slots, rp.cfg.hang_s, rp.cfg.call_hang_s);
    CHECK(is_json_lines(out) && strstr(out, "\"started\"") && strstr(out, "\"exit\":0") && rp.closed && !rp.open,
          "the job: %.300s", out);
    CHECK(strstr(out, "rfg repeater RX 438.0625 TX 438.1125 MHz cc 3"), "its log: %.600s", out);
    CHECK(strstr(out, "\\\"wakeup\\\": 0, \\\"slot\\\": 2, \\\"while_down\\\": true"), "the wakeup: %.2000s", out);
    CHECK(strstr(out, "\\\"src\\\": 9990301, \\\"dst\\\": 91, \\\"flco\\\": 0"), "the header's LC: %.2000s", out);
    CHECK(strstr(out, "\\\"key\\\": true") && strstr(out, "\\\"key\\\": false") && strstr(out, "\\\"lost\\\": 2"),
          "key and lost: %.2000s", out);
    CHECK(rp.wakes >= 1 && rp.wake_control == (RDOF_SYNC_DATA | RDOF_DT_CSBK | RDOF_CONTROL_IDLE) &&
              strstr(out, "\\\"beacon\\\": 1, \\\"len_s\\\": 0.5"), "a beacon: %d wakes", rp.wakes);
    CHECK(strstr(out, "\\\"skipped\\\": \\\"keyed\\\"") || rp.wakes == 2, "the second beacon: %d wakes", rp.wakes);
    const char *sum = strstr(out, "\\\"summary\\\"");
    CHECK(sum && strstr(sum, "\\\"2\\\": {\\\"dt2\\\": 1, \\\"dt3\\\": 1, \\\"voice\\\": 6, \\\"wakeups\\\": 1}"),
          "the summary: %s", sum ? sum : "(none)");
    rdof_bl_closed(bl, c, now);
    /* closing mid-job gives the transmitter back */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,\"seconds\":30}}",
            now);
    for (int i = 0; i < 20; i++)
        rdof_bl_tick(bl, now += 0.01);
    CHECK(rp.open, "running");
    rdof_bl_closed(bl, c, now);
    CHECK(rp.closed && !rp.open, "closing ends the repeater");
    /* P25 and NXDN: refused where the platform can't (no rpt_modes), an unknown mode and a beacon refused anywhere */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,"
                "\"mode\":\"p25\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--mode p25"), "no P25 here: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,"
                "\"mode\":\"m17\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "dmr, p25, nxdn, dstar or ysf"), "an unknown mode: %s", out);
    rdof_bl_closed(bl, c, now);
    /* one frequency: D-STAR's parrot only */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.5,\"tx\":438.5,"
                "\"mode\":\"p25\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "separate RX and TX frequencies"), "P25 on one frequency: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.5,\"tx\":438.5,"
                "\"mode\":\"dstar\"}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--mode dstar"), "no D-STAR here: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,"
                "\"mode\":\"nxdn\",\"beacon\":2}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "--beacon is DMR's"), "a beacon on NXDN: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);

    /* a platform whose modem runs them (rdofradio --mmdvm): info lists them, and a P25 job reports its frames */
    rdof_bl_platform_t pm = PLAT;
    pm.rpt_modes = (1u << RDOF_MODE_P25) | (1u << RDOF_MODE_NXDN) | (1u << RDOF_MODE_DSTAR) | (1u << RDOF_MODE_YSF);
    bl = rdof_bl_new(&pm);
    memset(&rp, 0, sizeof rp);
    c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"repeater_modes\":[\"dmr\",\"p25\",\"nxdn\",\"dstar\",\"ysf\"]"), "info: %.400s",
          strstr(out, "repeater_modes"));
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,"
                "\"mode\":\"p25\",\"seconds\":1,\"json\":true}}", now);
    n = 0;
    bool sent = false;
    for (int i = 0; i < 300 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        if (rp.open && rp.polls > 2 && !sent) {
            sent = true;
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_KEY, .keyed = true};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_FRAME, .duid = 0x0, .nac = 0x293, .rssi = -1};
            for (int k = 0; k < 4; k++)
                rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_FRAME, .duid = k & 1 ? 0xA : 0x5,
                                                     .nac = 0x293, .rssi = 300};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_FRAME, .duid = 0x3, .nac = 0x293, .rssi = 300};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_KEY, .keyed = false};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_LOST};
        }
        n = drain_all(bl, c, out, sizeof out, n);
    }
    CHECK(rp.cfg.mode == RDOF_MODE_P25 && strstr(out, "\"exit\":0"), "the P25 job: mode %d %.300s", rp.cfg.mode, out);
    CHECK(strstr(out, "rfg repeater RX 438.0625 TX 438.1125 MHz P25"), "its log: %.600s", out);
    CHECK(strstr(out, "\\\"mode\\\": \\\"p25\\\"") && strstr(out, "\\\"duid\\\": \\\"ldu1\\\"") &&
              strstr(out, "\\\"nac\\\": 659"), "a frame: %.2000s", out);
    sum = strstr(out, "\\\"summary\\\"");
    CHECK(sum && strstr(sum, "\\\"ldu1\\\": 2") && strstr(sum, "\\\"ldu2\\\": 2") &&
              strstr(sum, "\\\"hdu\\\": 1") && strstr(sum, "\\\"tdu\\\": 1") && strstr(sum, "\\\"lost\\\": 1"),
          "the P25 summary: %s", sum ? sum : "(none)");
    rdof_bl_closed(bl, c, now);

    /* a D-STAR parrot on one frequency: the header's fields, each voice frame's AMBE and slow data, the EOT. The
       modem hears the input itself (rdofradio --mmdvm): no receiver channel there. */
    rdof_bl_free(bl);
    pm.rpt_own_rx = true;
    bl = rdof_bl_new(&pm);
    memset(&rp, 0, sizeof rp);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.1125,\"tx\":438.1125,"
                "\"mode\":\"dstar\",\"seconds\":1,\"json\":true}}", now);
    rdof_bl_rpt_ev_t hd = {.kind = RDOF_BL_RPT_FRAME, .duid = -1, .nac = -1, .rssi = 77,
                           .cmd = RDOF_MMDVM_DSTAR_HEADER, .frame_len = 41};
    memcpy(hd.frame, "\0\0\0DIRECT  DIRECT  CQCQCQ  N0CALL  DM32", 39);
    const uint16_t crc = dstar_crc(hd.frame, 39);
    hd.frame[39] = (uint8_t)crc, hd.frame[40] = (uint8_t)(crc >> 8);
    n = 0;
    sent = false;
    for (int i = 0; i < 300 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        if (rp.open && rp.polls > 2 && !sent) {
            sent = true;
            rp.ev[rp.nev++] = hd;
            hd.frame[30] ^= 1; /* a second header, its CRC failing */
            rp.ev[rp.nev++] = hd;
            for (int k = 0; k < 3; k++) {
                rdof_bl_rpt_ev_t f = {.kind = RDOF_BL_RPT_FRAME, .duid = -1, .nac = -1, .rssi = 70 + k,
                                      .cmd = RDOF_MMDVM_DSTAR_DATA, .frame_len = 12};
                for (int b = 0; b < 12; b++)
                    f.frame[b] = (uint8_t)(0x10 * k + b);
                rp.ev[rp.nev++] = f;
            }
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_FRAME, .duid = -1, .nac = -1, .rssi = -1,
                                                 .cmd = RDOF_MMDVM_DSTAR_EOT};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_KEY, .keyed = true};
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_KEY, .keyed = false};
        }
        n = drain_all(bl, c, out, sizeof out, n);
    }
    CHECK(rp.cfg.mode == RDOF_MODE_DSTAR && rp.cfg.rx_hz == 438112500 && rp.cfg.tx_hz == 438112500 &&
              strstr(out, "\"exit\":0"), "the D-STAR job: mode %d %.300s", rp.cfg.mode, out);
    CHECK(strstr(out, "rfg D-STAR parrot 438.1125 MHz"), "its log: %.600s", out);
#if defined(RDOF_RUST) && RDOF_RUST
    CHECK(strstr(out, "\\\"my\\\": \\\"N0CALL  \\\", \\\"sfx\\\": \\\"DM32\\\", \\\"ur\\\": \\\"CQCQCQ  \\\"") &&
              strstr(out, "\\\"crc_ok\\\": true") && strstr(out, "\\\"crc_ok\\\": false"),
          "the headers: %.2000s", out);
#endif
    CHECK(strstr(out, "\\\"ambe\\\": \\\"101112131415161718\\\", \\\"sd\\\": \\\"191a1b\\\", \\\"rssi\\\": 71") &&
              strstr(out, "\\\"eot\\\": true"), "the voice frames: %.2000s", out);
    sum = strstr(out, "\\\"summary\\\"");
    CHECK(sum && strstr(sum, "\\\"mode\\\": \\\"dstar\\\", \\\"headers\\\": 2, \\\"frames\\\": 3, \\\"eot\\\": 1"),
          "the D-STAR summary: %s", sum ? sum : "(none)");
#if defined(RDOF_RUST) && RDOF_RUST
    CHECK(sum && strstr(sum, "\\\"crc_bad\\\": 1"), "a bad CRC counted: %s", sum ? sum : "(none)");
#endif
    rdof_bl_closed(bl, c, now);
    /* a YSF parrot: each frame as hex, the summary's frame count */
    memset(&rp, 0, sizeof rp);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.1125,\"tx\":438.1125,"
                "\"mode\":\"ysf\",\"seconds\":1,\"json\":true}}", now);
    n = 0;
    sent = false;
    for (int i = 0; i < 300 && !rdof_bl_finished(bl, c); i++) {
        now += 0.01;
        rdof_bl_tick(bl, now);
        if (rp.open && rp.polls > 2 && !sent) {
            sent = true;
            for (int k = 0; k < 3; k++) {
                rdof_bl_rpt_ev_t f = {.kind = RDOF_BL_RPT_FRAME, .duid = -1, .nac = -1, .rssi = 50 + k,
                                      .cmd = RDOF_MMDVM_YSF_DATA, .frame_len = 121};
                f.frame[0] = 1;
                for (int b = 1; b < 121; b++)
                    f.frame[b] = (uint8_t)(k + b);
                rp.ev[rp.nev++] = f;
            }
            rp.ev[rp.nev++] = (rdof_bl_rpt_ev_t){.kind = RDOF_BL_RPT_LOST};
        }
        n = drain_all(bl, c, out, sizeof out, n);
    }
    CHECK(rp.cfg.mode == RDOF_MODE_YSF && rp.cfg.rx_hz == 438112500 && strstr(out, "\"exit\":0"),
          "the YSF job: mode %d %.300s", rp.cfg.mode, out);
    CHECK(strstr(out, "rfg YSF parrot 438.1125 MHz"), "its log: %.600s", out);
    CHECK(strstr(out, "\\\"mode\\\": \\\"ysf\\\", \\\"hex\\\": \\\"030405") &&
              strstr(out, "797a\\\", \\\"rssi\\\": 52"), "the YSF frames: %.3000s", out);
    sum = strstr(out, "\\\"summary\\\"");
    CHECK(sum && strstr(sum, "\\\"mode\\\": \\\"ysf\\\", \\\"frames\\\": 3, \\\"lost\\\": 1"),
          "the YSF summary: %s", sum ? sum : "(none)");
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}

static double mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int dial(int port)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
        close(fd);
        return -1;
    }
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}

/* One line from fd (without the newline). */
static bool readline(int fd, char *out, size_t cap)
{
    size_t k = 0;
    while (k + 1 < cap) {
        char ch;
        if (recv(fd, &ch, 1, 0) != 1)
            return false;
        if (ch == '\n')
            break;
        out[k++] = ch;
    }
    out[k] = 0;
    return true;
}

static void test_tcp(void)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    char err[128], line[8192];
    rdof_bnet_t *n = rdof_bnet_start(bl, "127.0.0.1", 0, mono, 0, err, sizeof err);
    CHECK(n && rdof_bnet_port(n) > 0, "the server starts: %s", n ? "" : err);
    if (!n) {
        rdof_bl_free(bl);
        return;
    }
    const int port = rdof_bnet_port(n);
    /* a session, held open, and a claim in it over another connection */
    const int s = dial(port);
    const char *req = "{\"op\":\"session\",\"label\":\"tcp\"}\n";
    send(s, req, strlen(req), 0);
    char id[16] = "";
    CHECK(readline(s, line, sizeof line) && field(line, "session", id, sizeof id), "session over TCP: %s", line);
    int c = dial(port);
    char r2[160];
    snprintf(r2, sizeof r2, "{\"op\":\"claim\",\"session\":\"%s\",\"freqs\":[438.1625]}\n", id);
    send(c, r2, strlen(r2), 0);
    CHECK(readline(c, line, sizeof line) && strstr(line, "\"claimed\":[438.162500]"), "claim over TCP: %s", line);
    char ch;
    CHECK(recv(c, &ch, 1, 0) == 0, "the server closes a finished request");
    close(c);
    /* closing the session's connection ends it */
    close(s);
    usleep(50000);
    c = dial(port);
    send(c, "{\"op\":\"status\"}\n", 16, 0);
    CHECK(readline(c, line, sizeof line) && strstr(line, "\"sessions\":[]"), "the session ended with its socket: %s",
          line);
    close(c);
    /* a capture's binary frames come through whole */
    rdof_bl_ring_init(&ring, 768000);
    float iq[2000];
    for (int k = 0; k < 2000; k++)
        iq[k] = -0.25f;
    for (int k = 0; k < 20; k++) /* pre_s takes at most half of what's kept */
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
    c = dial(port);
    const char *cap = "{\"op\":\"capture\",\"freq\":438.0625,\"seconds\":0.02,\"pre_s\":0.01}\n";
    send(c, cap, strlen(cap), 0);
    CHECK(readline(c, line, sizeof line) && strstr(line, "\"ready\""), "capture over TCP: %s", line);
    for (int k = 0; k < 20; k++)
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
    long samples = 0;
    bool good = true, done = false;
    while (readline(c, line, sizeof line)) {
        char b[32];
        if (field(line, "bytes", b, sizeof b)) {
            long nb = atol(b);
            while (nb > 0) {
                char buf[4096];
                const ssize_t k = recv(c, buf, nb < (long)sizeof buf ? (size_t)nb : sizeof buf, 0);
                if (k <= 0) {
                    good = false;
                    break;
                }
                for (ssize_t i = 0; i < k; i++)
                    good &= (int8_t)buf[i] == -32; /* char is unsigned on aarch64 Linux */
                nb -= k, samples += k / 2;
            }
        } else if (strstr(line, "\"done\"")) {
            done = true;
        }
    }
    CHECK(done && good && samples == (long)(0.03 * 768000), "%ld samples over TCP (good %d, done %d)", samples, good,
          done);
    close(c);

    /* several clients at once: three watch one channel (two bursts, one listen) and a capture runs beside them, while
     * two sessions queue for the modem; each gets all of its own */
    int w[3];
    const char *wreq[3] = {"{\"op\":\"bursts\",\"freq\":438.1125,\"seconds\":5,\"max_bursts\":5}\n",
                           "{\"op\":\"bursts\",\"freq\":438.1125,\"seconds\":5,\"max_bursts\":5}\n",
                           "{\"op\":\"listen\",\"freq\":438.1125,\"seconds\":1}\n"};
    for (int k = 0; k < 3; k++) {
        w[k] = dial(port);
        send(w[k], wreq[k], strlen(wreq[k]), 0);
    }
    for (int k = 0; k < 2; k++)
        CHECK(readline(w[k], line, sizeof line) && strstr(line, "\"ready\""), "watcher %d ready: %s", k, line);
    const int cap2 = dial(port);
    const char *creq = "{\"op\":\"capture\",\"freq\":438.0625,\"seconds\":0.01,\"pre_s\":0.005}\n";
    send(cap2, creq, strlen(creq), 0);
    int sess[2];
    char sid[2][16];
    for (int k = 0; k < 2; k++) {
        sess[k] = dial(port);
        send(sess[k], req, strlen(req), 0);
        readline(sess[k], line, sizeof line);
        field(line, "session", sid[k], sizeof sid[k]);
    }
    usleep(50000);
    for (int i = 0; i < 5; i++) {
        rdof_bl_burst_t b = {.ch = 1, .t = 1.8e9 + 0.06 * i, .dt = RDOF_BL_VOICE_SYNC, .family = 1, .cc = 1};
        rdof_bl_burst(bl, &b);
        rdof_bl_ring_put(&ring, iq, 1000, NULL);
        rdof_bl_ring_put(&ring, iq, 1000, NULL); /* 10 ms more in all than the capture asks */
    }
    for (int k = 0; k < 3; k++) {
        int got = 0;
        while (readline(w[k], line, sizeof line))
            got += strstr(line, "\"burst\"") != NULL;
        CHECK(got == 5, "watcher %d got %d bursts of 5", k, got);
        close(w[k]);
    }
    bool cdone = false;
    while (readline(cap2, line, sizeof line)) {
        char b[32];
        if (field(line, "bytes", b, sizeof b)) {
            char buf[20000];
            long nb = atol(b);
            while (nb > 0) {
                const ssize_t k = recv(cap2, buf, nb < (long)sizeof buf ? (size_t)nb : sizeof buf, 0);
                if (k <= 0)
                    break;
                nb -= k;
            }
        }
        cdone |= strstr(line, "\"done\"") != NULL;
    }
    CHECK(cdone, "the capture beside them finished");
    close(cap2);
    int hd[2];
    for (int k = 0; k < 2; k++) {
        char hreq[160];
        snprintf(hreq, sizeof hreq, "{\"op\":\"hold\",\"session\":\"%s\",\"wait_max\":10}\n", sid[k]);
        hd[k] = dial(port);
        send(hd[k], hreq, strlen(hreq), 0);
        usleep(30000);
    }
    CHECK(readline(hd[0], line, sizeof line) && strstr(line, "\"held\""), "the first session holds the modem: %s",
          line);
    CHECK(readline(hd[1], line, sizeof line) && strstr(line, "\"queued\""), "the second waits: %s", line);
    close(sess[0]); /* the first session ends: the modem passes on */
    CHECK(readline(hd[1], line, sizeof line) && strstr(line, "\"granted\"") && readline(hd[1], line, sizeof line) &&
              strstr(line, "\"held\""),
          "the second gets it: %s", line);
    close(hd[0]), close(hd[1]), close(sess[1]);
    rdof_bnet_stop(n);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
}

/* `rdof_benchline_tests serve PORT SECONDS`: the fake receiver behind a real port for the client
 * (tools/bench/rfgbench.py), a voice burst on CH2 every 60 ms and noise in the I/Q. */
static int serve(int port, double seconds)
{
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    char err[128];
    rdof_bnet_t *n = rdof_bnet_start(bl, "127.0.0.1", port, mono, 0, err, sizeof err);
    if (!n) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    rdof_bl_ring_init(&ring, 768000 * 3);
    printf("serving on %d\n", rdof_bnet_port(n));
    fflush(stdout);
    float iq[2 * 7680];
    const double t0 = mono();
    for (long k = 0; mono() - t0 < seconds; k++) {
        for (int i = 0; i < 2 * 7680; i++)
            iq[i] = (float)((rand() % 200) - 100) / 400.0f;
        rdof_bl_ring_put(&ring, iq, 7680, NULL);
        tx_air(bl, mono(), 1); /* a run's bursts, heard back on 438.1125 */
        if (k % 6 == 0 && !tx.open) {
            rdof_bl_burst_t b = {.ch = 1, .t = 1.8e9 + 0.01 * k, .dt = k % 36 ? RDOF_BL_VOICE : RDOF_BL_VOICE_SYNC, .n = (int8_t)(k / 6 % 6),
                                 .slot = 1, .family = 1, .cc = 1, .level_dbfs = -40};
            rdof_bl_burst(bl, &b);
        }
        usleep(10000);
    }
    rdof_bnet_stop(n);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);
    return 0;
}

/* Tick until c has something to say (at most n ticks, 20 ms apart). */
static void tick_for(rdof_bl_t *bl, int c, double *now, int n, char *out, size_t cap)
{
    out[0] = 0;
    for (int i = 0; i < n && !out[0]; i++) {
        *now += 0.02;
        rdof_bl_tick(bl, *now);
        drain(bl, c, out, cap);
    }
}

/* tune: the session's own window until it ends or releases it; others busy meanwhile; a trigger outside the window
 * tunes for itself */
static bool f_mssim(void *ctx, const char *action, const char *req, size_t len, uint32_t freq_hz, int cc,
                    rdof_bench_power_t power, double seconds, uint32_t since, char *out, size_t cap, const char **code)
{
    snprintf(out, cap, "\"%s\":true,\"freq\":%.6f", action, freq_hz / 1e6);
    return true;
}

static void test_tune(void)
{
    rdof_bl_platform_t pt = PLAT;
    pt.tune = f_tune, pt.tune_state = f_tune_state, pt.untune = f_untune, pt.mssim = f_mssim;
    rdof_bl_t *bl = rdof_bl_new(&pt);
    rdof_bl_ring_init(&ring, 768000);
    char out[65536], req[512], ida[16] = "", idb[16] = "";
    double now = 100;

    int c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"tune\":null") && strstr(out, "\"center\":438.225000"), "untuned: %s", out);
    rdof_bl_closed(bl, c, now);
    const int sa = ask(bl, "{\"op\": \"session\", \"label\": \"md9600\"}", now);
    drain(bl, sa, out, sizeof out);
    field(out, "session", ida, sizeof ida);
    const int sb = ask(bl, "{\"op\": \"session\", \"label\": \"other\"}", now);
    drain(bl, sb, out, sizeof out);
    field(out, "session", idb, sizeof idb);

    /* the requests a tune refuses at once */
    c = ask(bl, "{\"op\": \"tune\", \"center\": 145.05}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\"") && rdof_bl_finished(bl, c), "no session: %s", out);
    rdof_bl_closed(bl, c, now);
    const char *bad[] = {"\"center\": \"high\"", "\"gain\": [1]", "\"taps\": 145.05", "\"taps\": [\"x\"]",
                         "\"taps\": [1,2,3,4,5,6,7,8,9]"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", %s}", ida, bad[i]);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"bad_request\""), "%s: %s", bad[i], out);
        rdof_bl_closed(bl, c, now);
    }
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"rate\": 1e6}", ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\""), "a rate: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"taps\": [145.05, 145.1875, 145.2875, 145.3875, 145.4875]}",
             ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\"") && strstr(out, "4 taps at most") && ft.tunes == 0,
          "the platform's refusal: %s", out);
    rdof_bl_closed(bl, c, now);
    ft.busy = "busy";
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"center\": 145.05}", ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "HTTP"), "an HTTP lease holds it: %s", out);
    rdof_bl_closed(bl, c, now);
    ft.busy = NULL;

    /* a's bursts stream on a channel of the settings' window: the tune ends it */
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.1125, \"seconds\": 30}", now);
    const int bursts = c;
    drain(bl, c, out, sizeof out);

    /* a tunes: the reply once it applies, with the window and its channels */
    snprintf(req, sizeof req,
             "{\"op\": \"tune\", \"session\": \"%s\", \"center\": 144.9, \"gain\": 30, \"taps\": [145.1]}", ida);
    const int t = ask(bl, req, now);
    drain(bl, t, out, sizeof out);
    CHECK(!out[0] && ft.tunes == 1 && fabs(ft.asked.center_hz - 144.9e6) < 1 && ft.asked.gain_db == 30 &&
              ft.asked.ntaps == 1 && fabs(ft.asked.taps_hz[0] - 145.1e6) < 1 && !strcmp(ft.who, ida),
          "asked: %s, center %.0f", out, ft.asked.center_hz);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"state\":\"tuning\""), "info while it's being applied: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\"}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(!out[0], "another tune while one is applied waits for it: %s", out);
    const int t2 = c;
    tick_for(bl, t, &now, 10, out, sizeof out);
    CHECK(strstr(out, "{\"tuned\":{\"session\":\"") && strstr(out, "\"center\":144.900000") &&
              strstr(out, "\"gain\":30.0") &&
              strstr(out, "\"channels\":[{\"freq\":145.100000,\"ch\":0,\"id\":\"T1\"}]") && rdof_bl_finished(bl, t),
          "tuned: %s", out);
    rdof_bl_closed(bl, t, now);
    char o2[300];
    drain(bl, t2, o2, sizeof o2);
    CHECK(strstr(o2, "\"code\":\"busy\"") && strstr(o2, ida), "then a's tune holds: %s", o2);
    rdof_bl_closed(bl, t2, now);
    drain(bl, bursts, out, sizeof out);
    CHECK(strstr(out, "\"reason\":\"retuned\"") && rdof_bl_finished(bl, bursts), "the bursts stream ends: %s", out);
    rdof_bl_closed(bl, bursts, now);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    snprintf(req, sizeof req,
             "\"tune\":{\"session\":\"%s\",\"label\":\"md9600\",\"for\":\"session\",\"state\":\"tuned\"}", ida);
    CHECK(strstr(out, req) && strstr(out, "\"center\":144.900000") && strstr(out, "{\"freq\":145.100000,\"ch\":0"),
          "info shows the tune: %s", out);
    rdof_bl_closed(bl, c, now);

    /* b meanwhile: its own tune busy; outside the window busy; inside it a capture runs */
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"center\": \"auto\"}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "(md9600)"), "b's tune: %s", out);
    rdof_bl_closed(bl, c, now);
    const char *others[] = {"bursts\", \"freq\": 438.1125", "capture\", \"freq\": 438.1125, \"seconds\": 1",
                            "trigger\", \"freq\": 438.1125"};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        snprintf(req, sizeof req, "{\"op\": \"%s, \"session\": \"%s\"}", others[i], idb);
        c = ask(bl, req, now);
        drain(bl, c, out, sizeof out);
        CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "has tuned until it ends"), "b's %s: %s", others[i],
              out);
        rdof_bl_closed(bl, c, now);
    }
    snprintf(req, sizeof req, "{\"op\": \"capture\", \"session\": \"%s\", \"freq\": 145.1, \"seconds\": 1}", idb);
    const int cap = ask(bl, req, now);
    drain(bl, cap, out, sizeof out);
    CHECK(strstr(out, "{\"ready\":") && strstr(out, "\"center\":144.900000"), "b's capture in the window: %s", out);

    /* a tunes again (the gain back to the settings'): b's capture ends */
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"gain\": \"auto\"}", ida);
    c = ask(bl, req, now);
    tick_for(bl, c, &now, 10, out, sizeof out);
    CHECK(strstr(out, "\"tuned\"") && strstr(out, "\"center\":144.900000") && strstr(out, "\"gain\":20.0") &&
              strstr(out, "\"id\":\"T1\""),
          "a's second tune: %s", out);
    rdof_bl_closed(bl, c, now);
    drain(bl, cap, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "retuned"), "b's capture ends: %s", out);
    rdof_bl_closed(bl, cap, now);

    /* a releases its claims and hold: the tune stays; then the tune: the settings again */
    snprintf(req, sizeof req, "{\"op\": \"release\", \"session\": \"%s\", \"freqs\": [438.1125]}", ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"tune\":false") && ft.untunes == 0, "a release of a frequency: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"release\", \"session\": \"%s\", \"tune\": true}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"tune\":false") && ft.untunes == 0, "b can't release a's tune: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"release\", \"session\": \"%s\", \"tune\": true}", ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"tune\":true") && ft.untunes == 1, "a releases its tune: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": \"capture\", \"freq\": 438.1125, \"seconds\": 1}", now);
    drain(bl, c, out, sizeof out);
    CHECK(!strstr(out, "\"error\"") && !rdof_bl_finished(bl, c), "while it goes back it waits: %s", out);
    for (int i = 0; i < 5; i++)
        rdof_bl_tick(bl, now += 0.02);
    drain(bl, c, out, sizeof out);
    CHECK(!strstr(out, "\"error\""), "and runs when it's back: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_tick(bl, now += 0.02);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"tune\":null") && strstr(out, "\"center\":438.225000") && strstr(out, "\"id\":\"CH2\""),
          "the settings again: %s", out);
    rdof_bl_closed(bl, c, now);

    /* a refused tune: nobody's */
    ft.refuse = true;
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"taps\": [470]}", ida);
    c = ask(bl, req, now);
    tick_for(bl, c, &now, 10, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\"") && strstr(out, "outside the window"), "refused: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"tune\":null") && ft.untunes == 1, "nobody's after a refusal: %s", out);
    rdof_bl_closed(bl, c, now);

    /* the session's connection drops: its tune goes with it */
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"center\": 144.9}", ida);
    c = ask(bl, req, now);
    tick_for(bl, c, &now, 10, out, sizeof out);
    CHECK(strstr(out, "\"tuned\""), "tuned again: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_closed(bl, sa, now);
    CHECK(ft.untunes == 2, "the session's end untunes (%d)", ft.untunes);
    for (int i = 0; i < 5; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center), "the settings' window");
    /* a session dropping while its tune is applied: the settings once it has */
    const int sc = ask(bl, "{\"op\": \"session\", \"label\": \"brief\"}", now);
    char idc[16] = "";
    drain(bl, sc, out, sizeof out);
    field(out, "session", idc, sizeof idc);
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"center\": 144.9}", idc);
    c = ask(bl, req, now);
    rdof_bl_closed(bl, sc, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "the tune's request ends with the session: %s", out);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center) && ft.untunes == 3, "applied, then untuned (%d, %.0f)", ft.untunes, ft.center);

    /* a trigger outside the window, with a session: it tunes for itself, then the settings once it ends */
    const int tunes0 = ft.tunes, untunes0 = ft.untunes;
    c = ask(bl, "{\"op\": \"trigger\", \"freq\": 145.1, \"floor_db\": -60}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "tuning the receiver to 145.1000 MHz"), "no session: a tune all the same: %s", out);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(ft.tunes == tunes0 + 1 && ft.untunes == untunes0 + 1 && isnan(ft.center), "applied, untuned at its end (%d %d)",
          ft.tunes - tunes0, ft.untunes - untunes0);
    ft.tunes = tunes0, ft.untunes = untunes0; /* the counts below as before */
    /* bursts where no channel decodes DMR: a tune of its own too (on a board its tap decodes DMR) */
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 145.1, \"seconds\": 5}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "tuning the receiver to 145.1000 MHz"), "bursts outside: a tune: %s", out);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center), "untuned at the bursts' end");
    ft.tunes = tunes0, ft.untunes = untunes0;
    /* a transmit job past the transmitter's reach around the center (a W12's 1 MHz): a tune of its own there */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":146.52}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "tuning the receiver to 146.5200 MHz"), "a job out of TX reach: a tune: %s", out);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center), "untuned at the job's end");
    ft.tunes = tunes0, ft.untunes = untunes0;
    /* a duplex repeater job whose input no channel decodes: a tune there, as any job that hears */
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":145.1,\"tx\":438.1125}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "tuning the receiver to 145.1000 MHz"), "a repeater's input outside: a tune: %s", out);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center), "untuned at the repeater's end");
    ft.tunes = tunes0, ft.untunes = untunes0;
    /* a responder armed where no channel hears: its tune outlasts the request, until its disarm */
    c = ask(bl, "{\"op\":\"mssim\",\"action\":\"arm\",\"freq\":146.52,\"seconds\":60}", now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "tuning the receiver to 146.5200 MHz") && strstr(out, "{\"mssim\":{\"arm\":true"),
          "mssim arm: a tune, then armed: %s", out);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(fabs(ft.center - (146.52e6 - 96000)) < 1, "still tuned after the request (%.0f)", ft.center);
    c = ask(bl, "{\"op\": \"trigger\", \"freq\": 438.1125, \"floor_db\": -60}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "armed responder"), "others wait for it: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"mssim\",\"action\":\"disarm\"}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center), "the disarm untunes (%.0f)", ft.center);
    c = ask(bl, "{\"op\":\"mssim\",\"action\":\"arm\",\"freq\":146.52,\"seconds\":1}", now);
    for (int i = 0; i < 8; i++)
        rdof_bl_tick(bl, now += 0.02);
    rdof_bl_closed(bl, c, now);
    for (int i = 0; i < 70; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center), "and so does its time running out (%.0f)", ft.center);
    ft.tunes = tunes0, ft.untunes = untunes0;
    snprintf(req, sizeof req, "{\"op\": \"trigger\", \"session\": \"%s\", \"freq\": 145.1, \"tune\": false}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\"") && ft.tunes == 5, "tune false: %s (%d)", out, ft.tunes);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": \"bursts\", \"freq\": 438.1125, \"seconds\": 30}", now);
    const int busy = c;
    snprintf(req, sizeof req, "{\"op\": \"trigger\", \"session\": \"%s\", \"freq\": 145.1, \"floor_db\": -60}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "another request"), "a stream uses the window: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_closed(bl, busy, now);
    ft.restart = 3; /* the receiver comes back a few polls after the tune applies (a board's stream restarting) */
    const int tr = ask(bl, req, now);
    drain(bl, tr, out, sizeof out);
    CHECK(strstr(out, "{\"note\":\"tuning the receiver to 145.1000 MHz for this request\"}") && ft.tunes == 6 &&
              fabs(ft.asked.center_hz - (145.1e6 - 96000)) < 1 && ft.asked.ntaps == 1 && isnan(ft.asked.gain_db),
          "the trigger tunes: %s (center %.0f)", out, ft.asked.center_hz);
    tick_for(bl, tr, &now, 10, out, sizeof out);
    CHECK(strstr(out, "{\"armed\":{\"floor_db\":-60.0"), "then it's armed: %s", out);
    CHECK(ft.down == 0, "the receiver came back first (%d)", ft.down);
    ft.restart = 0;
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"for\":\"request\",\"state\":\"tuned\"") && strstr(out, "\"center\":145.004000"),
          "info: the request's tune: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\"}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "has the receiver tuned"), "even its own session's: %s",
          out);
    rdof_bl_closed(bl, c, now);
    ft.restart = 3;
    rdof_bl_closed(bl, tr, now);
    CHECK(ft.untunes == 4, "the trigger's end untunes (%d)", ft.untunes);
    for (int i = 0; i < 2; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(isnan(ft.center) && ft.down > 0, "the settings again, the receiver restarting (%d)", ft.down);
    /* a request while it restarts waits for it, then runs */
    snprintf(req, sizeof req, "{\"op\": \"trigger\", \"session\": \"%s\", \"freq\": 438.1125, \"floor_db\": -60}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(!out[0], "no answer yet: %s", out);
    tick_for(bl, c, &now, 10, out, sizeof out);
    CHECK(strstr(out, "{\"armed\":{\"floor_db\":-60.0") && ft.down == 0, "then it runs: %s (%d)", out, ft.down);
    ft.restart = 0;
    rdof_bl_closed(bl, c, now);
    rdof_bl_closed(bl, sb, now);
    rdof_bl_ring_free(&ring);
    rdof_bl_free(bl);

    /* a bench with no tune */
    bl = rdof_bl_new(&PLAT);
    const int s = ask(bl, "{\"op\": \"session\"}", now);
    drain(bl, s, out, sizeof out);
    field(out, "session", ida, sizeof ida);
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"center\": 144.9}", ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\""), "no tune here: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_closed(bl, s, now);
    rdof_bl_free(bl);
}

static const char *f_station(void *ctx, char *model, size_t cap)
{
    snprintf(model, cap, "MMDVM_HS_Hat");
    return "mmdvm";
}
static const char *f_cannot_all(void *ctx, const char *what)
{
    if (!strcmp(what, "signal_tx"))
        return "no audio path here";
    return !strcmp(what, "repeater") ? "no second transceiver" : !strcmp(what, "outbound") ? "no CACH here" : "no timed answers";
}

/* A bench with a modem in place of the SDR's transmitter: the station and what it can't do, in info and each job's
 * refusal */
/* ── two receive ports (test_dual): port 1 the fake's 4 channels, port 2 a tune's taps alone ── */

static struct {
    double center, gain2, taps2[RDOF_BL_TAPS];
    int ntaps2, ntaps1;
    rdof_bl_tune_t asked[3]; /* the last asked on each port */
    int kind[3], polls[3];   /* 1 a tune, 2 an untune, on each port */
    int tunes[3], untunes[3];
} fd;
static void d_window(void *ctx, rdof_bl_window_t *w)
{
    f_window(ctx, w);
    w->center_hz = fd.center, w->lo_hz = fd.center - 0.3e6, w->hi_hz = fd.center + 0.3e6;
    w->ports = 2, w->gain2_db = fd.gain2, w->agc2 = false, w->mode = "software";
    w->taps_known = true, w->taps_free = 4 - fd.ntaps1, w->taps2_free = RDOF_BL_TAPS - fd.ntaps2;
}
static int d_freqs(void *ctx, rdof_bl_freq_t *out, int max)
{
    int n = f_freqs(ctx, out, max);
    for (int i = 0; i < fd.ntaps2 && n < max; i++, n++) {
        out[n] = (rdof_bl_freq_t){.freq_hz = fd.taps2[i], .ch = 100 + i, .rx_port = 2,
                                  .caps = RDOF_BL_CAP_RX | RDOF_BL_CAP_DMR | RDOF_BL_CAP_IQ};
        snprintf(out[n].id, sizeof out[n].id, "P2T%d", i + 1);
    }
    return n;
}
static const char *d_tune(void *ctx, const rdof_bl_tune_t *t, const char *who, char *why, size_t cap)
{
    const int p = t->rx_port == 2 ? 2 : 1;
    fd.asked[p] = *t;
    if (p == 1 && t->keep_center && isfinite(t->center_hz) && fabs(t->center_hz - fd.center) > 1) {
        snprintf(why, cap, "port 2 is in use: the center stays at %.4f MHz", fd.center / 1e6);
        return "busy";
    }
    fd.kind[p] = 1, fd.polls[p] = 1, fd.tunes[p]++;
    return NULL;
}
static int d_tune_state(void *ctx, int rx_port, char *why, size_t cap)
{
    const int p = rx_port == 2 ? 2 : 1;
    if (fd.polls[p] > 0) {
        fd.polls[p]--;
        return 0;
    }
    const rdof_bl_tune_t *t = &fd.asked[p];
    if (fd.kind[p] == 1 && p == 2) {
        fd.ntaps2 = t->ntaps < 0 ? fd.ntaps2 : t->ntaps;
        memcpy(fd.taps2, t->taps_hz, sizeof fd.taps2);
        if (isfinite(t->gain_db))
            fd.gain2 = t->gain_db;
    } else if (fd.kind[p] == 1) {
        if (t->center_hz > 0)
            fd.center = t->center_hz;
        fd.ntaps1 = t->ntaps < 0 ? fd.ntaps1 : t->ntaps;
    } else if (fd.kind[p] == 2 && p == 2) {
        fd.ntaps2 = 0, fd.gain2 = 35;
    } else if (fd.kind[p] == 2) {
        fd.center = 438.225e6, fd.ntaps1 = 0;
    }
    fd.kind[p] = 0;
    return 1;
}
static void d_untune(void *ctx, int rx_port)
{
    const int p = rx_port == 2 ? 2 : 1;
    fd.kind[p] = 2, fd.polls[p] = 1, fd.untunes[p]++;
}

static void test_dual(void)
{
    /* one port: rx_port 2 is refused on a receive op */
    rdof_bl_t *one = rdof_bl_new(&PLAT);
    char out[65536], req[512], ida[16] = "", idb[16] = "";
    double now = 100;
    int c = ask(one, "{\"op\": \"bursts\", \"freq\": 438.1125, \"rx_port\": 2}", now);
    drain(one, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "one receive port"), "one port: %s", out);
    rdof_bl_closed(one, c, now);
    rdof_bl_free(one);

    memset(&fd, 0, sizeof fd);
    fd.center = 438.225e6, fd.gain2 = 35;
    rdof_bl_platform_t pd = PLAT;
    pd.window = d_window, pd.freqs = d_freqs, pd.tune = d_tune, pd.tune_state = d_tune_state, pd.untune = d_untune;
    rdof_bl_t *bl = rdof_bl_new(&pd);
    rdof_bl_ring_init(&ring, 768000);
    rdof_bl_ring_init(&ring2, 768000);
    float iq[2000];
    for (int i = 0; i < 2000; i++)
        iq[i] = 0.25f * (float)((i % 7) - 3) / 3;
    long clipped = 0;
    for (int k = 0; k < 4; k++)
        rdof_bl_ring_put(&ring, iq, 1000, &clipped), rdof_bl_ring_put(&ring2, iq, 1000, &clipped);

    /* info: both ports, each its gain and spare channels */
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"port_mode\":\"software\",\"ports_max\":2,\"ports\":[{\"rx_port\":1,\"gain\":20.0,\"agc\":false,\"tune\":null,"
                      "\"taps_free\":4,\"requests\":0},{\"rx_port\":2,\"gain\":35.0,\"agc\":false,\"tune\":null,"
                      "\"taps_free\":8,\"requests\":0}]") &&
              strstr(out, "\"rx_port\":true,\"rx_port_stream\":true,\"measure\":false,\"tx_port\":false}"),
          "info's ports: %s", out);
    rdof_bl_closed(bl, c, now);
    const int sa = ask(bl, "{\"op\": \"session\", \"label\": \"rx1\"}", now);
    drain(bl, sa, out, sizeof out);
    field(out, "session", ida, sizeof ida);
    const int sb = ask(bl, "{\"op\": \"session\", \"label\": \"rx2\"}", now);
    drain(bl, sb, out, sizeof out);
    field(out, "session", idb, sizeof idb);

    /* claims by (port, frequency): a on port 1 and b on port 2 at once, on the same frequency */
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [438.1125]}", ida);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"claimed\":[438.112500],\"rx_port\":1,"), "a's claim: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [438.1125], \"rx_port\": 2}", idb);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"claimed\":[438.112500],\"rx_port\":2,\"window\":{\"enabled\":true") &&
              strstr(out, "\"gain\":35.0"),
          "b's claim on port 2, at port 2's gain: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [438.1125], \"rx_port\": 2, "
             "\"wait_max\": 0.05}", ida);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(!strstr(out, "\"claimed\""), "a's claim on port 2 waits for b's: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"claim\", \"session\": \"%s\", \"freqs\": [439.5], \"rx_port\": 2}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "port 2 outside its window: %s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\": \"status\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"freq\":438.112500,\"rx_port\":1,") && strstr(out, "\"freq\":438.112500,\"rx_port\":2,"),
          "status names each claim's port: %s", out);
    rdof_bl_closed(bl, c, now);

    /* port 2's tune: taps and gain, never the center */
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"rx_port\": 2, \"center\": 438.0}", idb);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\"") && strstr(out, "shares port 1's center"), "port 2's center: %s", out);
    rdof_bl_closed(bl, c, now);

    /* a's bursts on port 1; b's on port 2 where it has no channel: a tap of its own there, port 1 untouched */
    snprintf(req, sizeof req, "{\"op\": \"bursts\", \"session\": \"%s\", \"freq\": 438.1125, \"seconds\": 30}", ida);
    const int ba = ask(bl, req, now);
    drain(bl, ba, out, sizeof out);
    CHECK(strstr(out, "{\"ready\":") && !strstr(out, "rx_port"), "a's bursts: %s", out);
    snprintf(req, sizeof req,
             "{\"op\": \"bursts\", \"session\": \"%s\", \"freq\": 438.3, \"seconds\": 30, \"rx_port\": 2}", idb);
    const int bb = ask(bl, req, now);
    drain(bl, bb, out, sizeof out);
    CHECK(strstr(out, "tuning the receiver (rx_port 2) to 438.3000 MHz") && fd.tunes[2] == 1 &&
              fd.asked[2].rx_port == 2 && isnan(fd.asked[2].center_hz) && fd.asked[2].ntaps == 1 &&
              fabs(fd.asked[2].taps_hz[0] - 438.3e6) < 1 && fd.tunes[1] == 0,
          "b's tap on port 2: %s", out);
    tick_for(bl, bb, &now, 10, out, sizeof out);
    CHECK(strstr(out, "{\"ready\":") && strstr(out, "\"rx_port\":2}"), "b's bursts start on its tap: %s", out);
    drain(bl, ba, out, sizeof out);
    CHECK(!rdof_bl_finished(bl, ba), "a's bursts on port 1 run on: %s", out);
    for (int i = 0; i < 4; i++) {
        rdof_bl_burst_t b = {.ch = i % 2 ? 100 : 1, .t = 1.8e9 + 0.06 * i, .pos48 = 2880 * i + 40, .lag48 = 40,
                             .level_dbfs = -40, .dt = 1, .slot = 1, .family = 1, .cc = 2};
        b.raw[0] = (uint8_t)i;
        rdof_bl_burst(bl, &b);
    }
    rdof_bl_tick(bl, now);
    char ob[65536];
    drain(bl, ba, out, sizeof out);
    drain(bl, bb, ob, sizeof ob);
    CHECK(strstr(out, "\"t_rel_ms\":0.000") && strstr(out, "\"t_rel_ms\":120.000") && !strstr(out, "\"t_rel_ms\":60") &&
              strstr(ob, "\"t_rel_ms\":0.000") && strstr(ob, "\"t_rel_ms\":120.000"),
          "each its own port's bursts: a %s\nb %s", out, ob);

    /* a capture on port 2: its history, at its gain */
    snprintf(req, sizeof req,
             "{\"op\": \"capture\", \"session\": \"%s\", \"freq\": 438.3, \"seconds\": 0.001, \"pre_s\": 0.001, "
             "\"rx_port\": 2}", idb);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"ready\":") && strstr(out, "\"rx_port\":2}"), "port 2's capture: %.300s", out);
    rdof_bl_closed(bl, c, now);

    /* a listen job on port 2's tap; a repeater job on port 2 refused */
    snprintf(req, sizeof req, "{\"op\":\"run\",\"session\":\"%s\",\"rx_port\":2,\"job\":{\"tool\":\"bench_tx\","
             "\"cmd\":\"listen\",\"freq\":438.3,\"seconds\":5}}", idb);
    c = ask(bl, req, now);
    rdof_bl_tick(bl, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"started\"") && strstr(out, "listening on 438.3000 MHz"), "a listen job on port 2: %.300s", out);
    rdof_bl_closed(bl, c, now);
    c = ask(bl, "{\"op\":\"run\",\"rx_port\":2,\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.3,\"tx\":438.6,"
                "\"cc\":1,\"seconds\":5}}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "rx_port 2"), "a repeater on port 2: %.300s", out);
    rdof_bl_closed(bl, c, now);

    /* a moves port 1's center while b uses port 2: busy; a's taps alone keep it, and b's stream runs on */
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"center\": 438.0}", ida);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "port 2 is in use") && fd.asked[1].keep_center,
          "a's center: %s", out);
    rdof_bl_closed(bl, c, now);
    snprintf(req, sizeof req, "{\"op\": \"tune\", \"session\": \"%s\", \"taps\": [438.4]}", ida);
    c = ask(bl, req, now);
    tick_for(bl, c, &now, 10, out, sizeof out);
    CHECK(strstr(out, "{\"tuned\":{\"session\":") && strstr(out, "\"rx_port\":1,") && !strstr(out, "P2T1"),
          "a's taps: %s", out);
    rdof_bl_closed(bl, c, now);
    drain(bl, bb, ob, sizeof ob);
    CHECK(!rdof_bl_finished(bl, bb), "b's bursts on port 2 run on through a's port 1 tune: %s", ob);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"freq\":438.300000,\"ch\":100,\"id\":\"P2T1\"") && strstr(out, "\"rx_port\":2}") &&
              strstr(out, "{\"rx_port\":2,\"gain\":35.0,\"agc\":false,\"tune\":{\"session\":null") == NULL &&
              strstr(out, "\"for\":\"request\""),
          "info: port 2's tap, and its tune the request's: %s", out);
    rdof_bl_closed(bl, c, now);

    /* b's request ends: port 2's tune goes back; port 1's stays a's */
    rdof_bl_closed(bl, bb, now);
    for (int i = 0; i < 5; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(fd.untunes[2] == 1 && fd.ntaps2 == 0 && fd.untunes[1] == 0, "port 2 untuned: %d %d", fd.untunes[2],
          fd.untunes[1]);
    rdof_bl_closed(bl, ba, now);
    rdof_bl_closed(bl, sa, now);
    for (int i = 0; i < 5; i++)
        rdof_bl_tick(bl, now += 0.02);
    CHECK(fd.untunes[1] == 1, "a's session ends: port 1 untuned");
    rdof_bl_closed(bl, sb, now);
    rdof_bl_free(bl);
    rdof_bl_ring_free(&ring);
    rdof_bl_ring_free(&ring2);
}

static void test_modem_station(void)
{
    static char out[1 << 16];
    rdof_bl_platform_t pl = PLAT;
    pl.station = f_station;
    pl.cannot = f_cannot_all;
    pl.mssim = f_mssim;
    double now = 4000;
    rdof_bl_t *bl = rdof_bl_new(&pl);
    int c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"kind\":\"mmdvm\",\"model\":\"MMDVM_HS_Hat\""), "the station: %s", out);
    CHECK(strstr(out, "\"mmdvm_tx\"") && !strstr(out, "\"sdr_tx\""), "a modem's caps: %s", out);
    CHECK(strstr(out, "\"bench_tx\":null") && strstr(out, "\"bench_repeater\":\"no second transceiver\"") &&
              strstr(out, "\"outbound\":\"no CACH here\"") && strstr(out, "\"mssim\":\"no timed answers\"") &&
              strstr(out, "\"signal_tx\":\"no audio path here\""),
          "jobs: %s", out);
    const int ss = ask(bl, "{\"op\": \"session\"}", now);
    char id[32], req[160];
    drain(bl, ss, out, sizeof out);
    field(out, "session", id, sizeof id);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125}}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "no second transceiver"), "repeater: %s", out);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,\"seconds\":1}}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "no CACH here"), "outbound: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"mssim\",\"session\":\"%s\",\"action\":\"arm\",\"freq\":438.1125}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "no timed answers"), "mssim: %s", out);
    rdof_bl_closed(bl, ss, now);
    rdof_bl_free(bl);

    /* no signal modes: the physical reason, for any mode name, and in info */
    pl.cannot = f_cannot_all;
    pl.sig_open = NULL;
    bl = rdof_bl_new(&pl);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"signal_tx\":\"no audio path here\"") && strstr(out, "\"tx\":[]"), "info's signal_tx: %s", out);
    const int s2 = ask(bl, "{\"op\": \"session\"}", now);
    drain(bl, s2, out, sizeof out);
    field(out, "session", id, sizeof id);
    snprintf(req, sizeof req, "{\"op\":\"tx\",\"session\":\"%s\",\"mode\":\"fm\",\"freq\":438.1125}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "no audio path here"), "tx: %s", out);
    rdof_bl_closed(bl, s2, now);
    rdof_bl_free(bl);

    /* a repeater job on the modem's own receiver needs no channel on its input */
    pl = PLAT;
    pl.rpt_own_rx = true;
    bl = rdof_bl_new(&pl);
    memset(&rp, 0, sizeof rp);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.6,\"tx\":438.1125,\"seconds\":0.2,\"json\":true}}", now);
    size_t n = 0;
    for (int i = 0; i < 60 && !rdof_bl_finished(bl, c); i++) {
        now += 0.02;
        rdof_bl_tick(bl, now);
        n = drain_all(bl, c, out, sizeof out, n);
    }
    CHECK(rp.closed && !strstr(out, "\"code\":\"refused\""), "the input needs no channel: %s", out);
    rdof_bl_closed(bl, c, now);
    rdof_bl_free(bl);
}

/* --dev-scale: the parser's default and limits, and the scale on each kind of transmit job's open */
static bool parse_job(const char *json, rdof_bj_job_t *j, char *e, size_t ecap)
{
    static rdof_jnode_t nodes[64];
    static char sb[1024];
    static uint8_t ambe[64];
    rdof_jdoc_t d = {.nodes = nodes, .max = 64, .buf = sb, .cap = sizeof sb};
    e[0] = 0;
    const int root = rdof_jparse(&d, json, strlen(json));
    return root >= 0 && rdof_bj_parse(&d, root, j, ambe, sizeof ambe, e, ecap);
}

static void test_dev_scale(void)
{
    static rdof_bj_job_t j;
    char e[200];
    /* none named: 1.0, on every job that transmits */
    static const char *const NONE[] = {
        "{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125}",
        "{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,\"seconds\":1}",
        "{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125}",
        "{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"dev_scale\":null}"};
    for (int k = 0; k < 4; k++)
        CHECK(parse_job(NONE[k], &j, e, sizeof e) && j.dev_scale == 1.0, "job %d: no --dev-scale is 1.0 (%g): %s", k,
              j.dev_scale, e);
    /* in range: a number, or argparse's text, the ends included */
    CHECK(parse_job("{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,\"dev_scale\":0.9}", &j, e,
                    sizeof e) &&
              j.dev_scale == 0.9, "0.9: %g %s", j.dev_scale, e);
    CHECK(parse_job("{\"tool\":\"bench_tx\",\"cmd\":\"csbk\",\"freq\":438.1125,\"dev_scale\":\"1.1\"}", &j, e,
                    sizeof e) &&
              j.dev_scale == 1.1, "\"1.1\": %g %s", j.dev_scale, e);
    CHECK(parse_job("{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,\"dev_scale\":0.5}", &j, e,
                    sizeof e) &&
              j.dev_scale == 0.5, "0.5: %g %s", j.dev_scale, e);
    CHECK(parse_job("{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,\"dev_scale\":1.5}", &j, e,
                    sizeof e) &&
              j.dev_scale == 1.5, "1.5: %g %s", j.dev_scale, e);
    /* out of range, or not a number: refused, the option named */
    static const char *const BAD[] = {"0.49", "1.51", "0", "-1", "\"x\"", "\"0.9x\"", "true", "[1]"};
    for (int k = 0; k < 8; k++) {
        char req[160];
        snprintf(req, sizeof req, "{\"tool\":\"bench_tx\",\"cmd\":\"data\",\"freq\":438.1125,\"dev_scale\":%s}",
                 BAD[k]);
        CHECK(!parse_job(req, &j, e, sizeof e) && strstr(e, "--dev-scale") && strstr(e, "0.5-1.5"),
              "dev_scale %s refused: %s", BAD[k], e);
    }
    snprintf(e, sizeof e, "x");
    CHECK(!parse_job("{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,\"dev_scale\":2}", &j, e,
                     sizeof e) &&
              strstr(e, "--dev-scale 2 is out of range"), "outbound refuses 2: %s", e);
    CHECK(!parse_job("{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,\"dev_scale\":0.1}", &j, e,
                     sizeof e) &&
              strstr(e, "--dev-scale 0.1 is out of range"), "the repeater refuses 0.1: %s", e);

    /* through the engine: refused before anything keys; the scale reaches each open, and the log says it */
    static char out[1 << 18];
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    double now = 5000;
    memset(&tx, 0, sizeof tx);
    memset(&ob, 0, sizeof ob);
    memset(&rp, 0, sizeof rp);
    int c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                    "\"dev_scale\":1.6}}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--dev-scale 1.6 is out of range") && !tx.open &&
              !tx.keyups, "1.6 refused: %s", out);
    static const struct {
        const char *job;
        double want;
    } RUN[] = {{"\"cmd\":\"voice\",\"superframes\":1,\"dev_scale\":0.9", 0.9},
               {"\"cmd\":\"csbk\",\"count\":1,\"dev_scale\":1.1", 1.1},
               {"\"cmd\":\"csbk\",\"count\":1", 1.0}};
    for (int k = 0; k < 3; k++) {
        char req[200];
        snprintf(req, sizeof req, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"freq\":438.1125,%s}}", RUN[k].job);
        tx.dev_scale = 0;
        c = ask(bl, req, now);
        size_t n = 0;
        for (int i = 0; i < 300 && !rdof_bl_finished(bl, c); i++) {
            now += 0.01;
            rdof_bl_tick(bl, now);
            tx_air(bl, now, 1);
            n = drain_all(bl, c, out, sizeof out, n);
        }
        rdof_bl_closed(bl, c, now);
        CHECK(strstr(out, "\"exit\":0") && tx.dev_scale == RUN[k].want, "job %d opened at %g, not %g: %.300s", k,
              tx.dev_scale, RUN[k].want, out);
        CHECK((RUN[k].want != 1.0) == (strstr(out, "--dev-scale") != NULL), "job %d's log: %.600s", k, out);
    }
    CHECK(strstr(out, "csbk") && !strstr(out, "deviation"), "a nominal job says nothing of it: %.400s", out);
    ob.first = 8;
    run_ob(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"outbound\",\"freq\":438.1125,"
               "\"seconds\":0.5,\"dev_scale\":1.1}}", &now, out, sizeof out);
    CHECK(ob.cfg.power.dev_scale == 1.1 && strstr(out, "--dev-scale 1.10: the DMR deviation is 1.10 of nominal "
                                                        "(+-2138 / +-713 Hz)"),
          "the outbound's setup: %g: %.600s", ob.cfg.power.dev_scale, out);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_repeater\",\"rx\":438.0625,\"tx\":438.1125,"
                "\"seconds\":0.2,\"json\":true,\"dev_scale\":0.95}}", now);
    for (int i = 0; i < 60 && !rdof_bl_finished(bl, c); i++) {
        now += 0.02;
        rdof_bl_tick(bl, now);
        drain(bl, c, out, sizeof out);
    }
    rdof_bl_closed(bl, c, now);
    CHECK(rp.closed && rp.cfg.power.dev_scale == 0.95, "the repeater's setup: %g", rp.cfg.power.dev_scale);
    rdof_bl_free(bl);

    /* a transmitter that keeps its own deviation (an MMDVM modem): refused, the reason given; info says it */
    rdof_bl_platform_t pl = PLAT;
    pl.cannot = f_cannot_all;
    bl = rdof_bl_new(&pl);
    c = ask(bl, "{\"op\": \"info\"}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"dev_scale\":false"), "info: %.300s", out + (strlen(out) > 300 ? strlen(out) - 300 : 0));
    memset(&tx, 0, sizeof tx);
    c = ask(bl, "{\"op\":\"run\",\"job\":{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"freq\":438.1125,"
                "\"dev_scale\":0.9}}", now);
    drain(bl, c, out, sizeof out);
    rdof_bl_closed(bl, c, now);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "--dev-scale: no timed answers") && !tx.open,
          "a modem: %s", out);
    rdof_bl_free(bl);
}

static void test_ring_scale(void)
{
    CHECK(rdof_bl_ring_scale(128.0) == 1.0f && rdof_bl_ring_scale(127.0) == 1.0f, "an 8-bit ADC keeps its own bits");
    CHECK(rdof_bl_ring_scale(2048.0) == 16.0f, "a 12-bit ADC's low bits");
    CHECK(rdof_bl_ring_scale(32768.0) == 16.0f, "the most");
    CHECK(rdof_bl_ring_scale(512.0) == 4.0f, "a 10-bit ADC");
    CHECK(rdof_bl_ring_scale(0) == 1.0f && rdof_bl_ring_scale(1.0) == 1.0f, "not known: 1");
    /* an RTL-SDR at scale 1: a full-scale sample doesn't clip at a twentieth of its range */
    rdof_bl_ring_t ring;
    rdof_bl_ring_init(&ring, 8192);
    ring.scale = rdof_bl_ring_scale(128.0);
    const float iq[8] = {0.05f, -0.05f, 0.5f, -0.5f, 1.0f, -1.0f, 0.0f, 0.0f};
    long clipped = 0;
    rdof_bl_ring_put(&ring, iq, 4, &clipped);
    int8_t out[8];
    uint64_t oldest, next;
    CHECK(rdof_bl_ring_read(&ring, 0, out, 4, &oldest, &next) == 4, "read back");
    CHECK(out[0] == 6 && out[1] == -6 && out[2] == 64 && out[3] == -64, "the 8-bit ADC's samples: %d %d %d %d", out[0],
          out[1], out[2], out[3]);
    CHECK(clipped == 1, "only the rail clips (%ld)", clipped);
    rdof_bl_ring_free(&ring);
}

/* A job field the gateway doesn't read is refused when it asks for something, not dropped (an offset once went out
 * at 0 Hz that way); null, false, 0 and "" ask for nothing, and the tool's own ambe, port and verbose mean nothing
 * here. */
static void test_unread_field(void)
{
    static const struct {
        const char *json, *refused; /* NULL: it parses */
    } C[] = {
        {"{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"dst\":1,\"offset_hz\":1500}", NULL},
        {"{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"dst\":1,\"frobnicate\":true}", "--frobnicate"},
        {"{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"dst\":1,\"tx_offset\":300}", "--tx-offset"},
        {"{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"dst\":1,\"a\":false,\"b\":0,\"c\":\"\",\"d\":null}", NULL},
        {"{\"tool\":\"bench_tx\",\"cmd\":\"voice\",\"dst\":1,\"ambe\":\"x.amb\",\"port\":\"/dev/x\",\"verbose\":true}",
         NULL},
        {"{\"tool\":\"bench_repeater\",\"rx\":461.0875,\"tx\":461.4625,\"offset_hz\":700}", "--offset-hz"},
    };
    for (size_t i = 0; i < sizeof C / sizeof C[0]; i++) {
        rdof_bj_job_t j;
        char e[200];
        const bool ok = parse_job(C[i].json, &j, e, sizeof e);
        if (C[i].refused)
            CHECK(!ok && strstr(e, C[i].refused), "job %zu: refused for %s, got %s", i, C[i].refused, ok ? "OK" : e);
        else
            CHECK(ok, "job %zu: %s", i, e);
    }
}

#if RDOF_FEATURE_DATA_BLOCKS
/* The ipgw op: a fake UDP socket for the engine. */
static struct {
    int opens, closes, port, sent;
    uint32_t ip;
    uint16_t dport;
    uint8_t last[2048];
    size_t len;
} fu;
static int fu_open(void *ctx, int port)
{
    fu.opens++;
    fu.port = port ? port : 47000;
    return fu.port;
}
static bool fu_send(void *ctx, uint32_t ip, uint16_t port, const uint8_t *d, size_t len)
{
    fu.sent++, fu.ip = ip, fu.dport = port, fu.len = len;
    memcpy(fu.last, d, len);
    return true;
}
static void fu_close(void *ctx) { fu.closes++; }
static uint32_t fu_peer(void *ctx, int c) { return 0xC0000205u; } /* 192.0.2.5 */

/* The platform's route of radio_net, faked: one datagram waiting at a time. */
static struct {
    int opens, closes, sent;
    bool taken;
    uint8_t in[256], out[2048];
    size_t in_len, out_len;
} fr;
static bool fr_open(void *ctx, uint32_t net, uint32_t mask, char *why, size_t cap)
{
    if (fr.taken) {
        snprintf(why, cap, "the ipgw app routes radio_net");
        return false;
    }
    fr.opens++;
    return net == 0x0C000000u && mask == 0xFF000000u;
}
static size_t fr_recv(void *ctx, uint8_t *buf, size_t cap)
{
    size_t n = fr.in_len;
    fr.in_len = 0;
    memcpy(buf, fr.in, n);
    return n;
}
static bool fr_send(void *ctx, const uint8_t *d, size_t len)
{
    fr.sent++, fr.out_len = len;
    memcpy(fr.out, d, len);
    return true;
}
static void fr_close(void *ctx) { fr.closes++; }
static bool fr_lan(void *ctx, uint32_t *net, uint32_t *mask)
{
    *net = 0xC0A80114u; /* 192.168.1.20/24 */
    *mask = 0xFFFFFF00u;
    return true;
}

#define IG_HOST 0xC0000205u
#define IG_R77 ((12u << 24) | 77u)

static void test_ipgw_op(void)
{
    memset(&tx, 0, sizeof tx);
    memset(&fu, 0, sizeof fu);
    rdof_bl_t *bl = rdof_bl_new(&PLAT);
    static char out[16384];
    char id[16] = "", req[400];
    double now = 100;
    int c = ask(bl, "{\"op\":\"ipgw\",\"action\":\"arm\",\"freq\":438.1125}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "arm needs a session"), "ipgw: arm needs a session: %s", out);
    const int s = ask(bl, "{\"op\":\"session\",\"label\":\"ipgw\"}", now);
    drain(bl, s, out, sizeof out);
    CHECK(field(out, "session", id, sizeof id), "ipgw: session: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.1125,\"cc\":2,"
                              "\"id\":9990,\"seconds\":60}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "no UDP socket"), "ipgw: no socket: %s", out);
    const rdof_bl_udp_t u = {.open = fu_open, .send = fu_send, .close = fu_close, .peer = fu_peer};
    rdof_bl_set_udp(bl, &u);
    c = ask(bl, "{\"op\":\"info\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"ipgw\":null"), "ipgw: info's jobs: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.0625}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "ipgw: not a transmit frequency: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.1125,\"cc\":2,"
                              "\"id\":9990,\"seconds\":60}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"ipgw\":{\"armed\":true,\"listen\":47000,\"id\":9990,\"freq\":438.112500,\"cc\":2,"
                      "\"to\":\"192.0.2.5\"") && fu.opens == 1,
          "ipgw: armed: %s", out);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\""), "ipgw: armed already: %s", out);
    /* the host starts a flow to radio 77, never heard: a key-up on the armed frequency, as built */
    uint8_t d[256];
    size_t m = rdof_ipgw_udp_datagram(IG_HOST, 5000, IG_R77, 4001, 1, (const uint8_t *)"ping", 4, d, sizeof d);
    rdof_bl_udp_input(bl, IG_HOST, 41000, d, m, now);
    for (int i = 0; i < 100; i++) {
        now += 0.02;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, 1); /* heard back on its own channel: not relayed again */
    }
    CHECK(tx.naired == 4 && tx.freq == 438112500 && tx.cc == 2 && tx.as_built && !tx.open &&
              (tx.aired[0][0] & 0x0F) == RDOF_DT_DATA_HEADER && (tx.aired[3][0] & 0x0F) == RDOF_DT_RATE_12,
          "ipgw: one key-up of 4 bursts: %d aired, %u Hz, cc %d, open %d", tx.naired, tx.freq, tx.cc, tx.open);
    CHECK(tx.held == -1, "ipgw: keyed the transmitter's own way, not as a radio's bench_tx job (%d)", tx.held);
    /* the radio answers; its packet goes up from the socket to where the host sent from */
    uint8_t r[256];
    const size_t rn = rdof_ipgw_udp_datagram(IG_R77, 4001, IG_HOST, 5000, 2, (const uint8_t *)"pong", 4, r, sizeof r);
    static rdof_ipgw_dmr_t p;
    CHECK(rdof_ipgw_build_dmr(77, 9990, RDOF_SAP_IP, r, rn, 2, rdof_data_sync(RDOF_MS_VOICE), &p), "ipgw: build");
    for (int i = 0; i < p.nbursts; i++) {
        rdof_bl_burst_t b = {.t = 1.8e9 + now, .ch = 1, .cc = 2, .slot = 2, .dt = (uint8_t)(p.control[i] & 0x0F)};
        memcpy(b.raw, p.bursts[i], 33);
        rdof_bl_burst(bl, &b);
    }
    now += 0.1;
    rdof_bl_tick(bl, now);
    CHECK(fu.sent == 1 && fu.ip == IG_HOST && fu.dport == 41000 && fu.len == rn && fu.last[8] == 63 &&
              !memcmp(fu.last + 20, r + 20, rn - 20),
          "ipgw: the reply up: sent %d to %08x:%u, %zu octets", fu.sent, fu.ip, fu.dport, fu.len);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"status\"}");
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"armed\":true") && strstr(out, "\"up_packets\":1,\"down_packets\":1,\"down_inbound\":1,"
                                                       "\"routed_down\":0,\"flows\":1,\"heard\":[77]") &&
              strstr(out, "\"keyups\":1,\"failed\":0") && strstr(out, "\"rx_dup\":1"),
          "ipgw: status: %s", out);
    /* another session's disarm is refused; its own goes */
    const int s2 = ask(bl, "{\"op\":\"session\",\"label\":\"other\"}", now);
    char id2[16] = "";
    drain(bl, s2, out, sizeof out);
    field(out, "session", id2, sizeof id2);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"disarm\",\"session\":\"%s\"}", id2);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"refused\""), "ipgw: another session's disarm: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"disarm\",\"session\":\"%s\"}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"ipgw\":{\"armed\":false,") && strstr(out, "\"up_packets\":1") && fu.closes == 1,
          "ipgw: disarmed: %s", out);
    c = ask(bl, "{\"op\":\"ipgw\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"ipgw\":{\"armed\":false}}"), "ipgw: status, none: %s", out);
    /* armed again with a set port, for a short time: it disarms itself */
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.1125,\"listen\":7400,"
                              "\"to\":\"198.51.100.4:9000\",\"seconds\":2}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"listen\":7400") && strstr(out, "\"to\":\"198.51.100.4:9000\""), "ipgw: a set port: %s", out);
    now += 2.5;
    rdof_bl_tick(bl, now);
    c = ask(bl, "{\"op\":\"ipgw\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"armed\":false") && fu.closes == 2, "ipgw: its time ran out: %s", out);
    /* mode routed: the platform's route, no socket */
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.1125,\"cc\":2,"
                              "\"id\":9990,\"mode\":\"routed\"}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"unsupported\"") && strstr(out, "can't route"), "ipgw routed: no route: %s", out);
    memset(&fr, 0, sizeof fr);
    const rdof_bl_route_t rt = {.open = fr_open, .recv = fr_recv, .send = fr_send, .close = fr_close, .lan = fr_lan};
    rdof_bl_set_route(bl, &rt);
    fr.taken = true;
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"busy\"") && strstr(out, "the ipgw app routes"), "ipgw routed: taken: %s", out);
    fr.taken = false;
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.1125,\"mode\":\"routed\","
                              "\"hosts\":[\"12.5.0.0/16\"]}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"code\":\"bad_request\"") && strstr(out, "hosts"), "ipgw routed: hosts in radio_net: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"arm\",\"session\":\"%s\",\"freq\":438.1125,\"cc\":2,"
                              "\"id\":9990,\"mode\":\"routed\"}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "{\"ipgw\":{\"armed\":true,\"mode\":\"routed\",\"radio_net\":\"12.0.0.0/8\","
                      "\"hosts\":\"the board's subnet\",\"id\":9990") && fr.opens == 1,
          "ipgw routed: armed: %s", out);
    /* a LAN host sends to radio 77: keyed out */
    const int aired = tx.naired;
    fr.in_len = rdof_ipgw_udp_datagram(0xC0A80105u, 5000, IG_R77, 3335, 9, (const uint8_t *)"cal", 3, fr.in,
                                       sizeof fr.in);
    for (int i = 0; i < 100; i++) {
        now += 0.02;
        rdof_bl_tick(bl, now);
        tx_air(bl, now, 1);
    }
    CHECK(tx.naired == aired + 4 && fr.sent == 0, "ipgw routed: keyed: %d aired", tx.naired - aired);
    /* the radio answers the host: out by the route, as it is */
    const size_t rn2 = rdof_ipgw_udp_datagram(IG_R77, 3335, 0xC0A80105u, 5000, 10, (const uint8_t *)"ok", 2, r,
                                              sizeof r);
    CHECK(rdof_ipgw_build_dmr(77, 9990, RDOF_SAP_IP, r, rn2, 2, rdof_data_sync(RDOF_MS_VOICE), &p), "ipgw: build 2");
    for (int i = 0; i < p.nbursts; i++) {
        rdof_bl_burst_t b = {.t = 1.8e9 + now, .ch = 1, .cc = 2, .slot = 2, .dt = (uint8_t)(p.control[i] & 0x0F)};
        memcpy(b.raw, p.bursts[i], 33);
        rdof_bl_burst(bl, &b);
    }
    now += 0.1;
    rdof_bl_tick(bl, now);
    CHECK(fr.sent == 1 && fr.out_len == rn2 && fr.out[8] == 63 && !memcmp(fr.out + 12, r + 12, 8),
          "ipgw routed: the reply out: %d %zu", fr.sent, fr.out_len);
    c = ask(bl, "{\"op\":\"ipgw\"}", now);
    drain(bl, c, out, sizeof out);
    CHECK(strstr(out, "\"mode\":\"routed\"") && strstr(out, "\"lan\":\"192.168.1.0/24\"") &&
              strstr(out, "\"routed_down\":1") && strstr(out, "\"hosts\":\"the board's subnet\""),
          "ipgw routed: status: %s", out);
    snprintf(req, sizeof req, "{\"op\":\"ipgw\",\"action\":\"disarm\",\"session\":\"%s\"}", id);
    c = ask(bl, req, now);
    drain(bl, c, out, sizeof out);
    CHECK(fr.closes == 1 && fu.closes == 2, "ipgw routed: disarmed, the route closed");
    rdof_bl_free(bl);
}
#else
static void test_ipgw_op(void) {}
#endif

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "serve"))
        return serve(atoi(argv[2]), atof(argv[3]));
    test_ops();
    test_trigger();
    test_burst_lock();
    test_envelope();
    test_envelope_keyup(10);
    test_envelope_keyup(600);
    test_ramp(false);
    test_ramp(true);
    test_raw_capture();
    test_raw_bursts();
    test_raw_trace();
    test_raw_rx_port();
    test_raw_ready_late();
    test_chan(false);
    test_chan(true);
    test_xtal();
    test_track();
    test_filler();
    test_iq_formats();
    test_decode();
    test_udp_payload_kept();
    test_raw();
    test_late();
    test_run();
    test_offset();
#if defined(RDOF_RUST) && RDOF_RUST
    test_lead();
#endif
    test_repeater();
    test_outbound();
    test_outbound_voice();
    test_tune();
    test_dual();
    test_ipgw_op();
    test_zero_floor();
    test_ring_scale();
    test_modem_station();
    test_dev_scale();
    test_unread_field();
    test_tcp();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}

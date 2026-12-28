// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * rdofradio on a device whose rate isn't a multiple of 48 kS/s (rdofradio_resamp.c, rdof/sdr/devrate.h), in virtual
 * time against a device in memory: the resampler's flatness, images and delay each way, a long run in odd pieces,
 * a transmitter that stops taking samples, and DMR through receive and transmit with every burst on its place.
 *
 *   rdof_devrate_tests                     the tests
 *   rdof_devrate_tests --call FILE RATE    a cu8 recording of a call to talkgroup 9990, 50 kHz
 *                                          under its center, for e2e_devrate.sh
 *   rdof_devrate_tests --hear RATE         stdin (cf32 at RATE): the carrier 100 kHz under its center, its bursts
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/bits.h"
#include "rdof/mmdvm.h"
#include "rdof/layer2.h"
#include "rdof/pdu.h"
#include "rdof/sdr/devrate.h"
#include "rdof/sdr/mod.h"
#include "rdof/sdr/receiver.h"
#include "rdofradio_dev.h"

static int checks, fails;
#define CHECK(cond, ...)                                                                                           \
    do {                                                                                                           \
        checks++;                                                                                                  \
        if (!(cond)) {                                                                                             \
            fails++;                                                                                               \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                                 \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

/* ── the device in memory ─────────── */

typedef struct {
    rdofradio_dev_t d;
    void (*fill)(rdof_cf_t *x, int n, long long at); /* what it receives */
    void (*take)(const rdof_cf_t *x, int n, long long at); /* what it transmits */
    long long nrx, ntx;
    bool odd;     /* reads and writes in odd pieces, some that time out */
    bool stuck;   /* takes nothing */
    bool lose;    /* the next read says samples were lost */
    uint32_t rng;
    int closed;
} mem_t;
static mem_t M;

static uint32_t rnd(uint32_t n) { return (M.rng = M.rng * 1664525u + 1013904223u) / 7 % n; }
static int m_read(rdofradio_dev_t *d, rdof_cf_t *x, int n, long us)
{
    if (M.lose) {
        M.lose = false;
        return RDOF_DEV_OVERFLOW;
    }
    if (M.odd) {
        if (!rnd(9))
            return RDOF_DEV_TIMEOUT;
        if (!rnd(3))
            n = 1 + (int)rnd((uint32_t)n);
    }
    M.fill(x, n, M.nrx);
    M.nrx += n;
    return n;
}
static int m_write(rdofradio_dev_t *d, const rdof_cf_t *x, int n, long us)
{
    if (M.stuck || (M.odd && !rnd(9)))
        return RDOF_DEV_TIMEOUT;
    if (M.odd && !rnd(3))
        n = 1 + (int)rnd((uint32_t)n);
    M.take(x, n, M.ntx);
    M.ntx += n;
    return n;
}
static int m_hz(rdofradio_dev_t *d, double hz) { return 0; }
static double m_val(rdofradio_dev_t *d) { return 0; }
static int m_start(rdofradio_dev_t *d) { return 0; }
static void m_stop(rdofradio_dev_t *d) {}
static void m_close(rdofradio_dev_t *d) { M.closed++; }

static rdofradio_dev_t *open_mem(double dev, double rx)
{
    memset(&M, 0, sizeof M);
    M.rng = 4711;
    M.d = (rdofradio_dev_t){.name = "memory", .rate = dev, .tx_rate = dev, .iq_scale = 1, .set_rx_freq = m_hz,
                            .set_tx_freq = m_hz, .set_tx_gain = m_hz, .rx_gain = m_val, .bandwidth = m_val,
                            .start = m_start, .read = m_read, .write = m_write, .stop_tx = m_stop, .close = m_close};
    char err[200] = "";
    rdofradio_dev_t *d = rdofradio_resamp_open(&M.d, dev, rx, err, sizeof err);
    CHECK(d != NULL, "%.0f to %.0f: %s", dev, rx, err);
    if (!d)
        exit(1);
    CHECK(d->rate == rx && d->tx_rate == rx, "it says %.3f, %.3f", d->rate, d->tx_rate);
    return d;
}

/* ── tones ─────────── */

static double g_hz, g_fs; /* the tone in, whole kHz and rate / 1000 whole: its period is under 6000 samples */
static rdof_cf_t tone[6000];
static int ntone;
static void set_tone(double hz, double fs)
{
    g_hz = hz, g_fs = fs, ntone = (int)(fs / 1000);
    for (int i = 0; i < ntone; i++)
        tone[i] = (rdof_cf_t){(float)(0.5 * cos(2 * M_PI * hz * i / fs)), (float)(0.5 * sin(2 * M_PI * hz * i / fs))};
}
static void fill_tone(rdof_cf_t *x, int n, long long at)
{
    for (int i = 0; i < n; i++)
        x[i] = tone[(at + i) % ntone];
}

/* n samples of x (from index at, at fs) against the tone at hz: its level (dB), its phase (radians, 0: in time) and
 * what else there is (dB under it) */
typedef struct { double db, ph, rest; } fit_t;
static fit_t fit(const rdof_cf_t *x, int n, long long at, double hz, double fs)
{
    double re = 0, im = 0, p = 0;
    for (int i = 0; i < n; i++) {
        const double a = -2 * M_PI * fmod(hz * (double)(at + i) / fs, 1.0), c = cos(a), s = sin(a);
        re += x[i].re * c - x[i].im * s, im += x[i].re * s + x[i].im * c;
        p += (double)x[i].re * x[i].re + (double)x[i].im * x[i].im;
    }
    re /= n, im /= n, p /= n;
    const double t = re * re + im * im;
    return (fit_t){10 * log10(t / 0.25 + 1e-30), atan2(im, re), 10 * log10((p > t ? p - t : 0) / (t + 1e-30) + 1e-15)};
}

#define NOUT 48000
static rdof_cf_t out[4 * NOUT];
static long long nout;
static void take_out(const rdof_cf_t *x, int n, long long at)
{
    for (int i = 0; i < n; i++)
        if (at + i < 4 * NOUT)
            out[at + i] = x[i];
    nout = at + n;
}
static int read_n(rdofradio_dev_t *d, rdof_cf_t *x, int n)
{
    int k = 0;
    while (k < n) {
        const int r = d->read(d, x + k, n - k, 1000);
        if (r > 0)
            k += r;
        else if (r != RDOF_DEV_TIMEOUT)
            return r;
    }
    return k;
}

static void test_tones(double dev, double rx)
{
    double worst = 0, rest = -999, late = 0;
    const double edge = floor((0.4 * rx + 6250) / 1000) * 1000;
    for (int dir = 0; dir < 2; dir++)
        for (int k = -6; k <= 6; k++) {
            const double hz = k == 6 ? edge : k == -6 ? -edge : floor(edge * k / 6 / 1000) * 1000;
            rdofradio_dev_t *d = open_mem(dev, rx);
            const double fs = dir ? dev : rx; /* where it comes out */
            set_tone(hz, dir ? rx : dev);
            if (dir) {
                M.take = take_out;
                static rdof_cf_t x[NOUT];
                fill_tone(x, NOUT, 0);
                CHECK(d->write(d, x, NOUT / 2, 1000) == NOUT / 2, "written");
                CHECK(d->write(d, x + NOUT / 2, NOUT / 2, 1000) == NOUT / 2, "written");
            } else {
                M.fill = fill_tone;
                CHECK(read_n(d, out, NOUT) == NOUT, "read");
            }
            const fit_t f = fit(out + 1000, NOUT - 2000, 1000, hz, fs); /* both: NOUT out at least, less the tail */
            d->close(d);
            CHECK(M.closed == 1, "closed with it");
            if (fabs(f.db) > fabs(worst))
                worst = f.db;
            rest = fmax(rest, f.rest);
            if (hz)
                late = fmax(late, fabs(f.ph / (2 * M_PI * hz)));
        }
    printf("  %.0f <-> %.0f S/s, %d taps: within %.4f dB to +-%.0f kHz, the rest %.1f dB down, %.3f us off its time\n",
           dev, rx, rdof_devrate_taps(dev, rx), worst, edge / 1e3, -rest, late * 1e6);
    CHECK(fabs(worst) < 0.02, "flat: %.4f dB", worst);
    CHECK(rest < -70, "images: %.1f dB", rest);
    CHECK(late < 1.0 / dev / 10, "in time: %.3f us", late * 1e6);
}

/* What would alias into the window: 150 to 96 kS/s, a tone at 70 kHz (on -26) */
static void test_alias(void)
{
    rdofradio_dev_t *d = open_mem(150000, 96000);
    set_tone(70000, 150000);
    M.fill = fill_tone;
    read_n(d, out, NOUT);
    const fit_t f = fit(out + 1000, NOUT - 2000, 1000, 70000 - 96000, 96000);
    CHECK(f.db < -70, "alias %.1f dB", f.db);
    d->close(d);
}

/* Two minutes in odd pieces, both ways: every sample there, the tone still in time at the end */
static fit_t last_fit;
static rdof_cf_t tail[60000];
static void take_tail(const rdof_cf_t *x, int n, long long at)
{
    for (int i = 0; i < n; i++)
        tail[(at + i) % 60000] = x[i];
}
static void test_long(double dev, double rx)
{
    const long long want = (long long)(120 * rx);
    rdofradio_dev_t *d = open_mem(dev, rx);
    M.odd = true;
    set_tone(37000, dev);
    M.fill = fill_tone;
    static rdof_cf_t x[24000];
    long long n = 0;
    while (n < want) {
        const int k = d->read(d, x, 1 + (int)rnd(6000), 1000);
        if (k > 0) {
            n += k;
            if (n >= want)
                last_fit = fit(x, k, n - k, 37000, rx);
        }
    }
    const double lead = (double)M.nrx / dev - (double)n / rx;
    CHECK(lead >= 0 && lead < 40.0 / dev + 1.0 / rx, "read: %lld in for %lld out (%.1f us)", M.nrx, n, 1e6 * lead);
    CHECK(fabs(last_fit.db) < 0.1 && fabs(last_fit.ph) < 0.02, "read at the end: %.2f dB, phase %.3f", last_fit.db,
          last_fit.ph);
    /* and out: the same samples, the ones not taken given again */
    set_tone(37000, rx);
    M.take = take_tail;
    for (n = 0; n < want;) {
        const int k = 1 + (int)rnd(6000);
        fill_tone(x, k, n);
        const int r = d->write(d, x, k, 1000);
        if (r > 0)
            n += r;
        CHECK(r == k || r == RDOF_DEV_TIMEOUT, "all or none: %d of %d", r, k);
    }
    M.odd = false;
    fill_tone(x, 100, n);
    n += d->write(d, x, 100, 1000); /* what was left goes too */
    const double owed = (double)n / rx - (double)M.ntx / dev;
    CHECK(owed >= 0 && owed < 40.0 / rx, "written: %lld for %lld in (%.1f us)", M.ntx, n, 1e6 * owed);
    static rdof_cf_t y[50000];
    for (int i = 0; i < 50000; i++)
        y[i] = tail[(M.ntx - 50000 + i) % 60000];
    last_fit = fit(y, 50000, M.ntx - 50000, 37000, dev);
    CHECK(fabs(last_fit.db) < 0.02 && fabs(last_fit.ph) < 0.02 && last_fit.rest < -70,
          "written at the end: %.3f dB, phase %.4f, the rest %.1f dB", last_fit.db, last_fit.ph, last_fit.rest);
    d->close(d);
}

/* A transmitter that takes nothing for a while, a receiver that lost samples */
static void test_faults(void)
{
    rdofradio_dev_t *d = open_mem(600000, 576000);
    set_tone(37000, 576000);
    M.take = take_out;
    static rdof_cf_t x[9600];
    fill_tone(x, 4800, 0);
    M.stuck = true;
    CHECK(d->write(d, x, 4800, 10) == 4800 && M.ntx == 0, "the first block waits here");
    fill_tone(x, 4800, 4800);
    CHECK(d->write(d, x, 4800, 10) == RDOF_DEV_TIMEOUT, "the next isn't taken");
    M.stuck = false;
    CHECK(d->write(d, x, 4800, 10) == 4800, "then it is");
    const fit_t f = fit(out + 500, 9000, 500, 37000, 600000);
    CHECK(M.ntx > 9900 && f.rest < -70 && fabs(f.db) < 0.01, "nothing lost or sent twice: %lld, %.1f dB",
          M.ntx, f.rest);
    M.fill = fill_tone;
    M.lose = true;
    CHECK(d->read(d, x, 960, 10) == RDOF_DEV_OVERFLOW && d->read(d, x, 960, 10) == 960, "a loss is told, then samples");
    d->close(d);
    char err[200] = "";
    memset(&M, 0, sizeof M);
    M.d = (rdofradio_dev_t){.name = "memory", .rate = 300000, .tx_rate = 300000, .close = m_close};
    CHECK(!rdofradio_resamp_open(&M.d, 600000, 576000, err, sizeof err) && M.closed == 1 && strstr(err, "300000"),
          "a device at another rate than asked is refused: %s", err);
    CHECK(!rdofradio_resamp_open(NULL, 600000, 576000, err, sizeof err), "none");
}

/* ── DMR ─────────── */

#define CENTER 438600000.0
static double CH_HZ = 438500000.0;
#define NBURST 40 /* a call: two headers, 36 voice bursts, a terminator; and one more */
static uint8_t call[2][NBURST][RDOF_BURST_BYTES];

static int make_call(uint32_t src, uint32_t dst, int nvoice, uint8_t (*b)[RDOF_BURST_BYTES])
{
    uint8_t lc9[9], raw[128];
    rdof_group_lc(src, dst, true, 0, lc9);
    rdof_embedded_lc_encode(lc9, raw);
    int n = 0;
    for (; n < 2; n++)
        rdof_lc_burst(lc9, RDOF_DT_VOICE_LC_HEADER, 1, rdof_data_sync(RDOF_MS_VOICE), b[n]);
    for (int i = 0; i < nvoice; i++, n++) {
        const int p = i % 6;
        rdof_silence_burst(p, 1, false, p >= 1 && p <= 4 ? raw + 32 * (p - 1) : NULL, b[n]);
        if (p == 0)
            rdof_set_field(b[n], 108, 48, RDOF_MS_VOICE);
    }
    rdof_lc_burst(lc9, RDOF_DT_TERMINATOR_WITH_LC, 1, rdof_data_sync(RDOF_MS_VOICE), b[n++]);
    return n;
}

/* Two calls at once, a slot each: burst k of slot s on the 30 ms grid, whole samples at every rate */
#define AT48(k, s) (4800 + 2880LL * (k) + 1440 * (s))
static int ncall;
static void queue_calls(rdof_mod_t *m, double fs)
{
    CHECK(!rdof_mod_init(m, (uint32_t)fs, CH_HZ - CENTER, 4.0, 0.7f, 100, 0), "a modulator at %.0f", fs);
    for (int k = 0; k < ncall; k++)
        for (int s = 0; s < 2; s++)
            CHECK(!rdof_mod_queue_burst(m, (int64_t)((double)AT48(k, s) * fs / 48000), call[s][k], NULL,
                                        RDOF_MOD_RAMPS), "queued");
}
static rdof_mod_t mod;
static void fill_mod(rdof_cf_t *x, int n, long long at) { rdof_mod_iq(&mod, x, n); }

static int heard[2], wrong, others;
static int64_t off_lo, off_hi;
static void on_burst(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    for (int s = 0; s < 2; s++)
        for (int k = 0; k < ncall; k++) {
            const int64_t off = b->position - (AT48(k, s) + 48); /* the demodulator's delay: 1 ms, mod.h */
            if (off < -200 || off > 200)
                continue;
            heard[s]++;
            off_lo = off < off_lo ? off : off_lo, off_hi = off > off_hi ? off : off_hi;
            wrong += memcmp(b->b.burst, call[s][k], RDOF_BURST_BYTES) != 0;
            return;
        }
    others++;
}
static void hear(rdofradio_dev_t *d, double rx, double seconds, const char *what)
{
    static rdof_sdr_rx_t r;
    const rdof_sdr_rx_config_t rc = {rx, CENTER, 0, 0, true, 6000, false};
    const rdof_sdr_channel_t ch = {"A", CH_HZ, 1, 1};
    CHECK(fabs(CH_HZ - CENTER) <= 0.4 * rx - 12500, "the carrier in the window");
    CHECK(!rdof_sdr_rx_init(&r, &rc, &ch, 1, NULL, 0), "a receiver at %.0f", rx);
    r.on_burst = on_burst;
    heard[0] = heard[1] = wrong = others = 0, off_lo = 999, off_hi = -999;
    static rdof_cf_t x[6000];
    const int chunk = (int)(rx / 100);
    for (long long n = 0; n < (long long)(seconds * rx); n += chunk)
        if (read_n(d, x, chunk) == chunk)
            rdof_sdr_rx_process(&r, x, chunk);
    rdof_sdr_rx_free(&r);
    printf("  %s at %.0f S/s: %d + %d of %d bursts, each %+d to %+d samples (48 kS/s) from its place\n", what, M.d.rate,
           heard[0], heard[1], ncall, (int)off_lo, (int)off_hi);
    CHECK(heard[0] == ncall && heard[1] == ncall && !wrong && !others, "%s: %d, %d heard, %d wrong, %d others", what,
          heard[0], heard[1], wrong, others);
    CHECK(off_lo >= -1 && off_hi <= 1, "%s: %d to %d samples off", what, (int)off_lo, (int)off_hi);
}

/* The transmit side: the modulator at the receiver's rate through the device layer, against the same bursts
 * modulated at the device's own rate */
static rdof_cf_t *sent;
static long long nsent, sent_cap;
static void take_sent(const rdof_cf_t *x, int n, long long at)
{
    for (int i = 0; i < n && at + i < sent_cap; i++)
        sent[at + i] = x[i];
    nsent = at + n;
}
static void fill_sent(rdof_cf_t *x, int n, long long at)
{
    for (int i = 0; i < n; i++)
        x[i] = at + i < nsent && at + i < sent_cap ? sent[at + i] : (rdof_cf_t){0, 0};
}
static void test_dmr(double dev, double rx, double off, double most_db)
{
    CH_HZ = CENTER + off;
    const double secs = (double)AT48(ncall + 2, 0) / 48000;
    rdofradio_dev_t *d = open_mem(dev, rx);
    M.odd = true;
    M.fill = fill_mod;
    queue_calls(&mod, dev);
    hear(d, rx, secs, "receive");
    rdof_mod_free(&mod);
    d->close(d);

    d = open_mem(dev, rx);
    sent_cap = (long long)(secs * dev) + 100, nsent = 0;
    sent = calloc((size_t)sent_cap, sizeof *sent);
    M.take = take_sent;
    queue_calls(&mod, rx);
    static rdof_cf_t x[6000];
    const int chunk = (int)(rx / 100);
    for (long long n = 0; n < (long long)(secs * rx); n += chunk) {
        rdof_mod_iq(&mod, x, chunk);
        CHECK(d->write(d, x, chunk, 1000) == chunk, "written");
    }
    rdof_mod_free(&mod);
    queue_calls(&mod, dev);
    /* a burst at a time, each free in phase (two modulators' oscillators round apart over a second). The
     * modulator steps its phase before each sample, so it's half a sample early at its own rate: 0.035 us between 576
     * and 600 kS/s, 0.14 us between 144 and 150, and the most_db for it. 1 us off its place is -38 dB. */
    double quiet = 0, worst = -999;
    double re[2 * NBURST] = {0}, im[2 * NBURST] = {0}, pa[2 * NBURST] = {0}, pb[2 * NBURST] = {0};
    rdof_cf_t w;
    for (long long i = 0; i < nsent; i++) {
        rdof_mod_iq(&mod, &w, 1);
        const int b = (int)floor(((double)i / dev - 0.1 - 0.0005) / 0.03);
        if (b >= 0 && b < 2 * ncall) {
            const rdof_cf_t a = sent[i];
            re[b] += a.re * w.re + a.im * w.im, im[b] += a.im * w.re - a.re * w.im;
            pa[b] += a.re * a.re + a.im * a.im, pb[b] += w.re * w.re + w.im * w.im;
        }
        if (i > 2000 && i < (long long)(0.09 * dev)) /* before the first burst */
            quiet = fmax(quiet, hypot(sent[i].re, sent[i].im));
    }
    rdof_mod_free(&mod);
    for (int b = 0; b < 2 * ncall; b++)
        worst = fmax(worst, 10 * log10(1 - (re[b] * re[b] + im[b] * im[b]) / (pa[b] * pb[b]) + 1e-15));
    printf("  transmit at %.0f S/s: each burst within %.1f dB of the same one modulated there\n", dev, worst);
    CHECK(worst < most_db, "transmit: %.1f dB", worst);
    CHECK(quiet == 0, "unkeyed it sends zeros (an SX1255 HAT keys its amplifier by them): %g", quiet);
    M.fill = fill_sent;
    hear(d, rx, secs, "transmit");
    d->close(d);
    free(sent);
}

/* ── for e2e_devrate.sh ─────────── */

static int write_call(const char *path, double fs)
{
    const int n = make_call(9990003, 9990, 24, call[0]);
    if (rdof_mod_init(&mod, (uint32_t)fs, -50000, 4.0, 0.7f, 100, 0))
        return 1;
    for (int k = 0; k < n; k++)
        rdof_mod_queue_burst(&mod, (int64_t)((double)(72000 + 2880LL * k) * fs / 48000), call[0][k], NULL,
                             RDOF_MOD_RAMPS);
    FILE *f = fopen(path, "wb");
    for (long i = 0; f && i < (long)(30 * fs); i++) { /* longer than the run: it loops */
        rdof_cf_t x;
        rdof_mod_iq(&mod, &x, 1);
        fputc((int)lrintf(127.5f + 100 * x.re), f), fputc((int)lrintf(127.5f + 100 * x.im), f);
    }
    rdof_mod_free(&mod);
    return !f || fclose(f);
}

static int64_t last_pos = -1;
static int nheard, off_grid;
static void on_hear(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    if (last_pos >= 0 && (b->position - last_pos + 2) % 2880 > 4)
        off_grid++;
    last_pos = b->position;
    nheard++;
}
static void on_call_json(void *ctx, const char *ch, const char *json) { printf("json %s\n", json); }
static size_t got_in;
static void fill_stdin(rdof_cf_t *x, int n, long long at)
{
    got_in = fread(x, sizeof *x, (size_t)n, stdin);
    memset(x + got_in, 0, sizeof *x * ((size_t)n - got_in));
}
static int hear_stdin(double dev, double rx)
{
    static rdof_sdr_rx_t r;
    const rdof_sdr_rx_config_t rc = {rx, CENTER, 0, 0, true, 6000, false};
    const rdof_sdr_channel_t ch = {"A", CH_HZ, 1, 1};
    const rdof_sink_t sink = {.on_json = on_call_json};
    if (rdof_sdr_rx_init(&r, &rc, &ch, 1, &sink, 0))
        return 1;
    r.on_burst = on_hear;
    rdofradio_dev_t *d = open_mem(dev, rx);
    M.fill = fill_stdin;
    static rdof_cf_t x[6000];
    const int chunk = (int)(rx / 100);
    do {
        read_n(d, x, chunk);
        rdof_sdr_rx_process(&r, x, chunk);
    } while (got_in);
    printf("heard %d bursts, %d off the 60 ms grid, in %.2f s\n", nheard, off_grid, (double)M.nrx / dev);
    d->close(d);
    rdof_sdr_rx_free(&r);
    return fails != 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--call"))
        return write_call(argv[2], atof(argv[3]));
    if (argc == 3 && !strcmp(argv[1], "--hear")) {
        const rdof_devrate_range_t one = {atof(argv[2]), atof(argv[2]), 0};
        rdof_devrate_t w;
        return rdof_devrate_list(&one, 1, 3.2e6, &w, 1) == 1 ? hear_stdin(w.dev, w.rx) : 1;
    }
    const rdof_devrate_range_t sx[6] = {{25e3, 25e3, 0}, {50e3, 50e3, 0}, {75e3, 75e3, 0}, {150e3, 150e3, 0},
                                        {300e3, 300e3, 0}, {600e3, 600e3, 0}};
    rdof_devrate_t w[64];
    CHECK(rdof_devrate_list(sx, 6, 3.2e6, w, 64) > 3 && w[0].dev == 600e3 && w[0].rx == 576e3, "%.0f, %.0f", w[0].dev,
          w[0].rx);
    CHECK(!rdof_devrate_takes(sx, 6, 2.4e6) && rdof_devrate_takes(sx, 6, 300e3), "takes");
    test_tones(600000, 576000);
    test_tones(300000, 288000);
    test_tones(150000, 144000);
    test_tones(2500000, 2400000);
    test_alias();
    test_long(600000, 576000);
    test_long(300000, 288000);
    test_faults();
    ncall = make_call(9990003, 91, 36, call[0]);
    make_call(9990004, 92, 36, call[1]);
    test_dmr(600000, 576000, -100000, -60);
    test_dmr(300000, 288000, -100000, -45);
    test_dmr(150000, 144000, -37500, -40);
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}

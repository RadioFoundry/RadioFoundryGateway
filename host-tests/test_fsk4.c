// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* 4FSK as raw dibits (sdr/src/mode_fsk4.c): a job's transmitter rendered, and its frequency at the symbol centers
 * behind each pulse shape's receive filter against the levels sent. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/jsonp.h"
#include "rdof/sdr/modes.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int fails, checks;
#define CHECK(c, ...)                                                    \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            fails++;                                                     \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                  \
            printf(__VA_ARGS__);                                         \
            printf("\n");                                                \
        }                                                                \
    } while (0)

#define FS 48000.0
#define NSYM 400

static rdof_jnode_t nodes[512];
static char sbuf[8192];
static rdof_jdoc_t doc = {nodes, 512, 0, sbuf, sizeof sbuf, 0, ""};
static const rdof_sig_mode_t *m;
static uint8_t bytes[NSYM / 4];
static int levels[NSYM];
static float hz[400000], env[400000];

static uint32_t rng = 777;
static uint32_t rnd(void)
{
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
}

/* Random dibits, packed, and the levels they stand for (01 +3, 00 +1, 10 -1, 11 -3) */
static void make_symbols(void)
{
    static const int lv[4] = {1, 3, -1, -3};
    memset(bytes, 0, sizeof bytes);
    for (int k = 0; k < NSYM; k++) {
        const unsigned b = rnd() & 3;
        bytes[k / 4] |= (uint8_t)(b << (6 - 2 * (k % 4)));
        levels[k] = lv[b];
    }
}

static char *hex_of(const uint8_t *b, int n)
{
    static char s[2 * NSYM + 1];
    for (int i = 0; i < n; i++)
        snprintf(s + 2 * i, 3, "%02x", b[i]);
    return s;
}

/* Render the whole job: samples keyed */
static long render(void *tx, double *seconds_out)
{
    const rdof_sig_src_t src = m->tx_src(tx);
    CHECK(src.freq && !src.iq, "fsk4 renders frequency");
    long n = 0;
    while (n < (long)(sizeof hz / sizeof hz[0]) - 480) {
        const int k = src.freq(src.ctx, hz + n, env + n, 480);
        n += k;
        if (k < 480)
            break;
    }
    CHECK(src.done(src.ctx), "done at the end");
    (void)seconds_out;
    return n;
}

static void *job(const char *text, double *seconds)
{
    char err[200] = "";
    const int root = rdof_jparse(&doc, text, strlen(text));
    CHECK(root >= 0, "parses: %s", text);
    void *tx = m->tx_new(&doc, root, FS, seconds, err, sizeof err);
    CHECK(tx != NULL, "tx_new %s: %s", text, err);
    return tx;
}

/* An RRC (roll-off 0.2) receive filter, unit energy a symbol, by its closed form */
static double rrc(double t)
{
    const double a = 0.2;
    if (fabs(t) < 1e-9)
        return 1 - a + 4 * a / M_PI;
    if (fabs(fabs(t) - 1 / (4 * a)) < 1e-9)
        return a / sqrt(2) * ((1 + 2 / M_PI) * sin(M_PI / (4 * a)) + (1 - 2 / M_PI) * cos(M_PI / (4 * a)));
    return (sin(M_PI * t * (1 - a)) + 4 * a * t * cos(M_PI * t * (1 + a))) / (M_PI * t * (1 - 16 * a * a * t * t));
}

/* NXDN TS 1-A 3.5's receive filter, the RRC (roll-off 0.2) times (pi f T) / sin(pi f T), unit gain at DC: its impulse
 * response at t (symbols) by the midpoint rule over its spectrum, in double */
static double nxdn_rx(double t)
{
    const double a = 0.2, f1 = (1 - a) / 2, f2 = (1 + a) / 2;
    enum { N = 6000 };
    double s = 0;
    for (int k = 0; k < N; k++) {
        const double f = (k + 0.5) * f2 / N;
        const double h = f <= f1 ? 1 : 0.5 * (1 + cos(M_PI / a * (f - f1)));
        s += sqrt(h) * (M_PI * f) / sin(M_PI * f) * cos(2 * M_PI * f * t);
    }
    return 2 * s * f2 / N;
}

/* The levels at each symbol's center behind the shape's receive filter, against those sent: the worst error (Hz) */
static double worst_error(const char *shape, double dev, long first, double sps, long n)
{
    const double unit = dev / 3;
    double worst = 0;
    for (int k = 20; k < NSYM - 20; k++) { /* clear of the ends' tails (and inside the RRC's span) */
        const long c = first + lround((k + 0.5) * sps);
        double v = 0;
        if (!strcmp(shape, "c4fm")) { /* integrate-and-dump over one symbol, by Simpson's rule */
            const int h = (int)(sps / 2);
            for (int i = -h; i <= h; i++)
                v += hz[c + i] * (abs(i) == h ? 1 : (i + h) % 2 ? 4 : 2);
            v /= 3 * 2 * h;
        } else if (!strcmp(shape, "rrc")) { /* the matched RRC, 16 symbols each side */
            const int span = (int)(16 * sps);
            for (int i = -span; i <= span; i++)
                v += hz[c + i] * rrc(i / sps) / sps;
        } else if (!strcmp(shape, "nxdn")) { /* NXDN's receive filter, 16 symbols each side */
            static double h[321];
            const int span = (int)(16 * sps);
            if (h[160] == 0)
                for (int i = -span; i <= span; i++)
                    h[i + 160] = nxdn_rx(i / sps);
            for (int i = -span; i <= span; i++)
                v += hz[c + i] * h[i + 160] / sps;
        } else {
            v = hz[c];
        }
        const double e = fabs(v - levels[k] * unit);
        worst = e > worst ? e : worst;
        CHECK(c < n, "inside");
    }
    return worst;
}

/* ── receive: the transmitter's output as I/Q (with noise) through the receiver ── */

typedef struct {
    int keyings, syncs, nsym;
    uint8_t dib[4096];           /* the first keying's dibits from its first sync */
    double cfo, dev, evm, ppm, sync_ms, t_off, levels[4];
    long rec_at;                 /* the sample when the first keying record came */
    char keying[1024];
} rxres_t;

static float iq[2 * 480];
static double gauss(void)
{
    const double u = (rnd() + 1.0) / 16777217.0, v = (rnd() + 1.0) / 16777217.0;
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

static void parse_rec(const char *s, rxres_t *o, long at)
{
    const char *p;
    if ((p = strstr(s, "{\"dibits\":"))) {
        unsigned long long k = 0;
        int n = 0;
        sscanf(strstr(p, "\"k\":") + 4, "%llu", &k);
        sscanf(strstr(p, "\"n\":") + 4, "%d", &n);
        const char *h = strstr(p, "\"hex\":\"") + 7;
        if (o->keyings == 0)
            for (int i = 0; i < n && k + (unsigned)i < 4 * sizeof o->dib; i++) {
                unsigned v;
                sscanf(h + i / 2, "%1x", &v);
                const unsigned b = (i % 2 ? v : v >> 2) & 3, j = (unsigned)k + (unsigned)i;
                o->dib[j / 4] |= (uint8_t)(b << (6 - 2 * (j % 4)));
                if ((int)j + 1 > o->nsym)
                    o->nsym = (int)j + 1;
            }
    } else if (strstr(s, "{\"sync\":")) {
        o->syncs++;
    } else if ((p = strstr(s, "{\"keying\":"))) {
        if (o->keyings++ == 0) {
            snprintf(o->keying, sizeof o->keying, "%.*s", (int)sizeof o->keying - 1, s); /* the start is enough */
            o->rec_at = at;
            const char *q;
            if ((q = strstr(s, "\"cfo_hz\":")))
                o->cfo = atof(q + 9);
            if ((q = strstr(s, "\"dev_hz\":")))
                o->dev = atof(q + 9);
            if ((q = strstr(s, "\"evm_pct\":")))
                o->evm = atof(q + 10);
            if ((q = strstr(s, "\"baud_err_ppm\":")))
                o->ppm = strncmp(q + 15, "null", 4) ? atof(q + 15) : NAN;
            if ((q = strstr(s, "\"sync_ms\":")))
                o->sync_ms = atof(q + 10);
            if ((q = strstr(s, "\"t_off\":")))
                o->t_off = atof(q + 8);
            if ((q = strstr(s, "\"levels_hz\":[")))
                sscanf(q + 13, "%lf,%lf,%lf,%lf", &o->levels[0], &o->levels[1], &o->levels[2], &o->levels[3]);
        }
    }
}

/* Render a job at tx_fs, play it at FS after pad_s of noise (and before it), through a receiver for rxreq */
static void through(const char *txjob, double tx_fs, const char *rxreq, double snr_db, rxres_t *o, long *tx_end)
{
    memset(o, 0, sizeof *o);
    char err[200] = "";
    double secs;
    int root = rdof_jparse(&doc, txjob, strlen(txjob));
    void *tx = m->tx_new(&doc, root, tx_fs, &secs, err, sizeof err);
    CHECK(tx, "tx %s: %s", txjob, err);
    if (!tx)
        return;
    const long n = render(tx, NULL);
    m->tx_free(tx);
    root = rdof_jparse(&doc, rxreq, strlen(rxreq));
    void *rx = m->rx_new(&doc, root, FS, -10 - snr_db, err, sizeof err); /* 10 dB over the noise */
    CHECK(rx, "rx %s: %s", rxreq, err);
    if (!rx)
        return;
    const long pad = 4800;
    const double a = 0.1, sd = a * pow(10, -snr_db / 20) / sqrt(2); /* -20 dBFS; noise over the 48 kHz */
    double ph = 0;
    char rec[8192];
    *tx_end = pad + n;
    for (long i0 = 0; i0 < n + 2 * pad; i0 += 480) {
        for (int j = 0; j < 480; j++) {
            const long i = i0 + j - pad;
            const double e = i >= 0 && i < n ? env[i] : 0;
            if (i >= 0 && i < n)
                ph += 2 * M_PI * hz[i] / FS;
            iq[2 * j] = (float)(a * e * cos(ph) + sd * gauss());
            iq[2 * j + 1] = (float)(a * e * sin(ph) + sd * gauss());
        }
        int nout[RDOF_SIG_STREAMS];
        m->rx_feed(rx, iq, 480, NULL, nout);
        size_t k;
        while ((k = m->rx_record(rx, rec, sizeof rec)) > 0)
            parse_rec(rec, o, i0 + 480);
    }
    char sum[512];
    CHECK(m->rx_summary(rx, sum, sizeof sum) > 0 && strstr(sum, "\"keyings\""), "summary %s", sum);
    m->rx_free(rx);
}

static int dibit_errors(const rxres_t *o, const uint8_t *b, int n)
{
    int e = 0;
    for (int k = 0; k < n; k++)
        e += k >= o->nsym || ((o->dib[k / 4] ^ b[k / 4]) >> (6 - 2 * (k % 4)) & 3) != 0;
    return e;
}

int main(void)
{
    m = rdof_sig_find(rdof_sdr_modes, "fsk4");
    CHECK(m && m->tx_new, "fsk4 is listed and transmits");
    if (!m)
        return 1;
    make_symbols();

    /* each shape: the levels at the centers behind its receive filter */
    const struct {
        const char *shape;
        double dev, tol;
    } shapes[] = {{"c4fm", 1800, 3}, {"rc", 1800, 1}, {"rrc", 1944, 6}, {"nrz", 1800, 0.5}, {"nxdn", 2400, 8}};
    for (size_t s = 0; s < sizeof shapes / sizeof shapes[0]; s++) {
        char text[2048];
        snprintf(text, sizeof text, "{\"shape\":\"%s\",\"baud\":4800,\"dev_hz\":%.0f,\"lead_s\":0.01,\"tail_s\":0.01,"
                 "\"hex\":\"%s\"}", shapes[s].shape, shapes[s].dev, hex_of(bytes, NSYM / 4));
        double secs = 0;
        void *tx = job(text, &secs);
        if (!tx)
            continue;
        const long n = render(tx, NULL);
        const long ramp = lround(0.002 * FS), lead = lround(0.01 * FS) + ramp;
        const long want = lead + (long)ceil(NSYM * 10.0) + lead;
        CHECK(n == want, "%s: %ld samples keyed, not %ld", shapes[s].shape, n, want);
        CHECK(fabs(secs - want / FS) < 1e-6, "%s: %.6f s", shapes[s].shape, secs);
        const double e = worst_error(shapes[s].shape, shapes[s].dev, lead, 10.0, n);
        CHECK(e <= shapes[s].tol, "%s: levels off by up to %.2f Hz", shapes[s].shape, e);
        printf("%s: worst level error %.2f Hz\n", shapes[s].shape, e);
        CHECK(env[0] < 0.1f && env[ramp + 5] == 1.0f && env[n - 1] < 0.1f, "%s: ramps", shapes[s].shape);
        char rep[512];
        CHECK(m->tx_report(tx, rep, sizeof rep) > 0 && strstr(rep, "\"symbols\":400"), "%s: report %s",
              shapes[s].shape, rep);
        m->tx_free(tx);
    }

    /* not a whole number of samples a symbol (2400 baud at 48000 is, 4800 at 44100 isn't): still exact */
    {
        char text[2048];
        snprintf(text, sizeof text, "{\"shape\":\"rc\",\"baud\":4800,\"hex\":\"%s\"}", hex_of(bytes, NSYM / 4));
        char err[200];
        const int root = rdof_jparse(&doc, text, strlen(text));
        double secs;
        void *tx = m->tx_new(&doc, root, 44100, &secs, err, sizeof err);
        CHECK(tx != NULL, "44100: %s", err);
        const rdof_sig_src_t src = m->tx_src(tx);
        long n = 0;
        while (src.freq(src.ctx, hz + n, env + n, 480) == 480)
            n += 480;
        /* the frequency at symbol k's center, interpolated */
        const double sps = 44100.0 / 4800, lead = lround(0.01 * 44100) + lround(0.002 * 44100);
        double worst = 0;
        for (int k = 20; k < NSYM - 20; k++) {
            const double c = lead + (k + 0.5) * sps;
            const long i = (long)c;
            const double v = hz[i] + (hz[i + 1] - hz[i]) * (c - i);
            worst = fmax(worst, fabs(v - levels[k] * 600.0));
        }
        CHECK(worst < 25, "44100: levels off by up to %.1f Hz", worst); /* linear interpolation's error */
        m->tx_free(tx);
    }

    /* the stream: symbols after the request, dev_scale_pct, offset_hz, repeat back to back and with gaps */
    {
        double secs;
        void *tx = job("{\"shape\":\"nrz\",\"symbols\":400,\"dev_scale_pct\":50,\"offset_hz\":100,"
                       "\"repeat\":3}", &secs);
        CHECK(m->tx_in_want(tx) == 100, "100 bytes wanted");
        CHECK(m->tx_in(tx, bytes, 60) == 60 && m->tx_in_want(tx) == 40, "60 in");
        CHECK(m->tx_in(tx, bytes + 60, 90) == 40 && m->tx_in_want(tx) == 0, "the rest in, no more");
        const long n = render(tx, NULL);
        const long lead = lround(0.012 * FS);
        CHECK(n == 2 * lead + 3 * 4000, "three plays in one keying: %ld", n);
        double worst = 0;
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < NSYM; k++)
                worst = fmax(worst, fabs(hz[lead + r * 4000 + k * 10 + 5] - (levels[k] * 300.0 + 100)));
        CHECK(worst < 0.5, "scaled and offset: off by %.2f Hz", worst);
        m->tx_free(tx);

        tx = job("{\"shape\":\"nrz\",\"repeat\":2,\"gap_s\":0.5,\"hex\":\"1b\"}", &secs);
        const long n2 = render(tx, NULL);
        const long burst = 2 * lead + 40, gap = 24000;
        CHECK(n2 == 2 * burst + gap, "two keyings, a gap between: %ld", n2);
        CHECK(env[burst + 10] == 0 && env[burst + gap + lead + 5] == 1.0f, "off in the gap, on after");
        /* 1b = 00 01 10 11: +1 +3 -1 -3 */
        CHECK(fabs(hz[lead + 5] - 600) < 0.5 && fabs(hz[lead + 15] - 1800) < 0.5 && fabs(hz[lead + 25] + 600) < 0.5 &&
                  fabs(hz[lead + 35] + 1800) < 0.5, "the dibits' levels: %.0f %.0f %.0f %.0f", hz[lead + 5],
              hz[lead + 15], hz[lead + 25], hz[lead + 35]);
        m->tx_free(tx);
    }

    /* the symbols not yet in at key-up: carrier off a while; ended short: zeros */
    {
        double secs;
        void *tx = job("{\"shape\":\"nrz\",\"symbols\":8}", &secs);
        const rdof_sig_src_t src = m->tx_src(tx);
        CHECK(src.freq(src.ctx, hz, env, 480) == 480 && env[479] == 0, "waits, keyed, carrier off");
        m->tx_in(tx, bytes, 1);
        m->tx_in_end(tx, true);
        long n = 480;
        while (src.freq(src.ctx, hz + n, env + n, 480) == 480)
            n += 480;
        char rep[512];
        m->tx_report(tx, rep, sizeof rep);
        CHECK(strstr(rep, "\"symbols_short\":4,") && strstr(rep, "\"wait_s\":0.010"), "report: %s", rep);
        m->tx_free(tx);
    }

    /* stream: open-ended, through a ring; dry, the idle block plays whole and an underrun is recorded */
    {
        double secs;
        void *tx = job("{\"shape\":\"nrz\",\"stream\":true,\"seconds\":2,\"ahead_s\":0.02,\"idle_hex\":\"1b\"}",
                       &secs);
        CHECK(secs > 2 && secs < 4.5, "stream: the ceiling %.1f s", secs);
        CHECK(m->tx_in_room(tx) == 24 && m->tx_in_want(tx) > 2000, "a ring of 24 bytes, room %zu",
              m->tx_in_room(tx));
        const rdof_sig_src_t src = m->tx_src(tx);
        CHECK(src.freq(src.ctx, hz, env, 480) == 480 && env[479] == 0, "waits for a full ring, carrier off");
        size_t in = 0;
        long n = 480;
        char rec[256];
        int recs = 0;
        unsigned long rk = 0;
        for (int chunk = 0; chunk < 200; chunk++) {
            if ((chunk < 3 || chunk > 6) && in < NSYM / 4) {
                in += m->tx_in(tx, bytes + in, NSYM / 4 - in);
                if (in == NSYM / 4)
                    m->tx_in_end(tx, false);
            }
            const int k = src.freq(src.ctx, hz + n, env + n, 480);
            n += k;
            size_t L;
            while ((L = m->tx_record(tx, rec, sizeof rec)) > 0) {
                recs++;
                const char *q = strstr(rec, "\"k\":");
                CHECK(strstr(rec, "{\"underrun\":{\"n\":1,") && strstr(rec, "\"fill\":\"idle\"") && q, "rec %s",
                      rec);
                if (q)
                    rk = strtoul(q + 4, NULL, 10);
            }
            if (k < 480)
                break;
        }
        CHECK(src.done(src.ctx) && recs == 1, "done, %d underrun records", recs);
        char rep[512];
        m->tx_report(tx, rep, sizeof rep);
        unsigned long idle = 0, sym = 0;
        const char *q = strstr(rep, "\"idle_symbols\":"), *q2 = strstr(rep, "\"symbols\":");
        if (q)
            idle = strtoul(q + 15, NULL, 10);
        if (q2)
            sym = strtoul(q2 + 10, NULL, 10);
        CHECK(strstr(rep, "\"underruns\":1,") && strstr(rep, "\"symbols_in\":400,") && idle && idle % 4 == 0 &&
                  sym == 400 + idle, "report %s", rep);
        /* the symbols played: the client's up to the underrun, the idle blocks, the rest */
        const long lead = lround(0.012 * FS), w0 = lround(0.01 * FS); /* 480 samples of waiting first */
        static const int idl[4] = {1, 3, -1, -3};
        int bad = 0;
        for (unsigned long j = 0; j < sym; j++) {
            const int want = j < rk ? levels[j] : j < rk + idle ? idl[(j - rk) % 4] : levels[j - idle];
            bad += fabs(hz[w0 + lead + (long)j * 10 + 5] - want * 600.0) > 0.5;
        }
        CHECK(rk > 100 && bad == 0, "underrun at %lu, %lu idle symbols, %d wrong", rk, idle, bad);
        CHECK(n == w0 + 2 * lead + (long)sym * 10, "the keying: %ld samples", n);
        m->tx_free(tx);

        /* never ended: it stops at seconds, no idle block: zeros */
        tx = job("{\"shape\":\"c4fm\",\"stream\":true,\"seconds\":0.2,\"ahead_s\":0.05}", &secs);
        const rdof_sig_src_t s2 = m->tx_src(tx);
        n = 0;
        for (int chunk = 0; chunk < 100; chunk++) {
            if (chunk < 2)
                while (m->tx_in_room(tx) > 0)
                    m->tx_in(tx, bytes, m->tx_in_room(tx) < sizeof bytes ? m->tx_in_room(tx) : sizeof bytes);
            const int k = s2.freq(s2.ctx, hz + n, env + n, 480);
            n += k;
            if (k < 480)
                break;
        }
        m->tx_report(tx, rep, sizeof rep);
        CHECK(s2.done(s2.ctx) && n <= lround(0.2 * FS) && n > lround(0.19 * FS), "stops at seconds: %ld", n);
        CHECK(strstr(rep, "\"underruns\":1,") && !strstr(rep, "\"zero_symbols\":0,"), "zeros when dry: %s", rep);
        CHECK(m->tx_record(tx, rec, sizeof rec) > 0 && strstr(rec, "\"fill\":\"zero\""), "rec %s", rec);
        m->tx_free(tx);

        /* one bit a symbol: a byte of ones is 8 symbols at +3, nothing before them */
        tx = job("{\"shape\":\"nrz\",\"bits\":1,\"stream\":true,\"seconds\":1}", &secs);
        static const uint8_t ones = 0xff;
        CHECK(m->tx_in(tx, &ones, 1) == 1, "a byte in");
        m->tx_in_end(tx, false);
        const rdof_sig_src_t s3 = m->tx_src(tx);
        n = 0;
        for (int k; n < 48000 && (k = s3.freq(s3.ctx, hz + n, env + n, 480)) > 0;)
            n += k;
        m->tx_report(tx, rep, sizeof rep);
        const long lead1 = lround(0.012 * FS);
        int off1 = 0;
        for (int j = 0; j < 8; j++)
            off1 += fabs(hz[lead1 + j * 10 + 5] - 1800.0) > 0.5;
        CHECK(strstr(rep, "\"symbols_in\":8,") && off1 == 0 && n == 2 * lead1 + 80, "bits 1: %d of 8 off, %ld samples: %s",
              off1, n, rep);
        m->tx_free(tx);
    }

    /* the peak, for a front end that sends frequency (the W12's limit is 4064 Hz): the symbols' own, the worst any
     * could reach when they come later, or clip_hz's; and what's rendered stays under it */
    {
        double secs;
        void *tx = job("{\"shape\":\"c4fm\",\"hex\":\"00000000\"}", &secs); /* +1s: 600 Hz and the step's overshoot */
        double pk = m->tx_src(tx).peak_hz;
        CHECK(pk > 600 && pk < 800, "c4fm steady +1: peak %.0f Hz", pk);
        m->tx_free(tx);
        tx = job("{\"shape\":\"c4fm\",\"symbols\":1000}", &secs);
        pk = m->tx_src(tx).peak_hz;
        CHECK(pk > 4064 && pk < 5000, "c4fm, any symbols: peak %.0f Hz", pk);
        printf("c4fm worst peak %.0f Hz\n", pk);
        m->tx_free(tx);
        char text[2048];
        snprintf(text, sizeof text, "{\"shape\":\"c4fm\",\"clip_hz\":2500,\"hex\":\"%s\"}", hex_of(bytes, NSYM / 4));
        tx = job(text, &secs);
        CHECK(m->tx_src(tx).peak_hz == 2500, "clip_hz caps the peak");
        const long n = render(tx, NULL);
        float mx = 0;
        for (long i = 0; i < n; i++)
            mx = fmaxf(mx, fabsf(hz[i]));
        char rep[512];
        m->tx_report(tx, rep, sizeof rep);
        CHECK(mx <= 2500 && strstr(rep, "\"clipped\":") && !strstr(rep, "\"clipped\":0"), "clipped at %.0f: %s", mx,
              rep);
        m->tx_free(tx);
        snprintf(text, sizeof text, "{\"shape\":\"c4fm\",\"hex\":\"%s\"}", hex_of(bytes, NSYM / 4));
        tx = job(text, &secs);
        pk = m->tx_src(tx).peak_hz;
        render(tx, NULL);
        mx = 0;
        for (long i = 0; i < 4800; i++)
            mx = fmaxf(mx, fabsf(hz[i]));
        CHECK(mx <= pk + 20 && mx > pk - 60, "these symbols' peak %.0f Hz, rendered %.0f", pk, mx);
        m->tx_free(tx);
    }

    /* refused */
    const char *bad[] = {
        "{\"shape\":\"gmsk\",\"hex\":\"00\"}", "{\"hex\":\"0\"}", "{\"hex\":\"zz\"}", "{}", "{\"symbols\":0}",
        "{\"baud\":100,\"hex\":\"00\"}", "{\"dev_hz\":9000,\"hex\":\"00\"}", "{\"repeat\":0,\"hex\":\"00\"}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char err[200] = "";
        const int root = rdof_jparse(&doc, bad[i], strlen(bad[i]));
        double secs;
        void *tx = m->tx_new(&doc, root, FS, &secs, err, sizeof err);
        CHECK(!tx && err[0], "refused: %s", bad[i]);
        m->tx_free(tx);
    }

    /* receive: the transmitter's own output, the dibits from the sync on */
    {
        static uint8_t frame[(24 + NSYM) / 4];
        static const uint8_t p25sync[6] = {0x55, 0x75, 0xf5, 0xff, 0x77, 0xff};
        memcpy(frame, p25sync, 6), memcpy(frame + 6, bytes, NSYM / 4);
        static char hexf[2 * sizeof frame + 1];
        for (size_t i = 0; i < sizeof frame; i++)
            snprintf(hexf + 2 * i, 3, "%02x", frame[i]);
        const int ns = 24 + NSYM;
        static char text[4096];
        rxres_t o;
        long end;
        const struct {
            const char *shape;
            double dev, offset, snr, lev_tol, evm_max;
        } rc[] = {{"c4fm", 1800, 300, 40, 25, 4}, {"rrc", 1944, -500, 40, 40, 5}, {"nrz", 1800, 0, 40, 25, 6},
                  {"c4fm", 1800, 0, 20, 60, 12}};
        for (size_t c = 0; c < sizeof rc / sizeof rc[0]; c++) {
            snprintf(text, sizeof text, "{\"shape\":\"%s\",\"dev_hz\":%.0f,\"offset_hz\":%.0f,\"repeat\":3,"
                     "\"hex\":\"%s\"}", rc[c].shape, rc[c].dev, rc[c].offset, hexf);
            char req[200];
            snprintf(req, sizeof req, "{\"shape\":\"%s\",\"sync\":\"5575f5ff77ff\"}", rc[c].shape);
            through(text, FS, req, rc[c].snr, &o, &end);
            const int e = dibit_errors(&o, frame, ns);
            printf("rx %s snr %.0f: errors %d/%d syncs %d cfo %.1f dev %.1f evm %.2f%% ppm %.1f sync_ms %.2f "
                   "levels %.0f %.0f %.0f %.0f\n", rc[c].shape, rc[c].snr, e, ns, o.syncs, o.cfo, o.dev, o.evm,
                   o.ppm, o.sync_ms, o.levels[0], o.levels[1], o.levels[2], o.levels[3]);
            CHECK(o.keyings == 1, "%s: one keying, %d", rc[c].shape, o.keyings);
            CHECK(e == 0, "%s: dibits from the sync on, %d errors", rc[c].shape, e);
            CHECK(o.syncs == 3, "%s: each play's sync, %d", rc[c].shape, o.syncs);
            CHECK(fabs(o.cfo - rc[c].offset) < 15, "%s: cfo %.1f", rc[c].shape, o.cfo);
            CHECK(fabs(o.dev - rc[c].dev) < rc[c].lev_tol, "%s: dev %.1f", rc[c].shape, o.dev);
            for (int i = 0; i < 4; i++)
                CHECK(fabs(o.levels[i] - (2 * i - 3) * rc[c].dev / 3) < rc[c].lev_tol, "%s: level %d %.1f",
                      rc[c].shape, i, o.levels[i]);
            CHECK(o.evm < rc[c].evm_max, "%s: evm %.2f%%", rc[c].shape, o.evm);
            CHECK(fabs(o.ppm) < 30, "%s: baud error %.1f ppm", rc[c].shape, o.ppm);
            CHECK(o.sync_ms > 5 && o.sync_ms < 20, "%s: carrier to sync %.2f ms (lead 12)", rc[c].shape, o.sync_ms);
            CHECK(o.rec_at - end < 480 + 5 * 48, "%s: the keying record %.1f ms after the carrier", rc[c].shape,
                  (o.rec_at - end) / 48.0);
        }
        /* a radio 100 ppm slow (its symbols longer) */
        snprintf(text, sizeof text, "{\"shape\":\"c4fm\",\"repeat\":4,\"hex\":\"%s\"}", hexf);
        through(text, FS * 1.0001, "{\"sync\":\"5575f5ff77ff\"}", 40, &o, &end);
        printf("rx 100 ppm: errors %d ppm %.1f\n", dibit_errors(&o, frame, ns), o.ppm);
        CHECK(fabs(o.ppm + 100) < 20, "baud error %.1f ppm, -100", o.ppm);
        CHECK(dibit_errors(&o, frame, ns) == 0, "100 ppm: no errors");
        /* NXDN-like: 2400 baud, RRC, outer 1050 Hz, a 10-symbol sync (CDF59), a short burst */
        static uint8_t nx[48];
        static const uint8_t nsync[3] = {0xcd, 0xf5, 0x90};
        memcpy(nx, nsync, 3), memcpy(nx + 3, bytes, sizeof nx - 3);
        nx[2] = (uint8_t)(0x90 | (bytes[0] & 0x0f));
        static char hexn[2 * sizeof nx + 1];
        for (size_t i = 0; i < sizeof nx; i++)
            snprintf(hexn + 2 * i, 3, "%02x", nx[i]);
        snprintf(text, sizeof text, "{\"shape\":\"rrc\",\"baud\":2400,\"dev_hz\":1050,\"lead_s\":0.002,\"hex\":\"%s\"}",
                 hexn);
        through(text, FS, "{\"shape\":\"rrc\",\"baud\":2400,\"sync\":\"cdf59\",\"sync_len\":10}", 30, &o, &end);
        const int en = dibit_errors(&o, nx, 4 * (int)sizeof nx);
        printf("rx nxdn 2400: errors %d/%d syncs %d dev %.1f evm %.2f%% sync_ms %.2f\n%s\n", en,
               4 * (int)sizeof nx, o.syncs, o.dev, o.evm, o.sync_ms, o.keying);
        CHECK(o.keyings == 1 && o.syncs >= 1 && en == 0, "nxdn: %d keyings, %d syncs, %d errors", o.keyings, o.syncs,
              en);
        CHECK(fabs(o.dev - 1050) < 30, "nxdn: dev %.1f", o.dev);
        /* NXDN 9600 frames (192 symbols, the 10-symbol sync CDF59 at each start) with data that matches the sync
         * mid-frame: near it (one symbol off, 0.91) or exactly. Neither re-anchors: the near one is too weak against
         * the frames' syncs, the exact one off the frame period when the client gives it */
        {
            enum { FR = 192, NF = 6 };
            static uint8_t fb[FR * NF / 4];
            static const int sd[10] = {3, 0, 3, 1, 3, 3, 1, 1, 2, 1};
            for (int pass = 0; pass < 2; pass++) {
                for (int k = 0; k < FR * NF; k++) {
                    const int j = k % FR;
                    int v = (int)(rnd() & 3);
                    if (j < 10)
                        v = sd[j];
                    else if (k >= FR && (j - 77 < 10 && j >= 77)) /* the copy, frames 2 on */
                        v = pass == 0 && j == 78 ? 3 : sd[j - 77];
                    fb[k / 4] = (uint8_t)((k % 4 ? fb[k / 4] : 0) | v << (6 - 2 * (k % 4)));
                }
                static char hexx[2 * sizeof fb + 1];
                for (size_t i = 0; i < sizeof fb; i++)
                    snprintf(hexx + 2 * i, 3, "%02x", fb[i]);
                snprintf(text, sizeof text, "{\"shape\":\"nxdn\",\"dev_hz\":2400,\"hex\":\"%s\"}", hexx);
                for (int fr = 0; fr < 2; fr++) {
                    char rq[160];
                    snprintf(rq, sizeof rq, "{\"shape\":\"nxdn\",\"sync\":\"cdf59\",\"sync_len\":10,\"sync_min\":0.85%s}",
                             fr ? ",\"frame\":192" : "");
                    through(text, FS, rq, 30, &o, &end);
                    const int ex = dibit_errors(&o, fb, FR * NF);
                    printf("rx nxdn copies %s, frame %d: syncs %d errors %d\n%s\n", pass ? "exact" : "near",
                           fr ? FR : 0, o.syncs, ex, o.keying);
                    if (pass == 1 && !fr) /* exact copies without the period: taken, nothing to tell them apart */
                        continue;
                    const char *sk = strstr(o.keying, "\"syncs_skipped\":");
                    CHECK(o.keyings == 1 && o.syncs == NF && ex == 0 && sk && atoi(sk + 16) >= NF - 1,
                          "nxdn copies %d, frame %d: %d syncs, %d errors", pass, fr, o.syncs, ex);
                }
            }
        }
        /* M17-like: RRC with roll-off 0.5, outer 2400 Hz, through the receiver's matched RRC of the same roll-off */
        snprintf(text, sizeof text, "{\"shape\":\"rrc\",\"rolloff\":0.5,\"dev_hz\":2400,\"repeat\":2,\"hex\":\"%s\"}",
                 hexf);
        through(text, FS, "{\"shape\":\"rrc\",\"rolloff\":0.5,\"sync\":\"5575f5ff77ff\"}", 30, &o, &end);
        const int em = dibit_errors(&o, frame, ns);
        printf("rx rrc 0.5: errors %d/%d dev %.1f evm %.2f%%\n", em, ns, o.dev, o.evm);
        CHECK(o.keyings == 1 && em == 0 && fabs(o.dev - 2400) < 40 && o.evm < 5, "rrc 0.5: %d errors, dev %.1f, evm %.2f",
              em, o.dev, o.evm);
        /* each 4FSK air interface in bench-api.md's table, its fields as given there, through the receiver's matching
         * filter: every symbol back, at its deviation */
        static const struct {
            const char *name, *tx, *rx;
            double dev;
        } air[] = {
            {"p25", "", "", 1800},
            {"dmr", "\"shape\":\"rrc\",\"dev_hz\":1944,", "\"shape\":\"rrc\",", 1944},
            {"nxdn96", "\"shape\":\"nxdn\",\"dev_hz\":2400,", "\"shape\":\"nxdn\",", 2400},
            {"nxdn48", "\"shape\":\"nxdn\",\"baud\":2400,\"dev_hz\":1050,", "\"shape\":\"nxdn\",\"baud\":2400,", 1050},
            {"nxdn96 rrc", "\"shape\":\"rrc\",\"dev_hz\":2400,", "\"shape\":\"rrc\",", 2400}, /* unshaped, as before */
            {"m17", "\"shape\":\"rrc\",\"rolloff\":0.5,\"dev_hz\":2400,", "\"shape\":\"rrc\",\"rolloff\":0.5,", 2400},
        };
        for (size_t i = 0; i < sizeof air / sizeof air[0]; i++) {
            snprintf(text, sizeof text, "{%s\"repeat\":2,\"hex\":\"%s\"}", air[i].tx, hexf);
            char rq[160];
            snprintf(rq, sizeof rq, "{%s\"sync\":\"5575f5ff77ff\"}", air[i].rx);
            through(text, FS, rq, 30, &o, &end);
            const int ea = dibit_errors(&o, frame, ns);
            printf("rx %s: errors %d/%d dev %.1f evm %.2f%%\n", air[i].name, ea, ns, o.dev, o.evm);
            CHECK(o.keyings == 1 && o.syncs >= 1 && ea == 0 && fabs(o.dev - air[i].dev) < 0.02 * air[i].dev &&
                      o.evm < 5,
                  "%s: %d keyings, %d syncs, %d errors, dev %.1f (%.0f), evm %.2f", air[i].name, o.keyings, o.syncs,
                  ea, o.dev, air[i].dev, o.evm);
        }
        /* NXDN's receive filter: its own pulse is exact behind it; the unshaped RRC isn't (intersymbol interference) */
        {
            double evm[2];
            for (int k = 0; k < 2; k++) {
                snprintf(text, sizeof text, "{\"shape\":\"%s\",\"dev_hz\":2400,\"repeat\":2,\"hex\":\"%s\"}",
                         k ? "rrc" : "nxdn", hexf);
                through(text, FS, "{\"filter\":\"nxdn\",\"sync\":\"5575f5ff77ff\"}", 60, &o, &end);
                evm[k] = o.evm;
            }
            printf("behind nxdn's filter: evm nxdn %.2f%%, rrc %.2f%%\n", evm[0], evm[1]);
            CHECK(evm[0] < 2 && evm[1] > 4 * evm[0], "nxdn filter: evm %.2f%% (nxdn), %.2f%% (rrc)", evm[0], evm[1]);
        }
        /* GMSK-like (D-STAR's): gauss, BT 0.5, one bit a symbol, +-1200 Hz; invert flips it */
        for (int inv = 0; inv < 2; inv++) {
            snprintf(text, sizeof text, "{\"shape\":\"gauss\",\"invert\":%s,\"hex\":\"%s\"}", inv ? "true" : "false",
                     hex_of(bytes, NSYM / 4));
            double secs = 0;
            void *tx = job(text, &secs);
            if (!tx)
                break;
            const long n = render(tx, NULL), lead = lround(0.012 * FS);
            CHECK(n == 2 * lead + 8 * NSYM / 4 * 10, "gauss: %ld samples", n);
            int wrong = 0;
            double run_max = 0;
            for (int k = 20; k < 2 * NSYM - 20; k++) {
                const int bit = bytes[k / 8] >> (7 - k % 8) & 1;
                const double v = hz[lead + k * 10 + 5] * (inv ? -1 : 1);
                wrong += (v > 0) != bit;
                run_max = fmax(run_max, fabs(v));
            }
            CHECK(wrong == 0 && fabs(run_max - 1200) < 5, "gauss%s: %d bits wrong, a run reaches %.1f Hz",
                  inv ? " inverted" : "", wrong, run_max);
            char rep[512];
            CHECK(m->tx_report(tx, rep, sizeof rep) > 0 && strstr(rep, "\"bits\":1") &&
                      strstr(rep, "\"symbols\":800") && strstr(rep, "\"dev_hz\":1200.0"), "gauss report %s", rep);
            m->tx_free(tx);
        }
        /* one bit a symbol after the request: 800 symbols are 100 bytes */
        {
            double secs;
            void *tx = job("{\"shape\":\"gauss\",\"symbols\":800}", &secs);
            CHECK(tx && m->tx_in_want(tx) == 100, "gauss: 100 bytes wanted");
            if (tx)
                m->tx_free(tx);
        }
        {
            char err[200];
            const char *bad = "{\"shape\":\"rrc\",\"rolloff\":1.5,\"hex\":\"00\"}";
            const int root = rdof_jparse(&doc, bad, strlen(bad));
            double secs;
            void *tx = m->tx_new(&doc, root, FS, &secs, err, sizeof err);
            CHECK(!tx && strstr(err, "rolloff"), "rolloff 1.5 refused: %s", err);
        }
        /* noise alone: nothing */
        through("{\"shape\":\"c4fm\",\"lead_s\":0,\"tail_s\":0,\"dev_scale_pct\":1,\"hex\":\"00\"}", FS,
                "{\"sync\":\"cdf59\",\"sync_len\":10}", -30, &o, &end);
        CHECK(o.keyings == 0 && o.syncs == 0, "noise: %d keyings, %d syncs", o.keyings, o.syncs);
    }

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}

// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* The p25 signal mode (rust's sigp25.rs, rdof/sigp25.h; Rust only): a control channel's C4FM demodulated back to its
 * frame syncs, a TDMA channel's superframe records, an FDMA channel keyed only for its call, the refusals, and a
 * five-carrier site through sigmulti. */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/jsonp.h"
#include "rdof/sdr/modes.h"
#include "rdof/sigmulti.h"
#include "rdof/sigp25.h"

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

#define FS 48000.0

static rdof_jnode_t nodes[512];
static char sbuf[4096];
static rdof_jdoc_t doc = {nodes, 512, 0, sbuf, sizeof sbuf, 0, ""};

static void *make(const char *json, double *secs, char *why, size_t cap)
{
    const int root = rdof_jparse(&doc, json, strlen(json));
    if (root < 0) {
        snprintf(why, cap, "the test's JSON");
        return NULL;
    }
    why[0] = 0;
    return rdof_sigp25_tx_new(&doc, root, FS, secs, why, cap);
}

/* Renders it all: samples into *iq (malloc'd), how many. */
static long render_all(rdof_sig_src_t s, float **iq, double max_s)
{
    const long most = (long)(max_s * FS);
    float *buf = malloc(sizeof(float) * 2 * (size_t)most);
    long n = 0;
    while (n < most) {
        const int want = most - n < 4096 ? (int)(most - n) : 4096;
        const int got = s.iq(s.ctx, buf + 2 * n, want);
        n += got;
        if (got < want)
            break;
    }
    *iq = buf;
    return n;
}

/* The C4FM's dibits: the discriminator averaged over each symbol, at the offset where the frame syncs are found;
 * how many frame syncs. */
static int c4fm_syncs(const float *iq, long n)
{
    const int sps = 10;
    static const unsigned long long fs = 0x5575f5ff77ffULL;
    int best = 0;
    for (int off = 0; off < sps; off++) {
        unsigned long long w = 0;
        int hits = 0;
        for (long k = off + 1; k + sps < n; k += sps) {
            double acc = 0;
            for (int j = 0; j < sps; j++) {
                const float *a = iq + 2 * (k + j - 1), *b = iq + 2 * (k + j);
                acc += atan2(b[1] * a[0] - b[0] * a[1], b[0] * a[0] + b[1] * a[1]);
            }
            const double hz = acc / sps * FS / (2 * M_PI);
            const unsigned d = hz > 1200 ? 1 : hz > 0 ? 0 : hz > -1200 ? 2 : 3;
            w = ((w << 2) | d) & 0xffffffffffffULL;
            if (w == fs)
                hits++;
        }
        if (hits > best)
            best = hits;
    }
    return best;
}

static void test_cc(void)
{
    char why[200];
    double secs = 0;
    void *tx = make("{\"chan\":\"cc\",\"freq\":461.0375,\"seconds\":1.5,\"calls\":[{\"freq\":461.05,\"tg\":100,"
                    "\"src\":1234,\"slot\":1,\"start_s\":0.2,\"s\":1},{\"freq\":461.0625,\"tg\":200,\"phase\":1,"
                    "\"start_s\":0.5,\"s\":1}]}",
                    &secs, why, sizeof why);
    CHECK(tx != NULL, "cc: %s", why);
    if (!tx)
        return;
    CHECK(fabs(secs - 1.51) < 1e-9, "seconds %.3f", secs);
    float *iq;
    const long n = render_all(rdof_sigp25_tx_src(tx), &iq, 3);
    CHECK(fabs(n - 1.5 * FS) < 0.08 * FS, "%ld samples for 1.5 s", n);
    double worst = 0;
    for (long k = 2000; k < n - 2000; k++)
        worst = fmax(worst, fabs(hypot(iq[2 * k], iq[2 * k + 1]) - 1));
    CHECK(worst < 1e-3, "envelope off by %.4f", worst);
    const int syncs = c4fm_syncs(iq, n);
    CHECK(syncs >= 19, "%d frame syncs (an OSP each 75 ms)", syncs);
    char rep[512];
    CHECK(rdof_sigp25_tx_report(tx, rep, sizeof rep) > 0, "report");
    CHECK(strstr(rep, "\"chan\":\"cc\"") && strstr(rep, "\"grants\":6") && strstr(rep, "\"calls\":2"), "%s", rep);
    free(iq);
    rdof_sigp25_tx_free(tx);
}

/* A Phase 2 call's own DMR AMBE frames: taken by the TDMA carrier the call is on, counted in its report. */
static void test_tdma_ambe(void)
{
    char why[200];
    double secs = 0;
    void *tx = make("{\"chan\":\"tdma\",\"freq\":461.05,\"calls\":[{\"freq\":461.05,\"tg\":100,\"s\":0.5,"
                    "\"ambe_hex\":\"0123456789abcdef01fedcba987654321001\"},{\"freq\":461.0625,\"tg\":7,"
                    "\"ambe_hex\":\"0123456789abcdef01\"}]}",
                    &secs, why, sizeof why);
    CHECK(tx != NULL, "tdma ambe: %s", why);
    if (!tx)
        return;
    rdof_sig_src_t s = rdof_sigp25_tx_src(tx);
    float buf[2 * 4096];
    while (s.iq(s.ctx, buf, 4096) == 4096)
        ;
    char rep[600];
    rdof_sigp25_tx_report(tx, rep, sizeof rep);
    CHECK(strstr(rep, "\"ambe_frames\":2") != NULL, "%s", rep);
    rdof_sigp25_tx_free(tx);
}

/* A Phase 1 call's own IMBE frames: taken by the FDMA carrier the call is on, counted in its report. */
static void test_fdma_imbe(void)
{
    char why[200];
    double secs = 0;
    void *tx = make("{\"chan\":\"fdma\",\"freq\":461.05,\"calls\":[{\"freq\":461.05,\"tg\":100,\"phase\":1,"
                    "\"s\":0.5,\"imbe_hex\":\"0123456789abcdef012345fedcba9876543210fedcba\"}]}",
                    &secs, why, sizeof why);
    CHECK(tx != NULL, "fdma imbe: %s", why);
    if (!tx)
        return;
    rdof_sig_src_t s = rdof_sigp25_tx_src(tx);
    float buf[2 * 4096];
    while (s.iq(s.ctx, buf, 4096) == 4096)
        ;
    char rep[600];
    rdof_sigp25_tx_report(tx, rep, sizeof rep);
    CHECK(strstr(rep, "\"imbe_frames\":2") != NULL, "%s", rep);
    rdof_sigp25_tx_free(tx);
}

static void test_tdma(void)
{
    char why[200];
    double secs = 0;
    void *tx = make("{\"chan\":\"tdma\",\"freq\":461.05,\"records\":\"sf\",\"voice\":\"pattern\",\"calls\":[{\"freq\":"
                    "461.05,\"tg\":100,\"slot\":1,\"start_s\":0,\"s\":0.72}],\"mac\":[{\"at_s\":1.2,\"slot\":0,"
                    "\"hex\":\"030000000000000000000000000000000000000000\"}]}",
                    &secs, why, sizeof why);
    CHECK(tx != NULL, "tdma: %s", why);
    if (!tx)
        return;
    rdof_sig_src_t s = rdof_sigp25_tx_src(tx);
    float buf[2 * 4096];
    char rec[1100];
    int recs = 0, injected = 0;
    double peak = 0;
    for (;;) {
        const int got = s.iq(s.ctx, buf, 4096);
        for (int k = 0; k < got; k++)
            peak = fmax(peak, hypot(buf[2 * k], buf[2 * k + 1]));
        size_t m;
        while ((m = rdof_sigp25_tx_record(tx, rec, sizeof rec)) > 0) {
            if (recs == 0)
                CHECK(!strncmp(rec, "{\"sf\":{\"n\":0,", 13) && strstr(rec, "\"isch\":\"i\""), "%s", rec);
            if (strstr(rec, "\"inj\":true"))
                injected++;
            recs++;
        }
        if (got < 4096)
            break;
    }
    CHECK(s.done(s.ctx), "done");
    CHECK(fabs(secs - 1.98) < 0.05, "seconds %.3f", secs);
    CHECK(recs == 5, "%d superframe records in %.2f s", recs, secs);
    CHECK(injected == 1, "the injected PDU in %d records", injected);
    CHECK(peak <= 1.0 && peak > 0.7, "peak %.3f", peak);
    char rep[512];
    rdof_sigp25_tx_report(tx, rep, sizeof rep);
    CHECK(strstr(rep, "\"voice_frames\":[0,36]") && strstr(rep, "\"scramble\":true"), "%s", rep);
    rdof_sigp25_tx_free(tx);
}

static void test_fdma(void)
{
    char why[200];
    double secs = 0;
    void *tx = make("{\"chan\":\"fdma\",\"freq\":461.0625,\"seconds\":2,\"calls\":[{\"freq\":461.0625,\"tg\":200,"
                    "\"phase\":1,\"start_s\":0.25,\"s\":0.36},{\"freq\":461.075,\"tg\":3,\"phase\":1}]}",
                    &secs, why, sizeof why);
    CHECK(tx != NULL, "fdma: %s", why);
    if (!tx)
        return;
    float *iq;
    const long n = render_all(rdof_sigp25_tx_src(tx), &iq, 3);
    long on = 0;
    for (long k = 0; k < n; k++)
        on += hypot(iq[2 * k], iq[2 * k + 1]) > 0.5;
    /* HDU, 2 LDUs, TDULC: 396 + 1728 + 216 dibits at 4800 a second */
    CHECK(fabs(on / FS - 2340 / 4800.0) < 0.01, "keyed %.3f s", on / FS);
    CHECK(c4fm_syncs(iq, n) == 4, "frame syncs %d", c4fm_syncs(iq, n));
    char rep[512];
    rdof_sigp25_tx_report(tx, rep, sizeof rep);
    CHECK(strstr(rep, "\"hdu\":1,\"ldu1\":1,\"ldu2\":1,\"tdulc\":1,\"voice_frames\":18") &&
              strstr(rep, "\"calls\":1") && strstr(rep, "\"call_frames\":[[200,1,0,18]]"),
          "%s", rep);
    free(iq);
    rdof_sigp25_tx_free(tx);
}

static void test_refusals(void)
{
    static const struct {
        const char *json, *says;
    } bad[] = {
        {"{\"chan\":\"x\",\"freq\":461}", "chan"},
        {"{\"chan\":\"cc\"}", "freq"},
        {"{\"chan\":\"cc\",\"freq\":461.0375,\"calls\":[{\"freq\":461.04,\"tg\":1}]}", "grid"},
        {"{\"chan\":\"tdma\",\"freq\":461,\"calls\":[{\"freq\":461,\"tg\":1,\"s\":2},{\"freq\":461,\"tg\":2,"
         "\"start_s\":1}]}",
         "overlaps"},
        {"{\"chan\":\"tdma\",\"freq\":461,\"mac\":[{\"hex\":\"0300\"}]}", "21 octets"},
        {"{\"chan\":\"cc\",\"freq\":461,\"tsbks\":[{\"hex\":\"zz\"}]}", "10 octets"},
        {"{\"chan\":\"tdma\",\"freq\":461,\"voice_u\":[[1,2,3]]}", "4 numbers"},
        {"{\"chan\":\"tdma\",\"freq\":461,\"records\":\"all\"}", "records"},
        {"{\"chan\":\"fdma\",\"freq\":461,\"calls\":[{\"freq\":461,\"tg\":1,\"phase\":1,"
         "\"ambe_hex\":\"000000000000000000\"}]}",
         "Phase 2"},
        {"{\"chan\":\"tdma\",\"freq\":461,\"calls\":[{\"freq\":461,\"tg\":1,\"ambe_hex\":\"0011\"}]}", "9 bytes"},
        {"{\"chan\":\"tdma\",\"freq\":461,\"calls\":[{\"freq\":461,\"tg\":1,"
         "\"imbe_hex\":\"0000000000000000000000\"}]}",
         "Phase 1"},
        {"{\"chan\":\"fdma\",\"freq\":461,\"calls\":[{\"freq\":461,\"tg\":1,\"phase\":1,\"imbe_hex\":\"00\"}]}",
         "11 bytes"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char why[200];
        double secs;
        void *tx = make(bad[i].json, &secs, why, sizeof why);
        CHECK(!tx && strstr(why, bad[i].says), "%s: %s", bad[i].json, why);
        if (tx)
            rdof_sigp25_tx_free(tx);
    }
}

/* A control channel, two Phase 1 and two Phase 2 voice channels from one 192 kS/s stream. */
static void test_site(void)
{
    static const char *json =
        "{\"mode\":\"p25\",\"freq\":461.0625,\"seconds\":2,\"calls\":["
        "{\"freq\":461.05,\"tg\":101,\"phase\":1,\"start_s\":0.1,\"s\":1},"
        "{\"freq\":461.0625,\"tg\":102,\"phase\":1,\"start_s\":0.2,\"s\":1},"
        "{\"freq\":461.075,\"tg\":201,\"slot\":0,\"start_s\":0.1,\"s\":1},"
        "{\"freq\":461.075,\"tg\":202,\"slot\":1,\"start_s\":0.3,\"s\":1},"
        "{\"freq\":461.0875,\"tg\":203,\"slot\":0,\"start_s\":0.4,\"s\":1}],"
        "\"carriers\":[{\"freq\":461.0375,\"chan\":\"cc\"},{\"freq\":461.05,\"chan\":\"fdma\"},"
        "{\"freq\":461.0625,\"chan\":\"fdma\"},{\"freq\":461.075,\"chan\":\"tdma\"},{\"freq\":461.0875,\"chan\":"
        "\"tdma\"}]}";
    const int root = rdof_jparse(&doc, json, strlen(json));
    CHECK(root >= 0, "site JSON");
    char why[200] = "";
    double secs = 0;
    void *tx = rdof_sigmulti_tx_new(&rdof_mode_p25, &doc, root, rdof_jget(&doc, root, "carriers"), 461.0625, FS,
                                    192000, &secs, why, sizeof why);
    CHECK(tx != NULL, "site: %s", why);
    if (!tx)
        return;
    rdof_sig_src_t s = rdof_sigmulti_tx_src(tx);
    static float buf[2 * 8192];
    long n = 0;
    double peak = 0;
    for (;;) {
        const int got = s.iq(s.ctx, buf, 8192);
        for (int k = 0; k < got; k++)
            peak = fmax(peak, hypot(buf[2 * k], buf[2 * k + 1]));
        n += got;
        if (got < 8192)
            break;
    }
    CHECK(fabs(n / 192000.0 - 2) < 0.05, "%.3f s", n / 192000.0);
    CHECK(peak <= 1.0 && peak > 0.4, "peak %.3f", peak);
    static char rep[4096];
    CHECK(rdof_sigmulti_tx_report(tx, rep, sizeof rep) > 0, "report");
    CHECK(strstr(rep, "\"grants\":15") && strstr(rep, "\"voice_frames\":[52,52]") &&
              strstr(rep, "\"voice_frames\":[52,0]") && strstr(rep, "\"ldu2\":3"),
          "%s", rep);
    rdof_sigmulti_tx_free(tx);
}

/* Without an upconverter (768 kS/s) the carriers are mixed at 192 kS/s and the sum spread linearly: every fourth
 * sample is the 192 kS/s job's, exactly, and the ones between lie on the line. */
static void test_site_768(void)
{
    static const char *json =
        "{\"mode\":\"p25\",\"freq\":461.0625,\"seconds\":1,\"calls\":["
        "{\"freq\":461.05,\"tg\":101,\"phase\":1,\"start_s\":0.1,\"s\":0.5},"
        "{\"freq\":461.075,\"tg\":201,\"slot\":0,\"start_s\":0.1,\"s\":0.5}],"
        "\"carriers\":[{\"freq\":461.0375,\"chan\":\"cc\"},{\"freq\":461.05,\"chan\":\"fdma\"},"
        "{\"freq\":461.075,\"chan\":\"tdma\"},{\"freq\":461.0875,\"chan\":\"tdma\"}]}";
    const int root = rdof_jparse(&doc, json, strlen(json));
    CHECK(root >= 0, "site JSON");
    char why[200] = "";
    double secs = 0;
    const int car = rdof_jget(&doc, root, "carriers");
    void *a = rdof_sigmulti_tx_new(&rdof_mode_p25, &doc, root, car, 461.0625, FS, 192000, &secs, why, sizeof why);
    void *b = rdof_sigmulti_tx_new(&rdof_mode_p25, &doc, root, car, 461.0625, FS, 768000, &secs, why, sizeof why);
    CHECK(a && b, "site 768: %s", why);
    if (!a || !b)
        return;
    rdof_sig_src_t sa = rdof_sigmulti_tx_src(a), sb = rdof_sigmulti_tx_src(b);
    static float ba[2 * 1000], bb[2 * 4000];
    long na = 0, nb = 0, bad = 0, off_line = 0;
    float pa[2] = {0, 0};
    for (;;) {
        const int ga = sa.iq(sa.ctx, ba, 1000);
        const int gb = sb.iq(sb.ctx, bb, 4000);
        na += ga;
        nb += gb;
        for (int m = 0; m < ga && 4 * m + 3 < gb; m++) {
            for (int q = 0; q < 2; q++) {
                const float cur = ba[2 * m + q];
                bad += bb[2 * (4 * m + 3) + q] != cur;
                for (int j = 0; j < 3; j++)
                    off_line += fabsf(bb[2 * (4 * m + j) + q] - (pa[q] + (cur - pa[q]) * (j + 1) / 4.0f)) > 1e-5f;
                pa[q] = cur;
            }
        }
        if (ga < 1000 || gb < 4000)
            break;
    }
    CHECK(nb == 4 * na, "%ld samples at 768k for %ld at 192k", nb, na);
    CHECK(bad == 0 && off_line == 0, "%ld differ, %ld off the line", bad, off_line);
    static char rep[4096];
    CHECK(rdof_sigmulti_tx_report(b, rep, sizeof rep) > 0 && strstr(rep, "\"mix_rate\":192000"), "%s", rep);
    rdof_sigmulti_tx_report(a, rep, sizeof rep);
    CHECK(strstr(rep, "\"mix_rate\":192000") != NULL, "%s", rep);
    rdof_sigmulti_tx_free(a);
    rdof_sigmulti_tx_free(b);
}

/* Power near f Hz in samples [k0, k1) of a 768 kS/s stream: 256-sample blocks (a 3 kHz main lobe), averaged. */
static double band_power(const float *iq, long k0, long k1, double f)
{
    double sum = 0;
    int blocks = 0;
    for (long b = k0; b + 256 <= k1; b += 256, blocks++) {
        double re = 0, im = 0;
        for (int j = 0; j < 256; j++) {
            const double w = -2 * M_PI * f * j / 768000.0;
            re += iq[2 * (b + j)] * cos(w) - iq[2 * (b + j) + 1] * sin(w);
            im += iq[2 * (b + j)] * sin(w) + iq[2 * (b + j) + 1] * cos(w);
        }
        sum += re * re + im * im;
    }
    return blocks ? sum / blocks : 0;
}

/* Carriers off to one side of the job's freq are mixed about their center (at the lowest rate the span allows) and
 * turned back at 768 kS/s: each sits where it was asked, nothing at the center's mirror. */
static void test_site_centered(void)
{
    static const struct {
        double freq, lo, mix, center;
    } lay[] = {
        {439.05, 0, 192000, 25000},       /* cc at freq, 50 kHz wide: 0, +12.5, +37.5, +50 */
        {439.075, -25000, 384000, 18750}, /* cc -25, fdma at freq, tdma +37.5, +62.5: 87.5 kHz wide */
    };
    static const double rel[2][4] = {{0, 12500, 37500, 50000}, {0, 25000, 62500, 87500}};
    static const char *chan[4] = {"cc", "fdma", "tdma", "tdma"};
    for (int L = 0; L < 2; L++) {
        char json[1024];
        double f[4];
        for (int i = 0; i < 4; i++)
            f[i] = lay[L].freq + (lay[L].lo + rel[L][i]) / 1e6;
        int at = snprintf(json, sizeof json,
                          "{\"mode\":\"p25\",\"freq\":%.4f,\"seconds\":1,\"calls\":["
                          "{\"freq\":%.4f,\"tg\":101,\"phase\":1,\"s\":0.8},"
                          "{\"freq\":%.4f,\"tg\":201,\"slot\":0,\"s\":0.8},"
                          "{\"freq\":%.4f,\"tg\":202,\"slot\":1,\"s\":0.8}],\"carriers\":[",
                          lay[L].freq, f[1], f[2], f[3]);
        for (int i = 0; i < 4; i++)
            at += snprintf(json + at, sizeof json - at, "%s{\"freq\":%.4f,\"chan\":\"%s\"}", i ? "," : "", f[i],
                           chan[i]);
        snprintf(json + at, sizeof json - at, "]}");
        const int root = rdof_jparse(&doc, json, strlen(json));
        CHECK(root >= 0, "layout %d JSON", L);
        char why[200] = "";
        double secs = 0;
        void *tx = rdof_sigmulti_tx_new(&rdof_mode_p25, &doc, root, rdof_jget(&doc, root, "carriers"), lay[L].freq,
                                        FS, 768000, &secs, why, sizeof why);
        CHECK(tx != NULL, "layout %d: %s", L, why);
        if (!tx)
            continue;
        rdof_sig_src_t s = rdof_sigmulti_tx_src(tx);
        const long want = 768000 * 6 / 10;
        float *iq = malloc(sizeof(float) * 2 * want);
        long n = 0;
        while (n < want) {
            const int got = s.iq(s.ctx, iq + 2 * n, want - n > 8192 ? 8192 : (int)(want - n));
            n += got;
            if (got == 0)
                break;
        }
        static char rep[4096];
        rdof_sigmulti_tx_report(tx, rep, sizeof rep);
        char mix[80];
        snprintf(mix, sizeof mix, "\"mix_rate\":%.0f,\"mix_center_hz\":%.0f", lay[L].mix, lay[L].center);
        CHECK(strstr(rep, mix) != NULL, "layout %d: want %s: %s", L, mix, rep);
        /* from 0.2 s, every carrier keyed: each one's band well over the empty ones 40 kHz outside the span */
        const long k0 = 768000 / 5;
        const double empty = fmax(band_power(iq, k0, n, lay[L].lo - 40000),
                                  band_power(iq, k0, n, lay[L].lo + rel[L][3] + 40000));
        for (int i = 0; i < 4; i++) {
            const double p = band_power(iq, k0, n, lay[L].lo + rel[L][i]);
            CHECK(10 * log10(p / fmax(empty, 1e-12)) > 20, "layout %d carrier %d: %.1f dB over empty", L, i,
                  10 * log10(p / fmax(empty, 1e-12)));
        }
        free(iq);
        rdof_sigmulti_tx_free(tx);
    }
}

/* Power in f +- 6 kHz in samples [k0, k1) of a 768 kS/s stream: 1024-sample Blackman blocks, the DFT bins in the
 * band (750 Hz apart) summed, averaged over the blocks. */
static double chan_power(const float *iq, long k0, long k1, double f)
{
    static double win[1024];
    if (win[512] == 0)
        for (int j = 0; j < 1024; j++)
            win[j] = 0.42 - 0.5 * cos(2 * M_PI * j / 1023) + 0.08 * cos(4 * M_PI * j / 1023);
    double sum = 0;
    int blocks = 0;
    for (long b = k0; b + 1024 <= k1; b += 1024, blocks++)
        for (int m = -8; m <= 8; m++) {
            const double fb = f + m * 750.0;
            double re = 0, im = 0;
            for (int j = 0; j < 1024; j++) {
                const double w = -2 * M_PI * fb * j / 768000.0, x = iq[2 * (b + j)], y = iq[2 * (b + j) + 1];
                re += win[j] * (x * cos(w) - y * sin(w));
                im += win[j] * (x * sin(w) + y * cos(w));
            }
            sum += re * re + im * im;
        }
    return blocks ? sum / blocks : 0;
}

/* Each channel alone, and a compact site (cc, fdma, tdma at 12.5 kHz steps, with and without a fourth tdma), as sent:
 * what lands in the empty neighbor channels, against one carrier. The mix is linear, so only the sources' own
 * spectra and the mix's interpolation can put anything there. */
static void test_site_acp(void)
{
    static const char *chan[4] = {"cc", "fdma", "tdma", "tdma"};
    static const struct {
        int first, nc;
    } cs[] = {{0, 3}, {0, 4}, {0, 1}, {1, 1}, {2, 1}};
    for (int ci = 0; ci < 5; ci++) {
        const int first = cs[ci].first, nc = cs[ci].nc;
        char json[1024];
        int at = snprintf(json, sizeof json,
                          "{\"mode\":\"p25\",\"freq\":%.4f,\"seconds\":2,\"calls\":["
                          "{\"freq\":425.0625,\"tg\":101,\"phase\":1,\"s\":1.8},"
                          "{\"freq\":425.075,\"tg\":201,\"slot\":0,\"s\":1.8}],\"carriers\":[",
                          425.05 + 0.0125 * first);
        for (int i = 0; i < nc; i++)
            at += snprintf(json + at, sizeof json - at, "%s{\"freq\":%.4f,\"chan\":\"%s\"}", i ? "," : "",
                           425.05 + 0.0125 * (first + i), chan[first + i]);
        snprintf(json + at, sizeof json - at, "]}");
        const int root = rdof_jparse(&doc, json, strlen(json));
        char why[200] = "";
        double secs = 0;
        void *tx = rdof_sigmulti_tx_new(&rdof_mode_p25, &doc, root, rdof_jget(&doc, root, "carriers"),
                                        425.05 + 0.0125 * first, FS, 768000, &secs, why, sizeof why);
        CHECK(tx != NULL, "%d carriers: %s", nc, why);
        if (!tx)
            continue;
        rdof_sig_src_t s = rdof_sigmulti_tx_src(tx);
        const long want = 768000 * 18 / 10;
        float *iq = malloc(sizeof(float) * 2 * want);
        long n = 0;
        while (n < want) {
            const int got = s.iq(s.ctx, iq + 2 * n, want - n > 8192 ? 8192 : (int)(want - n));
            n += got;
            if (got == 0)
                break;
        }
        const long k0 = 768000 / 2;
        double one = 0;
        for (int i = 0; i < nc; i++)
            one = fmax(one, chan_power(iq, k0, n, 12500.0 * i));
        /* a carrier alone: its 12.5 kHz neighbors (C4FM's skirt reaches in, -40 here with 750 Hz bins; H-DQPSK
         * -55), nothing 25 kHz out; a site: the same next to its outer carriers, every other empty channel under
         * -50 (the mix's images, -54 to -58) */
        for (int i = -3; i <= nc + 2; i++) {
            if (i >= 0 && i < nc)
                continue;
            const double dbc = 10 * log10(chan_power(iq, k0, n, 12500.0 * i) / one + 1e-30);
            const int away = i < 0 ? -i : i - nc + 1;
            const double lim = nc > 1 && away > 1 ? -50 : away > 1 ? -60 : first == 2 && nc == 1 ? -50 : -37;
            CHECK(dbc < lim, "%s x%d: %+.1f kHz at %.1f dBc, over %.0f", chan[first], nc, 12.5 * i, dbc, lim);
        }
        free(iq);
        rdof_sigmulti_tx_free(tx);
    }
}

int main(void)
{
    test_cc();
    test_tdma();
    test_tdma_ambe();
    test_fdma_imbe();
    test_fdma();
    test_refusals();
    test_site();
    test_site_768();
    test_site_centered();
    test_site_acp();
    if (fails) {
        printf("%d failed\n", fails);
        return 1;
    }
    printf("sigp25: ok\n");
    return 0;
}

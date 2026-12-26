// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A voice key-up's lead (rust's keylead.rs, rdof/keylead.h; docs/spec/bench-api.md 14.3) on the SDR modem's output:
 * from the first sample with power in it to the first header's sync center, measured against the model; the idle
 * bursts heard back with their sync, cc and spacing; a carrier lead unmodulated and unbroken. And the lead without
 * one: what the SDR modem puts on air before a voice call's first header today.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/jsonp.h"
#include "rdof/duplex.h"
#include "rdof/keylead.h"
#include "rdof/layer2.h"
#include "rdof/mmdvm.h"
#include "rdof/pdu.h"
#include "rdof/sdr/receiver.h"
#include "rdof/sdr/sdrmodem.h"

static int fails, checks;
#define CHECK(cond, ...)                                                                                           \
    do {                                                                                                           \
        checks++;                                                                                                  \
        if (!(cond)) {                                                                                             \
            fails++;                                                                                               \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                            \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

#define FS 288000
#define CENTER 438025000.0
#define CH 438062500u
#define CHUNK 4608
#define CC 1
#define SPS48 10.0 /* 48 kS/s samples a symbol */
#define ENV_N (3 * FS)

static uint32_t rng = 1;
static float noise(void)
{
    float s = 0;
    for (int i = 0; i < 4; i++) {
        rng = rng * 1664525u + 1013904223u;
        s += (float)(rng >> 8) / 16777216.0f - 0.5f;
    }
    return s * 1.732f;
}

static void no_reply(void *ctx, const uint8_t *f, size_t n) { (void)ctx, (void)f, (void)n; }
static bool tune(void *ctx, uint32_t hz, double *off)
{
    *off = (double)hz - CENTER;
    return true;
}

static struct {
    int n;
    int64_t pos[128];
    int dt[128], cc[128], fam[128], slot[128];
} heard;

static void on_burst(void *ctx, int c, const rdof_sdr_burst_t *b, double t)
{
    if (heard.n < 128) {
        heard.pos[heard.n] = b->position, heard.dt[heard.n] = b->b.dt, heard.cc[heard.n] = b->b.cc;
        heard.fam[heard.n] = b->b.family, heard.slot[heard.n] = b->b.slot;
    }
    heard.n++;
}

/* The lead for job text (lead and lead_ms) and family. */
static rdof_keylead_t lead_of(const char *json, int family)
{
    static rdof_jnode_t nodes[32];
    static char buf[256];
    rdof_jdoc_t d = {nodes, 32, 0, buf, sizeof buf, 0, ""};
    const int root = rdof_jparse(&d, json, strlen(json));
    rdof_keylead_t l;
    char why[120] = "";
    const bool ok = rdof_keylead_parse(&d, root, family, CC, &l, why, sizeof why);
    CHECK(ok, "%s: %s", json, why);
    return l;
}

typedef struct {
    int64_t key_on;         /* the first sample with power (FS) */
    int64_t hdr_pos;        /* the header heard (48 kS/s position), -1 none */
    int idle, before;       /* idle bursts heard before it (right family and cc), bursts heard before it */
    bool spaced, alternate; /* the idle bursts' spacing (30 ms BS, 60 ms else), BS slots alternating */
    bool unbroken;          /* full power from the key-up's ramp to the header's end */
    double max_dev_hz;      /* a carrier lead's largest frequency (Hz) in its middle */
    double model_s, measured_s;
    int64_t model_key;      /* the modem's own key-up and sync center (FS) */
    int64_t model_sync;
} run_t;

/* A voice call (an LC header, a terminator) through a simplex SDR modem, the lead l before it (NULL: none), into a
 * receiver. */
static run_t run(const rdof_keylead_t *l, int family)
{
    static rdof_sdrmodem_t m;
    static rdof_sdr_rx_t rx;
    static rdof_cf_t iq[CHUNK], keep[CHUNK];
    static float env[ENV_N];
    run_t r = {-1, -1, 0, 0, true, true, true, 0, 0, 0, 0, 0};
    const rdof_sdrmodem_io_t io = {no_reply, NULL, tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, FS, FS, false) == 0, "init: %s", m.error);
    m.mode = RDOF_MODE_DMR, m.tuned = true, m.cc = CC;
    rdof_mod_set_offset(&m.mod, (double)CH - CENTER);
    const rdof_sdr_rx_config_t rc = {FS, CENTER, 0, 0, true, CHUNK};
    const rdof_sdr_channel_t ch = {"A", CH, CC, 2};
    CHECK(rdof_sdr_rx_init(&rx, &rc, &ch, 1, NULL, 0) == 0, "receiver");
    rx.on_burst = on_burst;
    memset(&heard, 0, sizeof heard);
    /* half a second of nothing, so the receiver has settled */
    for (int c = 0; c < FS / 2 / CHUNK; c++) {
        rdof_sdrmodem_pull_iq(&m, rx.samples, iq, CHUNK);
        for (int i = 0; i < CHUNK; i++)
            iq[i].re = 0.02f * noise(), iq[i].im = 0.02f * noise();
        rdof_sdr_rx_process(&rx, iq, CHUNK);
    }
    const uint64_t sync = rdof_data_sync(rdof_family_voice_sync((rdof_family_t)family));
    static const uint8_t lc9[9] = {0, 0, 0, 0, 0, 0xD7, 0x98, 0x70, 0x9D};
    uint8_t p[2][34], f[64];
    rdof_lc_burst(lc9, RDOF_DT_VOICE_LC_HEADER, CC, sync, p[0] + 1);
    rdof_lc_burst(lc9, RDOF_DT_TERMINATOR_WITH_LC, CC, sync, p[1] + 1);
    p[0][0] = 0x40 | RDOF_DT_VOICE_LC_HEADER, p[1][0] = 0x40 | RDOF_DT_TERMINATOR_WITH_LC;
    if (l)
        CHECK(rdof_sdrmodem_lead_from(&m, m.data_in, l), "the modem takes the lead");
    for (int i = 0; i < 2; i++)
        rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA2, p[i], 34, f, sizeof f));
    /* 2.8 s: the longest lead, the call and the receiver's lag */
    const int64_t start = rx.samples;
    int64_t last_on = -1;
    double phase_last = 0;
    bool have_last = false;
    for (int c = 0; c < (int)(2.8 * FS / CHUNK); c++) {
        const int64_t at = rx.samples;
        rdof_sdrmodem_pull_iq(&m, at, iq, CHUNK);
        memcpy(keep, iq, sizeof iq);
        for (int i = 0; i < CHUNK; i++) {
            const float a = hypotf(keep[i].re, keep[i].im);
            if (a > 1e-3f) {
                if (r.key_on < 0)
                    r.key_on = at + i;
                last_on = at + i;
            }
            iq[i].re = 0.5f * keep[i].re + 0.02f * noise(), iq[i].im = 0.5f * keep[i].im + 0.02f * noise();
        }
        /* a carrier lead: the frequency in its middle (a ramp's length in from each end), and no gap in it */
        if (l && l->kind == RDOF_LEAD_CARRIER && l->symbols > 0 && r.key_on >= 0) {
            const int64_t from = r.key_on + 10 * FS / 4800, to = m.lead_hdr - 10 * FS / 4800;
            for (int i = 0; i < CHUNK; i++) {
                const int64_t s = at + i;
                if (s < from || s >= to)
                    continue;
                const double ph = atan2(keep[i].im, keep[i].re);
                if (have_last) {
                    double d = ph - phase_last;
                    d -= 2 * M_PI * floor((d + M_PI) / (2 * M_PI));
                    const double hz = fabs(d * FS / (2 * M_PI) - ((double)CH - CENTER));
                    if (hz > r.max_dev_hz)
                        r.max_dev_hz = hz;
                }
                phase_last = ph, have_last = true;
            }
        }
        for (int i = 0; i < CHUNK && at + i - start < ENV_N; i++)
            env[at + i - start] = hypotf(keep[i].re, keep[i].im);
        rdof_sdr_rx_process(&rx, iq, CHUNK);
    }
    (void)last_on;
    /* full power from the ramp to the header's end, where the lead joins it */
    if (l && l->kind != RDOF_LEAD_NONE && l->nseg > 0 && (l->kind == RDOF_LEAD_CARRIER || family == RDOF_FAMILY_BS)) {
        const int64_t from = r.key_on + 6 * FS / 4800, to = m.lead_hdr + 131 * FS / 4800;
        for (int64_t k = from; k < to; k++)
            if (k - start < 0 || k - start >= ENV_N || env[k - start] < 0.9f)
                r.unbroken = false;
    }
    int64_t prev = -1;
    for (int i = 0; i < heard.n && i < 128; i++) {
        if (heard.dt[i] == RDOF_DT_VOICE_LC_HEADER) {
            r.hdr_pos = heard.pos[i];
            break;
        }
        r.before++;
        if (heard.dt[i] == RDOF_DT_IDLE && heard.cc[i] == CC && heard.fam[i] == family)
            r.idle++;
        const int64_t gap = family == RDOF_FAMILY_BS ? 1440 : 2880;
        if (prev >= 0) {
            r.spaced &= llabs(heard.pos[i] - heard.pos[prev] - gap) <= 2;
            r.alternate &= heard.slot[i] == 3 - heard.slot[prev];
        }
        prev = i;
    }
#if RDOF_SDRMODEM_LEAD
    r.model_key = m.lead_key, r.model_sync = m.lead_sync;
#endif
    r.model_s = rdof_keylead_key_to_sync_s(l ? l : &(rdof_keylead_t){0}, m.mod.ramp);
    /* the receiver's position is symbol 0's peak, plus the FM filter's delay and the channel filter's (8 samples) */
    if (r.hdr_pos >= 0 && r.key_on >= 0)
        r.measured_s = (r.hdr_pos - RDOF_FM_DELAY - 8 + 65.5 * SPS48) / 48000.0 - (double)r.key_on / FS;
    rdof_sdr_rx_free(&rx);
    rdof_sdrmodem_free(&m);
    return r;
}

/* A simplex call of n bursts 60 ms apart, the key held or not, the lead l before it (NULL: none): the times the key
 * drops for over a millisecond between the first sample with power and the last. */
static int call_gaps(const rdof_keylead_t *l, int n, bool hold)
{
    static rdof_sdrmodem_t m;
    static rdof_cf_t iq[CHUNK];
    const rdof_sdrmodem_io_t io = {no_reply, NULL, tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, FS, FS, false) == 0, "init: %s", m.error);
    m.mode = RDOF_MODE_DMR, m.tuned = true, m.cc = CC;
    rdof_mod_set_offset(&m.mod, (double)CH - CENTER);
    rdof_sdrmodem_simplex_hold(&m, hold);
    for (int c = 0; c < FS / 10 / CHUNK; c++)
        rdof_sdrmodem_pull_iq(&m, m.pos, iq, CHUNK);
    const uint64_t sync = rdof_data_sync(RDOF_MS_VOICE);
    static const uint8_t lc9[9] = {0, 0, 0, 0, 0, 0xD7, 0x98, 0x70, 0x9D};
    uint8_t p[34], f[64];
    if (l)
        CHECK(rdof_sdrmodem_lead_from(&m, m.data_in, l), "the modem takes the lead");
    for (int i = 0; i < n; i++) {
        const int dt = i == n - 1 ? RDOF_DT_TERMINATOR_WITH_LC : RDOF_DT_VOICE_LC_HEADER;
        rdof_lc_burst(lc9, dt, CC, sync, p + 1);
        p[0] = 0x40 | dt;
        rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA2, p, 34, f, sizeof f));
    }
    int gaps = 0;
    int64_t first = -1, off_from = -1;
    for (int c = 0; c < (int)(2.0 * FS / CHUNK); c++) {
        const int64_t at = m.pos;
        rdof_sdrmodem_pull_iq(&m, at, iq, CHUNK);
        for (int i = 0; i < CHUNK; i++) {
            if (hypotf(iq[i].re, iq[i].im) > 1e-3f) {
                if (first < 0)
                    first = at + i;
                if (off_from >= 0 && at + i - off_from > FS / 1000)
                    gaps++;
                off_from = -1;
            } else if (first >= 0 && off_from < 0) {
                off_from = at + i;
            }
        }
    }
    rdof_sdrmodem_free(&m);
    return gaps;
}

/* Held: a lead whose burst is dropped halfway (an abort) doesn't keep the next one from going. */
static void test_aborted_lead(void)
{
    static rdof_sdrmodem_t m;
    static rdof_cf_t iq[CHUNK];
    const rdof_sdrmodem_io_t io = {no_reply, NULL, tune, NULL, NULL};
    CHECK(rdof_sdrmodem_init(&m, &io, FS, FS, false) == 0, "init: %s", m.error);
    m.mode = RDOF_MODE_DMR, m.tuned = true, m.cc = CC;
    rdof_sdrmodem_simplex_hold(&m, true);
    const rdof_keylead_t l = lead_of("{\"lead\":\"idle\",\"lead_ms\":600}", RDOF_FAMILY_MS);
    uint8_t p[34] = {0x40 | RDOF_DT_IDLE}, f[64];
    rdof_duplex_idle(CC, p + 1);
    CHECK(rdof_sdrmodem_lead_from(&m, m.data_in, &l), "the modem takes the lead");
    rdof_sdrmodem_write(&m, f, rdof_mmdvm_frame(RDOF_MMDVM_DMR_DATA2, p, 34, f, sizeof f));
    rdof_sdrmodem_pull_iq(&m, m.pos, iq, CHUNK);
    CHECK(m.lead_i >= 0, "the lead has begun");
    rdof_sdrmodem_preempt(&m);
    rdof_sdrmodem_pull_iq(&m, m.pos, iq, CHUNK);
    CHECK(rdof_sdrmodem_lead_from(&m, m.data_in, &l), "the next lead is taken after an abort");
    rdof_sdrmodem_free(&m);
}

static void test_case(const char *json, int family, int idle_want)
{
    const rdof_keylead_t l = lead_of(json, family);
    const run_t r = run(&l, family);
    const double sym = 1.0 / 4800;
    CHECK(r.hdr_pos >= 0, "%s: the header heard", json);
    CHECK(fabs(r.measured_s - r.model_s) <= 1.5 * sym, "%s: key-up to the header's sync %.3f ms, the model %.3f ms",
          json, r.measured_s * 1e3, r.model_s * 1e3);
    /* the modem's own key-up: the ramp's first samples are under 1e-3 */
    CHECK(llabs(r.key_on - r.model_key) <= FS / 4800 / 4 &&
              llabs(r.model_sync - r.model_key - llround(r.model_s * FS)) <= 1,
          "%s: the modem's own key-up %lld (first power %lld), its sync %lld", json, (long long)r.model_key,
          (long long)r.key_on, (long long)r.model_sync);
    CHECK(r.idle == idle_want && r.before == idle_want, "%s: %d idle bursts heard before the header of %d (%d)", json,
          r.idle, r.before, idle_want);
    if (idle_want > 1)
        CHECK(r.spaced && (family != RDOF_FAMILY_BS || r.alternate), "%s: the idle bursts %s apart%s", json,
              family == RDOF_FAMILY_BS ? "30 ms" : "60 ms", family == RDOF_FAMILY_BS ? ", the slots alternating" : "");
    CHECK(r.unbroken, "%s: full power from the key-up to the header's end", json);
    if (l.kind == RDOF_LEAD_CARRIER && l.symbols > 0)
        CHECK(r.max_dev_hz < 5.0, "%s: an unmodulated carrier (%.2f Hz off at most)", json, r.max_dev_hz);
    printf("%-36s %-3s key-up to the first header's sync %7.2f ms (model %7.2f), %d idle bursts before it\n", json,
           rdof_family_name((rdof_family_t)family), r.measured_s * 1e3, r.model_s * 1e3, r.idle);
}

int main(void)
{
    /* without a lead: what the SDR modem sends today (each burst keyed on its own, the header first) */
    const run_t none = run(NULL, RDOF_FAMILY_MS);
    CHECK(none.hdr_pos >= 0 && none.before == 0 && fabs(none.measured_s - 70.0 / 4800) <= 1.5 / 4800,
          "no lead: key-up to the header's sync %.3f ms (70 symbols: the ramp, half a symbol, 65.5 to its center)",
          none.measured_s * 1e3);
    printf("no lead (today)                      MS  key-up to the first header's sync %7.2f ms\n",
           none.measured_s * 1e3);
    static const char *const MS[] = {"{\"lead\":\"carrier\",\"lead_ms\":0}", "{\"lead\":\"carrier\",\"lead_ms\":100}",
                                     "{\"lead\":\"carrier\",\"lead_ms\":600}", "{\"lead_ms\":2000}"};
    for (int i = 0; i < 4; i++)
        test_case(MS[i], RDOF_FAMILY_MS, 0);
    test_case("{\"lead\":\"carrier\",\"lead_ms\":600}", RDOF_FAMILY_BS, 0);
    test_case("{\"lead\":\"idle\",\"lead_ms\":0}", RDOF_FAMILY_BS, 0);
    test_case("{\"lead\":\"idle\",\"lead_ms\":100}", RDOF_FAMILY_BS, 3);
    test_case("{\"lead\":\"idle\",\"lead_ms\":600}", RDOF_FAMILY_BS, 20);
    test_case("{\"lead\":\"idle\",\"lead_ms\":100}", RDOF_FAMILY_MS, 2);
    test_case("{\"lead\":\"idle\",\"lead_ms\":600}", RDOF_FAMILY_MS, 10);
    test_case("{\"lead\":\"idle\",\"lead_ms\":600}", RDOF_FAMILY_TS2, 10);
    /* held: one carrier, a lead's from its key-up on (no gap after the header); not held: each burst on its own, a
     * lead joined to the first */
    const rdof_keylead_t cl = lead_of("{\"lead\":\"carrier\",\"lead_ms\":100}", RDOF_FAMILY_MS);
    const int g[4] = {call_gaps(NULL, 8, false), call_gaps(&cl, 8, false), call_gaps(NULL, 8, true),
                      call_gaps(&cl, 8, true)};
    CHECK(g[0] == 7 && g[1] == 7, "not held: each of 8 bursts keyed on its own: %d gaps, %d with a lead", g[0], g[1]);
    CHECK(g[2] == 0 && g[3] == 0, "held: one carrier: %d gaps, %d with a lead", g[2], g[3]);
    printf("simplex, 8 bursts: not held %d gaps (with a lead %d), held %d (with a lead %d)\n", g[0], g[1], g[2], g[3]);
    test_aborted_lead();
    /* the lead as sent: rounded to a symbol, a slot, two */
    CHECK(fabs(rdof_keylead_ms(&(rdof_keylead_t){RDOF_LEAD_CARRIER, 1, CC, 480, 4, -1}) - 100.0) < 1e-9 &&
              lead_of("{\"lead\":\"idle\",\"lead_ms\":100}", RDOF_FAMILY_MS).symbols == 576 &&
              lead_of("{\"lead\":\"idle\",\"lead_ms\":100}", RDOF_FAMILY_BS).symbols == 432 &&
              lead_of("{\"lead_ms\":0.1}", RDOF_FAMILY_MS).symbols == 0,
          "the lead as sent");
    printf("keylead: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

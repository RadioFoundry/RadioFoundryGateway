// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The bench's line protocol engine (rdof/benchline.h, docs/spec/bench-api.md section 14).
 */
#if !defined(ESP_PLATFORM) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE /* glibc: gmtime_r with -std=c11 */
#endif
#include "rdof/benchline.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rdof/benchenv.h"
#include "rdof/benchramp.h"
#include "rdof/benchjob.h"
#include "rdof/benchtx.h"
#include "rdof/ipgw.h"
#include "rdof/jsonp.h"
#include "rdof/layer2.h"
#include "rdof/mmdvm.h"
#include "rdof/pdu.h"
#if defined(RDOF_RUST) && RDOF_RUST
#include "rdof/sigmulti.h"
#define STX_MULTI 1 /* several carriers, each its own transmitter (rust's sigmulti.rs) */
#else
#define STX_MULTI 0
#endif
#if defined(RDOF_RUST) && RDOF_RUST && !defined(ESP_PLATFORM)
#include "rdof/signoise.h"
#define BL_NOISE 1 /* a job's noise (rust's signoise.rs): host builds; the W12 sends frequency, not I/Q */
#else
#define BL_NOISE 0
#endif
#if defined(RDOF_RUST) && RDOF_RUST && !defined(ESP_PLATFORM)
#define BL_LEAD 1 /* a voice key-up's lead (rust's keylead.rs): the SDR modem's */
#else
#define BL_LEAD 0
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifdef ESP_PLATFORM
#define NODES 384
#else
#define NODES 4096 /* a measure plan's steps (bench-api.md 14.12) */
#endif
#define WAIT_MAX_S 900.0       /* a wait with no wait_max */
#define UNTIL_END_S 0.3        /* bursts --until-end: quiet this long after a burst ends the watch */
#define SLOT_MS 30.0
#define SYNC_CENTER_48 655     /* a burst's sync center past its start, 48 kS/s samples (symbol 65.5) */

#define IG_QUEUE 3             /* the ipgw op's packets waiting for the transmitter */
#define IG_WAIT_S 2.0          /* ... this long at most */
#define IG_KEY_MAX_S 15.0      /* a key-up of its that hasn't gone out by then failed */
#define IG_MAX_S 1800.0        /* armed this long at most */
#define RETUNE_MAX_S 15.0      /* a tune or untune that hasn't applied by then failed */

enum { C_FREE = 0, C_LINE, C_ACTIVE, C_DONE };
enum { OP_NONE = 0, OP_RAW, OP_SESSION, OP_CLAIM, OP_HOLD, OP_RUN, OP_BURSTS, OP_LISTEN, OP_CAPTURE, OP_TRIGGER, OP_TX, OP_RX,
       OP_TUNE, OP_MEASURE };
enum { W_NONE = 0, W_MODEM, W_FREQ };
/* a run's job */
enum { J_WAIT = 0, J_OPEN, J_SEND, J_DRAIN, J_GAP, J_LISTEN, J_RPT_SETUP, J_RPT_RUN, J_OB_SETUP, J_OB_RUN, J_OB_DRAIN };

typedef struct {
    rdof_bj_job_t job;
    uint8_t ambe[RDOF_BL_LINE_MAX / 2];
    rdof_bj_burst_t *b;       /* the key-up's bursts */
    int nb, bi, maxb, part, nparts;
    int step;                 /* the carrier offset's step set for the key-up (-1: none yet) */
    double key_t;             /* UTC the key-up's first burst was handed over (a step's modeled time) */
    rdof_keylead_t lead;      /* a voice job's lead before each call's first header (kind RDOF_LEAD_NONE: none) */
    int state;
    double until, started, max_s;
    bool tx_open, listening;
    bool stop;                /* the client asked it to end now ({"op":"end"} or stop) */
    rdof_bj_listener_t lis;
    /* bench_repeater */
    bool rpt_open, keyed;
    rdof_bj_rpt_t rpt;
    int beacons;
    double ends;
    /* bench_tx outbound */
    bool ob_open;
    rdof_bl_ob_state_t ob;
    long ob_rep, ob_last, ob_skips, ob_n[3]; /* the next slot to report; the slot to unkey after; skips told */
    int64_t ob_pos;           /* the map, latched once on the air: TX sample ob_pos at UTC ob_t */
    double ob_t;
    /* its voice calls (job.ob_calls): call i's bursts are b[ob_off[i]] to b[ob_off[i + 1]], one a slot of its own
     * from slot ob_k0[i] on; ob_sent[i] of them pushed or dropped, ob_late[] 1 for one dropped (too late for its
     * slot) */
    int ob_off[RDOF_BJ_OB_CALLS + 1], ob_sent[RDOF_BJ_OB_CALLS], ob_lates[RDOF_BJ_OB_CALLS];
    long ob_k0[RDOF_BJ_OB_CALLS];
    uint8_t *ob_late;
    long ob_voice[3], ob_vskips; /* voice bursts reported a slot; skips told about */
    long id;
    bool txh_on;              /* the transmitter's health when it was first taken (txh0): the exit reports the change */
    rdof_bl_txhealth_t txh0;
    char note[200], done[200];
    char esc[7000];           /* an out line, as a JSON string */
} job_t;

/* a trigger: a channel cut from the wideband history (mixed down, filtered, decimated to about 48 kS/s), a level
 * trigger on it, then the pre-roll and what follows, cut again from the history */
#define TRIG_HIST 300          /* the floor's histogram: 0.5 dB bins from -150 dB */

/* A channel's own outputs in place of the history (the platform's ch_open; no wideband history): each instant
 * mixed from where its channelizer put 0 Hz (the AFC moves it) to where the carrier truly at the frequency shows,
 * so an op reads them as it would its own channel cut from the history */
typedef struct {
    int h;                    /* ch_open's handle, -1 none */
    double off_hz;            /* where the carrier truly at freq shows: wideband offset from the center */
    double fs, bw;            /* the wideband rate; the channel's passband */
    double ph;                /* the mixer's phase at last_sc, less k steps (exact: the steps are added at a resync) */
    uint64_t last_sc;
    bool started;
    /* between resyncs a float phasor turns by a cached step: a double cos and sin each instant took a third of a W12's
     * core 0 at 48 kS/s (doubles are software there), and an FM rx with audio fell out of the history */
    uint64_t dsc;             /* the step's spacing in wideband samples */
    float nco_hz;             /* and its channelizer offset */
    double step;              /* its phase */
    int k;                    /* steps since the resync */
    float pr, pq, rr, rq;     /* the phasor, and the step's rotation */
    rdof_bl_chs_t *in;        /* a read, as it came */
    float *y;                 /* and mixed, [n][2]; each one's wideband sample, whether it's filler */
    uint64_t *at;
    bool *fill;
} chsrc_t;
#define CHS_MAX (RDOF_BL_IQ_CHUNK / 8) /* instants a read: a chunk's at the least decimation */
#define CHAN_B 128             /* inputs a channel mixes at a time */
#define CHS_RESYNC 256        /* phasor steps between exact phases (float error about 1e-5 rad) */

typedef struct {
    int d, ntaps;             /* decimation, filter length (odd) */
    int port;                 /* the receive port whose history it reads */
    chsrc_t cs;               /* the channel's own outputs in place of the history (cs.h >= 0) */
    float *taps;
    float *dl;                /* the delay line, [2 * ntaps][2]: each sample twice, so a window is contiguous */
    float *y;                 /* a chunk's outputs, [n][2] */
    int di;
    double step;              /* the mixer's radians a sample */
    double corr_hz;           /* the crystal's share in it: where the carrier truly at freq shows, less its offset */
    uint64_t sc, next_out;    /* the next input to take; the input that completes the next output */
    double rate, bw, thr, min_ms, pre_s, post_s, max_s, floor_s, timeout, started, last_tick;
    bool cs16, until_end, fired;
    bool capture;             /* a capture of the channel's own outputs: fired from the start, a capture's lines */
    int have_floor;           /* 0 learning, 1 learned, 2 given */
    double floor_db, level_db;
    double peak_db;           /* the loudest 1 ms block since it armed (a no_signal's report) */
    long behind;              /* restarts at the history's oldest before it fired (fell behind) */
    int hist[TRIG_HIST];
    long floor_blocks, floor_nz; /* the floor's blocks so far, those not exact zeros */
    int bsize, bn;            /* outputs in a 1 ms block, so far */
    float bp;                 /* float: a double add each output is soft-float on an ESP32 */
    uint64_t block_sc;
    int run;                  /* blocks over the threshold in a row */
    uint64_t run_sc;
    double run_p;
    uint64_t trig_sc, out_sc0, end_sc;
    long sent, gaps, clipped, inputs;
    long filled;              /* wideband filler in what it sent, [out_sc0, end_sc) */
    /* track: the carrier followed instead of the I/Q sent. Each output's instantaneous frequency (a block's, kept
     * while its level is known), the blocks over half the threshold into the interval's mean and histogram */
    bool track, fsk;          /* tracking; 4FSK (the center of its four levels) rather than FM (the mean) */
    double ivl_s, drift_s;    /* an interval; where the summary's drift ends */
    float *bf;                /* a block's frequencies */
    int bfn;
    float pi, pq;             /* the previous output (its phase step to the next) */
    bool have_prev;
    long ivl;                 /* the interval being added to */
    long ivl0;                /* the first interval pooled into it (-1: none yet) */
    double line_s;            /* on-air time a line needs: an interval with less pools into the next (4fsk) */
    double isum, ip;          /* its frequencies' sum, its blocks' power */
    long in, iblocks;
    uint32_t *ih;             /* its histogram (TRACK_BINS of TRACK_BIN Hz) */
    struct track_line { float t, span, hz, ppm; int n; } *lines;
    int nlines, lcap;
    bool all_trusted, all_settled;
    /* the correction as it changed: from sample sc on, the window w (the history runs behind the board's state, so
     * a block is corrected with the window it was written under, not the one at the time it is read). Written
     * between the tick before the change was seen (from) and sc, a block could be under either: left out. */
    struct track_snap { uint64_t from, sc; rdof_bl_window_t w; } *snap;
    uint64_t seen_next;       /* the history's next sample at the last tick */
    int nsnap, isnap;         /* snapshots (at most TRACK_SNAPS, the oldest dropped); the last block's */
    /* a bursts stream's envelope: each output's power into it, fired from the start, nothing sent */
    rdof_benv_t *env;
    rdof_bramp_t *ramp;       /* and with "ramp": each output kept for the bursts' PA ramps */
    long clip_now, clip_prev; /* the chunk's inputs at the rails so far; at the last output */
    /* how its reader kept up (an envelope's summary): ticks it stopped for the client's output room, the longest
     * between two ticks, the least it was ahead of the history's oldest sample (in its inputs; -1 none yet) */
    long out_waits;
    double tick_max_s;
    int64_t slack_min;
} trig_t;

#define TRACK_SNAPS 32

#define TRACK_BIN 25.0  /* Hz */
#define TRACK_BINS 640  /* +-8 kHz */

typedef struct {
    int state, op;
    char *line;
    size_t ln, lcap;
    bool overlong;
    uint8_t *out;
    size_t ocap, oh, ol;      /* the output: ol bytes from oh */
    double opened;
    int sess;                 /* the session this request is for, -1 none; for OP_SESSION the one it holds */
    int port;                 /* the receive port it hears on: 1 the receiver's own (0 until it's asked: 1) */
    int txport;               /* a transmit job's port: 1 the transmitter's own (0 until it's asked: 1) */
    /* a wait (claim, hold, run) */
    int wait;
    long seq;
    double wait_since, wait_max, expect_s;
    double wait_last;         /* the session's running receive ops are extended up to here */
    int wait_grew;            /* how many of them it extended */
    double freqs[RDOF_BL_CLAIMS];
    int nfreqs;
    bool queued_told;
    /* OP_SESSION */
    double ends;              /* max_s runs out, 0: never */
    /* bursts, listen */
    int ch;
    double until;             /* 0: no limit */
    long max, sent, dropped;
    bool until_end, idle;
    int cc;                   /* -1 any */
    double first_t, prev_t, last_t, last_mono;
    rdof_bj_emb_t emb;         /* dmr-bursts: the embedded LC so far */
    double cfo_sum, cfo_min, cfo_max, lvl_sum, lvl_max;
    long lost0[4];            /* the receiver's overflows, dsp_skipped, decode_dropped and queue drops at the start */
    int kinds[18];
    int syncs[9];
    /* capture */
    uint64_t sc, sc0, sc_end;
    uint32_t iseq;
    long gaps, clipped, sent_iq; /* gaps: samples skipped (overwritten before they went) or filler */
    bool gapped;              /* samples were skipped since the last frame: the next one says so (flag 1) */
    double freq_hz, pre_s, gain;
    double fs;                /* bursts: the wideband rate, for a record's sc */
    /* tune: a trigger or rx outside the window waits for its own tune, then runs again (autotune) */
    bool autotune;
    bool raw_b;     /* a bursts stream on a raw capture: the capture, then its bursts, envelope and ramps from it */
    int raw_phase;  /* a raw capture: 0 waiting its turn, 1 being made, 2 going out */
    double raw_secs, raw_since, raw_fs, raw_center; /* raw_fs 0: the receiver's rate; raw_center NAN: where it is */
    double raw_gain;                                /* NAN: the receiver's gain */
    int raw_port;                                   /* the receive port it's from: 1 the receiver's own */
    bool raw_ready;                                 /* its ready said (once its samples are being taken) */
    double rdy_fs, rdy_center;                      /* the ready's rate and center, where the receiver doesn't say */
    char *mbuf;                                     /* measure: its next output, on its way to out */
    bool meas_iq;                                   /* measure: a capture's samples going out (sc to sc_end) */
    rdof_bl_raw_t raw;
    bool rerun; /* came while a retune restarted the receiver: runs again once it's done */
    /* run */
    job_t *job;
    trig_t *trig;
    struct envx *ex;          /* bursts with "envelope": its segments waiting for their bursts, the figures */
    struct sigtx *stx;        /* tx */
    bool in_eof;              /* the client shut its sending side (a tx stream's end): nothing more is read */
    bool tx_wait;             /* a tx request held back (a retune first): its stream waits unread, not dropped */
    uint8_t *held;            /* tx_wait: the stream's bytes that came in the request line's read, for the job */
    size_t nheld;
    char tail[64];            /* a line after a run's, listen's or bursts' request ({"op":"end"}) */
    int tn;
    bool stop_early;          /* {"op":"end"} came while a retune held the request back: it ends as it starts */
    struct sigrx *srx;        /* rx */
} conn_t;

typedef struct {
    bool used;
    char id[12];
    char label[48];
    int conn;                 /* the session request's connection */
    double since;
    double expect_s;
    double claims[RDOF_BL_CLAIMS];
    int cports[RDOF_BL_CLAIMS]; /* each claim's receive port (1 or 2) */
    int nclaims;
    int hold;                 /* the modem hold's id, 0 none */
    double hold_since, hold_expect;
} session_t;

/* A receive port's tune (the tune op, or a trigger's or rx's own): the session it's for (-1 none); a trigger's or rx's
 * own ends with its connection (conn, -1: the session's, from the tune op); the connection waiting for it to apply; a
 * tune (1) or an untune (2) asked and not applied yet; a tune in force; the owner went while its tune was being
 * applied; the center when it was asked (a port 1 tune that moved it moved port 2's window too). */
typedef struct {
    int sess, conn, wait, retuning;
    bool tuned, untune_after;
    double ms_until;          /* an armed responder's (mssim) tune, held until then or its disarm; 0 none (port 1) */
    double since;
    double center0;
    int ports0;               /* and the ports it heard on (a switch of them moved both ports' windows too) */
    bool revert_wait;         /* port 1: its tune ended, and its going back to one port waits for port 2's users */
    /* the taps it asked for (-1: as they were); adding: a request's tap being added to another request's tune (its
     * taps before it in ntaps0), the window as it is */
    double taps_hz[RDOF_BL_TAPS];
    int ntaps, ntaps0;
    bool adding;
} tune_t;

struct rdof_bl {
    rdof_bl_platform_t p;
    pthread_mutex_t mu;
    conn_t c[RDOF_BL_CONNS];
    session_t s[RDOF_BL_SESSIONS];
    unsigned next_id;
    long next_seq;
    int holder;               /* the modem: a session's hold (its index), -1 none */
    rdof_bl_freq_t f[RDOF_BL_FREQS];
    int nf;
    /* the burst queue, under its own lock: the DSP's rdof_bl_burst never waits for mu, which a tick holds while a
     * trigger cuts its channel from the history (an envelope's 0.5 s of input on a W12 stalled the DSP a burst, and
     * its input ring overflowed) */
    pthread_mutex_t qmu;
    rdof_bl_burst_t q[RDOF_BL_BURSTQ];
    int qh, qn;
    long qdrops;
    volatile int n_bursts, n_iq;
    tune_t tn[2];             /* each receive port's tune: [rx_port - 1] */
    /* the request parser */
    int tx_conn;              /* the run transmitting now, -1 none */
    rdof_jnode_t nodes[NODES];
    char *strbuf;
    char ms_out[7900]; /* op_mssim's and op_site's reply (off the server thread's stack) */
    rdof_jdoc_t doc;
    int8_t iq[RDOF_BL_IQ_CHUNK * 2] __attribute__((aligned(4)));
    int raw_conn;              /* a raw capture's connection + 1, 0 none */
    char tmp[8192];
    char bdec[1200], bline[2048]; /* a burst record (under the lock: off the server thread's stack) */
    /* an envelope's segment record, its lists, the summary's part (the same) */
    char env_rec[2600], env_scs[600], env_ts[900], env_steps[400], env_sum[1400];
    char info_line[RDOF_BL_OUT / 2]; /* info and status replies */
    double burst_tol_ppm; /* the window's ppm_tol as tick_bursts last saw it (0: not known) */
    struct ig *ig;        /* the ipgw op's gateway, NULL: none armed */
    rdof_bl_udp_t udp;    /* its socket (the server's) */
    rdof_bl_route_t route; /* the platform's route of radio_net (the ipgw op, mode routed) */
};

static void lock(rdof_bl_t *bl) { pthread_mutex_lock(&bl->mu); }
static void unlock(rdof_bl_t *bl) { pthread_mutex_unlock(&bl->mu); }

/* ── output ───────────────────────────────────────────────────────────────── */

static size_t room(const conn_t *c) { return c->ocap - c->ol; }

/* The output is a ring: ol bytes from oh, wrapping at ocap. Moving what's held to the front when the end was reached
 * cost up to a megabyte's memmove for each chunk once a trigger's client fell behind: on a W12, core 0 time the line
 * thread and the Wi-Fi needed. */
static bool put_bytes(conn_t *c, const void *b, size_t n)
{
    if (n > room(c))
        return false;
    size_t at = c->oh + c->ol;
    if (at >= c->ocap)
        at -= c->ocap;
    const size_t first = c->ocap - at < n ? c->ocap - at : n;
    memcpy(c->out + at, b, first);
    memcpy(c->out, (const uint8_t *)b + first, n - first);
    c->ol += n;
    return true;
}

/* The first n bytes held, in order */
static void out_peek(const conn_t *c, uint8_t *dst, size_t n)
{
    const size_t first = c->ocap - c->oh < n ? c->ocap - c->oh : n;
    memcpy(dst, c->out + c->oh, first);
    memcpy(dst + first, c->out, n - first);
}

/* A line (the newline added); false when it didn't fit. */
static bool emit(rdof_bl_t *bl, conn_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(bl->tmp, sizeof bl->tmp - 1, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof bl->tmp - 1)
        return false;
    bl->tmp[n++] = '\n';
    return put_bytes(c, bl->tmp, (size_t)n);
}

/* A JSON string's text (quotes added) into out. */
static void jstr(const char *s, char *out, size_t cap)
{
    size_t k = 0;
    if (cap < 3) {
        if (cap)
            out[0] = 0;
        return;
    }
    out[k++] = '"';
    for (; *s && k + 7 < cap; s++) {
        const unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\')
            out[k++] = '\\', out[k++] = (char)ch;
        else if (ch < 0x20)
            k += (size_t)snprintf(out + k, cap - k, "\\u%04x", ch);
        else
            out[k++] = (char)ch;
    }
    out[k++] = '"';
    out[k] = 0;
}

static void fail(rdof_bl_t *bl, conn_t *c, const char *code, const char *fmt, ...)
{
    char msg[256], q[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    jstr(msg, q, sizeof q);
    emit(bl, c, "{\"error\":%s,\"code\":\"%s\"}", q, code);
    c->state = C_DONE;
}

static bool tuned_for_other(const rdof_bl_t *bl, const conn_t *c);
static void fail_tuned(rdof_bl_t *bl, conn_t *c, double mhz);
static void outside(rdof_bl_t *bl, conn_t *c, int root, double mhz, const rdof_bl_window_t *w, double now);

/* ── frequencies ──────────────────────────────────────────────────────────── */

static void refresh_freqs(rdof_bl_t *bl)
{
    bl->nf = bl->p.freqs ? bl->p.freqs(bl->p.ctx, bl->f, RDOF_BL_FREQS) : 0;
    if (bl->nf < 0)
        bl->nf = 0;
}

/* A receive port as a request has it: 2, or 1 (0, not asked, is 1) */
static int port_of(int p) { return p == 2 ? 2 : 1; }
static int cport(const conn_t *c) { return port_of(c->port); }
/* The receive ports the receiver hears on now */
static int live_ports(const rdof_bl_window_t *w) { return w->ports >= 2 ? 2 : 1; }
/* A request reading the window (its bursts, its history) */
static bool on_window(const conn_t *c)
{
    return c->op == OP_BURSTS || c->op == OP_LISTEN || c->op == OP_CAPTURE || c->op == OP_TRIGGER || c->op == OP_RX;
}

/* The listed frequency at mhz on receive port `port` (1: the receiver's own, and the TX frequencies), -1 none */
static int freq_on(const rdof_bl_t *bl, double mhz, int port)
{
    for (int i = 0; i < bl->nf; i++)
        if (port_of(bl->f[i].rx_port) == port_of(port) && fabs(bl->f[i].freq_hz - mhz * 1e6) < 100.0)
            return i;
    return -1;
}

static int freq_index(const rdof_bl_t *bl, double mhz) { return freq_on(bl, mhz, 1); }

/* The bench may transmit at mhz: a listed frequency with TX, or in one of its bands. */
static bool tx_ok(const rdof_bl_t *bl, double mhz)
{
    if (!isfinite(mhz))
        return false;
    const int k = freq_index(bl, mhz);
    if (k >= 0 && (bl->f[k].caps & RDOF_BL_CAP_TX))
        return true;
    double b[RDOF_BL_TX_BANDS][2];
    const int n = bl->p.tx_bands ? bl->p.tx_bands(bl->p.ctx, b, RDOF_BL_TX_BANDS) : 0;
    const double hz = round(mhz * 1e6);
    for (int i = 0; i < n; i++)
        if (hz >= b[i][0] && hz <= b[i][1])
            return true;
    return false;
}

static unsigned cap_bit(const char *s)
{
    if (!strcmp(s, "rx"))
        return RDOF_BL_CAP_RX;
    if (!strcmp(s, "dmr"))
        return RDOF_BL_CAP_DMR;
    if (!strcmp(s, "iq"))
        return RDOF_BL_CAP_IQ;
    if (!strcmp(s, "tx") || !strcmp(s, "sdr_tx") || !strcmp(s, "mmdvm_tx"))
        return RDOF_BL_CAP_TX;
    return 0;
}

/* The caps as the daemon names them, into out. sdr_tx: the SDR front end transmits there, not only a modem. */
static void caps_json(unsigned caps, bool sdr_tx, char *out, size_t cap)
{
    size_t k = (size_t)snprintf(out, cap, "[");
    static const char *const names[] = {"rx", "dmr", "iq", "mmdvm_tx"};
    bool first = true;
    for (int i = 0; i < 4 && k < cap; i++)
        if (caps & (1u << i)) {
            k += (size_t)snprintf(out + k, cap - k, "%s\"%s\"", first ? "" : ",", names[i]);
            first = false;
            if (i == 3 && sdr_tx && k < cap)
                k += (size_t)snprintf(out + k, cap - k, ",\"sdr_tx\"");
        }
    if (k < cap)
        snprintf(out + k, cap - k, "]");
}

/* The session that claimed freq (MHz) on receive port `port`, or on any port (0: a transmission's, which both ports
 * hear), -1 none. */
static int claimed_by(const rdof_bl_t *bl, double mhz, int port)
{
    for (int s = 0; s < RDOF_BL_SESSIONS; s++)
        if (bl->s[s].used)
            for (int k = 0; k < bl->s[s].nclaims; k++)
                if (fabs(bl->s[s].claims[k] - mhz) < 1e-4 && (!port || port_of(bl->s[s].cports[k]) == port_of(port)))
                    return s;
    return -1;
}

/* ── sessions ─────────────────────────────────────────────────────────────── */

static int session_find(const rdof_bl_t *bl, const char *id)
{
    if (!id || !id[0])
        return -1;
    for (int s = 0; s < RDOF_BL_SESSIONS; s++)
        if (bl->s[s].used && !strcmp(bl->s[s].id, id))
            return s;
    return -1;
}

static void tune_end(rdof_bl_t *bl, int port, double now);
static void op_ipgw(rdof_bl_t *bl, conn_t *c, int ci, int root, double now);

static void session_end(rdof_bl_t *bl, int s, const char *why, double now)
{
    session_t *ss = &bl->s[s];
    if (!ss->used)
        return;
    if (bl->holder == s)
        bl->holder = -1;
    for (int p = 1; p <= 2; p++)
        if (bl->tn[p - 1].sess == s) /* its tune: the settings again */
            tune_end(bl, p, now);
    for (int i = 0; i < RDOF_BL_CONNS; i++) { /* its waits and streams go with it */
        conn_t *c = &bl->c[i];
        if (c->state == C_ACTIVE && c->sess == s && c->op != OP_SESSION)
            fail(bl, c, "refused", "the session %s ended (%s)", ss->id, why);
    }
    const int sc = ss->conn;
    memset(ss, 0, sizeof *ss);
    if (sc >= 0 && bl->c[sc].state == C_ACTIVE && bl->c[sc].op == OP_SESSION) {
        emit(bl, &bl->c[sc], "{\"ended\":\"%s\"}", why);
        bl->c[sc].state = C_DONE;
    }
}

/* ── the engine ───────────────────────────────────────────────────────────── */

rdof_bl_t *rdof_bl_new(const rdof_bl_platform_t *p)
{
    rdof_bl_t *bl = RDOF_BL_CALLOC(1, sizeof *bl);
    if (!bl)
        return NULL;
    bl->p = *p;
    pthread_mutex_init(&bl->mu, NULL);
    pthread_mutex_init(&bl->qmu, NULL);
    bl->holder = -1;
    bl->tx_conn = -1;
    for (int p = 0; p < 2; p++)
        bl->tn[p].sess = bl->tn[p].conn = bl->tn[p].wait = -1;
    bl->next_id = 1;
    bl->strbuf = RDOF_BL_MALLOC(RDOF_BL_LINE_MAX + 64);
    if (!bl->strbuf) {
        pthread_mutex_destroy(&bl->mu);
        pthread_mutex_destroy(&bl->qmu);
        free(bl);
        return NULL;
    }
    for (int s = 0; s < RDOF_BL_SESSIONS; s++)
        bl->s[s].conn = -1;
    return bl;
}

/* ── a channel's own outputs (chsrc_t) ── */

/* Opens the channel freq_hz is in, off_hz where its carrier truly shows: false when there's none (or no memory) */
static bool chsrc_open(rdof_bl_t *bl, chsrc_t *s, int port, double freq_hz, double off_hz, double fs,
                       double seconds, double bw)
{
    *s = (chsrc_t){.h = -1, .off_hz = off_hz, .fs = fs, .bw = bw};
    s->in = bl->p.ch_read_run ? NULL : RDOF_BL_MALLOC(sizeof *s->in * CHS_MAX); /* the run comes straight into y */
    s->y = RDOF_BL_MALLOC(sizeof(float) * 2 * CHS_MAX);
    s->at = RDOF_BL_MALLOC(sizeof(uint64_t) * CHS_MAX);
    s->fill = RDOF_BL_MALLOC(sizeof(bool) * CHS_MAX);
    if ((!s->in && !bl->p.ch_read_run) || !s->y || !s->at || !s->fill)
        return false;
    int (*open)(void *, double, double, double, double *) = port == 2 ? bl->p.ch_open2 : bl->p.ch_open;
    s->h = open ? open(bl->p.ctx, freq_hz, off_hz, seconds, &s->bw) : -1;
    return s->h >= 0;
}

static void chsrc_close(rdof_bl_t *bl, chsrc_t *s)
{
    if (s->h >= 0)
        bl->p.ch_close(bl->p.ctx, s->h);
    free(s->in), free(s->y), free(s->at), free(s->fill);
    s->in = NULL, s->y = NULL, s->at = NULL, s->fill = NULL, s->h = -1;
}

static void chsrc_span(rdof_bl_t *bl, const chsrc_t *s, uint64_t *oldest, uint64_t *next)
{
    rdof_bl_chs_t probe;
    bl->p.ch_read(bl->p.ctx, s->h, UINT64_MAX, &probe, 0, oldest, next);
}

/* The mixer's phasor for the instant at wideband sample sc, its channelizer at nco_hz: the carrier at off_hz shows at
 * off_hz - nco_hz, back to 0 Hz, the phase carried over the time between. */
static inline void chs_turn(chsrc_t *s, uint64_t sc, float nco_hz)
{
    const uint64_t dsc = s->started ? sc - s->last_sc : 0;
    if (s->started && dsc == s->dsc && nco_hz == s->nco_hz && s->k < CHS_RESYNC) {
        const float r = s->pr * s->rr - s->pq * s->rq, q = s->pr * s->rq + s->pq * s->rr;
        s->pr = r, s->pq = q, s->k++;
    } else { /* the exact phase: the steps so far, then this one */
        if (s->started) {
            s->ph = fmod(s->ph + s->k * s->step, 2 * M_PI);
            s->step = -2 * M_PI * (s->off_hz - nco_hz) * (double)dsc / s->fs;
            s->ph = fmod(s->ph + s->step, 2 * M_PI);
        }
        s->dsc = dsc, s->nco_hz = nco_hz, s->k = 0;
        s->pr = (float)cos(s->ph), s->pq = (float)sin(s->ph);
        s->rr = (float)cos(s->step), s->rq = (float)sin(s->step);
    }
    s->started = true, s->last_sc = sc;
}

/* Its instants from wideband sample sc on, up to n (at most CHS_MAX), into s->y mixed to the true frequency, s->at
 * and s->fill; *filler: how many are filler. How many (0 none yet). */
static long chsrc_read(rdof_bl_t *bl, chsrc_t *s, uint64_t sc, long n, long *filler, uint64_t *oldest,
                       uint64_t *next)
{
    float *y = s->y;
    uint64_t *at = s->at;
    n = n < CHS_MAX ? n : CHS_MAX;
    *filler = 0;
    if (bl->p.ch_read_run) { /* one even run, straight into y */
        uint64_t sc0 = 0;
        uint32_t step = 1;
        float nco = 0;
        long nf = 0;
        const long got = bl->p.ch_read_run(bl->p.ctx, s->h, sc, y, s->fill, n, &sc0, &step, &nco, &nf, oldest, next);
        if (got <= 0)
            return got;
        if (!nf)
            memset(s->fill, 0, (size_t)got);
        *filler = nf;
        uint64_t x = sc0;
        for (long i = 0; i < got; i++, x += step) {
            chs_turn(s, x, nco);
            const float pr = s->pr, pq = s->pq, xi = y[2 * i], xq = y[2 * i + 1];
            y[2 * i] = xi * pr - xq * pq;
            y[2 * i + 1] = xi * pq + xq * pr;
            at[i] = x;
        }
        return got;
    }
    const long got = bl->p.ch_read(bl->p.ctx, s->h, sc, s->in, n, oldest, next);
    for (long i = 0; i < got; i++) {
        const rdof_bl_chs_t *x = &s->in[i];
        chs_turn(s, x->sc, x->nco_hz);
        const float pr = s->pr, pq = s->pq;
        y[2 * i] = x->i * pr - x->q * pq;
        y[2 * i + 1] = x->i * pq + x->q * pr;
        at[i] = x->sc;
        s->fill[i] = x->filler;
        *filler += x->filler;
    }
    return got;
}

static void trig_free(trig_t *t);
struct envx;
static bool env_open(rdof_bl_t *bl, conn_t *c, int root, const rdof_bl_window_t *w, double now, bool raw);
static void op_bursts_raw(rdof_bl_t *bl, conn_t *c, int root, double now);
static void envx_free(struct envx *x);
static void raw_release(rdof_bl_t *bl, int ci);
static void op_measure(rdof_bl_t *bl, conn_t *c, double now);
/* A trigger's end: its channel closed (ch_open's), then freed */
static void trig_end(rdof_bl_t *bl, trig_t *t)
{
    if (t)
        chsrc_close(bl, &t->cs);
    trig_free(t);
}
/* The trigger's source's oldest sample and next one: the history's, or its channel's */
static void trig_span(rdof_bl_t *bl, const trig_t *t, uint64_t *oldest, uint64_t *next)
{
    int8_t probe[2];
    if (t->cs.h >= 0)
        chsrc_span(bl, &t->cs, oldest, next);
    else
        bl->p.iq_read(bl->p.ctx, t->port, UINT64_MAX, probe, 0, oldest, next);
}
static void trig_free(trig_t *t)
{
    if (t) {
        free(t->taps);
        free(t->dl);
        free(t->y);
        free(t->bf);
        free(t->ih);
        free(t->lines);
        free(t->snap);
        rdof_benv_free(t->env);
        rdof_bramp_free(t->ramp);
        free(t);
    }
}

void rdof_bl_free(rdof_bl_t *bl)
{
    if (!bl)
        return;
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        free(bl->c[i].out);
        free(bl->c[i].line);
        trig_end(bl, bl->c[i].trig);
        free(bl->c[i].ex);
    }
    free(bl->strbuf);
    free(bl->ig);
    pthread_mutex_destroy(&bl->mu);
    pthread_mutex_destroy(&bl->qmu);
    free(bl);
}

const char *rdof_bl_refusal(void)
{
    return "{\"error\":\"the bench has all its connections in use\",\"code\":\"busy\"}\n";
}

int rdof_bl_open(rdof_bl_t *bl, double now)
{
    lock(bl);
    int got = -1;
    for (int i = 0; i < RDOF_BL_CONNS && got < 0; i++) {
        conn_t *c = &bl->c[i];
        if (c->state != C_FREE)
            continue;
        uint8_t *out = c->out;
        size_t ocap = c->ocap;
        char *line = c->line;
        size_t lcap = c->lcap;
        memset(c, 0, sizeof *c);
        c->out = out, c->ocap = ocap;
        c->line = line, c->lcap = lcap;
        if (!c->out || c->ocap != RDOF_BL_OUT) {
            free(c->out);
            c->out = RDOF_BL_MALLOC(RDOF_BL_OUT);
            c->ocap = c->out ? RDOF_BL_OUT : 0;
        }
        if (!c->out)
            break;
        c->state = C_LINE;
        c->opened = now;
        c->sess = -1;
        c->ch = -1;
        got = i;
    }
    unlock(bl);
    return got;
}

static void request(rdof_bl_t *bl, int ci, double now);
static bool rerun_after_tune(rdof_bl_t *bl, conn_t *c);
static void job_end(rdof_bl_t *bl, conn_t *c);
static void stx_input(rdof_bl_t *bl, conn_t *c, const uint8_t *b, size_t n);
static size_t stx_room(const conn_t *c);
static bool stx_input_end(conn_t *c);
static void sig_end(rdof_bl_t *bl, conn_t *c);
static double trig_utc(const rdof_bl_t *bl, uint64_t sc, double now, uint64_t next, double fs);
static void tail_input(rdof_bl_t *bl, conn_t *c, const char *b, size_t n, double now);

void rdof_bl_input(rdof_bl_t *bl, int ci, const char *data, size_t n, double now)
{
    if (ci < 0 || ci >= RDOF_BL_CONNS)
        return;
    lock(bl);
    conn_t *c = &bl->c[ci];
    size_t i = 0;
    for (; i < n && c->state == C_LINE; i++) {
        if (data[i] == '\n') {
            if (c->line)
                c->line[c->ln] = 0;
            if (c->overlong)
                fail(bl, c, "bad_request", "the request is longer than %d bytes", RDOF_BL_LINE_MAX - 1);
            else if (!c->ln)
                fail(bl, c, "bad_request", "an empty request");
            else
                request(bl, ci, now);
        } else if (c->ln + 1 < c->lcap) {
            c->line[c->ln++] = data[i];
        } else if (c->lcap < RDOF_BL_LINE_MAX) {
            const size_t nc = c->lcap ? (c->lcap * 4 > RDOF_BL_LINE_MAX ? RDOF_BL_LINE_MAX : c->lcap * 4) : RDOF_BL_LINE;
            char *p = RDOF_BL_REALLOC(c->line, nc);
            if (!p) {
                c->overlong = true;
                continue;
            }
            c->line = p, c->lcap = nc;
            c->line[c->ln++] = data[i];
        } else {
            c->overlong = true;
        }
    }
    /* After the request only a tx op's stream counts (the rest is dropped); closing is what counts. */
    if (i < n && c->stx) {
        stx_input(bl, c, (const uint8_t *)data + i, n - i);
    } else if (i < n && c->tx_wait && (c->rerun || c->autotune)) { /* the stream's first bytes, kept for the job */
        uint8_t *h = RDOF_BL_REALLOC(c->held, c->nheld + (n - i));
        if (h) {
            memcpy(h + c->nheld, data + i, n - i);
            c->held = h, c->nheld += n - i;
        }
    }
    else if (i < n && c->state == C_ACTIVE && (c->op == OP_RUN || c->op == OP_BURSTS || c->op == OP_LISTEN ||
                                               c->op == OP_CAPTURE || c->op == OP_RAW || c->op == OP_MEASURE ||
                                               c->rerun || c->autotune))
        tail_input(bl, c, data + i, n - i, now);
    unlock(bl);
}

bool rdof_bl_input_end(rdof_bl_t *bl, int ci, double now)
{
    if (ci < 0 || ci >= RDOF_BL_CONNS)
        return false;
    lock(bl);
    const bool on = stx_input_end(&bl->c[ci]);
    unlock(bl);
    if (!on)
        rdof_bl_closed(bl, ci, now);
    return on;
}

size_t rdof_bl_input_room(rdof_bl_t *bl, int ci)
{
    if (ci < 0 || ci >= RDOF_BL_CONNS)
        return 0;
    lock(bl);
    const size_t n = stx_room(&bl->c[ci]);
    unlock(bl);
    return n;
}

void rdof_bl_closed(rdof_bl_t *bl, int ci, double now)
{
    if (ci < 0 || ci >= RDOF_BL_CONNS)
        return;
    lock(bl);
    conn_t *c = &bl->c[ci];
    if (c->op == OP_SESSION && c->sess >= 0 && bl->s[c->sess].conn == ci) {
        bl->s[c->sess].conn = -1;
        session_end(bl, c->sess, "closed", now);
    }
    if (c->op == OP_BURSTS || c->op == OP_LISTEN)
        bl->n_bursts--;
    if (c->op == OP_CAPTURE || c->op == OP_TRIGGER || (c->op == OP_BURSTS && c->ex))
        bl->n_iq--;
    if (c->job)
        job_end(bl, c); /* a transmission unkeys */
    for (int p = 1; p <= 2; p++) {
        tune_t *T = &bl->tn[p - 1];
        if (T->conn == ci) { /* a trigger's or rx's own tune: kept for a request that reads that window now (its
                                tap shared, as a request sent at once after it finds it), else ended */
            int heir = -1;
            for (int i = 0; heir < 0 && i < RDOF_BL_CONNS; i++)
                if (i != ci && bl->c[i].state == C_ACTIVE && on_window(&bl->c[i]) && cport(&bl->c[i]) == p &&
                    bl->c[i].sess < 0 && !T->retuning)
                    heir = i;
            if (heir >= 0)
                T->conn = heir;
            else
                tune_end(bl, p, now);
        }
        if (T->wait == ci)
            T->wait = -1;
    }
    c->autotune = c->rerun = false;
    free(c->held);
    c->held = NULL, c->nheld = 0;
    c->raw_b = false;
    if (c->op == OP_RX)
        bl->n_iq--;
    raw_release(bl, ci);
    free(c->mbuf);
    c->mbuf = NULL;
    sig_end(bl, c);
    trig_end(bl, c->trig);
    c->trig = NULL;
    envx_free(c->ex);
    c->ex = NULL;
    c->state = C_FREE;
    c->op = OP_NONE;
    c->ol = c->oh = 0;
    if (c->ocap > RDOF_BL_OUT) { /* a capture's big buffer goes back */
        free(c->out);
        c->out = NULL, c->ocap = 0;
    }
    unlock(bl);
}

size_t rdof_bl_output(rdof_bl_t *bl, int ci, uint8_t *buf, size_t cap)
{
    if (ci < 0 || ci >= RDOF_BL_CONNS)
        return 0;
    lock(bl);
    conn_t *c = &bl->c[ci];
    size_t n = c->ol < cap ? c->ol : cap;
    out_peek(c, buf, n);
    c->oh += n, c->ol -= n;
    if (c->oh >= c->ocap)
        c->oh -= c->ocap;
    if (!c->ol)
        c->oh = 0;
    unlock(bl);
    return n;
}

bool rdof_bl_finished(rdof_bl_t *bl, int ci)
{
    if (ci < 0 || ci >= RDOF_BL_CONNS)
        return true;
    lock(bl);
    const bool done = bl->c[ci].state == C_DONE && bl->c[ci].ol == 0;
    unlock(bl);
    return done;
}

bool rdof_bl_wants_bursts(const rdof_bl_t *bl) { return bl && bl->n_bursts > 0; }
bool rdof_bl_wants_iq(const rdof_bl_t *bl) { return bl && bl->n_iq > 0; }

int rdof_bl_modem_wanted(rdof_bl_t *bl)
{
    if (!bl)
        return 0;
    /* never waits: the engine holds its lock while it sets a job up (a source rendered: 45-61 ms on a Pluto), and the
       caller is a transmit loop with 30 ms of lead (2026-12-08) */
    if (pthread_mutex_trylock(&bl->mu))
        return -1;
    bool w = bl->holder >= 0;
    for (int i = 0; i < RDOF_BL_CONNS && !w; i++)
        w = bl->c[i].state == C_ACTIVE && bl->c[i].wait == W_MODEM;
    unlock(bl);
    return w;
}

void rdof_bl_burst(rdof_bl_t *bl, const rdof_bl_burst_t *b)
{
    if (!bl || bl->n_bursts <= 0)
        return;
    pthread_mutex_lock(&bl->qmu);
    if (bl->qn == RDOF_BL_BURSTQ) {
        bl->qdrops++;
    } else {
        bl->q[(bl->qh + bl->qn) % RDOF_BL_BURSTQ] = *b;
        bl->qn++;
    }
    pthread_mutex_unlock(&bl->qmu);
}

/* ── requests ─────────────────────────────────────────────────────────────── */

static int jget(rdof_bl_t *bl, int root, const char *key) { return rdof_jget(&bl->doc, root, key); }

/* The request has key, and not as null (a client's unset option). */
static bool jhas(rdof_bl_t *bl, int root, const char *key)
{
    const rdof_jnode_t *n = rdof_jnode(&bl->doc, jget(bl, root, key));
    return n && n->type != RDOF_JNULL;
}

static double jnum(rdof_bl_t *bl, int root, const char *key, double dflt)
{
    const rdof_jnode_t *n = rdof_jnode(&bl->doc, jget(bl, root, key));
    return n && n->type == RDOF_JNUM ? n->num : dflt;
}

static bool jbool(rdof_bl_t *bl, int root, const char *key)
{
    const rdof_jnode_t *n = rdof_jnode(&bl->doc, jget(bl, root, key));
    return n && ((n->type == RDOF_JBOOL && n->b) || (n->type == RDOF_JNUM && n->num != 0));
}

static const char *jstrv(rdof_bl_t *bl, int root, const char *key)
{
    const rdof_jnode_t *n = rdof_jnode(&bl->doc, jget(bl, root, key));
    return n && n->type == RDOF_JSTR ? n->str : NULL;
}

/* The receive ports a raw capture can be from: the receiver's own, and the front end's others. */
static int raw_ports(rdof_bl_t *bl)
{
    const int n = bl->p.raw_start && bl->p.raw_ports ? bl->p.raw_ports(bl->p.ctx) : 1;
    return n > 1 ? n : 1;
}

static void get_window(rdof_bl_t *bl, rdof_bl_window_t *w);

/* A wideband history to cut from now: the platform's iq_read, while the window has one */
static bool has_wide(rdof_bl_t *bl)
{
    if (!bl->p.iq_read)
        return false;
    rdof_bl_window_t w;
    get_window(bl, &w);
    return !w.no_wide;
}

/* A request's "rx_port" (bench-api.md 14.2), into c->port: 1, the receiver's own port, when it isn't given; 2, the
 * front end's second: a raw capture's on a front end that has one, with a "gain" to fix it at; any receive op's while
 * the receiver hears on both. 0: refused, and said. */
static int req_rx_port(rdof_bl_t *bl, conn_t *c, int root, bool raw)
{
    c->port = 1;
    if (!jhas(bl, root, "rx_port"))
        return 1;
    const double v = jnum(bl, root, "rx_port", NAN);
    if (v != 1 && v != 2) {
        fail(bl, c, "bad_request", "rx_port is 1 or 2");
        return 0;
    }
    if (v == 1)
        return 1;
    rdof_bl_window_t w;
    get_window(bl, &w);
    if (raw_ports(bl) < 2 && live_ports(&w) < 2 && w.ports_max < 2) {
        fail(bl, c, "unsupported", "rx_port 2: this bench's front end has one receive port");
        return 0;
    }
    if (!raw && live_ports(&w) < 2) {
        fail(bl, c, "unsupported", "rx_port 2: the receiver hears on its own port alone now (%s mode); a raw capture "
             "(\"raw\": true) can take port 2%s", w.mode ? w.mode : "single",
             w.ports_max >= 2 ? ", and a tune with \"ports\": [1, 2] hears on both" : "");
        return 0;
    }
    if (raw && !isfinite(jnum(bl, root, "gain", NAN))) {
        fail(bl, c, "bad_request", "rx_port 2 needs gain (dB): its capture runs at a fixed gain");
        return 0;
    }
    c->port = 2;
    return 2;
}

/* A transmit request's "tx_port" (bench-api.md 14.2), into c->txport: 1 when it isn't given, 2 on a front end with a
 * second transmit port. Returns it, or 0 with the request failed. */
static int req_tx_port(rdof_bl_t *bl, conn_t *c, int root)
{
    c->txport = 1;
    if (!jhas(bl, root, "tx_port"))
        return 1;
    const double v = jnum(bl, root, "tx_port", NAN);
    if (v != 1 && v != 2) {
        fail(bl, c, "bad_request", "tx_port is 1 or 2");
        return 0;
    }
    if (v == 2) {
        rdof_bl_window_t w;
        get_window(bl, &w);
        if (w.tx_ports < 2 || !bl->p.tx_port) {
            fail(bl, c, "unsupported", "tx_port 2: this bench's transmitter has one port");
            return 0;
        }
    }
    c->txport = (int)v;
    return c->txport;
}

/* the port the next open keys on: the request's */
static void set_tx_port(rdof_bl_t *bl, const conn_t *c)
{
    if (bl->p.tx_port)
        bl->p.tx_port(bl->p.ctx, c && c->txport == 2 ? 2 : 1);
}

/* A gain for a record: dB, or null when it isn't known */
static const char *gain_json(double db, char *out, size_t cap)
{
    if (isfinite(db))
        snprintf(out, cap, "%.1f", db);
    else
        snprintf(out, cap, "null");
    return out;
}

/* A raw capture's largest I or Q against the ADC's full scale, dB (0: at the rails), or null when it wasn't measured */
static const char *peak_json(const rdof_bl_raw_t *r, char *out, size_t cap)
{
    if (r->peak > 0 && r->full_scale > 0)
        snprintf(out, cap, "%.2f", 20 * log10((double)r->peak / r->full_scale));
    else
        snprintf(out, cap, "null");
    return out;
}

/* A raw capture's port as it was made: the receiver's word, where it gave one; else the one asked */
static int raw_port_used(const conn_t *c) { return c->raw.rx_port > 0 ? c->raw.rx_port : c->raw_port; }

/* The request's session ("session" may be absent: -1; an unknown one fails the request). */
static bool req_session(rdof_bl_t *bl, conn_t *c, int root, bool required)
{
    const char *id = jstrv(bl, root, "session");
    c->sess = session_find(bl, id);
    if (c->sess < 0 && (required || (id && id[0]))) {
        if (id && id[0])
            fail(bl, c, "bad_request", "no session %s here", id);
        else
            fail(bl, c, "bad_request", "this needs a session");
        return false;
    }
    return true;
}

/* The window's crystal correction, as JSON members: the crystal's error, where it came from, and what's left of it in
 * the samples' LO and sample clock. */
/* The tolerance at f Hz: how far a frequency or cfo reported there may be off for the crystal's (null: not known) */
static void put_tol_hz(char *out, size_t cap, const rdof_bl_window_t *w, double f)
{
    if (w->ppm_tol > 0)
        snprintf(out, cap, "%.1f", fabs(f) * w->ppm_tol * 1e-6);
    else
        snprintf(out, cap, "null");
}

/* The crystal correction's fields; with f (Hz, 0: none), freq_tol_hz there */
static void put_ppm_at(char *out, size_t cap, const rdof_bl_window_t *w, double f)
{
    char tol[24] = "null", ref[24] = "null", at[48] = "";
    if (w->ppm_tol > 0)
        snprintf(tol, sizeof tol, "%.3f", w->ppm_tol);
    if (w->ppm_ref)
        snprintf(ref, sizeof ref, "\"%s\"", w->ppm_ref);
    if (f > 0) {
        char hz[24];
        put_tol_hz(hz, sizeof hz, w, f);
        snprintf(at, sizeof at, ",\"freq_tol_hz\":%s", hz);
    }
    snprintf(out, cap, "\"ppm\":%.3f,\"ppm_source\":\"%s\",\"ppm_tol\":%s,\"ppm_ref\":%s,\"lo_ppm\":%.3f,"
             "\"fs_ppm\":%.3f%s,\"ppm_trusted\":%s,\"ppm_held\":%s,\"ppm_settled\":%s", w->ppm,
             w->ppm_source ? w->ppm_source : "none", tol, ref, w->lo_ppm, w->fs_ppm, at, w->ppm_trusted ? "true" : "false",
             w->ppm_held ? "true" : "false", w->ppm_settled ? "true" : "false");
}

static void put_ppm(char *out, size_t cap, const rdof_bl_window_t *w) { put_ppm_at(out, cap, w, 0); }

/* The platform's window, with what it doesn't know yet (NAN) as 0: JSON has no NaN. */
static void get_window(rdof_bl_t *bl, rdof_bl_window_t *w)
{
    memset(w, 0, sizeof *w);
    if (bl->p.window)
        bl->p.window(bl->p.ctx, w);
    if (w->ports < 2)
        w->gain2_db = NAN, w->agc2 = false, w->taps2_free = 0;
    double *v[] = {&w->center_hz, &w->fs, &w->lo_hz, &w->hi_hz, &w->gain_db, &w->dc_guard_hz, &w->ppm, &w->lo_ppm,
                   &w->fs_ppm, &w->iq_scale_db, &w->ppm_tol, &w->die_c};
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++)
        if (!isfinite(*v[i]))
            *v[i] = 0;
}

/* The window as receive port `port` hears it: port 2's gain and AGC in place of port 1's */
static void get_window_on(rdof_bl_t *bl, int port, rdof_bl_window_t *w)
{
    get_window(bl, w);
    if (port_of(port) == 2)
        w->gain_db = w->gain2_db, w->agc = w->agc2, w->taps_free = w->taps2_free;
}

static void put_window_on(rdof_bl_t *bl, int port, char *out, size_t cap)
{
    rdof_bl_window_t w;
    get_window_on(bl, port, &w);
    char pp[256];
    put_ppm(pp, sizeof pp, &w);
    if (!w.running || w.fs <= 0)
        snprintf(out, cap, "{\"enabled\":false}");
    else
        snprintf(out, cap,
                 "{\"enabled\":true,\"lo\":%.6f,\"hi\":%.6f,\"center\":%.6f,\"fs\":%.1f,\"gain\":%.1f,"
                 "\"dc_guard_khz\":%.1f,%s,\"tx_lo\":%.6f,\"tx_hi\":%.6f,\"tx_fs\":%.1f,\"tx_reach_hz\":%.0f}",
                 w.lo_hz / 1e6, w.hi_hz / 1e6, w.center_hz / 1e6, w.fs, w.gain_db, w.dc_guard_hz / 1e3, pp,
                 w.tx_lo_hz / 1e6, w.tx_hi_hz / 1e6, w.tx_fs, w.tx_reach_hz);
}

static void put_window(rdof_bl_t *bl, char *out, size_t cap) { put_window_on(bl, 1, out, cap); }

static double expect_left(const rdof_bl_t *bl, double now)
{
    if (bl->holder < 0)
        return 0;
    const session_t *s = &bl->s[bl->holder];
    const double left = s->hold_expect > 0 ? s->hold_expect - (now - s->hold_since) : 30.0;
    return left > 0 ? left : 0;
}

/* Why this hardware can't do a kind of job at all (NULL: it can). */
static const char *cannot(const rdof_bl_t *bl, const char *what)
{
    return bl->p.cannot ? bl->p.cannot(bl->p.ctx, what) : NULL;
}

/* A job's noise (noise_bw, cn_db or noise_dbm, noise_offset_hz, noise_seed: section 14.6) into nz, none when it asks
 * none; alone: the noise mode's. false after the refusal: unsupported where the transmitter adds none, bad_request
 * for the fields. */
static bool noise_of(rdof_bl_t *bl, conn_t *c, int obj, double power_dbm, bool alone, rdof_bench_noise_t *nz)
{
    static const char *const KEYS[] = {"noise_bw", "cn_db", "noise_dbm", "noise_seed", "noise_offset_hz"};
    memset(nz, 0, sizeof *nz);
    bool asked = alone;
    for (int i = 0; i < 5 && !asked; i++)
        asked = jhas(bl, obj, KEYS[i]);
    if (!asked)
        return true;
    if (!bl->p.tx_noise || !BL_NOISE) {
        const char *no = cannot(bl, "noise");
        fail(bl, c, "unsupported", "noise: %s",
             no ? no : "this bench's transmitter adds no noise (that takes an SDR that sends complex baseband)");
        return false;
    }
#if BL_NOISE
    char why[200];
    if (!rdof_signoise_parse(&bl->doc, obj, power_dbm, alone, nz, why, sizeof why)) {
        fail(bl, c, "bad_request", "%s", why);
        return false;
    }
#endif
    return true;
}

/* A job's noise as JSON members (",\"noise_bw\":..."), "" with none. level: the carrier's dBm (alone: the noise's),
 * under the bench's max_dbm. */
/* The transmitter's health now (false: the platform doesn't say). */
static bool txh_get(rdof_bl_t *bl, rdof_bl_txhealth_t *h)
{
    memset(h, 0, sizeof *h);
    h->last_zeros_ago_s = NAN;
    return bl->p.tx_health && bl->p.tx_health(bl->p.ctx, h);
}

/* "tx_fault":{...}: what went wrong with the transmit stream since h0 (ok: nothing). */
static void txh_fault(rdof_bl_t *bl, const rdof_bl_txhealth_t *h0, char *out, size_t cap)
{
    rdof_bl_txhealth_t h;
    if (!txh_get(bl, &h)) {
        out[0] = 0;
        return;
    }
    const double z = h.zeros_s - h0->zeros_s;
    const long g = h.gaps - h0->gaps, d = h.dry - h0->dry, sl = h.slips - h0->slips;
    snprintf(out, cap, "\"tx_fault\":{\"ok\":%s,\"zeros_ms\":%.1f,\"gaps\":%ld,\"dry\":%ld,\"slips\":%ld}",
             g || d || sl || z > 0 ? "false" : "true", z > 0 ? 1e3 * z : 0.0, g, d, sl);
}

/* A run job took the transmitter (or a repeater's, an outbound's): its health from here on goes in the exit. */
static void txh_mark(rdof_bl_t *bl, job_t *J)
{
    if (!J->txh_on)
        J->txh_on = txh_get(bl, &J->txh0);
}

static void noise_json(rdof_bl_t *bl, const rdof_bench_power_t *p, char *out, size_t cap)
{
    out[0] = 0;
#if BL_NOISE
    double mk = 0, md = NAN;
    int pw = -1;
    if (bl->p.tx_limits)
        bl->p.tx_limits(bl->p.ctx, &mk, &md, &pw);
    rdof_signoise_json(&p->noise, !isnan(md) && md < p->dbm ? md : p->dbm, out, cap);
#else
    (void)bl, (void)p, (void)cap;
#endif
}

/* info's "jobs": each kind of job, null where the bench runs it, else why not, so a client can skip beforehand (the
 * same reasons the requests are refused with). */
static void jobs_json(rdof_bl_t *bl, const char *notx, char *out, size_t cap)
{
    const char *const can_tx = bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
    const char *const ob = !bl->p.ob_open ? "this bench runs no outbound jobs"
                         : cannot(bl, "outbound") ? cannot(bl, "outbound")
                         : bl->p.ob_can ? bl->p.ob_can(bl->p.ctx) : can_tx;
    const char *const rpt = !bl->p.rpt_open ? "this bench runs no duplex repeater jobs"
                          : cannot(bl, "repeater") ? cannot(bl, "repeater") : can_tx;
    const char *const ms = !bl->p.mssim ? "this bench has no responder"
                         : cannot(bl, "mssim") ? cannot(bl, "mssim") : can_tx;
    const char *const sig = !bl->p.sig_open && !bl->p.air_open ? (cannot(bl, "signal_tx") ? cannot(bl, "signal_tx") : "this bench transmits no signal modes")
                          : can_tx;
#if RDOF_FEATURE_DATA_BLOCKS
    const char *const ig = !bl->p.tx_open ? "this bench doesn't transmit"
                         : cannot(bl, "ipgw") ? cannot(bl, "ipgw")
                         : !bl->udp.open ? "this bench has no UDP socket for it" : can_tx;
#else
    const char *const ig = "this build has no IP gateway";
#endif
    const char *const st = !bl->p.site ? "this bench runs no test site" : cannot(bl, "site") ? cannot(bl, "site") : can_tx;
    const char *const v[] = {notx, rpt, ob, ms, sig, ig, st};
    static const char *const names[] = {"bench_tx", "bench_repeater", "outbound", "mssim", "signal_tx", "ipgw", "site"};
    size_t k = (size_t)snprintf(out, cap, "{");
    for (int i = 0; i < 7 && k < cap; i++) {
        char q[280] = "null";
        if (v[i])
            jstr(v[i], q, sizeof q);
        k += (size_t)snprintf(out + k, cap - k, "%s\"%s\":%s", i ? "," : "", names[i], q);
    }
    if (k < cap)
        snprintf(out + k, cap - k, "}");
}

/* A receive port's tune for info: null (the settings'), or whose it is */
static void tune_json(const rdof_bl_t *bl, int port, char *out, size_t cap)
{
    const tune_t *T = &bl->tn[port_of(port) - 1];
    snprintf(out, cap, "null");
    if (T->sess >= 0) {
        char ql[64];
        jstr(bl->s[T->sess].label, ql, sizeof ql);
        snprintf(out, cap, "{\"session\":\"%s\",\"label\":%s,\"for\":\"%s\",\"state\":\"%s\"}",
                 bl->s[T->sess].id, ql, T->conn >= 0 ? "request" : "session", T->retuning ? "tuning" : "tuned");
    } else if (T->retuning)
        snprintf(out, cap, "{\"session\":null,\"state\":\"%s\"}", T->retuning == 2 ? "restoring" : "tuning");
}

static void op_info(rdof_bl_t *bl, conn_t *c, double now)
{
    char win[480], dev[200], kind[32] = "gateway", name[48] = "", ver[32] = "", qn[64];
    if (bl->p.device)
        bl->p.device(bl->p.ctx, kind, sizeof kind, name, sizeof name, ver, sizeof ver);
    jstr(name, qn, sizeof qn);
    snprintf(dev, sizeof dev, "{\"kind\":\"%s\",\"name\":%s,\"version\":\"%s\"}", kind, qn, ver);
    put_window(bl, win, sizeof win);
    rdof_bl_window_t w;
    get_window(bl, &w);
    char st_model[96] = "";
    const char *st_kind = bl->p.station ? bl->p.station(bl->p.ctx, st_model, sizeof st_model) : NULL;
    const bool st_mmdvm = st_kind && !strcmp(st_kind, "mmdvm");
    /* built piece by piece: the channel list can be long */
    char tune[160];
    tune_json(bl, 1, tune, sizeof tune);
    char *const line = bl->info_line; /* under the lock: 8 KB on the W12's 16 KB stack overflowed it */
    const size_t line_cap = sizeof bl->info_line;
    size_t k = (size_t)snprintf(line, line_cap,
                                "{\"window\":%s,\"tune\":%s,\"sdr\":\"%s\",\"iq\":\"%s\",\"device\":%s,\"channels\":[",
                                win, tune, w.running ? "shared" : "stopped",
                                !w.no_wide && bl->p.iq_read ? "wideband" : bl->p.ch_open ? "channels" : "none", dev);
    for (int i = 0; i < bl->nf && k < line_cap; i++) {
        const rdof_bl_freq_t *f = &bl->f[i];
        char caps[96], held[128] = "null", qid[40];
        caps_json(f->caps, !st_mmdvm, caps, sizeof caps);
        const int s = claimed_by(bl, f->freq_hz / 1e6, port_of(f->rx_port));
        if (s >= 0) {
            char ql[64];
            jstr(bl->s[s].label, ql, sizeof ql);
            snprintf(held, sizeof held, "{\"session\":\"%s\",\"label\":%s}", bl->s[s].id, ql);
        }
        jstr(f->id, qid, sizeof qid);
        char ch[12] = "null", rp[8] = "null"; /* a TX frequency's: no channel, no port */
        if (f->ch >= 0)
            snprintf(ch, sizeof ch, "%d", f->ch), snprintf(rp, sizeof rp, "%d", port_of(f->rx_port));
        k += (size_t)snprintf(line + k, line_cap - k,
                              "%s{\"freq\":%.6f,\"ch\":%s,\"id\":%s,\"in_window\":%s,\"listed\":true,\"caps\":%s,"
                              "\"claimed_by\":%s,\"rx_port\":%s}",
                              i ? "," : "", f->freq_hz / 1e6, ch, qid, (f->caps & RDOF_BL_CAP_RX) ? "true" : "false",
                              caps, held, rp);
    }
    /* the receive ports the receiver hears on: each one's gain, AGC, tune, spare channels and requests on it */
    if (k < line_cap)
        k += (size_t)snprintf(line + k, line_cap - k, "],\"port_mode\":\"%s\",\"ports_max\":%d,\"ports\":[",
                              w.mode ? w.mode : "single", w.ports_max > live_ports(&w) ? w.ports_max : live_ports(&w));
    for (int p = 1; p <= live_ports(&w) && k < line_cap; p++) {
        char pt[160], g[24], tf[12] = "null";
        tune_json(bl, p, pt, sizeof pt);
        if (w.taps_known)
            snprintf(tf, sizeof tf, "%d", p == 1 ? w.taps_free : w.taps2_free);
        int users = 0;
        for (int i = 0; i < RDOF_BL_CONNS; i++)
            users += bl->c[i].state == C_ACTIVE && on_window(&bl->c[i]) && cport(&bl->c[i]) == p;
        k += (size_t)snprintf(line + k, line_cap - k,
                              "%s{\"rx_port\":%d,\"gain\":%s,\"agc\":%s,\"tune\":%s,\"taps_free\":%s,\"requests\":%d}",
                              p > 1 ? "," : "", p, gain_json(p == 1 ? w.gain_db : w.gain2_db, g, sizeof g),
                              (p == 1 ? w.agc : w.agc2) ? "true" : "false", pt, tf, users);
    }
    const char *notx = bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : "no transmitter";
    char held[160] = "[]", wq[16];
    int waiting = 0;
    for (int i = 0; i < RDOF_BL_CONNS; i++)
        if (bl->c[i].state == C_ACTIVE && bl->c[i].wait == W_MODEM)
            waiting++;
    if (bl->holder >= 0) {
        char ql[64];
        jstr(bl->s[bl->holder].label, ql, sizeof ql);
        snprintf(held, sizeof held, "[{\"session\":\"%s\",\"label\":%s}]", bl->s[bl->holder].id, ql);
    }
    snprintf(wq, sizeof wq, "%d", waiting);
    const double eta = expect_left(bl, now);
    char why[160] = "null";
    if (notx)
        jstr(notx, why, sizeof why);
    char qmodel[128], jobs[1024];
    jstr(st_kind ? st_model : "the gateway's SDR modem", qmodel, sizeof qmodel);
    jobs_json(bl, notx, jobs, sizeof jobs);
    char stx[160] = "[]", srx[160] = "[]";
    if (bl->p.sig_open && !rdof_sig_names_json(bl->p.modes, true, stx, sizeof stx))
        strcpy(stx, "[]");
    char sair[96] = ""; /* a modem's own airs, fsk4's air (op_tx_air) */
    if (bl->p.air_open && bl->p.airs) {
        if (!bl->p.sig_open)
            strcpy(stx, "[\"fsk4\"]");
        int k = snprintf(sair, sizeof sair, ",\"tx_air\":[");
        for (const char *p = bl->p.airs; *p && k > 0 && (size_t)k < sizeof sair;) {
            const size_t n = strcspn(p, ",");
            k += snprintf(sair + k, sizeof sair - (size_t)k, "%s\"%.*s\"", p == bl->p.airs ? "" : ",", (int)n, p);
            p += n + (p[n] == ',');
        }
        if (k > 0 && (size_t)k + 2 < sizeof sair)
            strcat(sair, "]");
        else
            sair[0] = 0;
    }
    if ((bl->p.iq_read || bl->p.ch_open) && !rdof_sig_names_json(bl->p.modes, false, srx, sizeof srx))
        strcpy(srx, "[]");
    char bands[RDOF_BL_TX_BANDS * 48] = "[";
    double b[RDOF_BL_TX_BANDS][2];
    const int nb = bl->p.tx_bands ? bl->p.tx_bands(bl->p.ctx, b, RDOF_BL_TX_BANDS) : 0;
    for (int i = 0; i < nb; i++)
        snprintf(bands + strlen(bands), sizeof bands - strlen(bands), "%s[%.6f,%.6f]", i ? "," : "", b[i][0] / 1e6,
                 b[i][1] / 1e6);
    strcat(bands, "]");
    char txl[96] = "null"; /* the transmit limits, as the WebSocket info's "tx" has them */
    if (bl->p.tx_limits) {
        double mk = 0, md = NAN;
        int pw = -1;
        bl->p.tx_limits(bl->p.ctx, &mk, &md, &pw);
        char sd[24] = "null", sp[12] = "null";
        if (!isnan(md))
            snprintf(sd, sizeof sd, "%.1f", md);
        if (pw >= 0)
            snprintf(sp, sizeof sp, "%d", pw);
        snprintf(txl, sizeof txl, "{\"max_key_s\":%.1f,\"max_dbm\":%s,\"power\":%s}", mk, sd, sp);
    }
    /* the measure op's analyses (bench-api.md 14.12), false: no measure op */
    char meas[160] = "false";
    if (bl->p.meas_start && bl->p.meas_analyses && !bl->p.meas_analyses(bl->p.ctx, meas, sizeof meas))
        snprintf(meas, sizeof meas, "false");
    /* the station's digital modes: DMR, and the repeater jobs' others (rpt_modes) */
    char modes[48] = "[\"dmr\"";
    if (bl->p.rpt_open && (bl->p.rpt_modes & (1u << RDOF_MODE_P25)))
        strcat(modes, ",\"p25\"");
    if (bl->p.rpt_open && (bl->p.rpt_modes & (1u << RDOF_MODE_NXDN)))
        strcat(modes, ",\"nxdn\"");
    if (bl->p.rpt_open && (bl->p.rpt_modes & (1u << RDOF_MODE_DSTAR)))
        strcat(modes, ",\"dstar\"");
    if (bl->p.rpt_open && (bl->p.rpt_modes & (1u << RDOF_MODE_YSF)))
        strcat(modes, ",\"ysf\"");
    strcat(modes, "]");
    if (k < line_cap)
        k += (size_t)snprintf(line + k, line_cap - k,
                              "],\"tx\":%s,\"tx_bands\":%s,\"stations\":[{\"name\":\"modem\",\"kind\":\"%s\",\"model\":%s,"
                              "\"port\":\"\",\"present\":%s,\"tx\":%s,\"why_not\":%s,\"modes\":%s,"
                              "\"bands\":[],\"held_by\":%s,\"waiting\":%s}],"
                              "\"modem\":{\"held_by\":%s,\"waiting\":%s,\"next_job_eta\":{\"eta_s\":%.1f,"
                              "\"worst_s\":%.1f}},\"signal_modes\":{\"tx\":%s,\"rx\":%s%s},\"jobs\":%s,"
                              "\"repeater_modes\":%s,\"features\":{\"hold\":true,\"bursts_cach\":true,\"bursts_lost\":true,\"bursts_envelope\":true,\"bursts_ramp\":true,\"bursts_trace\":true,\"capture_raw\":%s,\"bursts_raw\":%s,\"dev_scale\":%s,\"noise\":%s,\"lead\":%s,\"rx_port\":%s,\"rx_port_stream\":%s,\"measure\":%s,\"tx_port\":%s},\"rx_ports\":%d,\"tx_ports\":%d,\"default_caps\":[]}",
                              txl, bands, st_kind ? st_kind : "sdrmodem", qmodel, notx ? "false" : "true",
                              notx ? "false" : "true", why, modes, held, wq, held, wq, eta, eta, stx, srx, sair, jobs,
                              bl->p.rpt_open ? modes : "[]", bl->p.raw_start ? "true" : "false",
                              bl->p.raw_start && bl->p.raw_demod ? "true" : "false",
                              cannot(bl, "dev_scale") ? "false" : "true",
                              bl->p.tx_noise && BL_NOISE ? "true" : "false",
                              bl->p.tx_lead && BL_LEAD && !cannot(bl, "lead") ? "true" : "false",
                              raw_ports(bl) > 1 || live_ports(&w) > 1 ? "true" : "false",
                              live_ports(&w) > 1 ? "true" : "false", meas,
                              w.tx_ports > 1 && bl->p.tx_port ? "true" : "false", raw_ports(bl),
                              w.tx_ports > 1 && bl->p.tx_port ? 2 : 1);
    if (k >= line_cap) {
        fail(bl, c, "internal", "info doesn't fit");
        return;
    }
    emit(bl, c, "%s", line);
    c->state = C_DONE;
}

static void op_status(rdof_bl_t *bl, conn_t *c, double now)
{
    double secs = 0, clip = 0;
    long ovf = 0, skip = 0, drop = 0;
    if (bl->p.rx_stats)
        bl->p.rx_stats(bl->p.ctx, &secs, &ovf, &clip, &skip, &drop);
    if (!isfinite(secs))
        secs = 0;
    if (!isfinite(clip))
        clip = 0;
    int captures = 0;
    for (int i = 0; i < RDOF_BL_CONNS; i++)
        if (bl->c[i].state == C_ACTIVE && bl->c[i].op == OP_CAPTURE)
            captures++;
    rdof_bl_window_t w;
    get_window(bl, &w);
    char *const line = bl->info_line; /* under the lock: 8 KB on the W12's 16 KB stack overflowed it */
    const size_t line_cap = sizeof bl->info_line;
    size_t k = (size_t)snprintf(line, line_cap,
                                "{\"sdr\":\"%s\",\"receiver\":{\"seconds\":%.1f,\"overflows\":%ld,\"clip_pct\":%.2f,"
                                "\"dsp_skipped\":%ld,\"decode_dropped\":%ld,\"captures\":%d,\"queue_drops\":%ld},",
                                w.running ? "shared" : "stopped", secs, ovf, clip, skip, drop + bl->qdrops, captures,
                                bl->qdrops);
    rdof_bl_txhealth_t th;
    if (txh_get(bl, &th)) { /* since start: a client checks it before a run (a stream stuck on zeros, idle too) */
        char ago[32] = "null";
        if (isfinite(th.last_zeros_ago_s))
            snprintf(ago, sizeof ago, "%.1f", th.last_zeros_ago_s);
        k += (size_t)snprintf(line + k, line_cap - k,
                              "\"transmitter\":{\"zeros_ms\":%.1f,\"gaps\":%ld,\"dry\":%ld,\"slips\":%ld,"
                              "\"last_zeros_ago_s\":%s},",
                              1e3 * th.zeros_s, th.gaps, th.dry, th.slips, ago);
    } else {
        k += (size_t)snprintf(line + k, line_cap - k, "\"transmitter\":null,");
    }
    if (k < line_cap)
        k += (size_t)snprintf(line + k, line_cap - k, "\"held\":[");
    bool first = true;
    if (bl->holder >= 0) {
        const session_t *s = &bl->s[bl->holder];
        char ql[64];
        jstr(s->label, ql, sizeof ql);
        k += (size_t)snprintf(line + k, line_cap - k,
                              "{\"id\":%d,\"kind\":\"modem\",\"session\":\"%s\",\"label\":%s,\"since_s\":%.1f,"
                              "\"remaining_s\":%.1f}",
                              s->hold, s->id, ql, now - s->hold_since, expect_left(bl, now));
        first = false;
    }
    for (int s = 0; s < RDOF_BL_SESSIONS && k < line_cap; s++)
        for (int f = 0; bl->s[s].used && f < bl->s[s].nclaims && k < line_cap; f++) {
            char ql[64];
            jstr(bl->s[s].label, ql, sizeof ql);
            k += (size_t)snprintf(line + k, line_cap - k,
                                  "%s{\"id\":0,\"kind\":\"claim\",\"session\":\"%s\",\"label\":%s,\"freq\":%.6f,"
                                  "\"rx_port\":%d,\"since_s\":%.1f}",
                                  first ? "" : ",", bl->s[s].id, ql, bl->s[s].claims[f], port_of(bl->s[s].cports[f]),
                                  now - bl->s[s].since);
            first = false;
        }
    if (k < line_cap)
        k += (size_t)snprintf(line + k, line_cap - k, "],\"waiting\":[");
    first = true;
    int pos = 0;
    for (int i = 0; i < RDOF_BL_CONNS && k < line_cap; i++) {
        const conn_t *w2 = &bl->c[i];
        if (w2->state != C_ACTIVE || w2->wait == W_NONE)
            continue;
        const session_t *s = w2->sess >= 0 ? &bl->s[w2->sess] : NULL;
        char ql[64];
        jstr(s ? s->label : "", ql, sizeof ql);
        k += (size_t)snprintf(line + k, line_cap - k,
                              "%s{\"id\":%ld,\"kind\":\"%s\",\"session\":\"%s\",\"label\":%s,\"position\":%d,"
                              "\"since_s\":%.1f}",
                              first ? "" : ",", w2->seq, w2->wait == W_MODEM ? "modem" : "claim", s ? s->id : "", ql,
                              ++pos, now - w2->wait_since);
        first = false;
    }
    if (k < line_cap)
        k += (size_t)snprintf(line + k, line_cap - k, "],\"sessions\":[");
    first = true;
    for (int s = 0; s < RDOF_BL_SESSIONS && k < line_cap; s++) {
        if (!bl->s[s].used)
            continue;
        char ql[64], claims[160] = "";
        size_t m = 0;
        for (int f = 0; f < bl->s[s].nclaims && m < sizeof claims; f++)
            m += (size_t)snprintf(claims + m, sizeof claims - m, "%s\"%.4f\"", f ? "," : "", bl->s[s].claims[f]);
        jstr(bl->s[s].label, ql, sizeof ql);
        k += (size_t)snprintf(line + k, line_cap - k, "%s{\"session\":\"%s\",\"label\":%s,\"since_s\":%.1f,"
                                                         "\"claims\":[%s]}",
                              first ? "" : ",", bl->s[s].id, ql, now - bl->s[s].since, claims);
        first = false;
    }
    if (k < line_cap)
        k += (size_t)snprintf(line + k, line_cap - k, "]}");
    if (k >= line_cap) {
        fail(bl, c, "internal", "status doesn't fit");
        return;
    }
    emit(bl, c, "%s", line);
    c->state = C_DONE;
}

static void op_session(rdof_bl_t *bl, conn_t *c, int ci, int root, double now)
{
    int s = 0;
    while (s < RDOF_BL_SESSIONS && bl->s[s].used)
        s++;
    if (s == RDOF_BL_SESSIONS) {
        fail(bl, c, "busy", "the bench has %d sessions open", RDOF_BL_SESSIONS);
        return;
    }
    session_t *ss = &bl->s[s];
    memset(ss, 0, sizeof *ss);
    ss->used = true;
    snprintf(ss->id, sizeof ss->id, "s%u", bl->next_id++);
    const char *label = jstrv(bl, root, "label");
    snprintf(ss->label, sizeof ss->label, "%s", label ? label : "");
    ss->conn = ci;
    ss->since = now;
    ss->expect_s = jnum(bl, root, "expect_s", 0);
    c->op = OP_SESSION;
    c->sess = s;
    const double max_s = jnum(bl, root, "max_s", 0);
    c->ends = max_s > 0 ? now + max_s : 0;
    char ql[64];
    jstr(ss->label, ql, sizeof ql);
    emit(bl, c, "{\"session\":\"%s\",\"label\":%s}", ss->id, ql);
    c->state = C_ACTIVE;
}

/* The frequencies of a claim or run: into c->freqs; false (failed) when one is neither listed nor in a TX band, or
 * lacks a cap. */
static bool take_freqs(rdof_bl_t *bl, conn_t *c, int arr, unsigned need)
{
    const rdof_jnode_t *a = rdof_jnode(&bl->doc, arr);
    rdof_bl_window_t w;
    get_window(bl, &w);
    c->nfreqs = 0;
    if (!a || a->type != RDOF_JARR || !a->count) {
        fail(bl, c, "bad_request", "no frequencies");
        return false;
    }
    for (int i = 0; i < a->count; i++) {
        const rdof_jnode_t *f = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, arr, i));
        if (!f || f->type != RDOF_JNUM) {
            fail(bl, c, "bad_request", "a frequency isn't a number");
            return false;
        }
        /* a listed frequency's caps, plus TX in one of the bench's bands (as tx_ok); on port 2, any in its window
           hears and keeps I/Q (a tap there decodes DMR) */
        const int k = freq_on(bl, f->num, cport(c));
        unsigned caps = (k >= 0 ? bl->f[k].caps : 0) | (tx_ok(bl, f->num) ? RDOF_BL_CAP_TX : 0);
        if (cport(c) == 2 && f->num * 1e6 >= w.lo_hz && f->num * 1e6 <= w.hi_hz)
            caps |= RDOF_BL_CAP_RX | RDOF_BL_CAP_IQ | (bl->p.tune ? RDOF_BL_CAP_DMR : 0);
        if (!caps) {
            fail(bl, c, "refused", "%.4f MHz isn't one of this bench's frequencies", f->num);
            return false;
        }
        if ((caps & need) != need) {
            fail(bl, c, "refused", "%.4f MHz lacks a cap asked for", f->num);
            return false;
        }
        if (c->nfreqs == RDOF_BL_CLAIMS) {
            fail(bl, c, "bad_request", "more than %d frequencies", RDOF_BL_CLAIMS);
            return false;
        }
        c->freqs[c->nfreqs++] = f->num;
    }
    return true;
}

static void wait_start(rdof_bl_t *bl, conn_t *c, int kind, int root, double now)
{
    c->wait = kind;
    c->seq = ++bl->next_seq;
    c->wait_since = c->wait_last = now;
    c->wait_grew = 0;
    c->wait_max = jnum(bl, root, "wait_max", WAIT_MAX_S);
    if (c->wait_max <= 0)
        c->wait_max = WAIT_MAX_S;
    c->expect_s = jnum(bl, root, "expect_s", 0);
    c->state = C_ACTIVE;
}

static void op_claim(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, true))
        return;
    unsigned need = 0;
    const int caps = jget(bl, root, "caps");
    const rdof_jnode_t *cn = rdof_jnode(&bl->doc, caps);
    for (int i = 0; cn && cn->type == RDOF_JARR && i < cn->count; i++) {
        const rdof_jnode_t *s = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, caps, i));
        const unsigned b = s && s->type == RDOF_JSTR ? cap_bit(s->str) : 0;
        if (!b) {
            fail(bl, c, "refused", "this bench has no cap %s", s && s->type == RDOF_JSTR ? s->str : "?");
            return;
        }
        need |= b;
    }
    if (!req_rx_port(bl, c, root, false) || !take_freqs(bl, c, jget(bl, root, "freqs"), need))
        return;
    c->op = OP_CLAIM;
    wait_start(bl, c, W_FREQ, root, now);
}

static void op_release(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, true))
        return;
    session_t *s = &bl->s[c->sess];
    const int arr = jget(bl, root, "freqs");
    const rdof_jnode_t *a = rdof_jnode(&bl->doc, arr);
    char out[256];
    size_t k = (size_t)snprintf(out, sizeof out, "{\"released\":[");
    bool first = true;
    /* "rx_port": that port's claims and tune alone; else every port's */
    const int only = jhas(bl, root, "rx_port") ? port_of((int)jnum(bl, root, "rx_port", 1)) : 0;
    for (int i = 0; i < s->nclaims;) {
        bool drop = !a || a->type != RDOF_JARR || !a->count;
        if (only && port_of(s->cports[i]) != only) {
            i++;
            continue;
        }
        for (int j = 0; !drop && j < a->count; j++) {
            const rdof_jnode_t *f = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, arr, j));
            drop = f && f->type == RDOF_JNUM && fabs(f->num - s->claims[i]) < 1e-4;
        }
        if (!drop) {
            i++;
            continue;
        }
        if (k < sizeof out)
            k += (size_t)snprintf(out + k, sizeof out - k, "%s%.6f", first ? "" : ",", s->claims[i]);
        first = false;
        s->nclaims--;
        s->claims[i] = s->claims[s->nclaims], s->cports[i] = s->cports[s->nclaims];
    }
    const double hold = jnum(bl, root, "hold", 0);
    bool released_hold = false;
    if ((hold > 0 && (int)hold == s->hold) || ((!a || a->type != RDOF_JARR || !a->count) && hold <= 0 && s->hold)) {
        if (bl->holder == c->sess)
            bl->holder = -1;
        s->hold = 0;
        released_hold = true;
    }
    /* the session's tune: asked for, or everything released */
    bool released_tune = false;
    const bool all = (!a || a->type != RDOF_JARR || !a->count) && hold <= 0 && !jhas(bl, root, "tune");
    for (int p = 1; p <= 2; p++) {
        const tune_t *T = &bl->tn[p - 1];
        if ((!only || only == p) && T->sess == c->sess && T->conn < 0 && (jbool(bl, root, "tune") || all)) {
            tune_end(bl, p, now);
            released_tune = true;
        }
    }
    if (k < sizeof out)
        snprintf(out + k, sizeof out - k, "],\"hold\":%s,\"tune\":%s}", released_hold ? "true" : "false",
                 released_tune ? "true" : "false");
    emit(bl, c, "%s", out);
    c->state = C_DONE;
}

static void op_hold(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, true))
        return;
    const char *st = jstrv(bl, root, "station");
    if (st && st[0] && strcmp(st, "modem")) {
        fail(bl, c, "refused", "this bench has no station %s (only its modem)", st);
        return;
    }
    const char *notx = bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : "no transmitter";
    if (notx) {
        fail(bl, c, "unavailable", "the modem can't transmit: %s", notx);
        return;
    }
    if (bl->s[c->sess].hold) { /* already its own */
        emit(bl, c, "{\"held\":%d}", bl->s[c->sess].hold);
        c->state = C_DONE;
        return;
    }
    c->op = OP_HOLD;
    wait_start(bl, c, W_MODEM, root, now);
}

/* What the receiver has lost since it started: overflows, dsp_skipped, decode_dropped, and the burst queue's drops. */
static void rx_lost(rdof_bl_t *bl, long out[4])
{
    double secs = 0, clip = 0;
    long ovf = 0, skip = 0, drop = 0;
    if (bl->p.rx_stats)
        bl->p.rx_stats(bl->p.ctx, &secs, &ovf, &clip, &skip, &drop);
    out[0] = ovf, out[1] = skip, out[2] = drop, out[3] = bl->qdrops;
}

static void op_bursts(rdof_bl_t *bl, conn_t *c, int root, double now, bool listen)
{
    if (!req_session(bl, c, root, false))
        return;
    if (!listen && jbool(bl, root, "raw")) {
        op_bursts_raw(bl, c, root, now);
        return;
    }
    if (!req_rx_port(bl, c, root, false))
        return;
    const double mhz = jnum(bl, root, "freq", NAN);
    const int k = isfinite(mhz) ? freq_on(bl, mhz, cport(c)) : -1;
    if (k < 0 || bl->f[k].ch < 0 || !(bl->f[k].caps & RDOF_BL_CAP_DMR)) {
        /* no channel there: a tune of its own, as a trigger's (a tap there decodes DMR), when the bench can */
        rdof_bl_window_t w;
        get_window_on(bl, cport(c), &w);
        if (isfinite(mhz) && bl->p.tune && w.running && w.fs > 0)
            outside(bl, c, root, mhz, &w, now);
        else if (isfinite(mhz) && rerun_after_tune(bl, c))
            return;
        else if (isfinite(mhz) && tuned_for_other(bl, c))
            fail_tuned(bl, c, mhz);
        else
            fail(bl, c, "refused", "no receiver channel decodes DMR at %.4f MHz on this bench", mhz);
        return;
    }
    c->op = listen ? OP_LISTEN : OP_BURSTS;
    c->ch = bl->f[k].ch;
    c->freq_hz = bl->f[k].freq_hz;
    const double secs = jnum(bl, root, "seconds", listen ? 10.0 : 10.0);
    c->until = secs > 0 ? now + secs : 0;
    c->max = (long)jnum(bl, root, "max_bursts", 0);
    c->until_end = jbool(bl, root, "until_end");
    c->cc = (int)jnum(bl, root, "cc", -1);
    c->first_t = c->prev_t = c->last_t = NAN;
    memset(&c->emb, 0, sizeof c->emb);
    c->cfo_min = INFINITY, c->cfo_max = -INFINITY, c->lvl_max = -INFINITY;
    rx_lost(bl, c->lost0);
    rdof_bl_window_t w;
    get_window_on(bl, cport(c), &w);
    c->fs = w.fs;
    if (!listen && (jbool(bl, root, "envelope") || jbool(bl, root, "ramp")) && !env_open(bl, c, root, &w, now, false)) {
        c->op = OP_NONE;
        return;
    }
    c->state = C_ACTIVE;
    bl->n_bursts++;
    if (!listen)
        emit(bl, c, "{\"ready\":%.3f%s}", bl->p.utc ? bl->p.utc(bl->p.ctx) : now, cport(c) == 2 ? ",\"rx_port\":2" : "");
}

/* A capture's output buffer, `want` bytes if it can have them, else RDOF_BL_OUT_IQ: the lines so far go along. */
static bool big_out(conn_t *c, size_t want)
{
    size_t n = want > RDOF_BL_OUT_IQ ? want : RDOF_BL_OUT_IQ;
    uint8_t *big = RDOF_BL_MALLOC(n);
    while (!big && n > RDOF_BL_OUT_IQ) { /* less, down to a capture's, where the memory is taken */
        n = n / 2 > RDOF_BL_OUT_IQ ? n / 2 : RDOF_BL_OUT_IQ;
        big = RDOF_BL_MALLOC(n);
    }
    if (!big)
        return false;
    out_peek(c, big, c->ol);
    free(c->out);
    c->out = big, c->ocap = n, c->oh = 0;
    return true;
}

/* A frequency no channel of the receiver's covers, where there's no wideband history: a tap of the request's own
 * there where the bench tunes (outside(), as bursts does), else refused */
static void no_channel(rdof_bl_t *bl, conn_t *c, int root, double mhz, const rdof_bl_window_t *w, double now)
{
    if (bl->p.tune && w && w->running && w->fs > 0) {
        outside(bl, c, root, mhz, w, now);
        return;
    }
    fail(bl, c, "unsupported", "%.4f MHz isn't in one of the receiver's channels: this bench keeps their I/Q, not the "
         "wideband window's", mhz);
}

static void op_capture_chan(rdof_bl_t *bl, conn_t *c, int root, double now, double mhz, double secs,
                            const rdof_bl_window_t *w);

/* A capture of the ADC's own samples (section 14.2's "raw"): the receiver makes them in the background, they go out from
 * its memory. One at a time; another waits its turn. */
static void op_capture_raw(rdof_bl_t *bl, conn_t *c, int root, double now, double mhz, double secs,
                           const rdof_bl_window_t *w, int port)
{
    if (!bl->p.raw_start) {
        fail(bl, c, "unsupported", "this receiver can't hand over its ADC's samples");
        return;
    }
    if (!big_out(c, 0)) {
        fail(bl, c, "unavailable", "no memory for a capture");
        return;
    }
    /* a rate of its own (the receiver deaf meanwhile anyway): the AD9363's 0.52-61.44 MS/s. The front end is tuned near
     * the frequency asked, 10 % of the rate above it (off the LO's DC), unless it's well inside the band already */
    const double fs = jnum(bl, root, "rate", 0), hz = mhz * 1e6;
    if (fs != 0 && !(fs >= 520834 && fs <= 61.44e6)) {
        fail(bl, c, "bad_request", "rate: 520834 to 61440000 S/s");
        return;
    }
    const double rate = fs > 0 ? fs : w->fs;
    double center = NAN;
    if (!(fabs(hz - w->center_hz) < 0.35 * rate))
        center = hz + 0.1 * rate;
    c->op = OP_RAW;
    c->raw_phase = 0;
    c->raw_secs = secs;
    c->raw_fs = fs > 0 ? fs : 0, c->raw_center = center;
    c->freq_hz = mhz * 1e6;
    c->raw_gain = jnum(bl, root, "gain", NAN); /* the receiver's deaf meanwhile anyway: its gain for the capture */
    c->gain = isfinite(c->raw_gain) ? c->raw_gain : w->gain_db;
    c->raw_port = port;
    c->raw = (rdof_bl_raw_t){.gain_db = NAN};
    c->raw_since = now;
    c->raw_ready = false; /* said once its samples are being taken: a client keys on it (raw_progress) */
    c->rdy_fs = fs > 0 ? fs : w->fs, c->rdy_center = isfinite(center) ? center : w->center_hz;
    c->state = C_ACTIVE;
}

static void op_capture(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, false))
        return;
    const bool wide = has_wide(bl);
    const bool chan = !wide && bl->p.ch_open; /* no wideband history: its channel's own outputs */
    if (!wide && !chan && !(jbool(bl, root, "raw") && bl->p.raw_start)) {
        fail(bl, c, "unsupported", "this bench keeps no I/Q");
        return;
    }
    const int port = req_rx_port(bl, c, root, jbool(bl, root, "raw") && bl->p.raw_start);
    if (!port)
        return;
    rdof_bl_window_t w;
    get_window_on(bl, port, &w);
    const double mhz = jnum(bl, root, "freq", NAN), secs = jnum(bl, root, "seconds", 0);
    if (!w.running || w.fs <= 0) {
        if (rerun_after_tune(bl, c))
            return;
        fail(bl, c, "unavailable", "the receiver isn't running");
        return;
    }
    if (jbool(bl, root, "raw")) { /* tunes the front end itself, wherever it's asked */
        if (!isfinite(mhz) || !(secs > 0) || secs > 600)
            fail(bl, c, "bad_request", "freq, and seconds 0-600");
        else
            op_capture_raw(bl, c, root, now, mhz, secs, &w, port);
        return;
    }
    if (chan && rerun_after_tune(bl, c)) /* a tune or its end under way: the channels as they'll be */
        return;
    if (!isfinite(mhz) || mhz * 1e6 < w.lo_hz || mhz * 1e6 > w.hi_hz) {
        outside(bl, c, root, mhz, &w, now); /* a tune of its own there for the capture, as a trigger's */
        return;
    }
    if (!(secs > 0) || secs > 600) {
        fail(bl, c, "bad_request", "seconds is 0-600");
        return;
    }
    if (chan && port == 2 && !bl->p.ch_open2) {
        fail(bl, c, "unsupported", "rx_port 2: this receiver keeps its channels' I/Q, port 1's alone");
        return;
    }
    if (chan) {
        op_capture_chan(bl, c, root, now, mhz, secs, &w);
        return;
    }
    if (!big_out(c, 0)) {
        fail(bl, c, "unavailable", "no memory for a capture");
        return;
    }
    if (bl->p.iq_warm) /* a history kept only while warm starts now */
        bl->p.iq_warm(bl->p.ctx);
    uint64_t oldest = 0, next = 0;
    int8_t probe[2];
    bl->p.iq_read(bl->p.ctx, port, UINT64_MAX, probe, 0, &oldest, &next);
    double pre = jnum(bl, root, "pre_s", 2.0);
    if (pre < 0)
        pre = 0;
    /* at most half of what the history holds: the other half is room for the reader to be behind (a W12's 2 s
     * ring, read from its oldest sample over Wi-Fi, lost more than half of a 10 s capture) */
    uint64_t pre_n = (uint64_t)(pre * w.fs);
    if (pre_n > (next - oldest) / 2)
        pre_n = (next - oldest) / 2;
    c->op = OP_CAPTURE;
    c->sc0 = c->sc = next - pre_n;
    c->sc_end = next + (uint64_t)(secs * w.fs);
    c->freq_hz = mhz * 1e6;
    c->pre_s = (double)pre_n / w.fs;
    c->gain = jnum(bl, root, "gain", w.gain_db);
    c->state = C_ACTIVE;
    bl->n_iq++;
    if (bl->p.iq_warm)
        bl->p.iq_warm(bl->p.ctx);
    const double t0 = bl->p.sc_utc ? bl->p.sc_utc(bl->p.ctx, c->sc0) : now - c->pre_s;
    emit(bl, c, "{\"ready\":%.6f,\"shared\":true,\"center\":%.6f,\"pre_s\":%.3f,\"fs\":%.1f,\"sc0\":%llu,\"rx_port\":%d}",
         t0, w.center_hz / 1e6, c->pre_s, w.fs, (unsigned long long)c->sc0, port);
}

/* ── trigger ──────────────────────────────────────────────────────────────── */

/* Start (or restart) the channel so its first output is centered on wideband sample `first`: the filter fills from
 * (ntaps - 1) / 2 before it. */
static void trig_restart(trig_t *t, uint64_t first)
{
    const int g = (t->ntaps - 1) / 2;
    memset(t->dl, 0, sizeof(float) * 4 * (size_t)t->ntaps);
    t->di = 0;
    t->sc = first >= (uint64_t)g ? first - (uint64_t)g : 0;
    t->next_out = first + (uint64_t)g;
    t->bn = 0, t->bp = 0, t->run = 0;
    t->bfn = 0, t->have_prev = false;
}

/* The low-pass: a Hamming-windowed sinc, cut off at bw / 2, unity gain (a channel's own outputs need none) */
static void trig_lowpass(trig_t *t, double bw, double fs)
{
    if (t->ntaps < 2) {
        t->taps[0] = 1;
        return;
    }
    const double fc = bw / 2 / fs, mid = (t->ntaps - 1) / 2.0;
    double sum = 0;
    for (int i = 0; i < t->ntaps; i++) {
        const double x = i - mid;
        const double h = (x == 0 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x)) *
                         (0.54 - 0.46 * cos(2 * M_PI * i / (t->ntaps - 1)));
        t->taps[i] = (float)h;
        sum += h;
    }
    for (int i = 0; i < t->ntaps; i++)
        t->taps[i] = (float)(t->taps[i] / sum);
}

/* trigger, or with track the carrier followed from the rise to the drop (section 14.8) */
static void op_trigger(rdof_bl_t *bl, conn_t *c, int root, double now, bool track)
{
    if (!req_session(bl, c, root, false))
        return;
    const bool wide = has_wide(bl);
    const bool chan = !wide && bl->p.ch_open; /* no wideband history: its channel's own outputs */
    if (!wide && !chan) {
        fail(bl, c, "unsupported", "this bench keeps no I/Q");
        return;
    }
    if (!req_rx_port(bl, c, root, false))
        return;
    if (chan && cport(c) == 2 && !bl->p.ch_open2) {
        fail(bl, c, "unsupported", "rx_port 2: this receiver keeps its channels' I/Q, port 1's alone");
        return;
    }
    if (chan && rerun_after_tune(bl, c)) /* a tune or its end under way: the channels as they'll be */
        return;
    rdof_bl_window_t w;
    get_window_on(bl, cport(c), &w);
    const double mhz = jnum(bl, root, "freq", NAN);
    if (!w.running || w.fs <= 0) {
        if (rerun_after_tune(bl, c))
            return;
        fail(bl, c, "unavailable", "the receiver isn't running");
        return;
    }
    if (!isfinite(mhz) || mhz * 1e6 < w.lo_hz || mhz * 1e6 > w.hi_hz) {
        outside(bl, c, root, mhz, &w, now);
        return;
    }
    const char *fmt = track ? NULL : jstrv(bl, root, "fmt"), *mode = track ? jstrv(bl, root, "mode") : NULL;
    if (mode && strcmp(mode, "fm") && strcmp(mode, "4fsk")) {
        fail(bl, c, "bad_request", "mode is fm or 4fsk");
        return;
    }
    if (fmt && strcmp(fmt, "cf32") && strcmp(fmt, "cs16")) {
        fail(bl, c, "bad_request", "fmt is cf32 or cs16");
        return;
    }
    int d = (int)lround(w.fs / 48000.0);
    if (d < 1)
        d = 1;
    const double rate = w.fs / d;
    /* a track starts at the rise and ends half a second after the drop (past a DMR slot's gap) */
    const double bw = jnum(bl, root, "bw", track ? 25000 : 12500), thr = jnum(bl, root, "threshold_db", 10),
                 min_ms = jnum(bl, root, "min_ms", 10), pre = track ? 0 : jnum(bl, root, "pre_s", 1),
                 post = jnum(bl, root, "post_s", track ? 0.5 : 2), max_s = jnum(bl, root, "max_s", 30),
                 floor_s = jnum(bl, root, "floor_s", 1), timeout = jnum(bl, root, "timeout_s", 60),
                 floor_db = jnum(bl, root, "floor_db", NAN);
    if (!(bw > 0 && bw <= 0.9 * rate) || !(thr > 0) || !(min_ms >= 0) || !(pre >= 0 && pre <= 2) ||
        !(post >= 0 && post <= 120) || !(max_s > 0 && max_s <= 120) || !(floor_s > 0 && floor_s <= 10) ||
        !(timeout > 0 && timeout <= 3600)) {
        fail(bl, c, "bad_request", "bw 0-%.0f Hz, threshold_db > 0, pre_s 0-2, post_s 0-120, max_s 0-120, "
             "floor_s 0-10, timeout_s 0-3600", 0.9 * rate);
        return;
    }
    const double ivl_ms = jnum(bl, root, "interval_ms", 100), drift_s = jnum(bl, root, "drift_s", 6);
    const double line_ms = jnum(bl, root, "line_ms", -1);
    if (track && (!(ivl_ms >= 20 && ivl_ms <= 2000) || !(drift_s > 1 && drift_s <= max_s) ||
                  !(line_ms == -1 || (line_ms >= 0 && line_ms <= 2000)))) {
        fail(bl, c, "bad_request", "interval_ms 20-2000, drift_s 1-max_s, line_ms 0-2000");
        return;
    }
    trig_t *t = RDOF_BL_CALLOC(1, sizeof *t);
    if (t) {
        t->d = d;
        t->cs.h = -1;
        t->port = cport(c);
        t->ntaps = chan ? 1 : 8 * d + 1; /* a channel's outputs are filtered already */
        /* read every output: internal RAM where there's room to spare (RDOF_BL_MALLOC_FAST); under 1 KB on a W12 */
        t->taps = RDOF_BL_MALLOC_FAST(sizeof(float) * (size_t)t->ntaps);
        t->dl = RDOF_BL_MALLOC_FAST(sizeof(float) * 4 * (size_t)t->ntaps);
        t->y = RDOF_BL_MALLOC(sizeof(float) * 2 * (size_t)(RDOF_BL_IQ_CHUNK / d + 2));
    }
    /* room for the whole capture where there's memory for it: a slow link (an ESP32's Wi-Fi) sends it late, not
     * with gaps from a history that moved on */
    const double whole_s = pre + post + (jbool(bl, root, "until_end") ? 2 : 0) + 0.5;
    const double whole = whole_s * rate * (fmt && !strcmp(fmt, "cs16") ? 4 : 8);
    if (t && track) { /* its lines, not I/Q: no big buffer */
        t->lcap = (int)(max_s * 1000 / ivl_ms) + 2;
        t->bf = RDOF_BL_MALLOC(sizeof(float) * (size_t)(rate / 1000 + 2));
        t->ih = RDOF_BL_MALLOC(sizeof(uint32_t) * TRACK_BINS);
        t->lines = RDOF_BL_MALLOC(sizeof *t->lines * (size_t)t->lcap);
        t->snap = RDOF_BL_MALLOC(sizeof *t->snap * TRACK_SNAPS);
    }
    if (t && t->ih)
        memset(t->ih, 0, sizeof(uint32_t) * TRACK_BINS);
    if (!t || !t->taps || !t->dl || !t->y || (track && (!t->bf || !t->ih || !t->lines || !t->snap)) ||
        (!track && !big_out(c, whole < RDOF_BL_OUT_TRIG ? (size_t)whole : RDOF_BL_OUT_TRIG))) {
        trig_free(t);
        fail(bl, c, "unavailable", "no memory for a trigger");
        return;
    }
    /* the pre-roll kept from now, and as much again for a reader behind */
    t->corr_hz = rdof_bl_seen_hz(&w, mhz * 1e6) - (mhz * 1e6 - w.center_hz);
    if (chan && !chsrc_open(bl, &t->cs, cport(c), mhz * 1e6, rdof_bl_seen_hz(&w, mhz * 1e6), w.fs, 2 * pre + 2, bw)) {
        trig_end(bl, t);
        no_channel(bl, c, root, mhz, &w, now);
        return;
    }
    trig_lowpass(t, bw, w.fs);
    t->step = -2 * M_PI * (mhz * 1e6 - w.center_hz + t->corr_hz) / w.fs; /* where the carrier truly at mhz shows */
    t->rate = rate, t->bw = chan && t->cs.bw < bw ? t->cs.bw : bw, t->thr = thr, t->min_ms = min_ms, t->pre_s = pre, t->post_s = post;
    t->max_s = max_s, t->floor_s = floor_s, t->timeout = timeout, t->started = now;
    t->cs16 = fmt && !strcmp(fmt, "cs16");
    t->until_end = track || jbool(bl, root, "until_end");
    t->track = track, t->fsk = mode && !strcmp(mode, "4fsk");
    t->ivl_s = ivl_ms / 1000, t->drift_s = drift_s, t->all_trusted = true, t->all_settled = true, t->ivl0 = -1;
    /* 4fsk: 80 ms on the air, about 380 symbols (three of a TDMA slot's 27.5 ms bursts); fm: a fifth of it */
    t->line_s = (line_ms >= 0 ? line_ms : t->fsk ? 80 : 0.2 * ivl_ms) / 1000;
    if (track)
        t->snap[0] = (struct track_snap){0, 0, w}, t->nsnap = 1;
    t->bsize = (int)lround(rate / 1000);
    if (t->bsize < 1)
        t->bsize = 1;
    t->peak_db = -200;
    if (isfinite(floor_db))
        t->floor_db = floor_db, t->have_floor = 2;
    c->trig = t;
    c->op = OP_TRIGGER;
    c->freq_hz = mhz * 1e6;
    c->gain = w.gain_db;
    c->state = C_ACTIVE;
    bl->n_iq++;
    if (bl->p.iq_warm)
        bl->p.iq_warm(bl->p.ctx);
    /* the floor from the history when there is some (a history kept only while warm, or a channel's, has none yet) */
    uint64_t oldest = 0, next = 0;
    trig_span(bl, t, &oldest, &next);
    uint64_t back = t->have_floor ? 0 : (uint64_t)(floor_s * w.fs) + (uint64_t)t->ntaps;
    if (back > next - oldest)
        back = next - oldest;
    trig_restart(t, next - back + (uint64_t)t->ntaps / 2);
    if (t->have_floor)
        emit(bl, c, "{\"armed\":{\"floor_db\":%.1f,\"rate\":%.1f}}", t->floor_db, t->rate);
}

/* A capture where there's no wideband history: the channel freq is in, as it comes from the channelizer (a trigger
 * fired from the start, no floor): cs16 (or cf32 with "fmt") at about 48 kS/s, centered on freq, its pre-roll from
 * the channel's history as a wideband capture's is from the ring */
static void op_capture_chan(rdof_bl_t *bl, conn_t *c, int root, double now, double mhz, double secs,
                            const rdof_bl_window_t *w)
{
    const char *fmt = jstrv(bl, root, "fmt");
    if (fmt && strcmp(fmt, "cf32") && strcmp(fmt, "cs16")) {
        fail(bl, c, "bad_request", "fmt is cf32 or cs16 (a channel's capture)");
        return;
    }
    const int d = (int)lround(w->fs / 48000.0) > 0 ? (int)lround(w->fs / 48000.0) : 1;
    const double rate = w->fs / d;
    trig_t *t = RDOF_BL_CALLOC(1, sizeof *t);
    if (t) {
        t->d = d, t->ntaps = 1, t->cs.h = -1;
        t->taps = RDOF_BL_MALLOC_FAST(sizeof(float));
        t->dl = RDOF_BL_MALLOC_FAST(sizeof(float) * 4);
        t->y = RDOF_BL_MALLOC(sizeof(float) * 2 * (size_t)(RDOF_BL_IQ_CHUNK / d + 2));
        t->cs16 = !fmt || !strcmp(fmt, "cs16");
    }
    const double whole = (secs + 0.5) * rate * (!fmt || !strcmp(fmt, "cs16") ? 4 : 8);
    if (!t || !t->taps || !t->dl || !t->y || !big_out(c, whole < RDOF_BL_OUT_TRIG ? (size_t)whole : RDOF_BL_OUT_TRIG)) {
        trig_free(t);
        fail(bl, c, "unavailable", "no memory for a capture");
        return;
    }
    t->corr_hz = rdof_bl_seen_hz(w, mhz * 1e6) - (mhz * 1e6 - w->center_hz);
    double pre = jnum(bl, root, "pre_s", 2.0);
    if (pre < 0)
        pre = 0;
    if (!chsrc_open(bl, &t->cs, cport(c), mhz * 1e6, rdof_bl_seen_hz(w, mhz * 1e6), w->fs, pre + 1, 0)) {
        trig_end(bl, t);
        no_channel(bl, c, root, mhz, w, now);
        return;
    }
    uint64_t oldest = 0, next = 0;
    chsrc_span(bl, &t->cs, &oldest, &next);
    uint64_t pre_n = (uint64_t)(pre * w->fs); /* at most half the history, as a wideband capture's */
    if (pre_n > (next - oldest) / 2)
        pre_n = (next - oldest) / 2;
    t->rate = rate, t->bw = t->cs.bw, t->max_s = secs, t->post_s = secs, t->timeout = secs + 60, t->started = now;
    t->pre_s = (double)pre_n / w->fs;
    t->bsize = (int)lround(rate / 1000) > 0 ? (int)lround(rate / 1000) : 1;
    t->have_floor = 2, t->floor_db = -INFINITY, t->thr = INFINITY;
    t->capture = t->fired = true;
    t->trig_sc = t->out_sc0 = next - pre_n;
    t->end_sc = next + (uint64_t)(secs * w->fs);
    trig_restart(t, t->out_sc0);
    c->trig = t;
    c->op = OP_TRIGGER;
    c->freq_hz = mhz * 1e6;
    c->gain = jnum(bl, root, "gain", w->gain_db);
    c->state = C_ACTIVE;
    bl->n_iq++;
    const double t0 = bl->p.sc_utc ? bl->p.sc_utc(bl->p.ctx, t->out_sc0) : now - t->pre_s;
    emit(bl, c, "{\"ready\":%.6f,\"shared\":true,\"center\":%.6f,\"pre_s\":%.3f,\"fs\":%.3f,\"fmt\":\"%s\",\"sc0\":0,"
                "\"channel\":true}", t0, mhz, t->pre_s, rate, t->cs16 ? "cs16" : "cf32");
}

/* ── tune: the receiver's window (section 14.2) ─────────────────────────── */

static void bursts_done(rdof_bl_t *bl, conn_t *c, const char *reason, double now);

/* The receiver is down while a tune or restore applies: c runs again once it has (tick_tune), not refused. A port 1
 * retune may move the center port 2 shares: a port 2 request waits for it too. */
static bool port_retuning(const rdof_bl_t *bl, int port)
{
    return bl->tn[port_of(port) - 1].retuning || (port_of(port) == 2 && bl->tn[0].retuning);
}

static bool rerun_after_tune(rdof_bl_t *bl, conn_t *c)
{
    if (!port_retuning(bl, cport(c)))
        return false;
    c->state = C_ACTIVE, c->op = OP_NONE, c->rerun = true;
    return true;
}

/* Whether c's port's tune is someone else's than c's (or being applied): then a request that needs another window is
 * busy, not refused. */
static bool tuned_for_other(const rdof_bl_t *bl, const conn_t *c)
{
    const tune_t *T = &bl->tn[cport(c) - 1];
    if (port_retuning(bl, cport(c)))
        return true;
    if (T->conn >= 0)
        return T->conn != (int)(c - bl->c);
    if (T->ms_until > 0)
        return T->sess < 0 || T->sess != c->sess;
    return T->sess >= 0 && T->sess != c->sess;
}

/* A receive port's name in a reply: "" for the receiver's own while it hears on one alone */
static const char *port_name(int port) { return port_of(port) == 2 ? " (rx_port 2)" : ""; }

static void fail_tuned(rdof_bl_t *bl, conn_t *c, double mhz)
{
    const tune_t *T = &bl->tn[cport(c) - 1];
    if (T->sess < 0) {
        if (T->conn >= 0 || T->ms_until > 0)
            fail(bl, c, "busy", "%.4f MHz is outside the receiver's window%s, which %s has tuned for itself", mhz,
                 port_name(cport(c)), T->ms_until > 0 ? "the armed responder" : "another request");
        else
            fail(bl, c, "busy", "the receiver is being retuned (%.4f MHz)", mhz);
        return;
    }
    const session_t *s = &bl->s[T->sess];
    fail(bl, c, "busy", "%.4f MHz is outside the receiver's window%s, which session %s (%s) has tuned%s", mhz,
         port_name(cport(c)), s->id, s->label, T->conn >= 0 ? " for a request" : " until it ends or releases it");
}

/* Whether receive port `port` is in use by someone other than c (its session, its request): its tune, or a request
 * reading it. A port 1 tune then keeps the center the two share. */
static bool port_used(const rdof_bl_t *bl, int port, const conn_t *c)
{
    const tune_t *T = &bl->tn[port_of(port) - 1];
    const int ci = (int)(c - bl->c);
    if (T->retuning || (T->conn >= 0 && T->conn != ci) || (T->sess >= 0 && T->sess != c->sess))
        return true;
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        const conn_t *o = &bl->c[i];
        if (i != ci && o->state == C_ACTIVE && on_window(o) && cport(o) == port_of(port) &&
            (c->sess < 0 || o->sess != c->sess))
            return true;
    }
    return false;
}

/* Ask the platform for t on c's behalf (for its session, or for the request alone): false when it failed c. */
static bool tune_ask(rdof_bl_t *bl, conn_t *c, const rdof_bl_tune_t *t, double now)
{
    const int port = port_of(t->rx_port);
    tune_t *T = &bl->tn[port - 1];
    rdof_bl_window_t w;
    get_window(bl, &w);
    rdof_bl_tune_t tt = *t;
    tt.rx_port = port;
    if (port == 1 && live_ports(&w) > 1 && port_used(bl, 2, c))
        tt.keep_center = true;
    char why[200] = "";
    const char *code = bl->p.tune(bl->p.ctx, &tt, c->sess >= 0 ? bl->s[c->sess].id : "request", why, sizeof why);
    if (code) {
        fail(bl, c, code, "%s", why[0] ? why : "the receiver can't be tuned so");
        return false;
    }
    T->retuning = 1;
    T->since = now;
    T->sess = c->sess;
    T->wait = (int)(c - bl->c);
    T->untune_after = false;
    T->center0 = w.center_hz;
    T->ports0 = live_ports(&w);
    T->revert_wait = false;
    T->adding = false;
    T->ntaps = tt.ntaps > RDOF_BL_TAPS ? RDOF_BL_TAPS : tt.ntaps;
    for (int i = 0; i < T->ntaps; i++)
        T->taps_hz[i] = tt.taps_hz[i];
    return true;
}

static void untune_now(rdof_bl_t *bl, int port, double now)
{
    tune_t *T = &bl->tn[port_of(port) - 1];
    rdof_bl_window_t w;
    get_window(bl, &w);
    if (bl->p.untune)
        bl->p.untune(bl->p.ctx, port_of(port));
    T->tuned = false;
    T->retuning = 2;
    T->since = now;
    T->center0 = w.center_hz;
    T->ports0 = live_ports(&w);
    T->revert_wait = false;
}

/* Port 2 in use: its tune, or a request on it */
static bool port2_busy(const rdof_bl_t *bl)
{
    const tune_t *T = &bl->tn[1];
    if (T->retuning || T->tuned || T->sess >= 0 || T->conn >= 0)
        return true;
    for (int i = 0; i < RDOF_BL_CONNS; i++)
        if (bl->c[i].state == C_ACTIVE && on_window(&bl->c[i]) && cport(&bl->c[i]) == 2)
            return true;
    return false;
}

/* The tune's owner went (its session, its request, a release): the settings again, once a tune being applied has. */
static void tune_end(rdof_bl_t *bl, int port, double now)
{
    tune_t *T = &bl->tn[port_of(port) - 1];
    T->sess = T->conn = -1;
    T->ms_until = 0;
    if (T->retuning == 1) {
        T->untune_after = true;
    } else if (T->tuned && !T->retuning) {
        rdof_bl_window_t w;
        get_window(bl, &w);
        if (port_of(port) == 1 && w.ports_tuned && port2_busy(bl))
            T->revert_wait = true; /* one port again once port 2's users are done (tick_tune) */
        else
            untune_now(bl, port, now);
    }
}

/* Receive port `port`'s window changed (both ports' when the center they share moved): the streams cut from it end
 * (but `except`, the request the tune was for). */
static void window_changed(rdof_bl_t *bl, int port, bool moved, int except, double now, const char *what)
{
    const bool added = !moved && bl->tn[port_of(port) - 1].adding;
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        conn_t *c = &bl->c[i];
        if (i == except || c->state != C_ACTIVE || (!moved && cport(c) != port_of(port)))
            continue;
        if (added) { /* a tap added, the window as it was: a request whose channel stays hears on */
            const int k = c->ch >= 0 ? freq_on(bl, c->freq_hz / 1e6, port) : -1;
            if (c->ch < 0 || (k >= 0 && bl->f[k].ch == c->ch))
                continue;
        }
        if (c->op == OP_BURSTS || c->op == OP_LISTEN)
            bursts_done(bl, c, "retuned", now);
        else if (c->op == OP_CAPTURE || c->op == OP_TRIGGER || c->op == OP_RX)
            fail(bl, c, "busy", "the receiver%s %s", port_name(port), what);
    }
}

/* The tune's reply: the window and the receiver channels it has now, on its port. */
static void tuned_reply(rdof_bl_t *bl, conn_t *c)
{
    char win[480], list[1200];
    put_window_on(bl, cport(c), win, sizeof win);
    size_t k = 0;
    list[0] = 0;
    for (int i = 0; i < bl->nf && k < sizeof list; i++) {
        const rdof_bl_freq_t *f = &bl->f[i];
        char qid[40];
        if (f->ch < 0 || port_of(f->rx_port) != cport(c))
            continue;
        jstr(f->id, qid, sizeof qid);
        k += (size_t)snprintf(list + k, sizeof list - k, "%s{\"freq\":%.6f,\"ch\":%d,\"id\":%s}", k ? "," : "",
                              f->freq_hz / 1e6, f->ch, qid);
    }
    emit(bl, c, "{\"tuned\":{\"session\":\"%s\",\"rx_port\":%d,\"window\":%s,\"channels\":[%s]}}", bl->s[c->sess].id,
         cport(c), win, list);
    c->state = C_DONE;
}

/* A port's tune or untune being applied: done, failed, or still under way. */
static void tick_tune_1(rdof_bl_t *bl, int port, double now)
{
    tune_t *T = &bl->tn[port - 1];
    if (!T->retuning)
        return;
    char why[200] = "";
    const int st = bl->p.tune_state ? bl->p.tune_state(bl->p.ctx, port, why, sizeof why) : 1;
    if (st == 0 && now - T->since < RETUNE_MAX_S)
        return;
    rdof_bl_window_t w;
    get_window(bl, &w);
    if (st == 1 && now - T->since < RETUNE_MAX_S && !w.running) /* applied: done once the receiver runs again */
        return;
    const int was = T->retuning;
    /* port 2's window went with it: the center moved, or the ports switched */
    const bool moved = port == 1 && (fabs(w.center_hz - T->center0) > 1.0 || live_ports(&w) != T->ports0);
    T->retuning = 0;
    refresh_freqs(bl);
    if (was == 2) {
        window_changed(bl, port, moved, -1, now, "went back to its settings");
        return;
    }
    const int wi = T->wait;
    T->wait = -1;
    conn_t *wc = wi >= 0 && bl->c[wi].state == C_ACTIVE && bl->c[wi].op == OP_TUNE ? &bl->c[wi] : NULL;
    if (st != 1 && T->adding && st != 0) { /* a tap that couldn't be added: the tune it was for stays */
        T->adding = false;
        T->ntaps = T->ntaps0;
        if (wc)
            fail(bl, wc, "busy", "%s", why[0] ? why : "the receiver has no channel for another tap");
        return;
    }
    if (st != 1) { /* refused (the tune before it stays), or it never came back (then the settings again) */
        if (st == 0)
            snprintf(why, sizeof why, "the receiver didn't come back in %.0f s", RETUNE_MAX_S);
        if (wc)
            fail(bl, wc, st == 0 ? "unavailable" : "refused", "%s", why[0] ? why : "the receiver can't be tuned so");
        if (st == 0)
            T->tuned = true; /* it may yet */
        if (!T->tuned || st == 0 || T->untune_after || T->conn >= 0) {
            T->sess = T->conn = -1;
            if (T->tuned)
                untune_now(bl, port, now);
        }
        return;
    }
    T->tuned = true;
    window_changed(bl, port, moved, wi, now, "was retuned");
    T->adding = false;
    if (T->untune_after) { /* the owner went meanwhile */
        if (wc)
            fail(bl, wc, "refused", "the session ended");
        untune_now(bl, port, now);
        return;
    }
    if (!wc)
        return;
    if (wc->autotune) { /* a trigger or rx: in the window now */
        wc->op = OP_NONE;
        request(bl, wi, now);
    } else
        tuned_reply(bl, wc);
}

static void tick_tune(rdof_bl_t *bl, double now)
{
    tune_t *T1 = &bl->tn[0];
    if (T1->revert_wait && T1->sess < 0 && T1->conn < 0 && !T1->retuning && !port2_busy(bl))
        untune_now(bl, 1, now);
    if (!bl->tn[0].retuning && !bl->tn[1].retuning)
        return;
    for (int p = 1; p <= 2; p++)
        tick_tune_1(bl, p, now);
    for (int i = 0; i < RDOF_BL_CONNS; i++)
        if (bl->c[i].state == C_ACTIVE && bl->c[i].rerun && !port_retuning(bl, cport(&bl->c[i]))) {
            bl->c[i].rerun = false;
            request(bl, i, now);
        }
}

/* A tune's number or "auto" from a request: *v NAN when absent, autov for "auto"; false when it's neither. */
static bool tune_num(rdof_bl_t *bl, int root, const char *key, double *v, double autov)
{
    const rdof_jnode_t *n = rdof_jnode(&bl->doc, jget(bl, root, key));
    *v = NAN;
    if (!n || n->type == RDOF_JNULL)
        return true;
    if (n->type == RDOF_JSTR && !strcmp(n->str, "auto")) {
        *v = autov;
        return true;
    }
    if (n->type != RDOF_JNUM || !isfinite(n->num))
        return false;
    *v = n->num;
    return true;
}

/* {"op":"tune","session":S,"center":MHz|"auto","gain":dB|"auto","taps":[MHz,...],"rx_port":P}: the receive port's
 * window is the session's until it ends or releases it ("tune": true), as PUT /sdr under an exclusive lease. Port 2
 * shares port 1's center: its tune sets its taps and gain. */
static bool tune_ports(rdof_bl_t *bl, conn_t *c, int root, rdof_bl_tune_t *t);

static void op_tune(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, true))
        return;
    if (!bl->p.tune) {
        fail(bl, c, "unsupported", "this bench can't retune its receiver");
        return;
    }
    if (!req_rx_port(bl, c, root, false))
        return;
    const int port = cport(c);
    const tune_t *T = &bl->tn[port - 1];
    if (rerun_after_tune(bl, c)) /* a retune under way: this one when it's done */
        return;
    if (tuned_for_other(bl, c)) {
        if (T->sess < 0)
            fail(bl, c, "busy", "the receiver%s is tuned for another request", port_name(port));
        else
            fail(bl, c, "busy", "session %s (%s) has the receiver%s tuned", bl->s[T->sess].id, bl->s[T->sess].label,
                 port_name(port));
        return;
    }
    rdof_bl_tune_t t = {.ntaps = -1, .rx_port = port};
    double center, gain;
    if (!tune_num(bl, root, "center", &center, 0) || (isfinite(center) && center < 0)) {
        fail(bl, c, "bad_request", "center is MHz or \"auto\"");
        return;
    }
    if (port == 2 && !isnan(center)) {
        fail(bl, c, "bad_request", "rx_port 2 shares port 1's center: tune the center on rx_port 1");
        return;
    }
    if (!tune_num(bl, root, "gain", &gain, RDOF_BL_TUNE_AUTO)) {
        fail(bl, c, "bad_request", "gain is dB or \"auto\"");
        return;
    }
    t.center_hz = center > 0 ? center * 1e6 : center; /* 0: "auto"; NAN: as it is */
    t.gain_db = gain;
    if (jhas(bl, root, "rate") || jhas(bl, root, "ppm")) {
        fail(bl, c, "unsupported", "a tune sets the center, the gain and the taps; the rate and ppm are the bench's");
        return;
    }
    if (jhas(bl, root, "ports") && !tune_ports(bl, c, root, &t))
        return;
    const int arr = jget(bl, root, "taps");
    const rdof_jnode_t *a = rdof_jnode(&bl->doc, arr);
    if (a && a->type != RDOF_JNULL) {
        if (a->type != RDOF_JARR || a->count > RDOF_BL_TAPS) {
            fail(bl, c, "bad_request", "taps is a list of up to %d frequencies (MHz)", RDOF_BL_TAPS);
            return;
        }
        t.ntaps = 0;
        for (int i = 0; i < a->count; i++) {
            const rdof_jnode_t *f = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, arr, i));
            if (!f || f->type != RDOF_JNUM || !(f->num > 0)) {
                fail(bl, c, "bad_request", "a tap isn't a frequency (MHz)");
                return;
            }
            t.taps_hz[t.ntaps++] = f->num * 1e6;
        }
    }
    if (!tune_ask(bl, c, &t, now))
        return;
    bl->tn[port - 1].conn = -1;
    c->op = OP_TUNE;
    c->state = C_ACTIVE;
}

/* A tune's "ports" ([1] or [1, 2], or the count), into t->ports: on rx_port 1, where the front end can switch; a
 * switch only with nothing else on the receiver. false when it failed c. */
static bool tune_ports(rdof_bl_t *bl, conn_t *c, int root, rdof_bl_tune_t *t)
{
    const int arr = jget(bl, root, "ports");
    const rdof_jnode_t *a = rdof_jnode(&bl->doc, arr);
    int n = 0;
    if (a && a->type == RDOF_JNUM && (a->num == 1 || a->num == 2)) {
        n = (int)a->num;
    } else if (a && a->type == RDOF_JARR && (a->count == 1 || a->count == 2)) {
        n = a->count;
        for (int i = 0; i < a->count; i++) {
            const rdof_jnode_t *f = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, arr, i));
            if (!f || f->type != RDOF_JNUM || f->num != i + 1)
                n = 0;
        }
    }
    if (!n) {
        fail(bl, c, "bad_request", "ports is [1] or [1, 2]");
        return false;
    }
    if (cport(c) != 1) {
        fail(bl, c, "bad_request", "ports is rx_port 1's: the receiver's ports, which share its center");
        return false;
    }
    rdof_bl_window_t w;
    get_window(bl, &w);
    const int now_n = live_ports(&w), most = w.ports_max > now_n ? w.ports_max : now_n;
    if (n > most) {
        fail(bl, c, "unsupported", "this bench's receiver hears on one port");
        return false;
    }
    if (n != now_n) { /* the switch stops the receiver's stream: no one else on it */
        for (int i = 0; i < RDOF_BL_CONNS; i++) {
            const conn_t *o = &bl->c[i];
            if (o != c && o->state == C_ACTIVE && on_window(o) && (c->sess < 0 || o->sess != c->sess)) {
                fail(bl, c, "busy", "switching the receiver to %d port%s needs it to itself, and another request is "
                     "using it", n, n > 1 ? "s" : "");
                return false;
            }
        }
        if (n < now_n && port2_busy(bl)) {
            fail(bl, c, "busy", "rx_port 2 is in use");
            return false;
        }
    }
    t->ports = n;
    return true;
}

/* A request with no session, at a frequency in the window, while another such request's own tune holds the port:
 * its tap added to that tune, the center and the taps there as they are (the requests on them hear on). The tune
 * then lasts as long as any request on it. False when it can't be shared so (a session's tune, a retune under way,
 * its taps all used). */
static bool share_tap(rdof_bl_t *bl, conn_t *c, double mhz, double now)
{
    const int ci = (int)(c - bl->c), port = cport(c);
    tune_t *T = &bl->tn[port - 1];
    if (c->sess >= 0 || T->sess >= 0 || T->conn < 0 || T->conn == ci || !T->tuned || T->ms_until > 0 ||
        port_retuning(bl, port) || T->ntaps < 1 || T->ntaps >= RDOF_BL_TAPS)
        return false;
    rdof_bl_tune_t t = {.center_hz = NAN, .gain_db = NAN, .ntaps = T->ntaps + 1, .rx_port = port};
    for (int i = 0; i < T->ntaps; i++)
        t.taps_hz[i] = T->taps_hz[i];
    t.taps_hz[T->ntaps] = mhz * 1e6;
    const int owner = T->conn, n0 = T->ntaps;
    if (!tune_ask(bl, c, &t, now))
        return true; /* failed c */
    T->conn = owner, T->adding = true, T->ntaps0 = n0;
    c->op = OP_TUNE;
    c->autotune = true;
    c->state = C_ACTIVE;
    emit(bl, c, "{\"note\":\"tuning the receiver%s to %.4f MHz for this request (a tap more on another request's "
         "tune, the center as it is)\"}", port_name(port), mhz);
    return true;
}

/* A request's frequency is outside the window, or has no channel (a trigger, rx, capture, bursts): busy while its
 * port's tune is someone else's; with nothing else using that port's window, a tune of its own there (with or without
 * a session: the request's connection holds it) for as long as the request lasts; else refused. Outside the window
 * the center moves (the frequency an eighth of the rate above it, clear of the DC, as benchapi's capture() does);
 * in it, the center stays and the tune is a tap on the frequency. Port 2 shares port 1's center: a tap there, in the
 * window as it is. */
static void outside(rdof_bl_t *bl, conn_t *c, int root, double mhz, const rdof_bl_window_t *w, double now)
{
    const int ci = (int)(c - bl->c), port = cport(c);
    const tune_t *T = &bl->tn[port - 1];
    if (isfinite(mhz) && rerun_after_tune(bl, c)) /* a retune under way: this asks again when it's done */
        return;
    const bool in = isfinite(mhz) && mhz * 1e6 >= w->lo_hz && mhz * 1e6 <= w->hi_hz;
    if (in && bl->p.tune && !(jhas(bl, root, "tune") && !jbool(bl, root, "tune")) && share_tap(bl, c, mhz, now))
        return;
    if (isfinite(mhz) && tuned_for_other(bl, c)) {
        fail_tuned(bl, c, mhz);
        return;
    }
    const char *why = NULL;
    if (!isfinite(mhz) || !bl->p.tune || (jhas(bl, root, "tune") && !jbool(bl, root, "tune")))
        why = "";
    else if (T->conn == ci)
        why = " (after its tune)";
    else if (T->sess >= 0)
        why = " (as the session tuned it)";
    else if (port == 2 && (mhz * 1e6 < w->lo_hz || mhz * 1e6 > w->hi_hz))
        why = ": rx_port 2 shares port 1's center (tune it on rx_port 1)";
    for (int i = 0; !why && i < RDOF_BL_CONNS; i++) {
        const conn_t *o = &bl->c[i];
        if (i != ci && o->state == C_ACTIVE && on_window(o) && cport(o) == port) {
            fail(bl, c, "busy", "%.4f MHz is %s%s, and another request is using it", mhz,
                 in ? "in none of the receiver's channels" : "outside the receiver's window", port_name(port));
            return;
        }
    }
    if (why && in) {
        fail(bl, c, "refused", "%.4f MHz is in none of the receiver's channels%s%s%s", mhz, port_name(port), why,
             T->sess >= 0 && T->sess == c->sess ? ": put it in the tune's taps" : "");
        return;
    }
    if (why) {
        fail(bl, c, "refused", "%.4f MHz is outside the receiver's window (%.4f-%.4f MHz)%s", mhz, w->lo_hz / 1e6,
             w->hi_hz / 1e6, why);
        return;
    }
    rdof_bl_tune_t t = {.center_hz = port == 2 || in ? NAN : mhz * 1e6 - w->fs / 8, .gain_db = NAN, .ntaps = 1,
                        .taps_hz = {mhz * 1e6}, .rx_port = port};
    if (!tune_ask(bl, c, &t, now))
        return;
    bl->tn[port - 1].conn = ci;
    c->op = OP_TUNE;
    c->autotune = true;
    c->state = C_ACTIVE;
    emit(bl, c, "{\"note\":\"tuning the receiver%s to %.4f MHz for this request%s\"}", port_name(port), mhz,
         in ? " (a tap, the center as it is)" : "");
}

/* ── run: the bench tools' jobs (section 14.3) ────────────────────────────── */

static double utc_now(const rdof_bl_t *bl, double now) { return bl->p.utc ? bl->p.utc(bl->p.ctx) : now; }

/* A line of the tool's log (Python logging's "%(asctime)s %(message)s") on err. */
/* What the job measured about its transmission, one frame a line. */
static void tx_events(rdof_bl_t *bl, conn_t *c)
{
    char b[256];
    while (bl->p.tx_event && bl->p.tx_event(bl->p.ctx, b, sizeof b))
        emit(bl, c, "{\"tx_event\":%s}", b);
}

static void run_log(rdof_bl_t *bl, conn_t *c, double now, const char *fmt, ...)
{
    char msg[300], line[340];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    const double t = utc_now(bl, now);
    const time_t s = (time_t)t;
    struct tm tm;
    gmtime_r(&s, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    snprintf(line, sizeof line, "%s,%03d %s", ts, (int)((t - (double)s) * 1000) % 1000, msg);
    jstr(line, c->job->esc, sizeof c->job->esc);
    emit(bl, c, "{\"err\":%s}", c->job->esc);
}

/* A job off the nominal deviation says so in its log, once it has the transmitter. */
static void dev_note(rdof_bl_t *bl, conn_t *c, double now, const rdof_bj_job_t *j)
{
    if (j->dev_scale != 1.0)
        run_log(bl, c, now, "--dev-scale %.2f: the DMR deviation is %.2f of nominal (+-%.0f / +-%.0f Hz)",
                j->dev_scale, j->dev_scale, 1944 * j->dev_scale, 648 * j->dev_scale);
    if (j->noise.bw_hz > 0)
        run_log(bl, c, now, "noise: %.0f Hz wide, %+.0f Hz from the carrier, %.1f dB under it (%.1f dBm against "
                "power_dbm %.1f)", j->noise.bw_hz, j->noise.offset_hz, j->noise.cn_db, j->power_dbm - j->noise.cn_db,
                j->power_dbm);
}

static void run_exit(rdof_bl_t *bl, conn_t *c, int code, const char *killed)
{
    if (c->job && c->job->txh_on) { /* how the transmit stream did, a record of its own before the exit */
        char f[200];
        txh_fault(bl, &c->job->txh0, f, sizeof f);
        if (f[0])
            emit(bl, c, "{%s}", f);
        c->job->txh_on = false;
    }
    if (killed) {
        char q[200];
        jstr(killed, q, sizeof q);
        emit(bl, c, "{\"exit\":%d,\"killed\":%s}", code, q);
    } else {
        emit(bl, c, "{\"exit\":%d}", code);
    }
    c->state = C_DONE;
}

typedef struct {
    rdof_bl_t *bl;
    conn_t *c;
} run_ctx_t;

/* A record of the listener: an out line. */
static void run_out(void *ctx, const char *line)
{
    run_ctx_t *r = ctx;
    jstr(line, r->c->job->esc, sizeof r->c->job->esc);
    emit(r->bl, r->c, "{\"out\":%s}", r->c->job->esc);
}

/* A file the job writes (--ambe-out): its bytes go to the client, the output buffer grown to hold them. */
static void run_file(void *ctx, const char *name, const uint8_t *b, size_t n)
{
    run_ctx_t *r = ctx;
    conn_t *c = r->c;
    char q[160], hdr[220];
    jstr(name, q, sizeof q);
    const int hn = snprintf(hdr, sizeof hdr, "{\"file\":%s,\"bytes\":%zu}\n", q, n);
    if (room(c) < (size_t)hn + n) {
        const size_t need = c->ol + (size_t)hn + n + RDOF_BL_OUT;
        uint8_t *p = RDOF_BL_MALLOC(need);
        if (!p) {
            run_log(r->bl, c, 0, "%s: no memory for %zu bytes", name, n);
            return;
        }
        out_peek(c, p, c->ol);
        free(c->out);
        c->out = p, c->ocap = need, c->oh = 0;
    }
    put_bytes(c, hdr, (size_t)hn);
    put_bytes(c, b, n);
}

static void job_end(rdof_bl_t *bl, conn_t *c)
{
    job_t *J = c->job;
    if (!J)
        return;
    if (J->tx_open && bl->p.tx_close)
        bl->p.tx_close(bl->p.ctx);
    if (J->rpt_open && bl->p.rpt_close)
        bl->p.rpt_close(bl->p.ctx);
    if (J->ob_open && bl->p.ob_close)
        bl->p.ob_close(bl->p.ctx);
    if (bl->tx_conn >= 0 && &bl->c[bl->tx_conn] == c)
        bl->tx_conn = -1;
    if (J->listening)
        bl->n_bursts--;
    rdof_bj_listen_free(&J->lis);
    free(J->b);
    free(J->ob_late);
    free(J);
    c->job = NULL;
}

static void run_listen(rdof_bl_t *bl, conn_t *c, double now, double secs)
{
    job_t *J = c->job;
    rdof_bj_listen_init(&J->lis, J->job.json, J->job.ambe_out[0] != 0);
    J->listening = true;
    bl->n_bursts++;
    J->until = now + secs;
    J->state = J_LISTEN;
}

static bool reach_tune(rdof_bl_t *bl, conn_t *c, int root, double mhz, bool hears, bool tx, double now);
/* A bench_repeater job: it waits for the modem, as a transmit job, with both frequencies claimed. */
static void rpt_run(rdof_bl_t *bl, conn_t *c, job_t *J, int root, double now)
{
    const rdof_bj_job_t *j = &J->job;
    /* a D-STAR or YSF parrot keys on one frequency, never while it hears: a simplex modem runs it */
    const char *kind = j->rx_mhz == j->tx_mhz ? "parrot" : "repeater";
    const char *no = !bl->p.rpt_open ? "this bench runs no duplex repeater jobs"
                   : cannot(bl, kind) ? cannot(bl, kind)
                   : bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
    if (no) {
        free(J);
        fail(bl, c, "unsupported", "%s", no);
        return;
    }
    if (j->rpt_mode != RDOF_MODE_DMR && !(bl->p.rpt_modes & (1u << j->rpt_mode))) {
        const char *mode = j->rpt_mode == RDOF_MODE_P25 ? "p25" : j->rpt_mode == RDOF_MODE_DSTAR ? "dstar"
                         : j->rpt_mode == RDOF_MODE_YSF ? "ysf" : "nxdn";
        free(J);
        fail(bl, c, "unsupported", "bench_repeater --mode %s isn't done here: an MMDVM modem's own P25, NXDN, "
             "D-STAR and YSF modes run it (rdofradio --mmdvm)", mode);
        return;
    }
    const double rx = j->rx_mhz, tx = j->tx_mhz;
    /* an input no channel decodes: the receiver tuned there for the job, as any job that hears (the Pluto). A
       modem's own receiver hears the input (rpt_own_rx): no channel needed there. */
    if (!bl->p.rpt_own_rx && tx_ok(bl, tx) && reach_tune(bl, c, root, rx, true, false, now)) {
        free(J);
        return;
    }
    const int kr = freq_index(bl, rx);
    if (!bl->p.rpt_own_rx && (kr < 0 || bl->f[kr].ch < 0 || !(bl->f[kr].caps & RDOF_BL_CAP_DMR))) {
        free(J);
        fail(bl, c, "refused", "no receiver channel decodes DMR at %.4f MHz (the repeater's input) on this bench", rx);
        return;
    }
    if (!tx_ok(bl, tx)) {
        free(J);
        fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", tx);
        return;
    }
    c->job = J;
    c->op = OP_RUN;
    J->stop = c->stop_early;
    c->ch = kr >= 0 ? bl->f[kr].ch : -1;
    J->max_s = jnum(bl, root, "max_s", 0);
    J->id = ++bl->next_seq;
    c->nfreqs = j->rx_mhz == j->tx_mhz ? 1 : 2; /* a D-STAR parrot: one */
    c->freqs[0] = j->rx_mhz, c->freqs[1] = j->tx_mhz;
    wait_start(bl, c, W_MODEM, root, now);
    if (c->expect_s <= 0)
        c->expect_s = j->seconds + 3.0;
}

/* An outbound's voice calls, built before anything keys: false (the job freed, the request failed) when the bench
 * can't send them or there's no memory. */
static bool ob_build(rdof_bl_t *bl, conn_t *c, job_t *J)
{
    const rdof_bj_job_t *j = &J->job;
    if (!bl->p.ob_push) {
        free(J);
        fail(bl, c, "unsupported", "bench_tx outbound --voice isn't done here: this bench sends idle bursts only");
        return false;
    }
    int total = 0;
    for (int i = 0; i < j->ob_ncalls; i++) {
        J->ob_off[i] = total;
        total += rdof_bj_ob_call_build(j, i, NULL, 0);
    }
    J->ob_off[j->ob_ncalls] = total;
    J->b = RDOF_BL_CALLOC((size_t)total, sizeof *J->b);
    J->ob_late = RDOF_BL_CALLOC((size_t)total, 1);
    if (!J->b || !J->ob_late) {
        free(J->b);
        free(J->ob_late);
        free(J);
        fail(bl, c, "busy", "no memory for the outbound's voice (%d bursts)", total);
        return false;
    }
    for (int i = 0; i < j->ob_ncalls; i++) {
        rdof_bj_ob_call_build(j, i, J->b + J->ob_off[i], J->ob_off[i + 1] - J->ob_off[i]);
        J->ob_k0[i] = -1;
    }
    J->nb = total;
    return true;
}

/* A bench_tx outbound job: it waits for the modem, as a transmit job, its frequency claimed. */
/* A job's frequency the receiver can't serve as tuned: no channel decodes DMR there for a job that hears, or it is
 * past the transmitter's reach around the center (a W12's 1 MHz) for one that transmits. A bench job comes first:
 * a tune of its own there (outside), when the bench can. True: asked for, or refused (the request runs again once
 * it applies); false: nothing needed, or no tune here (as before: the job finds out). */
static bool reach_tune(rdof_bl_t *bl, conn_t *c, int root, double mhz, bool hears, bool tx, double now)
{
    if (!isfinite(mhz) || !bl->p.tune)
        return false;
    rdof_bl_window_t w;
    get_window(bl, &w);
    if (!w.running || w.fs <= 0)
        return rerun_after_tune(bl, c);
    const int k = freq_on(bl, mhz, cport(c));
    const bool no_rx = hears && (k < 0 || bl->f[k].ch < 0 || !(bl->f[k].caps & RDOF_BL_CAP_DMR));
    const bool no_tx = tx && w.tx_hi_hz > w.tx_lo_hz && (mhz * 1e6 < w.tx_lo_hz || mhz * 1e6 > w.tx_hi_hz);
    if (!no_rx && !no_tx)
        return false;
    if (no_tx && cport(c) == 2) { /* port 2's tune moves no LO */
        fail(bl, c, "refused", "%.4f MHz is outside the transmitter's reach (%.4f-%.4f MHz); with rx_port 2 the "
             "job moves no LO", mhz, w.tx_lo_hz / 1e6, w.tx_hi_hz / 1e6);
        return true;
    }
    outside(bl, c, root, mhz, &w, now);
    return true;
}

static void ob_run(rdof_bl_t *bl, conn_t *c, job_t *J, int root, double now)
{
    const rdof_bj_job_t *j = &J->job;
    const char *no = !bl->p.ob_open ? "this bench runs no outbound jobs"
                   : cannot(bl, "outbound") ? cannot(bl, "outbound")
                   : bl->p.ob_can ? bl->p.ob_can(bl->p.ctx)
                   : bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
    if (no) {
        free(J);
        fail(bl, c, "unsupported", "%s", no);
        return;
    }
    const double mhz = j->freq_mhz;
    if (!tx_ok(bl, mhz)) {
        free(J);
        fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", mhz);
        return;
    }
    double max_key_s = 0, max_dbm = NAN;
    int power = -1;
    if (bl->p.tx_limits)
        bl->p.tx_limits(bl->p.ctx, &max_key_s, &max_dbm, &power);
    if (bl->p.tx_limits && j->seconds > max_key_s + 1e-9) { /* refused here, not after "started" */
        const double s = j->seconds;
        free(J);
        fail(bl, c, "refused", "%.1f s is longer than this bench's max_key_s %.1f s (info.tx)", s, max_key_s);
        return;
    }
    if (reach_tune(bl, c, root, mhz, false, true, now)) {
        free(J);
        return;
    }
    const int k = freq_index(bl, mhz);
    if (j->ob_ncalls && !ob_build(bl, c, J))
        return;
    c->job = J;
    c->op = OP_RUN;
    J->stop = c->stop_early;
    c->ch = k >= 0 ? bl->f[k].ch : -1;
    J->max_s = jnum(bl, root, "max_s", 0);
    J->id = ++bl->next_seq;
    c->nfreqs = 1;
    c->freqs[0] = j->freq_mhz;
    wait_start(bl, c, W_MODEM, root, now);
    if (c->expect_s <= 0)
        c->expect_s = j->seconds + 3.0;
}

/* Why a transmit job's burst family can't go as built on the bench's path now (NULL: it can). */
/* A job whose bursts must go out as it built them (tx_open's as_built). */
static bool as_built(const rdof_bj_job_t *j)
{
    if (j->cmd == RDOF_BJ_RAW)
        return true; /* the client's bursts: never framed again */
    if (j->cmd != RDOF_BJ_VOICE && j->cmd != RDOF_BJ_CSBK && j->cmd != RDOF_BJ_DATA)
        return false;
    return j->family != RDOF_FAMILY_MS || rdof_bj_offsets(j) || /* the carrier moved: the raw modem's */
           (j->cmd == RDOF_BJ_VOICE && (j->headers >= 0 || j->terminators >= 0 || j->late >= 0));
}

static const char *family_why(rdof_bl_t *bl, const rdof_bj_job_t *j)
{
    if (j->cmd != RDOF_BJ_VOICE && j->cmd != RDOF_BJ_CSBK && j->cmd != RDOF_BJ_DATA)
        return NULL;
    if (as_built(j))
        return NULL; /* not through the router: the family goes as asked */
    return bl->p.tx_why_family ? bl->p.tx_why_family(bl->p.ctx, j->family) : NULL;
}

static double lead_s(const job_t *J);

/* The longest key-up the bench allows (info.tx); no limit known: INFINITY. */
static double tx_max_key_s(rdof_bl_t *bl)
{
    double max_key_s = INFINITY, max_dbm = NAN;
    int power = -1;
    if (bl->p.tx_limits)
        bl->p.tx_limits(bl->p.ctx, &max_key_s, &max_dbm, &power);
    return max_key_s;
}

/* A transmit job's key-up (each of its parts is as long): the most it may come to, and past the limit its bursts
 * counted, built into J->b (run_build builds them again). */
static double longest_key_s(job_t *J, double limit)
{
    const double most = lead_s(J) + J->maxb * RDOF_BENCHTX_BURST_S;
    if (most <= limit + 1e-9)
        return most;
    char err[200];
    const int n = rdof_bj_build(&J->job, 0, J->b, J->maxb, J->note, J->done, sizeof J->note, err, sizeof err);
    return n < 0 ? 0 : lead_s(J) + n * RDOF_BENCHTX_BURST_S; /* can't be built: the job says why when it runs */
}

/* A voice job's lead and lead_ms (bench-api.md 14.3) into l: false when refused (said). */
static bool lead_of(rdof_bl_t *bl, conn_t *c, int obj, const rdof_bj_job_t *j, rdof_keylead_t *l)
{
    memset(l, 0, sizeof *l);
    if (!jhas(bl, obj, "lead") && !jhas(bl, obj, "lead_ms"))
        return true;
    if (j->cmd != RDOF_BJ_VOICE) {
        fail(bl, c, "bad_request", "lead, lead_ms: voice jobs only");
        return false;
    }
    if (!bl->p.tx_lead || !BL_LEAD) {
        const char *no = cannot(bl, "lead");
        fail(bl, c, "unsupported", "lead: %s",
             no ? no : "this bench's transmitter sends no lead before a call (the SDR modem does)");
        return false;
    }
#if BL_LEAD
    char why[200];
    if (!rdof_keylead_parse(&bl->doc, obj, j->family, j->cc, l, why, sizeof why)) {
        fail(bl, c, "bad_request", "%s", why);
        return false;
    }
#endif
    return true;
}

static void op_run(rdof_bl_t *bl, conn_t *c, int ci, int root, double now)
{
    (void)ci;
    if (!req_session(bl, c, root, false))
        return;
    const int jo = jget(bl, root, "job");
    const rdof_jnode_t *jn = rdof_jnode(&bl->doc, jo);
    if (!jn || jn->type != RDOF_JOBJ) {
        fail(bl, c, "unsupported", "the gateway runs the bench tools' jobs (bench_tx.py), not programs");
        return;
    }
    job_t *J = RDOF_BL_CALLOC(1, sizeof *J);
    if (!J) {
        fail(bl, c, "busy", "no memory for the job");
        return;
    }
    char why[200];
    if (!rdof_bj_parse(&bl->doc, jo, &J->job, J->ambe, sizeof J->ambe, why, sizeof why)) {
        free(J);
        fail(bl, c, "unsupported", "%s", why);
        return;
    }
    const rdof_bj_job_t *j = &J->job;
    if (j->dev_scale != 1.0 && j->cmd != RDOF_BJ_LISTEN && cannot(bl, "dev_scale")) {
        free(J);
        fail(bl, c, "unsupported", "--dev-scale: %s", cannot(bl, "dev_scale"));
        return;
    }
    if (j->cmd != RDOF_BJ_LISTEN && j->cmd != RDOF_BJ_REPEATER &&
        !noise_of(bl, c, jo, j->power_dbm, false, &J->job.noise)) {
        free(J);
        return;
    }
    if (!lead_of(bl, c, jo, j, &J->lead)) {
        free(J);
        return;
    }
    /* "rx_port": where a listen job, or a transmit job's listen after, hears */
    if (!req_rx_port(bl, c, root, false)) {
        free(J);
        return;
    }
    if (cport(c) == 2 && (j->cmd == RDOF_BJ_REPEATER || j->cmd == RDOF_BJ_OUTBOUND)) {
        free(J);
        fail(bl, c, "unsupported", "rx_port 2: a repeater or outbound job hears on the receiver's own port");
        return;
    }
    if (!req_tx_port(bl, c, root)) {
        free(J);
        return;
    }
    if (c->txport == 2 && j->cmd == RDOF_BJ_REPEATER) {
        free(J);
        fail(bl, c, "unsupported", "tx_port 2: a repeater job sends on the transmitter's own port");
        return;
    }
    if (j->cmd == RDOF_BJ_REPEATER) {
        rpt_run(bl, c, J, root, now);
        return;
    }
    if (j->cmd == RDOF_BJ_OUTBOUND) {
        ob_run(bl, c, J, root, now);
        return;
    }
    const char *fam = family_why(bl, j);
    if (fam) {
        free(J);
        fail(bl, c, "unsupported", "--family: %s", fam);
        return;
    }
    const double mhz = j->freq_mhz;
    const bool tx = j->cmd != RDOF_BJ_LISTEN;
    const bool hears = !tx || j->listen_after > 0;
    if ((!tx || tx_ok(bl, mhz)) && reach_tune(bl, c, root, mhz, hears, tx, now)) {
        free(J);
        return;
    }
    const int k = freq_on(bl, j->freq_mhz, cport(c));
    if (hears && (k < 0 || bl->f[k].ch < 0 || !(bl->f[k].caps & RDOF_BL_CAP_DMR))) {
        free(J);
        fail(bl, c, "refused", "no receiver channel decodes DMR at %.4f MHz on this bench", mhz);
        return;
    }
    if (tx) {
        const char *no = !bl->p.tx_open ? "this bench runs no transmit jobs" : bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
        if (no) {
            free(J);
            fail(bl, c, "unsupported", "%s", no);
            return;
        }
        if (!tx_ok(bl, mhz)) {
            free(J);
            fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", mhz);
            return;
        }
        if (rdof_bj_offsets(j) && !bl->p.tx_offset) {
            free(J);
            fail(bl, c, "unsupported", "--offset-hz, --offset-sweep: this bench can't move its carrier");
            return;
        }
        J->maxb = rdof_bj_max_bursts(j);
        J->b = J->maxb > 0 ? RDOF_BL_MALLOC(sizeof *J->b * (size_t)J->maxb) : NULL;
        if (!J->b) {
            free(J);
            fail(bl, c, "busy", "no memory for the job's bursts");
            return;
        }
        J->nparts = rdof_bj_parts(j);
        const double max_key_s = tx_max_key_s(bl), key_s = longest_key_s(J, max_key_s);
        if (key_s > max_key_s + 1e-9) { /* refused here, not cut on the air */
            free(J->b);
            free(J);
            fail(bl, c, "refused", "%.2f s of key time is longer than this bench's max_key_s %.1f s (info.tx)", key_s,
                 max_key_s);
            return;
        }
    }
    c->job = J;
    c->op = OP_RUN;
    J->stop = c->stop_early;
    c->ch = k >= 0 ? bl->f[k].ch : -1;
    J->max_s = jnum(bl, root, "max_s", 0);
    J->id = ++bl->next_seq;
    if (tx) {
        c->nfreqs = 1;
        c->freqs[0] = j->freq_mhz;
        wait_start(bl, c, W_MODEM, root, now);
        if (c->expect_s <= 0)
            c->expect_s = J->nparts * (rdof_bj_gap(j) + 0.06 * J->maxb + lead_s(J)) + 1.0;
        return;
    }
    c->state = C_ACTIVE;
    J->started = now;
    emit(bl, c, "{\"started\":%ld}", J->id);
    run_log(bl, c, now, "listening on %.4f MHz cc %d for %.0f s", j->freq_mhz, j->cc, j->seconds);
    run_listen(bl, c, now, j->seconds);
}

/* The modem is the job's: key up. */
static void run_granted(rdof_bl_t *bl, conn_t *c, int ci, double now)
{
    job_t *J = c->job;
    bl->tx_conn = ci;
    J->started = now;
    J->state = J_OPEN;
    emit(bl, c, "{\"started\":%ld}", J->id);
}

static void run_heard(rdof_bl_t *bl, conn_t *c, const rdof_bl_burst_t *b)
{
    run_ctx_t r = {bl, c};
    rdof_bj_listen_burst(&c->job->lis, b, run_out, &r);
}

/* The next key-up's bursts: false when the job ended (an error). */
static bool run_build(rdof_bl_t *bl, conn_t *c, double now)
{
    job_t *J = c->job;
    char err[200];
    J->note[0] = J->done[0] = 0;
    J->nb = rdof_bj_build(&J->job, J->part, J->b, J->maxb, J->note, J->done, sizeof J->note, err, sizeof err);
    if (J->nb < 0) {
        run_log(bl, c, now, "%s", err);
        run_exit(bl, c, 1, NULL);
        return false;
    }
    if (J->note[0])
        run_log(bl, c, now, "%s", J->note);
    J->bi = 0;
    J->step = -1;
    J->state = J_SEND;
    return true;
}

/* The lead as sent (s), 0 none. */
static double lead_s(const job_t *J)
{
#if BL_LEAD
    return J->lead.kind ? rdof_keylead_ms(&J->lead) / 1000.0 : 0.0;
#else
    (void)J;
    return 0.0;
#endif
}

/* A key-up's lead, handed to the transmitter before its first burst, and its record. false: refused (the job's
 * over). */
static bool run_lead(rdof_bl_t *bl, conn_t *c, double now)
{
    job_t *J = c->job;
#if BL_LEAD
    if (!J->lead.kind)
        return true;
    double ks = 0;
    const char *no = bl->p.tx_lead(bl->p.ctx, &J->lead, &ks);
    if (no) {
        run_log(bl, c, now, "can't send the lead: %s", no);
        run_exit(bl, c, 1, NULL);
        return false;
    }
    const char *name = rdof_keylead_name(&J->lead);
    const double ms = rdof_keylead_ms(&J->lead);
    run_log(bl, c, now, "lead: %s for %.1f ms before the first header, the key-up %.1f ms before its sync", name, ms,
            ks * 1000.0);
    char line[240];
    snprintf(line, sizeof line,
             "{\"type\":\"lead\",\"call\":%d,\"lead\":\"%s\",\"lead_ms\":%.1f,\"key_t\":%.3f,\"t\":%.3f,"
             "\"key_to_sync_ms\":%.2f}",
             J->part + 1, name, ms, J->key_t, J->key_t + ks, ks * 1000.0);
    run_ctx_t r = {bl, c};
    run_out(&r, line);
#else
    (void)bl, (void)now, (void)J;
#endif
    return true;
}

/* Before burst J->bi goes: the carrier offset of its step (bench-api.md 14.3), a sweep's step record when it starts
 * one. false: the platform refused it (the job is over). */
static bool run_step(rdof_bl_t *bl, conn_t *c, double now)
{
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    if (J->bi == 0) {
        J->key_t = utc_now(bl, now);
        if (!run_lead(bl, c, now))
            return false;
    }
    if (!rdof_bj_offsets(j))
        return true;
    const int k = rdof_bj_step_of(j, J->bi);
    if (k == J->step)
        return true;
    const double hz = rdof_bj_step_hz(j, k);
    const char *no = bl->p.tx_offset(bl->p.ctx, hz);
    if (no) {
        run_log(bl, c, now, "can't move the carrier: %s", no);
        run_exit(bl, c, 1, NULL);
        return false;
    }
    J->step = k;
    if (j->steps <= 0) {
        run_log(bl, c, now, "the carrier %+.0f Hz from %.4f MHz", hz, j->freq_mhz);
        return true;
    }
    int last = J->bi;
    while (last + 1 < J->nb && rdof_bj_step_of(j, last + 1) == k)
        last++;
    char line[200];
    snprintf(line, sizeof line,
             "{\"type\":\"step\",\"step\":%d,\"steps\":%d,\"offset_hz\":%.1f,\"t\":%.3f,\"superframes\":[%d,%d],"
             "\"bursts\":[%d,%d]}",
             k, j->steps, hz, J->key_t + J->bi * 0.06, k * j->sf_per_step, (k + 1) * j->sf_per_step - 1, J->bi, last);
    run_ctx_t r = {bl, c};
    run_out(&r, line);
    return true;
}

/* A repeater record: an out line with --json, else the tool's log line. */
static void rpt_out(void *ctx, const char *line)
{
    run_ctx_t *r = ctx;
    if (r->c->job->job.json)
        run_out(ctx, line);
    else
        run_log(r->bl, r->c, 0, "%s", line);
}

static void tick_rpt(rdof_bl_t *bl, conn_t *c, double now)
{
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    run_ctx_t rc = {bl, c};
    char why[200] = "", body[96];
    switch (J->state) {
    case J_OPEN: {
        const rdof_bl_rpt_cfg_t cfg = {(uint32_t)lround(j->rx_mhz * 1e6), (uint32_t)lround(j->tx_mhz * 1e6), j->cc,
                                       {.dbm = j->power_dbm, .level = j->power, .dev_scale = j->dev_scale},
                                       j->hang, j->call_hang, j->slots, j->rpt_mode};
        J->rpt.mode = j->rpt_mode;
        set_tx_port(bl, NULL);
        if (!bl->p.rpt_open(bl->p.ctx, &cfg, why, sizeof why)) {
            run_log(bl, c, now, "can't run the repeater: %s", why[0] ? why : "the transmitter is busy");
            run_exit(bl, c, 1, NULL);
            return;
        }
        J->rpt_open = true;
        txh_mark(bl, J);
        if (why[0])
            run_log(bl, c, now, "%s", why);
        dev_note(bl, c, now, j);
        J->until = now + 15.0;
        J->state = J_RPT_SETUP;
        break;
    }
    case J_RPT_SETUP: {
        const int st = bl->p.rpt_state(bl->p.ctx, why, sizeof why);
        if (st < 0 || (st == 0 && now > J->until)) {
            run_log(bl, c, now, "the repeater didn't start: %s", st < 0 ? why : "no answer in 15 s");
            run_exit(bl, c, 1, NULL);
            return;
        }
        if (st == 0)
            break;
        const char *mname = j->rpt_mode == RDOF_MODE_P25 ? "P25" : j->rpt_mode == RDOF_MODE_DSTAR ? "D-STAR"
                          : j->rpt_mode == RDOF_MODE_YSF ? "YSF" : "NXDN";
        if (j->rpt_mode != RDOF_MODE_DMR && j->rx_mhz == j->tx_mhz)
            run_log(bl, c, now, "rfg %s parrot %.4f MHz: each call played back 1 s after it ends", mname, j->rx_mhz);
        else if (j->rpt_mode != RDOF_MODE_DMR)
            run_log(bl, c, now, "rfg repeater RX %.4f TX %.4f MHz %s", j->rx_mhz, j->tx_mhz, mname);
        else
            run_log(bl, c, now, "rfg repeater RX %.4f TX %.4f MHz cc %d", j->rx_mhz, j->tx_mhz, j->cc);
        if (j->beacon)
            run_log(bl, c, now, "beacon every %.1f s for %.1f s, first after %.1f s", j->beacon, j->beacon_len,
                    j->beacon_phase);
        J->started = now;
        J->ends = now + j->seconds;
        J->state = J_RPT_RUN;
    } /* fall through */
    case J_RPT_RUN: {
        rdof_bl_rpt_ev_t ev;
        while (bl->p.rpt_event(bl->p.ctx, &ev)) {
            const double t = ev.t > 0 ? ev.t : utc_now(bl, now);
            if (ev.kind == RDOF_BL_RPT_HEARD) {
                rdof_bj_rpt_heard(&J->rpt, t, ev.slot, ev.control, ev.burst, ev.rssi, rpt_out, &rc);
            } else if (ev.kind == RDOF_BL_RPT_FRAME && J->rpt.mode == RDOF_MODE_DSTAR) {
                rdof_bj_rpt_dstar(&J->rpt, t, ev.cmd, ev.frame, ev.frame_len, ev.rssi, rpt_out, &rc);
            } else if (ev.kind == RDOF_BL_RPT_FRAME && J->rpt.mode == RDOF_MODE_YSF) {
                rdof_bj_rpt_ysf(&J->rpt, t, ev.frame, ev.frame_len, ev.rssi, rpt_out, &rc);
            } else if (ev.kind == RDOF_BL_RPT_FRAME) {
                rdof_bj_rpt_frame(&J->rpt, t, ev.duid, ev.nac, ev.rssi, rpt_out, &rc);
            } else if (ev.kind == RDOF_BL_RPT_LOST) {
                J->rpt.lost++;
                snprintf(body, sizeof body, ", \"lost\": %d", ev.slot);
                rdof_bj_rpt_record(t, body, rpt_out, &rc);
            } else if (ev.kind == RDOF_BL_RPT_KEY) {
                J->keyed = ev.keyed;
                snprintf(body, sizeof body, ", \"key\": %s", ev.keyed ? "true" : "false");
                rdof_bj_rpt_record(t, body, rpt_out, &rc);
            }
        }
        const int st = bl->p.rpt_state(bl->p.ctx, why, sizeof why);
        if (st < 0) {
            run_log(bl, c, now, "the repeater stopped: %s", why);
            run_exit(bl, c, 1, NULL);
            return;
        }
        if (j->beacon && now >= J->started + j->beacon_phase + J->beacons * j->beacon && now < J->ends) {
            /* an idle beacon: a local BS_Dwn_Act, as if a radio had asked; not while keyed (traffic) */
            J->beacons++;
            if (J->keyed) {
                snprintf(body, sizeof body, ", \"beacon\": %d, \"skipped\": \"keyed\"", J->beacons);
            } else {
                uint8_t b[33];
                const uint8_t control = rdof_bj_rpt_wake_burst(j->cc, b);
                bl->p.rpt_wake(bl->p.ctx, control, b);
                snprintf(body, sizeof body, ", \"beacon\": %d, \"len_s\": %g", J->beacons, j->beacon_len);
            }
            rdof_bj_rpt_record(utc_now(bl, now), body, rpt_out, &rc);
        }
        if (now < J->ends && !J->stop)
            break;
        bl->p.rpt_close(bl->p.ctx);
        J->rpt_open = false;
        bl->tx_conn = -1;
        rdof_bj_rpt_summary(&J->rpt, utc_now(bl, now), rpt_out, &rc);
        run_exit(bl, c, 0, NULL);
        break;
    }
    }
}

/* ── bench_tx outbound ── */

#define OB_SETUP_S 5.0         /* from the modem's setup to the first slot on the air, at most */
#define OB_DRAIN_S 2.0         /* from the unkey to the modem saying so, at most */

/* Slot k's burst: its sync center as a TX sample, and that sample's UTC from the latched map. */
static int64_t ob_sc(const job_t *J, long k) { return J->ob.base + (int64_t)llround(k * J->ob.slot) + J->ob.sync_off; }
static double ob_utc(const job_t *J, int64_t sc) { return J->ob_t + (double)(sc - J->ob_pos) / J->ob.rate; }

/* The record name of an outbound voice burst (its MMDVM control byte): kind and sync, as dmr-bursts names them. */
static const char *ob_kind(uint8_t control, const char **sync)
{
    static const char *const V[] = {"VOICE_A", "VOICE_B", "VOICE_C", "VOICE_D", "VOICE_E", "VOICE_F"};
    if (control == (RDOF_SYNC_DATA | RDOF_DT_VOICE_LC_HEADER)) {
        *sync = "BS_DATA";
        return "VLC_HDR";
    }
    if (control == (RDOF_SYNC_DATA | RDOF_DT_TERMINATOR_WITH_LC)) {
        *sync = "BS_DATA";
        return "TERM_LC";
    }
    if (control == RDOF_SYNC_AUDIO) {
        *sync = "BS_VOICE";
        return V[0];
    }
    *sync = "EMB";
    return control >= 1 && control <= 5 ? V[control] : "VOICE";
}

/* Which call's burst is slot k's: the call (and *b its burst), -1 none. */
static int ob_voice_at(const job_t *J, long k, int *b)
{
    const rdof_bj_job_t *j = &J->job;
    for (int i = 0; i < j->ob_ncalls; i++) {
        const long k0 = J->ob_k0[i], d = k - k0;
        if (k0 < 0 || d < 0 || (d & 1) || d / 2 >= J->ob_sent[i])
            continue;
        *b = (int)(d / 2);
        return i;
    }
    return -1;
}

/* Each call's bursts due in the next three slots, pushed so that each lands in its own slot. The modem puts a
 * pushed burst in the first slot of its number it hasn't queued yet, after those ahead of it (the modem queues slot
 * next next). So slot k's burst goes when next is k - 1, or earlier when the call's burst for k - 2 is still waiting
 * ahead of it; one whose slot is already queued is dropped as late (its call stays on its slots). */
static void ob_push_voice(rdof_bl_t *bl, conn_t *c)
{
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    const long next = J->ob.next;
    for (int i = 0; i < j->ob_ncalls; i++) {
        const int n = J->ob_off[i + 1] - J->ob_off[i];
        while (J->ob_k0[i] >= 0 && J->ob_sent[i] < n) {
            const long k = J->ob_k0[i] + 2L * J->ob_sent[i];
            const int bi = J->ob_off[i] + J->ob_sent[i];
            if (k <= next) {
                J->ob_late[bi] = 1;
                J->ob_lates[i]++;
                J->ob_sent[i]++;
                continue;
            }
            const bool behind = J->ob_sent[i] > 0 && !J->ob_late[bi - 1] && k - 2 >= next; /* k - 2's still waiting */
            if (k > next + 3 || (k != next + 1 && !behind))
                break;
            bl->p.ob_push(bl->p.ctx, j->ob_calls[i].slot, J->b[bi].control, J->b[bi].burst);
            J->ob_sent[i]++;
        }
    }
}

/* The calls' first slots, from the key-up's first slot: start_s rounded to a slot of the call's number, and no
 * earlier than the first slot still to be queued. */
static void ob_place_voice(rdof_bl_t *bl, conn_t *c, double now)
{
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    for (int i = 0; i < j->ob_ncalls; i++) {
        const rdof_bj_ob_call_t *v = &j->ob_calls[i];
        long k = J->ob.first + lround(v->start_s * 1000.0 / SLOT_MS);
        if (k <= J->ob.next)
            k = J->ob.next + 1;
        if ((int)(k & 1) + 1 != v->slot)
            k++;
        J->ob_k0[i] = k;
        const int n = J->ob_off[i + 1] - J->ob_off[i];
        run_log(bl, c, now, "call %d on TS%d from %u to %s %u: %d bursts from slot n=%ld (%.3f s)%s", i + 1, v->slot,
                (unsigned)v->src, v->group ? "TG" : "ID", (unsigned)v->dst, n, k - J->ob.first,
                (k - J->ob.first) * SLOT_MS / 1000.0, v->late >= 0 ? ", late entry (no header)" : "");
    }
}

/* The records of the slots queued since the last tick: one a burst (in the job's --slots), a skip where the slot
 * clock jumped. As many as the connection has room for; the rest next time. */
static void ob_report(rdof_bl_t *bl, conn_t *c)
{
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    run_ctx_t rc = {bl, c};
    char line[256];
    while (J->ob_rep < J->ob.next && room(c) > 1024) {
        const long k = J->ob_rep;
        if (J->ob.skips > J->ob_skips && k >= J->ob.last_from && J->ob.last_to > k) {
            const int64_t sc = ob_sc(J, J->ob.last_to);
            snprintf(line, sizeof line,
                     "{\"t\": %.6f, \"skip\": {\"from_n\": %ld, \"to_n\": %ld, \"slots\": %ld, \"sc\": %lld}}",
                     ob_utc(J, sc), k - J->ob.first, J->ob.last_to - J->ob.first, J->ob.last_to - k, (long long)sc);
            run_out(&rc, line);
            J->ob_skips = J->ob.skips;
            J->ob_rep = J->ob.last_to;
            continue;
        }
        const int ts = (int)(k & 1) + 1;
        J->ob_n[ts]++;
        J->ob_rep++;
        int b = -1;
        const int vi = ob_voice_at(J, k, &b);
        const bool late = vi >= 0 && J->ob_late[J->ob_off[vi] + b];
        if (vi >= 0 && !late)
            J->ob_voice[ts]++;
        if (!(j->slots & (1u << ts)))
            continue;
        const int64_t sc = ob_sc(J, k);
        if (vi >= 0 && !late) {
            const rdof_bj_ob_call_t *v = &j->ob_calls[vi];
            const char *sync;
            const char *kind = ob_kind(J->b[J->ob_off[vi] + b].control, &sync);
            snprintf(line, sizeof line,
                     "{\"t\": %.6f, \"sc\": %lld, \"n\": %ld, \"slot\": %d, \"sync\": \"%s\", \"kind\": \"%s\", "
                     "\"cc\": %d, \"call\": %d, \"src\": %u, \"dst\": %u, \"burst\": %d}",
                     ob_utc(J, sc), (long long)sc, k - J->ob.first, ts, sync, kind, j->cc, vi + 1, (unsigned)v->src,
                     (unsigned)v->dst, b);
        } else {
            snprintf(line, sizeof line,
                     "{\"t\": %.6f, \"sc\": %lld, \"n\": %ld, \"slot\": %d, \"sync\": \"BS_DATA\", \"kind\": \"IDLE\", "
                     "\"cc\": %d%s}",
                     ob_utc(J, sc), (long long)sc, k - J->ob.first, ts, j->cc, late ? ", \"late\": true" : "");
            if (late) /* the call's burst came too late for its slot: the idle went in its place */
                snprintf(line + strlen(line) - 1, sizeof line - strlen(line) + 1, ", \"call\": %d, \"burst\": %d}",
                         vi + 1, b);
        }
        run_out(&rc, line);
        if (vi >= 0 && b == J->ob_off[vi + 1] - J->ob_off[vi] - 1) { /* the call's last slot */
            const rdof_bj_ob_call_t *v = &j->ob_calls[vi];
            const int nb = J->ob_off[vi + 1] - J->ob_off[vi];
            snprintf(line, sizeof line,
                     "{\"t\": %.6f, \"call\": {\"index\": %d, \"slot\": %d, \"src\": %u, \"dst\": %u, "
                     "\"group\": %s, \"first_n\": %ld, \"last_n\": %ld, \"bursts\": %d, \"late\": %d, "
                     "\"late_entry\": %s}}",
                     ob_utc(J, sc), vi + 1, v->slot, (unsigned)v->src, (unsigned)v->dst, v->group ? "true" : "false",
                     J->ob_k0[vi] - J->ob.first, k - J->ob.first, nb - J->ob_lates[vi], J->ob_lates[vi],
                     v->late >= 0 ? "true" : "false");
            run_out(&rc, line);
        }
    }
    if (J->ob.skips > J->ob_skips && J->ob_rep >= J->ob.last_to)
        J->ob_skips = J->ob.skips; /* a jump before the key-up's first slot: nothing went out there */
}

static void tick_ob(rdof_bl_t *bl, conn_t *c, double now)
{
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    run_ctx_t rc = {bl, c};
    char why[200] = "", line[512];
    if (J->state == J_OPEN) {
        const rdof_bl_ob_cfg_t cfg = {(uint32_t)lround(j->freq_mhz * 1e6), j->cc,
                                      {j->power_dbm, j->power, j->dev_scale, j->noise}, j->seconds};
        set_tx_port(bl, c);
        if (!bl->p.ob_open(bl->p.ctx, &cfg, why, sizeof why)) {
            run_log(bl, c, now, "can't transmit: %s", why[0] ? why : "the transmitter is busy");
            run_exit(bl, c, 1, NULL);
            return;
        }
        J->ob_open = true;
        txh_mark(bl, J);
        if (why[0])
            run_log(bl, c, now, "%s", why);
        dev_note(bl, c, now, j);
        J->until = now + OB_SETUP_S;
        J->state = J_OB_SETUP;
        return;
    }
    const int st = bl->p.ob_state(bl->p.ctx, &J->ob, why, sizeof why);
    if (st < 0) {
        run_log(bl, c, now, "the outbound stopped: %s", why[0] ? why : "the modem failed");
        run_exit(bl, c, 1, NULL);
        return;
    }
    if (J->state == J_OB_SETUP) {
        if (st < 1 || !J->ob.keyed || !J->ob.on_air || J->ob.first < 0) {
            if (now > J->until) {
                run_log(bl, c, now, "the outbound didn't key up in %.0f s", OB_SETUP_S);
                run_exit(bl, c, 1, NULL);
            }
            return;
        }
        J->ob_pos = J->ob.map_pos;
        J->ob_t = J->ob.map_t;
        J->ob_rep = J->ob.first;
        J->ob_skips = J->ob.skips;
        const long n = lround(j->seconds * 1000.0 / SLOT_MS);
        J->ob_last = J->ob.first + (n > 1 ? n : 1) - 1;
        const int64_t sc0 = ob_sc(J, J->ob.first);
        run_log(bl, c, now, "outbound on %.4f MHz cc %d: BS idle bursts with the CACH on both slots, %ld slots", j->freq_mhz,
                j->cc, J->ob_last - J->ob.first + 1);
        snprintf(line, sizeof line,
                 "{\"t\": %.6f, \"start\": {\"freq\": %.4f, \"cc\": %d, \"slots\": %ld, \"first_slot\": %d, "
                 "\"rate\": %.1f, \"period_samples\": %.1f, \"period_ms\": %.3f, \"sync_off\": %d, \"sc0\": %lld, "
                 "\"t0\": %.6f, \"ppm\": %.2f}}",
                 utc_now(bl, now), j->freq_mhz, j->cc, J->ob_last - J->ob.first + 1, (int)(J->ob.first & 1) + 1,
                 J->ob.rate, J->ob.slot, 1e3 * J->ob.slot / J->ob.rate, J->ob.sync_off, (long long)sc0,
                 ob_utc(J, sc0), J->ob.ppm);
        run_out(&rc, line);
        if (j->ob_ncalls)
            ob_place_voice(bl, c, now);
        J->state = J_OB_RUN;
    }
    if (j->ob_ncalls && J->state != J_OB_SETUP) {
        if (J->ob.skips > J->ob_vskips && (J->ob_vskips = J->ob.skips) > 0)
            run_log(bl, c, now, "the slot clock jumped (n=%ld to %ld): a voice burst queued across it goes a slot "
                                "of its number late", J->ob.last_from - J->ob.first, J->ob.last_to - J->ob.first);
        ob_push_voice(bl, c);
    }
    if (J->state == J_OB_RUN && J->ob.next >= J->ob_last) {
        bl->p.ob_unkey(bl->p.ctx); /* the slot queued next is the last */
        J->until = now + OB_DRAIN_S;
        J->state = J_OB_DRAIN;
    }
    ob_report(bl, c);
    if (J->state != J_OB_DRAIN || J->ob_rep < J->ob.next || (st != 2 && now < J->until))
        return;
    if (st != 2)
        run_log(bl, c, now, "the modem didn't say it unkeyed in %.0f s", OB_DRAIN_S);
    bl->p.ob_close(bl->p.ctx);
    J->ob_open = false;
    bl->tx_conn = -1;
    const long sent = J->ob_rep - J->ob.first;
    run_log(bl, c, now, "sent %ld slots (%ld TS1, %ld TS2), %ld skips", sent, J->ob_n[1], J->ob_n[2], J->ob.skips);
    int lates = 0;
    for (int i = 0; i < j->ob_ncalls; i++)
        lates += J->ob_lates[i];
    char voice[160] = "";
    if (j->ob_ncalls) {
        snprintf(voice, sizeof voice, ", \"voice\": {\"calls\": %d, \"ts1\": %ld, \"ts2\": %ld, \"late\": %d}",
                 j->ob_ncalls, J->ob_voice[1], J->ob_voice[2], lates);
        run_log(bl, c, now, "voice: %ld bursts on TS1, %ld on TS2, %d too late for their slot", J->ob_voice[1],
                J->ob_voice[2], lates);
    }
    snprintf(line, sizeof line,
             "{\"t\": %.6f, \"summary\": {\"slots\": %ld, \"ts1\": %ld, \"ts2\": %ld, \"skips\": %ld, "
             "\"seconds\": %.3f, \"sc0\": %lld, \"t0\": %.6f, \"period_samples\": %.1f, \"rate\": %.1f%s}}",
             utc_now(bl, now), sent, J->ob_n[1], J->ob_n[2], J->ob.skips, sent * SLOT_MS / 1000.0,
             (long long)ob_sc(J, J->ob.first), ob_utc(J, ob_sc(J, J->ob.first)), J->ob.slot, J->ob.rate, voice);
    run_out(&rc, line);
    run_exit(bl, c, 0, NULL);
}

static void tick_run(rdof_bl_t *bl, conn_t *c, int ci, double now)
{
    (void)ci;
    job_t *J = c->job;
    const rdof_bj_job_t *j = &J->job;
    char why[200] = "";
    if (J->max_s > 0 && now - J->started > J->max_s) {
        char k[80];
        snprintf(k, sizeof k, "the job ran past max_s %.0f s", J->max_s);
        run_exit(bl, c, -9, k);
        return;
    }
    if (j->cmd == RDOF_BJ_REPEATER) {
        tick_rpt(bl, c, now);
        return;
    }
    if (j->cmd == RDOF_BJ_OUTBOUND) {
        tick_ob(bl, c, now);
        return;
    }
    switch (J->state) {
    case J_OPEN: {
        if (J->stop) { /* stopped as it got the modem: nothing keys */
            run_exit(bl, c, 0, NULL);
            return;
        }
        static const char *const CMDS[] = {"", "voice", "csbk", "data", "listen", "repeater", "outbound", "raw"};
        const char *fam = family_why(bl, j); /* the path may have changed while the job waited */
        if (fam) {
            run_log(bl, c, now, "can't transmit: --family: %s", fam);
            run_exit(bl, c, 1, NULL);
            return;
        }
        const rdof_bench_power_t pw = {j->power_dbm, j->power, j->dev_scale, j->noise};
        set_tx_port(bl, c);
        if (!bl->p.tx_open(bl->p.ctx, (uint32_t)lround(j->freq_mhz * 1e6), j->cc, pw, as_built(j), why, sizeof why)) {
            run_log(bl, c, now, "can't transmit: %s", why[0] ? why : "the transmitter is busy");
            run_exit(bl, c, 1, NULL);
            return;
        }
        J->tx_open = true;
        txh_mark(bl, J);
        if (why[0])
            run_log(bl, c, now, "%s", why);
        dev_note(bl, c, now, j);
        if (J->lead.kind)
            run_log(bl, c, now, "%s on %.4f MHz cc %d, %s lead %.1f ms", CMDS[j->cmd], j->freq_mhz, j->cc,
                    J->lead.kind == RDOF_LEAD_IDLE ? "an idle" : "a carrier", lead_s(J) * 1000.0);
        else
            run_log(bl, c, now, "%s on %.4f MHz cc %d", CMDS[j->cmd], j->freq_mhz, j->cc);
        J->part = 0;
        if (run_build(bl, c, now) && bl->p.tx_hold)
            bl->p.tx_hold(bl->p.ctx, rdof_bj_held(j, J->b, J->nb));
        break;
    }
    case J_SEND: {
        tx_events(bl, c);
        int n = bl->p.tx_space(bl->p.ctx, why, sizeof why);
        if (n < 0) {
            run_log(bl, c, now, "transmit failed: %s", why);
            run_exit(bl, c, 1, NULL);
            return;
        }
        for (; n > 0 && J->bi < J->nb; n--, J->bi++) {
            if (!run_step(bl, c, now))
                return;
            bl->p.tx_push(bl->p.ctx, J->b[J->bi].control, J->b[J->bi].burst);
        }
        if (J->bi == J->nb) {
            bl->p.tx_unkey(bl->p.ctx);
            J->state = J_DRAIN;
        }
        break;
    }
    case J_DRAIN:
        tx_events(bl, c);
        if (!bl->p.tx_idle(bl->p.ctx))
            break;
        tx_events(bl, c);
        if (bl->p.tx_space(bl->p.ctx, why, sizeof why) < 0) { /* refused at the end (a routed call's transceiver) */
            run_log(bl, c, now, "transmit failed: %s", why);
            run_exit(bl, c, 1, NULL);
            return;
        }
        run_log(bl, c, now, "sent %d bursts", J->nb);
        if (J->done[0])
            run_log(bl, c, now, "%s", J->done);
        if (++J->part < J->nparts && !J->stop) {
            J->until = now + rdof_bj_gap(j);
            J->state = J_GAP;
            break;
        }
        bl->p.tx_close(bl->p.ctx);
        J->tx_open = false;
        bl->tx_conn = -1;
        if (j->listen_after > 0 && !J->stop) {
            run_log(bl, c, now, "listening on %.4f MHz for %.0f s", j->freq_mhz, j->listen_after);
            run_listen(bl, c, now, j->listen_after);
        } else {
            run_exit(bl, c, 0, NULL);
        }
        break;
    case J_GAP:
        if (J->stop) {
            bl->p.tx_close(bl->p.ctx);
            J->tx_open = false;
            bl->tx_conn = -1;
            run_log(bl, c, now, "stopped after %d of %d key-ups", J->part, J->nparts);
            run_exit(bl, c, 0, NULL);
        } else if (now >= J->until) {
            run_build(bl, c, now);
        }
        break;
    case J_LISTEN:
        if (now >= J->until || J->stop) {
            run_ctx_t r = {bl, c};
            rdof_bj_listen_summary(&J->lis, j->ambe_out, run_out, run_file, &r);
            run_exit(bl, c, 0, NULL);
        }
        break;
    }
}

/* ── signal modes: tx and rx (section 14.6) ───────────────────────────────── */

#define STX_IN 2048            /* a tx stream's bytes the engine holds for the mode */
#define STX_TAIL_S 10.0        /* max_s past the mode's own length, by default */
#define SRX_REC 8192
#define SRX_FLOOR_S 0.3        /* the floor learned before an rx starts (no squelch_dbfs given) */

typedef struct sigtx {
    const rdof_sig_mode_t *m;
    const char *name;         /* the mode's (m is the carriers' table when there are several) */
    void *tx;
    rdof_sig_src_t src;
    uint32_t freq_hz;
    rdof_bench_power_t power;
    double seconds, started, max_s;
    double retry_until;       /* sig_open said not yet: asked again each tick until then (0: not waiting) */
    bool open;
    long id;
    uint8_t in[STX_IN];
    size_t inn;
    uint64_t taken;           /* stream bytes the mode took */
    bool in_eof, in_ended;    /* the client shut its sending side; the mode was told, after the bytes held */
    char why[200];
    bool txh_on;              /* the transmitter's health as it opened: the done record has the change */
    rdof_bl_txhealth_t txh0;
    bool air;                 /* a modem's own air (tx is an airtx_t): air_open, not sig_open */
} sigtx_t;

/* fsk4 with "air" on a modem (air_open): the frames and how many times they play. */
typedef struct {
    uint8_t *b;
    size_t n;
    int plays;
    char air[8];
} airtx_t;

#if RDOF_MEAS_FULL
static void air_free(void *tx)
{
    airtx_t *a = tx;
    if (a)
        free(a->b);
    free(a);
}

static size_t air_report(void *tx, char *out, size_t cap)
{
    const airtx_t *a = tx;
    const int k = snprintf(out, cap, ",\"air\":\"%s\",\"bytes\":%zu,\"repeat\":%d", a->air, a->n, a->plays);
    return k > 0 && (size_t)k < cap ? (size_t)k : 0;
}

static const rdof_sig_mode_t air_mode = {.name = "fsk4", .tx_free = air_free, .tx_report = air_report};
#endif

/* A channel cut from the wideband history: mixed down, a Hamming-windowed sinc low-pass, decimated to about
 * 48 kS/s (the trigger's, on its own). Inputs are mixed a block at a time into z, then filtered at the outputs
 * only: a W12's rx at 384 kS/s spent a quarter of core 0 here when each input went through the delay line on its own
 * (the struct read again each time), and an FM rx with audio fell out of the history. */
typedef struct {
    int d, ntaps;
    float *taps, *dl;         /* taps: over 127 (the input's scale); dl: chan_none's only */
    float *z;                 /* the ntaps - 1 inputs before sc mixed, then a block's: [ntaps - 1 + CHAN_B][2] */
    double step;
    uint64_t sc, next_out;    /* the next input to take; the input that completes the next output */
} chan_t;

/* An rx job's CPU time by part, for the done record: what a heavy job costs a W12's core 0, and where. */
enum { SRX_READ, SRX_CHAN, SRX_DEMOD, SRX_PCM, SRX_RECORDS, SRX_OTHER, SRX_CPU_N };
static const char *const srx_cpu_names[SRX_CPU_N] = {"read", "chan", "demod", "pcm", "records", "other"};

typedef struct sigrx {
    const rdof_sig_mode_t *m;
    int port;                 /* the receive port whose history it reads */
    void *rx;
    chan_t ch;
    chsrc_t cs;               /* the channel's own outputs in place of the history (cs.h >= 0) */
    float *y;                 /* a chunk's channel samples, [n][2] */
    float *out[RDOF_SIG_STREAMS];
    int16_t *pcm;
    rdof_sig_stream_t st[RDOF_SIG_STREAMS];
    int nst;
    unsigned long seq;
    double rate, bw, seconds, over_db, floor_db, squelch, last_tick;
    double corr_hz;           /* the channel moved for the crystal (as trig_t's) */
    bool learning;
    int hist[TRIG_HIST];
    long blocks, need_blocks, nz; /* nz: the floor's blocks not exact zeros */
    int bsize, bn;
    double bp;
    uint64_t start_sc, end_sc;
    long gaps, filled, samples;
    char *rec;                /* a record or the summary, SRX_REC (emit's is bl->tmp) */
    uint32_t cpu_at;          /* this task's run time at the last lap, us (job_cpu_us) */
    double cpu[SRX_CPU_N];    /* the job's own CPU time, s, by part (the done record's cpu_s) */
} sigrx_t;

static void chan_free(chan_t *h)
{
    free(h->taps), free(h->dl), free(h->z);
    h->taps = h->dl = h->z = NULL;
}

static void chan_restart(chan_t *h, uint64_t first)
{
    const int g = (h->ntaps - 1) / 2;
    if (h->z)
        memset(h->z, 0, sizeof(float) * 2 * (size_t)(h->ntaps - 1));
    h->sc = first >= (uint64_t)g ? first - (uint64_t)g : 0;
    h->next_out = first + (uint64_t)g;
}

static bool chan_init(chan_t *h, double fs, double offset_hz, double bw)
{
    h->d = (int)lround(fs / 48000.0);
    if (h->d < 1)
        h->d = 1;
    h->ntaps = 8 * h->d + 1;
    h->taps = RDOF_BL_MALLOC_FAST(sizeof(float) * (size_t)h->ntaps);
    h->z = RDOF_BL_MALLOC_FAST(sizeof(float) * 2 * (size_t)(h->ntaps - 1 + CHAN_B));
    if (!h->taps || !h->z) {
        chan_free(h);
        return false;
    }
    const double fc = bw / 2 / fs, mid = (h->ntaps - 1) / 2.0;
    double sum = 0;
    for (int i = 0; i < h->ntaps; i++) {
        const double x = i - mid;
        const double v = (x == 0 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x)) *
                         (0.54 - 0.46 * cos(2 * M_PI * i / (h->ntaps - 1)));
        h->taps[i] = (float)v;
        sum += v;
    }
    for (int i = 0; i < h->ntaps; i++)
        h->taps[i] = (float)(h->taps[i] / sum / 127);
    h->step = -2 * M_PI * offset_hz / fs;
    memset(h->z, 0, sizeof(float) * 2 * (size_t)(h->ntaps - 1));
    return true;
}

/* No filter: the channel comes filtered (chsrc_t), its outputs each round(fs / 48000) wideband samples */
static bool chan_none(chan_t *h, double fs)
{
    h->d = (int)lround(fs / 48000.0);
    if (h->d < 1)
        h->d = 1;
    h->ntaps = 1;
    h->dl = RDOF_BL_MALLOC(sizeof(float) * 4);
    return h->dl != NULL;
}

/* The receiver's source's oldest sample and next one: the history's, or its channel's */
static void srx_span(rdof_bl_t *bl, const sigrx_t *r, uint64_t *oldest, uint64_t *next)
{
    int8_t probe[2];
    if (r->cs.h >= 0)
        chsrc_span(bl, &r->cs, oldest, next);
    else
        bl->p.iq_read(bl->p.ctx, r->port, UINT64_MAX, probe, 0, oldest, next);
}

/* got history samples from h->sc in: the outputs into y ([n][2]), how many; *first: the first one's center. */
static int chan_run(chan_t *h, const int8_t *in, long got, float *y, uint64_t *first)
{
    const int T = h->ntaps, d = h->d;
    const uint64_t sc = h->sc, g = (uint64_t)(T - 1) / 2;
    const double ph = fmod(h->step * (double)sc, 2 * M_PI); /* in float after (an ESP32's FPU has no double) */
    float pr = (float)cos(ph), pq = (float)sin(ph);
    const float rr = (float)cos(h->step), rq = (float)sin(h->step);
    const float *taps = h->taps;
    float *const z = h->z, *const zb = z + 2 * (T - 1); /* z[j]: input sc + i0 - (T - 1) + j */
    long nx = (long)(h->next_out - sc);                 /* the input completing the next output */
    int n = 0;
    for (long i0 = 0; i0 < got; i0 += CHAN_B) {
        const int m = got - i0 < CHAN_B ? (int)(got - i0) : CHAN_B;
        const int8_t *x = in + 2 * i0;
        for (int j = 0; j < m; j++) {
            const float xi = x[2 * j], xq = x[2 * j + 1];
            zb[2 * j] = xi * pr - xq * pq;
            zb[2 * j + 1] = xi * pq + xq * pr;
            const float npr = pr * rr - pq * rq;
            pq = pr * rq + pq * rr, pr = npr;
        }
        for (; nx < i0 + m; nx += d) { /* its window: z[nx - i0 .. nx - i0 + T - 1] */
            const float *w = z + 2 * (nx - i0);
            float a0 = 0, b0 = 0, a1 = 0, b1 = 0; /* two sums each, so the adds don't wait on each other */
            int k = 0;
            for (; k + 1 < T; k += 2) {
                a0 += taps[k] * w[2 * k], b0 += taps[k] * w[2 * k + 1];
                a1 += taps[k + 1] * w[2 * k + 2], b1 += taps[k + 1] * w[2 * k + 3];
            }
            if (k < T)
                a0 += taps[k] * w[2 * k], b0 += taps[k] * w[2 * k + 1];
            if (!n)
                *first = sc + (uint64_t)nx - g;
            y[2 * n] = a0 + a1, y[2 * n + 1] = b0 + b1, n++;
        }
        memmove(z, z + 2 * m, sizeof(float) * 2 * (size_t)(T - 1)); /* the last T - 1, for the next block */
    }
    h->next_out = sc + (uint64_t)nx, h->sc = sc + (uint64_t)got;
    return n;
}

static void sig_end(rdof_bl_t *bl, conn_t *c)
{
    sigtx_t *t = c->stx;
    if (t) {
        if (t->open && bl->p.sig_close)
            bl->p.sig_close(bl->p.ctx); /* the source is never pulled again */
        if (bl->tx_conn >= 0 && &bl->c[bl->tx_conn] == c)
            bl->tx_conn = -1;
        if (t->tx)
            t->m->tx_free(t->tx);
        free(t);
        c->stx = NULL;
    }
    sigrx_t *r = c->srx;
    if (r) {
        if (r->rx)
            r->m->rx_free(r->rx);
        chan_free(&r->ch);
        chsrc_close(bl, &r->cs);
        free(r->y), free(r->pcm), free(r->rec);
        for (int k = 0; k < RDOF_SIG_STREAMS; k++)
            free(r->out[k]);
        free(r);
        c->srx = NULL;
    }
}

/* The mode's name from the request, found in the platform's list: NULL after a refusal. */
static const rdof_sig_mode_t *sig_mode(rdof_bl_t *bl, conn_t *c, int root, bool tx)
{
    const char *name = jstrv(bl, root, "mode");
    const rdof_sig_mode_t *m = name ? rdof_sig_find(bl->p.modes, name) : NULL;
    if (m && (tx ? m->tx_new != NULL : m->rx_new != NULL))
        return m;
    char list[160];
    if (!rdof_sig_names_json(bl->p.modes, tx, list, sizeof list))
        strcpy(list, "[]");
    if (!name)
        fail(bl, c, "bad_request", "no mode (this bench %s %s)", tx ? "sends" : "receives", list);
    else
        fail(bl, c, "unsupported", "this bench doesn't %s %s (it does %s)", tx ? "send" : "receive", name, list);
    return NULL;
}

static size_t stx_room(const conn_t *c)
{
    const sigtx_t *t = c->stx;
    if (c->in_eof)
        return 0;
    if (!t && c->tx_wait && (c->rerun || c->autotune))
        return 0; /* the stream stays in the socket until the job can take it (a client may send it all at once) */
    if (c->state == C_LINE || !t || !t->m->tx_in_want || !t->m->tx_in_want(t->tx))
        return 1024; /* the request line, or bytes dropped (a close still counts) */
    /* no more than the mode has room for: its own buffer (a stream's ahead_s) paces the client */
    const size_t mr = t->m->tx_in_room ? t->m->tx_in_room(t->tx) : 0, free_in = STX_IN - t->inn;
    const size_t want = mr > t->inn ? mr - t->inn : 0;
    return want < free_in ? want : free_in;
}

/* What the engine holds goes to the mode, as it has room. */
static void stx_feed(sigtx_t *t)
{
    if (!t->m->tx_in)
        return;
    size_t room = t->m->tx_in_room(t->tx);
    if (room > t->inn)
        room = t->inn;
    const size_t n = room ? t->m->tx_in(t->tx, t->in, room) : 0;
    memmove(t->in, t->in + n, t->inn - n);
    t->inn -= n;
    t->taken += n;
    if (t->in_eof && !t->in_ended && !t->inn) {
        t->in_ended = true;
        t->m->tx_in_end(t->tx, false);
    }
}

static bool stx_input_end(conn_t *c)
{
    sigtx_t *t = c->stx;
    if (!t || !t->m->tx_in_end || !t->m->tx_in)
        return false;
    c->in_eof = t->in_eof = true;
    stx_feed(t);
    return true;
}

static void stx_input(rdof_bl_t *bl, conn_t *c, const uint8_t *b, size_t n)
{
    (void)bl;
    sigtx_t *t = c->stx;
    if (!t->m->tx_in_want || !t->m->tx_in_want(t->tx))
        return;
    while (n) {
        size_t k = STX_IN - t->inn;
        k = k < n ? k : n;
        memcpy(t->in + t->inn, b, k);
        t->inn += k, b += k, n -= k;
        stx_feed(t);
        if (t->inn == STX_IN)
            break; /* more than the server was told it could send: dropped */
    }
}

#if RDOF_MEAS_FULL /* a specialized bench op: the build with the full measure op */
static int hexval(char h)
{
    return h >= '0' && h <= '9'   ? h - '0'
           : h >= 'a' && h <= 'f' ? h - 'a' + 10
           : h >= 'A' && h <= 'F' ? h - 'A' + 10
                                  : -1;
}

/* {"op":"tx","mode":"fsk4","air":"ysf"|"p25"|"nxdn","freq":MHz,"hex":frames,"repeat":N,"max_s":S}: a modem's own air
 * (bench-api.md 14.5): whole frames, sync included, the modem shapes and deviates them itself. */
static void op_tx_air(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    const char *air = jstrv(bl, root, "air"), *mode = jstrv(bl, root, "mode");
    char list[64];
    snprintf(list, sizeof list, "%s", bl->p.airs ? bl->p.airs : "");
    if (!mode || strcmp(mode, "fsk4")) {
        const char *no = cannot(bl, "signal_tx");
        fail(bl, c, "unsupported", "%s", no ? no : "this bench's modem sends only its own airs (fsk4 with air)");
        return;
    }
    if (!air) {
        fail(bl, c, "unsupported", "this bench's modem sends only its own airs: fsk4 with air (%s) and hex, whole "
             "frames", list);
        return;
    }
    bool known = false;
    for (const char *p = list; *p && !known;) {
        const size_t k = strcspn(p, ",");
        known = k == strlen(air) && !strncmp(p, air, k);
        p += k + (p[k] == ',');
    }
    if (!known || strlen(air) >= sizeof ((airtx_t *)0)->air) {
        fail(bl, c, "unsupported", "air %s: this bench's modem sends %s", air, list);
        return;
    }
    /* the modem's own shaping, deviation and timing: none of the client's */
    static const char *const own[] = {"shape", "baud", "dev_hz", "rolloff", "bt", "bits", "invert", "dev_scale_pct",
                                      "offset_hz", "clip_hz", "gap_s", "symbols", "stream", "carriers", "idle_hex",
                                      "noise_bw_hz"};
    for (size_t i = 0; i < sizeof own / sizeof own[0]; i++)
        if (rdof_jget(&bl->doc, root, own[i]) >= 0) {
            fail(bl, c, "unsupported", "%s: the modem shapes, deviates and times %s itself (send air, hex, repeat, "
                 "max_s)", own[i], air);
            return;
        }
    const char *hex = jstrv(bl, root, "hex");
    const size_t hl = hex ? strlen(hex) : 0;
    if (!hl || hl % 2) {
        fail(bl, c, "bad_request", "hex: the frames' bytes, two digits each");
        return;
    }
    const double plays_d = jnum(bl, root, "repeat", 1);
    if (!(plays_d >= 1 && plays_d <= 10000) || plays_d != floor(plays_d)) {
        fail(bl, c, "bad_request", "repeat: 1 to 10000 plays");
        return;
    }
    const char *no = bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
    if (no) {
        fail(bl, c, "unsupported", "%s", no);
        return;
    }
    const double mhz = jnum(bl, root, "freq", NAN);
    if (!tx_ok(bl, mhz)) {
        fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", mhz);
        return;
    }
    if (!req_tx_port(bl, c, root))
        return;
    if (reach_tune(bl, c, root, mhz, false, true, now))
        return;
    airtx_t *a = RDOF_BL_CALLOC(1, sizeof *a);
    sigtx_t *t = a ? RDOF_BL_CALLOC(1, sizeof *t) : NULL;
    if (a)
        a->b = RDOF_BL_MALLOC(hl / 2);
    if (!a || !t || !a->b) {
        air_free(a);
        free(t);
        fail(bl, c, "busy", "no memory for the job");
        return;
    }
    for (size_t i = 0; i < hl / 2; i++) {
        const int h = hexval(hex[2 * i]), l = hexval(hex[2 * i + 1]);
        if (h < 0 || l < 0) {
            air_free(a);
            free(t);
            fail(bl, c, "bad_request", "hex: not a hex digit at %zu", 2 * i + (h < 0 ? 0 : 1));
            return;
        }
        a->b[i] = (uint8_t)(h << 4 | l);
    }
    a->n = hl / 2;
    a->plays = (int)plays_d;
    snprintf(a->air, sizeof a->air, "%s", air);
    char why[200] = "";
    double once = 0;
    if (bl->p.air_check(bl->p.ctx, air, a->b, a->n, &once, why, sizeof why)) {
        air_free(a);
        free(t);
        fail(bl, c, "bad_request", "hex: %s", why);
        return;
    }
    t->m = &air_mode;
    t->name = "fsk4";
    t->tx = a;
    t->air = true;
    t->seconds = once * a->plays;
    t->freq_hz = (uint32_t)lround(mhz * 1e6);
    t->power = (rdof_bench_power_t){jnum(bl, root, "power_dbm", NAN), (int)jnum(bl, root, "power", 0), 1.0, {0}};
    t->max_s = jnum(bl, root, "max_s", t->seconds + STX_TAIL_S);
    t->id = ++bl->next_seq;
    c->stx = t;
    c->op = OP_TX;
    c->nfreqs = 1;
    c->freqs[0] = mhz;
    emit(bl, c, "{\"tx\":{\"mode\":\"fsk4\",\"air\":\"%s\",\"freq\":%.6f,\"carriers\":[%.6f],\"seconds\":%.3f,"
         "\"input_bytes\":0}}", air, mhz, mhz, t->seconds);
    wait_start(bl, c, W_MODEM, root, now);
    if (c->expect_s <= 0)
        c->expect_s = t->seconds + 3.0;
}
#endif

/* {"op":"tx","mode":M,"freq":MHz,"power":0-255, the mode's parameters}: the stream follows the line. */
static void op_tx(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    c->tx_wait = true; /* read nothing of the stream while a retune holds the request (stx_room) */
    if (!req_session(bl, c, root, false))
        return;
#if RDOF_MEAS_FULL
    if (bl->p.air_open && (jstrv(bl, root, "air") || !bl->p.sig_open)) {
        op_tx_air(bl, c, root, now);
        return;
    }
#endif
    if (!bl->p.sig_open) {
        fail(bl, c, "unsupported", "%s", cannot(bl, "signal_tx") ? cannot(bl, "signal_tx") : "this bench transmits no signal modes");
        return;
    }
    const rdof_sig_mode_t *m = sig_mode(bl, c, root, true);
    if (!m)
        return;
    const char *no = bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
    if (no) {
        fail(bl, c, "unsupported", "%s", no);
        return;
    }
    const double mhz = jnum(bl, root, "freq", NAN);
    if (!tx_ok(bl, mhz)) {
        fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", mhz);
        return;
    }
    if (!req_tx_port(bl, c, root))
        return;
    if (reach_tune(bl, c, root, mhz, false, true, now))
        return;
    /* carriers: the frequencies the source puts power on, each one the bench may send on and claimed with freq; the
     * transmitter's LO placed to reach them all (the source's span). Numbers: an iq job's, the client's samples hold
     * them. Objects: each carrier its own transmitter of the mode ({"freq", "start_s", "level", the mode's fields}),
     * summed (sigmulti) */
    double more[RDOF_BL_CLAIMS];
    int nmore = 0;
    double span_lo = 0, span_hi = 0;
    bool multi = false;
    const int ca = rdof_jget(&bl->doc, root, "carriers");
    if (ca >= 0) {
        const rdof_jnode_t *a = rdof_jnode(&bl->doc, ca);
        if (!a || a->type != RDOF_JARR || !a->count) {
            fail(bl, c, "bad_request", "carriers: a list of frequencies (MHz), or of carriers ({\"freq\", ...})");
            return;
        }
        const rdof_jnode_t *first = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, ca, 0));
        multi = first && first->type == RDOF_JOBJ;
        if (multi && (!STX_MULTI || !strcmp(m->name, "iq"))) {
            fail(bl, c, "unsupported", "carriers as objects: %s", STX_MULTI ? "iq's samples are one source already"
                                                                            : "this build sends one carrier at a time");
            return;
        }
        if (!multi && strcmp(m->name, "iq")) { /* a mode's one source puts power on freq alone */
            fail(bl, c, "bad_request", "carriers as frequencies: iq's; %s's as objects ({\"freq\", ...})", m->name);
            return;
        }
        for (int i = 0; i < a->count; i++) {
            const int ei = rdof_jat(&bl->doc, ca, i);
            const rdof_jnode_t *f = rdof_jnode(&bl->doc, multi ? rdof_jget(&bl->doc, ei, "freq") : ei);
            const rdof_jnode_t *e = rdof_jnode(&bl->doc, ei);
            if (!e || e->type != (multi ? RDOF_JOBJ : RDOF_JNUM) || !f || f->type != RDOF_JNUM) {
                fail(bl, c, "bad_request", multi ? "carriers: objects, each with its freq (MHz)"
                                                 : "carriers: a frequency isn't a number");
                return;
            }
            if (!tx_ok(bl, f->num)) {
                fail(bl, c, "refused", "%.4f MHz (carriers) isn't a transmit frequency of this bench", f->num);
                return;
            }
            bool seen = fabs(f->num - mhz) < 1e-7; /* claimed once, however many carriers are on it */
            for (int k = 0; k < nmore && !seen; k++)
                seen = fabs(f->num - more[k]) < 1e-7;
            if (seen)
                continue;
            if (nmore == RDOF_BL_CLAIMS - 1) {
                fail(bl, c, "bad_request", "carriers: %d frequencies at most with freq", RDOF_BL_CLAIMS);
                return;
            }
            if (reach_tune(bl, c, root, f->num, false, true, now))
                return;
            more[nmore++] = f->num;
            const double d = round((f->num - mhz) * 1e6); /* Hz: MHz as a double isn't exact */
            span_lo = d < span_lo ? d : span_lo;
            span_hi = d > span_hi ? d : span_hi;
        }
        if (nmore) { /* a channel's half either side of the outer ones */
            span_lo -= 6250;
            span_hi += 6250;
            rdof_bl_window_t w;
            get_window(bl, &w);
            if (w.tx_reach_hz > 0 && (span_hi - span_lo) / 2 > w.tx_reach_hz) {
                fail(bl, c, "refused", "carriers: %.1f kHz from the lowest to the highest (a channel's half either "
                     "side), over the %.1f kHz the transmitter reaches now (twice %.1f kHz)", (span_hi - span_lo) / 1e3,
                     2 * w.tx_reach_hz / 1e3, w.tx_reach_hz / 1e3);
                return;
            }
        }
    }
    rdof_bench_noise_t nz;
    if (!noise_of(bl, c, root, jnum(bl, root, "power_dbm", NAN), !strcmp(m->name, "noise"), &nz))
        return;
    if (nz.bw_hz > 0 && ca >= 0) {
        fail(bl, c, "bad_request", "noise with carriers: one carrier, freq");
        return;
    }
    sigtx_t *t = RDOF_BL_CALLOC(1, sizeof *t);
    if (!t) {
        fail(bl, c, "busy", "no memory for the job");
        return;
    }
    char why[200] = "";
    const double fs = bl->p.sig_rate ? bl->p.sig_rate(bl->p.ctx) : 48000.0; /* the transmitter's */
    t->m = m;
    t->name = m->name;
#if STX_MULTI
    static const rdof_sig_mode_t multi_mode = {.name = "carriers", .tx_free = rdof_sigmulti_tx_free,
                                               .tx_src = rdof_sigmulti_tx_src, .tx_report = rdof_sigmulti_tx_report};
    if (multi) {
        rdof_bl_window_t w;
        get_window(bl, &w);
        t->tx = rdof_sigmulti_tx_new(m, &bl->doc, root, ca, mhz, fs, w.tx_fs, &t->seconds, why, sizeof why);
        t->m = &multi_mode;
    } else
#endif
        t->tx = m->tx_new(&bl->doc, root, fs, &t->seconds, why, sizeof why);
    if (!t->tx) {
        free(t);
        fail(bl, c, "bad_request", "%s", why[0] ? why : "the mode refused its parameters");
        return;
    }
    t->src = t->m->tx_src(t->tx);
    if (!(t->src.rate > 0)) /* else the mode's own (iq's, the client's) */
        t->src.rate = fs;
    t->src.span_lo_hz = span_lo;
    t->src.span_hi_hz = span_hi;
#if BL_NOISE
    if (nz.bw_hz > 0) { /* the span takes the noise in, so the TX LO is placed for it too (a channel's half beside) */
        const double e = rdof_signoise_reach_hz(&nz) - fabs(nz.offset_hz);
        const double lo = nz.offset_hz - e < -6250 ? nz.offset_hz - e : -6250;
        const double hi = nz.offset_hz + e > 6250 ? nz.offset_hz + e : 6250;
        rdof_bl_window_t w;
        get_window(bl, &w);
        if (w.tx_reach_hz > 0 && (hi - lo) / 2 > w.tx_reach_hz) {
            t->m->tx_free(t->tx);
            free(t);
            fail(bl, c, "refused", "the noise and the carrier span %.1f to %+.1f kHz from freq, over the %.1f kHz the "
                 "transmitter reaches now (twice %.1f kHz)", lo / 1e3, hi / 1e3, 2 * w.tx_reach_hz / 1e3,
                 w.tx_reach_hz / 1e3);
            return;
        }
        t->src.span_lo_hz = lo;
        t->src.span_hi_hz = hi;
    }
#endif
    t->freq_hz = (uint32_t)lround(mhz * 1e6);
    t->power = (rdof_bench_power_t){jnum(bl, root, "power_dbm", NAN), (int)jnum(bl, root, "power", 0), 1.0, nz};
    t->max_s = jnum(bl, root, "max_s", t->seconds + STX_TAIL_S);
    t->id = ++bl->next_seq;
    c->stx = t;
    c->op = OP_TX;
    if (c->nheld) { /* what came with the request line while a retune held it */
        stx_input(bl, c, c->held, c->nheld);
        free(c->held);
        c->held = NULL, c->nheld = 0;
    }
    c->nfreqs = 1;
    c->freqs[0] = mhz;
    char cl[16 * RDOF_BL_CLAIMS] = "";
    for (int i = 0, n = 0; i < nmore; i++) {
        c->freqs[c->nfreqs++] = more[i];
        n += snprintf(cl + n, sizeof cl - (size_t)n, ",%.6f", more[i]);
    }
    const uint64_t want = t->m->tx_in_want ? t->m->tx_in_want(t->tx) : 0;
    char nj[160];
    noise_json(bl, &t->power, nj, sizeof nj);
    emit(bl, c, "{\"tx\":{\"mode\":\"%s\",\"freq\":%.6f,\"carriers\":[%.6f%s],\"rate\":%.1f,\"seconds\":%.3f,"
         "\"input_bytes\":%llu%s}}", m->name, mhz, mhz, cl, t->src.rate, t->seconds, (unsigned long long)want, nj);
    wait_start(bl, c, W_MODEM, root, now);
    if (c->expect_s <= 0)
        c->expect_s = t->seconds + 3.0;
}

static void stx_open(rdof_bl_t *bl, conn_t *c, double now);

static void stx_granted(rdof_bl_t *bl, conn_t *c, int ci, double now)
{
    sigtx_t *t = c->stx;
    bl->tx_conn = ci;
    t->started = now;
    stx_feed(t); /* the stream so far is in before the key-up: a prebuffer */
    t->retry_until = 0;
    stx_open(bl, c, now);
}

#define STX_RETRY_S 10.0

/* The source keyed (started), not yet (asked again from tick_tx) or refused. */
static void stx_open(rdof_bl_t *bl, conn_t *c, double now)
{
    sigtx_t *t = c->stx;
    t->why[0] = 0;
    set_tx_port(bl, c);
    const airtx_t *a = t->air ? t->tx : NULL;
    const int r = a ? bl->p.air_open(bl->p.ctx, a->air, t->freq_hz, t->power, a->b, a->n, a->plays, t->why,
                                     sizeof t->why)
                    : bl->p.sig_open(bl->p.ctx, t->freq_hz, t->power, t->seconds, &t->src, t->why, sizeof t->why);
    if (r == 0 && (!t->retry_until || now < t->retry_until)) {
        if (!t->retry_until) {
            t->retry_until = now + STX_RETRY_S;
            emit(bl, c, "{\"note\":\"waiting to transmit: %s\"}", t->why[0] ? t->why : "the transmitter is busy");
        }
        return;
    }
    if (r <= 0) {
        fail(bl, c, r ? "unavailable" : "busy", "can't transmit: %s", t->why[0] ? t->why : "the transmitter is busy");
        return;
    }
    t->retry_until = 0;
    t->started = now;
    t->open = true;
    t->txh_on = txh_get(bl, &t->txh0);
    char q[220] = "null";
    if (t->why[0])
        jstr(t->why, q, sizeof q);
    emit(bl, c, "{\"started\":%ld,\"t\":%.6f,\"note\":%s}", t->id, utc_now(bl, now), q);
}

static void tick_tx(rdof_bl_t *bl, conn_t *c, double now)
{
    sigtx_t *t = c->stx;
    stx_feed(t);
    if (!t->open && t->retry_until && c->wait == W_NONE)
        stx_open(bl, c, now);
    if (!t->open || c->wait != W_NONE)
        return;
    char why[200] = "";
    const int st = bl->p.sig_state(bl->p.ctx, why, sizeof why);
    if (st < 0) {
        fail(bl, c, "internal", "transmit failed: %s", why);
        return;
    }
    if (t->m->tx_record) { /* what it reports while it sends */
        char rec[256];
        size_t n;
        while ((n = t->m->tx_record(t->tx, rec, sizeof rec)) > 0)
            emit(bl, c, "%.*s", (int)n, rec);
    }
    const bool late = now - t->started > t->max_s;
    if (st != 2 && !late)
        return;
    bl->p.sig_close(bl->p.ctx);
    t->open = false;
    bl->tx_conn = -1;
    char rep[STX_MULTI ? 4096 : 600] = ""; /* several carriers: each one's (8 fsk4 reports pass 2 KB) */
    if (t->m->tx_report && !t->m->tx_report(t->tx, rep, sizeof rep))
        rep[0] = 0;
    rdof_bl_window_t w; /* the carrier is set for the crystal as best known: how far that may be off */
    get_window(bl, &w);
    char pp[256];
    put_ppm_at(pp, sizeof pp, &w, t->freq_hz);
    char nj[160];
    noise_json(bl, &t->power, nj, sizeof nj);
    char fj[200] = "";
    if (t->txh_on) {
        fj[0] = ',';
        txh_fault(bl, &t->txh0, fj + 1, sizeof fj - 1);
        if (!fj[1])
            fj[0] = 0;
    }
    emit(bl, c, "{\"done\":{\"mode\":\"%s\",\"freq\":%.6f,\"on_air_s\":%.3f,\"input_bytes\":%llu,\"cut\":%s,%s%s%s%s}}",
         t->name, t->freq_hz / 1e6, now - t->started, (unsigned long long)t->taken, late ? "true" : "false", pp, rep,
         nj, fj);
    c->state = C_DONE;
}

/* {"op":"rx","mode":M,"freq":MHz,"seconds":S,"bw":Hz,"streams":"audio,disc", the mode's parameters} */
static void op_rx(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, false))
        return;
    const rdof_sig_mode_t *m = sig_mode(bl, c, root, false);
    if (!m)
        return;
    /* a channel's own outputs: where there's no wideband history, or the platform makes one anywhere (ch_any: none
       cut from the history on the bench's core, a quarter of a W12's core 0 at 384 kS/s) */
    const bool wide = has_wide(bl);
    bool chan = bl->p.ch_open && (!wide || bl->p.ch_any);
    if (!wide && !chan) {
        fail(bl, c, "unsupported", "this bench keeps no I/Q");
        return;
    }
    if (!req_rx_port(bl, c, root, false))
        return;
    if (cport(c) == 2 && !wide && !bl->p.ch_open2) {
        fail(bl, c, "unsupported", "rx_port 2: this receiver keeps its channels' I/Q, port 1's alone");
        return;
    }
    if (cport(c) == 2 && wide) /* cut from port 2's history */
        chan = false;
    rdof_bl_window_t w;
    get_window_on(bl, cport(c), &w);
    const double mhz = jnum(bl, root, "freq", NAN), secs = jnum(bl, root, "seconds", 10),
                 bw = jnum(bl, root, "bw", 16000), sq = jnum(bl, root, "squelch_dbfs", NAN),
                 over = jnum(bl, root, "squelch_over_db", 10);
    if (!w.running || w.fs <= 0) {
        if (rerun_after_tune(bl, c))
            return;
        fail(bl, c, "unavailable", "the receiver isn't running");
        return;
    }
    if (!isfinite(mhz) || mhz * 1e6 < w.lo_hz || mhz * 1e6 > w.hi_hz) {
        outside(bl, c, root, mhz, &w, now);
        return;
    }
    if (!(secs > 0 && secs <= 3600) || !(bw >= 1000 && bw <= 40000) || !(over > 0 && over <= 60)) {
        fail(bl, c, "bad_request", "seconds 0-3600, bw 1000-40000 Hz, squelch_over_db 0-60");
        return;
    }
    sigrx_t *r = RDOF_BL_CALLOC(1, sizeof *r);
    if (chan && rerun_after_tune(bl, c)) { /* a tune or its end under way: the channels as they'll be */
        free(r);
        return;
    }
    if (r)
        r->cs.h = -1, r->port = cport(c);
    if (r && chan &&
        !chsrc_open(bl, &r->cs, cport(c), mhz * 1e6, rdof_bl_seen_hz(&w, mhz * 1e6), w.fs, 2 * SRX_FLOOR_S + 2, bw)) {
        chsrc_close(bl, &r->cs);
        if (!wide) {
            free(r);
            no_channel(bl, c, root, mhz, &w, now);
            return;
        }
        chan = false; /* none free: cut from the history */
    }
    if (!r || (chan ? !chan_none(&r->ch, w.fs) : !chan_init(&r->ch, w.fs, rdof_bl_seen_hz(&w, mhz * 1e6), bw))) {
        if (r) /* the channel where its carrier truly shows */
            chsrc_close(bl, &r->cs);
        free(r);
        fail(bl, c, "unavailable", "no memory for a channel");
        return;
    }
    r->m = m;
    r->corr_hz = rdof_bl_seen_hz(&w, mhz * 1e6) - (mhz * 1e6 - w.center_hz);

    r->rate = w.fs / r->ch.d;
    if (bw > 0.9 * r->rate) {
        const double most = 0.9 * r->rate;
        chan_free(&r->ch), chsrc_close(bl, &r->cs), free(r);
        fail(bl, c, "bad_request", "bw is at most %.0f Hz here", most);
        return;
    }
    char why[200] = "";
    /* made now so a bad parameter is refused at once; without squelch_dbfs made again once the floor is known */
    r->rx = m->rx_new(&bl->doc, root, r->rate, isfinite(sq) ? sq : -60, why, sizeof why);
    const int maxn = RDOF_BL_IQ_CHUNK / r->ch.d + 2;
    r->y = RDOF_BL_MALLOC(sizeof(float) * 2 * (size_t)maxn);
    r->pcm = RDOF_BL_MALLOC(sizeof(int16_t) * (size_t)maxn);
    r->rec = RDOF_BL_MALLOC(SRX_REC);
    bool ok = r->rx && r->y && r->pcm && r->rec;
    for (int k = 0; ok && k < RDOF_SIG_STREAMS; k++)
        ok = (r->out[k] = RDOF_BL_MALLOC(sizeof(float) * (size_t)maxn)) != NULL;
    if (!ok || !big_out(c, 0)) {
        c->srx = r;
        sig_end(bl, c);
        if (why[0])
            fail(bl, c, "bad_request", "%s", why);
        else
            fail(bl, c, "unavailable", "no memory for a receiver");
        return;
    }
    r->nst = m->rx_streams(r->rx, r->st, RDOF_SIG_STREAMS);
    r->bw = chan && r->cs.bw < bw ? r->cs.bw : bw, r->seconds = secs, r->over_db = over;
    r->bsize = (int)lround(r->rate / 1000);
    if (r->bsize < 1)
        r->bsize = 1;
    r->learning = !isfinite(sq);
    r->squelch = sq;
    r->floor_db = NAN;
    r->need_blocks = (long)(SRX_FLOOR_S * 1000);
    c->srx = r;
    c->op = OP_RX;
    c->freq_hz = mhz * 1e6;
    c->state = C_ACTIVE;
    bl->n_iq++;
    if (bl->p.iq_warm && r->cs.h < 0) /* the history only for a channel cut from it */
        bl->p.iq_warm(bl->p.ctx);
    uint64_t oldest = 0, next = 0;
    srx_span(bl, r, &oldest, &next);
    /* the floor from the history where it has some, then on from now */
    uint64_t back = r->learning ? (uint64_t)(SRX_FLOOR_S * w.fs) + (uint64_t)r->ch.ntaps : 0;
    if (back > next - oldest)
        back = next - oldest;
    chan_restart(&r->ch, next - back + (uint64_t)r->ch.ntaps / 2);
    if (!r->learning)
        r->start_sc = r->ch.next_out - (uint64_t)(r->ch.ntaps - 1) / 2;
}

/* The receiver starts: its header line (the floor learned, or squelch_dbfs given). False after a failure. */
static bool srx_start(rdof_bl_t *bl, conn_t *c, uint64_t first, double now, const rdof_bl_window_t *w)
{
    sigrx_t *r = c->srx;
    if (r->learning) { /* the floor: the median 1 ms block */
        long acc = 0;
        int m = 0;
        while (m < TRIG_HIST - 1 && (acc += r->hist[m]) <= r->nz / 2)
            m++;
        r->floor_db = r->nz ? -150 + m * 0.5 + 0.25 : -100;
        r->squelch = r->floor_db + r->over_db;
        r->learning = false;
        /* the request again (the parser's document is the latest request's): the receiver with this squelch */
        bl->doc = (rdof_jdoc_t){.nodes = bl->nodes, .max = NODES, .buf = bl->strbuf, .cap = RDOF_BL_LINE_MAX + 64};
        const int root = rdof_jparse(&bl->doc, c->line, c->ln);
        char why[200] = "";
        r->m->rx_free(r->rx);
        r->rx = root >= 0 ? r->m->rx_new(&bl->doc, root, r->rate, r->squelch, why, sizeof why) : NULL;
        if (!r->rx) {
            fail(bl, c, "internal", "the receiver didn't start again: %s", why);
            return false;
        }
        r->nst = r->m->rx_streams(r->rx, r->st, RDOF_SIG_STREAMS);
    }
    r->start_sc = first;
    r->end_sc = first + (uint64_t)(r->seconds * w->fs);
    uint64_t oldest = 0, next = 0;
    srx_span(bl, r, &oldest, &next);
    char st[RDOF_SIG_STREAMS * 120] = "", fl[24] = "null";
    size_t k = 0;
    for (int i = 0; i < r->nst && k < sizeof st; i++)
        k += (size_t)snprintf(st + k, sizeof st - k, "%s{\"name\":\"%s\",\"unit\":\"%s\",\"rate\":%.3f,\"full\":%.3f}",
                              i ? "," : "", r->st[i].name, r->st[i].unit, r->st[i].rate, r->st[i].full);
    if (isfinite(r->floor_db))
        snprintf(fl, sizeof fl, "%.1f", r->floor_db);
    char pp[256];
    put_ppm_at(pp, sizeof pp, w, c->freq_hz);
    emit(bl, c,
         "{\"rx\":{\"mode\":\"%s\",\"freq\":%.6f,\"rate\":%.3f,\"bw\":%.0f,\"t0\":%.6f,\"sc0\":%llu,\"seconds\":%.3f,"
         "\"floor_dbfs\":%s,\"squelch_dbfs\":%.1f,\"scale_db\":%.2f,%s,\"corr_hz\":%.2f,\"streams\":[%s]}}",
         r->m->name, c->freq_hz / 1e6, r->rate, r->bw, trig_utc(bl, first, now, next, w->fs),
         (unsigned long long)first, r->seconds, fl, r->squelch, w->iq_scale_db, pp, r->corr_hz, st);
    return true;
}

static void srx_records(rdof_bl_t *bl, conn_t *c)
{
    sigrx_t *r = c->srx;
    size_t n;
    while (room(c) > SRX_REC + 16 && (n = r->m->rx_record(r->rx, r->rec, SRX_REC - 16)) > 0) {
        r->rec[n] = 0;
        emit(bl, c, "{\"rec\":%s}", r->rec);
    }
}

/* s at p (no terminator): the end */
static char *cat(char *p, const char *s)
{
    const size_t n = strlen(s);
    memcpy(p, s, n);
    return p + n;
}

/* v in decimal at p: the end */
static char *cat_u(char *p, unsigned long v)
{
    char d[24];
    int k = 0;
    do
        d[k++] = (char)('0' + v % 10), v /= 10;
    while (v);
    while (k)
        *p++ = d[--k];
    return p;
}

/* This task's run time, us (wraps): the platform's (a W12's FreeRTOS counter), else the thread's CPU clock. */
static uint32_t job_cpu_us(const rdof_bl_t *bl)
{
    if (bl->p.cpu_us)
        return bl->p.cpu_us(bl->p.ctx);
    struct timespec ts;
#ifdef CLOCK_THREAD_CPUTIME_ID
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint32_t)((uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u);
}

/* The run time since the last lap to part k. */
static void srx_lap(const rdof_bl_t *bl, sigrx_t *r, int k)
{
    const uint32_t t = job_cpu_us(bl);
    r->cpu[k] += (uint32_t)(t - r->cpu_at) * 1e-6;
    r->cpu_at = t;
}

static void tick_rx(rdof_bl_t *bl, conn_t *c, double now)
{
    sigrx_t *r = c->srx;
    r->cpu_at = job_cpu_us(bl); /* between ticks: other jobs' */
    rdof_bl_window_t w;
    get_window(bl, &w);
    const uint64_t g = (uint64_t)(r->ch.ntaps - 1) / 2, d = (uint64_t)r->ch.d;
    double dt = r->last_tick > 0 ? now - r->last_tick : 0.02;
    r->last_tick = now;
    /* at most 0.5 s of input a tick, as a trigger's: a W12's ticks come 0.3 to 0.7 s apart at 384 kS/s, and at
     * 0.25 s an rx fell out of the 2 s history beside another job */
    dt = dt < 0.02 ? 0.02 : dt > 0.25 ? 0.25 : dt;
    long budget = (long)(2 * dt * w.fs) + RDOF_BL_IQ_CHUNK; /* the lock is held: at most this much a tick */
    srx_records(bl, c);
    while (budget > 0) {
        if (!r->learning && r->end_sc && r->ch.next_out - g >= r->end_sc) {
            srx_records(bl, c);
            if (room(c) < SRX_REC + 400)
                return;
            size_t n = r->m->rx_summary(r->rx, r->rec, SRX_REC - 400);
            if (!n)
                strcpy(r->rec, "null"), n = 4;
            r->rec[n] = 0;
            const long gaps = r->gaps + (r->filled + (long)d - 1) / (long)d;
            char cpu[160], *q = cpu;
            for (int k = 0; k < SRX_CPU_N; k++)
                q += snprintf(q, sizeof cpu - (size_t)(q - cpu), "%s\"%s\":%.3f", k ? "," : "", srx_cpu_names[k],
                              r->cpu[k]);
            emit(bl, c, "{\"done\":{\"mode\":\"%s\",\"freq\":%.6f,\"seconds\":%.3f,\"samples\":%ld,\"gap_samples\":%ld,"
                        "\"cpu_s\":{%s},\"summary\":%s}}",
                 r->m->name, c->freq_hz / 1e6, r->samples / r->rate, r->samples, gaps, cpu, r->rec);
            c->state = C_DONE;
            return;
        }
        const size_t frame = (size_t)r->nst * ((size_t)(RDOF_BL_IQ_CHUNK / r->ch.d + 2) * 2 + 120) + 200;
        if (room(c) < frame)
            return; /* the client is behind: later */
        uint64_t oldest = 0, next = 0, first = 0;
        long got, fill = 0;
        int n = 0;
        srx_lap(bl, r, SRX_OTHER);
        if (r->cs.h >= 0) { /* the channel's own outputs: each one at its wideband sample */
            got = chsrc_read(bl, &r->cs, r->ch.sc, RDOF_BL_IQ_CHUNK / r->ch.d + 1, &fill, &oldest, &next);
            if (got > 0) {
                const uint64_t *at = r->cs.at;
                if (!r->learning && r->end_sc && at[0] > r->ch.next_out) { /* instants missing before these */
                    const uint64_t k = (at[0] - r->ch.next_out) / d;
                    r->gaps += (long)k;
                    if (k)
                        emit(bl, c, "{\"gap\":{\"sc\":%llu,\"samples\":%llu}}", (unsigned long long)r->ch.next_out,
                             (unsigned long long)k);
                }
                memcpy(r->y, r->cs.y, sizeof(float) * 2 * (size_t)got);
                first = at[0], n = (int)got, fill *= (long)d;
                r->ch.sc = at[got - 1] + 1, r->ch.next_out = at[got - 1] + d;
                got *= (long)d;
            }
        } else {
            got = bl->p.iq_read(bl->p.ctx, r->port, r->ch.sc, bl->iq, RDOF_BL_IQ_CHUNK, &oldest, &next);
        }
        srx_lap(bl, r, SRX_READ);
        if (got <= 0 && r->ch.sc < oldest) { /* overwritten before it went: on from the oldest, what's between lost */
            const uint64_t want = oldest + g, first = r->ch.next_out - g;
            const uint64_t k = want > first ? (want - first + d - 1) / d : 0;
            if (!r->learning && r->end_sc) {
                r->gaps += (long)k;
                emit(bl, c, "{\"gap\":{\"sc\":%llu,\"samples\":%llu}}", (unsigned long long)first,
                     (unsigned long long)k);
            }
            chan_restart(&r->ch, first + k * d);
            continue;
        }
        if (got <= 0)
            return; /* not written yet */
        budget -= got;
        if (r->cs.h < 0) {
            fill = bl->p.iq_filled ? bl->p.iq_filled(bl->p.ctx, r->port, r->ch.sc, got) : 0;
            n = chan_run(&r->ch, bl->iq, got, r->y, &first);
            srx_lap(bl, r, SRX_CHAN);
        }
        if (!n)
            continue;
        if (r->learning) {
            for (int i = 0; i < n && r->learning; i++) {
                r->bp += r->y[2 * i] * r->y[2 * i] + r->y[2 * i + 1] * r->y[2 * i + 1];
                if (++r->bn < r->bsize)
                    continue;
                const double db = 10 * log10(r->bp / r->bsize + 1e-30);
                /* blocks of exact zeros left out, as a trigger's: the Pluto's channelizer quantizes a quiet band
                   (146.535 MHz at --gain 0, 2026-11-08) to zero */
                if (r->bp > 0) {
                    const int b = (int)((db + 150) * 2);
                    r->hist[b < 0 ? 0 : b >= TRIG_HIST ? TRIG_HIST - 1 : b]++;
                    r->nz++;
                }
                r->bn = 0, r->bp = 0;
                if (++r->blocks >= r->need_blocks && !srx_start(bl, c, first + (uint64_t)(i + 1) * d, now, &w))
                    return;
            }
            continue; /* the receiver takes the samples after the floor's */
        }
        if (!r->end_sc && !srx_start(bl, c, first, now, &w))
            return;
        int keep = n; /* nothing past the end */
        if (first + (uint64_t)(n - 1) * d >= r->end_sc)
            keep = first >= r->end_sc ? 0 : (int)((r->end_sc - first + d - 1) / d);
        if (fill > 0) {
            r->filled += fill;
            emit(bl, c, "{\"gap\":{\"sc\":%llu,\"filler\":%ld}}", (unsigned long long)first, fill);
        }
        if (!keep)
            continue;
        int nout[RDOF_SIG_STREAMS] = {0};
        srx_lap(bl, r, SRX_OTHER);
        r->m->rx_feed(r->rx, r->y, keep, r->out, nout);
        srx_lap(bl, r, SRX_DEMOD);
        r->samples += keep;
        for (int s = 0; s < r->nst; s++) {
            if (nout[s] <= 0)
                continue;
            const float k = 32767.0f / (float)r->st[s].full;
            for (int i = 0; i < nout[s]; i++) {
                const float v = r->out[s][i] * k;
                r->pcm[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : rdof_bl_round(v));
            }
            /* the header without printf: a W12 formats one each few ms, and newlib's is slow there */
            char hdr[160], *h = hdr;
            h = cat(h, "{\"pcm\":{\"stream\":\"");
            h = cat(h, r->st[s].name);
            h = cat_u(cat(h, "\",\"seq\":"), r->seq++);
            h = cat_u(cat(h, ",\"n\":"), (unsigned long)nout[s]);
            h = cat(cat_u(cat(h, "},\"bytes\":"), 2ul * (unsigned long)nout[s]), "}\n");
            put_bytes(c, hdr, (size_t)(h - hdr));
            put_bytes(c, r->pcm, (size_t)(2 * nout[s]));
        }
        srx_lap(bl, r, SRX_PCM);
        srx_records(bl, c);
        srx_lap(bl, r, SRX_RECORDS);
    }
}

/* The confirmed-data responder: arm (a transmit frequency of the bench), disarm, status. */
static void op_mssim(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!req_session(bl, c, root, false))
        return;
    if (!bl->p.mssim) {
        fail(bl, c, "unsupported", "this bench has no responder");
        return;
    }
    const char *action = jstrv(bl, root, "action");
    if (!action)
        action = "status";
    const double mhz = jnum(bl, root, "freq", NAN);
    if (!strcmp(action, "arm") && cannot(bl, "mssim")) {
        fail(bl, c, "unsupported", "%s", cannot(bl, "mssim"));
        return;
    }
    if (!strcmp(action, "arm") && !tx_ok(bl, mhz)) {
        fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", mhz);
        return;
    } else if (strcmp(action, "arm") && strcmp(action, "disarm") && strcmp(action, "status")) {
        fail(bl, c, "bad_request", "action is arm, disarm or status");
        return;
    }
    const rdof_bench_power_t power = {.dbm = jnum(bl, root, "power_dbm", NAN), .level = (int)jnum(bl, root, "power", 0),
                                      .dev_scale = 1.0};
    const double seconds = jnum(bl, root, "seconds", 300.0);
    /* a responder where no channel decodes DMR (or past the transmitter's reach): a tune there, held while armed */
    if (!strcmp(action, "arm") && reach_tune(bl, c, root, mhz, true, true, now))
        return;
    const uint32_t since = (uint32_t)jnum(bl, root, "since", 0);
    char *out = bl->ms_out;
    const char *code = "unavailable";
    if (!bl->p.mssim(bl->p.ctx, action, c->line, c->ln, isfinite(mhz) ? (uint32_t)lround(mhz * 1e6) : 0,
                     (int)jnum(bl, root, "cc", 1), power, seconds, since, out, sizeof bl->ms_out, &code)) {
        fail(bl, c, code, "%s", out);
        return;
    }
    if (!strcmp(action, "arm") && bl->tn[0].conn == (int)(c - bl->c)) { /* its tune outlasts the request */
        bl->tn[0].conn = -1;
        bl->tn[0].ms_until = now + (seconds > 0 && seconds < 1800 ? seconds : 1800);
    } else if (!strcmp(action, "disarm") && bl->tn[0].ms_until > 0)
        tune_end(bl, 1, now);
    emit(bl, c, "{\"mssim\":{%s}}", out);
}

/* {"op":"site","action":"start"|"status"|"air"|"stop", ...}: a test site the gateway runs in place of its settings'
 * own (section 14.13). Each carrier's out must be a transmit frequency of this bench; the gateway checks the rest. */
static void op_site(rdof_bl_t *bl, conn_t *c, int root)
{
    if (!bl->p.site) {
        fail(bl, c, "unsupported", "this bench runs no test site");
        return;
    }
    const char *action = jstrv(bl, root, "action");
    if (!action)
        action = "status";
    if (strcmp(action, "start") && strcmp(action, "status") && strcmp(action, "air") && strcmp(action, "stop")) {
        fail(bl, c, "bad_request", "action is start, status, air or stop");
        return;
    }
    if (!strcmp(action, "start")) {
        if (cannot(bl, "site")) {
            fail(bl, c, "unsupported", "%s", cannot(bl, "site"));
            return;
        }
        const int ca = jget(bl, root, "carriers");
        const rdof_jnode_t *a = rdof_jnode(&bl->doc, ca);
        if (!a || a->type != RDOF_JARR || !a->count) {
            fail(bl, c, "bad_request", "carriers: a list of carriers ({\"out\": MHz, \"in\": MHz, \"chan\": N})");
            return;
        }
        for (int i = 0; i < a->count; i++) {
            const double out = jnum(bl, rdof_jat(&bl->doc, ca, i), "out", NAN);
            if (!tx_ok(bl, out)) {
                fail(bl, c, "refused", "carrier %d's out, %.4f MHz, isn't a transmit frequency of this bench", i + 1,
                     out);
                return;
            }
        }
    }
    const char *req = c->line;
    size_t len = c->ln;
    if (!strcmp(action, "air")) { /* the air MSs' line alone */
        if (!(req = jstrv(bl, root, "line"))) {
            fail(bl, c, "bad_request", "line: a line for the site's air MSs (\"1000001 group 1 3000\")");
            return;
        }
        len = strlen(req);
    }
    char *out = bl->ms_out;
    const char *code = "unavailable";
    if (!bl->p.site(bl->p.ctx, action, req, len, out, sizeof bl->ms_out, &code)) {
        fail(bl, c, code, "%s", out);
        return;
    }
    emit(bl, c, "{\"site\":{%s}}", out);
}

/* End a run, listen or bursts request now, as its timer would: the same records, summary, files and exit 0
 * (section 14.3). A key-up on the air goes out whole; what would come after it (more key-ups, listen_after) doesn't.
 * A capture ends with the samples sent so far (a raw one being taken: those taken so far) and its done; a measure
 * plan with the capture under way, then its done. NULL, or why it can't. */
static const char *job_stop(rdof_bl_t *bl, conn_t *c, double now)
{
    if (c->state != C_ACTIVE)
        return "it has ended";
    if (c->op == OP_CAPTURE) {
        if (c->sc_end > c->sc)
            c->sc_end = c->sc;
        return NULL;
    }
    if (c->op == OP_RAW) {
        if (c->raw_phase >= 2) {
            if (c->sc_end > c->sc)
                c->sc_end = c->sc;
            return NULL;
        }
        if (c->raw_phase == 0)
            return "it hasn't started: close the connection to cancel it";
        if (!bl->p.raw_end)
            return "this bench can't end a raw capture while it's taken";
        bl->p.raw_end(bl->p.ctx);
        return NULL;
    }
    if (c->op == OP_MEASURE) {
        if (!bl->p.meas_end)
            return "this bench runs a plan to its end";
        if (c->raw_phase == 0) /* not started: it never will */
            return "it hasn't started: close the connection to cancel it";
        bl->p.meas_end(bl->p.ctx);
        return NULL;
    }
    if (c->op != OP_RUN && (c->rerun || c->autotune)) { /* not started yet: a retune first */
        c->stop_early = true;
        return NULL;
    }
    if (c->op == OP_BURSTS || c->op == OP_LISTEN) {
        bursts_done(bl, c, "stopped", now);
        return NULL;
    }
    job_t *J = c->job;
    if (c->op != OP_RUN || !J)
        return "it isn't a job";
    if (J->job.cmd == RDOF_BJ_OUTBOUND)
        return "an outbound runs to its end";
    if (!J->stop)
        run_log(bl, c, now, "stopped by the client");
    J->stop = true;
    if (c->wait != W_NONE) { /* still waiting for the modem: it never keys */
        c->wait = W_NONE;
        run_exit(bl, c, 0, NULL);
    }
    return NULL;
}

/* A line after the request, on its own connection: {"op":"end"} ends it now (job_stop); anything else is noted. */
static void tail_input(rdof_bl_t *bl, conn_t *c, const char *b, size_t n, double now)
{
    for (size_t i = 0; i < n && c->state == C_ACTIVE; i++) {
        if (b[i] != '\n') {
            if (c->tn + 1 < (int)sizeof c->tail)
                c->tail[c->tn++] = b[i];
            continue;
        }
        c->tail[c->tn] = 0;
        const int tn = c->tn;
        c->tn = 0;
        if (!tn || (tn == 1 && c->tail[0] == '\r'))
            continue;
        bl->doc = (rdof_jdoc_t){.nodes = bl->nodes, .max = NODES, .buf = bl->strbuf, .cap = RDOF_BL_LINE_MAX + 64};
        const int root = rdof_jparse(&bl->doc, c->tail, (size_t)tn);
        const rdof_jnode_t *r = rdof_jnode(&bl->doc, root);
        const char *op = r && r->type == RDOF_JOBJ ? jstrv(bl, root, "op") : NULL;
        const char *no = op && !strcmp(op, "end") ? job_stop(bl, c, now) : "only {\"op\":\"end\"} is read after the request";
        if (no) {
            char m[120], q[160];
            snprintf(m, sizeof m, "not ended: %s", no);
            jstr(m, q, sizeof q);
            emit(bl, c, "{\"note\":%s}", q);
        }
    }
}

/* {"op":"stop","job":ID}: another connection ends job ID now, as {"op":"end"} on its own would. A job of a session
 * is stopped only by a request naming that session. */
static void op_stop(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    const double id = jnum(bl, root, "job", NAN);
    const char *sess = jstrv(bl, root, "session");
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        conn_t *o = &bl->c[i];
        if (o->state != C_ACTIVE || o->op != OP_RUN || !o->job || (double)o->job->id != id)
            continue;
        if (o->sess >= 0 && (!sess || strcmp(sess, bl->s[o->sess].id))) {
            fail(bl, c, "refused", "job %.0f is session %s's", id, bl->s[o->sess].id);
            return;
        }
        const char *no = job_stop(bl, o, now);
        if (no)
            fail(bl, c, "refused", "job %.0f: %s", id, no);
        else
            emit(bl, c, "{\"stopped\":%.0f}", id);
        return;
    }
    fail(bl, c, "bad_request", "no running job %.0f here", id);
}

static void request(rdof_bl_t *bl, int ci, double now)
{
    conn_t *c = &bl->c[ci];
    bl->doc = (rdof_jdoc_t){.nodes = bl->nodes, .max = NODES, .buf = bl->strbuf, .cap = RDOF_BL_LINE_MAX + 64};
    const int root = rdof_jparse(&bl->doc, c->line, c->ln);
    const rdof_jnode_t *r = rdof_jnode(&bl->doc, root);
    if (!r || r->type != RDOF_JOBJ) {
        fail(bl, c, "bad_request", "the request isn't a JSON object: %s", bl->doc.error);
        return;
    }
    const char *op = jstrv(bl, root, "op");
    refresh_freqs(bl);
    c->state = C_DONE; /* each op below says otherwise */
    if (!op)
        fail(bl, c, "bad_request", "no op");
    else if (!strcmp(op, "info"))
        op_info(bl, c, now);
    else if (!strcmp(op, "status"))
        op_status(bl, c, now);
    else if (!strcmp(op, "session"))
        op_session(bl, c, ci, root, now);
    else if (!strcmp(op, "claim"))
        op_claim(bl, c, root, now);
    else if (!strcmp(op, "release"))
        op_release(bl, c, root, now);
    else if (!strcmp(op, "hold"))
        op_hold(bl, c, root, now);
    else if (!strcmp(op, "bursts"))
        op_bursts(bl, c, root, now, false);
    else if (!strcmp(op, "listen"))
        op_bursts(bl, c, root, now, true);
    else if (!strcmp(op, "capture"))
        op_capture(bl, c, root, now);
    else if (!strcmp(op, "run"))
        op_run(bl, c, ci, root, now);
    else if (!strcmp(op, "trigger"))
        op_trigger(bl, c, root, now, false);
    else if (!strcmp(op, "track"))
        op_trigger(bl, c, root, now, true);
    else if (!strcmp(op, "tx"))
        op_tx(bl, c, root, now);
    else if (!strcmp(op, "rx"))
        op_rx(bl, c, root, now);
    else if (!strcmp(op, "tune"))
        op_tune(bl, c, root, now);
    else if (!strcmp(op, "mssim"))
        op_mssim(bl, c, root, now);
    else if (!strcmp(op, "ipgw"))
        op_ipgw(bl, c, ci, root, now);
    else if (!strcmp(op, "stop"))
        op_stop(bl, c, root, now);
    else if (!strcmp(op, "site"))
        op_site(bl, c, root);
    else if (!strcmp(op, "measure"))
        op_measure(bl, c, now);
    else if (!strcmp(op, "activity") || !strcmp(op, "burstlog") || !strcmp(op, "bridge"))
        fail(bl, c, "unsupported", "this bench has no %s yet", op);
    else
        fail(bl, c, "bad_request", "no op %s", op);
}

/* ── the tick ─────────────────────────────────────────────────────────────── */

/* The first waiter for the modem (the lowest seq), -1 none. */
static int modem_next(const rdof_bl_t *bl)
{
    int best = -1;
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        const conn_t *c = &bl->c[i];
        if (c->state == C_ACTIVE && c->wait == W_MODEM && (best < 0 || c->seq < bl->c[best].seq))
            best = i;
    }
    return best;
}

/* ── the IP gateway (the ipgw op) ─────────────────────────────────────────── */

#if RDOF_FEATURE_DATA_BLOCKS

/* An armed gateway: one listen route, its datagrams down as packets through the bench's transmitter, one key-up
 * each, and the packets heard on its frequency up. */
struct ig {
    rdof_ipgw_t g;
    int sess;                 /* the arming session */
    char sess_id[12];
    double mhz;
    uint32_t freq_hz;
    int cc, ch;
    rdof_bench_power_t power;
    double until, next_tick, now;
    bool tuned;               /* its own tune holds the receiver (tune_ms_until) */
    int port;                 /* the socket's (mode listen) */
    bool routed;              /* mode routed: the platform's route, no socket */
    char hosts[80];           /* routed: the hosts, as text */
    uint8_t lan_buf[RDOF_IPGW_MAX_PACKET + 64];
    rdof_ipgw_dmr_t q[IG_QUEUE];
    double q_at[IG_QUEUE];
    int qh, qn;
    int state;                /* 0 idle, 1 keyed and pushing, 2 unkeyed, draining */
    int next;                 /* bursts of the head packet pushed */
    double key_at;
    uint32_t keyups, tx_failed, tx_waited; /* key-ups that went out; refused or failed; waited too long */
    char why[120];            /* the last refusal */
};

static bool ig_send_dmr(void *ctx, const rdof_ipgw_dmr_t *p)
{
    rdof_bl_t *bl = ctx;
    struct ig *I = bl->ig;
    if (!I || I->qn == IG_QUEUE || p->nbursts <= 0)
        return false;
    const int k = (I->qh + I->qn) % IG_QUEUE;
    I->q[k] = *p;
    I->q_at[k] = I->now;
    I->qn++;
    return true;
}

static bool ig_send_listen(void *ctx, int route, uint32_t ip, uint16_t port, const uint8_t *data, size_t len)
{
    rdof_bl_t *bl = ctx;
    return bl->udp.send && bl->udp.send(bl->udp.ctx, ip, port, data, len);
}

static bool ig_send_routed(void *ctx, const uint8_t *data, size_t len)
{
    rdof_bl_t *bl = ctx;
    return bl->route.send && bl->route.send(bl->route.ctx, data, len);
}

static void ig_drop_head(struct ig *I)
{
    I->qh = (I->qh + 1) % IG_QUEUE;
    I->qn--;
}

/* The gateway transmits now: other jobs wait for the modem until it's done. */
static bool ig_keyed(const rdof_bl_t *bl) { return bl->ig && bl->ig->state != 0; }

static void ig_why(struct ig *I, const char *why)
{
    snprintf(I->why, sizeof I->why, "%s", why);
    for (char *s = I->why; *s; s++)
        if (*s == '"' || *s == '\\' || (unsigned char)*s < 0x20)
            *s = '\'';
}

static void ig_disarm(rdof_bl_t *bl, const char *why, double now)
{
    struct ig *I = bl->ig;
    if (!I)
        return;
    if (I->state != 0 && bl->p.tx_close)
        bl->p.tx_close(bl->p.ctx);
    if (I->routed) {
        if (bl->route.close)
            bl->route.close(bl->route.ctx);
    } else if (bl->udp.close) {
        bl->udp.close(bl->udp.ctx);
    }
    const bool tuned = I->tuned;
    bl->ig = NULL;
    bl->n_bursts--;
    free(I);
    if (tuned && bl->tn[0].ms_until > 0)
        tune_end(bl, 1, now);
    (void)why;
}

/* The status members (no braces) into out. */
static void ig_json(rdof_bl_t *bl, char *out, size_t cap, bool armed)
{
    const struct ig *I = bl->ig;
    if (!I) {
        snprintf(out, cap, "\"armed\":false");
        return;
    }
    const rdof_ipgw_route_t *r = &I->g.cfg.routes[0];
    char to[32], heard[200] = "", lan[24];
    const char *all = "{}";
    snprintf(lan, sizeof lan, "%u.%u.%u.%u/%d", (unsigned)(I->g.lan.net >> 24), (unsigned)(I->g.lan.net >> 16 & 255),
             (unsigned)(I->g.lan.net >> 8 & 255), (unsigned)(I->g.lan.net & 255),
             I->g.lan.mask ? 32 - __builtin_ctz(I->g.lan.mask) : 0);
    if (r->port)
        snprintf(to, sizeof to, "%u.%u.%u.%u:%d", (unsigned)(r->ip >> 24), (unsigned)(r->ip >> 16 & 255),
                 (unsigned)(r->ip >> 8 & 255), (unsigned)(r->ip & 255), r->port);
    else
        snprintf(to, sizeof to, "%u.%u.%u.%u", (unsigned)(r->ip >> 24), (unsigned)(r->ip >> 16 & 255),
                 (unsigned)(r->ip >> 8 & 255), (unsigned)(r->ip & 255));
    size_t k = 0;
    for (int i = 0; i < RDOF_IPGW_HEARD && k + 12 < sizeof heard; i++)
        if (I->g.heard[i].at > 0)
            k += (size_t)snprintf(heard + k, sizeof heard - k, "%s%u", k ? "," : "", (unsigned)I->g.heard[i].id);
    char *buf = bl->tmp; /* off the server thread's stack, and out of a board's internal RAM */
    rdof_json_t j;
    rdof_json_init(&j, buf, sizeof bl->tmp);
    rdof_json_open(&j, NULL);
    rdof_ipgw_status_json(&I->g, &j);
    rdof_json_close(&j);
    if (rdof_json_done(&j)) { /* {"ip_gateway":{...}}: the inner object */
        char *a = strchr(buf + 1, '{'), *z = strrchr(buf, '}');
        if (a && z && z > a) {
            *z = 0;
            all = a;
        }
    }
    const rdof_ipgw_counters_t *n = &I->g.n;
    snprintf(out, cap,
             "\"armed\":%s,\"session\":\"%s\",\"mode\":\"%s\",\"freq\":%.6f,\"cc\":%d,\"id\":%u,%s%s%s%d,\"%s\":\"%s\","
             "\"left_s\":%.1f,\"up_packets\":%u,\"down_packets\":%u,\"down_inbound\":%u,\"routed_down\":%u,\"flows\":%d,"
             "\"heard\":[%s],"
             "\"tx\":{\"keyups\":%u,\"failed\":%u,\"waited_out\":%u,\"queued\":%d,\"why\":\"%s\"},\"counters\":%s",
             armed ? "true" : "false", I->sess_id, I->routed ? "routed" : "listen", I->mhz, I->cc, (unsigned)I->g.cfg.id,
             I->routed ? "\"lan\":\"" : "", I->routed ? lan : "", I->routed ? "\",\"listen\":" : "\"listen\":", I->port,
             I->routed ? "hosts" : "to", I->routed ? I->hosts : to, I->until - I->now,
             (unsigned)n->up_packets, (unsigned)n->down_packets, (unsigned)n->down_inbound, (unsigned)n->routed_down,
             rdof_ipgw_flows(&I->g), heard,
             (unsigned)I->keyups, (unsigned)I->tx_failed, (unsigned)I->tx_waited, I->qn, I->why, all);
}

static void ig_arm(rdof_bl_t *bl, conn_t *c, int ci, int root, double now)
{
    if (c->sess < 0) {
        fail(bl, c, "bad_request", "arm needs a session");
        return;
    }
    const char *mode = jstrv(bl, root, "mode");
    const bool routed = mode && !strcmp(mode, "routed");
    if (mode && !routed && strcmp(mode, "listen")) {
        fail(bl, c, "bad_request", "mode is listen or routed");
        return;
    }
    const char *no = !bl->p.tx_open ? "this bench doesn't transmit"
                   : cannot(bl, "ipgw") ? cannot(bl, "ipgw")
                   : !routed && !bl->udp.open ? "this bench has no UDP socket for it"
                   : routed && !bl->route.open ? "this bench can't route radio_net (rdofradio: Linux only)"
                   : bl->p.can_tx ? bl->p.can_tx(bl->p.ctx) : NULL;
    if (no) {
        fail(bl, c, "unsupported", "%s", no);
        return;
    }
    if (bl->ig) {
        fail(bl, c, "busy", "a gateway is armed already (session %s): disarm it first", bl->ig->sess_id);
        return;
    }
    const double mhz = jnum(bl, root, "freq", NAN);
    if (!tx_ok(bl, mhz)) {
        fail(bl, c, "refused", "%.4f MHz isn't a transmit frequency of this bench", mhz);
        return;
    }
    const double seconds = jnum(bl, root, "seconds", 300.0);
    const int cc = (int)jnum(bl, root, "cc", 1);
    const double id = jnum(bl, root, "id", 0);
    const double listen = jnum(bl, root, "listen", 0);
    const double pre = jnum(bl, root, "preambles", 0);
    if (!(seconds > 0 && seconds <= IG_MAX_S) || cc < 0 || cc > 15 || id < 0 || id > 16776415 ||
        listen != (int)listen || listen < 0 || listen > 65535 || pre != (int)pre || pre < 0 ||
        pre > RDOF_IPGW_MAX_PREAMBLES) {
        fail(bl, c, "bad_request", "seconds 1 to %.0f, cc 0 to 15, id a DMR id, listen a port (0: any), preambles 0 to %d",
             IG_MAX_S, RDOF_IPGW_MAX_PREAMBLES);
        return;
    }
    rdof_ipgw_config_t cfg;
    rdof_ipgw_config_default(&cfg);
    if (routed) { /* the hosts let in: a list of networks, or the board's subnet */
        const int hs = jget(bl, root, "hosts");
        const rdof_jnode_t *ha = hs >= 0 ? rdof_jnode(&bl->doc, hs) : NULL;
        if (ha && ha->type != RDOF_JNULL) {
            bool ok = ha->type == RDOF_JARR && ha->count >= 1 && ha->count <= RDOF_IPGW_MAX_NETS;
            for (int i = 0; ok && i < ha->count; i++) {
                const rdof_jnode_t *e = rdof_jnode(&bl->doc, rdof_jat(&bl->doc, hs, i));
                rdof_ipgw_net_t *h = &cfg.hosts[cfg.nhosts];
                ok = e->type == RDOF_JSTR && rdof_ipgw_parse_cidr(e->str, h) && !rdof_ipgw_reserved(&cfg, h->net) &&
                     (cfg.radio_net.net & h->mask) != h->net;
                cfg.nhosts += ok;
            }
            if (!ok) {
                fail(bl, c, "bad_request", "hosts: 1 to %d networks \"a.b.c.d/n\", not radio_net's",
                     RDOF_IPGW_MAX_NETS);
                return;
            }
        }
    }
    uint32_t to_ip = 0;
    int to_port = 0;
    const char *to = jstrv(bl, root, "to");
    if (routed) {
        /* no to: the hosts send to radio_net themselves */
    } else if (to && to[0]) {
        char host[40];
        snprintf(host, sizeof host, "%s", to);
        char *colon = strrchr(host, ':');
        if (colon) {
            *colon = 0;
            to_port = atoi(colon + 1);
        }
        if (!rdof_ipgw_parse_ip(host, &to_ip) || !to_ip || to_ip >= 0xE0000000u || (colon && (to_port < 1 || to_port > 65535))) {
            fail(bl, c, "bad_request", "to: an IPv4 address, :port optional");
            return;
        }
    } else {
        to_ip = bl->udp.peer ? bl->udp.peer(bl->udp.ctx, ci) : 0;
        if (!to_ip) {
            fail(bl, c, "bad_request", "to: this connection's address isn't known: give one");
            return;
        }
    }
    /* a frequency where no channel decodes DMR (or past the transmitter's reach): a tune there, held while armed */
    if (reach_tune(bl, c, root, mhz, true, true, now))
        return;
    const int k = freq_index(bl, mhz);
    if (k < 0 || bl->f[k].ch < 0 || !(bl->f[k].caps & RDOF_BL_CAP_DMR)) {
        fail(bl, c, "refused", "no receive channel on %.4f MHz", mhz);
        return;
    }
    struct ig *I = RDOF_BL_CALLOC(1, sizeof *I);
    if (!I) {
        fail(bl, c, "unavailable", "no memory for the gateway");
        return;
    }
    char why[96] = "";
    const int port = routed ? 0 : bl->udp.open(bl->udp.ctx, (int)listen);
    if (routed ? !bl->route.open(bl->route.ctx, cfg.radio_net.net, cfg.radio_net.mask, why, sizeof why) : port <= 0) {
        free(I);
        if (routed)
            fail(bl, c, "busy", "radio_net isn't free: %s", why);
        else
            fail(bl, c, "busy", "no UDP socket on port %d", (int)listen);
        return;
    }
    cfg.on = true;
    cfg.id = (uint32_t)id;
    cfg.preambles = (int)pre;
    cfg.routed = routed;
    cfg.nroutes = !routed;
    rdof_ipgw_route_t *r = &cfg.routes[0];
    snprintf(r->name, sizeof r->name, "bench");
    r->all = true;
    r->payload = RDOF_IPGW_PAYLOAD_IP;
    r->ip = to_ip;
    snprintf(r->host, sizeof r->host, "%u.%u.%u.%u", (unsigned)(to_ip >> 24), (unsigned)(to_ip >> 16 & 255),
             (unsigned)(to_ip >> 8 & 255), (unsigned)(to_ip & 255));
    r->port = to_port;
    r->listen = port;
    r->listen_learn = !to_port;
    rdof_ipgw_init(&I->g, &cfg);
    I->g.send_dmr = ig_send_dmr;
    I->g.send_listen = ig_send_listen;
    I->g.send_routed = ig_send_routed;
    I->g.ctx = bl;
    I->routed = routed;
    if (routed) {
        size_t hk = 0;
        I->hosts[0] = 0;
        for (int i = 0; i < cfg.nhosts && hk + 20 < sizeof I->hosts; i++) {
            const rdof_ipgw_net_t *h = &cfg.hosts[i];
            hk += (size_t)snprintf(I->hosts + hk, sizeof I->hosts - hk, "%s%u.%u.%u.%u/%d", i ? " " : "",
                                   (unsigned)(h->net >> 24), (unsigned)(h->net >> 16 & 255),
                                   (unsigned)(h->net >> 8 & 255), (unsigned)(h->net & 255),
                                   h->mask ? 32 - __builtin_ctz(h->mask) : 0);
        }
        if (!cfg.nhosts)
            snprintf(I->hosts, sizeof I->hosts, "the board's subnet");
        uint32_t ln = 0, lm = 0;
        if (bl->route.lan && bl->route.lan(bl->route.ctx, &ln, &lm))
            I->g.lan = (rdof_ipgw_net_t){ln & lm, lm}, I->g.lan_ip = ln;
    }
    I->g.home = (rdof_ipgw_where_t){.source = -1, .slot = 2, .freq = (uint32_t)lround(mhz * 1e6), .cc = cc};
    I->sess = c->sess;
    snprintf(I->sess_id, sizeof I->sess_id, "%s", bl->s[c->sess].id);
    I->mhz = mhz;
    I->freq_hz = (uint32_t)lround(mhz * 1e6);
    I->cc = cc;
    I->ch = bl->f[k].ch;
    I->power = (rdof_bench_power_t){.dbm = jnum(bl, root, "power_dbm", NAN), .level = (int)jnum(bl, root, "power", 0),
                                    .dev_scale = 1.0};
    I->until = now + seconds;
    I->now = now;
    I->port = port;
    if (bl->tn[0].conn == ci) { /* its tune outlasts the request */
        bl->tn[0].conn = -1;
        bl->tn[0].ms_until = I->until;
        I->tuned = true;
    }
    bl->ig = I;
    bl->n_bursts++;
    char out[240];
    if (routed)
        snprintf(out, sizeof out, "\"armed\":true,\"mode\":\"routed\",\"radio_net\":\"%u.%u.%u.%u/%d\",\"hosts\":\"%s\","
                                  "\"id\":%u,\"freq\":%.6f,\"cc\":%d,\"seconds\":%.1f",
                 (unsigned)(cfg.radio_net.net >> 24), (unsigned)(cfg.radio_net.net >> 16 & 255),
                 (unsigned)(cfg.radio_net.net >> 8 & 255), (unsigned)(cfg.radio_net.net & 255),
                 32 - __builtin_ctz(cfg.radio_net.mask), I->hosts, (unsigned)cfg.id, mhz, cc, seconds);
    else
    snprintf(out, sizeof out, "\"armed\":true,\"listen\":%d,\"id\":%u,\"freq\":%.6f,\"cc\":%d,\"to\":\"%s%s%.0d\",\"seconds\":%.1f",
             port, (unsigned)cfg.id, mhz, cc, r->host, to_port ? ":" : "", to_port, seconds);
    emit(bl, c, "{\"ipgw\":{%s}}", out);
}

/* The IP gateway: arm (a listen port, a transmit frequency of the bench), disarm, status. */
static void op_ipgw(rdof_bl_t *bl, conn_t *c, int ci, int root, double now)
{
    if (!req_session(bl, c, root, false))
        return;
    const char *action = jstrv(bl, root, "action");
    if (!action)
        action = "status";
    if (!strcmp(action, "arm")) {
        ig_arm(bl, c, ci, root, now);
        return;
    }
    if (strcmp(action, "disarm") && strcmp(action, "status")) {
        fail(bl, c, "bad_request", "action is arm, disarm or status");
        return;
    }
    if (bl->ig)
        bl->ig->now = now;
    if (!strcmp(action, "disarm") && bl->ig && c->sess != bl->ig->sess) {
        fail(bl, c, "refused", "session %s armed it", bl->ig->sess_id);
        return;
    }
    char *out = bl->ms_out;
    const bool disarm = !strcmp(action, "disarm");
    ig_json(bl, out, sizeof bl->ms_out, !disarm);
    if (disarm)
        ig_disarm(bl, "disarm", now);
    emit(bl, c, "{\"ipgw\":{%s}}", out);
}

/* Bursts heard on its frequency go in; its packets go out, one key-up each, when the modem is free. */
static void tick_ipgw(rdof_bl_t *bl, double now)
{
    struct ig *I = bl->ig;
    if (!I)
        return;
    I->now = now;
    if (now >= I->until || (I->sess >= 0 && !bl->s[I->sess].used)) {
        ig_disarm(bl, now >= I->until ? "seconds" : "session", now);
        return;
    }
    if (I->routed) {
        size_t n;
        while ((n = bl->route.recv(bl->route.ctx, I->lan_buf, sizeof I->lan_buf)) > 0)
            rdof_ipgw_from_lan(&I->g, I->lan_buf, n, now);
    }
    if (now >= I->next_tick) {
        uint32_t ln = 0, lm = 0;
        if (I->routed && bl->route.lan && bl->route.lan(bl->route.ctx, &ln, &lm))
            I->g.lan = (rdof_ipgw_net_t){ln & lm, lm}, I->g.lan_ip = ln;
        rdof_ipgw_tick(&I->g, now);
        I->next_tick = now + 0.25;
    }
    char why[160] = "";
    if (I->state == 0) {
        while (I->qn && now - I->q_at[I->qh] > IG_WAIT_S) {
            ig_drop_head(I);
            I->tx_waited++;
            I->g.n.tx_busy++;
        }
        if (!I->qn || bl->tx_conn >= 0 || (bl->holder >= 0 && bl->holder != I->sess) || modem_next(bl) >= 0)
            return; /* another job has the modem: the packet waits, IG_WAIT_S at most */
        set_tx_port(bl, NULL);
        if (!bl->p.tx_open(bl->p.ctx, I->freq_hz, I->cc, I->power, true, why, sizeof why)) {
            ig_why(I, why);
            ig_drop_head(I);
            I->tx_failed++;
            I->g.n.no_tx++;
            return;
        }
        I->state = 1;
        I->next = 0;
        I->key_at = now;
    }
    const rdof_ipgw_dmr_t *p = &I->q[I->qh];
    if (I->state == 1) {
        int space = bl->p.tx_space(bl->p.ctx, why, sizeof why);
        if (space < 0 || now - I->key_at > IG_KEY_MAX_S) {
            ig_why(I, space < 0 ? why : "the transmitter took no bursts");
            bl->p.tx_close(bl->p.ctx);
            ig_drop_head(I);
            I->tx_failed++;
            I->g.n.no_tx++;
            I->state = 0;
            return;
        }
        while (space-- > 0 && I->next < p->nbursts) {
            bl->p.tx_push(bl->p.ctx, p->control[I->next], p->bursts[I->next]);
            I->next++;
        }
        if (I->next >= p->nbursts) {
            bl->p.tx_unkey(bl->p.ctx);
            I->state = 2;
        }
    }
    if (I->state == 2 && (bl->p.tx_idle(bl->p.ctx) || now - I->key_at > IG_KEY_MAX_S)) {
        bl->p.tx_close(bl->p.ctx);
        ig_drop_head(I);
        I->keyups++;
        I->state = 0;
    }
}

/* A burst heard: a data burst on its frequency goes in. */
static void ig_heard(rdof_bl_t *bl, const rdof_bl_burst_t *b, double now)
{
    struct ig *I = bl->ig;
    if (!I || b->ch != I->ch || (b->dt != RDOF_DT_DATA_HEADER && b->dt != RDOF_DT_RATE_12 &&
                                 b->dt != RDOF_DT_RATE_34 && b->dt != RDOF_DT_RATE_1))
        return;
    I->now = now;
    const rdof_ipgw_where_t w = {.source = b->ch, .slot = b->slot, .freq = I->freq_hz,
                                 .cc = b->cc >= 0 && b->cc <= 15 ? b->cc : I->cc};
    rdof_ipgw_burst(&I->g, &w, b->dt, b->raw, now);
}

#else

static bool ig_keyed(const rdof_bl_t *bl) { return false; }
static void tick_ipgw(rdof_bl_t *bl, double now) {}
static void ig_heard(rdof_bl_t *bl, const rdof_bl_burst_t *b, double now) {}

static void op_ipgw(rdof_bl_t *bl, conn_t *c, int ci, int root, double now)
{
    fail(bl, c, "unsupported", "this build has no IP gateway");
}

#endif

void rdof_bl_set_udp(rdof_bl_t *bl, const rdof_bl_udp_t *u)
{
    lock(bl);
    bl->udp = *u;
    unlock(bl);
}

void rdof_bl_set_route(rdof_bl_t *bl, const rdof_bl_route_t *r)
{
    lock(bl);
    bl->route = r ? *r : (rdof_bl_route_t){0};
    unlock(bl);
}

void rdof_bl_udp_input(rdof_bl_t *bl, uint32_t ip, uint16_t port, const uint8_t *data, size_t len, double now)
{
    lock(bl);
#if RDOF_FEATURE_DATA_BLOCKS
    if (bl->ig) {
        bl->ig->now = now;
        rdof_ipgw_from_listen(&bl->ig->g, 0, ip, port, data, len, now);
    }
#endif
    unlock(bl);
}


static void tell_queued(rdof_bl_t *bl, conn_t *c, double now, const char *kind, int blocker, int ahead)
{
    char blk[200] = "";
    if (blocker >= 0) {
        char ql[64];
        jstr(bl->s[blocker].label, ql, sizeof ql);
        snprintf(blk, sizeof blk, "{\"session\":\"%s\",\"label\":%s,\"kind\":\"%s\",\"since_s\":%.1f,"
                                  "\"remaining_s\":%.1f}",
                 bl->s[blocker].id, ql, kind, now - bl->s[blocker].since, expect_left(bl, now));
    }
    const double eta = expect_left(bl, now);
    emit(bl, c, "{\"state\":\"queued\",\"kind\":\"%s\",\"eta_s\":%.1f,\"worst_s\":%.1f,\"ahead\":%d,\"blockers\":[%s]}",
         kind, eta, c->wait_max, ahead, blk);
    c->queued_told = true;
}

static void granted(rdof_bl_t *bl, conn_t *c, double now, const char *kind)
{
    if (c->queued_told)
        emit(bl, c, "{\"state\":\"granted\",\"kind\":\"%s\",\"waited_s\":%.1f,\"extended\":%d}", kind,
             now - c->wait_since, c->wait_grew);
    c->wait = W_NONE;
}

/* A request of a session waits on someone else: the session's running captures, bursts and armed triggers grow by
 * the wait. A test that starts a capture and then transmits still gets its transmission when its job queued behind
 * another session. Waiting on the session's own job doesn't count: it knows how long that takes. */
static void grow_session_rx(rdof_bl_t *bl, conn_t *c, double now)
{
    const double dt = now - c->wait_last;
    c->wait_last = now;
    if (c->sess < 0 || dt <= 0 || (bl->tx_conn >= 0 && bl->c[bl->tx_conn].sess == c->sess))
        return;
    rdof_bl_window_t w;
    get_window(bl, &w);
    const uint64_t n = w.fs > 0 ? (uint64_t)(dt * w.fs) : 0;
    int k = 0;
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        conn_t *o = &bl->c[i];
        if (o == c || o->state != C_ACTIVE || o->sess != c->sess || o->wait != W_NONE)
            continue;
        if (o->op == OP_CAPTURE) {
            o->sc_end += n;
            k++;
        } else if ((o->op == OP_BURSTS || o->op == OP_LISTEN) && o->until > 0) {
            o->until += dt;
            k++;
        } else if (o->op == OP_TRIGGER && o->trig) {
            trig_t *t = o->trig;
            if (!t->fired)
                t->timeout += dt, k++;
            else if (t->capture && t->end_sc != UINT64_MAX)
                t->end_sc += n, k++;
        } else if (o->op == OP_RX && o->srx) {
            o->srx->seconds += dt;
            if (o->srx->end_sc)
                o->srx->end_sc += n;
            k++;
        }
    }
    if (k > c->wait_grew)
        c->wait_grew = k;
}

static void tick_waits(rdof_bl_t *bl, double now)
{
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        conn_t *c = &bl->c[i];
        if (c->state != C_ACTIVE || c->wait == W_NONE)
            continue;
        if (c->sess >= 0 && !bl->s[c->sess].used) {
            fail(bl, c, "refused", "the session ended");
            continue;
        }
        grow_session_rx(bl, c, now);
        if (c->wait == W_FREQ) {
            int blocker = -1;
            for (int f = 0; f < c->nfreqs && blocker < 0; f++) {
                const int s = claimed_by(bl, c->freqs[f], cport(c));
                if (s >= 0 && s != c->sess)
                    blocker = s;
            }
            if (blocker < 0) {
                session_t *s = &bl->s[c->sess];
                for (int f = 0; f < c->nfreqs; f++)
                    if (claimed_by(bl, c->freqs[f], cport(c)) != c->sess && s->nclaims < RDOF_BL_CLAIMS)
                        s->cports[s->nclaims] = cport(c), s->claims[s->nclaims++] = c->freqs[f];
                granted(bl, c, now, "channel");
                char list[256], win[480];
                size_t k = 0;
                for (int f = 0; f < c->nfreqs && k < sizeof list; f++)
                    k += (size_t)snprintf(list + k, sizeof list - k, "%s%.6f", f ? "," : "", c->freqs[f]);
                if (!c->nfreqs)
                    list[0] = 0;
                put_window_on(bl, cport(c), win, sizeof win);
                emit(bl, c, "{\"claimed\":[%s],\"rx_port\":%d,\"window\":%s}", list, cport(c), win);
                c->state = C_DONE;
            } else if (!c->queued_told) {
                tell_queued(bl, c, now, "channel", blocker, 0);
            }
        } else if (c->wait == W_MODEM) {
            const bool mine = bl->holder >= 0 && bl->holder == c->sess;
            int blocker = -1;
            for (int f = 0; f < c->nfreqs && blocker < 0; f++) {
                const int s = claimed_by(bl, c->freqs[f], 0); /* a transmission: both ports hear it */
                if (s >= 0 && s != c->sess)
                    blocker = s;
            }
            if (((bl->holder < 0 && modem_next(bl) == i) || mine) && bl->tx_conn < 0 && !ig_keyed(bl) && blocker < 0) {
                granted(bl, c, now, "modem");
                if (c->op == OP_RUN)
                    run_granted(bl, c, i, now);
                if (c->op == OP_TX)
                    stx_granted(bl, c, i, now);
                if (c->op == OP_HOLD) {
                    session_t *s = &bl->s[c->sess];
                    s->hold = (int)(++bl->next_seq);
                    s->hold_since = now;
                    s->hold_expect = c->expect_s;
                    bl->holder = c->sess;
                    emit(bl, c, "{\"held\":%d}", s->hold);
                    c->state = C_DONE;
                }
            } else if (!c->queued_told) {
                int ahead = 0;
                for (int j = 0; j < RDOF_BL_CONNS; j++)
                    if (bl->c[j].state == C_ACTIVE && bl->c[j].wait == W_MODEM && bl->c[j].seq < c->seq)
                        ahead++;
                tell_queued(bl, c, now, "modem", bl->holder, ahead);
            }
        }
        if (c->state == C_ACTIVE && c->wait != W_NONE && now - c->wait_since > c->wait_max)
            fail(bl, c, "timeout", "waited %.0f s for the %s", now - c->wait_since,
                 c->wait == W_MODEM ? "modem" : "channel");
    }
}

static const char *kind_name(int dt, int n, char tmp[16])
{
    static const char *const names[] = {"PI_HDR", "VLC_HDR", "TERM_LC", "CSBK", "MBC_HDR", "MBC_CONT",
                                        "DATA_HDR", "R1/2", "R3/4", "IDLE", "R1", "USBD"};
    if (dt == RDOF_BL_VOICE_SYNC || dt == RDOF_BL_VOICE) {
        snprintf(tmp, 16, "VOICE_%c", 'A' + (n >= 0 && n < 6 ? n : 0));
        return tmp;
    }
    if (dt >= 0 && dt < 12)
        return names[dt];
    snprintf(tmp, 16, "dt%d", dt);
    return tmp;
}

/* 0-7 BS/MS/TS1/TS2 voice/data, 8 EMB */
static int sync_index(int family, int dt)
{
    if (dt == RDOF_BL_VOICE)
        return 8;
    if (family < 0 || family > 3)
        return -1;
    return family * 2 + (dt == RDOF_BL_VOICE_SYNC ? 0 : 1);
}

static const char *const SYNC_NAMES[9] = {"BS_VOICE", "BS_DATA", "MS_VOICE", "MS_DATA", "TS1_VOICE",
                                          "TS1_DATA", "TS2_VOICE", "TS2_DATA", "EMB"};


/* ── a bursts stream's envelope (section 14.2's "envelope") ──────────────────── */

#define RAW_SAMPLES (RDOF_BL_IQ_CHUNK / 2) /* samples a frame: int16 I, Q in iq's 2 * RDOF_BL_IQ_CHUNK bytes */
#define ENV_PEND 16    /* segments waiting for their bursts */
#define ENV_BURSTS 96  /* bursts kept to tie to them (about 3 s of a repeater's two slots) */
#define ENV_LIST 16    /* overlaps and unexplained spans listed in the summary (all counted) */
#define RAMP_PEND 24
#define RAMP_REC_TRACE 7168 /* a ramp record with "trace": env_rec's 2600 and two traces of RDOF_BRAMP_TRACE_MAX points */
#define RAMP_FIRST_S 0.09 /* a burst this long after the last starts a transmission */
#define ENV_WAIT_S 0.5 /* a segment waits this long for a late burst, unless a burst past it came */

struct envx {
    struct { rdof_benv_seg_t s; double at; } pend[ENV_PEND];
    int np;
    struct { double sc, t; } b[ENV_BURSTS]; /* the bursts' sync centers, wideband samples */
    int bh, bn;
    double last_sc;                         /* the newest burst's, -1 none */
    double fs, sc_start, t0, bw;            /* the stream's start: its wideband sample, UTC */
    long segs, steps, overlaps, unexpl_n, dropped;
    double ov_ms[ENV_LIST];
    float unexpl[ENV_LIST][2];
    double unexpl_total_ms;
    double prev_sc;
    bool have_prev;
    struct rampx *ramp;                     /* "ramp": the bursts waiting for what follows them */
    float *ry;                              /* a raw stream's: a chunk's 48 kS/s outputs, for its decoder */
    rdof_bl_burst_t rb[16];                 /* and the bursts it found in them */
};

/* A burst waiting to be measured: its record comes once what follows it is in (the envelope lags the bursts). */
struct rampx {
    struct {
        double sc, t;
        int slot;
        bool first;
        char kind[16];
        uint8_t raw[33];
    } p[RAMP_PEND];
    int n;
    double prev_sc;
    bool have_prev, chan;
    long measured, lost, dropped;
    char *rec;  /* "trace": a record with its two traces is longer than the engine's own buffer */
    float *tr;  /* and a trace's points */
};

static void envx_free(struct envx *x)
{
    if (x) {
        if (x->ramp)
            free(x->ramp->rec), free(x->ramp->tr);
        free(x->ramp), free(x->ry);
    }
    free(x);
}

static double env_ms(const struct envx *x, double sc) { return (sc - x->sc_start) / x->fs * 1000; }

static void put_num(char *out, size_t cap, double v, int prec)
{
    if (isfinite(v))
        snprintf(out, cap, "%.*f", prec, v);
    else
        snprintf(out, cap, "null");
}

/* raw: on a raw capture's samples (w its rate and tuning), from its first on, once they're in */
static bool env_open(rdof_bl_t *bl, conn_t *c, int root, const rdof_bl_window_t *w, double now, bool raw)
{
    const bool wide = has_wide(bl);
    const bool chan = !raw && !wide && bl->p.ch_open;
    if (!raw && !wide && !chan) {
        fail(bl, c, "unsupported", "envelope: this bench keeps no I/Q");
        return false;
    }
    if (!w->running || w->fs <= 0) {
        fail(bl, c, "unavailable", "the receiver isn't running");
        return false;
    }
    int d = (int)lround(w->fs / 48000.0);
    if (d < 1)
        d = 1;
    const double rate = w->fs / d;
    const double bw = jnum(bl, root, "env_bw", 12500), floor_s = jnum(bl, root, "floor_s", 1),
                 floor_db = jnum(bl, root, "floor_db", NAN), on_db = jnum(bl, root, "on_db", 10),
                 off_db = jnum(bl, root, "off_db", on_db - 3), step_db = jnum(bl, root, "step_db", 3);
    if (!(bw > 0 && bw <= 0.9 * rate) || !(floor_s > 0 && floor_s <= 10) || !(on_db > 0 && on_db <= 60) ||
        !(off_db > 0 && off_db <= on_db) || !(step_db > 0 && step_db <= 40)) {
        fail(bl, c, "bad_request", "env_bw 0-%.0f Hz, floor_s 0-10, on_db 0-60, off_db 0-on_db, step_db 0-40",
             0.9 * rate);
        return false;
    }
    const bool want_ramp = jbool(bl, root, "ramp");
    /* a floor the tool gives is used as given; a measured one follows a close carrier (bench-api.md) */
    const rdof_benv_opts_t o = {on_db, off_db, on_db - 4 > 1 ? on_db - 4 : 1, step_db, isfinite(floor_db) ? 0 : 30};
    trig_t *t = RDOF_BL_CALLOC(1, sizeof *t);
    struct envx *x = RDOF_BL_CALLOC(1, sizeof *x);
    if (t) {
        t->d = d;
        t->cs.h = -1;
        t->port = cport(c);
        t->slack_min = -1;
        t->ntaps = chan ? 1 : 8 * d + 1;
        t->taps = RDOF_BL_MALLOC_FAST(sizeof(float) * (size_t)t->ntaps); /* read every output */
        t->dl = RDOF_BL_MALLOC_FAST(sizeof(float) * 4 * (size_t)t->ntaps);
        t->env = rdof_benv_new(rate, d, &o);
        if (want_ramp)
            t->ramp = rdof_bramp_new(rate, d);
    }
    if (raw)
        x->ry = RDOF_BL_MALLOC(sizeof(float) * 2 * (size_t)(RAW_SAMPLES / d + 2));
    if (!t || !x || !t->taps || !t->dl || !t->env || (want_ramp && !t->ramp) || (raw && !x->ry)) {
        if (x)
            free(x->ry);
        trig_free(t);
        free(x);
        fail(bl, c, "unavailable", "no memory for an envelope");
        return false;
    }
    const double hz = c->freq_hz;
    t->corr_hz = rdof_bl_seen_hz(w, hz) - (hz - w->center_hz);
    if (chan && !chsrc_open(bl, &t->cs, cport(c), hz, rdof_bl_seen_hz(w, hz), w->fs, floor_s + 1, bw)) {
        trig_end(bl, t);
        free(x);
        no_channel(bl, c, root, hz / 1e6, NULL, now);
        return false;
    }
    trig_lowpass(t, bw, w->fs);
    t->step = -2 * M_PI * (hz - w->center_hz + t->corr_hz) / w->fs;
    t->rate = rate, t->bw = chan && t->cs.bw < bw ? t->cs.bw : bw, t->floor_s = floor_s, t->started = now;
    t->fired = true, t->out_sc0 = 0, t->end_sc = UINT64_MAX; /* runs until the stream ends */
    t->bsize = (int)lround(rate / 1000);
    if (t->bsize < 1)
        t->bsize = 1;
    if (isfinite(floor_db)) {
        t->floor_db = floor_db, t->have_floor = 2;
        rdof_benv_floor(t->env, floor_db);
    }
    if (want_ramp) {
        x->ramp = RDOF_BL_MALLOC(sizeof *x->ramp);
        if (!x->ramp) {
            trig_end(bl, t);
            envx_free(x);
            fail(bl, c, "unavailable", "no memory for an envelope");
            return false;
        }
        memset(x->ramp, 0, sizeof *x->ramp);
        x->ramp->chan = chan;
        if (jbool(bl, root, "trace")) { /* each record some 6 KB: its own buffers, and a capture's output buffer */
            x->ramp->rec = RDOF_BL_MALLOC(RAMP_REC_TRACE);
            x->ramp->tr = RDOF_BL_MALLOC(sizeof(float) * RDOF_BRAMP_TRACE_MAX);
            if (!x->ramp->rec || !x->ramp->tr || !big_out(c, 0)) {
                trig_end(bl, t);
                envx_free(x);
                fail(bl, c, "unavailable", "no memory for the traces");
                return false;
            }
        }
    }
    if (raw) { /* its first output centered on its first sample (zeros before it); the floor from its first floor_s */
        trig_restart(t, 0);
        x->fs = w->fs, x->sc_start = 0, x->bw = t->bw, x->last_sc = -1, x->t0 = NAN;
        c->trig = t, c->ex = x;
        c->gain = w->gain_db;
        bl->n_iq++;
        return true;
    }
    uint64_t oldest = 0, next = 0;
    trig_span(bl, t, &oldest, &next);
    uint64_t back = t->have_floor ? 0 : (uint64_t)(floor_s * w->fs) + (uint64_t)t->ntaps;
    if (back > next - oldest)
        back = next - oldest;
    trig_restart(t, next - back + (uint64_t)t->ntaps / 2);
    x->fs = w->fs, x->sc_start = (double)next, x->bw = t->bw, x->last_sc = -1;
    x->t0 = bl->p.sc_utc ? bl->p.sc_utc(bl->p.ctx, next) : (bl->p.utc ? bl->p.utc(bl->p.ctx) : now);
    c->trig = t, c->ex = x;
    c->gain = w->gain_db;
    bl->n_iq++;
    if (bl->p.iq_warm)
        bl->p.iq_warm(bl->p.ctx);
    return true;
}

/* A burst sent: kept to tie to its segment, and an overlap when it starts under a burst's length after the last */
static void env_burst(struct envx *x, double sc, double t)
{
    if (x->have_prev && sc - x->prev_sc < 0.0275 * x->fs) {
        if (x->overlaps < ENV_LIST)
            x->ov_ms[x->overlaps] = env_ms(x, sc);
        x->overlaps++;
    }
    x->prev_sc = sc, x->have_prev = true;
    x->b[(x->bh + x->bn) % ENV_BURSTS].sc = sc;
    x->b[(x->bh + x->bn) % ENV_BURSTS].t = t;
    if (x->bn < ENV_BURSTS)
        x->bn++;
    else
        x->bh = (x->bh + 1) % ENV_BURSTS;
    if (sc > x->last_sc)
        x->last_sc = sc;
}

static void env_seg_out(rdof_bl_t *bl, conn_t *c, const rdof_benv_seg_t *s)
{
    struct envx *x = c->ex;
    const double half = 0.01375 * x->fs; /* a burst's 27.5 ms about its sync's center */
    const double up = s->up_sc, down = s->down_sc;
    char *o = bl->env_rec, *scs = bl->env_scs, *ts = bl->env_ts, *steps = bl->env_steps; /* under the lock */
    const size_t cap = sizeof bl->env_rec;
    scs[0] = ts[0] = steps[0] = 0;
    size_t ks = 0, kt = 0;
    int nb = 0;
    double covered = 0, cov_end = up;
    for (int i = 0; i < x->bn; i++) {
        const double b = x->b[(x->bh + i) % ENV_BURSTS].sc, bt = x->b[(x->bh + i) % ENV_BURSTS].t;
        if (b < up || (isfinite(down) && b > down))
            continue;
        if (ks < sizeof bl->env_scs - 24)
            ks += (size_t)snprintf(scs + ks, sizeof bl->env_scs - ks, "%s%.0f", nb ? "," : "", b);
        if (kt < sizeof bl->env_ts - 24)
            kt += (size_t)snprintf(ts + kt, sizeof bl->env_ts - kt, "%s%.6f", nb ? "," : "", bt);
        nb++;
        if (isfinite(down)) { /* the bursts' spans inside it, in order */
            double a = b - half > cov_end ? b - half : cov_end, e = b + half < down ? b + half : down;
            if (e > a)
                covered += e - a, cov_end = e;
        }
    }
    char on[24], dn[24], tdn[24], ru[24], rd[24], lv[24], ed[24], pk[24], mn[24], un[24];
    const double on_ms = isfinite(down) ? (down - up) / x->fs * 1000 : NAN;
    const double unexpl = isfinite(down) ? on_ms - covered / x->fs * 1000 : NAN;
    put_num(on, sizeof on, on_ms, 3);
    put_num(dn, sizeof dn, isfinite(down) ? env_ms(x, down) : NAN, 3);
    put_num(tdn, sizeof tdn, isfinite(down) ? x->t0 + env_ms(x, down) / 1000 : NAN, 6);
    put_num(ru, sizeof ru, s->ramp_up_ms, 2);
    put_num(rd, sizeof rd, s->ramp_down_ms, 2);
    put_num(lv, sizeof lv, s->level_dbfs, 1);
    put_num(ed, sizeof ed, isfinite(down) ? s->end_dbfs : NAN, 1);
    put_num(pk, sizeof pk, s->peak_dbfs, 1);
    put_num(mn, sizeof mn, s->min_dbfs, 1);
    put_num(un, sizeof un, unexpl, 1);
    size_t kp = 0;
    for (int i = 0; i < s->steps && i < RDOF_BENV_STEPS && kp < sizeof bl->env_steps - 32; i++)
        kp += (size_t)snprintf(steps + kp, sizeof bl->env_steps - kp, "%s[%.2f,%.1f]", i ? "," : "",
                               env_ms(x, s->step[i].sc), s->step[i].db);
    snprintf(o, cap,
             "{\"segment\":{\"t\":%.6f,\"up_ms\":%.3f,\"down_ms\":%s,\"t_down\":%s,\"on_ms\":%s,\"ramp_up_ms\":%s,"
             "\"ramp_down_ms\":%s,\"level_dbfs\":%s,\"end_dbfs\":%s,\"peak_dbfs\":%s,\"min_dbfs\":%s,"
             "\"clip_pct\":%.3f,\"power_steps\":%d,\"steps\":[%s],\"bursts\":%d,\"burst_sc\":[%s],\"burst_t\":[%s],"
             "\"unexplained_ms\":%s,\"up_sc\":%.0f,\"open_start\":%s,\"open_end\":%s,\"gap\":%s}}",
             x->t0 + env_ms(x, up) / 1000, env_ms(x, up), dn, tdn, on, ru, rd, lv, ed, pk, mn,
             s->inputs ? 100.0 * (double)s->clipped / (double)s->inputs : 0.0, s->steps, steps, nb, scs, ts, un, up,
             s->open_start ? "true" : "false", s->open_end ? "true" : "false", s->gap ? "true" : "false");
    if (!emit(bl, c, "%s", o))
        x->dropped++;
    x->segs++;
    x->steps += s->steps;
    if (isfinite(unexpl) && unexpl > 5) { /* the analyzer's: carrier over 5 ms with no decoded burst */
        if (x->unexpl_n < ENV_LIST)
            x->unexpl[x->unexpl_n][0] = (float)env_ms(x, up), x->unexpl[x->unexpl_n][1] = (float)unexpl;
        x->unexpl_n++;
        x->unexpl_total_ms += unexpl;
    }
}

static size_t ramp_add(char *o, size_t cap, size_t k, const char *name, double v, int prec)
{
    char n[24];
    put_num(n, sizeof n, v, prec);
    return k + (size_t)snprintf(o + k, cap - k, ",\"%s\":%s", name, n);
}

static size_t ramp_list(char *o, size_t cap, size_t k, const char *name, const float *v, int count)
{
    k += (size_t)snprintf(o + k, cap - k, ",\"%s\":[", name);
    for (int i = 0; i < count; i++) {
        char n[24];
        put_num(n, sizeof n, v[i], 1);
        k += (size_t)snprintf(o + k, cap - k, "%s%s", i ? "," : "", n);
    }
    return k + (size_t)snprintf(o + k, cap - k, "]");
}

/* "trace" or "tail": the envelope about the burst's start or end, null where there is none */
static size_t ramp_trace(char *o, size_t cap, size_t k, const char *name, const rdof_bramp_t *r, bool tail, float *v)
{
    double t0 = 0, dt = 0;
    const int n = rdof_bramp_trace(r, tail, v, RDOF_BRAMP_TRACE_MAX, &t0, &dt);
    if (n <= 0)
        return k + (size_t)snprintf(o + k, cap - k, ",\"%s\":null", name);
    k += (size_t)snprintf(o + k, cap - k, ",\"%s\":{\"t0_ms\":%.4f,\"dt_ms\":%.6f,\"db\":[", name, t0, dt);
    for (int i = 0; i < n; i++)
        k += (size_t)snprintf(o + k, cap - k, "%s%.1f", i ? "," : "", (double)v[i]);
    return k + (size_t)snprintf(o + k, cap - k, "]}");
}

static void ramp_out(rdof_bl_t *bl, conn_t *c, int i, const rdof_bramp_res_t *r)
{
    static const char *const RISE[RDOF_BRAMP_RISES] = {"-40", "-30", "-20", "-10", "-6", "-3", "-1"};
    static const char *const FALL[RDOF_BRAMP_FALLS] = {"-3", "-10", "-30"};
    struct rampx *x = c->ex->ramp;
    char *o = x->rec ? x->rec : bl->env_rec; /* under the lock */
    const size_t cap = x->rec ? RAMP_REC_TRACE : sizeof bl->env_rec;
    size_t k = (size_t)snprintf(o, cap, "{\"ramp\":{\"t\":%.6f,\"sc\":%lld,\"slot\":%d,\"kind\":\"%s\",\"first\":%s",
                                x->p[i].t, (long long)llround(x->p[i].sc), x->p[i].slot, x->p[i].kind,
                                x->p[i].first ? "true" : "false");
    k = ramp_add(o, cap, k, "align_ms", r->align_ms, 3);
    k = ramp_add(o, cap, k, "settled_db", r->settled_db, 2);
    k = ramp_add(o, cap, k, "ripple_db", r->ripple_db, 2);
    k += (size_t)snprintf(o + k, cap - k, ",\"rise_ms\":{");
    for (int j = 0; j < RDOF_BRAMP_RISES; j++) {
        char n[24];
        put_num(n, sizeof n, r->rise_ms[j], 3);
        k += (size_t)snprintf(o + k, cap - k, "%s\"%s\":%s", j ? "," : "", RISE[j], n);
    }
    k += (size_t)snprintf(o + k, cap - k, "}");
    k = ramp_add(o, cap, k, "rise_30_3_ms", r->rise_30_3_ms, 3);
    k = ramp_add(o, cap, k, "overshoot_db", r->overshoot_db, 2);
    k = ramp_add(o, cap, k, "overshoot_t_ms", r->overshoot_t_ms, 2);
    k = ramp_add(o, cap, k, "settle_1db_ms", r->settle_1db_ms, 2);
    k = ramp_add(o, cap, k, "settle_0p5db_ms", r->settle_0p5db_ms, 2);
    k = ramp_add(o, cap, k, "sym1_db", r->sym1_db, 2);
    k = ramp_add(o, cap, k, "err5_mean_db", r->err5_mean_db, 2);
    k = ramp_add(o, cap, k, "err5_abs_db", r->err5_abs_db, 2);
    k = ramp_add(o, cap, k, "err12_mean_db", r->err12_mean_db, 2);
    k = ramp_add(o, cap, k, "err12_abs_db", r->err12_abs_db, 2);
    k += (size_t)snprintf(o + k, cap - k, ",\"fall_ms\":{");
    for (int j = 0; j < RDOF_BRAMP_FALLS; j++) {
        char n[24];
        put_num(n, sizeof n, r->fall_ms[j], 3);
        k += (size_t)snprintf(o + k, cap - k, "%s\"%s\":%s", j ? "," : "", FALL[j], n);
    }
    k += (size_t)snprintf(o + k, cap - k, "}");
    k = ramp_add(o, cap, k, "fall_3_30_ms", r->fall_3_30_ms, 3);
    k = ramp_list(o, cap, k, "pre_db", r->pre_db, RDOF_BRAMP_BINS);
    k = ramp_list(o, cap, k, "empty_slot_db", r->empty_db, RDOF_BRAMP_BINS);
    k = ramp_add(o, cap, k, "f_first1ms_hz", r->f_first1ms_hz, 0);
    k += (size_t)snprintf(o + k, cap - k, ",\"f_first1ms_unreliable\":%s", r->f_first1ms_unreliable ? "true" : "false");
    k = ramp_add(o, cap, k, "f_next2ms_hz", r->f_next2ms_hz, 0);
    k += (size_t)snprintf(o + k, cap - k, ",\"f_next2ms_unreliable\":%s", r->f_next2ms_unreliable ? "true" : "false");
    k = ramp_add(o, cap, k, "dev3_hz", r->dev3_hz, 0);
    if (x->chan) /* a channel from the FPGA: nothing counts the ADC's rails */
        k += (size_t)snprintf(o + k, cap - k, ",\"clipped\":null");
    else
        k += (size_t)snprintf(o + k, cap - k, ",\"clipped\":%ld", r->clipped);
    if (x->rec) { /* longer than emit's line: straight to the output */
        k = ramp_trace(o, cap, k, "trace", c->trig->ramp, false, x->tr);
        k = ramp_trace(o, cap, k, "tail", c->trig->ramp, true, x->tr);
        k += (size_t)snprintf(o + k, cap - k, "}}\n");
        if (k >= cap || !put_bytes(c, o, k))
            c->ex->dropped++;
        return;
    }
    snprintf(o + k, cap - k, "}}");
    if (!emit(bl, c, "%s", o))
        c->ex->dropped++;
}

/* A burst sent: waits for what follows it */
static void ramp_burst(struct rampx *x, double sc, double t, int slot, const char *kind, const uint8_t raw[33],
                       double fs)
{
    if (x->n == RAMP_PEND) { /* behind: the oldest isn't measured */
        memmove(&x->p[0], &x->p[1], sizeof x->p[0] * (RAMP_PEND - 1));
        x->n--;
        x->dropped++;
    }
    const int k = x->n++;
    x->p[k].sc = sc, x->p[k].t = t, x->p[k].slot = slot;
    x->p[k].first = !x->have_prev || sc - x->prev_sc > RAMP_FIRST_S * fs;
    snprintf(x->p[k].kind, sizeof x->p[k].kind, "%s", kind);
    memcpy(x->p[k].raw, raw, 33);
    x->prev_sc = sc, x->have_prev = true;
}

/* The bursts whose samples are all in; all: the stream has ended */
static void ramp_tick(rdof_bl_t *bl, conn_t *c, bool all)
{
    struct rampx *x = c->ex->ramp;
    trig_t *t = c->trig;
    if (!x || !t->ramp)
        return;
    double quiet = rdof_benv_noise_db(t->env);
    if (!isfinite(quiet) && t->have_floor)
        quiet = t->floor_db;
    int k = 0;
    for (; k < x->n; k++) {
        rdof_bramp_res_t r;
        const int rc = rdof_bramp_measure(t->ramp, x->p[k].sc, x->p[k].raw, quiet, all, &r);
        if (rc == RDOF_BRAMP_WAIT)
            break; /* in order */
        if (rc == RDOF_BRAMP_OK) {
            ramp_out(bl, c, k, &r);
            x->measured++;
        } else {
            x->lost++;
        }
    }
    if (k) {
        memmove(&x->p[0], &x->p[k], sizeof x->p[0] * (size_t)(x->n - k));
        x->n -= k;
    }
}

/* Segments out once their bursts are in: a burst past the segment came, ENV_WAIT_S went by, or the end (all) */
static void env_tick(rdof_bl_t *bl, conn_t *c, double now, bool all)
{
    struct envx *x = c->ex;
    if (!x || !c->trig)
        return;
    rdof_benv_seg_t s;
    while (rdof_benv_take(c->trig->env, &s)) {
        if (x->np == ENV_PEND) { /* behind: the oldest goes out as it is */
            env_seg_out(bl, c, &x->pend[0].s);
            memmove(&x->pend[0], &x->pend[1], sizeof x->pend[0] * (ENV_PEND - 1));
            x->np--;
        }
        x->pend[x->np].s = s, x->pend[x->np].at = now;
        x->np++;
    }
    int k = 0;
    while (k < x->np) {
        const rdof_benv_seg_t *p = &x->pend[k].s;
        const double end = isfinite(p->down_sc) ? p->down_sc : p->up_sc;
        if (!all && now - x->pend[k].at < ENV_WAIT_S && x->last_sc < end + 0.03 * x->fs)
            break; /* in order */
        env_seg_out(bl, c, p);
        k++;
    }
    if (k) {
        memmove(&x->pend[0], &x->pend[k], sizeof x->pend[0] * (size_t)(x->np - k));
        x->np -= k;
    }
    ramp_tick(bl, c, all);
}

/* The stream's end: the envelope taken to now and closed, its segments out; the summary's "envelope" */
static void env_done(rdof_bl_t *bl, conn_t *c, double now, char *out, size_t cap)
{
    struct envx *x = c->ex;
    trig_t *t = c->trig;
    out[0] = 0;
    if (!x || !t)
        return;
    rdof_benv_finish(t->env);
    env_tick(bl, c, now, true);
    const double noise = rdof_benv_noise_db(t->env);
    char nz[24], fl[24], used[24], dbm[24], ov[200] = "", un[400] = "", rp[120] = "";
    if (x->ramp) /* an edge in t->bw can't be placed finer than this */
        snprintf(rp, sizeof rp, ",\"ramp\":{\"measured\":%ld,\"lost\":%ld,\"dropped\":%ld,\"edge_res_us\":%.0f}", x->ramp->measured,
                 x->ramp->lost, x->ramp->dropped, fmax(1e6 / t->rate, 1e6 * 0.7 / (x->bw / 2)));
    put_num(nz, sizeof nz, noise, 1);
    put_num(fl, sizeof fl, t->have_floor ? t->floor_db : NAN, 1);
    put_num(used, sizeof used, rdof_benv_floor_used(t->env), 1);
    /* dBFS to dBm, rough: the floor taken as thermal noise in the channel with a 3 dB noise figure */
    put_num(dbm, sizeof dbm, isfinite(noise) ? -174 + 10 * log10(x->bw) + 3 - noise : NAN, 1);
    size_t k = 0;
    for (long i = 0; i < x->overlaps && i < ENV_LIST && k < sizeof ov - 24; i++)
        k += (size_t)snprintf(ov + k, sizeof ov - k, "%s%.2f", i ? "," : "", x->ov_ms[i]);
    k = 0;
    for (long i = 0; i < x->unexpl_n && i < ENV_LIST && k < sizeof un - 32; i++)
        k += (size_t)snprintf(un + k, sizeof un - k, "%s[%.1f,%.1f]", i ? "," : "", x->unexpl[i][0], x->unexpl[i][1]);
    snprintf(out, cap,
             ",\"envelope\":{\"t0\":%.6f,\"bw\":%.0f,\"rate\":%.1f,\"gain\":%.1f,\"floor_db\":%s,\"floor_used_db\":%s,\"noise_dbfs\":%s,"
             "\"dbm_offset\":%s,\"dbm_source\":\"noise\",\"clip_pct\":%.3f,\"segments\":%ld,\"segments_dropped\":%ld,"
             "\"power_steps\":%ld,\"overlaps\":%ld,\"overlap_ms\":[%s],\"unexplained_carrier\":[%s],"
             "\"unexplained_ms\":%.1f,\"gap_samples\":%ld%s,\"reader\":{\"out_waits\":%ld,\"tick_max_ms\":%.0f,"
             "\"slack_min_ms\":%.0f}}",
             x->t0, x->bw, t->rate, c->gain, fl, used, nz, dbm,
             t->inputs ? 100.0 * (double)t->clipped / (double)(2 * t->inputs) : 0.0, x->segs, x->dropped, x->steps,
             x->overlaps, ov, un, x->unexpl_total_ms, t->gaps, rp, t->out_waits, 1e3 * t->tick_max_s,
             t->slack_min >= 0 && x->fs > 0 ? 1e3 * (double)t->slack_min / x->fs : -1.0);
}

static void burst_out(rdof_bl_t *bl, conn_t *c, const rdof_bl_burst_t *b, double now)
{
    const bool voice = b->dt == RDOF_BL_VOICE_SYNC || b->dt == RDOF_BL_VOICE;
    if (c->cc >= 0 && voice && b->cc >= 0 && b->cc != c->cc)
        return;
    /* t and sc at the sync's center (bench-api.md 6.3): 65.5 symbols past the first symbol's center, which is the
     * demodulator's lag before its position */
    const double t = b->t + (SYNC_CENTER_48 - b->lag48) / 48000.0;
    char sc[32] = "null";
    if (c->fs > 0)
        snprintf(sc, sizeof sc, "%lld",
                 (long long)llround((double)(b->pos48 - b->lag48 + SYNC_CENTER_48) * c->fs / 48000.0));
    if (isnan(c->first_t))
        c->first_t = t;
    const double rel = 1e3 * (t - c->first_t);
    const long gn = lround(rel / SLOT_MS);
    double gerr = rel - gn * SLOT_MS;
    if (fabs(gerr) < 0.0005)
        gerr = 0; /* not -0.000 */
    char kt[16], prev[24] = "null", hex[67];
    if (!isnan(c->prev_t))
        snprintf(prev, sizeof prev, "%.3f", 1e3 * (t - c->prev_t));
    for (int i = 0; i < 33; i++)
        snprintf(hex + 2 * i, 3, "%02x", b->raw[i]);
    const int si = sync_index(b->family, b->dt);
    const char *kind = kind_name(b->dt, b->n, kt);
    char *dec = bl->bdec, *line = bl->bline, tol[24] = "null";
    if (bl->burst_tol_ppm > 0)
        snprintf(tol, sizeof tol, "%.1f", c->freq_hz * bl->burst_tol_ppm * 1e-6);
    rdof_bj_burst_decode(&c->emb, b, dec, sizeof bl->bdec);
    /* sync_errors: the sync's own bit errors against the pattern it matched (an EMB burst's: its EMB's) */
    int serr = b->sync_errors;
    if (!voice || b->dt == RDOF_BL_VOICE_SYNC) {
        if (b->family >= 0 && b->family < RDOF_FAMILY_COUNT) {
            const uint64_t v = rdof_family_voice_sync((rdof_family_t)b->family);
            serr = rdof_sync_errors(b->raw, voice ? v : rdof_data_sync(v));
        }
    }
    /* a BS burst's CACH: the 24 bits as heard, and its TACT through Hamming(7,4) (which always decodes) */
    char cach[120] = "\"cach\":null";
    if (b->has_cach) {
        const uint32_t w = (uint32_t)b->cach[0] << 16 | (uint32_t)b->cach[1] << 8 | b->cach[2];
        static const uint8_t TACT_AT[7] = {0, 4, 8, 12, 14, 18, 22}; /* air order (B.3.5's interleave) */
        uint32_t tact = 0;
        for (int i = 0; i < 7; i++)
            tact = tact << 1 | ((w >> (23 - TACT_AT[i])) & 1u);
        int terr = 0;
        const int v = rdof_hamming74_decode(tact, &terr);
        snprintf(cach, sizeof cach,
                 "\"cach\":\"%02x%02x%02x\",\"cach_at\":%d,\"cach_tc\":%d,\"cach_lcss\":%d,\"cach_tact_errors\":%d",
                 b->cach[0], b->cach[1], b->cach[2], (v >> 3) & 1, (v >> 2) & 1, v & 3, terr);
    }
    snprintf(line, sizeof bl->bline,
             "{\"burst\":{\"t\":%.6f,\"sc\":%s,\"t_rel_ms\":%.3f,\"dt_prev_ms\":%s,\"grid_n\":%ld,\"grid_err_ms\":%.3f,"
             "\"slot_ab\":\"%c\",\"sync\":\"%s\",\"sync_errors\":%d,\"slot\":%d,\"voice\":%s,\"kind\":\"%s\","
             "\"dt\":%d,\"n\":%d,\"cc\":%d,\"cfo_hz\":%.1f,\"cfo_tol_hz\":%s,\"level_dbfs\":%.1f,\"dev_hz\":%.1f,"
             "\"freq\":%.1f,%s%s,\"raw_hex\":\"%s\"}}",
             t, sc, rel, prev, gn, gerr, gn % 2 == 0 ? 'A' : 'B', si >= 0 ? SYNC_NAMES[si] : "?",
             serr, b->slot, voice ? "true" : "false", kind, b->dt, b->n, b->cc, b->cfo_hz, tol,
             b->level_dbfs, b->dev_hz, c->freq_hz, cach, dec, hex);
    if (!emit(bl, c, "%s", line)) {
        c->dropped++;
        return;
    }
    c->prev_t = c->last_t = t;
    c->last_mono = now;
    c->sent++;
    if (c->ex && c->fs > 0) {
        const double bsc = (double)(b->pos48 - b->lag48 + SYNC_CENTER_48) * c->fs / 48000.0;
        env_burst(c->ex, bsc, t);
        if (c->ex->ramp)
            ramp_burst(c->ex->ramp, bsc, t, b->slot, kind, b->raw, c->fs);
    }
    c->cfo_sum += b->cfo_hz, c->lvl_sum += b->level_dbfs;
    c->cfo_min = fmin(c->cfo_min, b->cfo_hz), c->cfo_max = fmax(c->cfo_max, b->cfo_hz);
    c->lvl_max = fmax(c->lvl_max, b->level_dbfs);
    if (voice)
        c->kinds[12 + (b->n >= 0 && b->n < 6 ? b->n : 0)]++;
    else if (b->dt < 12)
        c->kinds[b->dt]++;
    if (si >= 0)
        c->syncs[si]++;
}

static void bursts_done(rdof_bl_t *bl, conn_t *c, const char *reason, double now)
{
    if (c->op == OP_LISTEN) {
        c->state = C_DONE;
        return;
    }
    char kinds[400] = "", syncs[200] = "", kt[16];
    size_t k = 0, m = 0;
    for (int i = 0; i < 18; i++)
        if (c->kinds[i] && k < sizeof kinds)
            k += (size_t)snprintf(kinds + k, sizeof kinds - k, "%s\"%s\":%d", k ? "," : "",
                                  i < 12 ? kind_name(i, 0, kt) : kind_name(RDOF_BL_VOICE, i - 12, kt), c->kinds[i]);
    for (int i = 0; i < 9; i++)
        if (c->syncs[i] && m < sizeof syncs)
            m += (size_t)snprintf(syncs + m, sizeof syncs - m, "%s\"%s\":%d", m ? "," : "", SYNC_NAMES[i], c->syncs[i]);
    char more[480] = "", tol[24] = "null";
    if (bl->burst_tol_ppm > 0)
        snprintf(tol, sizeof tol, "%.1f", c->freq_hz * bl->burst_tol_ppm * 1e-6);
    if (c->sent)
        snprintf(more, sizeof more,
                 ",\"first_t\":%.6f,\"span_ms\":%.3f,\"cfo_hz\":{\"mean\":%.1f,\"min\":%.1f,\"max\":%.1f,\"tol\":%s},"
                 "\"level_dbfs\":{\"mean\":%.1f,\"max\":%.1f}",
                 c->first_t, 1e3 * (c->last_t - c->first_t), c->cfo_sum / c->sent, c->cfo_min, c->cfo_max, tol,
                 c->lvl_sum / c->sent, c->lvl_max);
    if (c->raw_b) { /* its capture's port and gain, as they were */
        char g[24];
        const size_t n = strlen(more);
        snprintf(more + n, sizeof more - n, ",\"rx_port\":%d,\"gain\":%s", raw_port_used(c),
                 gain_json(c->gain, g, sizeof g));
    }
    /* what the receiver lost while the stream ran (the whole receiver's, not this channel's alone): a burst missing
     * in a span with none lost wasn't on the air as the receiver could hear it */
    long l1[4];
    rx_lost(bl, l1);
    long d[4];
    for (int i = 0; i < 4; i++)
        d[i] = l1[i] >= c->lost0[i] ? l1[i] - c->lost0[i] : l1[i];
    const bool complete = !d[0] && !d[1] && !d[2] && !d[3] && !c->dropped;
    char *env = bl->env_sum;
    env_done(bl, c, now, env, sizeof bl->env_sum);
    emit(bl, c,
         "{\"done\":{\"bursts\":%ld,\"reason\":\"%s\",\"freq\":%.1f,\"kinds\":{%s},\"syncs\":{%s},"
         "\"seconds_watched\":%.2f,\"dropped\":%ld,\"lost\":{\"overflows\":%ld,\"dsp_skipped\":%ld,"
         "\"decode_dropped\":%ld,\"queue_drops\":%ld},\"complete\":%s%s%s}}",
         c->sent, reason, c->freq_hz, kinds, syncs, now - c->opened, c->dropped, d[0], d[1], d[2], d[3],
         complete ? "true" : "false", more, env);
    c->state = C_DONE;
}

static void tick_bursts(rdof_bl_t *bl, double now)
{
    bool first = true;
    for (;;) {
        rdof_bl_burst_t q;
        pthread_mutex_lock(&bl->qmu);
        const bool any = bl->qn > 0;
        if (any) {
            q = bl->q[bl->qh];
            bl->qh = (bl->qh + 1) % RDOF_BL_BURSTQ;
            bl->qn--;
        }
        pthread_mutex_unlock(&bl->qmu);
        if (!any)
            break;
        if (first) {
            rdof_bl_window_t w;
            get_window(bl, &w);
            bl->burst_tol_ppm = w.ppm_tol;
            first = false;
        }
        const rdof_bl_burst_t *b = &q;
        for (int i = 0; i < RDOF_BL_CONNS; i++) {
            conn_t *c = &bl->c[i];
            if (c->state == C_ACTIVE && c->ch == b->ch &&
                (c->op == OP_BURSTS || (c->op == OP_LISTEN && b->dt != 9 /* idle: a repeater's hang */)))
                burst_out(bl, c, b, now);
            else if (c->state == C_ACTIVE && c->op == OP_RUN && c->job && c->job->listening && c->ch == b->ch &&
                     b->dt != 9)
                run_heard(bl, c, b);
        }
        ig_heard(bl, b, now);
    }
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        conn_t *c = &bl->c[i];
        if (c->state != C_ACTIVE || (c->op != OP_BURSTS && c->op != OP_LISTEN))
            continue;
        if (c->stop_early)
            bursts_done(bl, c, "stopped", now);
        else if (c->max && c->sent >= c->max)
            bursts_done(bl, c, "bursts", now);
        else if (c->until_end && c->sent && now - c->last_mono > UNTIL_END_S + 0.1)
            bursts_done(bl, c, "ended", now);
        else if (c->until && now >= c->until)
            bursts_done(bl, c, "time", now);
    }
}

/* A raw capture's connection is finished with it: the next may start */
static void raw_release(rdof_bl_t *bl, int ci)
{
    if (bl->raw_conn != ci + 1)
        return;
    bl->raw_conn = 0;
    if (bl->c[ci].op == OP_MEASURE) {
        if (bl->p.meas_stop)
            bl->p.meas_stop(bl->p.ctx);
    } else if (bl->p.raw_close)
        bl->p.raw_close(bl->p.ctx);
}

/* A measure plan (bench-api.md 14.12): raw captures, one after the other, each measured on the board; their records
 * out as JSON lines, their samples too with keep_iq. The receiver's for the whole plan, so it waits for a raw capture
 * under way, and raw captures wait for it. The plan's parsed now: a bad one is refused at once. */
static void op_measure(rdof_bl_t *bl, conn_t *c, double now)
{
    if (!bl->p.meas_start) {
        fail(bl, c, "unsupported", "this bench doesn't measure on the board (a receiver with raw captures, built with "
             "RDOF_MEAS)");
        return;
    }
    char err[200] = "";
    const int r = bl->p.meas_start(bl->p.ctx, c->line, c->ln, err, sizeof err);
    if (r) {
        fail(bl, c, r == -2 ? "busy" : strncmp(err, "unsupported", 11) ? "bad_request" : "unsupported", "%s",
             err[0] ? err : "not a plan");
        return;
    }
    if (!big_out(c, 0) || !(c->mbuf = malloc(RDOF_BL_OUT_IQ))) {
        bl->p.meas_stop(bl->p.ctx);
        fail(bl, c, "unavailable", "no memory for a measure plan's records");
        return;
    }
    c->op = OP_MEASURE;
    c->raw_phase = 0, c->meas_iq = false, c->raw_since = now;
    c->state = C_ACTIVE;
}

static void tick_measure(rdof_bl_t *bl, conn_t *c, double now)
{
    const int ci = (int)(c - bl->c);
    char err[200] = "";
    if (c->raw_phase == 0) { /* waiting for the receiver */
        if (bl->raw_conn)
            return;
        const int r = bl->p.meas_go(bl->p.ctx, err, sizeof err);
        if (r > 0)
            return;
        if (r < 0) {
            bl->p.meas_stop(bl->p.ctx);
            fail(bl, c, "unavailable", "%s", err[0] ? err : "the plan couldn't start");
            c->state = C_DONE;
            return;
        }
        bl->raw_conn = ci + 1;
        c->raw_phase = 1;
        emit(bl, c, "{\"ready\":%.6f,\"measure\":true}", bl->p.utc ? bl->p.utc(bl->p.ctx) : now);
    }
    for (;;) {
        if (c->meas_iq) { /* a capture's samples, as the client takes them */
            if (c->sc >= c->sc_end) {
                c->meas_iq = false;
                continue;
            }
            long want = (long)(c->sc_end - c->sc);
            if (want > RAW_SAMPLES)
                want = RAW_SAMPLES;
            if (room(c) < (size_t)(4 * want + 160))
                return;
            bl->p.meas_read(bl->p.ctx, (long)c->sc, (int16_t *)(void *)bl->iq, want);
            char hdr[160];
            const int hn = snprintf(hdr, sizeof hdr, "{\"iq\":{\"seq\":%lu,\"n\":%ld,\"sc\":%llu,\"flags\":0},\"bytes\":%ld}\n",
                                    (unsigned long)c->iseq++, want, (unsigned long long)c->sc, 4 * want);
            put_bytes(c, hdr, (size_t)hn);
            put_bytes(c, bl->iq, (size_t)(4 * want));
            c->sc += (uint64_t)want;
            continue;
        }
        long iq_n = 0;
        const size_t cap = room(c) < RDOF_BL_OUT_IQ ? room(c) : RDOF_BL_OUT_IQ;
        const long k = bl->p.meas_poll(bl->p.ctx, c->mbuf, cap, &iq_n);
        if (k < 0) { /* the plan's over, its last line out */
            c->state = C_DONE;
            raw_release(bl, ci);
            return;
        }
        if (k == 0 && iq_n <= 0)
            return;
        put_bytes(c, c->mbuf, (size_t)k);
        if (iq_n > 0)
            c->meas_iq = true, c->sc = 0, c->sc_end = (uint64_t)iq_n;
    }
}

#define RAW_LATE_S 30 /* past its seconds with nothing from the receiver: it has failed */

/* A raw capture's ready, once the receiver takes its samples at its rate and tuning: t0 the first's UTC as the receiver
 * says (r), so a client that keys on it is heard from the start. A receiver that doesn't say until it's in: then. */
static void raw_say_ready(rdof_bl_t *bl, conn_t *c, const rdof_bl_raw_t *r)
{
    if (c->raw_ready)
        return;
    c->raw_ready = true;
    const double fs = r->fs > 0 ? r->fs : c->rdy_fs, center = r->center_hz > 0 ? r->center_hz : c->rdy_center;
    const double t0 = r->t0 > 0 ? r->t0 : bl->p.utc ? bl->p.utc(bl->p.ctx) : 0;
    char g[24];
    if (c->raw_b)
        emit(bl, c, "{\"ready\":%.6f,\"raw\":true,\"fs\":%.1f,\"center\":%.6f,\"seconds\":%.3f,\"rx_port\":%d,\"gain\":%s}",
             t0, fs, center / 1e6, c->raw_secs, c->raw_port, gain_json(c->gain, g, sizeof g));
    else
        emit(bl, c, "{\"ready\":%.6f,\"shared\":false,\"center\":%.6f,\"pre_s\":0,\"fs\":%.3f,\"fmt\":\"cs16\",\"sc0\":0,"
                    "\"raw\":true,\"rx_port\":%d,\"gain\":%s}",
             t0, center / 1e6, fs, c->raw_port, gain_json(c->gain, g, sizeof g));
}

/* A raw capture under way: started when its turn comes, polled until it's in. 1 in (raw_phase 2), 0 not yet, -1 failed */
static int raw_progress(rdof_bl_t *bl, conn_t *c, double now)
{
    const int ci = (int)(c - bl->c);
    char err[160] = "";
    if (c->raw_phase == 0) { /* waiting its turn */
        if (bl->raw_conn)
            return 0;
        const int r = bl->p.raw_start(bl->p.ctx, c->raw_secs, c->raw_fs, c->raw_center, c->raw_gain, c->raw_port, err,
                                      sizeof err);
        if (r > 0)
            return 0;
        if (r < 0) {
            fail(bl, c, "unavailable", "%s", err[0] ? err : "the raw capture couldn't start");
            c->state = C_DONE;
            return -1;
        }
        bl->raw_conn = ci + 1;
        c->raw_phase = 1, c->raw_since = now;
    }
    if (c->raw_phase == 1) { /* the receiver is at it */
        c->raw = (rdof_bl_raw_t){.gain_db = NAN};
        const int r = bl->p.raw_state(bl->p.ctx, &c->raw, err, sizeof err);
        if (r < 0 || (r == 0 && now - c->raw_since > c->raw_secs + RAW_LATE_S)) {
            fail(bl, c, "unavailable", "%s", err[0] ? err : "the raw capture never finished");
            c->state = C_DONE;
            raw_release(bl, ci);
            return -1;
        }
        if (r == 0) {
            if (c->raw.t0 > 0 && !c->raw_ready) { /* its samples are being taken */
                if (isfinite(c->raw.gain_db))
                    c->gain = c->raw.gain_db;
                raw_say_ready(bl, c, &c->raw);
            }
            return 0;
        }
        if (isfinite(c->raw.gain_db)) /* the gain its port had, where the receiver said: the records' from here on */
            c->gain = c->raw.gain_db;
        raw_say_ready(bl, c, &c->raw);
        c->raw_phase = 2;
    }
    return 1;
}

static void tick_raw(rdof_bl_t *bl, conn_t *c, double now)
{
    const int ci = (int)(c - bl->c);
    if (c->raw_phase < 2) {
        if (raw_progress(bl, c, now) < 1)
            return;
        c->sc = 0, c->sc_end = (uint64_t)c->raw.n;
    }
    for (;;) { /* out from its memory, as the client takes them */
        if (c->sc >= c->sc_end) {
            rdof_bl_window_t w;
            get_window(bl, &w);
            char pp[256];
            put_ppm_at(pp, sizeof pp, &w, c->freq_hz);
            const double fs = c->raw.fs;
            char g[24], pk[24];
            emit(bl, c,
                 "{\"done\":{\"freq\":%.1f,\"center\":%.1f,\"fs\":%.1f,\"fmt\":\"cs16\",\"gain\":%s,%s,"
                 "\"t0\":%.6f,\"sc0\":0,\"seconds\":%.6f,\"samples\":%ld,\"overflows\":0,\"gap_samples\":0,"
                 "\"clip_pct\":%.3f,\"peak_dbfs\":%s,\"pre_s\":0,\"scale_db\":%.2f,\"raw\":true,\"rx_port\":%d,\"bits\":%d,"
                 "\"full_scale\":%.0f,\"source\":\"rfg\"}}",
                 c->freq_hz, c->raw.center_hz, fs, gain_json(c->gain, g, sizeof g), pp, c->raw.t0,
                 (double)c->sc_end / fs, (long)c->sc_end, /* all of it, or what went before an end */
                 c->raw.n ? 100.0 * (double)c->raw.clipped / (double)(2 * c->raw.n) : 0.0, peak_json(&c->raw, pk, sizeof pk),
                 20 * log10(c->raw.full_scale / 32768.0), raw_port_used(c), c->raw.bits, c->raw.full_scale);
            c->state = C_DONE;
            raw_release(bl, ci);
            return;
        }
        long want = (long)(c->sc_end - c->sc);
        if (want > RAW_SAMPLES)
            want = RAW_SAMPLES;
        if (room(c) < (size_t)(4 * want + 160))
            return; /* the client is behind: later */
        bl->p.raw_read(bl->p.ctx, (long)c->sc, (int16_t *)(void *)bl->iq, want);
        char hdr[160];
        const int hn = snprintf(hdr, sizeof hdr, "{\"iq\":{\"seq\":%lu,\"n\":%ld,\"sc\":%llu,\"flags\":0},\"bytes\":%ld}\n",
                                (unsigned long)c->iseq++, want, (unsigned long long)c->sc, 4 * want);
        put_bytes(c, hdr, (size_t)hn);
        put_bytes(c, bl->iq, (size_t)(4 * want));
        c->sc += (uint64_t)want;
    }
}

/* A bursts stream on a raw capture of its own (bench-api.md 14.2, "raw"): the chip at a rate and tuning of its own for
 * it, the receiver deaf meanwhile; then its samples through the envelope's mixer and filter to 48 kS/s, those to the
 * platform's decoder, its bursts out as a live stream's and measured against the same outputs. Only the results go. */
static void op_bursts_raw(rdof_bl_t *bl, conn_t *c, int root, double now)
{
    if (!bl->p.raw_start || !bl->p.raw_demod) {
        fail(bl, c, "unsupported", "raw: this bench can't take the ADC's own samples");
        return;
    }
    rdof_bl_window_t w;
    get_window(bl, &w);
    const double mhz = jnum(bl, root, "freq", NAN), secs = jnum(bl, root, "seconds", 5),
                 asked = jnum(bl, root, "rate", 2.4e6);
    const int port = req_rx_port(bl, c, root, true);
    if (!port)
        return;
    if (!w.running || w.fs <= 0) {
        fail(bl, c, "unavailable", "the receiver isn't running");
        return;
    }
    /* the rate a whole multiple of 48 kS/s (the decoder's), within the AD9363's 0.52-61.44 MS/s */
    const long m = lround(asked / 48000);
    if (!isfinite(mhz) || !(secs > 0 && secs <= 600) || m < 11 || m > 1280) {
        fail(bl, c, "bad_request", "freq, seconds 0-600, rate 528000-61440000 S/s");
        return;
    }
    const double fs = 48000.0 * (double)m, hz = mhz * 1e6;
    double center = NAN; /* as a raw capture's: 10 % of the rate above the frequency, unless it's well inside */
    if (!(fabs(hz - w.center_hz) < 0.35 * fs))
        center = hz + 0.1 * fs;
    c->op = OP_BURSTS;
    c->ch = -1; /* the receiver's bursts aren't its */
    c->freq_hz = hz;
    c->until = 0, c->until_end = false;
    c->max = (long)jnum(bl, root, "max_bursts", 0);
    c->cc = (int)jnum(bl, root, "cc", -1);
    c->first_t = c->prev_t = c->last_t = NAN;
    memset(&c->emb, 0, sizeof c->emb);
    c->cfo_min = INFINITY, c->cfo_max = -INFINITY, c->lvl_max = -INFINITY;
    rdof_bl_window_t rw = w;
    rw.fs = fs, rw.center_hz = isfinite(center) ? center : w.center_hz;
    c->fs = fs;
    if (!env_open(bl, c, root, &rw, now, true)) {
        c->op = OP_NONE;
        return;
    }
    c->raw_b = true, c->raw_phase = 0;
    c->raw_secs = secs, c->raw_fs = fs, c->raw_center = center;
    c->raw_gain = jnum(bl, root, "gain", NAN);
    c->gain = isfinite(c->raw_gain) ? c->raw_gain : w.gain_db;
    c->raw_port = port;
    c->raw = (rdof_bl_raw_t){.gain_db = NAN};
    c->raw_ready = false; /* said once its samples are being taken (raw_progress) */
    c->rdy_fs = fs, c->rdy_center = rw.center_hz;
    c->state = C_ACTIVE;
    bl->n_bursts++;
}

static void trig_fir(const float *restrict taps, const float *restrict x, int h, float *yi, float *yq);
static bool trig_out(rdof_bl_t *bl, conn_t *c, trig_t *t, const rdof_bl_window_t *w, uint64_t center, float yi,
                     float yq, int *nout);

static void tick_bursts_raw(rdof_bl_t *bl, conn_t *c, double now)
{
    const int ci = (int)(c - bl->c);
    trig_t *t = c->trig;
    struct envx *x = c->ex;
    if (c->raw_phase < 2) {
        if (raw_progress(bl, c, now) < 1)
            return;
        /* the chip's own rate and tuning, as it took them */
        rdof_bl_window_t w;
        get_window(bl, &w);
        const double fs = c->raw.fs;
        t->corr_hz = rdof_bl_seen_hz(&w, c->freq_hz) - (c->freq_hz - w.center_hz);
        t->step = -2 * M_PI * (c->freq_hz - c->raw.center_hz + t->corr_hz) / fs;
        x->t0 = c->raw.t0;
        c->sc = 0, c->sc_end = (uint64_t)c->raw.n;
        char g[24], pk[24];
        emit(bl, c, "{\"captured\":{\"t0\":%.6f,\"samples\":%ld,\"fs\":%.1f,\"center\":%.1f,\"clip_pct\":%.3f,\"bits\":%d,"
                    "\"rx_port\":%d,\"gain\":%s,\"peak_dbfs\":%s}}",
             c->raw.t0, c->raw.n, fs, c->raw.center_hz, c->raw.n ? 100.0 * (double)c->raw.clipped / (double)(2 * c->raw.n) : 0.0,
             c->raw.bits, raw_port_used(c), gain_json(c->gain, g, sizeof g), peak_json(&c->raw, pk, sizeof pk));
    }
    const int d = t->d, nt = t->ntaps, h = (nt - 1) / 2;
    const float k = 1.0f / (float)(c->raw.full_scale > 0 ? c->raw.full_scale : 2048);
    const int top = (int)(c->raw.full_scale > 0 ? c->raw.full_scale : 2048);
    rdof_bl_window_t w;
    get_window(bl, &w);
    long budget = 1L << 18; /* inputs a tick: the board's other work goes on between */
    while (budget > 0 && c->sc < c->sc_end) {
        if (room(c) < (x->ramp && x->ramp->rec ? 4 * (size_t)RAMP_REC_TRACE : 4096))
            return; /* the client is behind: later */
        long got = (long)(c->sc_end - c->sc);
        if (got > RAW_SAMPLES)
            got = RAW_SAMPLES;
        const int16_t *iq = (const int16_t *)(const void *)bl->iq;
        bl->p.raw_read(bl->p.ctx, (long)c->sc, (int16_t *)(void *)bl->iq, got);
        budget -= got;
        const double ph = fmod(t->step * (double)c->sc, 2 * M_PI);
        float pr = (float)cos(ph), pq = (float)sin(ph);
        const float rr = (float)cos(t->step), rq = (float)sin(t->step);
        int di = t->di, nout = 0, ny = 0;
        uint64_t next_out = t->next_out;
        const uint64_t sc0 = c->sc;
        long clipped = 0;
        t->clip_prev = 0;
        for (long i = 0; i < got; i++) {
            const int vi = iq[2 * i], vq = iq[2 * i + 1];
            clipped += ((unsigned)(vi + top - 1) >= (unsigned)(2 * top - 2)) + ((unsigned)(vq + top - 1) >= (unsigned)(2 * top - 2));
            const float xi = (float)vi * k, xq = (float)vq * k;
            float *a = t->dl + 2 * di, *b = a + 2 * nt;
            a[0] = b[0] = xi * pr - xq * pq;
            a[1] = b[1] = xi * pq + xq * pr;
            const float npr = pr * rr - pq * rq;
            pq = pr * rq + pq * rr, pr = npr;
            if (++di == nt)
                di = 0;
            if (sc0 + (uint64_t)i != next_out)
                continue;
            next_out += (uint64_t)d;
            float yi, yq;
            trig_fir(t->taps, t->dl + 2 * di, h, &yi, &yq);
            t->clip_now = clipped;
            trig_out(bl, c, t, &w, sc0 + (uint64_t)i - (uint64_t)h, yi, yq, &nout);
            x->ry[2 * ny] = yi, x->ry[2 * ny + 1] = yq, ny++;
        }
        t->di = di, t->next_out = next_out;
        t->inputs += got, t->clipped += clipped;
        c->sc += (uint64_t)got;
        const bool first = sc0 == 0, last = c->sc >= c->sc_end;
        for (int pass = 0; pass < 1 + last; pass++) { /* the chunk's outputs; at the end, what the decoder has left */
            const int nb = bl->p.raw_demod(bl->p.ctx, first && !pass, c->cc, pass ? NULL : x->ry, pass ? 0 : ny, x->rb,
                                           (int)(sizeof x->rb / sizeof x->rb[0]));
            if (nb < 0) {
                fail(bl, c, "unavailable", "no memory for the decoder");
                c->state = C_DONE;
                raw_release(bl, ci);
                return;
            }
            for (int j = 0; j < nb; j++) {
                x->rb[j].ch = -1;
                x->rb[j].t = c->raw.t0 + (double)x->rb[j].pos48 / 48000.0;
                burst_out(bl, c, &x->rb[j], now);
            }
        }
        env_tick(bl, c, now, false);
    }
    if (c->sc >= c->sc_end && c->state == C_ACTIVE) {
        rx_lost(bl, c->lost0); /* the receiver's losses aren't the capture's: it had them all */
        bursts_done(bl, c, "time", now);
        raw_release(bl, ci);
    }
}

static void tick_capture(rdof_bl_t *bl, conn_t *c, double now)
{
    rdof_bl_window_t w;
    get_window(bl, &w);
    for (;;) {
        if (c->sc >= c->sc_end) {
            const double secs = (double)(c->sc_end - c->sc0) / (w.fs > 0 ? w.fs : 1);
            const double t0 = bl->p.sc_utc ? bl->p.sc_utc(bl->p.ctx, c->sc0) : now - secs;
            char pp[256]; /* the samples are as the chip made them: what's left of the crystal's error is in them */
            put_ppm_at(pp, sizeof pp, &w, c->freq_hz);
            emit(bl, c,
                 "{\"done\":{\"freq\":%.1f,\"center\":%.1f,\"fs\":%.1f,\"fmt\":\"cs8\",\"gain\":%.1f,%s,"
                 "\"t0\":%.6f,\"sc0\":%llu,\"seconds\":%.3f,\"samples\":%lld,\"overflows\":%ld,\"gap_samples\":%ld,"
                 "\"clip_pct\":%.3f,\"pre_s\":%.3f,\"scale_db\":%.2f,\"source\":\"rfg\"}}",
                 c->freq_hz, w.center_hz, w.fs, c->gain, pp, t0, (unsigned long long)c->sc0, secs,
                 (long long)(c->sc_end - c->sc0), c->gaps ? 1L : 0L, c->gaps,
                 c->sent_iq ? 100.0 * (double)c->clipped / (double)(2 * c->sent_iq) : 0.0, c->pre_s, w.iq_scale_db);
            c->state = C_DONE;
            return;
        }
        long want = (long)(c->sc_end - c->sc);
        if (want > RDOF_BL_IQ_CHUNK)
            want = RDOF_BL_IQ_CHUNK;
        if (room(c) < (size_t)(2 * want + 160))
            return; /* the client is behind: later */
        uint64_t oldest = 0, next = 0;
        long got = bl->p.iq_read(bl->p.ctx, cport(c), c->sc, bl->iq, want, &oldest, &next);
        unsigned flags = 0;
        if (got <= 0 && c->sc < oldest) { /* overwritten before it went: skip ahead */
            const uint64_t skip = (oldest < c->sc_end ? oldest : c->sc_end) - c->sc;
            c->gaps += (long)skip;
            c->sc += skip;
            c->gapped = true;
            continue;
        }
        if (got <= 0)
            return; /* not written yet */
        /* filler in the history (the front end lost samples, zeros kept the count): a gap too */
        const long fill = bl->p.iq_filled ? bl->p.iq_filled(bl->p.ctx, cport(c), c->sc, got) : 0;
        c->gaps += fill;
        if (fill > 0 || c->gapped)
            flags |= 1;
        c->gapped = false;
        for (long i = 0; i < 2 * got; i++)
            if (bl->iq[i] == 127 || bl->iq[i] == -128 || bl->iq[i] == -127)
                c->clipped++;
        char hdr[160];
        const int hn = snprintf(hdr, sizeof hdr, "{\"iq\":{\"seq\":%lu,\"n\":%ld,\"sc\":%llu,\"flags\":%u},\"bytes\":%ld}\n",
                                (unsigned long)c->iseq++, got, (unsigned long long)c->sc, flags, 2 * got);
        put_bytes(c, hdr, (size_t)hn);
        put_bytes(c, bl->iq, (size_t)(2 * got));
        c->sc += (uint64_t)got;
        c->sent_iq += got;
    }
}

static double trig_utc(const rdof_bl_t *bl, uint64_t sc, double now, uint64_t next, double fs)
{
    return bl->p.sc_utc ? bl->p.sc_utc(bl->p.ctx, sc) : now - ((double)next - (double)sc) / fs;
}

/* A 1 ms block's power is in: the floor, the rise, the end. True when it fired (the channel restarts). */
static bool trig_block(rdof_bl_t *bl, conn_t *c, double lin, const rdof_bl_window_t *w)
{
    trig_t *t = c->trig;
    const double db = 10 * log10(lin + 1e-30);
    if (!t->have_floor) { /* the floor: the median block, blocks of exact zeros left out (as an envelope's) */
        if (lin > 0) {
            int k = (int)((db + 150) * 2);
            t->hist[k < 0 ? 0 : k >= TRIG_HIST ? TRIG_HIST - 1 : k]++;
            t->floor_nz++;
        }
        if (++t->floor_blocks >= t->floor_s * 1000) {
            long acc = 0;
            int m = 0;
            while (m < TRIG_HIST - 1 && (acc += t->hist[m]) <= t->floor_nz / 2)
                m++;
            /* all zeros: the floor under the channel's last bit */
            t->floor_db = t->floor_nz ? -150 + m * 0.5 + 0.25 : -100;
            t->have_floor = 1;
            emit(bl, c, "{\"armed\":{\"floor_db\":%.1f,\"rate\":%.1f}}", t->floor_db, t->rate);
        }
        return false;
    }
    const bool over = db >= t->floor_db + t->thr;
    if (!t->fired && db > t->peak_db)
        t->peak_db = db;
    if (t->fired) {
        if (t->until_end && t->block_sc >= t->trig_sc && db >= t->floor_db + t->thr / 2) {
            const uint64_t cap = t->trig_sc + (uint64_t)(t->max_s * w->fs);
            uint64_t e = t->block_sc + (uint64_t)t->bsize * (uint64_t)t->d + (uint64_t)(t->post_s * w->fs);
            if (e > cap)
                e = cap;
            if (e > t->end_sc)
                t->end_sc = e;
        }
        return false;
    }
    if (!over) {
        t->run = 0;
        return false;
    }
    if (!t->run++)
        t->run_sc = t->block_sc, t->run_p = 0;
    t->run_p += lin;
    if (t->run < t->min_ms)
        return false;
    /* fired: back to pre_s before the rise, as far as the history goes */
    t->fired = true;
    t->trig_sc = t->run_sc;
    t->level_db = 10 * log10(t->run_p / t->run + 1e-30);
    uint64_t oldest = 0, next = 0;
    trig_span(bl, t, &oldest, &next);
    const uint64_t pre = (uint64_t)(t->pre_s * w->fs), lo = oldest + (uint64_t)t->ntaps;
    t->out_sc0 = t->trig_sc > lo + pre ? t->trig_sc - pre : lo < t->trig_sc ? lo : t->trig_sc;
    t->end_sc = t->trig_sc + (uint64_t)(t->post_s * w->fs);
    trig_restart(t, t->out_sc0);
    return true;
}

/* ── track: the carrier from the rise to the drop (section 14.8) ───────────── */

#define TRACK_TRANSIENT_S 0.3 /* the key-up's settling, flagged and left out of the summary's figures */

/* atan2f to about 1e-5 rad (0.1 Hz of an output's step at 48 kS/s), a few times faster than the library's on an
 * ESP32 */
float rdof_bl_atan2f(float y, float x)
{
    const float ax = fabsf(x), ay = fabsf(y), mx = ax > ay ? ax : ay;
    if (mx == 0)
        return 0;
    const float a = (ax > ay ? ay : ax) / mx, s = a * a;
    /* Abramowitz and Stegun 4.4.49 */
    float r = a * (0.9998660f + s * (-0.3302995f + s * (0.1801410f + s * (-0.0851330f + s * 0.0208351f))));
    if (ay > ax)
        r = 1.57079637f - r;
    if (x < 0)
        r = 3.14159274f - r;
    return y < 0 ? -r : r;
}

/* A 4FSK interval's center: its four levels (k-means on the histogram, started from its 1st and 99th percentiles
 * and the thirds between), weighted alike, so more of one symbol than another doesn't move it; dev the outer pair's
 * half spacing. */
static double track_fsk(const trig_t *t, long n, double *dev)
{
    const double x0 = -TRACK_BINS * TRACK_BIN / 2;
    long acc = 0;
    int b1 = 0, b99 = TRACK_BINS - 1;
    while (b1 < TRACK_BINS - 1 && (acc += t->ih[b1]) < n / 100)
        b1++;
    for (acc = 0; b99 > 0 && (acc += t->ih[b99]) < n / 100;)
        b99--;
    const double lo = x0 + (b1 + 0.5) * TRACK_BIN, hi = x0 + (b99 + 0.5) * TRACK_BIN;
    double m[4] = {lo, lo + (hi - lo) / 3, hi - (hi - lo) / 3, hi};
    for (int it = 0; it < 16; it++) {
        /* after a few rounds only what's near a level: an output between two (a symbol's transition) pulls it */
        const double near = it < 4 ? INFINITY : (m[3] - m[0]) / 3 / 4;
        double sw[4] = {0}, sx[4] = {0};
        for (int b = 0; b < TRACK_BINS; b++) {
            if (!t->ih[b])
                continue;
            const double x = x0 + (b + 0.5) * TRACK_BIN;
            int k = 0;
            for (int j = 1; j < 4; j++)
                if (fabs(x - m[j]) < fabs(x - m[k]))
                    k = j;
            if (fabs(x - m[k]) < near)
                sw[k] += t->ih[b], sx[k] += t->ih[b] * x;
        }
        for (int j = 0; j < 4; j++)
            if (sw[j] > 0)
                m[j] = sx[j] / sw[j];
    }
    *dev = (m[3] - m[0]) / 2;
    return (m[0] + m[1] + m[2] + m[3]) / 4;
}

/* The interval being added to is over: its line, when a fifth of it or more was over half the threshold. */
/* The interval ends: a line when it has line_s on the air. A 4fsk one short of it (a TDMA slot's bursts, samples
 * lost) pools into the next, for up to TRACK_POOL_S, rather than fit four levels to a few dozen symbols; fm's is
 * dropped. last: the keying's end. */
#define TRACK_POOL_S 1.0
static void track_flush(rdof_bl_t *bl, conn_t *c, bool last)
{
    trig_t *t = c->trig;
    if (t->in > 0 && t->ivl0 < 0)
        t->ivl0 = t->ivl;
    const long need = (long)(t->line_s * t->rate);
    const double span = t->ivl0 < 0 ? 0 : (double)(t->ivl - t->ivl0 + 1) * t->ivl_s;
    if (t->fsk && t->in > 0 && t->in < need && !last && span < fmax(TRACK_POOL_S, t->ivl_s))
        return; /* pooled */
    if (t->in >= need && t->in > 0 && t->nlines < t->lcap) {
        const rdof_bl_window_t w = t->snap[t->isnap].w; /* the interval's last block's */
        double f = t->isum / (double)t->in, dev = NAN;
        if (t->fsk)
            f = track_fsk(t, t->in, &dev);
        const double hz = f * (1 + w.fs_ppm * 1e-6), at = (double)t->ivl0 * t->ivl_s;
        char tol[24], die[24] = "null", dv[64] = "";
        put_tol_hz(tol, sizeof tol, &w, c->freq_hz);
        if (w.die_known)
            snprintf(die, sizeof die, "%.1f", w.die_c);
        if (t->fsk)
            snprintf(dv, sizeof dv, ",\"dev_hz\":%.1f,\"symbols\":%.0f", dev, 4800.0 * t->in / t->rate);
        emit(bl, c,
             "{\"track\":{\"t\":%.3f,\"span_ms\":%.0f,\"hz\":%.1f%s,\"level_db\":%.1f,\"ms\":%.0f,\"ppm\":%.3f,"
             "\"ppm_source\":\"%s\",\"trusted\":%s,\"tol_hz\":%s,\"die_c\":%s,\"transient\":%s}}",
             at, 1000 * span, hz, dv, 10 * log10(t->ip / (double)(t->iblocks ? t->iblocks : 1) + 1e-30),
             1000.0 * t->in / t->rate,
             w.ppm, w.ppm_source ? w.ppm_source : "none", w.ppm_trusted ? "true" : "false", tol, die,
             at < TRACK_TRANSIENT_S ? "true" : "false");
        t->lines[t->nlines++] = (struct track_line){(float)at, (float)span, (float)hz, (float)w.ppm, (int)t->in};
        t->all_trusted = t->all_trusted && w.ppm_trusted;
        t->all_settled = t->all_settled && w.ppm_settled;
    }
    t->isum = 0, t->ip = 0, t->in = 0, t->iblocks = 0, t->ivl0 = -1;
    memset(t->ih, 0, sizeof(uint32_t) * TRACK_BINS);
}

/* A block's frequencies are in: into its interval when it's over half the threshold (the carrier there). */
static void track_block(rdof_bl_t *bl, conn_t *c, double lin, const rdof_bl_window_t *w)
{
    trig_t *t = c->trig;
    const int n = t->bfn;
    t->bfn = 0;
    if (!t->fired || t->block_sc < t->trig_sc || 10 * log10(lin + 1e-30) < t->floor_db + t->thr / 2)
        return;
    const long k = (long)((double)(t->block_sc - t->trig_sc) / w->fs / t->ivl_s);
    if (k != t->ivl) {
        track_flush(bl, c, false);
        t->ivl = k;
    }
    /* the mixer took out the correction as it was at the start: less where the carrier at freq showed when the
     * block was written, the change in it since */
    int j = t->nsnap - 1;
    while (j > 0 && t->snap[j].sc > t->block_sc)
        j--;
    if (j + 1 < t->nsnap && t->block_sc + (uint64_t)(t->bsize * t->d) > t->snap[j + 1].from)
        return; /* written about when the correction changed */
    const rdof_bl_window_t *sw = &t->snap[j].w;
    const float d = (float)(rdof_bl_seen_hz(sw, c->freq_hz) - (c->freq_hz - sw->center_hz) - t->corr_hz);
    t->isnap = j;
    for (int i = 0; i < n; i++) {
        const float f = t->bf[i] - d;
        const int b = (int)floor((f + TRACK_BINS * TRACK_BIN / 2) / TRACK_BIN);
        if (b >= 0 && b < TRACK_BINS)
            t->ih[b]++;
        t->isum += f;
    }
    t->in += n, t->ip += lin, t->iblocks++;
}

/* The lines' mean (weighted by their time on the air) over [a, b), the transient left out; NAN: none. */
static double track_mean(const trig_t *t, double a, double b)
{
    double s = 0, n = 0;
    for (int i = 0; i < t->nlines; i++)
        if (t->lines[i].t >= a && t->lines[i].t < b && t->lines[i].t >= TRACK_TRANSIENT_S)
            s += (double)t->lines[i].hz * t->lines[i].n, n += t->lines[i].n;
    return n > 0 ? s / n : NAN;
}

static void put_hz(char *out, size_t cap, double v)
{
    if (isfinite(v))
        snprintf(out, cap, "%.1f", v);
    else
        snprintf(out, cap, "null");
}

static void track_done(rdof_bl_t *bl, conn_t *c, const rdof_bl_window_t *w, double t0, double tt)
{
    trig_t *t = c->trig;
    track_flush(bl, c, true);
    double last = 0, lo = INFINITY, hi = -INFINITY, plo = INFINITY, phi = -INFINITY, s = 0, s2 = 0, n = 0;
    for (int i = 0; i < t->nlines; i++) {
        const struct track_line *l = &t->lines[i];
        last = l->t + l->span;
        plo = fmin(plo, l->ppm), phi = fmax(phi, l->ppm);
        if (l->t < TRACK_TRANSIENT_S)
            continue;
        lo = fmin(lo, l->hz), hi = fmax(hi, l->hz);
        s += (double)l->hz * l->n, s2 += (double)l->hz * l->hz * l->n, n += l->n;
    }
    const double mean = n > 0 ? s / n : NAN, sd = n > 0 ? sqrt(fmax(0, s2 / n - mean * mean)) : NAN;
    const double settled = track_mean(t, last - 2, INFINITY), start = track_mean(t, 0, 1 + TRACK_TRANSIENT_S);
    const double end = last >= t->drift_s ? track_mean(t, t->drift_s - 1, t->drift_s) : NAN;
    char a[24], b[24], m[24], sdv[24], l[24], h[24], st[24], dr[24], pp[256];
    put_hz(a, sizeof a, settled), put_hz(b, sizeof b, start), put_hz(m, sizeof m, mean), put_hz(sdv, sizeof sdv, sd);
    put_hz(l, sizeof l, lo), put_hz(h, sizeof h, hi), put_hz(st, sizeof st, end - start);
    snprintf(dr, sizeof dr, "%.3f", t->nlines ? phi - plo : 0.0);
    put_ppm_at(pp, sizeof pp, w, c->freq_hz);
    /* what makes the lines' frequency less than the receiver's best: said, not refused */
    char wn[96] = "";
    if (!t->nlines || !t->all_trusted)
        strcat(wn, ",\"not_trusted\"");
    if (!t->nlines || !t->all_settled)
        strcat(wn, ",\"not_settled\"");
    if (t->nlines && phi - plo > 0)
        strcat(wn, ",\"ppm_moved\"");
    if (t->gaps + t->filled > 0)
        strcat(wn, ",\"gaps\"");
    emit(bl, c,
         "{\"done\":{\"freq\":%.1f,\"mode\":\"%s\",\"bw\":%.0f,\"interval_ms\":%.0f,\"t0\":%.6f,\"trigger_time\":%.6f,"
         "\"seconds\":%.3f,\"lines\":%d,\"level_db\":%.1f,\"floor_db\":%.1f,\"snr_db\":%.1f,\"settled_hz\":%s,"
         "\"start_hz\":%s,\"drift_hz\":%s,\"drift_s\":%.1f,\"mean_hz\":%s,\"std_hz\":%s,\"min_hz\":%s,\"max_hz\":%s,"
         "\"ppm_moved\":%s,\"trusted_throughout\":%s,\"settled_throughout\":%s,\"gap_ms\":%.0f,\"warnings\":[%s],%s,"
         "\"source\":\"rfg\"}}",
         c->freq_hz, t->fsk ? "4fsk" : "fm", t->bw, t->ivl_s * 1000, t0, tt, last, t->nlines, t->level_db, t->floor_db,
         t->level_db - t->floor_db, a, b, st, t->drift_s, m, sdv, l, h, dr,
         t->nlines && t->all_trusted ? "true" : "false", t->nlines && t->all_settled ? "true" : "false",
         1000.0 * ((double)t->gaps + (double)t->filled / t->d) / t->rate, wn[0] ? wn + 1 : "", pp);
    c->state = C_DONE;
}

/* The correction changed since the last snapshot: a new one, from the history's next sample on. */
static void track_snap(rdof_bl_t *bl, trig_t *t, const rdof_bl_window_t *w)
{
    uint64_t oldest = 0, next = 0;
    trig_span(bl, t, &oldest, &next);
    const uint64_t from = t->seen_next ? t->seen_next : next;
    t->seen_next = next;
    const rdof_bl_window_t *l = &t->snap[t->nsnap - 1].w;
    if (w->ppm == l->ppm && w->lo_ppm == l->lo_ppm && w->fs_ppm == l->fs_ppm && w->center_hz == l->center_hz &&
        w->ppm_tol == l->ppm_tol && w->ppm_trusted == l->ppm_trusted && w->ppm_settled == l->ppm_settled &&
        w->ppm_source == l->ppm_source &&
        w->die_c == l->die_c)
        return;
    if (t->nsnap == TRACK_SNAPS) { /* the oldest goes; the interval's index with it */
        memmove(t->snap, t->snap + 1, sizeof *t->snap * (TRACK_SNAPS - 1));
        t->nsnap--;
        t->isnap = t->isnap > 0 ? t->isnap - 1 : 0;
    }
    t->snap[t->nsnap++] = (struct track_snap){from, next, *w};
}

/* One output of the symmetric filter over x (oldest to newest, 2 h + 1 taps): each pair from the two ends shares a
 * multiply, two sums each (one running sum waits on each add: resample.c). Apart, so its loop has the registers. */
static __attribute__((noinline)) void trig_fir(const float *restrict taps, const float *restrict x, int h, float *yi,
                                               float *yq)
{
    const float *v = x + 4 * h; /* the newest */
    float i0 = taps[h] * x[2 * h], q0 = taps[h] * x[2 * h + 1], i1 = 0, q1 = 0;
    int k = 0;
    for (; k + 1 < h; k += 2) {
        i0 += taps[k] * (x[2 * k] + v[-2 * k]);
        q0 += taps[k] * (x[2 * k + 1] + v[1 - 2 * k]);
        i1 += taps[k + 1] * (x[2 * k + 2] + v[-2 * k - 2]);
        q1 += taps[k + 1] * (x[2 * k + 3] + v[-1 - 2 * k]);
    }
    if (k < h) {
        i0 += taps[k] * (x[2 * k] + v[-2 * k]);
        q0 += taps[k] * (x[2 * k + 1] + v[1 - 2 * k]);
    }
    *yi = i0 + i1, *yq = q0 + q1;
}

/* A chunk's outputs to the client, from the capture's sample idx0 on */
static void trig_send(conn_t *c, trig_t *t, int nout, long idx0)
{
    size_t nb = (size_t)nout * 8;
    if (t->cs16) {
        int16_t *o = (int16_t *)t->y;
        for (int k = 0; k < 2 * nout; k++) {
            const float v = t->y[k] * 32767.0f;
            o[k] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : rdof_bl_round(v)); /* not lrintf: R2.37 */
        }
        nb = (size_t)nout * 4;
    }
    char hdr[160];
    const int hn = snprintf(hdr, sizeof hdr, "{\"iq\":{\"seq\":%lu,\"n\":%d,\"sc\":%ld,\"flags\":0},\"bytes\":%zu}\n",
                            (unsigned long)c->iseq++, nout, idx0, nb);
    put_bytes(c, hdr, (size_t)hn);
    put_bytes(c, t->y, nb);
    t->sent += nout;
}

/* One output, centered on wideband sample `center`: into what's sent (or the track's frequencies), its 1 ms block's
 * power. True when the trigger fired on it (the channel restarts). */
static bool trig_out(rdof_bl_t *bl, conn_t *c, trig_t *t, const rdof_bl_window_t *w, uint64_t center, float yi,
                     float yq, int *nout)
{
    if (t->env) { /* a bursts stream's envelope: the power in, the floor from its first 1 ms blocks */
        const float p = yi * yi + yq * yq;
        rdof_benv_push(t->env, center, p, (int)(t->clip_now - t->clip_prev));
        if (t->ramp)
            rdof_bramp_push(t->ramp, center, yi, yq, (int)(t->clip_now - t->clip_prev));
        t->clip_prev = t->clip_now;
        t->bp += p;
        if (++t->bn < t->bsize)
            return false;
        const double lin = (double)t->bp / t->bsize;
        t->bn = 0, t->bp = 0;
        /* the median block, as a trigger's; blocks of exact zeros left out: a channelizer's output quantizes quiet to
         * zero (the Pluto's), which would put the floor at -150 dB and every residual carrier over it */
        if (!t->have_floor) {
            if (lin > 0) {
                int k = (int)((10 * log10(lin) + 150) * 2);
                t->hist[k < 0 ? 0 : k >= TRIG_HIST ? TRIG_HIST - 1 : k]++;
                t->run++; /* the nonzero blocks (run is a trigger's, unused here) */
            }
            if (++t->floor_blocks >= t->floor_s * 1000) {
                long acc = 0;
                int m = 0;
                while (m < TRIG_HIST - 1 && (acc += t->hist[m]) <= t->run / 2)
                    m++;
                /* all zeros: the floor under the channel's last bit (a 16-bit output's is about -84 dB) */
                t->floor_db = t->run ? -150 + m * 0.5 + 0.25 : -100;
                t->have_floor = 1;
                rdof_benv_floor(t->env, t->floor_db);
            }
        }
        return false;
    }
    if (t->track && t->fired && center < t->end_sc) { /* the phase step from the previous output, in Hz */
        if (t->have_prev)
            t->bf[t->bfn++] = rdof_bl_atan2f(yq * t->pi - yi * t->pq, yi * t->pi + yq * t->pq) *
                              (float)(t->rate / (2 * M_PI));
        t->pi = yi, t->pq = yq, t->have_prev = true;
    } else if (t->fired && center < t->end_sc) {
        t->y[2 * *nout] = yi, t->y[2 * *nout + 1] = yq, (*nout)++;
    }
    if (!t->bn++)
        t->block_sc = center;
    t->bp += yi * yi + yq * yq;
    if (t->bn < t->bsize)
        return false;
    const double lin = (double)t->bp / t->bsize;
    t->bn = 0, t->bp = 0;
    if (t->track)
        track_block(bl, c, lin, w);
    return trig_block(bl, c, lin, w);
}

/* A chunk of the trigger's channel's own outputs (chsrc_t): each one at its wideband sample. Returns how many
 * wideband samples' worth it took, 0 none yet, -1 to go round again (restarted). */
static long trig_chan_chunk(rdof_bl_t *bl, conn_t *c, trig_t *t, const rdof_bl_window_t *w)
{
    const uint64_t d = (uint64_t)t->d;
    uint64_t oldest = 0, next = 0;
    long filler = 0;
    const uint64_t *at = t->cs.at;
    const long got = chsrc_read(bl, &t->cs, t->sc, RDOF_BL_IQ_CHUNK / t->d + 1, &filler, &oldest, &next);
    if (got <= 0 && t->sc < oldest) { /* overwritten before it went: on from the oldest, the outputs between lost */
        if (t->fired && oldest > t->next_out)
            t->gaps += (long)((oldest - t->next_out + d - 1) / d);
        trig_restart(t, oldest);
        return -1;
    }
    if (got <= 0)
        return 0;
    if (t->fired && at[0] > t->next_out) /* instants missing before these: lost */
        t->gaps += (long)((at[0] - t->next_out) / d);
    const long idx0 = t->fired ? (long)((at[0] - t->out_sc0) / d) : 0;
    int nout = 0;
    for (long i = 0; i < got; i++) {
        t->sc = at[i] + 1, t->next_out = at[i] + d;
        if (t->fired && t->cs.fill[i] && at[i] >= t->out_sc0 && at[i] < t->end_sc)
            t->filled += (long)d;
        if (trig_out(bl, c, t, w, at[i], t->cs.y[2 * i], t->cs.y[2 * i + 1], &nout))
            return -1;
    }
    if (nout)
        trig_send(c, t, nout, idx0);
    return got * (long)d;
}

static void tick_trigger(rdof_bl_t *bl, conn_t *c, double now)
{
    trig_t *t = c->trig;
    rdof_bl_window_t w;
    get_window(bl, &w);
    if (t->track)
        track_snap(bl, t, &w);
    const uint64_t g = (uint64_t)(t->ntaps - 1) / 2, d = (uint64_t)t->d;
    /* twice the input since the last tick, so it catches up, at most 2 s of it: the lock is held (the DSP never
     * takes it; a second of a W12's input is some 40 ms of its core 0). Its ticks come up to 0.6 s apart: at most
     * 0.5 s a tick, an envelope 1 s back in a 2 s history fell off its end 0.8 s into a key-up (2026-11-30) */
    double dt = t->last_tick > 0 ? now - t->last_tick : 0.02;
    if (t->last_tick > 0 && dt > t->tick_max_s)
        t->tick_max_s = dt;
    t->last_tick = now;
    dt = dt < 0.02 ? 0.02 : dt > 1.0 ? 1.0 : dt;
    long budget = (long)(2 * dt * w.fs) + RDOF_BL_IQ_CHUNK;
    while (budget > 0) {
        if (t->fired && t->next_out - g >= t->end_sc) {
            uint64_t oldest = 0, next = 0;
            trig_span(bl, t, &oldest, &next);
            if (t->track) {
                track_done(bl, c, &w, trig_utc(bl, t->out_sc0, now, next, w.fs),
                           trig_utc(bl, t->trig_sc, now, next, w.fs));
                return;
            }
            const long samples = (long)((t->end_sc - t->out_sc0 + d - 1) / d);
            const long gaps = t->gaps + (t->filled + (long)d - 1) / (long)d; /* filler, in the channel's samples */
            char pp[256];
            put_ppm_at(pp, sizeof pp, &w, c->freq_hz);
            if (t->capture) { /* a capture's, the channel's rate its fs and freq its center */
                emit(bl, c,
                     "{\"done\":{\"freq\":%.1f,\"center\":%.1f,\"fs\":%.3f,\"fmt\":\"%s\",\"gain\":%.1f,%s,"
                     "\"corr_hz\":%.2f,\"t0\":%.6f,\"sc0\":0,\"seconds\":%.3f,\"samples\":%ld,\"overflows\":%ld,"
                     "\"gap_samples\":%ld,\"clip_pct\":0.000,\"pre_s\":%.3f,\"scale_db\":%.2f,\"channel\":true,"
                     "\"bw\":%.0f,\"wide_fs\":%.1f,\"wide_center\":%.1f,\"source\":\"rfg\"}}",
                     c->freq_hz, c->freq_hz, t->rate, t->cs16 ? "cs16" : "cf32", c->gain, pp, t->corr_hz,
                     trig_utc(bl, t->out_sc0, now, next, w.fs), samples / t->rate, samples, gaps ? 1L : 0L, gaps,
                     t->pre_s, w.iq_scale_db, t->bw, w.fs, w.center_hz);
                c->state = C_DONE;
                return;
            }
            emit(bl, c,
                 "{\"done\":{\"freq\":%.1f,\"center\":%.1f,\"fs\":%.3f,\"rate\":%.3f,\"wide_fs\":%.1f,"
                 "\"fmt\":\"%s\",\"bw\":%.0f,\"gain\":%.1f,%s,\"corr_hz\":%.2f,\"t0\":%.6f,\"trigger_time\":%.6f,"
                 "\"signal_start_sample\":%llu,\"trigger_sc\":%llu,\"level_db\":%.1f,\"floor_db\":%.1f,"
                 "\"snr_db\":%.1f,\"threshold_db\":%.1f,\"seconds\":%.3f,\"samples\":%ld,\"pre_s\":%.3f,"
                 "\"gap_samples\":%ld,\"overflows\":%ld,\"clip_pct\":%.3f,\"scale_db\":%.2f,\"source\":\"rfg\"}}",
                 c->freq_hz, w.center_hz, t->rate, t->rate, w.fs, t->cs16 ? "cs16" : "cf32", t->bw, c->gain, pp, t->corr_hz,
                 trig_utc(bl, t->out_sc0, now, next, w.fs), trig_utc(bl, t->trig_sc, now, next, w.fs),
                 (unsigned long long)((t->trig_sc - t->out_sc0) / d), (unsigned long long)t->trig_sc, t->level_db,
                 t->floor_db, t->level_db - t->floor_db, t->thr, samples / t->rate, samples,
                 (double)(t->trig_sc - t->out_sc0) / w.fs, gaps, gaps ? 1L : 0L,
                 t->inputs ? 100.0 * (double)t->clipped / (double)(2 * t->inputs) : 0.0, w.iq_scale_db);
            c->state = C_DONE;
            return;
        }
        if (!t->fired && now - t->started > t->timeout) {
            if (t->have_floor)
                fail(bl, c, "no_signal",
                     "nothing rose %.0f dB over the floor (%.1f dB) in %.0f s: the loudest 1 ms %.1f dB; fell behind "
                     "the history %ld times",
                     t->thr, t->floor_db, t->timeout, t->peak_db, t->behind);
            else
                fail(bl, c, "no_signal", "no samples to learn the floor from in %.0f s", t->timeout);
            return;
        }
        /* a chunk ends at most an interval (a line), and the done line after */
        const size_t frame = t->track || t->env ? 1024 : (size_t)(RDOF_BL_IQ_CHUNK / t->d + 2) * 8 + 160;
        if (t->fired && room(c) < frame) {
            t->out_waits++;
            return; /* the client is behind: later */
        }
        if (t->cs.h >= 0) {
            const long took = trig_chan_chunk(bl, c, t, &w);
            if (!took)
                return; /* not written yet */
            if (took > 0)
                budget -= took;
            continue;
        }
        uint64_t oldest = 0, next = 0;
        const long got = bl->p.iq_read(bl->p.ctx, t->port, t->sc, bl->iq, RDOF_BL_IQ_CHUNK, &oldest, &next);
        if (got > 0) {
            const int64_t ahead = (int64_t)(t->sc - oldest);
            if (t->slack_min < 0 || ahead < t->slack_min)
                t->slack_min = ahead;
        }
        if (got <= 0 && t->sc < oldest) { /* overwritten before it went: on from the oldest, the outputs between lost */
            if (!t->fired) {
                t->behind++;
                trig_restart(t, oldest + g);
                continue;
            }
            const uint64_t want = oldest + g, first = t->next_out - g;
            const uint64_t k = want > first ? (want - first + d - 1) / d : 0;
            t->gaps += (long)k;
            trig_restart(t, first + k * d);
            continue;
        }
        if (got <= 0)
            return; /* not written yet */
        budget -= got;
        if (t->fired && bl->p.iq_filled) { /* filler in the inputs of what it sends: a gap there */
            const uint64_t a = t->sc > t->out_sc0 ? t->sc : t->out_sc0, e = t->sc + (uint64_t)got;
            const uint64_t b = e < t->end_sc ? e : t->end_sc;
            if (b > a)
                t->filled += bl->p.iq_filled(bl->p.ctx, t->port, a, (long)(b - a));
        }
        const long idx0 = t->fired ? (long)((t->next_out - g - t->out_sc0) / d) : 0;
        /* the mixer in float (an ESP32's FPU has no double), its phase exact again each chunk */
        const double ph = fmod(t->step * (double)t->sc, 2 * M_PI);
        float pr = (float)cos(ph), pq = (float)sin(ph);
        const float rr = (float)cos(t->step), rq = (float)sin(t->step);
        const float k127 = 1.0f / 127;
        int nout = 0;
        bool restarted = false;
        /* the state in locals, kept in registers (through t, each store made the compiler reload them) */
        const int nt = t->ntaps, h = (nt - 1) / 2;
        const float *taps = t->taps;
        float *dl = t->dl;
        const int8_t *iq = bl->iq;
        int di = t->di;
        uint64_t next_out = t->next_out;
        const uint64_t sc0 = t->sc;
        long clipped = 0; /* counted in the mixer's loop, where the inputs are loaded anyway: a loop of its own was a
                           * tenth of a trigger's time on a W12 */
        t->clip_prev = 0;
        for (long i = 0; i < got;) {
            /* the inputs up to the next output's, mixed into the delay line */
            const long stop = next_out >= sc0 + (uint64_t)i && next_out < sc0 + (uint64_t)got
                                  ? (long)(next_out - sc0) + 1 : got;
            for (; i < stop; i++) {
                const int8_t vi = iq[2 * i], vq = iq[2 * i + 1];
                clipped += ((uint8_t)(vi + 126) >= 253) + ((uint8_t)(vq + 126) >= 253); /* +-127 or -128 */
                const float xi = vi * k127, xq = vq * k127;
                float *a = dl + 2 * di, *b = a + 2 * nt;
                a[0] = b[0] = xi * pr - xq * pq;
                a[1] = b[1] = xi * pq + xq * pr;
                const float npr = pr * rr - pq * rq;
                pq = pr * rq + pq * rr, pr = npr;
                if (++di == nt)
                    di = 0;
            }
            if (sc0 + (uint64_t)(i - 1) != next_out)
                continue;
            next_out += d;
            float yi, yq;
            trig_fir(taps, dl + 2 * di, h, &yi, &yq); /* oldest to newest */
            t->di = di, t->next_out = next_out;
            t->clip_now = clipped;
            if (trig_out(bl, c, t, &w, sc0 + (uint64_t)(i - 1) - g, yi, yq, &nout)) {
                restarted = true;
                break;
            }
        }
        if (!restarted)
            t->di = di, t->next_out = next_out;
        if (restarted)
            continue;
        if (t->fired)
            t->inputs += got, t->clipped += clipped;
        t->sc += (uint64_t)got;
        if (nout)
            trig_send(c, t, nout, idx0);
    }
}

void rdof_bl_tick(rdof_bl_t *bl, double now)
{
    lock(bl);
    if (bl->tn[0].ms_until > 0 && now >= bl->tn[0].ms_until) /* the responder's time is up: the settings again */
        tune_end(bl, 1, now);
    tick_tune(bl, now);
    tick_waits(bl, now);
    tick_bursts(bl, now);
    tick_ipgw(bl, now);
    for (int i = 0; i < RDOF_BL_CONNS; i++) {
        conn_t *c = &bl->c[i];
        if (c->state == C_ACTIVE && c->op == OP_CAPTURE)
            tick_capture(bl, c, now);
        else if (c->state == C_ACTIVE && c->op == OP_RAW)
            tick_raw(bl, c, now);
        else if (c->state == C_ACTIVE && c->op == OP_MEASURE)
            tick_measure(bl, c, now);
        else if (c->state == C_ACTIVE && c->op == OP_TRIGGER)
            tick_trigger(bl, c, now);
        else if (c->state == C_ACTIVE && c->op == OP_BURSTS && c->ex) {
            if (c->raw_b)
                tick_bursts_raw(bl, c, now);
            else
                tick_trigger(bl, c, now);
            env_tick(bl, c, now, false);
        }
        else if (c->state == C_ACTIVE && c->op == OP_RUN && c->job && c->wait == W_NONE)
            tick_run(bl, c, i, now);
        else if (c->state == C_ACTIVE && c->op == OP_TX && c->stx)
            tick_tx(bl, c, now);
        else if (c->state == C_ACTIVE && c->op == OP_RX && c->srx)
            tick_rx(bl, c, now);
        else if (c->state == C_ACTIVE && c->op == OP_SESSION && c->ends > 0 && now >= c->ends && c->sess >= 0)
            session_end(bl, c->sess, "max_s", now);
        else if (c->state == C_LINE && now - c->opened > 30.0)
            fail(bl, c, "bad_request", "no request in 30 s");
        if (c->state == C_DONE && (c->op == OP_BURSTS || c->op == OP_LISTEN || c->op == OP_CAPTURE ||
                                   c->op == OP_TRIGGER || c->op == OP_RX)) {
            if (c->op == OP_CAPTURE || c->op == OP_TRIGGER || c->op == OP_RX)
                bl->n_iq--;
            else
                bl->n_bursts--;
            if (c->op == OP_BURSTS && c->ex)
                bl->n_iq--;
            c->op = OP_NONE; /* counted out once */
        }
        if (c->state == C_DONE && c->job)
            job_end(bl, c);
        for (int p = 1; p <= 2; p++)
            if (c->state == C_DONE && bl->tn[p - 1].conn == i) /* a trigger's or rx's own tune ends with it */
                tune_end(bl, p, now);
        if (c->state == C_DONE && (c->stx || c->srx))
            sig_end(bl, c);
    }
    if (bl->p.ppm_hold)
        for (int i = 0; i < RDOF_BL_CONNS; i++) {
            const conn_t *c = &bl->c[i];
            if (c->state == C_ACTIVE && (c->op == OP_CAPTURE || c->op == OP_TRIGGER || c->op == OP_RX ||
                                         c->op == OP_BURSTS || c->op == OP_LISTEN || c->op == OP_TX ||
                                         (c->op == OP_RUN && c->job))) {
                bl->p.ppm_hold(bl->p.ctx);
                break;
            }
        }
    unlock(bl);
}

/* ── I/Q formats ──────────────────────────────────────────────────────────── */

int rdof_bl_iq_convert(const float *iq, int n, int fmt, float k, uint8_t *out)
{
    if (fmt == RDOF_BL_IQ_CF32) {
        memcpy(out, iq, (size_t)n * 8);
        return 0;
    }
    int clipped = 0;
    const float scale = fmt == RDOF_BL_IQ_CS16 ? 32767.0f : 127.0f, g = fmt == RDOF_BL_IQ_CS16 ? scale : scale * k;
    for (int i = 0; i < 2 * n; i++) {
        float x = iq[i] * g;
        if (x > scale) {
            x = scale;
            clipped++;
        } else if (x < -scale) {
            x = -scale;
            clipped++;
        }
        const int q = rdof_bl_round(x); /* lrintf cost a W12 a tenth of a core (lr2021-iq.md R2.37) */
        if (fmt == RDOF_BL_IQ_CS16) {
            out[2 * (size_t)i] = (uint8_t)(uint16_t)(int16_t)q; /* little-endian */
            out[2 * (size_t)i + 1] = (uint8_t)((uint16_t)(int16_t)q >> 8);
        } else
            out[i] = (uint8_t)(fmt == RDOF_BL_IQ_CU8 ? q + 128 : (int8_t)q);
    }
    return clipped;
}

double rdof_bl_iq_scale_db(int fmt, float k)
{
    return (fmt == RDOF_BL_IQ_CS8 || fmt == RDOF_BL_IQ_CU8) && k > 0 ? 20.0 * log10(k) : 0.0;
}

/* ── filler in a history ──────────────────────────────────────────────────── */

void rdof_bl_fills_reset(rdof_bl_fills_t *f) { memset(f, 0, sizeof *f); }

void rdof_bl_fills_note(rdof_bl_fills_t *f, uint64_t sc, long n)
{
    if (n <= 0)
        return;
    if (f->count) {
        const int last = (f->head + f->count - 1) % RDOF_BL_FILLS;
        if (f->from[last] + f->n[last] == sc && f->n[last] <= UINT32_MAX - (uint64_t)n) {
            f->n[last] += (uint32_t)n;
            return;
        }
    }
    if (f->count == RDOF_BL_FILLS) { /* no room: the oldest goes */
        f->head = (f->head + 1) % RDOF_BL_FILLS;
        f->count--;
    }
    const int i = (f->head + f->count) % RDOF_BL_FILLS;
    f->from[i] = sc;
    f->n[i] = (uint64_t)n > UINT32_MAX ? UINT32_MAX : (uint32_t)n; /* not (long)UINT32_MAX: -1 where long is 32 bits */
    f->count++;
}

long rdof_bl_fills_count(const rdof_bl_fills_t *f, uint64_t sc, long n)
{
    if (n <= 0)
        return 0;
    const uint64_t end = sc + (uint64_t)n;
    long k = 0;
    for (int j = 0; j < f->count; j++) {
        const int i = (f->head + j) % RDOF_BL_FILLS;
        const uint64_t a = f->from[i] > sc ? f->from[i] : sc, e = f->from[i] + f->n[i];
        const uint64_t b = e < end ? e : end;
        if (b > a)
            k += (long)(b - a);
    }
    return k;
}

/* ── the history ring ─────────────────────────────────────────────────────── */

bool rdof_bl_ring_init(rdof_bl_ring_t *r, long n)
{
    r->buf = RDOF_BL_CALLOC((size_t)n, 2); /* zeros: a ring only skipped reads as filler */
    r->n = r->buf ? n : 0;
    r->w = 0;
    r->scale = 1.0f;
    rdof_bl_fills_reset(&r->fills);
    return r->buf != NULL;
}

void rdof_bl_ring_mark_filler(rdof_bl_ring_t *r, long n)
{
    if (n > 0 && (uint64_t)n <= r->w)
        rdof_bl_fills_note(&r->fills, r->w - (uint64_t)n, n);
}

void rdof_bl_ring_skip(rdof_bl_ring_t *r, long n)
{
    if (!r->buf || n <= 0)
        return;
    __atomic_store_n(&r->w, r->w + (uint64_t)n, __ATOMIC_RELEASE);
    rdof_bl_ring_mark_filler(r, n);
}

long rdof_bl_ring_filled(const rdof_bl_ring_t *r, uint64_t sc, long n) { return rdof_bl_fills_count(&r->fills, sc, n); }

void rdof_bl_ring_free(rdof_bl_ring_t *r)
{
    free(r->buf);
    r->buf = NULL;
    r->n = 0;
}

static inline int8_t sat8(float x, float k)
{
    float v = x * k;
    v = v > 127.0f ? 127.0f : v < -128.0f ? -128.0f : v;
    /* to the nearest, ties to even, as lrintf without its call (a PlutoSDR spent a fifth of a core on it): adding
     * 1.5 * 2^23 leaves no fraction */
    return (int8_t)(int)((v + 12582912.0f) - 12582912.0f);
}

void rdof_bl_ring_put(rdof_bl_ring_t *r, const float *iq, long n, long *clipped)
{
    if (!r->buf)
        return;
    long k = (long)(r->w % (uint64_t)r->n);
    long clip = 0;
    const float g = 127.0f * r->scale;
    for (long i = 0; i < n;) { /* up to the ring's end, then from its start */
        const long m = n - i < r->n - k ? n - i : r->n - k;
        int8_t *o = r->buf + 2 * k;
        const float *x = iq + 2 * i;
        for (long j = 0; j < 2 * m; j++) {
            o[j] = sat8(x[j], g);
            clip += o[j] == 127 || o[j] == -128;
        }
        i += m, k += m;
        if (k == r->n)
            k = 0;
    }
    __atomic_store_n(&r->w, r->w + (uint64_t)n, __ATOMIC_RELEASE);
    if (clipped)
        *clipped += clip;
}

long rdof_bl_ring_read(const rdof_bl_ring_t *r, uint64_t sc, int8_t *out, long n, uint64_t *oldest, uint64_t *next)
{
    const uint64_t w = __atomic_load_n(&r->w, __ATOMIC_ACQUIRE);
    /* a margin of a tenth of the ring: the writer may be filling it while this copies */
    const uint64_t keep = r->n > 10 ? (uint64_t)(r->n - r->n / 10) : 0;
    const uint64_t old = w > keep ? w - keep : 0;
    if (oldest)
        *oldest = old;
    if (next)
        *next = w;
    if (!r->buf || n <= 0 || sc < old || sc >= w)
        return 0;
    if ((uint64_t)n > w - sc)
        n = (long)(w - sc);
    long k = (long)(sc % (uint64_t)r->n);
    for (long i = 0; i < n; i++) {
        out[2 * i] = r->buf[2 * k], out[2 * i + 1] = r->buf[2 * k + 1];
        if (++k == r->n)
            k = 0;
    }
    return n;
}

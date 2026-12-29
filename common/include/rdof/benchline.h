// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The bench's line protocol (docs/spec/bench-api.md section 14): the bench daemon's protocol, one JSON request line a
 * connection and JSON lines back, served by the gateway. This is the engine: connections, sessions, claims, the modem
 * queue, the burst fan-out and the capture streams. It owns no socket and no thread: the server (benchnet.h, or a
 * test) hands it each connection's bytes and sends what it gives back; the receiver feeds it bursts; the platform
 * answers its questions through rdof_bl_platform_t. Every call takes the engine's lock, so the server, the receiver
 * and the modem's thread may call it from their own threads. The platform's hooks run with that lock held: a hook
 * must not wait for a lock that a caller holds while it calls in (a receiver's, around rdof_bl_burst), or the two
 * deadlock.
 *
 * Portable C (POSIX threads for the lock).
 */
#ifndef RDOF_BENCHLINE_H
#define RDOF_BENCHLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rdof/keylead.h"
#include "rdof/sigmode.h"
#include "rdof/txpower.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RDOF_BL_PORT 7373
#ifdef ESP_PLATFORM
#define RDOF_BL_CONNS 8
#define RDOF_BL_SESSIONS 8
#else /* a Linux box: several test runs share it, each with a session, a capture, bursts and a job open */
#define RDOF_BL_CONNS 32
#define RDOF_BL_SESSIONS 16
#endif
#define RDOF_BL_FREQS 24       /* frequencies the bench lists: receiver channels and TX */
#define RDOF_BL_TX_BANDS 8     /* bands the bench may transmit in */
#define RDOF_BL_CLAIMS 8       /* frequencies one session may claim */
#define RDOF_BL_LINE 4096      /* a request line, at first */
#define RDOF_BL_LINE_MAX 196608 /* a request line at most (a run's job carries its AMBE file) */
#define RDOF_BL_BURSTQ 256     /* bursts between the receiver and the connections */
#define RDOF_BL_OUT 16384      /* a connection's output buffer */
#define RDOF_BL_OUT_IQ 262144  /* a capture's */
#define RDOF_BL_IQ_CHUNK 8192  /* samples a capture frame */

/* The engine's small buffers (request lines, a listener's frames): on an ESP32 in PSRAM when there is some, since
 * malloc keeps blocks this small in internal RAM, the scarce one. */
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define RDOF_BL_MALLOC(n) heap_caps_malloc_prefer((n), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT)
#define RDOF_BL_CALLOC(n, size) \
    heap_caps_calloc_prefer((n), (size), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT)
#define RDOF_BL_REALLOC(p, n) \
    heap_caps_realloc_prefer((p), (n), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT)
/* A hot loop's few KB: internal RAM only while RDOF_BL_INTERNAL_RESERVE stays free after it, as the DSP's buffers
 * (esp_idf/main/sdr.c), else PSRAM (through the cache both cores share). Wi-Fi, lwIP and the tasks need the rest: a
 * W12 has 12-15 KB free, and a job that took its filter from it dipped under 8 KB. */
#include "sdkconfig.h"
#ifdef CONFIG_RDOF_SDR_INTERNAL_RESERVE_KB
#define RDOF_BL_INTERNAL_RESERVE ((size_t)CONFIG_RDOF_SDR_INTERNAL_RESERVE_KB * 1024)
#else
#define RDOF_BL_INTERNAL_RESERVE ((size_t)40 * 1024)
#endif
static inline void *rdof_bl_malloc_fast(size_t n)
{
    void *p = NULL;
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > n + RDOF_BL_INTERNAL_RESERVE)
        p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
}
#define RDOF_BL_MALLOC_FAST(n) rdof_bl_malloc_fast(n)
/* A trigger's output at most (its whole capture where it fits): 10.9 s of cs16 at 48 kS/s, which makes 192 KB/s. A
 * W12 at 384 kS/s sent 40-150 KB/s over its Wi-Fi: at 1 MB a 15 s trigger lost its last seconds. 2 MB is the largest
 * block a W12 has free in PSRAM; less is taken where it isn't. */
#define RDOF_BL_OUT_TRIG 2097152
#else
#define RDOF_BL_OUT_TRIG 4194304
#define RDOF_BL_MALLOC(n) malloc(n)
#define RDOF_BL_CALLOC(n, size) calloc((n), (size))
#define RDOF_BL_MALLOC_FAST(n) malloc(n)
#define RDOF_BL_REALLOC(p, n) realloc((p), (n))
#endif

enum {
    RDOF_BL_CAP_RX = 1,     /* in the receiver's window */
    RDOF_BL_CAP_DMR = 2,    /* a receiver channel decodes DMR there */
    RDOF_BL_CAP_IQ = 4,     /* in the I/Q captures */
    RDOF_BL_CAP_TX = 8,     /* the bench may transmit there (bench.tx) */
};

/* A frequency the bench lists. Receiver channels come first, in the receiver's order (ch is their index). */
/* A raw capture, ready: n samples at fs, the first at UTC t0; those at the rails; the ADC's full scale, in counts.
 * rx_port: the receive port they're from (0: the one asked); gain_db: the gain that port had, as the device reported
 * it (NAN: not known, the one asked stands); peak: the largest I or Q, in counts (0: not measured). */
typedef struct {
    long n, clipped;
    double fs, t0, full_scale, center_hz;
    int bits;
    int rx_port;
    double gain_db;
    long peak;
} rdof_bl_raw_t;

typedef struct {
    double freq_hz;
    int ch;              /* the receiver channel, -1: none (a TX-only frequency) */
    char id[16];         /* the channel's name, "" none */
    unsigned caps;
    int rx_port;         /* the receive port its channel hears on (0 or 1: the receiver's own; a TX frequency's is 0) */
} rdof_bl_freq_t;

typedef struct {
    bool running;        /* the receiver runs */
    double center_hz, fs, lo_hz, hi_hz, gain_db, dc_guard_hz;
    double ppm;          /* the crystal's error as best known (ppm, positive: fast) */
    /* What's left of it in the stream's samples, the chip's corrections taken out: in its LO and its sample clock
     * (ppm, positive: fast). A carrier truly at f shows at rdof_bl_seen_hz; rx and trigger tune there. */
    double lo_ppm, fs_ppm;
    const char *ppm_source; /* where ppm came from ("clock", "afc", "table", "kept", "setting"); NULL: not known */
    /* How far ppm may be off (ppm; 0: not known) and what it was timed against ("pps", "ntp", "radios"; NULL: none).
     * The reports give it at their frequency as freq_tol_hz, so a client knows how far to trust a frequency or cfo. */
    double ppm_tol;
    const char *ppm_ref;
    bool ppm_trusted;    /* ppm is the sample clock's, timed long enough to be used as measured */
    bool ppm_held;       /* held for a measurement (ppm_hold): changes wait until it ends */
    bool ppm_settled;    /* the board has warmed: the die temperature the crystal follows has settled */
    bool die_known;      /* die_c: the chip's die temperature (C), which the crystal follows */
    double die_c;
    double tx_lo_hz, tx_hi_hz; /* where the transmitter tunes now (one synthesizer, a fixed TX LO); 0, 0: anywhere it can */
    double tx_fs;        /* the transmit stream's rate (S/s; 0: not given): an iq job's rate divides it */
    double tx_reach_hz;  /* how far from its LO the transmitter sends (Hz; 0: not given): a span of carriers fits in twice it */
    double iq_scale_db;  /* the captures' cs8 full scale under the ADC's (the ring's scale, in dB; 0: the same) */
    /* The receive ports the receiver hears on now, sharing the center and the rate (0 or 1: its own port alone). Port
     * 2's gain and AGC are gain2_db and agc2; agc is port 1's. taps_free, taps2_free: channels a tune can still point
     * on each port, where taps_known. mode: how the front end feeds them ("software", "fpga"; NULL: not said). */
    int ports;
    double gain2_db;
    bool agc, agc2;
    bool taps_known;
    int taps_free, taps2_free;
    const char *mode;
    /* ports_max: the ports a port-1 tune's "ports" can switch the front end to (0: ports, no switch). ports_tuned: it
     * hears on both for a tune now, and that tune's end takes it back to one. no_wide: no wideband history now
     * (iq_read answers nothing); the ops take a channel's own outputs (ch_open). */
    int ports_max;
    bool ports_tuned, no_wide;
    /* tx_ports: the transmit ports a job's "tx_port" picks from (0 or 1: the transmitter's own alone) */
    int tx_ports;
} rdof_bl_window_t;

/* The transmit stream's health since the platform started (tx_health): zeros the device sent in place of samples
 * that came late (seconds, and how many times), times the device ran dry (the stream went out later from then on),
 * losses let go (the stream fell behind for good: everything after would have gone out as zeros), and how long ago
 * the last zeros went (NAN: never). Counts only grow. */
typedef struct {
    double zeros_s;
    long gaps, dry, slips;
    double last_zeros_ago_s;
} rdof_bl_txhealth_t;

/* Where a carrier truly at f shows in the window's samples: Hz from the center as they count it. */
static inline double rdof_bl_seen_hz(const rdof_bl_window_t *w, double f)
{
    return (f - w->center_hz * (1.0 + w->lo_ppm * 1e-6)) / (1.0 + w->fs_ppm * 1e-6);
}

#define RDOF_BL_VOICE_SYNC 0xF0 /* RDOF_DT_VOICE_SYNC */
#define RDOF_BL_VOICE 0xF1      /* RDOF_DT_VOICE */

/* A burst the receiver heard (the platform's burst, in plain terms). */
typedef struct {
    int ch;              /* receiver channel */
    double t;            /* UTC seconds at the burst's start */
    int64_t pos48;       /* the channel's 48 kS/s sample at its start */
    int lag48;           /* how far pos48 (and t) run past the first symbol's center in the channel's samples: the
                          * demodulator's filter (RDOF_DEMOD_LAG). The envelope and the ramp take it off. */
    float cfo_hz;        /* the carrier from the channel's true frequency (Hz): the platform's AFC, its demod's offset and
                          * its crystal correction together */
    float dev_hz, level_dbfs;
    uint8_t dt;          /* data type 0-11, RDOF_BL_VOICE_SYNC (A), RDOF_BL_VOICE (B-F), as rdof_burst_t */
    int8_t n, slot, family, cc, sync_errors;
    uint8_t raw[33];
    bool has_cach;       /* BS sync: cach is the CACH heard before it */
    uint8_t cach[3];     /* 24 bits in air order, the first in bit 7 of cach[0] */
} rdof_bl_burst_t;

/* A duplex repeater job's setup (bench_repeater). */
typedef struct {
    uint32_t rx_hz, tx_hz;
    int cc;
    rdof_bench_power_t power;
    double hang_s, call_hang_s; /* T_MSInactiv, T_CallHt */
    unsigned slots;             /* bit 1: slot 1, bit 2: slot 2 */
    int mode;                   /* RDOF_MODE_DMR, or RDOF_MODE_P25 / _NXDN / _DSTAR / _YSF where rpt_modes has it
                                   (rdof/mmdvm.h); D-STAR or YSF with rx == tx: a parrot */
} rdof_bl_rpt_cfg_t;

/* A P25, NXDN or D-STAR repeater's events: RDOF_BL_RPT_FRAME for a frame heard (duid, nac, rssi; D-STAR's command
 * and bytes in cmd, frame), RDOF_BL_RPT_LOST (slot 0), RDOF_BL_RPT_KEY. */
enum { RDOF_BL_RPT_HEARD = 1, RDOF_BL_RPT_LOST, RDOF_BL_RPT_KEY, RDOF_BL_RPT_FRAME };

/* An outbound job's setup (bench_tx outbound): a BS downlink keyed for seconds. */
typedef struct {
    uint32_t freq_hz;
    int cc;
    rdof_bench_power_t power;
    double seconds;
} rdof_bl_ob_cfg_t;

/* An outbound job's slot clock, as the platform has it now. Slot k (the modem's count) starts its CACH at TX sample
 * base + k * slot; even k is TS1. Each slot's burst is queued ahead of its air time: next is the slot to queue. */
typedef struct {
    bool keyed;                 /* the key-up's first slot is queued */
    long first;                 /* the key-up's first slot, -1 none yet */
    long next;
    int64_t base;               /* TX samples at rate */
    double slot, rate;          /* samples a slot (1440 at 48 kS/s), TX samples a second */
    int sync_off;               /* from a slot's start to its burst's sync center, samples (CACH and 65.5 symbols) */
    long skips;                 /* the slot clock jumped (it fell behind): last_from to last_to was the last */
    long last_from, last_to;
    bool on_air;                /* the transmitter is sending the key-up: map_pos and map_t hold */
    int64_t map_pos;            /* TX sample map_pos goes out at UTC map_t */
    double map_t;
    double ppm;                 /* the transmitter's crystal error, not in the map (0 unknown) */
} rdof_bl_ob_state_t;

/* What a repeater job's repeater heard or did. */
typedef struct {
    int kind;
    double t;                   /* UTC, 0: when the engine takes it */
    int slot, rssi;
    uint8_t control;            /* heard: the MMDVM control byte */
    uint8_t burst[33];
    bool keyed;                 /* key */
    int duid, nac;              /* frame (P25; -1: none) */
    uint8_t cmd;                /* frame (D-STAR, YSF): RDOF_MMDVM_DSTAR_HEADER, _DATA, _EOT or RDOF_MMDVM_YSF_DATA, and its
                                   bytes as the modem gave them (YSF: tag, 120) */
    uint8_t frame_len;
    uint8_t frame[121];
} rdof_bl_rpt_ev_t;

/* A retune of the receiver (the tune op; a trigger or rx outside the window): what changes, the rest as it is. */
#define RDOF_BL_TAPS 8              /* taps a tune may ask for (the platform may refuse more) */
#define RDOF_BL_TUNE_AUTO (-1e9)    /* gain_db: the settings' */
typedef struct {
    double center_hz;               /* 0: the settings' plan ("auto"), NAN: as it is */
    double gain_db;                 /* RDOF_BL_TUNE_AUTO: the settings', NAN: as it is */
    double taps_hz[RDOF_BL_TAPS];   /* receiver channels at any frequency in the window */
    int ntaps;                      /* -1: as they are */
    /* The receive port it's for (0 or 1: the receiver's own). Port 2 shares port 1's center: its tune sets its taps and
     * its gain only (center_hz NAN). keep_center: the other port is in use, so the center stays where it is; a tune
     * that needs it moved is refused ("busy"). */
    int rx_port;
    bool keep_center;
    /* Port 1's: the ports the receiver hears on after it (2: both, 1: its own alone; 0: as it is). The engine asks for
     * a switch only with nothing else on the receiver. */
    int ports;
} rdof_bl_tune_t;

/* A channel's output instant (rdof_bl_platform_t.ch_read): the wideband sample it stands for, its I/Q in the
 * history's units (a cs8 sample over 127), the wideband offset from the window's center its channelizer mixed to
 * 0 Hz (the receiver's AFC moves it), and whether it's filler (the channelizer's output lost, zeros kept the
 * count). */
typedef struct rdof_bl_chs {
    uint64_t sc;
    float i, q;
    float nco_hz;
    bool filler;
} rdof_bl_chs_t;

typedef struct {
    /* What the bench is: kind ("rdofradio", "esp32s3-gateway"), name, version. */
    void (*device)(void *ctx, char *kind, size_t kcap, char *name, size_t ncap, char *version, size_t vcap);
    void (*window)(void *ctx, rdof_bl_window_t *w);
    /* The listed frequencies: how many it wrote. */
    int (*freqs)(void *ctx, rdof_bl_freq_t *out, int max);
    /* Where the bench may also transmit (optional): bands, each low, high in Hz; how many it wrote. A frequency in
     * one is a transmit frequency as a listed one with RDOF_BL_CAP_TX is. */
    int (*tx_bands)(void *ctx, double (*out)[2], int max);
    /* The wideband history of receive port rx_port (1, or 2 up to the window's ports), cs8: samples [sc, sc + n) into
     * out (2n bytes). Returns how many it copied from sc on (0: none yet). *oldest: the oldest sample kept; *next: the
     * next one the receiver will write. The ports count their samples together. NULL: no captures. */
    long (*iq_read)(void *ctx, int rx_port, uint64_t sc, int8_t *out, long n, uint64_t *oldest, uint64_t *next);
    /* How many of the history's samples [sc, sc + n) are filler (optional): zeros the receiver put where the front
     * end lost samples, so its count kept real time (rdof_bl_fills_t). A capture counts them in gap_samples. */
    long (*iq_filled)(void *ctx, int rx_port, uint64_t sc, long n);
    /* A capture is open: keep the history warm (optional). */
    void (*iq_warm)(void *ctx);
    /* A channel's own outputs (optional): a channelizer's (an FPGA's, or the receiver's own), one output instant
     * every round(fs / 48000) wideband samples. Where there's no wideband history (iq_read NULL) the bench's I/Q ops
     * (capture, trigger, track, rx) read them in place of it; with ch_any, an rx reads them even where there is one
     * (no channel to cut from the history on the bench's core). ch_open: the channel freq_hz is in (off_hz: where a
     * carrier truly at freq_hz shows, offset from the window's center), its recent outputs kept (as the wideband
     * history is: an op's pre-roll and floor from before it), `seconds` of it needed: a handle, or -1 (no channel
     * there, or no room); *bw_hz comes in as the passband wanted and goes out as the channel's around freq_hz.
     * ch_read: its instants from wideband sample sc on, up to n (0: none yet). *oldest: the first kept; *next: the
     * next to come. */
    int (*ch_open)(void *ctx, double freq_hz, double off_hz, double seconds, double *bw_hz);
    /* Optional: as ch_open, among receive port 2's channels (its taps) where ch_open looks among port 1's; its
     * handle goes to ch_read and ch_close as theirs. NULL: an op on port 2 has no channel to read. */
    int (*ch_open2)(void *ctx, double freq_hz, double off_hz, double seconds, double *bw_hz);
    long (*ch_read)(void *ctx, int h, uint64_t sc, rdof_bl_chs_t *out, long n, uint64_t *oldest, uint64_t *next);
    void (*ch_close)(void *ctx, int h);
    /* Optional, beside ch_read: its instants from wideband sample sc on as one even run, up to n: I then Q straight
     * into iq (history units), the first's wideband sample *sc0, each *step after the last, all at channelizer offset
     * *nco_hz (a change ends the run); *filler how many are filler, and only when there are any fill[] marks which.
     * Returns as ch_read. A struct an instant cost a W12's core 0 a fifth of an FM receiver's time. */
    long (*ch_read_run)(void *ctx, int h, uint64_t sc, float *iq, bool *fill, long n, uint64_t *sc0, uint32_t *step,
                        float *nco_hz, long *filler, uint64_t *oldest, uint64_t *next);
    /* This task's run time in us, wrapping (optional: else the thread's CPU clock): an rx job's done record splits
     * its CPU time by part (cpu_s). */
    uint32_t (*cpu_us)(void *ctx);
    /* ch_open opens a channel anywhere in the window, made from then on (no outputs from before it): an rx, which
     * needs none, takes it over the history. */
    bool ch_any;
    /* A measurement or a transmission is running (optional): called each tick while one is, so the platform holds
     * its frequency correction where it is (no chip move, no new estimate in the window) until they all end, a
     * frequency read over seconds showing no step that isn't the signal's. The platform bounds how long. */
    void (*ppm_hold)(void *ctx);
    /* UTC now, and of a wideband sample (optional: then the server's clock). */
    double (*utc)(void *ctx);
    double (*sc_utc)(void *ctx, uint64_t sc);
    /* The receiver's counters for status (optional): seconds running, overflows, ADC clipping (%), chunks the DSP
     * skipped, bursts the decoder dropped. */
    void (*rx_stats)(void *ctx, double *seconds, long *overflows, double *clip_pct, long *dsp_skipped, long *dropped);
    /* Whether the bench can transmit at all (its build, its front end, bench.tx): NULL yes, else why not. */
    const char *(*can_tx)(void *ctx);
    /* Optional: the transmit limits, info's "tx" (NULL hook: "tx": null): the longest key-up in seconds, the most
     * power at the antenna in dBm (NAN: none set), the highest RF level 0-255 (-1: none, a dBm limit or an SDR's
     * --tx-power instead). A job whose seconds are longer is refused before it starts. */
    void (*tx_limits)(void *ctx, double *max_key_s, double *max_dbm, int *power);
    /* Optional: the transmit stream's health (rdof_bl_txhealth_t). A key's end record has its "tx_fault" (what changed
     * over the key) and status its "transmitter" from it; NULL or false (this front end doesn't keep them): neither
     * is known ("tx_fault" left out, "transmitter": null). */
    bool (*tx_health)(void *ctx, rdof_bl_txhealth_t *h);
    void *ctx;
    /* Transmit jobs (NULL: none), called from the engine's thread with its lock held. tx_open: take the transmitter
     * for a job on freq_hz at the job's power (bench_tx --power-dbm, or the older --power 0-255: the platform says in
     * why, a note, how it applied it; why "" none) (setting it up may take a while); false with why when it can't. as_built: the bursts
     * go out as the job built them (its headers, terminators, late entry, a family other than MS), not through a path
     * that frames a call itself (a router's transmitter). tx_space: bursts it
     * takes now (0: not yet), -1 when it failed (why). tx_push: a burst (its MMDVM DMR_DATA control byte).
     * tx_unkey: the key-up ends after what was pushed. tx_idle: everything pushed went out and it's unkeyed.
     * tx_close: the job is over (or cancelled): give the transmitter back. */
    bool (*tx_open)(void *ctx, uint32_t freq_hz, int cc, rdof_bench_power_t power, bool as_built, char *why,
                    size_t cap);
    /* Optional: the transmit port (1, 2; the window's tx_ports) the next tx_open, sig_open or ob_open keys on, set
     * just before each. NULL hook: port 1 alone. */
    void (*tx_port)(void *ctx, int port);
    /* Optional: how the open bench_tx job's bursts are keyed in simplex, set once before its first push: held, one
     * carrier through a call, or each burst its own key-up. Without it (the ipgw op's packets, a NULL hook) the
     * transmitter keys them its own way. */
    void (*tx_hold)(void *ctx, bool held);
    int (*tx_space)(void *ctx, char *why, size_t cap);
    void (*tx_push)(void *ctx, uint8_t control, const uint8_t burst[33]);
    void (*tx_unkey)(void *ctx);
    bool (*tx_idle)(void *ctx);
    void (*tx_close)(void *ctx);
    /* Optional: the job's next measurement frame (rdof_benchtx_next_event): its length, 0 with none. */
    size_t (*tx_event)(void *ctx, char *out, size_t cap);
    /* Optional: the bursts pushed from now on go out hz from the job's frequency (a carrier offset, bench_tx's
     * --offset-hz and --offset-sweep; the claim, lease and plan stay on the frequency): NULL, or why not. NULL hook:
     * a job with an offset is unsupported here. */
    const char *(*tx_offset)(void *ctx, double hz);
    /* Optional: the next burst pushed is a voice key-up's first, and the transmitter sends lead (rdof/keylead.h)
     * before it: NULL with the modeled time from the key-up to that burst's sync center in *key_to_sync_s, or why
     * not. NULL hook: a job with a lead is unsupported here. */
    const char *(*tx_lead)(void *ctx, const rdof_keylead_t *lead, double *key_to_sync_s);
    /* Duplex repeater jobs (bench_repeater; NULL: none), as the transmit jobs: rpt_open takes the transmitter for a
     * repeater on cfg (setting it up may take a while); false with why when it can't. rpt_state: 1 it repeats, 0 not
     * yet, -1 it failed (why). rpt_event: the next thing it heard or did (false: none). rpt_wake: a burst into its
     * receive path as if heard (an idle beacon's BS_Dwn_Act). rpt_close: the job is over: the transmitter back. */
    bool (*rpt_open)(void *ctx, const rdof_bl_rpt_cfg_t *cfg, char *why, size_t cap);
    int (*rpt_state)(void *ctx, char *why, size_t cap);
    bool (*rpt_event)(void *ctx, rdof_bl_rpt_ev_t *ev);
    void (*rpt_wake)(void *ctx, uint8_t control, const uint8_t burst[33]);
    void (*rpt_close)(void *ctx);
    /* Optional, for transmit jobs: NULL when the path sends a burst family (rdof_family_t) as built, else why not (a
     * path that frames the bursts again). Asked before anything keys. NULL hook: every family goes as built. */
    const char *(*tx_why_family)(void *ctx, int family);
    /* Outbound jobs (bench_tx outbound; NULL: none), as the repeater jobs: ob_open takes the SDR modem itself (never
     * through a router) and keys a BS downlink on cfg; false with why. ob_state: 1 keyed, 0 not yet, -1 failed (why),
     * 2 unkeyed after ob_unkey; *s the slot clock. ob_unkey: the key-up ends after the slot being queued. ob_close:
     * the modem back to whoever had it. */
    bool (*ob_open)(void *ctx, const rdof_bl_ob_cfg_t *cfg, char *why, size_t cap);
    int (*ob_state)(void *ctx, rdof_bl_ob_state_t *s, char *why, size_t cap);
    void (*ob_unkey)(void *ctx);
    void (*ob_close)(void *ctx);
    /* Why an outbound can't run here (NULL: it can), in place of can_tx (NULL hook: can_tx's answer): it takes the
     * modem from whatever has it */
    const char *(*ob_can)(void *ctx);
    /* An outbound's voice (optional; NULL: idle bursts only): a burst into slot `slot`'s (1, 2) queue, as an MMDVM
     * host's DMR_DATA1 / DMR_DATA2 to a duplex modem with a prebuffer of one: it goes out in the first slot of its
     * number the modem queues after the bursts before it, idle filling a slot with none. The engine pushes slot k's
     * burst when ob_state's next is k - 1, or earlier behind the burst for k - 2, so it lands in k. */
    void (*ob_push)(void *ctx, int slot, uint8_t control, const uint8_t burst[33]);
    /* Signal modes (rdof/sigmode.h): the platform's list (NULL-terminated; NULL: none). A mode with a receiver runs
     * on a channel cut from the wideband history (iq_read), one with a transmitter through sig_open. */
    const rdof_sig_mode_t *const *modes;
    /* A signal mode's transmission (NULL: none), as the transmit jobs: sig_open takes the transmitter and keys what
     * src renders on freq_hz at power (as tx_open's; a note in why) for about seconds: 1; 0 with why when not yet (a
     * roamer is transmitting: asked again each tick, for up to 10 s); -1 with why when it can't (a duplex repeater
     * runs, a key-up that long, the source's peak deviation past the front end's). src is the transmitter's thread's
     * until sig_close.
     * sig_state: 1 sending, 2 the source is done and what it sent went out, -1 failed (why). sig_close: unkey and give
     * the transmitter back; src is never called again after it returns. */
    int (*sig_open)(void *ctx, uint32_t freq_hz, rdof_bench_power_t power, double seconds, const rdof_sig_src_t *src,
                    char *why, size_t cap);
    int (*sig_state)(void *ctx, char *why, size_t cap);
    void (*sig_close)(void *ctx);
    /* The rate the transmitter pulls a source at, samples a second (NULL: 48000). */
    double (*sig_rate)(void *ctx);
    /* A modem's own 4FSK airs (NULL: none; an MMDVM modem's YSF, P25 and NXDN): the tx op's fsk4 with "air", whole
     * frames of it the modem shapes and sends itself. airs: their names ("ysf,p25,nxdn"). air_check: b (n bytes)
     * is whole frames of air: *seconds their air time once through, NULL; else why (written to why). air_open as
     * sig_open: keys and sends them plays times back to back in one key-up; sig_state and sig_close follow it. */
    const char *airs;
    const char *(*air_check)(void *ctx, const char *air, const uint8_t *b, size_t n, double *seconds, char *why,
                             size_t cap);
    int (*air_open)(void *ctx, const char *air, uint32_t freq_hz, rdof_bench_power_t power, const uint8_t *b,
                    size_t n, int plays, char *why, size_t cap);
    /* Retuning the receiver (the tune op; NULL: it can't), with the engine's lock held, so none of them waits for the
     * receiver: tune asks for t for session `who` and returns NULL, or an error code ("busy", "refused",
     * "unavailable", "bad_request") with why. tune_state: 1 the receiver runs at what was last asked (a tune or an
     * untune), 0 not yet, -1 the last tune was refused (why; the one before it stays). untune: back to the
     * settings. Each receive port has its own (t->rx_port; rx_port 0 or 1: the receiver's own): a port 2 tune
     * changes nothing on port 1. */
    const char *(*tune)(void *ctx, const rdof_bl_tune_t *t, const char *who, char *why, size_t cap);
    int (*tune_state)(void *ctx, int rx_port, char *why, size_t cap);
    void (*untune)(void *ctx, int rx_port);
    /* The timed confirmed-data responder (the mssim op, rdof/mssim.h; NULL: none). action "arm": take the
     * transmitter on freq_hz at cc and power for up to seconds and answer as req (the request line, its profile)
     * says; "disarm": stop and give the transmitter back; "status": armed or not and the log after `since`. true with
     * out a JSON object's members; false with out the reason and *code an error code ("busy", "refused",
     * "bad_request", "unavailable"). */
    bool (*mssim)(void *ctx, const char *action, const char *req, size_t len, uint32_t freq_hz, int cc,
                  rdof_bench_power_t power, double seconds, uint32_t since, char *out, size_t cap, const char **code);
    /* A test site the gateway runs in place of its settings' own (the site op, bench-api.md 14.13; NULL: none).
     * action "start": req, the request line, is the site; the gateway restarts to run it and returns to its settings
     * when it ends. "status"; "air": a line for the site's simulated MSs; "stop". true with out a JSON object's
     * members; false with out the reason and *code an error code ("busy", "refused", "bad_request",
     * "unavailable"). */
    bool (*site)(void *ctx, const char *action, const char *req, size_t len, char *out, size_t cap, const char **code);
    /* What transmits, for info (optional; NULL: the gateway's own SDR modem, kind "sdrmodem"): its kind ("mmdvm": an
     * MMDVM modem on a serial port, which the channels' caps then name alone), and into model what it is. */
    const char *(*station)(void *ctx, char *model, size_t cap);
    /* Why this hardware can't do a kind of job at all ("signal_tx": the tx op's signal modes; "repeater"; "parrot",
     * a D-STAR or YSF repeater job on one frequency; "outbound"; "mssim"; "site"): the physical reason, refused with the job's name and given in info's jobs. NULL: it can (the other
     * hooks still decide). Optional. */
    const char *(*cannot)(void *ctx, const char *what);
    /* A repeater job hears on its own receive path, the platform's (an MMDVM modem), not on a receiver channel: its
     * input needs none, and no tune for one. */
    bool rpt_own_rx;
    /* The repeater jobs' modes besides DMR, each as bit (1u << mode): RDOF_MODE_P25, _NXDN, _DSTAR, _YSF (an MMDVM
     * modem's own modes). 0: DMR only. */
    unsigned rpt_modes;
    /* Its transmitter adds noise to a job (rdof/signoise.h: noise_bw with cn_db or noise_dbm on tx, bench_tx and
     * outbound jobs, and the noise mode if it lists it): an SDR that sends complex baseband. false: such a job is
     * unsupported. */
    bool tx_noise;
    /* A raw capture (optional): the ADC's own samples, int16 I, Q, for a capture with "raw": a receiver that has to stop
     * listening to hand them over does it for this long. raw_start begins one in the background: 0 begun, 1 another is
     * running (try again), -1 it can't (why in err). raw_state: 0 still running, 1 ready (*info), -1 failed (why in err);
     * running, once its samples are being taken at its rate and tuning, *info's t0 the UTC its first kept one has (with
     * its fs, center_hz and gain_db as known; t0 0 until then): the engine says ready then, else at 1.
     * raw_read: its samples [at, at + n) into out. raw_close: done with them.
     * fs_hz: its rate (0: the receiver's); center_hz: where it's tuned (NAN: where the receiver is); gain_db: the RX
     * gain for it, the receiver's own again after (NAN: as it is). rx_port: the receive port its samples come from, 1
     * the receiver's own; 2 and up another of the front end's, at gain_db (fixed, never NAN there), the receiver's own
     * port and gain untouched. raw_ports (optional; NULL: 1): how many ports a raw capture can be from; the engine
     * refuses a port past it, so raw_start sees only those. */
    int (*raw_start)(void *ctx, double seconds, double fs_hz, double center_hz, double gain_db, int rx_port, char *err,
                     size_t cap);
    int (*raw_ports)(void *ctx);
    int (*raw_state)(void *ctx, rdof_bl_raw_t *info, char *err, size_t cap);
    void (*raw_read)(void *ctx, long at, int16_t *out, long n);
    void (*raw_close)(void *ctx);
    /* Optional: end the raw capture being taken now ({"op":"end"}): raw_state then says ready with the samples so far
     * in n. NULL: a capture still being taken can't end early. */
    void (*raw_end)(void *ctx);
    /* A raw bursts stream's decoder (bench-api.md 14.2, "raw"): n outputs at 48 kS/s (I/Q pairs, full scale 1), in order,
     * from a stream begun with reset; cc the color code to take (-1 any). n 0: the stream's end, what's left. The bursts
     * found go in out (at most cap; their count back, -1 no memory): pos48 from the stream's first output, cfo_hz from
     * the channel's center, level_dbfs; the engine sets t and ch. */
    int (*raw_demod)(void *ctx, bool reset, int cc, const float *iq, int n, rdof_bl_burst_t *out, int cap);
    /* The measure op (bench-api.md 14.12; optional, NULL: unsupported): a plan of raw captures measured on the board.
     * meas_start takes the request's text (its "plan"): 0 held, -1 not a plan this can run (why in err: bad_request).
     * meas_go when the receiver's turn comes (no raw capture running): 0 begun, 1 not yet (one winds down), -1 can't
     * (why in err: unavailable). meas_poll: the next of its output into out, its length (JSON lines, each with its
     * '\n'); *iq_n > 0: the samples of a capture follow (keep_iq), read with meas_read before the next meas_poll; 0
     * nothing now; -1 all out, the plan over. meas_stop: done with it (finished or its client gone), at once; the
     * receiver comes back when the capture under way ends. meas_analyses: the analyses this build has, a JSON list. */
    int (*meas_start)(void *ctx, const char *text, size_t len, char *err, size_t cap);
    int (*meas_go)(void *ctx, char *err, size_t cap);
    long (*meas_poll)(void *ctx, char *out, size_t cap, long *iq_n);
    void (*meas_read)(void *ctx, long at, int16_t *out, long n);
    void (*meas_stop)(void *ctx);
    /* Optional: end the plan early ({"op":"end"}): no capture after the one under way, then its done line (meas_poll
     * as before). NULL: a plan runs to its end. */
    void (*meas_end)(void *ctx);
    size_t (*meas_analyses)(void *ctx, char *out, size_t cap);
} rdof_bl_platform_t;

typedef struct rdof_bl rdof_bl_t;

/* A new engine (malloc'd; NULL when there's no memory). */
rdof_bl_t *rdof_bl_new(const rdof_bl_platform_t *p);
void rdof_bl_free(rdof_bl_t *bl);

/* The server's side: a connection came (its slot, or -1 when all are in use: answer `busy` with
 * rdof_bl_refusal and close), its bytes, its end. */
int rdof_bl_open(rdof_bl_t *bl, double now);
const char *rdof_bl_refusal(void);
void rdof_bl_input(rdof_bl_t *bl, int c, const char *data, size_t n, double now);
void rdof_bl_closed(rdof_bl_t *bl, int c, double now);
/* The client shut its sending side: true when c goes on (a tx op's stream, whose end that is: the mode plays what came
 * and keys down, and the replies follow); false: close it as rdof_bl_closed does. */
bool rdof_bl_input_end(rdof_bl_t *bl, int c, double now);
/* How many bytes c's request takes now (the server reads no more than this; 0: read later). After the request line
 * a tx op's stream (a mode's PCM) follows, taken as the mode has room; any other request's are dropped. */
size_t rdof_bl_input_room(rdof_bl_t *bl, int c);
/* What to send on c now (copied into buf, up to cap): its length. */
size_t rdof_bl_output(rdof_bl_t *bl, int c, uint8_t *buf, size_t cap);
/* Its request is over and everything it had went out: close it. */
bool rdof_bl_finished(rdof_bl_t *bl, int c);
/* Queues, timeouts, the burst fan-out and the capture streams: often (every 10-20 ms). */
void rdof_bl_tick(rdof_bl_t *bl, double now);

/* The receiver's side: a burst heard (from any thread; it's queued). */
void rdof_bl_burst(rdof_bl_t *bl, const rdof_bl_burst_t *b);
/* The bench's UDP socket, for the ipgw op (rdof_bl_set_udp; the server, rdof/benchnet.h, sets it): open binds port
 * (0: any free one) and returns the port it bound, -1 when it can't; send; close. peer: the address (host order)
 * connection c came from, 0 not known. Called on the server's thread with the engine's lock held. */
typedef struct {
    int (*open)(void *ctx, int port);
    bool (*send)(void *ctx, uint32_t ip, uint16_t port, const uint8_t *data, size_t len);
    void (*close)(void *ctx);
    uint32_t (*peer)(void *ctx, int c);
    void *ctx;
} rdof_bl_udp_t;
void rdof_bl_set_udp(rdof_bl_t *bl, const rdof_bl_udp_t *u);
/* Routed IP for the ipgw op in mode routed (docs/spec/fw/ipgw.md 9.2): the platform's route of radio_net to the
 * board (a TUN device, the board's IPv4 input), one owner at a time. open: false with why when another has it. recv:
 * the next datagram from the LAN to radio_net (0: none), polled from the engine's tick. send: a whole datagram out.
 * lan: the board's own address and its subnet's mask now (false with no address). */
typedef struct {
    bool (*open)(void *ctx, uint32_t net, uint32_t mask, char *why, size_t cap);
    size_t (*recv)(void *ctx, uint8_t *buf, size_t cap);
    bool (*send)(void *ctx, const uint8_t *data, size_t len);
    void (*close)(void *ctx);
    bool (*lan)(void *ctx, uint32_t *ip, uint32_t *mask);
    void *ctx;
} rdof_bl_route_t;
void rdof_bl_set_route(rdof_bl_t *bl, const rdof_bl_route_t *r);
/* A datagram that came on the bench's UDP socket from ip:port. */
void rdof_bl_udp_input(rdof_bl_t *bl, uint32_t ip, uint16_t port, const uint8_t *data, size_t len, double now);
/* Whether anyone wants bursts now (the receiver may skip the copy when not). */
bool rdof_bl_wants_bursts(const rdof_bl_t *bl);
/* Whether a capture is open (the receiver keeps the history then). */
bool rdof_bl_wants_iq(const rdof_bl_t *bl);
/* Whether a session holds the modem (a hold) or a request waits for it: its owner may stay paused between jobs.
 * 1 yes, 0 no, -1 not known now (the engine is busy: never waits for it). */
int rdof_bl_modem_wanted(rdof_bl_t *bl);
/* The history's cs8 gain (rdof_bl_ring_t.scale) for a front end whose native samples run to native_full_scale (127
 * or 128: an RTL-SDR's 8 bits, 2048: a 12-bit ADC): the ADC's own 8 bits at 1, its low bits, where a bench signal
 * is, for a wider ADC (16 at most: a 16-bit front end keeps the same 24 dB of headroom). 0 or less: not known, 1. */
static inline float rdof_bl_ring_scale(double native_full_scale)
{
    const double g = native_full_scale > 0 ? native_full_scale / 128.0 : 1.0;
    return g < 1.5 ? 1.0f : g > 16.0 ? 16.0f : (float)g;
}

/* I/Q stream formats (bench-api.md section 6.2's fmt byte). */
enum { RDOF_BL_IQ_CS8 = 1, RDOF_BL_IQ_CU8 = 2, RDOF_BL_IQ_CS16 = 3, RDOF_BL_IQ_CF32 = 4 };

/* n float I/Q samples (full scale 1.0) into fmt at out, the 8-bit ones (cs8, cu8) k times full scale: a front end's
 * low bits, where a weak signal is (an LR2021's channel noise is about 1.4 of cs16's 32767: at k 1 cs8 is all
 * zeros). Returns how many values clipped. */
int rdof_bl_iq_convert(const float *iq, int n, int fmt, float k, uint8_t *out);
/* lrintf's rounding (to nearest, ties to even) for |x| < 2^22, without its call (a library call on the ESP32-S3):
 * adding 1.5 * 2^23 rounds x to a whole number, which the sum's low bits then hold. A union, not memcpy: at -Os
 * memcpy stays a call. */
static inline int rdof_bl_round(float x)
{
    const union {
        float f;
        int32_t i;
    } t = {.f = x + 12582912.0f};
    return (int)(t.i - 0x4B400000);
}
/* fmt's full scale under the ADC's, in dB (20 log10 k for 8-bit, 0 else): a level less it is dBFS. */
/* atan2f to about 1e-5 rad, a few times faster than the library's on an ESP32 */
float rdof_bl_atan2f(float y, float x);
double rdof_bl_iq_scale_db(int fmt, float k);

/* Where a history holds filler, for iq_filled: the last RDOF_BL_FILLS runs of it, by sample. A run that follows the
 * last one merges with it; with no room the oldest goes (the captures read near the newest). The caller locks. */
#define RDOF_BL_FILLS 128 /* a 2 s history losing a bit of every 20 ms chunk has about 100 */

typedef struct {
    uint64_t from[RDOF_BL_FILLS];
    uint32_t n[RDOF_BL_FILLS];
    int head, count;
} rdof_bl_fills_t;

void rdof_bl_fills_reset(rdof_bl_fills_t *f);
/* Samples [sc, sc + n) are filler. */
void rdof_bl_fills_note(rdof_bl_fills_t *f, uint64_t sc, long n);
/* How many of [sc, sc + n) are. */
long rdof_bl_fills_count(const rdof_bl_fills_t *f, uint64_t sc, long n);

/* A wideband history the platform may use for iq_read: a ring of cs8 samples. */
typedef struct {
    int8_t *buf;         /* [n][2] */
    long n;
    uint64_t w;          /* samples written */
    float scale;         /* the samples are multiplied by it before they go to int8 (1 from init): a wider ADC's
                          * low bits, where a weak signal is; window's iq_scale_db is 20 log10 of it */
    rdof_bl_fills_t fills; /* where it holds filler (rdof_bl_ring_mark_filler) */
} rdof_bl_ring_t;

bool rdof_bl_ring_init(rdof_bl_ring_t *r, long n);
void rdof_bl_ring_free(rdof_bl_ring_t *r);
/* Float samples (full scale 1.0) in; the count that hit the int8 rails is added to *clipped. */
void rdof_bl_ring_put(rdof_bl_ring_t *r, const float *iq, long n, long *clipped);
/* The last n samples put are filler (zeros where the receiver lost samples). */
void rdof_bl_ring_mark_filler(rdof_bl_ring_t *r, long n);
/* n samples of filler counted, nothing written: for a ring that is never put to (a receiver without wideband I/Q),
 * whose samples stay the zeros init gave it. */
void rdof_bl_ring_skip(rdof_bl_ring_t *r, long n);
long rdof_bl_ring_read(const rdof_bl_ring_t *r, uint64_t sc, int8_t *out, long n, uint64_t *oldest, uint64_t *next);
/* As iq_filled: how many of [sc, sc + n) are filler. */
long rdof_bl_ring_filled(const rdof_bl_ring_t *r, uint64_t sc, long n);

#ifdef __cplusplus
}
#endif

#endif

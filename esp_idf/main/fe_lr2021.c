// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The LR2021 front end (device.type lr2021, CONFIG_RDOF_SDR_LR2021): a Semtech
 * LR2021 on SPI (components/lr2021). Its receiver's raw I/Q comes through
 * ROM 1.24's undocumented route into the 1 KB RX FIFO (docs/spec/lr2021-iq.md):
 * the component's session (lr2021_iq.h) sets it up and reads it, from a task on
 * core 0 above Wi-Fi, into a PSRAM ring; read() resamples it to the settings'
 * rate (the chip's is 125 or 250 kS/s, not a multiple of 48 kS/s).
 *
 * The W12's sub-GHz front end (a GC1109) has an LNA, a PA for about 860 to 930
 * MHz and a transmit bypass. Power is dBm at the antenna (rdof/txpower.h): a
 * transmission goes through the PA only inside its band and for a power over
 * RDOF_LR2021_PA_ABOVE_DBM, else through the bypass; the chip sends the power
 * less the path's gain (R3.44). A 902-928 MHz SAW filter follows its LNA
 * (schematic W12-MB-V0.2), so 439 MHz reaches the LR2021 about 46 dB down:
 * strong signals only.
 *
 * First run on the W12 (2026-10-23): a bench MMDVM's DMR call on 438.1125 MHz decoded 131 of 131 bursts, BER
 * 0.5%. That board's crystal ran 28 ppm slow (device.ppm -28). The chip's filter passes the LoRa bandwidth only:
 * one DMR channel a tune at 125 kS/s (band_usable). Samples come out a few counts of 16 bits (lr2021-iq.md R2.17).
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_private/gdma.h"
#include "esp_private/spi_common_internal.h"
#include "esp_private/spi_master_internal.h"
#include "hal/dma_types.h"
#include "hal/gdma_ll.h"
#include "hal/spi_ll.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lr2021.h"
#include "lr2021_fsk.h"
#include "lr2021_hal_esp_idf.h"
#include "lr2021_iq.h"
#include "lr2021_lora.h"
#include "lr2021_patch.h"
#include "lr2021_radio.h"
#include "lr2021_tx.h"
#include "mem.h"
#include "rdof/sdr/resample.h"
#include "rdof/txpower.h"
#include "rtlsdr/gaps.h"
#include "sdr_fe.h"
#include "tx_seam_core.h"

#if CONFIG_RDOF_SDR_LR2021

static const char *TAG = "lr2021";

/* iq_bits 16: 4 bytes a sample. 240 kS/s from the chip's 250 k is 1 MB/s. 288 k (333.3 k, 1.33 MB/s) lost samples
 * about 70 times a second at 16 MHz SPI (reads 76% of the time, control 17%) and 0.4 at 20 MHz (out of spec) */
#define WIDE16_MAX 240000
#define READ_MAX 1024 /* bytes a FIFO read: the whole FIFO in one frame, by DMA */
#define FIFO_BYTES 1024
#define IRQ_DIO 7 /* the W12's DIO7, wired to GPIO7 (CONFIG_RDOF_LR2021_IRQ) */
#define RING_KB CONFIG_RDOF_SDR_RING_KB
/* The wide mode's fastest rate: 2 bytes a sample at 576 kS/s is 9.2 Mbit/s of the SPI's 16. At 768 kS/s (12.3
 * Mbit/s) the FIFO overflowed about 30 times a second at 16 MHz; at 26.67 MHz the reader polled without a pause and
 * starved core 0 (the web server stopped answering). */
#define WIDE_MAX 576000
#define BLOCK 512 /* samples read() converts and resamples at a time */


static rdof_fe_caps_t caps = {
    .kind = "LR2021",
    .format = RDOF_FE_CS16,
    .rate_min = 48000,
    .rate_max = WIDE_MAX, /* the narrow mode resampled to it, the wide mode made by the chip (pick) */
    .freq_min = 100e6, /* the LF path, RFI_LF: the datasheet says 150 MHz; it receives from 100 (R2.38) */
    .freq_max = 960e6,
    .usable = 0.8, /* set from the rate in init (band_usable) */
    .dc_guard_hz = 5000, /* the raw samples' DC hasn't been measured: keep channels off the center */
    .gain = true,
    .duplex = RDOF_FE_HALF_DUPLEX, /* one synthesizer: the receiver stops for each run (tx_service) */
    .tx_mode = RDOF_FE_TX_FREQ,
    .tx_rate = 48000,
    .tx_freq_min = 100e6, /* as receive; transmit under 150 MHz isn't measured */
    .tx_freq_max = 960e6,
    .tx_reach_hz = 1e6, /* tx_tune: where the front end is calibrated */
    /* at the antenna (tx_path): the chip's -9.5 dBm through the bypass, to the PA's most */
    .tx_power_min = -9.5 + CONFIG_RDOF_LR2021_BYPASS_GAIN_DB,
    .tx_power_max = CONFIG_RDOF_LR2021_PA_MAX_DBM,
    .tx_power_step = 0.5,
    .turnaround_us = 107, /* RX to TX, typical (table 3-23); TX to RX 91 */
    .tx_late_us = 680,    /* measured on air at 384 kS/s (R3.54) */
    .tx_dev_max_hz = 4064, /* int8 samples, 32 Hz a count at TX_FDEV (R3.10) */
    .tx_polar = true,      /* an AM source as polar I/Q (tx_fill) */
};

/* The session (the component's): in PSRAM, as the reader's buffer was (internal RAM is the DSP's) */
EXT_RAM_BSS_ATTR static lr2021_iq_t iq;

static struct {
    lr2021_t *dev;
    lr2021_hal_t hal;     /* the HAL lr2021_open took (for its bounce count) */
    lr2021_board_t board; /* the pins and front end, from the Kconfig */
    bool iq_ok;           /* lr2021_iq_init took the chip (its ROM known, no patch running) */
    int clock_hz;
    char error[128];
    char id[32];
    double rate, center, native;
    int ppm;
    /* the crystal's error as best known, the fraction too (set_xtal_ppm; NAN: not yet, ppm then): for the carrier
     * and the chip's own DMR receiver, set in Hz. The receive session's LO keeps the whole ppm: moving it costs a
     * new session (CalibFE, spec R2.5), and the channels take the fraction. */
    volatile double xtal;
    double gain;          /* a step, or NAN for the AGC */
    /* The mode (pick): narrow, the LoRa modem at 125 kS/s and int16 I/Q (the first one proven, spec R2.8);
     * wide, the FSK modem, its rate converted by the chip to the settings' rate, int8 I/Q (spec R2.19 to R2.21), or
     * with iq_bits 16 at the FSK code's own rate, int16. What comes out of the FIFO is at native_num / native_den S/s. */
    bool wide, iq16;
    lr2021_iq_plan_t plan;
    lr2021_iq_cfg_t cfg;  /* what the next session starts with */
    int sbytes;           /* bytes a sample on the FIFO and in the ring */
    uint32_t native_num, native_den;

    SemaphoreHandle_t spi; /* one user of the chip at a time: the reader, or a control call */
    volatile bool streaming, gone;
    volatile bool held; /* the chip lent out for experiments (fe_lr2021_hold): the reader leaves it alone */
    TaskHandle_t reader;
    StreamBufferHandle_t ring;
    StaticStreamBuffer_t ring_struct;
    uint8_t *ring_storage;
    rdof_resamp_t rs;
    bool resample;
    struct {
        uint8_t *raw;     /* BLOCK samples as they came */
        rdof_cf_t *x, *y; /* converted, resampled */
    } blk;                /* read()'s, from start(): internal RAM once the DSP has its own, else PSRAM */
    portMUX_TYPE lock;
    rdof_fe_stats_t stats;
} st = {.lock = portMUX_INITIALIZER_UNLOCKED, .xtal = NAN};

/* The memory plan's "sdr_fe" (mem.c): the driver's handle with its 1 KB SPI frames (DMA-capable, aligned to 4: see
 * lr2021.h), the reader's stack, the ring and read()'s blocks (PSRAM), and what the SPI bus takes of DMA memory for
 * itself (its state and descriptors). */
void fe_lr2021_mem_claims(void)
{
    mem_add("sdr_fe", "lr2021_dev", lr2021_handle_size(), 4, RDOF_MEM_DMA, RDOF_MEM_ALLOC);
    mem_add_task("sdr_fe", "lr2021", 4096, RDOF_MEM_INTERNAL);
    mem_add("sdr_fe", "spi_bus", 1536, 4, RDOF_MEM_DMA, RDOF_MEM_BUDGET);
    mem_add("sdr_fe", "ring", (size_t)RING_KB * 1024 + 1, 4, RDOF_MEM_PSRAM, RDOF_MEM_ALLOC);
    mem_add("sdr_fe", "blocks", BLOCK * 4 + sizeof(rdof_cf_t) * (2 * BLOCK + 4), 16, RDOF_MEM_PSRAM, RDOF_MEM_ALLOC);
}

static int failed(const char *what, esp_err_t e)
{
    snprintf(st.error, sizeof st.error, "LR2021 %s: %s", what,
             st.dev && *lr2021_last_error(st.dev) ? lr2021_last_error(st.dev) : esp_err_to_name(e));
    return -1;
}

/* The session's own error (iq.error), as st.error. */
static int iq_failed(void)
{
    snprintf(st.error, sizeof st.error, "LR2021 %.120s", iq.error);
    return -1;
}

static esp_err_t cmd(const uint8_t *f, size_t n) { return lr2021_write(st.dev, f, n); }

/* wanting counts the tasks waiting for the lock: the reader, at a wide rate always busy and above them, gives
 * them a tick (the mutex alone would go straight back to it, and the web server stalled behind a hold) */
static volatile int wanting;
/* who has the SPI now and, for the loss records below, who held it longest since the reader last looked */
static const char *holder, *held_most_by;
static int64_t holder_since;
static int held_most_us;

static void lock_by(const char *who)
{
    __atomic_add_fetch(&wanting, 1, __ATOMIC_RELAXED);
    xSemaphoreTake(st.spi, portMAX_DELAY);
    __atomic_sub_fetch(&wanting, 1, __ATOMIC_RELAXED);
    holder = who;
    holder_since = esp_timer_get_time();
}
#define lock() lock_by(__func__)

static void unlock(void)
{
    const int us = (int)(esp_timer_get_time() - holder_since);
    if (strcmp(holder, "reader_task") && us > held_most_us) {
        held_most_us = us;
        held_most_by = holder;
    }
    xSemaphoreGive(st.spi);
}

/* ── log lines, from esp_timer's task ───────────────────────────────────── */

/* A log line in the reader held it past the FIFO (2 FIFO losses in 3 runs after one ESP_LOGI): the reader leaves
 * its lines here, and a one-shot timer prints them from esp_timer's task. */
static char said[3][200];
static volatile unsigned said_put, said_got;
static esp_timer_handle_t said_timer;

static void said_print(void *arg)
{
    while (said_got != said_put) {
        ESP_LOGI(TAG, "%s", said[said_got % 3]);
        said_got++;
    }
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    if (said_put - said_got >= 3)
        return; /* the timer hasn't run yet: drop it */
    va_list a;
    va_start(a, fmt);
    vsnprintf(said[said_put % 3], sizeof said[0], fmt, a);
    va_end(a);
    said_put++;
    if (said_timer && !esp_timer_is_active(said_timer))
        esp_timer_start_once(said_timer, 1000);
}

/* ── setup ──────────────────────────────────────────────────────────────── */

/* The front end's transmit path for a frequency: its PA inside its band, else its transmit bypass. It receives
 * through its LNA either way (the GC1109 has no receive bypass). */
static bool pa_band(double hz)
{
    return hz >= CONFIG_RDOF_LR2021_PA_LO_MHZ * 1e6 && hz <= CONFIG_RDOF_LR2021_PA_HI_MHZ * 1e6;
}

/* The chip and the GC1109's two paths to the antenna (R3.44, measured at 920 MHz; 446 and 439 MHz unmeasured). The
 * chip sends -9.5 to 21 dBm in 0.5 dB steps (22 sends noise with the board's PA setup, R3.49). */
static const rdof_txpower_fe_t tx_paths = {
    .chip_min = -9.5,
    .chip_max = 21,
    .chip_step = 0.5,
    .pa_gain = CONFIG_RDOF_LR2021_PA_GAIN_DB,
    .bypass_gain = CONFIG_RDOF_LR2021_BYPASS_GAIN_DB,
    .pa_above = CONFIG_RDOF_LR2021_PA_ABOVE_DBM,
    .pa_max = CONFIG_RDOF_LR2021_PA_MAX_DBM,
};

/* The board as the component takes it (lr2021_board.h), from the Kconfig: DIO9 to DIO11 drive the W12's GC1109
 * (CTX, CPS, CSD), high in the modes each mask names. Receive is CSD high, CTX low; transmit CTX high, CPS high for
 * the PA (its datasheet's table 4; MeshCore drives the W12 the same: standby 0/0/0, receive 0/0/1, transmit 1/1/1).
 * The defaults are lr2021_board_w12. */
static void board_setup(void)
{
    lr2021_board_t *b = &st.board;
    *b = lr2021_board_generic;
    b->name = "kconfig";
    b->tcxo_tune = CONFIG_RDOF_LR2021_TCXO_TUNE;
    b->tcxo_start_us = 5000;
    static const uint8_t pa[3] = {CONFIG_RDOF_LR2021_DIO9_PA, CONFIG_RDOF_LR2021_DIO10_PA, CONFIG_RDOF_LR2021_DIO11_PA};
    static const uint8_t bypass[3] = {CONFIG_RDOF_LR2021_DIO9_BYPASS, CONFIG_RDOF_LR2021_DIO10_BYPASS,
                                      CONFIG_RDOF_LR2021_DIO11_BYPASS};
    int n = 0;
    for (int i = 0; i < 3; i++) {
        if (pa[i] == 0xFF)
            continue; /* not used */
        b->rfsw_dio[n] = (uint8_t)(9 + i);
        b->rfsw_pa[n] = pa[i];
        b->rfsw_bypass[n] = bypass[i] == 0xFF ? 0 : bypass[i];
        n++;
    }
    b->rfsw_n = n;
    b->pa_lo_hz = CONFIG_RDOF_LR2021_PA_LO_MHZ * 1e6;
    b->pa_hi_hz = CONFIG_RDOF_LR2021_PA_HI_MHZ * 1e6;
    b->irq_dio = CONFIG_RDOF_LR2021_IRQ >= 0 ? IRQ_DIO : -1;
    b->rx_boost = CONFIG_RDOF_LR2021_RX_BOOST;
}

#if CONFIG_RDOF_LR2021_LAB
/* The RF switch for a frequency, for the experiments (the session sets its own): always the bypass, never the
 * GC1109's PA near the bench. */
static void rf_switch(double hz)
{
    (void)hz;
    uint8_t dio[LR2021_BOARD_RFSW_MAX], modes[LR2021_BOARD_RFSW_MAX], f[12];
    const int n = lr2021_board_rfsw_path(&st.board, false, dio, modes);
    for (int i = 0; i < n; i++) {
        cmd(f, lr2021_cmd_set_dio_function(f, dio[i], LR2021_DIO_RF_SWITCH, 0));
        cmd(f, lr2021_cmd_set_dio_rf_switch(f, dio[i], modes[i]));
    }
}
#endif

static lr2021_iq_stats_t seen; /* the session's counts already added to st.stats */

/* After a reset: the chip set up again for the session (standby, the clock and regulator, calibration), its state
 * and counts cleared. The caller holds the lock. */
static void iq_reinit(void)
{
    const esp_err_t e = lr2021_iq_init(&iq, st.dev, &st.board, false);
    st.iq_ok = e == ESP_OK;
    memset(&seen, 0, sizeof seen);
    if (!st.iq_ok)
        iq_failed();
}

/* The mode for a rate: up to 120 kS/s the narrow one (LORA, 125 kS/s, int16, resampled here); above, the wide one
 * (CONV8: the route's rate converter making exactly the settings' rate from the fastest rate code whose channel
 * filter stays within 0.8 of it, int8; spec R2.21). With iq_bits 16, the wide one is FSK16, int16 at the FSK code's
 * own rate, resampled here: about 50 dB more headroom than int8's 6 bits (R2.26), twice the SPI bytes, so up to
 * WIDE16_MAX. */
static void pick(double rate)
{
    st.iq16 = g_scfg.iq_bits == 16 && rate > 120000;
    lr2021_iq_mode_t m = LR2021_IQ_LORA;
    if (rate > 120000 && rate <= (st.iq16 ? WIDE16_MAX : WIDE_MAX))
        m = st.iq16 ? LR2021_IQ_FSK16 : LR2021_IQ_CONV8;
    if (m == LR2021_IQ_LORA || lr2021_iq_plan(rate, m, &st.plan) != ESP_OK)
        lr2021_iq_plan(125000, m = LR2021_IQ_LORA, &st.plan);
    st.wide = m != LR2021_IQ_LORA;
    st.sbytes = st.plan.sample_bytes;
    st.native_num = st.plan.rate_num;
    st.native_den = st.plan.rate_den;
    st.native = st.plan.rate;
}

/* The chip's own filter passes far less than the rate's 0.8 in the narrow mode: the LoRa bandwidth, a quarter of the
 * rate (+-15.6 kHz at 125 kS/s; it showed on the W12's spectrum). In the wide mode, the FSK channel filter: 0.37 of
 * the rate before the converter (+-185 kHz at 1 MS/s into 576 kS/s). A DMR channel (+-4.8 kHz, 7.6 with margin)
 * goes within that. As the share of the settings' rate, which the planner uses. */
static double band_usable(double rate)
{
    if (rate <= 0)
        return 0.8;
    pick(rate);
    double u = 2 * (st.plan.passband_hz / 2 - 7.6e3) / rate;
    return u > 0.8 ? 0.8 : u;
}

#define READ_SLACK_US 600

/* The session's settings from the front end's. */
static void cfg_update(void)
{
    st.cfg = (lr2021_iq_cfg_t){
        .rate = st.wide ? st.rate : st.plan.rate,
        .mode = st.plan.mode,
        .center_hz = st.center,
        .ppm = st.ppm,
        .gain = isnan(st.gain) ? 0 : (int)st.gain,
        /* read with this long left before the FIFO fills: Wi-Fi and the link hold core 0 that long at times (at
         * 640 bytes in, the library's default, about 4 losses in 3 minutes at 384 kS/s, IQ R2.34) */
        .slack_us = READ_SLACK_US,
    };
}

static int init(void *ctx)
{
    caps.usable = band_usable(g_scfg.sample_rate);
    caps.link_bytes_per_s = st.sbytes * (double)st.native_num / st.native_den; /* pick ran in band_usable */
    lr2021_esp_cfg_t ec = {
        .spi_host = CONFIG_RDOF_LR2021_SPI_HOST,
        .sck = CONFIG_RDOF_LR2021_SCK,
        .mosi = CONFIG_RDOF_LR2021_MOSI,
        .miso = CONFIG_RDOF_LR2021_MISO,
        .nss = CONFIG_RDOF_LR2021_NSS,
        .busy = CONFIG_RDOF_LR2021_BUSY,
        .nreset = CONFIG_RDOF_LR2021_NRESET,
        .irq = CONFIG_RDOF_LR2021_IRQ,
        .pa_en = CONFIG_RDOF_LR2021_PA_EN_GPIO, /* the board's front-end supply (the W12's PA_EN_M, GPIO4) */
        .clock_hz = CONFIG_RDOF_LR2021_SPI_HZ,
    };
    lr2021_config_t c = {0};
    esp_err_t e = lr2021_hal_esp_open(&ec, &c.hal);
    if (e != ESP_OK)
        return failed("SPI and pins", e);
    st.hal = c.hal;
    st.clock_hz = CONFIG_RDOF_LR2021_SPI_HZ;
    c.mem = mem_take("sdr_fe", "lr2021_dev", NULL); /* NULL, not planned: the driver allocates it */
    if ((e = lr2021_open(&c, &st.dev)) != ESP_OK) {
        st.dev = NULL;
        return failed("didn't open", e);
    }
    edge_time_start();
    uint8_t maj = 0, min = 0;
    if ((e = lr2021_version(st.dev, &maj, &min)) != ESP_OK)
        return failed("GetVersion", e);
    snprintf(st.id, sizeof st.id, "LR2021 fw %u.%u", maj, min);
    ESP_LOGI(TAG, "%s (SPI %d MHz)", st.id, CONFIG_RDOF_LR2021_SPI_HZ / 1000000);
    board_setup();
    /* A ROM the raw paths aren't known on (lr2021_chips.h) leaves the chip to the experiments: start() says why */
    iq_reinit();
    if (!st.iq_ok)
        ESP_LOGW(TAG, "%s", st.error);
    st.spi = xSemaphoreCreateMutex();
    st.gain = NAN;
    const esp_timer_create_args_t sa = {.callback = said_print, .name = "lr2021 log"};
    esp_timer_create(&sa, &said_timer);
    st.ring_storage = mem_take("sdr_fe", "ring", NULL);
    if (!st.ring_storage)
        st.ring_storage = heap_caps_malloc((size_t)RING_KB * 1024 + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!st.ring_storage)
        return failed("ring", ESP_ERR_NO_MEM);
    st.ring = xStreamBufferCreateStatic((size_t)RING_KB * 1024, 4, st.ring_storage, &st.ring_struct);
    snprintf(g_sstat.rtl_desc, sizeof g_sstat.rtl_desc, "%s on SPI", st.id);
    g_sstat.rtl_open = true;
    return 0;
}

static bool wait(void *ctx, int timeout_ms) { return st.dev != NULL; }

/* A new session with st.cfg (any running one ends first: standby, reset, setup, spec 2.5). The caller holds the
 * lock. */
static volatile bool clk_break; /* a new session: what the FIFO held is gone (the sample clock's break) */

static int session_start(void)
{
    clk_break = true;
    if (!st.iq_ok)
        return -1; /* st.error has why */
    return lr2021_iq_start(&iq, &st.cfg) == ESP_OK ? 0 : iq_failed();
}

static int tune(void *ctx, double rate, double center_hz, int ppm, double *got_rate)
{
    st.rate = rate;
    st.center = center_hz;
    st.ppm = ppm;
    pick(rate);
    if (st.iq16 && !st.wide) {
        snprintf(st.error, sizeof st.error, "LR2021: iq_bits 16 takes sample_rate up to %d (got %.0f)", WIDE16_MAX,
                 rate);
        return -1;
    }
    cfg_update();
    *got_rate = rate;
    if (!st.streaming || st.held)
        return 0; /* held: the session starts with these when the hold ends */
    lock();
    int r = st.held ? 0 : session_start(); /* checked again under the lock: a hold may have come in between */
    unlock();
    return r;
}

/* What the carrier is corrected by: the crystal's error as best known, else the receiver's whole ppm. */
static double carrier_ppm(void) { return isfinite(st.xtal) ? st.xtal : st.ppm; }

static void set_xtal_ppm(void *ctx, double ppm) { st.xtal = ppm; }

static int set_ppm(void *ctx, int ppm)
{
    st.ppm = ppm;
    cfg_update();
    if (!st.streaming || st.held)
        return 0;
    /* a new frequency needs CalibFE, which overwrites the FIFO: a new session (spec R2.5) */
    lock();
    int r = st.held ? 0 : session_start();
    unlock();
    return r;
}

/* The gain in dB: SetAgcGainManual's nearest step, 1 to 13 (spec R2.25), and that step's dB back; NAN: the chip's
 * AGC. */
static int set_gain(void *ctx, double db, double *got)
{
    const int step = rdof_lr2021_gain_step(db);
    st.gain = isnan(db) ? NAN : step;
    *got = isnan(db) ? NAN : rdof_lr2021_gain_db[step - 1];
    cfg_update();
    if (!st.dev || st.held)
        return 0; /* set when the session starts */
    lock();
    esp_err_t e = st.held || !st.iq_ok ? ESP_OK : lr2021_iq_set_gain(&iq, st.cfg.gain);
    unlock();
    return e == ESP_OK ? 0 : iq_failed();
}

static int gain_steps(void *ctx, const double **db)
{
    *db = rdof_lr2021_gain_db;
    return RDOF_LR2021_GAIN_STEPS;
}

/* ── streaming ──────────────────────────────────────────────────────────── */

/* The stream's samples since start() at the chip's rate: read from it, or filled in while it transmitted. The
 * reader's alone. */
static int64_t rx_count;

/* Where the ring lost samples (it was full), so read() puts zeros in their place and the stream's count keeps real
 * time: a capture's samples then span the time they say. Noted at the ring's byte offset (ring_in: bytes into it
 * since start(), the reader's); read() takes data up to a gap, then its filler (ring_out: bytes it took, the
 * DSP's). Under st.lock. A gap is noted at the ring's newest byte while the ring is full, so read() (which takes at
 * most a chunk, far less than the ring) can't have taken bytes past it. Each gap is filled up to GAP_FILL_S. */
#define GAP_FILL_S 1.0
static rtl_gaps_t gaps;
static uint64_t ring_in, ring_out;

/* n bytes into the ring, all or none; a loss is noted as a gap there. */
static size_t ring_put(const uint8_t *b, size_t n)
{
    const size_t sent = xStreamBufferSpacesAvailable(st.ring) >= n ? xStreamBufferSend(st.ring, b, n, 0) : 0;
    ring_in += sent;
    if (sent < n) {
        portENTER_CRITICAL(&st.lock);
        st.stats.overflows++;
        st.stats.bytes_lost += n - sent;
        rtl_gaps_note(&gaps, ring_in, (uint32_t)(n - sent));
        portEXIT_CRITICAL(&st.lock);
    }
    return sent;
}

static void put(const uint8_t *b, size_t n)
{
    rx_count += (int64_t)(n / (size_t)st.sbytes);
    size_t sent = ring_put(b, n);
    size_t used = xStreamBufferBytesAvailable(st.ring);
    portENTER_CRITICAL(&st.lock);
    st.stats.bytes += sent;
    if (used > st.stats.ring_peak)
        st.stats.ring_peak = used;
    portEXIT_CRITICAL(&st.lock);
}

/* The samples the chip sent, only those read (rx_count also counts the zeros that fill in for its transmitting):
 * the sample clock's count. The reader's alone. */
static uint64_t clk_n;

/* The session's samples, as the FIFO had them, into the ring (read() converts them, on the DSP's core). Their
 * count and when the read ended time the chip's crystal (sdr_rate_block): its rate converter's output is exact to
 * the crystal its PLL runs from (spec R2.21), so the sample rate's error is the LO's. A loss or a new session is a
 * break in that count. */
static int sink_worst_us;
static void sink_samples(const uint8_t *data, size_t n, unsigned flags, int64_t t_us);
static void sink(void *ctx, const uint8_t *data, size_t n, unsigned flags, int64_t t_us)
{
    const int64_t t0 = esp_timer_get_time();
    sink_samples(data, n, flags, t_us);
    const int us = (int)(esp_timer_get_time() - t0);
    if (us > sink_worst_us)
        sink_worst_us = us;
}

static void sink_samples(const uint8_t *data, size_t n, unsigned flags, int64_t t_us)
{
    /* A FIFO loss (the chip's FIFO overflowed and was cleared) is a gap of unknown length: reckoned from the time
     * since the last read (what the chip made then, less what came), noted ahead of these samples so read() fills
     * it and the count keeps real time. Without it the stream slipped by the loss (about a FIFO's 1.5 ms each), and
     * every later burst and capture came early. Within the reads' FIFO levels, a few hundred us. */
    static int64_t last_us;
    if (clk_break)
        last_us = 0; /* a new session or after a run: the time since isn't a loss (a run's gap is filled already) */
    if ((flags & LR2021_IQ_GAP) && last_us) {
        const int64_t lost = llround((double)(t_us - last_us) * 1e-6 * st.native) - (int64_t)n;
        if (lost > 0 && lost < (int64_t)(GAP_FILL_S * st.native)) {
            rx_count += lost;
            portENTER_CRITICAL(&st.lock);
            st.stats.bytes_lost += (uint64_t)lost * (uint64_t)st.sbytes;
            rtl_gaps_note(&gaps, ring_in, (uint32_t)lost * (uint32_t)st.sbytes);
            portEXIT_CRITICAL(&st.lock);
        }
    }
    last_us = t_us;
    put(data, n * (size_t)st.sbytes);
    if ((flags & LR2021_IQ_GAP) || clk_break) {
        clk_break = false;
        sdr_rate_break();
    }
    clk_n += n;
    /* in samples at the rate tune gave the receiver (the resampler's output) */
    sdr_rate_block(t_us, (uint64_t)llround((double)clk_n * st.rate * st.native_den / st.native_num));
}

static void count_error(void)
{
    portENTER_CRITICAL(&st.lock);
    st.stats.errors++;
    portEXIT_CRITICAL(&st.lock);
}

/* The session's losses and errors since the last look into st.stats. The caller holds the lock. */
static volatile unsigned losses; /* for report's line */
static volatile unsigned tx_busy; /* TX look-ahead pulls put off, the source's lock taken (for report's line) */

/* What the reader was doing around each FIFO loss (sdr.fifo_losses): the longest time between two polls since the
 * last loss, split in its parts. A FIFO lasts about 1.3 ms, so one of these is what took that long. */
typedef struct {
    int64_t at_us;
    int gap_us, yield_us, tx_us, lock_us, poll_us, held_us;
    int spi_us, sink_us; /* inside the poll: its longest SPI transfer, and its longest hand-over of samples */
    int tick_gap_us;     /* a gap over 5 ms: the longest time between two of core 0's ticks in it (interrupts off) */
    const char *held_by;
} loss_why_t;
#define LOSS_WHYS 8
static loss_why_t loss_why[LOSS_WHYS], loss_worst;
static unsigned loss_why_n;

static void count_session(void)
{
    const unsigned dl = iq.stats.losses - seen.losses, de = iq.stats.errors - seen.errors;
    if (dl) {
        loss_worst.at_us = esp_timer_get_time();
        portENTER_CRITICAL(&st.lock);
        loss_why[loss_why_n++ % LOSS_WHYS] = loss_worst;
        portEXIT_CRITICAL(&st.lock);
        loss_worst.gap_us = 0;
    }
    if (dl || de) {
        portENTER_CRITICAL(&st.lock);
        st.stats.overflows += dl;
        st.stats.errors += de;
        portEXIT_CRITICAL(&st.lock);
        losses += dl;
    }
    seen = iq.stats;
}

/* Every 20 s while streaming, from esp_timer's task: the reader's share of its core (FreeRTOS run-time stats) and
 * what the session did. */
static volatile struct {
    unsigned yields;
    uint64_t conv_us; /* read()'s convert and resample, on the DSP's core */
} dbg;

static void report(void *arg)
{
    static int64_t t0;
    static uint32_t run0;
    static lr2021_iq_stats_t s0;
    int64_t now = esp_timer_get_time();
    uint32_t run = 0;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    if (st.reader) {
        TaskStatus_t ts;
        vTaskGetInfo(st.reader, &ts, pdFALSE, eRunning);
        run = (uint32_t)ts.ulRunTimeCounter; /* esp_timer us */
    }
#endif
    const lr2021_iq_stats_t s = iq.stats;
    if (s.reads < s0.reads)
        s0 = (lr2021_iq_stats_t){0}; /* a new session state (iq_reinit) */
    if (t0 && st.streaming) {
        double w = (now - t0) / 100.0;
        ESP_LOGI(TAG, "reader: %.1f%% of core 0, %u reads, %u IRQs late, %u lost, %u yields, %u SPI bounces in all, "
                      "%u TX pulls put off; DSP core: %.1f%% converting and resampling",
                 (uint32_t)(run - run0) / w, (unsigned)(s.reads - s0.reads), (unsigned)(s.irq_late - s0.irq_late),
                 losses, dbg.yields, st.dev ? (unsigned)lr2021_hal_esp_bounces(&st.hal) : 0, tx_busy, dbg.conv_us / w);
    }
    memset((void *)&dbg, 0, sizeof dbg);
    losses = tx_busy = 0;
    s0 = s;
    t0 = now;
    run0 = run;
}

/* ── FM by the PLL's word, from a DMA ring (spec R3.30, R3.65) ──────────── */

/* A carrier (SetTxTestMode 2) whose frequency is the PLL's word (0xF40144), written by the SPI's own DMA: no FIFO, so no
 * runs and no seams, and no deviation limit. One SCT segment through ESP-IDF's driver leaves the SPI's registers set
 * for a frame (WriteRegMem32's opcode and the register in the command and address phases, the word as 32 data bits:
 * SCT data must be a multiple of 4 bytes); they go into a full conf buffer with "next segment" set, at the head of
 * the DMA chain. Then a ring of records, each a conf buffer of its bitmap word alone (the SPI repeats the head's
 * frame, gap APB clocks apart) and the next word. The chain loops, so the transfer never ends and nothing interrupts;
 * the task wakes every few ms, reads where the DMA is from the GDMA's prefetched descriptor and writes words ahead of
 * it. At the end it clears "next segment" in the SPI's USER register and waits for the last one. Sample 0 goes out
 * from the head; sample s (from 1) is record (s - 1) % seg. */
/* to the nearest whole number, halves away from 0, in the FPU (lrintf is a library call on the S3) */
static inline int32_t round_f(float x) { return (int32_t)(x + (x >= 0 ? 0.5f : -0.5f)); }

#if SOC_SPI_SCT_SUPPORTED
#define PLL_DR 8      /* records a descriptor: where the DMA is, to 64 bytes */
#define PLL_CR 64     /* records an allocation (the internal DMA heap is fragmented: 2 KB its largest block at times) */
#define PLL_CHUNKS 16

typedef struct {
    uint32_t bitmap;
    uint8_t word[4];
} pll_rec_t;

/* lr2021_pll_word(hz + dev) without double math (software on the S3, about 7 us a word): the carrier's word split
 * once into its whole part and fraction, then a float multiply-add a sample, within one step of the exact. */
typedef struct {
    uint32_t base;
    float frac;
} pll_map_t;

static pll_map_t pll_map(uint32_t hz)
{
    const uint64_t a = (uint64_t)hz * 1048576u;
    return (pll_map_t){(uint32_t)(a / 1000000u), (float)(uint32_t)(a % 1000000u) / 1e6f};
}

static inline uint32_t pll_map_word(const pll_map_t *m, float dev)
{
    return m->base + (uint32_t)round_f(m->frac + dev * 1.048576f);
}

typedef struct {
    int seg, nd, gap, ch, step, margin;
    int64_t seg_us_x1000; /* a record's time, ns */
    pll_rec_t *chunk[PLL_CHUNKS];
    uint32_t *head;       /* a full conf buffer, then the head's word */
    dma_descriptor_t *d;  /* d[0] the head, d[1..nd] the ring */
    spi_device_handle_t sd;
    bool begun, running;
    int prev, laps;
    int64_t t0;
} pll_ring_t;

#define PLL_REC(r, k) ((r)->chunk[(k) / PLL_CR][(k) % PLL_CR])

static inline void pll_rec_put(pll_rec_t *rec, uint32_t w)
{
    rec->word[0] = (uint8_t)(w >> 24), rec->word[1] = (uint8_t)(w >> 16), rec->word[2] = (uint8_t)(w >> 8);
    rec->word[3] = (uint8_t)w;
}

/* Sample s's word (s from 0). */
static inline void pll_ring_put(pll_ring_t *r, int64_t s, uint32_t w)
{
    if (s) {
        pll_rec_put(&PLL_REC(r, (int)((uint32_t)(s - 1) % (uint32_t)r->seg)), w); /* 32 bits: 74 h at 16 kS/s */
    } else {
        uint8_t *b = (uint8_t *)&r->head[SOC_SPI_SCT_BUFFER_NUM_MAX];
        b[0] = (uint8_t)(w >> 24), b[1] = (uint8_t)(w >> 16), b[2] = (uint8_t)(w >> 8), b[3] = (uint8_t)w;
    }
}

static void pll_ring_free(pll_ring_t *r)
{
    free(r->d);
    free(r->head);
    for (int k = 0; k < PLL_CHUNKS; k++)
        free(r->chunk[k]);
    memset(r, 0, sizeof *r);
}

/* The memory, internal and DMA-capable: seg records (64 to 1024, whole allocations), the head, the descriptors. */
static esp_err_t pll_ring_alloc(pll_ring_t *r, int seg)
{
    memset(r, 0, sizeof *r);
    if (seg < PLL_CR)
        seg = 256;
    if (seg > PLL_CR * PLL_CHUNKS)
        seg = PLL_CR * PLL_CHUNKS;
    seg -= seg % PLL_CR;
    r->seg = seg;
    r->nd = seg / PLL_DR;
    r->margin = r->nd / 4 > 4 ? r->nd / 4 : 4;
    bool have = true;
    for (int k = 0; k < seg / PLL_CR; k++)
        have &= (r->chunk[k] = heap_caps_aligned_calloc(16, PLL_CR, sizeof(pll_rec_t),
                                                        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)) != NULL;
    r->head = heap_caps_aligned_calloc(16, 1, (SOC_SPI_SCT_BUFFER_NUM_MAX + 1) * 4, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    r->d = heap_caps_aligned_calloc(16, (size_t)r->nd + 1, sizeof *r->d, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (have && r->head && r->d)
        return ESP_OK;
    pll_ring_free(r);
    return ESP_ERR_NO_MEM;
}

/* The bus to SCT (the chip's device off it until pll_ring_end), the SPI's registers set for a frame by one segment
 * with w0, every record w0. gap: APB clocks between segments (0: from rate; extra: the APB clocks a segment takes past
 * its frame and gap, 0: 25, measured 2026-12-08). The chip keyed as a carrier first. */
static esp_err_t pll_ring_begin(pll_ring_t *r, uint32_t rate, int gap, int extra, uint32_t w0)
{
    const int64_t apb = 80000000, frame_apb = (int64_t)(1 + 9 * 8) * apb / st.clock_hz;
    const int64_t extra_apb = extra > 0 ? extra : 25;
    if (gap <= 0)
        gap = (int)(apb / rate - frame_apb - extra_apb);
    if (gap < 8)
        gap = 8;
    r->gap = gap;
    r->seg_us_x1000 = ((int64_t)gap + frame_apb + extra_apb) * 1000000000 / apb;
    esp_err_t e = lr2021_hal_esp_sct_begin(&st.hal, 8, 1, 16, 24, &r->sd, &r->step);
    r->begun = true;
    pll_ring_put(r, 0, w0);
    if (e == ESP_OK) { /* the driver's one segment: the word, and the registers set */
        spi_multi_transaction_t t = {.base = {.cmd = LR2021_WRITE_REG_MEM32, .addr = LR2021_REG_PLL_FREQ, .length = 32,
                                              .tx_buffer = &r->head[SOC_SPI_SCT_BUFFER_NUM_MAX]},
                                     .sct_gap_len = (uint32_t)gap};
        spi_multi_transaction_t *done;
        e = spi_device_queue_multi_trans(r->sd, &t, 1, portMAX_DELAY);
        if (e == ESP_OK)
            e = spi_device_get_multi_trans_result(r->sd, &done, pdMS_TO_TICKS(100));
        if (e != ESP_OK)
            r->step = 7;
    }
    const spi_dma_ctx_t *dc = spi_bus_get_dma_ctx(CONFIG_RDOF_LR2021_SPI_HOST);
    if (e == ESP_OK && (e = gdma_get_group_channel_id(dc->tx_dma_chan, NULL, &r->ch)) != ESP_OK)
        r->step = 8;
    if (e != ESP_OK)
        return e;
    spi_dev_t *hw = SPI_LL_GET_HW(CONFIG_RDOF_LR2021_SPI_HOST);
    spi_ll_init_conf_buffer(hw, r->head);
    r->head[SPI_LL_USER_REG_POS + SPI_LL_CONF_BUFFER_OFFSET] |= SPI_USR_CONF_NXT_M;
    for (int k = 0; k < r->seg; k++) {
        PLL_REC(r, k).bitmap = (uint32_t)SPI_LL_SCT_MAGIC_NUMBER << 28;
        pll_rec_put(&PLL_REC(r, k), w0);
    }
    r->d[0] = (dma_descriptor_t){.dw0 = {.size = (SOC_SPI_SCT_BUFFER_NUM_MAX + 1) * 4,
                                         .length = (SOC_SPI_SCT_BUFFER_NUM_MAX + 1) * 4,
                                         .owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA},
                                 .buffer = r->head, .next = &r->d[1]};
    for (int k = 0; k < r->nd; k++)
        r->d[1 + k] = (dma_descriptor_t){.dw0 = {.size = PLL_DR * sizeof(pll_rec_t), .length = PLL_DR * sizeof(pll_rec_t),
                                                 .owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA},
                                         .buffer = &PLL_REC(r, k * PLL_DR), .next = &r->d[1 + (k + 1) % r->nd]};
    return ESP_OK;
}

/* The DMA started: sample 0 goes out now. */
static esp_err_t pll_ring_go(pll_ring_t *r)
{
    spi_dev_t *hw = SPI_LL_GET_HW(CONFIG_RDOF_LR2021_SPI_HOST);
    const spi_dma_ctx_t *dc = spi_bus_get_dma_ctx(CONFIG_RDOF_LR2021_SPI_HOST);
    spi_ll_disable_intr(hw, SPI_LL_INTR_SEG_DONE); /* the driver's interrupt would find no SCT of its own */
    spi_ll_clear_intr(hw, SPI_LL_INTR_SEG_DONE | SPI_LL_INTR_TRANS_DONE);
    gdma_reset(dc->tx_dma_chan);
    spi_ll_dma_tx_fifo_reset(hw);
    spi_ll_outfifo_empty_clr(hw);
    spi_ll_dma_tx_enable(hw, true);
    r->running = true;
    const esp_err_t e = gdma_start(dc->tx_dma_chan, (intptr_t)r->d);
    r->t0 = esp_timer_get_time();
    if (e != ESP_OK) {
        r->step = 8;
        return e;
    }
    spi_ll_set_conf_phase_bits_len(hw, (uint32_t)r->gap);
    spi_ll_apply_config(hw);
    spi_ll_user_start(hw);
    return ESP_OK;
}

/* The records the DMA has started on (its prefetched descriptor's, counting laps): samples up to this one are sent
 * or going. Read at least once a lap. */
static int64_t pll_ring_at(pll_ring_t *r)
{
    const uint32_t at = gdma_ll_tx_get_prefetched_desc_addr(&GDMA, (uint32_t)r->ch);
    int p = (int)((dma_descriptor_t *)at - r->d) - 1; /* the ring's descriptor, 0..nd-1; -1: still the head */
    if (p < 0 || p >= r->nd)
        p = 0;
    if (p < r->prev)
        r->laps++;
    r->prev = p;
    return (int64_t)r->laps * r->seg + (int64_t)p * PLL_DR;
}

/* The samples free to write, [*lo, *hi), with the DMA at records abs. The SPI lags the prefetched descriptor by the
 * GDMA's FIFO and prefetch: refilling up to one descriptor behind it overwrote unsent words (2026-12-08: lines at the
 * task's wake rate), so a quarter of the ring stays behind it. */
static void pll_ring_window(const pll_ring_t *r, int64_t abs, int64_t *lo, int64_t *hi)
{
    *lo = abs + 2 * PLL_DR + 1;
    *hi = abs + r->seg - r->margin * PLL_DR + 1;
}

/* The ring's naps: a quarter of it */
static TickType_t pll_ring_nap(const pll_ring_t *r)
{
    const TickType_t t = pdMS_TO_TICKS((uint32_t)(r->seg * r->seg_us_x1000 / 4000000));
    return t ? t : 1;
}

/* The end: no next segment, the one going finishes (20 ms at most), the bus back to the chip's device. */
static esp_err_t pll_ring_end(pll_ring_t *r)
{
    esp_err_t e = ESP_OK;
    if (r->running) {
        spi_dev_t *hw = SPI_LL_GET_HW(CONFIG_RDOF_LR2021_SPI_HOST);
        const spi_dma_ctx_t *dc = spi_bus_get_dma_ctx(CONFIG_RDOF_LR2021_SPI_HOST);
        hw->user.usr_conf_nxt = 0;
        spi_ll_apply_config(hw);
        const int64_t until = esp_timer_get_time() + 20000;
        while (!hw->dma_int_raw.dma_seg_trans_done && esp_timer_get_time() < until)
            ;
        if (!hw->dma_int_raw.dma_seg_trans_done) {
            r->step = 9;
            e = ESP_ERR_TIMEOUT;
        }
        gdma_stop(dc->tx_dma_chan);
        spi_ll_clear_intr(hw, SPI_LL_INTR_SEG_DONE | SPI_LL_INTR_TRANS_DONE);
        spi_ll_enable_intr(hw, SPI_LL_INTR_SEG_DONE);
        r->running = false;
    }
    if (r->begun) {
        const esp_err_t e2 = lr2021_hal_esp_sct_end(&st.hal, r->sd);
        if (e2 != ESP_OK)
            r->step = 10 + r->step;
        if (e == ESP_OK)
            e = e2;
        r->begun = false;
        r->sd = NULL;
    }
    return e;
}
#endif /* SOC_SPI_SCT_SUPPORTED */

/* ── transmit ───────────────────────────────────────────────────────────── */

/* Half duplex: the receiver stops for each key-up (the user's choice: one chip roams every channel). The modem's
 * frequency samples (pull_freq, 48 kS/s) are pulled TX_LOOK ahead of the stream (a continuous source TX_LOOK_SLOW)
 * into a staging ring; each keyed span (a DMR burst with its ramps) goes out as one run of frequency samples (spec
 * R3.9-R3.19) keyed up at its time (lr2021_iq_transmit's at_us: within a few us, R3.48), the receiver off around it
 * (R3.16: no reset, and no CalibFE in the cell the session calibrated). The stream's gap is filled with zeros so its
 * sample count keeps real time. Stream positions map to esp_timer through an anchor taken from the sample count while
 * nothing is sent and held through a transmission, so a call's runs keep their 60 ms spacing (the gaps' fill follows
 * the same map). All of it runs in the reader: it alone touches the chip while streaming. */
#define TX_RATE 48000
#define TX_FDEV 2048     /* 32 Hz a count (R3.10) */
#define TX_STAGE 8192    /* staged samples (170 ms), a power of 2 */
#define TX_LOOK 1920     /* pulled this far ahead of now (40 ms) */
/* a continuous source's (128 ms), its turns only after reads (about every 1.4 ms): a key-up found 40 ms ahead never
 * had its span staged by its time, and every short one was dropped late (R3.67) */
#define TX_LOOK_SLOW 6144
/* samples a pull (2 ms). Keyed blocks are costly: FM 96 in 475-613 us, a DMR modem's 48 in up to 535. Half blocks
 * after reads staged a continuous source slower than real time, about 35 samples a ms (R3.67); whole blocks every
 * pass lost the RX FIFO 5-7 times before its key-up (R2.41), so it gets whole ones after reads. A turn pulls blocks
 * until TX_PULL_US has passed */
#define TX_BLOCK 96
#define TX_PULL_US 120
#define TX_MAX_RUN 4096  /* the longest span sent as one run (85 ms): a longer one is cut there */
#define TX_MERGE 192     /* keyed spans this close (4 ms) go out as one run */
/* The switch to TX starts this long before a run's time: from a running session it takes about 2.8 ms to a filled
 * FIFO (R3.48); the reader's turn comes every 1-2 ms. Less than TX_LATE_US left: the run is dropped (late), as
 * lr2021_iq_transmit would drop it once ready past its time. */
#define TX_PREP_US 5500
#define TX_LATE_US 3200
/* a continuous source's: its long run took 3.5-3.7 ms to a filled FIFO and its turn came up to 2 ms past TX_PREP_US,
 * so one built under 3.6 ms before its time was late, its first 2-4 tries 21 ms apart (R3.68) */
#define TX_PREP_SLOW_US 7000
#define TX_LATE_SLOW_US 3900
#define TX_HOLD_US 300000 /* the anchor held this long after a run */

/* A source that renders I/Q (an AM signal: iq_now) is staged as polar samples instead, I/Q int8 through the PA's
 * measured AM curve (lr2021_polar_iq8, spec R3.22-R3.27), and its runs go out as IQ_POLAR: the magnitude drives the
 * PA. The curve is the one table measured (920 MHz, +22 dBm, 48 kS/s). */
enum { K_KEYED = 1, K_IQ = 2 }; /* stage.k */

EXT_RAM_BSS_ATTR static struct {
    int8_t iq[2 * TX_STAGE]; /* or polar I/Q samples (K_IQ) */
    uint8_t k[TX_STAGE]; /* K_* */
    int16_t off[TX_STAGE]; /* the carrier offset taken out of s (Hz, the source's carrier_off): its run's carrier moves */
    /* frequency samples, Hz (the PLL-word FM's words as they are; a FIFO run's as lr2021_raw_freq_sample would make
     * them, rounded twice: stage_bytes). Kept in Hz, not converted as pulled: a ring's key-up never needs the FIFO's
     * samples, and the conversion's float division and roundf were a quarter of the reader's time (2026-12-08) */
    int16_t hz[TX_STAGE];
} stage;

static struct {
    const rdof_fe_tx_source_t *volatile src;
    volatile double power, hz; /* dBm (tx_set), the carrier (tx_tune, 0 until then) */
    int64_t pos;               /* the next sample to pull (0: none pulled yet) */
    int64_t key;               /* the first keyed sample staged and not sent yet, or -1 */
    bool hold;                 /* the anchor held: a transmission on */
    bool slow;                 /* a continuous source: TX_LOOK_SLOW ahead, its turns after reads but between runs */
    int blk_us;                /* the slowest keyed block, for the log */
    int64_t a_pos, a_us;       /* the anchor: stream sample a_pos (48 kS/s) at esp_timer a_us */
    int64_t last_us;           /* the last run's end */
    /* this transmission's, for its log line */
    unsigned runs, late, early, failed, cut, underflows, calibrated, late_turn;
    int err_min, err_max;      /* key-up's time against the run's, us */
    int64_t zeros;             /* samples filled in */
    double sent_dbm;           /* the power the last run went out at, at the antenna */
    double sent_hz;            /* its carrier (tx.hz may be retuned before the log line: the roamer's, after a job) */
    double sent_chip;          /* the chip's setting for it */
    bool sent_pa;              /* through the PA, else the bypass */
    lr2021_err_t last_err;
    unsigned long_runs, long_seams; /* long key-ups (tx_run_long), their seams */
    unsigned caught_up;             /* long key-ups already due, started from a later sample */
    int64_t caught_up_samples;      /* the samples skipped for them */
    int64_t long_skipped;           /* samples skipped at the seams */
    int long_seam_us;
    int64_t long_run;               /* the last long key-up's run length */
    int long_seam_at;               /* where its seams fell: samples after the slot's start (-1: not placed) */
    unsigned seam_moved;            /* long key-ups started later to place their seams */
    int64_t seam_moved_samples;     /* the samples skipped for them */
    int64_t slot_ref;               /* a slot's start in the stream, from the last key-on (-1: none yet) */
    int seam_gap[RDOF_SEAM_FIRST];  /* the first seams' restarts, us, learned (-1: not yet; tx_seam_core.h) */
    int seam_first_us[RDOF_SEAM_FIRST]; /* the skips the last long key-up's first seams took */
    double long_s;                  /* seconds sent in long key-ups */
    unsigned polar;                 /* runs sent as polar I/Q */
    unsigned pll_runs, pll_late, pll_nomem, pll_wakes; /* PLL-word key-ups (tx_run_pll), words too late, no memory */
    int64_t pll_cpu_us, pll_air_us, pll_fill_us, pll_zero_us;
    int pll_step;                   /* the last one's failing step (pll_ring_t.step), 0 none */
} tx = {.key = -1, .slot_ref = -1, .seam_gap = {-1, -1}};

static int64_t tx_now48(int64_t us) { return tx.a_pos + (us - tx.a_us) * TX_RATE / 1000000; }
static int64_t tx_at_us(int64_t pos) { return tx.a_us + (pos - tx.a_pos) * 1000000 / TX_RATE; }
/* The stream's count at 48 kS/s, and a 48 kS/s position as the chip's count. */
static int64_t rx48(void) { return rx_count * TX_RATE * (int64_t)st.native_den / (int64_t)st.native_num; }
static int64_t native_at(int64_t pos48) { return pos48 * (int64_t)st.native_num / ((int64_t)TX_RATE * st.native_den); }

/* Pull the source up to sample upto, a block at a time, at most blocks of them, into the stage;
 * note the first keyed sample. */
/* wait: for the source's lock (inside a run being built); else a busy source ends this turn's fill */
static void tx_block_cost(int us)
{
    if (us > tx.blk_us)
        tx.blk_us = us;
}

/* Unkeyed samples from tx.pos to `to`, the source not pulled for them. Only their flags: no run reaches back past
 * the key-up after them, and all four arrays were 43 KB of PSRAM in one turn */
static void tx_skip(int64_t to)
{
    for (; tx.pos < to;) {
        const size_t at = (size_t)(tx.pos & (TX_STAGE - 1));
        const size_t n = (size_t)(to - tx.pos < (int64_t)(TX_STAGE - at) ? to - tx.pos : (int64_t)(TX_STAGE - at));
        memset(&stage.k[at], 0, n);
        tx.pos += (int64_t)n;
    }
}

static void tx_fill(int64_t upto, int blocks, bool wait)
{
    EXT_RAM_BSS_ATTR static float hz[TX_BLOCK], env[TX_BLOCK];
    EXT_RAM_BSS_ATTR static rdof_cf_t x[TX_BLOCK];
    EXT_RAM_BSS_ATTR static int8_t q[2 * TX_BLOCK];
    const rdof_fe_tx_source_t *src = tx.src;
    while (src && tx.pos < upto && blocks-- > 0) {
        tx.slow = src->continuous && src->continuous(src->ctx);
        if (tx.slow && !tx.hold && tx.key < 0 && !wait) {
            /* a transmission of a continuous source (no slot grid) starts no nearer than its look-ahead: one that
             * just opened at the frontier, TX_LOOK ahead, was dropped late (R3.67). Only at its opening, the stage
             * still TX_LOOK ahead: later, a reader a few ms behind would skip the source and stretch its gaps */
            const int64_t now48 = tx_now48(esp_timer_get_time());
            if (tx.pos <= now48 + TX_LOOK + TX_BLOCK)
                tx_skip(now48 + TX_LOOK_SLOW - TX_BLOCK);
        }
        const int n = TX_BLOCK;
        const int64_t t0 = esp_timer_get_time();
        if (src->iq_now && src->iq_now(src->ctx)) { /* polar I/Q */
            const int got = src->try_pull_iq && !wait ? src->try_pull_iq(src->ctx, tx.pos, x, n)
                                                      : src->pull_iq(src->ctx, tx.pos, x, n);
            if (got < 0) {
                tx_busy++;
                return;
            }
            lr2021_polar_iq8((const float *)x, n, 1.0f, 0, &lr2021_am_w12_920, q);
            for (int i = 0; i < n; i++) {
                const int64_t p = tx.pos + i;
                const size_t at = (size_t)(p & (TX_STAGE - 1));
                const bool k = got > 0 && (x[i].re != 0 || x[i].im != 0);
                stage.iq[2 * at] = k ? q[2 * i] : 0; /* zeros: the PA off (R3.22) */
                stage.iq[2 * at + 1] = k ? q[2 * i + 1] : 0;
                stage.k[at] = k ? K_KEYED | K_IQ : 0;
                stage.off[at] = 0;
                if (k && tx.key < 0)
                    tx.key = p;
            }
            tx.pos += n;
            if (!wait && got > 0)
                tx_block_cost((int)(esp_timer_get_time() - t0));
            continue;
        }
        const int got = src->try_pull_freq && !wait ? src->try_pull_freq(src->ctx, tx.pos, hz, env, n)
                                           : src->pull_freq(src->ctx, tx.pos, hz, env, n);
        if (got < 0) {
            tx_busy++;
            return; /* staged ahead: the next turn catches up */
        }
        const bool keyed = got > 0;
        if (!keyed && (tx.pos & (TX_STAGE - 1)) + n <= TX_STAGE && hz[0] == hz[n - 1]) {
            /* idle, the bare carrier: one value for the block (the reader's turn while nothing is sent was
             * about a ninth of core 0, and cost the RX FIFO samples) */
            const size_t at = (size_t)(tx.pos & (TX_STAGE - 1));
            memset(&stage.k[at], 0, sizeof stage.k[0] * n);
            memset(&stage.off[at], 0, sizeof stage.off[0] * n);
            const int16_t h = (int16_t)(hz[0] > 32767.0f ? 32767 : hz[0] < -32767.0f ? -32767 : round_f(hz[0]));
            for (int i = 0; i < n; i++)
                stage.hz[at + i] = h;
            tx.pos += n;
            continue;
        }
        /* a sweep's carrier offset moves the run's carrier rather than spend the samples' +-4064 Hz (a DMR burst
         * peaks near 3.7 kHz) */
        const float co = src->carrier_off ? src->carrier_off(src->ctx) : 0.0f;
        const int16_t coi = (int16_t)lrintf(co);
        for (int i = 0; i < n; i++) {
            const int64_t p = tx.pos + i;
            const bool k = keyed && env[i] > 0;
            const float h = hz[i] - (float)coi;
            stage.hz[p & (TX_STAGE - 1)] = (int16_t)(h > 32767.0f ? 32767 : h < -32767.0f ? -32767 : round_f(h));
            stage.off[p & (TX_STAGE - 1)] = coi;
            stage.k[p & (TX_STAGE - 1)] = k ? K_KEYED : 0;
            if (k && tx.key < 0)
                tx.key = p;
        }
        tx.pos += n;
        if (!wait && keyed) /* a wait is not its cost */
            tx_block_cost((int)(esp_timer_get_time() - t0));
    }
}

/* Zeros into the stream for n samples (the receiver off): its count keeps real time. */
static void tx_zero_fill(int64_t n)
{
    EXT_RAM_BSS_ATTR static uint8_t z[1024];
    const size_t sb = (size_t)st.sbytes, max = sizeof z / sb;
    tx.zeros += n;
    while (n > 0) {
        const size_t k = n > (int64_t)max ? max : (size_t)n;
        size_t sent = ring_put(z, k * sb);
        rx_count += (int64_t)k;
        portENTER_CRITICAL(&st.lock);
        st.stats.bytes_filled += sent;
        portEXIT_CRITICAL(&st.lock);
        n -= (int64_t)k;
    }
}

/* A staged sample (Hz) as a FIFO frequency sample at TX_FDEV (lr2021_raw_freq_sample: 32 Hz a count, halves away
 * from 0), in integers. */
static inline int8_t freq_byte(int h)
{
    const int c = h >= 0 ? (h + 16) >> 5 : -((-h + 16) >> 5);
    _Static_assert(TX_FDEV / 64 == 32, "32 Hz a count");
    return (int8_t)(c < -128 ? -128 : c > 127 ? 127 : c);
}

/* k staged samples from at as FIFO bytes into buf: one a sample (frequency), two (polar I/Q). */
static void stage_bytes(int64_t at, size_t k, bool iq, uint8_t *buf)
{
    for (size_t j = 0; j < k; j++) {
        const size_t s = (size_t)((at + (int64_t)j) & (TX_STAGE - 1));
        if (iq)
            buf[2 * j] = (uint8_t)stage.iq[2 * s], buf[2 * j + 1] = (uint8_t)stage.iq[2 * s + 1];
        else
            buf[j] = (uint8_t)freq_byte(stage.hz[s]);
    }
}

/* The staged samples from at to end, as FIFO bytes (lr2021_iq_transmit's pull). */
struct stage_span {
    int64_t at, end;
    bool iq;
};

static size_t stage_pull(void *ctx, uint8_t *buf, size_t max)
{
    struct stage_span *p = ctx;
    const size_t sb = p->iq ? 2 : 1, room = max / sb;
    const size_t k = p->end - p->at < (int64_t)room ? (size_t)(p->end - p->at) : room;
    stage_bytes(p->at, k, p->iq, buf);
    p->at += (int64_t)k;
    return k * sb;
}

/* One run: n staged samples from k0 on, keyed up at esp_timer t_key (lr2021_iq_transmit: the receiver paused and
 * back after), then the gap filled. The caller holds the lock, in a session. */
/* The path and the chip's setting for the power asked (tx.power, at the antenna), at the carrier. */
static rdof_txpower_path_t tx_path(void)
{
    const rdof_txpower_path_t p = rdof_txpower_path(&tx_paths, tx.power, pa_band(tx.hz));
    tx.sent_hz = tx.hz;
    tx.sent_dbm = p.out_dbm;
    tx.sent_chip = p.chip_dbm;
    tx.sent_pa = p.pa;
    return p;
}

static void tx_run(int64_t k0, int n, int64_t t_key)
{
    const bool polar = stage.k[k0 & (TX_STAGE - 1)] & K_IQ;
    tx.polar += polar;
    const rdof_txpower_path_t path = tx_path();
    const lr2021_iq_tx_t t = {
        .mode = polar ? LR2021_TX_IQ_POLAR : LR2021_TX_FREQ,
        .center_hz = tx.hz + (polar ? 0 : stage.off[k0 & (TX_STAGE - 1)]),
        .ppm = carrier_ppm(),
        .rate = TX_RATE,
        .fdev_hz = TX_FDEV,
        .power_dbm = path.chip_dbm,
        .pa = path.pa ? LR2021_TX_PA_BAND : LR2021_TX_PA_OFF,
        .samples = (uint64_t)n,
        .at_us = t_key,
    };
    struct stage_span span = {k0, k0 + n, polar};
    lr2021_tx_stream_stats_t s;
    if (lr2021_iq_tx_calibrates(&iq, &t))
        tx.calibrated++;
    const lr2021_err_t e = lr2021_iq_transmit(&iq, &t, stage_pull, &span, &s);
    clk_break = true; /* the receiver was off */
    if (s.late) {
        tx.late++;
    } else if (s.early) {
        tx.early++;
    } else if (e == ESP_OK) {
        const int err = (int)(s.key_us - t_key);
        if (!tx.runs || err < tx.err_min)
            tx.err_min = err;
        if (!tx.runs || err > tx.err_max)
            tx.err_max = err;
        tx.runs++;
    }
    if (s.tx_flags & LR2021_FIFO_UNDERFLOW)
        tx.underflows++;
    if (e != ESP_OK && !s.late && !s.early) {
        tx.failed++;
        tx.last_err = e;
    }
    tx.last_us = esp_timer_get_time();
    /* the session didn't come back (lr2021_iq_transmit's restart failed): the reader starts a new one */
    const int64_t gap = native_at(tx_now48(esp_timer_get_time())) - rx_count;
    if (gap > 0 && gap < (int64_t)(st.native * 0.5))
        tx_zero_fill(gap);
}

/* A key-up longer than TX_MAX_RUN (a repeater's downlink, bench_tx outbound): one streamed transmission in runs of
 * about 1.35 s, fed from the stage and then from the source as the FIFO takes them, until the source stays
 * unkeyed for TX_MERGE samples. Each run after the first starts its TX_DONE delay late (R3.49: 161-180 us for
 * freq once settled, the first few seams up to 230), so that much is skipped at each seam and the stream's later samples keep the anchor's time. The receiver
 * is off throughout: its stream is filled with zeros up to real time as it goes.
 * A freq run is 45 slots less the seam's skip (about 8 samples, tx_seam_core.h), so a run and its seam span 45 slots
 * and every seam falls at one place in the slot: TX_SEAM_AT, away from the sync. Runs of exactly 45 slots put each
 * seam 0.8 of a symbol later in the slot than the one before, and about 2 minutes into a key-up the seams reached
 * the sync. The slot's start comes from the key-on: the DMR modulator's first keyed sample is TX_KEY_LEAD samples
 * ahead of its slot's (its 4-symbol ramp and half a symbol, at 10 samples a symbol). */
#define TX_LONG_RUN_MAX 65535 /* a freq run's 16-bit count (R3.43) */
#define TX_LONG_RUN_IQ 32400 /* 0.675 s: an I/Q run's bytes are the 16-bit count (R3.43) */
#define TX_SEAM_US 171    /* the seam's delay when none is learned yet (R3.49) */
#define TX_SEAM1_US 210   /* the first seams' delay when none is learned yet (R3.49: 190-230) */
#define TX_SLOT 1440      /* a DMR slot at TX_RATE: 30 ms */
#define TX_KEY_LEAD 44    /* a key-up's first keyed sample, before its slot's start (rdof_mod_key_on, ramp 4) */
#ifdef CONFIG_RDOF_LR2021_SEAM_AT
#define TX_SEAM_AT CONFIG_RDOF_LR2021_SEAM_AT
#else
#define TX_SEAM_AT 1388   /* the seams' place, samples after the slot's start: the last 5 symbols of the burst before */
#endif
#define TX_SEAM_TOL 40    /* seams within this of TX_SEAM_AT stay where a key-up from its key-on puts them */

struct long_span {
    int64_t at;       /* the next sample to send */
    int64_t end;      /* past the last keyed sample found */
    int64_t sent;     /* samples sent */
    int64_t run;      /* a run's samples (rdof_seam_run, or TX_LONG_RUN_IQ) */
    bool iq;
    int16_t off;      /* the carrier's offset (stage.off): a keyed sample at another ends the transmission */
    double skip;      /* samples owed to the seams, not yet skipped */
    int seam_us;
    unsigned seams;
    int64_t skipped;
    const lr2021_tx_stream_stats_t *st; /* the stream's counts, live */
    int runs_seen;
    int64_t done_us[16];                /* each run's TX_DONE as the stream saw it */
};

static size_t long_pull(void *ctx, uint8_t *buf, size_t max)
{
    struct long_span *p = ctx;
    while (p->st && p->runs_seen < p->st->runs) {
        if (p->runs_seen < 16)
            p->done_us[p->runs_seen] = p->st->end_us;
        p->runs_seen++;
    }
    const int64_t gap = native_at(tx_now48(esp_timer_get_time())) - rx_count;
    if (gap > 0 && gap < (int64_t)(st.native * 0.5))
        tx_zero_fill(gap);
    if (p->sent && p->sent % p->run == 0 && p->seams < p->sent / p->run) { /* a seam: skip its delay */
        p->seams++;
        hang_watch_feed(); /* a key-up past the watchdog's 30 s never gets back to the reader's loop */
        const int us = p->iq ? p->seam_us : rdof_seam_skip_us(tx.seam_gap, (int)p->seams, TX_SEAM1_US, p->seam_us);
        if (p->seams <= RDOF_SEAM_FIRST)
            tx.seam_first_us[p->seams - 1] = us;
        p->skip += us * (TX_RATE / 1e6);
        const int64_t k = (int64_t)p->skip;
        p->skip -= (double)k;
        p->at += k;
        p->skipped += k;
        if (p->end < p->at)
            p->end = p->at;
    }
    /* keyed up to end; past it, keyed again within TX_MERGE goes on, else the transmission ends */
    while (p->at + TX_MERGE >= p->end) {
        while (tx.src && tx.pos < p->end + TX_MERGE + TX_BLOCK && tx.pos - p->at < TX_STAGE - TX_BLOCK)
            tx_fill(tx.pos + TX_BLOCK, 1, true);
        int64_t g = p->end;
        while (g < tx.pos && !stage.k[g & (TX_STAGE - 1)])
            g++;
        if (g < tx.pos && stage.off[g & (TX_STAGE - 1)] != p->off)
            break; /* a sweep's next step: the carrier moves, a transmission of its own */
        if (g < tx.pos) {
            while (g < tx.pos && stage.k[g & (TX_STAGE - 1)] && stage.off[g & (TX_STAGE - 1)] == p->off)
                g++;
            p->end = g;
            continue;
        }
        if (!tx.src || tx.pos >= p->end + TX_MERGE)
            break; /* no more keyed samples: the end */
    }
    if (p->at >= p->end)
        return 0;
    /* a run's last byte goes in on its own, so the seam falls where it's counted */
    const int64_t to_seam = p->run - p->sent % p->run;
    const size_t sb = p->iq ? 2 : 1;
    size_t k = (size_t)(p->end - p->at);
    if (k > max / sb)
        k = max / sb;
    if ((int64_t)k > to_seam)
        k = (size_t)to_seam;
    stage_bytes(p->at, k, p->iq, buf);
    p->at += (int64_t)k;
    p->sent += (int64_t)k;
    return k * sb;
}

/* The long transmission from k0 (the key-up's first sample sent; key, its first keyed sample), keyed up at esp_timer
 * t_key. Returns where it stopped (the first sample not sent). The caller holds the lock, in a session. */
static int64_t tx_run_long(int64_t key, int64_t k0, int64_t k1, int64_t t_key)
{
    const bool polar = stage.k[k0 & (TX_STAGE - 1)] & K_IQ;
    const lr2021_tx_mode_t mode = polar ? LR2021_TX_IQ_POLAR : LR2021_TX_FREQ;
    const bool same = iq.tx_learned_for == ((uint32_t)mode << 24 ^ TX_RATE);
    const int learned = !same ? -1 : iq.tx_learned[1] >= 0 ? iq.tx_learned[1] : iq.tx_learned[0];
    /* TX_DONE is timed on esp_timer, the run's samples on the chip's crystal: a run lasts its ppm longer (-28 ppm: 38
     * us in 1.35 s), which read as seam (R3.61) */
    const double slow_us = -carrier_ppm() * 1e-6 * (TX_LONG_RUN_MAX * 1e6 / TX_RATE);
    const int seam_us = learned > 0 ? (int)fmax(0.0, lround(learned - (polar ? 0.0 : slow_us))) : TX_SEAM_US;
    int64_t run = TX_LONG_RUN_IQ;
    tx.long_seam_at = -1;
    /* a bench signal (no slots): the same runs, its seams wherever they fall. Runs of 65 535 for one ended every
     * other one 2 ms late (R3.62) */
    const bool slots = !(tx.src && tx.src->continuous && tx.src->continuous(tx.src->ctx));
    if (!polar)
        run = rdof_seam_run(seam_us * (TX_RATE / 1e6), TX_LONG_RUN_MAX, TX_SLOT);
    if (!polar && slots) {
        /* a key-on (unkeyed just before): its slot's start; a key-up straight on from a run keeps the last one */
        if (key > 0 && !stage.k[(key - 1) & (TX_STAGE - 1)])
            tx.slot_ref = key + TX_KEY_LEAD;
        if (tx.slot_ref >= 0) {
            const int64_t s = rdof_seam_start(k0, run, TX_SLOT, tx.slot_ref, TX_SEAM_AT, TX_SEAM_TOL);
            if (s > k0) { /* later, the samples before skipped: at most a slot */
                tx.seam_moved++;
                tx.seam_moved_samples += s - k0;
                k0 = s;
                t_key = tx_at_us(s);
                while (tx.src && tx.pos <= s) /* staged: its carrier offset is read below */
                    tx_fill(tx.pos + TX_BLOCK, 1, true);
                if (k1 < k0)
                    k1 = k0;
            }
            tx.long_seam_at = (int)rdof_seam_phase(k0, run, TX_SLOT, tx.slot_ref);
        }
    }
    tx.long_run = run;
    tx.polar += polar;
    const rdof_txpower_path_t path = tx_path();
    const lr2021_iq_tx_t t = {
        .mode = mode,
        .center_hz = tx.hz + stage.off[k0 & (TX_STAGE - 1)],
        .ppm = carrier_ppm(),
        .rate = TX_RATE,
        .fdev_hz = TX_FDEV,
        .power_dbm = path.chip_dbm,
        .pa = path.pa ? LR2021_TX_PA_BAND : LR2021_TX_PA_OFF,
        .samples = (uint64_t)run,
        .streamed = true,
        .at_us = t_key,
    };
    /* static: this runs deep in the reader's stack (the modem's pull inside the stream's), the reader alone */
    EXT_RAM_BSS_ATTR static lr2021_tx_stream_stats_t s;
    EXT_RAM_BSS_ATTR static struct long_span span;
    span = (struct long_span){.at = k0, .end = k1, .run = run, .iq = polar, .off = stage.off[k0 & (TX_STAGE - 1)],
                              .seam_us = seam_us, .st = &s};
    if (lr2021_iq_tx_calibrates(&iq, &t))
        tx.calibrated++;
    const lr2021_err_t e = lr2021_iq_transmit(&iq, &t, long_pull, &span, &s);
    clk_break = true;
    if (s.late) {
        tx.late++;
    } else if (s.early) {
        tx.early++;
    } else if (e == ESP_OK) {
        const int err = (int)(s.key_us - t_key);
        if (!tx.runs || err < tx.err_min)
            tx.err_min = err;
        if (!tx.runs || err > tx.err_max)
            tx.err_max = err;
        tx.runs++;
    }
    if (s.tx_flags & LR2021_FIFO_UNDERFLOW)
        tx.underflows++;
    if (e != ESP_OK && !s.late && !s.early) {
        tx.failed++;
        tx.last_err = e;
    }
    {
        EXT_RAM_BSS_ATTR static char line[160];
        int n = s.late ? snprintf(line, sizeof line, "TX long: late, nothing sent")
                       : snprintf(line, sizeof line, "TX long: key-up %+d us; TX_DONE past each run's length:",
                                  (int)(s.key_us - t_key));
        for (int i = 0; i < span.runs_seen && i < 12 && n < (int)sizeof line - 8; i++)
            n += snprintf(line + n, sizeof line - n, " %d",
                          (int)(span.done_us[i] - (i ? span.done_us[i - 1] : s.key_us) - run * 1000000LL / TX_RATE));
        say("%s", line); /* the log from the timer's task, not the reader's stack */
    }
    if (!polar) { /* the freq runs' first seams (the stream's learned delays are per mode as well) */
        const int n = span.runs_seen < 16 ? span.runs_seen : 16;
        rdof_seam_learn(tx.seam_gap, span.done_us, n, run * 1e6 / TX_RATE * (1.0 - carrier_ppm() * 1e-6));
    }
    tx.long_runs++;
    tx.long_seams += span.seams;
    tx.long_skipped += span.skipped;
    tx.long_seam_us = span.seam_us;
    tx.long_s += span.sent / (double)TX_RATE;
    tx.last_us = esp_timer_get_time();
    const int64_t gap = native_at(tx_now48(esp_timer_get_time())) - rx_count;
    if (gap > 0 && gap < (int64_t)(st.native * 0.5))
        tx_zero_fill(gap);
    /* late: nothing went, though the prefill took its samples; from k0 again, so the next try catches up once in
     * place of losing a prefill (21 ms) at each late try (R3.68) */
    return s.late ? k0 : span.at;
}

#if SOC_SPI_SCT_SUPPORTED
/* A long key-up of a narrow source (its band at most a quarter of PLL_RATE: an FM bench signal's voice band) goes out
 * as FM by the PLL's word from the DMA ring (pll_ring_*, spec R3.65): a carrier keyed through lr2021_iq_transmit (CW,
 * the RF switch held, the receiver paused and back after), its word PLL_RATE times a second, each the mean of
 * PLL_DEC staged samples (the mean frequency keeps the phase at each word's end). No FIFO: no runs, no seams, and no
 * deviation limit. The ring starts a ms or so after the key-up, from the stream's sample then, so the signal keeps
 * its time. The source is pulled as the ring goes; the transmission ends as tx_run_long's does: unkeyed for TX_MERGE,
 * or keyed with the carrier elsewhere. */
#define PLL_RATE 16000
#define PLL_DEC (TX_RATE / PLL_RATE)
#define PLL_SEG 256 /* records: 16 ms at 16 kS/s, 2 KB of internal DMA memory */

static bool tx_pll_fits(bool polar)
{
    const rdof_fe_tx_source_t *src = tx.src;
    if (polar || !src || !src->freq_bw)
        return false;
    const double bw = src->freq_bw(src->ctx);
    return bw > 0 && bw <= PLL_RATE / 4;
}

struct pll_span {
    pll_ring_t ring;
    pll_map_t pm;
    int64_t base; /* the stream sample ring sample 0 starts at */
    int64_t end;  /* past the last keyed sample found */
    int16_t off;  /* the carrier's offset (stage.off) */
    bool last;    /* the end found */
    int64_t done; /* ring samples sent (at the end) */
    unsigned late, wakes;
    int64_t cpu_us, fill_us, zero_us; /* in all; pulling the source; the receiver's zeros */
};

/* The stage pulled on past stream sample upto; the end moved on over keyed samples at the span's carrier and gaps
 * under TX_MERGE. */
static void pll_span_scan(struct pll_span *p, int64_t upto)
{
    const int64_t target = upto + TX_MERGE + TX_BLOCK;
    while (tx.src && tx.pos < target)
        tx_fill(tx.pos + TX_BLOCK, 1, true);
    for (int64_t g = p->end; !p->last && g < tx.pos; g++) {
        const size_t a = (size_t)(g & (TX_STAGE - 1));
        if (stage.k[a] && stage.off[a] != p->off)
            p->last = true; /* a sweep's next step: the carrier moves, a transmission of its own */
        else if (stage.k[a])
            p->end = g + 1;
        else if (g - p->end >= TX_MERGE)
            p->last = true;
    }
    if (!tx.src && tx.pos <= p->end + TX_MERGE)
        p->last = true;
}

/* Ring sample j's word: the mean of its PLL_DEC staged samples (the carrier past the end). */
static uint32_t pll_span_word(const struct pll_span *p, int64_t j)
{
    const int64_t s = p->base + j * PLL_DEC;
    if (s + PLL_DEC > p->end || s + PLL_DEC > tx.pos)
        return pll_map_word(&p->pm, 0.0f);
    int sum = 0;
    for (int k = 0; k < PLL_DEC; k++)
        sum += stage.hz[(s + k) & (TX_STAGE - 1)];
    return pll_map_word(&p->pm, (float)sum * (1.0f / PLL_DEC));
}

/* lr2021_iq_transmit's keyed: the ring, the carrier on. */
static lr2021_err_t pll_keyed(void *ctx, int64_t key_us)
{
    struct pll_span *p = ctx;
    pll_ring_t *r = &p->ring;
    esp_err_t e = pll_ring_begin(r, PLL_RATE, 0, 0, pll_map_word(&p->pm, 0.0f));
    /* from the stream's sample now (the bus taken took a ms or so), on the PLL_DEC grid from the key-up */
    const int64_t now48 = tx_now48(esp_timer_get_time()) + 48; /* the DMA starts about 1 ms on */
    if (now48 > p->base)
        p->base += (now48 - p->base + PLL_DEC - 1) / PLL_DEC * PLL_DEC;
    if (p->end < p->base)
        p->end = p->base;
    int64_t put = 0;
    if (e == ESP_OK) {
        pll_span_scan(p, p->base + (int64_t)PLL_DEC * (r->seg + 1));
        for (; put <= r->seg; put++)
            pll_ring_put(r, put, pll_span_word(p, put));
        e = pll_ring_go(r);
    }
    const TickType_t nap = pll_ring_nap(r);
    int64_t abs = 0, moved_us = esp_timer_get_time();
    while (e == ESP_OK) {
        vTaskDelay(nap);
        const int64_t a = esp_timer_get_time();
        hang_watch_feed(); /* a key-up past the watchdog's 30 s never gets back to the reader's loop */
        const int64_t gap = native_at(tx_now48(a)) - rx_count; /* the receiver's stream kept at real time */
        if (gap > 0 && gap < (int64_t)(st.native * 0.5))
            tx_zero_fill(gap);
        const int64_t az = esp_timer_get_time();
        p->zero_us += az - a;
        const int64_t was = abs;
        abs = pll_ring_at(r);
        if (abs != was)
            moved_us = a;
        else if (a - moved_us > 200000) {
            e = ESP_ERR_TIMEOUT; /* the DMA isn't moving */
            r->step = 11;
            break;
        }
        const int64_t last_j = (p->end - p->base + PLL_DEC - 1) / PLL_DEC; /* ring samples the keyed span takes */
        if (p->last && abs >= last_j)
            break;
        int64_t lo, hi;
        pll_ring_window(r, abs, &lo, &hi);
        if (put < lo) {
            p->late += (unsigned)(lo - put);
            put = lo;
        }
        pll_span_scan(p, p->base + (int64_t)PLL_DEC * hi);
        p->fill_us += esp_timer_get_time() - az;
        for (; put < hi; put++)
            pll_ring_put(r, put, pll_span_word(p, put));
        p->wakes++;
        p->cpu_us += esp_timer_get_time() - a;
    }
    p->done = abs;
    const esp_err_t e2 = pll_ring_end(r);
    return e != ESP_OK ? e : e2;
}

/* The long key-up from k0 (key: its first keyed sample; k1: past the keyed samples staged) as PLL-word FM, keyed up at
 * esp_timer t_key. Returns where it stopped (the first sample not sent), or -1 with nothing sent (no memory for the
 * ring: tx_run_long sends it). The caller holds the lock, in a session. */
static int64_t tx_run_pll(int64_t key, int64_t k0, int64_t k1, int64_t t_key)
{
    (void)key;
    EXT_RAM_BSS_ATTR static struct pll_span span;
    memset(&span, 0, sizeof span);
    if (pll_ring_alloc(&span.ring, PLL_SEG) != ESP_OK) {
        tx.pll_nomem++;
        return -1;
    }
    const double hz = tx.hz + stage.off[k0 & (TX_STAGE - 1)];
    span.pm = pll_map(lr2021_freq_corrected(hz, carrier_ppm()));
    span.base = k0;
    span.end = k1 > k0 ? k1 : k0;
    span.off = stage.off[k0 & (TX_STAGE - 1)];
    const rdof_txpower_path_t path = tx_path();
    const lr2021_iq_tx_t t = {
        .mode = LR2021_TX_CW,
        .center_hz = hz,
        .ppm = carrier_ppm(),
        .power_dbm = path.chip_dbm,
        .pa = path.pa ? LR2021_TX_PA_BAND : LR2021_TX_PA_OFF,
        .at_us = t_key,
        .keyed = pll_keyed,
        .keyed_ctx = &span,
    };
    lr2021_tx_stream_stats_t s;
    if (lr2021_iq_tx_calibrates(&iq, &t))
        tx.calibrated++;
    const lr2021_err_t e = lr2021_iq_transmit(&iq, &t, NULL, NULL, &s);
    clk_break = true;
    if (s.late) {
        tx.late++;
    } else if (e == ESP_OK) {
        const int err = (int)(s.key_us - t_key);
        if (!tx.runs || err < tx.err_min)
            tx.err_min = err;
        if (!tx.runs || err > tx.err_max)
            tx.err_max = err;
        tx.runs++;
    } else {
        tx.failed++;
        tx.last_err = e;
        tx.pll_step = span.ring.step;
    }
    tx.pll_runs++;
    tx.pll_late += span.late;
    tx.pll_wakes += span.wakes;
    tx.pll_cpu_us += span.cpu_us;
    tx.pll_fill_us += span.fill_us;
    tx.pll_zero_us += span.zero_us;
    tx.pll_air_us += span.done * 1000000 / PLL_RATE;
    tx.long_s += span.done / (double)PLL_RATE;
    pll_ring_free(&span.ring);
    tx.last_us = esp_timer_get_time();
    const int64_t gap = native_at(tx_now48(esp_timer_get_time())) - rx_count;
    if (gap > 0 && gap < (int64_t)(st.native * 0.5))
        tx_zero_fill(gap);
    if (s.late)
        return k1;
    const int64_t stop = span.base + span.done * PLL_DEC;
    return span.last && stop >= span.end ? span.end : stop > k0 ? stop : k1;
}
#endif

/* The end of a transmission: its line in the log, the counts cleared. */
static void tx_said(void)
{
    if (tx.runs || tx.late || tx.early || tx.failed)
        say("TX at %.5f MHz, %.1f dBm (the chip at %.1f, through the %s): %u runs (%u polar), %u late, %u early "
            "(R3.17), %u failed%s%s, %u cut, %u underflows, %u calibrated; key-up %+d to %+d us of its time; %lld "
            "samples filled",
            (tx.sent_hz > 0 ? tx.sent_hz : tx.hz) / 1e6, tx.sent_dbm, tx.sent_chip, tx.sent_pa ? "PA" : "bypass",
            tx.runs, tx.polar, tx.late, tx.early, tx.failed, tx.failed ? ": " : "",
            tx.failed ? esp_err_to_name(tx.last_err) : "", tx.cut, tx.underflows, tx.calibrated, tx.err_min,
            tx.err_max, (long long)tx.zeros);
    if (tx.runs || tx.late)
        say("TX: %u late at the turn (under TX_LATE_US before its time); blocks of %d, a keyed one %d us at most",
            tx.late_turn, TX_BLOCK, tx.blk_us);
#if SOC_SPI_SCT_SUPPORTED
    if (tx.pll_runs || tx.pll_nomem)
        say("TX: %u PLL-word key-ups at %d S/s, %.2f s, %u words late, %u wakes, %.2f%% of a core; %u without memory "
            "for the ring (sent as runs)%s; of the core %.2f%% the source's pulls, %.2f%% the receiver's zeros",
            tx.pll_runs, PLL_RATE, tx.pll_air_us / 1e6, tx.pll_late, tx.pll_wakes,
            tx.pll_air_us ? 100.0 * (double)tx.pll_cpu_us / (double)tx.pll_air_us : 0.0, tx.pll_nomem,
            tx.pll_step ? "; the last failed" : "",
            tx.pll_air_us ? 100.0 * (double)tx.pll_fill_us / (double)tx.pll_air_us : 0.0,
            tx.pll_air_us ? 100.0 * (double)tx.pll_zero_us / (double)tx.pll_air_us : 0.0);
    tx.pll_runs = tx.pll_late = tx.pll_nomem = tx.pll_wakes = 0;
    tx.pll_cpu_us = tx.pll_air_us = tx.pll_fill_us = tx.pll_zero_us = 0;
    tx.pll_step = 0;
#endif
    tx.late_turn = 0;
    tx.blk_us = 0;
    tx.polar = 0;
    if (tx.long_runs)
        say("TX: %u long key-ups, %.2f s, %u seams, %lld samples skipped (%d us a seam); %u started late, %lld "
            "samples skipped for them; runs of %lld, seams at slot sample %d, %u moved there (%lld samples skipped); "
            "first seams %d/%d us (learned %d/%d); TX_DONE learned %d/%d/%d us", tx.long_runs, tx.long_s, tx.long_seams,
            (long long)tx.long_skipped, tx.long_seam_us, tx.caught_up, (long long)tx.caught_up_samples,
            (long long)tx.long_run, tx.long_seam_at, tx.seam_moved, (long long)tx.seam_moved_samples,
            tx.seam_first_us[0], tx.seam_first_us[1], tx.seam_gap[0], tx.seam_gap[1],
            iq.tx_learned[0], iq.tx_learned[1], iq.tx_learned[2]);
    tx.long_runs = tx.long_seams = tx.caught_up = 0;
    tx.caught_up_samples = 0;
    tx.long_skipped = 0;
    tx.seam_moved = 0;
    tx.seam_moved_samples = 0;
    tx.long_s = 0;
    tx.runs =tx.late = tx.early = tx.failed = tx.cut = tx.underflows = tx.calibrated = 0;
    tx.sent_hz = 0;
    tx.err_min = tx.err_max = 0;
    tx.zeros = 0;
}

/* The reader's transmit turn, between reads: stage what's due and send a run whose time has come. True if it sent
 * one (the receiver restarted). */
static bool tx_service(void)
{
    const int64_t now = esp_timer_get_time();
    if (!tx.src || tx.hz <= 0) {
        if (tx.hold)
            tx_said();
        tx.hold = false;
        tx.pos = 0;
        tx.key = -1;
        return false;
    }
    if (!tx.hold) {
        portENTER_CRITICAL(&st.lock);
        tx.a_pos = rx48();
        tx.a_us = now;
        portEXIT_CRITICAL(&st.lock);
    }
    const int64_t n48 = tx_now48(now);
    /* the first pull, far behind, or ahead past the stage (the stream restarted, rx_count from 0, at a retune: the
     * source sat a whole stream ahead and nothing was staged again, every key-up cut at its max_s): from now */
    if (!tx.pos || tx.pos < n48 - TX_STAGE / 2 || tx.pos > n48 + TX_STAGE) {
        tx.pos = n48;
        tx.key = -1;
    }
    /* a block a turn: after a run the source is a run's length behind, and pulling all of it at once held the reader
     * 2.8 ms, past the RX FIFO (1.3 ms at 384 kS/s): about 2.5 FIFO losses a burst. 5 ms blocks still lost about
     * one a burst; 2 ms blocks none */
    /* blocks while the turn is short: after a burst a voice call's source is a run behind and the next key-up 32 ms
     * on, about twice real time to pull (one block a turn left every other burst late); a keyed FM block alone can
     * take 300 us, so none starts past TX_PULL_US */
    /* a continuous source's none while a key-up is near: its keyed block can take 1.3 ms, and one pulled first left
     * the run late (R3.67); the run pulls what its span still needs */
    const rdof_fe_tx_source_t *src = tx.src;
    const bool cont = src && src->continuous && src->continuous(src->ctx);
    const int64_t look = cont ? TX_LOOK_SLOW : TX_LOOK;
    const int64_t prep = cont ? TX_PREP_SLOW_US : TX_PREP_US;
    const bool near = cont && tx.key >= 0 && tx_at_us(tx.key) - now <= prep + 2000;
    for (int64_t was = -1; !near && tx.src && tx.pos < n48 + look && tx.pos != was &&
                           esp_timer_get_time() - now < TX_PULL_US;) {
        was = tx.pos;
        tx_fill(n48 + look, 1, false);
    }
    if (tx.key < 0) {
        if (tx.hold && now - tx.last_us > TX_HOLD_US) {
            tx.hold = false;
            tx_said();
        }
        return false;
    }
    if (!tx.hold) {
        tx.hold = true;
        tx.last_us = now;
    }
    const int64_t t_key = tx_at_us(tx.key);
    if (t_key - now > prep)
        return false;
    /* the span: keyed samples, through gaps under TX_MERGE, pulling on where it reaches the stage's end */
    const int64_t k0 = tx.key;
    const int16_t off0 = stage.off[k0 & (TX_STAGE - 1)]; /* the span's carrier offset: one at another is a span apart */
    int64_t k1 = k0;
    while (tx.src && k1 - k0 < TX_MAX_RUN) {
        while (k1 < tx.pos && stage.k[k1 & (TX_STAGE - 1)] && stage.off[k1 & (TX_STAGE - 1)] == off0)
            k1++;
        if (k1 < tx.pos && stage.k[k1 & (TX_STAGE - 1)])
            break; /* the carrier moves here */
        if (k1 >= tx.pos) {
            tx_fill(tx.pos + TX_BLOCK, 1, true);
            continue;
        }
        int64_t g = k1;
        while (g < tx.pos && g < k1 + TX_MERGE && !stage.k[g & (TX_STAGE - 1)])
            g++;
        if (g >= k1 + TX_MERGE)
            break; /* a real gap: the span ends at k1 */
        if (g < tx.pos && stage.off[g & (TX_STAGE - 1)] != off0)
            break; /* keyed again, the carrier elsewhere */
        if (g >= tx.pos) {
            tx_fill(tx.pos + TX_BLOCK, 1, true);
            continue;
        }
        k1 = g; /* keyed again soon: one run */
    }
    const bool longer = k1 - k0 >= TX_MAX_RUN; /* still keyed: one long transmission (tx_run_long) */
    const int64_t late = cont && longer ? TX_LATE_SLOW_US : TX_LATE_US; /* a short run fills its FIFO sooner */
    bool ran = false;
    int64_t t_go = t_key, k_go = k0;
    if (longer && t_key - esp_timer_get_time() < late) {
        /* a long key-up already due (it follows a run straight on): from the first sample there's still time for,
         * what's past due skipped, the rest on its time */
        k_go = tx_now48(esp_timer_get_time() + prep);
        t_go = tx_at_us(k_go);
        tx.caught_up++;
        tx.caught_up_samples += k_go - k0;
    }
    if (t_go - esp_timer_get_time() < late) {
        tx.late++;
        tx.late_turn++;
    } else {
        lock();
        if (iq.in_session && !st.held) {
            int64_t stop = -1;
#if SOC_SPI_SCT_SUPPORTED
            if (longer && tx_pll_fits(stage.k[k_go & (TX_STAGE - 1)] & K_IQ))
                stop = tx_run_pll(k0, k_go, k1 > k_go ? k1 : k_go, t_go);
#endif
            if (stop >= 0)
                k1 = stop;
            else if (longer)
                k1 = tx_run_long(k0, k_go, k1 > k_go ? k1 : k_go, t_go);
            else
                tx_run(k0, (int)(k1 - k0), t_key);
            ran = true;
        }
        unlock();
    }
    tx.key = -1;
    for (int64_t p = k1; p < tx.pos; p++)
        if (stage.k[p & (TX_STAGE - 1)]) {
            tx.key = p;
            break;
        }
    return ran;
}

static int tx_set(void *ctx, const rdof_fe_tx_source_t *src, double power_dbm)
{
    tx.power = power_dbm > caps.tx_power_max ? caps.tx_power_max : power_dbm; /* at the antenna (tx_path) */
    tx.src = src; /* the reader picks it up */
    return 0;
}

/* The carrier for the next runs. Within tx_reach_hz (1 MHz) of the receiver's center: the front end is calibrated there (R3.16;
 * CalibFE elsewhere would cost the stream 11 ms and the RX FIFO, R2.5). */
static int tx_tune(void *ctx, double hz)
{
    if (hz < caps.tx_freq_min || hz > caps.tx_freq_max || fabs(hz - st.center) > caps.tx_reach_hz) {
        snprintf(st.error, sizeof st.error, "LR2021: can't transmit on %.5f MHz (receiving at %.5f)", hz / 1e6,
                 st.center / 1e6);
        return -1;
    }
    tx.hz = hz;
    return 0;
}

/* The stream's time marks: ten a second, the FIFO level's edge, timed by the capture (lr2021_iq_t.mark_*). Only an
 * edge that is the one rise since the arm counts: the pin also carries TX_DONE. */
static int64_t mark_next;
static uint32_t mark_seen, mark_edges;

static void rx_mark_before(void)
{
    if (iq.mark_armed)
        return;
    const int64_t now = esp_timer_get_time();
    if (now >= mark_next) {
        iq.mark_want = true;
        mark_next = now + 100000;
    }
    /* the edges so far, while a mark may be armed in this pass's poll (not every pass: the log's lock cost the
     * reader about 5%) */
    double us;
    if (iq.mark_want)
        edge_time_last(EDGE_FIFO, &us, &mark_edges);
}

static void rx_mark_after(void)
{
    if (iq.mark_n == mark_seen)
        return;
    mark_seen = iq.mark_n;
    double us;
    uint32_t n;
    if (!edge_time_last(EDGE_FIFO, &us, &n) || n != mark_edges + 1)
        return;
    /* rx_count stands after what's been delivered, carry_n bytes short of what's been read */
    const double native = (double)rx_count -
                          ((double)(iq.bytes_out - iq.carry_n) - (double)iq.mark_bytes) / st.plan.sample_bytes;
    edge_time_rx_mark(native * TX_RATE * st.native_den / st.native_num, us, iq.mark_failed);
}

/* The reader: lr2021_iq_poll in a loop (the FIFO's samples, little-endian I then Q, 16 bits each, spec R2.7, or 8
 * in the wide mode, into the ring), the transmit turn between. The session waits for the RX FIFO IRQ or reads by
 * the level it reckons from the rate (spec R2.34), sleeping between reads. */
static void reader_task(void *arg)
{
    int64_t last_poll = 0;
    bool slept = false; /* the last poll read nothing (it waited for the FIFO) */
    hang_watch_me();
    for (;;) {
        hang_watch_feed();
        const int64_t t_top = esp_timer_get_time();
        if (wanting) {
            dbg.yields++;
            vTaskDelay(1);
        }
        if (!st.streaming) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000)); /* not for ever: the watchdog is fed at the top */
            last_poll = 0;
            continue;
        }
        if (st.held) {
            vTaskDelay(pdMS_TO_TICKS(50));
            last_poll = 0;
            continue;
        }
        const int64_t t_tx = esp_timer_get_time();
        /* the transmit turn right after a read, when the FIFO is at its lowest: after a poll that slept the FIFO
         * stands at the read's target, and the turn (about 340 us while a modem looks ahead) put the read that
         * many bytes nearer a full FIFO (750 of 1024 at 384 k; a slow transfer then lost it, R2.41). A key-up staged
         * gets its turn every pass only once its run is due to be built (rendering a keyed block costs 370-640 us).
         * A slotted source held (a call: the receiver goes off for it) gets every pass, as the look-ahead must stage
         * a burst before its run is built: a turn only after a read left every other burst of a DMR call late (23
         * of 47), every pass only once the next was staged still 12. A continuous one gets it while its next key-up
         * waits after a run: between key-ups 60 ms apart a turn only after a read left one in four late, while every
         * pass before the first cost the receiver 5-11 reads and after the last one more (R3.67). */
        if ((tx.src || tx.hold) &&
            (!slept || (tx.hold && (!tx.slow || ((tx.runs || tx.late) && tx.key >= 0))) ||
             (tx.key >= 0 &&
              tx_at_us(tx.key) - esp_timer_get_time() <= (tx.slow ? TX_PREP_SLOW_US : TX_PREP_US) + 1000)))
            tx_service();
        const int64_t t_lock = esp_timer_get_time();
        lock();
        if (st.held || !st.streaming) {
            unlock();
            continue;
        }
        if (!iq.in_session) {
            /* lost (a failed restart), or back from a hold: a new session, 100 ms apart while they fail */
            const int r = session_start();
            unlock();
            if (r) {
                count_error();
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }
        rx_mark_before();
        const int64_t t_poll = esp_timer_get_time();
        const int got = lr2021_iq_poll(&iq, sink, NULL, 2);
        slept = got == 0;
        const int64_t t_end = esp_timer_get_time();
        rx_mark_after();
        const int spi_us = (int)lr2021_hal_esp_worst_us(&st.hal), sink_us = sink_worst_us;
        sink_worst_us = 0;
        if (last_poll && t_end - last_poll > loss_worst.gap_us)
            loss_worst = (loss_why_t){.gap_us = (int)(t_end - last_poll), .yield_us = (int)(t_tx - t_top),
                                      .tx_us = (int)(t_lock - t_tx), .lock_us = (int)(t_poll - t_lock),
                                      .poll_us = (int)(t_end - t_poll), .held_us = held_most_us, .held_by = held_most_by,
                                      .spi_us = spi_us, .sink_us = sink_us};
        if (last_poll && t_end - last_poll > 5000 && loss_worst.gap_us == (int)(t_end - last_poll))
            loss_worst.tick_gap_us = stall_watch_take();
        held_most_us = 0;
        held_most_by = NULL;
        last_poll = t_end;
        count_session();
        unlock();
        if (got < 0)
            vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static int start(void *ctx)
{
    st.resample = fabs(st.native - st.rate) > 0.5;
    if ((caps.format == RDOF_FE_CS8) != (st.wide && !st.iq16 && !st.resample)) {
        snprintf(st.error, sizeof st.error, "LR2021: the I/Q format changed with the rate: restart the board");
        return -1;
    }
    if (st.resample) {
        /* the chip's rate is native_num / native_den (666 666.7 S/s is 2 MHz / 3): both rates times den */
        rdof_resamp_free(&st.rs);
        if (rdof_resamp_init(&st.rs, (long)st.native_num, lrint(st.rate) * (long)st.native_den, 32, caps.usable,
                             BLOCK)) {
            snprintf(st.error, sizeof st.error, "LR2021: can't resample %.0f to %.0f S/s", st.native, st.rate);
            return -1;
        }
        ESP_LOGI(TAG, "I/Q at %.0f S/s (%s, int16), resampled to %.0f (%d / %d), channels within %.0f kHz",
                 st.native, st.wide ? "FSK" : "LoRa", st.rate, st.rs.L, st.rs.M, caps.usable * st.rate / 1e3);
    } else if (st.wide) {
        ESP_LOGI(TAG, "I/Q at %.0f S/s (FSK, int8, the chip's converter from %.0f), channels within %.0f kHz", st.native,
                 st.plan.chip_rate, caps.usable * st.rate / 1e3);
    }
    if (!st.blk.raw) {
        const size_t need = BLOCK * 4 + sizeof(rdof_cf_t) * (2 * BLOCK + 4);
        /* in PSRAM: in internal RAM they were no faster (the resampler's taps and history are what it reads most) */
        uint8_t *p = mem_take("sdr_fe", "blocks", NULL);
        if (!p)
            p = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p)
            return failed("read buffers", ESP_ERR_NO_MEM);
        st.blk.x = (rdof_cf_t *)p;
        st.blk.y = st.blk.x + BLOCK;
        st.blk.raw = (uint8_t *)(st.blk.y + BLOCK + 4);
        ESP_LOGI(TAG, "read buffers: %u bytes in PSRAM", (unsigned)need);
    }
    xStreamBufferReset(st.ring);
    memset(&st.stats, 0, sizeof st.stats);
    rx_count = 0;
    ring_in = ring_out = 0;
    portENTER_CRITICAL(&st.lock);
    rtl_gaps_reset(&gaps, (uint32_t)(GAP_FILL_S * st.native) * (uint32_t)st.sbytes);
    portEXIT_CRITICAL(&st.lock);
    clk_n = 0;
    cfg_update();
    lock();
    int r = session_start();
    unlock();
    if (r)
        return -1;
    st.streaming = true;
    if (!st.reader) {
        esp_timer_handle_t t;
        esp_timer_create_args_t a = {.callback = report, .name = "lr2021 report"};
        if (esp_timer_create(&a, &t) == ESP_OK)
            esp_timer_start_periodic(t, 20000000);
        /* Above Wi-Fi (23): under it, Wi-Fi and MQTT traffic kept it off the CPU past the FIFO's 2 ms, about one
         * loss every 5 s idle and several a second on a call. It sleeps between reads (lr2021_sleep_us), so Wi-Fi
         * still gets core 0 most of the time. On core 1 (above the DSP) it lost far more. */
        stall_watch_start();
        mem_task("sdr_fe", "lr2021", reader_task, 4096, NULL, 24, 0, &st.reader);
    }
    xTaskNotifyGive(st.reader);
    ESP_LOGI(TAG, "streaming at %.5f MHz (%s)", st.center / 1e6,
             pa_band(st.center) ? "in the front end's band" : "outside the front end's band: about 46 dB lost in its SAW");
    return 0;
}

static void stop(void *ctx)
{
    st.streaming = false;
    lock();
    lr2021_iq_stop(&iq);
    unlock();
}

/* What read() takes next from the ring: up to want bytes of data, or (*fill) of a gap's filler, which it then takes.
 * Filler comes only first in a read (filled: what it has so far is all filler): after data, a gap ends the read
 * (stop), so the receiver knows where its filler is (rdof_fe_ops_t's read). */
static size_t next_take(size_t want, bool filled, bool *fill, bool *stop)
{
    portENTER_CRITICAL(&st.lock);
    size_t k = rtl_gaps_next(&gaps, ring_out, want, fill);
    *stop = *fill && !filled;
    if (*fill && !*stop) {
        rtl_gaps_took(&gaps, k);
        st.stats.bytes_filled += k;
    }
    portEXIT_CRITICAL(&st.lock);
    return k;
}

/* The ring's samples: int8 as they came (caps.format CS8), or BLOCK at a time converted to float, resampled to the
 * settings' rate and written as int16 I/Q: len bytes, or what came in timeout_ms. On the DSP's core, off the reader's. It
 * waits for the whole len: taking what's there gave a DSP with time to spare chunks of a millisecond or two, whose
 * per-chunk costs then used the time up (the load read 0.94 with 5 channels or 6, 2026-10-27). Where the ring lost
 * samples, zeros in their place (*filled), at the start of a read: a read with data ends at the next gap. */
static size_t read(void *ctx, uint8_t *out, size_t len, int timeout_ms, size_t *filled)
{
    *filled = 0;
    uint8_t *raw = st.blk.raw;
    rdof_cf_t *x = st.blk.x, *y = st.blk.y;
    const int sb = st.sbytes;
    const rdof_fe_format_t fmt = sb == 2 ? RDOF_FE_CS8 : RDOF_FE_CS16;
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    if (caps.format == RDOF_FE_CS8) {
        /* as the FIFO gave it, straight into the chunk */
        size_t done = 0;
        len -= len % 2;
        while (done < len) {
            bool fill, stop;
            const size_t k = next_take(len - done, done == *filled, &fill, &stop);
            if (stop)
                break;
            if (fill) {
                memset(out + done, 0, k);
                done += k;
                *filled += k;
                continue;
            }
            const TickType_t left = until - xTaskGetTickCount();
            const TickType_t wait = left <= pdMS_TO_TICKS(timeout_ms) ? left : 0;
            size_t got = xStreamBufferReceive(st.ring, out + done, k, wait);
            if (!got)
                break;
            ring_out += got;
            done += got;
        }
        return done;
    }
    int16_t *z = (int16_t *)out;
    size_t room = len / 4, done = 0, fill_out = 0;
    bool data = false; /* it took data from the ring: a gap now ends the read */
    for (;;) {
        /* inputs whose outputs fit in what's left */
        size_t n = st.resample ? (room > 2 ? (room - 2) * (size_t)st.rs.M / (size_t)st.rs.L : 0) : room;
        if (n > BLOCK)
            n = BLOCK;
        if (!n)
            break;
        /* whole samples: the reader puts whole ones (and loses whole ones), and this asks for whole ones */
        bool fill, stop;
        const size_t k = next_take(n * (size_t)sb, !data, &fill, &stop);
        if (stop)
            break;
        size_t got;
        if (fill) {
            memset(raw, 0, k);
            got = k / (size_t)sb;
        } else {
            const TickType_t left = until - xTaskGetTickCount(); /* past the deadline it wraps: then don't wait */
            const TickType_t wait = left <= pdMS_TO_TICKS(timeout_ms) ? left : 0;
            const size_t b = xStreamBufferReceive(st.ring, raw, k, wait);
            ring_out += b;
            got = b / (size_t)sb;
            data |= got > 0;
        }
        if (!got)
            break;
        int64_t t0 = esp_timer_get_time();
        rdof_fe_convert(fmt, raw, got, x);
        int m = st.resample ? rdof_resamp_run(&st.rs, x, (int)got, y) : (int)got;
        const rdof_cf_t *o = st.resample ? y : x;
        for (int i = 0; i < m; i++) {
            float re = o[i].re * 32768.0f, im = o[i].im * 32768.0f;
            z[2 * i] = (int16_t)(re > 32767 ? 32767 : re < -32768 ? -32768 : re);
            z[2 * i + 1] = (int16_t)(im > 32767 ? 32767 : im < -32768 ? -32768 : im);
        }
        dbg.conv_us += esp_timer_get_time() - t0;
        z += 2 * m;
        done += (size_t)m;
        room -= (size_t)m;
        if (fill)
            fill_out += (size_t)m; /* the filler's outputs (the resampler's delay smears its edges a little) */
    }
    *filled = fill_out * 4;
    return done * 4;
}

static bool gone(void *ctx) { return st.gone; }

static void stats(void *ctx, rdof_fe_stats_t *out)
{
    portENTER_CRITICAL(&st.lock);
    *out = st.stats;
    portEXIT_CRITICAL(&st.lock);
    out->errors += st.dev ? lr2021_failures(st.dev) : 0;
}

static const char *identity(void *ctx) { return st.id; }
static const char *error(void *ctx) { return st.error; }
/* The crystal correction moves the PLL, not the rate converter: the sample rate keeps the crystal's whole error. */
static double sample_ppm(void *ctx) { return 0.0; }

static bool tx_map(void *ctx, int64_t *pos48, int64_t *us)
{
    portENTER_CRITICAL(&st.lock);
    const bool held = tx.hold;
    *pos48 = tx.a_pos;
    *us = tx.a_us;
    portEXIT_CRITICAL(&st.lock);
    return held;
}

static const rdof_fe_ops_t ops = {
    .init = init,
    .wait = wait,
    .tune = tune,
    .set_ppm = set_ppm,
    .set_xtal_ppm = set_xtal_ppm,
    .set_gain = set_gain,
    .gain_steps = gain_steps,
    .start = start,
    .stop = stop,
    .read = read,
    .gone = gone,
    .stats = stats,
    .identity = identity,
    .error = error,
    .sample_ppm = sample_ppm,
    .tx_set = tx_set,
    .tx_tune = tx_tune,
    .tx_map = tx_map,
};

void fe_lr2021_loss_json(rdof_json_t *j)
{
    loss_why_t w[LOSS_WHYS];
    portENTER_CRITICAL(&st.lock);
    memcpy(w, loss_why, sizeof w);
    const unsigned n = loss_why_n;
    portEXIT_CRITICAL(&st.lock);
    if (!n)
        return;
    rdof_json_int(j, "fifo_loss_n", n);
    const int have = n < LOSS_WHYS ? (int)n : LOSS_WHYS;
    rdof_json_open(j, "fifo_losses");
    for (int i = 0; i < have; i++) {
        char key[8];
        snprintf(key, sizeof key, "%d", i);
        const loss_why_t *x = &w[(n - 1 - (unsigned)i) % LOSS_WHYS]; /* the newest first */
        rdof_json_open(j, key);
        rdof_json_int(j, "ago_ms", (long long)((esp_timer_get_time() - x->at_us) / 1000));
        rdof_json_int(j, "gap_us", x->gap_us);
        rdof_json_int(j, "yield_us", x->yield_us);
        rdof_json_int(j, "tx_us", x->tx_us);
        rdof_json_int(j, "lock_us", x->lock_us);
        rdof_json_int(j, "poll_us", x->poll_us);
        rdof_json_int(j, "spi_us", x->spi_us);
        rdof_json_int(j, "sink_us", x->sink_us);
        rdof_json_int(j, "tick_gap_us", x->tick_gap_us);
        rdof_json_int(j, "held_us", x->held_us);
        rdof_json_str(j, "held_by", x->held_by ? x->held_by : "");
        rdof_json_close(j);
    }
    rdof_json_close(j);
}

int fe_lr2021_power_off(void)
{
    if (!st.dev || !st.spi)
        return -1;
    lock(); /* kept: nothing reaches the chip again before the board sleeps */
    st.streaming = false;
    lr2021_iq_stop(&iq);
    /* standby first, so the RF switch's DIOs go low (its standby mask) before the GC1109's rail goes: they mustn't
     * be above its VBAT (its datasheet); then sleep, no clock or context kept (a boot sets it up from reset) */
    uint8_t f[8];
    cmd(f, lr2021_radio_set_standby(f, false));
    cmd(f, lr2021_radio_set_sleep(f, false, false, 0));
#if CONFIG_RDOF_LR2021_PA_EN_GPIO >= 0
    gpio_set_level(CONFIG_RDOF_LR2021_PA_EN_GPIO, 0);
#endif
    return 0;
}

#if CONFIG_RDOF_LR2021_LAB
int fe_lr2021_read_mem(uint32_t addr, uint32_t *w, int n)
{
    if (!st.dev || !st.spi)
        return -1;
    lock();
    esp_err_t e = ESP_OK;
    for (int i = 0; i < n && e == ESP_OK; i += 64)
        e = lr2021_read_mem(st.dev, addr + 4 * (uint32_t)i, w + i, n - i > 64 ? 64 : n - i);
    unlock();
    return e == ESP_OK ? 0 : -1;
}

/* ── experiments (web.c's /api/lr2021/..., the lab build: CONFIG_RDOF_LR2021_LAB) ── */

int fe_lr2021_hold(bool on, bool keep, int patch)
{
    if (!st.dev || !st.spi)
        return -1;
    lock();
    if (on && !st.held) {
        st.held = true;
        if (!keep || patch) {
            /* reset even if no session ran: a clean chip under the patch, in standby with the chip's own settings */
            lr2021_reset(st.dev);
            iq_reinit();
        }
    }
    if (on && patch) { /* 1: Semtech's patch RAM (the documented modems' fixes); 2: and ours in bank 2 */
        esp_err_t e = patch == 2 ? lr2021_patch_load_rdof(st.dev, NULL) : lr2021_patch_load(st.dev, NULL, 0);
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
            failed("patch load", e);
            unlock();
            return -1;
        }
    } else if (!on && st.held) {
        /* back to streaming: the chip reset and set up (an experiment's settings, errors and calibration gone),
         * then the reader starts a new session */
        lr2021_reset(st.dev);
        iq_reinit();
        st.held = false;
    }
    unlock();
    return 0;
}

bool fe_lr2021_held(void) { return st.held; }

int fe_lr2021_cmd(const uint8_t *frame, size_t len, uint8_t *out, size_t n, uint8_t status[2])
{
    if (!st.dev || !st.held)
        return -1;
    lock();
    const bool fifo = len == 2 && frame[0] == 0x00 && frame[1] == 0x01; /* ReadRxFifo: the data in the same frame */
    esp_err_t e = fifo ? lr2021_read_fifo(st.dev, out, n)
                  : n  ? lr2021_read(st.dev, frame, len, out, n)
                       : lr2021_write(st.dev, frame, len);
    lr2021_status_t s;
    if (lr2021_get_status(st.dev, &s) == ESP_OK && status) {
        status[0] = (uint8_t)(s.cmd);
        status[1] = (uint8_t)(s.mode);
    }
    unlock();
    return e == ESP_OK ? 0 : -1;
}

const char *fe_lr2021_error(void) { return st.dev ? lr2021_last_error(st.dev) : "no chip"; }

int fe_lr2021_capture(uint8_t *buf, size_t n, size_t *got, unsigned *overflows, int64_t *us)
{
    /* Read the FIFO as fast as the SPI goes until n bytes (whole samples) or 3 s, at the reader's priority so
     * Wi-Fi doesn't stall it (a tick's wait after 8 empty polls). An overflow (level at 1 KB, or the flag) is
     * counted and reading goes on. */
    if (!st.dev || !st.held)
        return -1;
    *got = 0;
    *overflows = 0;
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 24);
    lock();
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = ESP_OK;
    uint8_t f[4];
    cmd(f, lr2021_cmd(f, LR2021_CLEAR_RX_FIFO)); /* what came in before the capture isn't counted */
    cmd(f, lr2021_cmd_clear_fifo_flags(f, 0x3F, 0x3F));
    int empty = 0;
    while (*got < n && e == ESP_OK && esp_timer_get_time() - t0 < 3000000) {
        uint16_t level = 0;
        if ((e = lr2021_rx_fifo_level(st.dev, &level)) != ESP_OK)
            break;
        if (level >= FIFO_BYTES)
            ++*overflows;
        size_t k = level & ~3u;
        if (k > READ_MAX)
            k = READ_MAX;
        if (k >= 4)
            k -= 2; /* a frame a multiple of 4, as drain's (the samples are bytes here: no carry) */
        if (k > n - *got)
            k = n - *got;
        if (!k) {
            if (++empty >= 8) /* a slow or stopped stream: let the rest of the core run */
                vTaskDelay(1);
            continue;
        }
        empty = 0;
        e = lr2021_read_fifo(st.dev, buf + *got, k);
        *got += k;
    }
    *us = esp_timer_get_time() - t0;
    uint8_t rx = 0, tx = 0;
    if (lr2021_fifo_flags_peek(st.dev, &rx, &tx) == ESP_OK && (rx & LR2021_FIFO_OVERFLOW))
        ++*overflows;
    unlock();
    vTaskPrioritySet(NULL, prio);
    return e == ESP_OK ? 0 : -1;
}

int fe_lr2021_seq(const uint8_t *const *frames, const size_t *lens, int n, int64_t *us, uint8_t (*status)[2])
{
    /* Each frame sent and BUSY waited for, its time (send to BUSY low) in us[i]; a frame of length 0 is a reset
     * (NRESET, then BUSY: the chip's boot). The status after each in status[i] (cmd code, mode). Stops at the
     * first that fails: returns how many ran. */
    if (!st.dev || !st.held)
        return -1;
    lock();
    int i = 0;
    for (; i < n; i++) {
        int64_t t0 = esp_timer_get_time();
        esp_err_t e = lens[i] ? lr2021_write(st.dev, frames[i], lens[i]) : lr2021_reset(st.dev);
        us[i] = esp_timer_get_time() - t0;
        lr2021_status_t s = {0};
        lr2021_get_status(st.dev, &s);
        status[i][0] = (uint8_t)s.cmd;
        status[i][1] = (uint8_t)s.mode;
        if (e != ESP_OK)
            break;
    }
    unlock();
    return i;
}

int fe_lr2021_tx(const uint8_t *data, size_t n, const fe_lr2021_tx_opts_t *o, fe_lr2021_tx_result_t *r)
{
    /* A raw transmit run for experiments: data into the TX FIFO (prefill bytes before the start, the rest as it
     * drains, data read round as a ring until o->total bytes), then the start (SetTx, or o->start), then the FIFO
     * kept topped up until TX_DONE, the chip leaving TX, or o->max_ms. With o->runs > 1, each TX_DONE starts the
     * next run at once (what's left in the FIFO goes on). o->at frames go out at their times from the first start,
     * their status read after each (a refusal doesn't stop the run). Every poll of the level is traced (time,
     * level, IRQs, mode) while there's room. At the reader's priority, as the capture. The setup (packet type,
     * modulation, 0x0293, PA) is the caller's, by fe_lr2021_cmd or _seq. Left in TX at the end: SetStandby. */
    if (!st.dev || !st.held || !n)
        return -1;
    memset(r, 0, sizeof *r);
    const size_t total = o->total ? o->total : n;
    const size_t chunk = o->chunk ? o->chunk : 256;
    const int runs = o->runs > 0 ? (o->runs > FE_LR2021_TX_RUNS ? FE_LR2021_TX_RUNS : o->runs) : 1;
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 24);
    lock();
    uint8_t f[12];
    size_t sent = 0;
    esp_err_t e = ESP_OK;
    /* the next k bytes of the ring into the FIFO */
    EXT_RAM_BSS_ATTR static uint8_t tmp[1024];
#define PUT(k_)                                                                                                     \
    do {                                                                                                            \
        size_t put_n = (k_);                                                                                        \
        for (size_t j = 0; j < put_n; j++)                                                                          \
            tmp[j] = data[(sent + j) % n];                                                                          \
        e = lr2021_write_tx_fifo(st.dev, tmp, put_n);                                                               \
        sent += put_n;                                                                                              \
    } while (0)
    if (!o->keep_fifo) {
        cmd(f, lr2021_cmd(f, LR2021_CLEAR_TX_FIFO));
        cmd(f, lr2021_cmd_clear_fifo_flags(f, 0x3F, 0x3F));
        cmd(f, lr2021_cmd_clear_irq(f, 0xFFFFFFFF));
    }
    size_t pre = o->prefill < total ? o->prefill : total;
    while (e == ESP_OK && sent < pre)
        PUT(pre - sent > 1020 ? 1020 : pre - sent);
    /* the start: SetTx, or the caller's frame (sent without a status check: its status is read after) */
    const int64_t t0 = esp_timer_get_time();
#define START()                                                                                                     \
    do {                                                                                                            \
        if (o->start_len)                                                                                           \
            e = lr2021_send(st.dev, o->start, o->start_len);                                                        \
        else if (!o->no_settx)                                                                                      \
            e = lr2021_send(st.dev, f, lr2021_cmd_set_tx(f, o->timeout));                                           \
    } while (0)
    START();
    {
        lr2021_status_t s = {0};
        lr2021_get_status(st.dev, &s);
        r->start_cmd = (uint8_t)s.cmd;
    }
    r->settx_us = esp_timer_get_time() - t0;
    int run = 0, next_at = 0;
    int64_t run_t0 = 0;
    r->run_start_us[0] = 0;
    bool done = false;
    while (e == ESP_OK && !done) {
        int64_t now = esp_timer_get_time() - t0;
        if (now > (int64_t)o->max_ms * 1000) {
            r->timed_out = true;
            break;
        }
        if (next_at < o->n_at && now >= o->at[next_at].us) {
            lr2021_send(st.dev, o->at[next_at].frame, o->at[next_at].len);
            lr2021_status_t s = {0};
            lr2021_get_status(st.dev, &s);
            r->at_us[next_at] = esp_timer_get_time() - t0;
            r->at_status[next_at][0] = (uint8_t)s.cmd;
            r->at_status[next_at][1] = (uint8_t)s.mode;
            next_at++;
            continue;
        }
        uint16_t level = 0;
        uint32_t irq = 0;
        lr2021_status_t s = {0};
        if ((e = lr2021_tx_fifo_level(st.dev, &level)) != ESP_OK)
            break;
        lr2021_get_status(st.dev, &s);
        lr2021_irq(st.dev, &irq);
        if (r->n_trace < FE_LR2021_TX_TRACE &&
            (r->n_trace < 8 || o->trace_all || level != r->trace[r->n_trace - 1].level ||
             irq != r->trace[r->n_trace - 1].irq || s.mode != r->trace[r->n_trace - 1].mode))
            r->trace[r->n_trace++] = (fe_lr2021_tx_trace_t){(uint32_t)now, level, (uint8_t)s.mode, irq};
        if (irq & LR2021_IRQ_TX_DONE) {
            r->run_done_us[run] = now;
            r->done_us = now;
            if (++run >= runs) {
                done = true;
                break;
            }
            /* the next run at once: clear TX_DONE, start again */
            lr2021_send(st.dev, f, lr2021_cmd_clear_irq(f, LR2021_IRQ_TX_DONE));
            START();
            run_t0 = esp_timer_get_time() - t0;
            r->run_start_us[run] = run_t0;
            continue;
        }
        if (s.mode != LR2021_MODE_TX && now - run_t0 > 2000 && (o->start_len || !o->no_settx)) {
            r->left_tx_us = now; /* out of TX with no TX_DONE */
            done = true;
            break;
        }
        if (sent < total && level + chunk <= 1020) {
            size_t k = 1020 - level;
            if (k > total - sent)
                k = total - sent;
            if (k > 1020)
                k = 1020;
            PUT(k);
            r->refills++;
        } else if (sent >= total && !r->all_in_us) {
            r->all_in_us = now;
        } else {
            esp_rom_delay_us(o->poll_us ? o->poll_us : 100);
        }
    }
#undef PUT
#undef START
    r->runs = run;
    r->sent = sent;
    r->end_us = esp_timer_get_time() - t0;
    lr2021_fifo_flags_peek(st.dev, &r->rx_flags, &r->tx_flags);
    lr2021_irq(st.dev, &r->irq);
    lr2021_status_t s = {0};
    lr2021_get_status(st.dev, &s);
    r->mode = s.mode;
    if (s.mode == LR2021_MODE_TX || r->timed_out)
        cmd(f, lr2021_cmd_u8(f, LR2021_SET_STANDBY, 0));
    unlock();
    vTaskPrioritySet(NULL, prio);
    return e == ESP_OK ? 0 : -1;
}

int fe_lr2021_spi(int hz, int delay_ns)
{
    if (!st.dev)
        return -1;
    if (hz <= 0)
        return st.clock_hz;
    lock();
    esp_err_t e = lr2021_set_clock(st.dev, hz, delay_ns);
    if (e == ESP_OK)
        st.clock_hz = hz;
    unlock();
    return e == ESP_OK ? hz : -1;
}
#endif /* CONFIG_RDOF_LR2021_LAB */

/* The format, set at the first pick (the rate changes only with a restart; the settings check picks too, while it
 * streams, so nothing of the session's is touched): int8 as the FIFO gives it when the chip's converter makes the
 * rate (pick's CONV8), else int16 from read()'s float path. int8 halves the DSP's chunk buffer in internal RAM and
 * spares read() a pass. */
void fe_lr2021(rdof_fe_t *fe)
{
    static bool set;
    if (!set) {
        const double rate = g_scfg.sample_rate;
        lr2021_iq_plan_t p;
        caps.format = rate > 120000 && rate <= WIDE_MAX && g_scfg.iq_bits != 16 &&
                              lr2021_iq_plan(rate, LR2021_IQ_CONV8, &p) == ESP_OK && fabs(p.rate - rate) <= 0.5
                          ? RDOF_FE_CS8
                          : RDOF_FE_CS16;
        set = true;
    }
    *fe = (rdof_fe_t){&ops, &caps, NULL};
}

#endif

#if CONFIG_RDOF_LR2021_LAB
/* The driver's TX modes (lr2021_tx.h) on the held chip: the setup frames, then the data through lr2021_tx_stream,
 * at the reader's priority. For bench checks of the driver (web.c's /api/lr2021/txmode). */
struct tx_src {
    const uint8_t *data;
    size_t n, at;
};

static size_t tx_pull(void *ctx, uint8_t *buf, size_t max)
{
    struct tx_src *s = ctx;
    size_t k = s->n - s->at < max ? s->n - s->at : max;
    memcpy(buf, s->data + s->at, k);
    s->at += k;
    return k;
}

int fe_lr2021_tx_mode(const lr2021_tx_setup_t *s, const uint8_t *data, size_t n, uint32_t timeout, int max_ms,
                      int chunk, lr2021_tx_stream_stats_t *stats, int *setup_ok)
{
    if (!st.dev || !st.held)
        return -1;
    EXT_RAM_BSS_ATTR static uint8_t frames[LR2021_TX_FRAMES_MAX][LR2021_TX_FRAME_MAX], buf[1024];
    size_t lens[LR2021_TX_FRAMES_MAX];
    int nf = lr2021_tx_frames(s, frames, lens);
    *setup_ok = 0;
    if (nf < 0) {
        snprintf(st.error, sizeof st.error, "bad TX setup");
        return -1;
    }
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 24);
    lock();
    rf_switch(s->freq_hz); /* the board's front end in TX for it (the session's own isn't set on a held chip) */
    esp_err_t e = ESP_OK;
    for (int i = 0; i < nf && e == ESP_OK; i++)
        if ((e = cmd(frames[i], lens[i])) == ESP_OK)
            (*setup_ok)++;
    if (e == ESP_OK) {
        uint8_t start[8];
        struct tx_src src = {data, n, 0};
        const int bps = lr2021_tx_sample_bytes(s->mode);
        lr2021_tx_stream_cfg_t c = {
            .start = start,
            .start_len = lr2021_tx_start_frame(s, start, timeout),
            .run_bytes = s->mode == LR2021_TX_CW ? 0 : (uint32_t)s->n * (uint32_t)(bps ? bps : 1),
            .bytes_per_s = s->mode == LR2021_TX_FSK4 ? s->rate / 8 : s->rate * (uint32_t)bps,
            .max_ms = max_ms,
            .chunk = chunk,
            .buf = buf,
            .buf_len = sizeof buf,
        };
        e = lr2021_tx_stream(st.dev, &c, tx_pull, &src, stats);
    }
    unlock();
    vTaskPrioritySet(NULL, prio);
    return e == ESP_OK ? 0 : failed("TX", e);
}

/* FM by the PLL's word (spec R3.30): a carrier (SetTxTestMode, no FIFO, no runs), then the word written at rate
 * from dev (Hz off s->freq_hz, n of them), each write timed on esp_timer, then standby. Lab: the seams and the
 * deviation limit of frequency samples don't apply. */
/* how 1: the frame alone (no status read after it), then BUSY timed on the CPU's cycle counter: up to 2 us for it to
 * rise, then until it drops. */
static esp_err_t pll_raw(const uint8_t *f, size_t len, fe_lr2021_pll_fm_t *r)
{
    esp_err_t e = lr2021_send(st.dev, f, len);
    if (e != ESP_OK)
        return e;
    const uint32_t mhz = esp_rom_get_cpu_ticks_per_us(), c0 = esp_cpu_get_cycle_count();
    int b;
    while (!(b = st.hal.busy(st.hal.ctx)) && esp_cpu_get_cycle_count() - c0 < 2 * mhz)
        ;
    if (!b)
        return ESP_OK;
    while (st.hal.busy(st.hal.ctx) && esp_cpu_get_cycle_count() - c0 < 1000 * mhz)
        ;
    const int ns = (int)((uint64_t)(esp_cpu_get_cycle_count() - c0) * 1000 / mhz);
    r->busy_seen++;
    r->busy_sum_ns += ns;
    if (ns > r->busy_max_ns)
        r->busy_max_ns = ns;
    return ESP_OK;
}

/* how 2: the words go out as SPI segmented transfers (SCT): seg frames a transfer, the peripheral's DMA sends them
 * gap APB clocks apart with NSS high between, the task asleep. A frame is WriteRegMem32's opcode in the command phase,
 * the PLL register in the address phase and the word as the data: SCT's one DMA stream carries each segment's conf
 * buffer and then its data, and data that isn't a multiple of 4 bytes (a whole 9-byte frame) shifts the conf
 * buffers after it (2026-12-08: the chip answered PERR and the carrier dipped thousands of times). Two transfers are
 * queued at a time; with head each starts with the previous word again. Nothing waits on BUSY: the gap covers it. */
static esp_err_t pll_sct(const lr2021_tx_setup_t *c, const int16_t *dev, size_t n, uint32_t rate, int seg, int gap,
                         int head, fe_lr2021_pll_fm_t *r)
{
    if (seg < 2)
        seg = 16;
    if (seg > 128)
        seg = 128;
    /* the gap counts APB clocks (80 MHz), not SPI clocks; a segment takes its frame (NSS lead and 72 bits at the SPI
     * clock) and about 2 us more (measured: 30.7 us a segment with a 1927-clock gap at 16 MHz) */
    const int64_t apb = 80000000, frame_apb = (int64_t)(1 + 9 * 8) * apb / st.clock_hz, extra_apb = 164;
    if (gap <= 0)
        gap = (int)(apb / rate - frame_apb - extra_apb);
    if (gap < 8)
        gap = 8;
    r->gap = gap;
    uint8_t *fr = heap_caps_aligned_calloc(4, 2 * seg, 4, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    /* the list in PSRAM: internal DMA memory (about 5 KB free) goes to the descriptors and the driver's conf buffers */
    spi_multi_transaction_t *t = heap_caps_calloc(2 * seg, sizeof *t, MALLOC_CAP_SPIRAM);
    spi_device_handle_t sd = NULL;
    esp_err_t e = fr && t ? ESP_OK : ESP_ERR_NO_MEM;
    bool begun = false;
    if (e == ESP_OK) {
        e = lr2021_hal_esp_sct_begin(&st.hal, 2 * 2 * seg + 4, 2, 16, 24, &sd, &r->step);
        begun = true;
    }
    uint32_t last = lr2021_pll_word(c->freq_hz);
    size_t i = 0;
    int out = 0, slot = 0;
    int64_t t0 = 0;
    while (e == ESP_OK && (i < n || out)) {
        const int64_t a = esp_timer_get_time();
        if (i < n && out < 2) {
            spi_multi_transaction_t *ts = t + slot * seg;
            uint8_t *fs = fr + (size_t)slot * seg * 4;
            int m = 0;
            for (; m < seg && (i < n || (head && m == 0)); m++) {
                if (!(head && m == 0))
                    last = lr2021_pll_word((uint32_t)((int64_t)c->freq_hz + dev[i++]));
                uint8_t *w = fs + (size_t)m * 4;
                w[0] = (uint8_t)(last >> 24), w[1] = (uint8_t)(last >> 16), w[2] = (uint8_t)(last >> 8);
                w[3] = (uint8_t)last;
                ts[m] = (spi_multi_transaction_t){.base = {.cmd = LR2021_WRITE_REG_MEM32, .addr = LR2021_REG_PLL_FREQ,
                                                           .length = 32, .tx_buffer = w},
                                                  .sct_gap_len = (uint32_t)gap};
            }
            if (!t0)
                t0 = esp_timer_get_time();
            e = spi_device_queue_multi_trans(sd, ts, (uint32_t)m, portMAX_DELAY);
            if (e != ESP_OK) {
                r->step = 6;
                break;
            }
            r->sent += (unsigned)(m - head);
            r->scts++;
            out++;
            slot ^= 1;
            r->cpu_us += esp_timer_get_time() - a;
            continue;
        }
        spi_multi_transaction_t *done;
        e = spi_device_get_multi_trans_result(sd, &done, pdMS_TO_TICKS(1000));
        if (e != ESP_OK)
            r->step = 5;
        out--;
    }
    r->air_us = t0 ? esp_timer_get_time() - t0 : 0;
    if (e != ESP_OK && !r->esp_err)
        r->esp_err = e;
    if (begun) {
        const esp_err_t e2 = lr2021_hal_esp_sct_end(&st.hal, sd);
        if (e2 != ESP_OK)
            r->step = 10 + r->step;
        if (e == ESP_OK)
            e = e2;
    }
    free(t);
    free(fr);
    return e;
}

/* how 3: the DMA ring (pll_ring_*), dev from the carrier, n samples at rate. */
static esp_err_t pll_ring(const lr2021_tx_setup_t *c, const int16_t *dev, size_t n, uint32_t rate, int seg, int gap,
                          int extra, fe_lr2021_pll_fm_t *r)
{
    pll_ring_t pr;
    esp_err_t e = pll_ring_alloc(&pr, seg);
    if (e != ESP_OK)
        return e;
    const pll_map_t pm = pll_map(c->freq_hz);
    e = pll_ring_begin(&pr, rate, gap, extra, pll_map_word(&pm, n ? dev[0] : 0));
    r->gap = pr.gap;
    int64_t i = 1;
    for (; e == ESP_OK && i <= pr.seg; i++)
        pll_ring_put(&pr, i, pll_map_word(&pm, i < (int64_t)n ? dev[i] : 0));
    if (e == ESP_OK)
        e = pll_ring_go(&pr);
    const TickType_t nap = pll_ring_nap(&pr);
    int64_t abs0 = -1, ta = 0, abs_end = 0, tb = 0;
    while (e == ESP_OK) {
        vTaskDelay(nap);
        const int64_t a = esp_timer_get_time(), abs = pll_ring_at(&pr);
        if (abs0 < 0)
            abs0 = abs, ta = a;
        abs_end = abs, tb = a;
        if (abs >= (int64_t)n + PLL_DR)
            break;
        int64_t lo, hi;
        pll_ring_window(&pr, abs, &lo, &hi);
        if (i < lo) {
            r->late_max_us++; /* words the task was too late for */
            i = lo;
        }
        for (; i < hi; i++)
            pll_ring_put(&pr, i, pll_map_word(&pm, i < (int64_t)n ? dev[i] : 0));
        r->scts++; /* wakes */
        r->cpu_us += esp_timer_get_time() - a;
        if (a - pr.t0 > (int64_t)n * 2000000 / rate + 1000000) {
            e = ESP_ERR_TIMEOUT; /* the DMA isn't moving */
            pr.step = 11;
        }
    }
    r->air_us = pr.t0 ? esp_timer_get_time() - pr.t0 : 0;
    const esp_err_t e2 = pll_ring_end(&pr);
    if (e == ESP_OK)
        e = e2;
    r->step = pr.step;
    r->sent = (unsigned)n;
    if (tb > ta)
        r->rate_x10 = (int)((abs_end - abs0) * 10000000 / (tb - ta));
    if (e != ESP_OK && !r->esp_err)
        r->esp_err = e;
    pll_ring_free(&pr);
    return e;
}

int fe_lr2021_pll_fm(const lr2021_tx_setup_t *s, const int16_t *dev, size_t n, uint32_t rate, int how, int seg,
                     int gap, int head, fe_lr2021_pll_fm_t *r)
{
    if (!st.dev || !st.held || !rate)
        return -1;
    EXT_RAM_BSS_ATTR static uint8_t frames[LR2021_TX_FRAMES_MAX][LR2021_TX_FRAME_MAX];
    size_t lens[LR2021_TX_FRAMES_MAX];
    lr2021_tx_setup_t c = *s;
    c.mode = LR2021_TX_CW;
    const int nf = lr2021_tx_frames(&c, frames, lens);
    memset(r, 0, sizeof *r);
    if (nf < 0) {
        snprintf(st.error, sizeof st.error, "bad TX setup");
        return -1;
    }
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 24);
    lock();
    rf_switch(c.freq_hz);
    esp_err_t e = ESP_OK;
    for (int i = 0; i < nf && e == ESP_OK; i++)
        e = cmd(frames[i], lens[i]);
    uint8_t f[16];
    if (e == ESP_OK)
        e = cmd(f, lr2021_tx_start_frame(&c, f, 0));
    if (e == ESP_OK && how == 3) {
        e = pll_ring(&c, dev, n, rate, seg, gap, head, r); /* head: the extra APB clocks a segment */
    } else if (e == ESP_OK && how == 2) {
        e = pll_sct(&c, dev, n, rate, seg, gap, head, r);
    } else if (e == ESP_OK) {
        const int64_t t0 = esp_timer_get_time() + 200;
        for (size_t i = 0; i < n && e == ESP_OK; i++) {
            const int64_t due = t0 + (int64_t)i * 1000000 / rate;
            int64_t now;
            while ((now = esp_timer_get_time()) < due)
                ;
            const int late = (int)(now - due);
            if (late > r->late_max_us)
                r->late_max_us = late;
            r->late_sum_us += late;
            const size_t len = lr2021_cmd_retune(f, (uint32_t)((int64_t)c.freq_hz + dev[i]));
            e = how == 1 ? pll_raw(f, len, r) : cmd(f, len);
            const int w = (int)(esp_timer_get_time() - now);
            if (w > r->write_max_us)
                r->write_max_us = w;
            r->write_sum_us += w;
            r->sent++;
            if ((i & 4095) == 4095)
                vTaskDelay(1); /* the idle task's watchdog: one tick each 4096 writes */
        }
        r->air_us = esp_timer_get_time() - t0;
        r->cpu_us = r->air_us;
    }
    /* the chip's own word on how the transfers went: its mode (TX) and the last command's result */
    if (e == ESP_OK) {
        lr2021_status_t stt;
        e = lr2021_get_status(st.dev, &stt);
        r->status = (int)stt.cmd << 8 | (int)stt.mode;
    }
    cmd(f, lr2021_cmd_u8(f, LR2021_SET_STANDBY, 0));
    unlock();
    vTaskPrioritySet(NULL, prio);
    return e == ESP_OK ? 0 : failed("PLL FM", e);
}

/* One packet with the chip's modem (lr2021_packet_send / _receive) on the held chip, set up by fe_lr2021_seq first. */
int fe_lr2021_packet(bool tx, uint8_t *data, size_t n, size_t *got, const lr2021_packet_cfg_t *c,
                     lr2021_packet_result_t *r, esp_err_t *err)
{
    if (!st.dev || !st.held)
        return -1;
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 24);
    lock();
    esp_err_t e = tx ? lr2021_packet_send(st.dev, data, n, c, r) : lr2021_packet_receive(st.dev, data, n, c, r);
    unlock();
    vTaskPrioritySet(NULL, prio);
    *err = e;
    if (got)
        *got = tx ? r->len : (r->len < n ? r->len : n);
    if (e != ESP_OK)
        failed(tx ? "packet TX" : "packet RX", e); /* the text for fe_lr2021_error, with the driver's own */
    return 0;
}

int fe_lr2021_dmr_rx(double hz, int family)
{
    if (!st.dev || !st.held)
        return -1;
    uint8_t f[16];
    esp_err_t e;
    const uint32_t chip_hz = lr2021_freq_corrected(hz, carrier_ppm()), cal_hz = (uint32_t)lrint(hz);
    int r = -1;
    lock();
    rf_switch(hz);
    if ((e = cmd(f, lr2021_cmd_u8(f, LR2021_SET_STANDBY, 0))) != ESP_OK ||
        (e = cmd(f, lr2021_cmd_u8(f, LR2021_SET_PACKET_TYPE, LR2021_PACKET_FSK))) != ESP_OK)
        failed("SetPacketType", e);
    else if ((e = cmd(f, lr2021_cmd_calib_fe(f, &cal_hz, 1, false))) != ESP_OK)
        failed("CalibFE", e);
    else if ((e = cmd(f, lr2021_cmd_set_rf_frequency(f, chip_hz))) != ESP_OK)
        failed("SetRfFrequency", e);
    else if ((e = cmd(f, lr2021_cmd_set_rx_path(f, false, CONFIG_RDOF_LR2021_RX_BOOST))) != ESP_OK)
        failed("SetRxPath", e);
    else if ((e = lr2021_fsk4_dmr_rx(st.dev, family)) != ESP_OK)
        failed("DMR 4-FSK setup", e);
    else
        r = 0;
    unlock();
    return r;
}

int fe_lr2021_wake(void)
{
    if (!st.dev || !st.held)
        return -1;
    lock();
    esp_err_t e = lr2021_wake(st.dev);
    unlock();
    return e == ESP_OK ? 0 : failed("wake", e);
}
#endif /* CONFIG_RDOF_LR2021_LAB */

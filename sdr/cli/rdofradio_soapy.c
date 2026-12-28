// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * rdofradio's device on SoapySDR (rdofradio_dev.h): any SoapySDR device that transmits, CF32 both ways; receive
 * only, any that receives. A device with a few rates (an SX1255 HAT's six) says which before the open
 * (rdofradio_soapy_rates).
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <SoapySDR/Device.h>
#include <SoapySDR/Formats.h>

#include "rdof/benchline.h"
#include "rdofradio_dev.h"

typedef struct {
    rdofradio_dev_t d;
    SoapySDRDevice *dev;
    SoapySDRStream *rx, *tx;
} soapy_t;

static void fail(rdofradio_dev_t *d, const char *what)
{
    snprintf(d->error, sizeof d->error, "%s: %s", what, SoapySDRDevice_lastError());
}

/* a driver that doesn't check (SoapySX) tunes the chip past where its synthesizer runs, and nothing is heard */
static bool out_of_range(rdofradio_dev_t *d, const char *what, double hz)
{
    if (!(d->lo_max_hz > 0) || (hz >= d->lo_min_hz && hz <= d->lo_max_hz))
        return false;
    snprintf(d->error, sizeof d->error, "%s: %.4f MHz is outside this device's %.0f to %.0f MHz", what,
             hz / 1e6, d->lo_min_hz / 1e6, d->lo_max_hz / 1e6);
    return true;
}

static int set_rx_freq(rdofradio_dev_t *d, double hz)
{
    if (out_of_range(d, "RX frequency", hz))
        return -1;
    if (SoapySDRDevice_setFrequency(((soapy_t *)d)->dev, SOAPY_SDR_RX, 0, hz, NULL)) {
        fail(d, "RX frequency");
        return -1;
    }
    return 0;
}

static int set_tx_freq(rdofradio_dev_t *d, double hz)
{
    if (out_of_range(d, "TX frequency", hz))
        return -1;
    if (SoapySDRDevice_setFrequency(((soapy_t *)d)->dev, SOAPY_SDR_TX, 0, hz, NULL)) {
        fail(d, "TX frequency");
        return -1;
    }
    return 0;
}

static int set_tx_gain(rdofradio_dev_t *d, double db)
{
    if (SoapySDRDevice_setGain(((soapy_t *)d)->dev, SOAPY_SDR_TX, 0, db)) {
        fail(d, "TX gain");
        return -1;
    }
    return 0;
}

static double rx_gain(rdofradio_dev_t *d) { return SoapySDRDevice_getGain(((soapy_t *)d)->dev, SOAPY_SDR_RX, 0); }

static int set_rx_gain(rdofradio_dev_t *d, double db)
{
    soapy_t *s = (soapy_t *)d;
    if (SoapySDRDevice_setGainMode(s->dev, SOAPY_SDR_RX, 0, isnan(db)) ||
        (!isnan(db) && SoapySDRDevice_setGain(s->dev, SOAPY_SDR_RX, 0, db))) {
        fail(d, "RX gain");
        return -1;
    }
    return 0;
}

static double bandwidth(rdofradio_dev_t *d) { return SoapySDRDevice_getBandwidth(((soapy_t *)d)->dev, SOAPY_SDR_RX, 0); }

static int start(rdofradio_dev_t *d)
{
    soapy_t *s = (soapy_t *)d;
    if (SoapySDRDevice_activateStream(s->dev, s->rx, 0, 0, 0) ||
        (s->tx && SoapySDRDevice_activateStream(s->dev, s->tx, 0, 0, 0))) {
        fail(d, "activate");
        return -1;
    }
    return 0;
}

static int rd(rdofradio_dev_t *d, rdof_cf_t *x, int n, long timeout_us)
{
    soapy_t *s = (soapy_t *)d;
    void *b[1] = {x};
    int flags = 0;
    long long t_ns = 0;
    const int k = SoapySDRDevice_readStream(s->dev, s->rx, b, (size_t)n, &flags, &t_ns, timeout_us);
    if (k >= 0)
        return k;
    if (k == SOAPY_SDR_TIMEOUT)
        return RDOF_DEV_TIMEOUT;
    if (k == SOAPY_SDR_OVERFLOW)
        return RDOF_DEV_OVERFLOW;
    snprintf(d->error, sizeof d->error, "read: %s", SoapySDR_errToStr(k));
    return RDOF_DEV_ERROR;
}

static int wr(rdofradio_dev_t *d, const rdof_cf_t *x, int n, long timeout_us)
{
    soapy_t *s = (soapy_t *)d;
    if (!s->tx)
        return n;
    const void *b[1] = {x};
    int flags = 0;
    const int k = SoapySDRDevice_writeStream(s->dev, s->tx, b, (size_t)n, &flags, 0, timeout_us);
    return k > 0 ? k : k == SOAPY_SDR_TIMEOUT || k == 0 ? RDOF_DEV_TIMEOUT : RDOF_DEV_ERROR;
}

static void stop_tx(rdofradio_dev_t *d)
{
    soapy_t *s = (soapy_t *)d;
    if (s->tx) {
        SoapySDRDevice_deactivateStream(s->dev, s->tx, 0, 0);
        SoapySDRDevice_closeStream(s->dev, s->tx);
        s->tx = NULL;
    }
}

static void close_dev(rdofradio_dev_t *d)
{
    soapy_t *s = (soapy_t *)d;
    stop_tx(d);
    if (s->rx) {
        SoapySDRDevice_deactivateStream(s->dev, s->rx, 0, 0);
        SoapySDRDevice_closeStream(s->dev, s->rx);
    }
    SoapySDRDevice_unmake(s->dev);
    free(s);
}

/* The device probed, for the open that follows: made once (a driver may reset and retune its chip each time) */
static struct {
    SoapySDRDevice *dev;
    char args[512];
} held;

void rdofradio_soapy_release(void)
{
    if (held.dev)
        SoapySDRDevice_unmake(held.dev);
    held.dev = NULL;
}

static SoapySDRDevice *make(const char *args, char *err, size_t cap)
{
    SoapySDRDevice *dev = held.dev;
    held.dev = NULL;
    if (dev && !strcmp(args, held.args))
        return dev;
    if (dev)
        SoapySDRDevice_unmake(dev);
    SoapySDRKwargs kw = SoapySDRKwargs_fromString(args);
    dev = SoapySDRDevice_make(&kw);
    SoapySDRKwargs_clear(&kw);
    if (!dev)
        snprintf(err, cap, "soapy %s: %s", args, SoapySDRDevice_lastError());
    return dev;
}

int rdofradio_soapy_probe(const char *args, char *err, size_t cap)
{
    if (strlen(args) >= sizeof held.args) {
        snprintf(err, cap, "soapy: the arguments are too long");
        return -1;
    }
    SoapySDRDevice *dev = make(args, err, cap);
    if (!dev)
        return -1;
    held.dev = dev;
    snprintf(held.args, sizeof held.args, "%s", args);
    return 0;
}

static int rates_of(SoapySDRDevice *dev, rdof_devrate_range_t *r, int cap)
{
    size_t n = 0;
    SoapySDRRange *s = SoapySDRDevice_getSampleRateRange(dev, SOAPY_SDR_RX, 0, &n);
    if (!s)
        return 0;
    if (n > (size_t)cap)
        n = (size_t)cap;
    for (size_t i = 0; i < n; i++)
        r[i] = (rdof_devrate_range_t){s[i].minimum, s[i].maximum, s[i].step};
    free(s);
    return (int)n;
}

int rdofradio_soapy_rates(rdof_devrate_range_t *r, int cap) { return held.dev ? rates_of(held.dev, r, cap) : 0; }

#if RDOF_RUST
bool rdofradio_soapy_takes(double rate, bool tx)
{
    rdof_devrate_range_t r[64];
    const int n = rdofradio_soapy_rates(r, 64);
    /* a list isn't the last word: SoapyRTLSDR's leaves out 2.4 MS/s, which it runs at */
    return !n || rdof_devrate_takes(r, n, rate) ||
           (!SoapySDRDevice_setSampleRate(held.dev, SOAPY_SDR_RX, 0, rate) &&
            (!tx || !SoapySDRDevice_setSampleRate(held.dev, SOAPY_SDR_TX, 0, rate)));
}
#endif

/* " (its rates: 0.15, 0.3, 0.6 MS/s)", for a rate it refused */
static void rates_text(SoapySDRDevice *dev, char *out, size_t cap)
{
    rdof_devrate_range_t r[64];
    const int n = rates_of(dev, r, 64);
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < n && k < cap; i++) {
        k += (size_t)snprintf(out + k, cap - k, "%s%g", i ? ", " : " (its rates: ", r[i].min / 1e6);
        if (r[i].max > r[i].min && k < cap)
            k += (size_t)snprintf(out + k, cap - k, " to %g", r[i].max / 1e6);
    }
    if (n && k < cap)
        snprintf(out + k, cap - k, " MS/s)");
}

rdofradio_dev_t *rdofradio_soapy_open(const char *args, const rdofradio_dev_setup_t *su, char *err, size_t cap)
{
    soapy_t *s = calloc(1, sizeof *s);
    if (!s) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    rdofradio_dev_t *d = &s->d;
    d->set_rx_freq = set_rx_freq;
    d->set_tx_freq = set_tx_freq;
    d->set_tx_gain = set_tx_gain;
    d->rx_gain = rx_gain;
    d->set_rx_gain = set_rx_gain;
    d->bandwidth = bandwidth;
    d->start = start;
    d->read = rd;
    d->write = wr;
    d->stop_tx = stop_tx;
    d->close = close_dev;
    if (!(s->dev = make(args, err, cap))) {
        free(s);
        return NULL;
    }
    char *driver = SoapySDRDevice_getDriverKey(s->dev);
    snprintf(d->name, sizeof d->name, "SoapySDR %s", driver ? driver : "");
    const bool pluto = driver && !strcasecmp(driver, "plutosdr");
    const bool rtl = driver && !strcasecmp(driver, "rtlsdr");
    if (driver && !strcasecmp(driver, "sx")) /* SoapySX gives no range: the SX1255's, from its datasheet */
        d->lo_min_hz = 400e6, d->lo_max_hz = 510e6;
    free(driver);
    for (int i = 0; i < su->n_settings; i++) { /* a bias tee nobody turned on looks like a dead antenna: not ignored */
        char key[64];
        const char *eq = strchr(su->settings[i], '=');
        snprintf(key, sizeof key, "%.*s", eq ? (int)(eq - su->settings[i]) : 0, su->settings[i]);
        if (!eq || SoapySDRDevice_writeSetting(s->dev, key, eq + 1)) {
            snprintf(err, cap, "soapy setting %s: %s", eq ? key : su->settings[i],
                     eq ? SoapySDRDevice_lastError() : "not KEY=VALUE");
            SoapySDRDevice_unmake(s->dev);
            free(s);
            return NULL;
        }
    }
    const bool tx = !su->rx_only;
    if (tx) {
        const SoapySDRRange tr = SoapySDRDevice_getGainRange(s->dev, SOAPY_SDR_TX, 0);
        d->tx_gain_min = tr.minimum, d->tx_gain_max = tr.maximum;
        set_tx_gain(d, d->tx_gain_min);
    }
    if (out_of_range(d, "RX frequency", su->rx_hz) || (tx && out_of_range(d, "TX frequency", su->tx_hz))) {
        snprintf(err, cap, "soapy setup: %s", d->error);
        SoapySDRDevice_unmake(s->dev);
        free(s);
        return NULL;
    }
    d->no_agc = !SoapySDRDevice_hasGainMode(s->dev, SOAPY_SDR_RX, 0);
    if (SoapySDRDevice_setSampleRate(s->dev, SOAPY_SDR_RX, 0, su->rate) ||
        (tx && SoapySDRDevice_setSampleRate(s->dev, SOAPY_SDR_TX, 0, su->rate))) {
        char why[160], rates[160];
        snprintf(why, sizeof why, "%s", SoapySDRDevice_lastError()); /* before the next call clears it */
        rates_text(s->dev, rates, sizeof rates);
        snprintf(err, cap, "soapy setup: %s: %.0f S/s%s", why, su->rate, rates);
        SoapySDRDevice_unmake(s->dev);
        free(s);
        return NULL;
    }
    if (SoapySDRDevice_setFrequency(s->dev, SOAPY_SDR_RX, 0, su->rx_hz, NULL) ||
        (tx && SoapySDRDevice_setFrequency(s->dev, SOAPY_SDR_TX, 0, su->tx_hz, NULL)) ||
        SoapySDRDevice_setGainMode(s->dev, SOAPY_SDR_RX, 0, isnan(su->gain)) ||
        (!isnan(su->gain) && SoapySDRDevice_setGain(s->dev, SOAPY_SDR_RX, 0, su->gain)) ||
        (su->bw > 0 && (SoapySDRDevice_setBandwidth(s->dev, SOAPY_SDR_RX, 0, su->bw) ||
                        (tx && SoapySDRDevice_setBandwidth(s->dev, SOAPY_SDR_TX, 0, su->bw))))) {
        snprintf(err, cap, "soapy setup: %s", SoapySDRDevice_lastError());
        SoapySDRDevice_unmake(s->dev);
        free(s);
        return NULL;
    }
    d->rate = SoapySDRDevice_getSampleRate(s->dev, SOAPY_SDR_RX, 0);
    d->tx_rate = d->rate;
    double native_scale = 0;
    free(SoapySDRDevice_getNativeStreamFormat(s->dev, SOAPY_SDR_RX, 0, &native_scale));
    d->iq_scale = rdof_bl_ring_scale(native_scale);
    /* the streams' own arguments (--stream), for both. A PlutoSDR's own 65536-sample buffers made the loop delay
     * vary by a buffer (27 ms at 2.4 MS/s) from run to run; 16384 underran its transmitter without a word (bit
     * errors in every burst); 32768 holds the delay within a few ms and sends clean. An RTL-SDR's own 262144-byte
     * buffers are 85 ms of samples at 1.536 MS/s, handed over a few ms early or late: the receive loop's check of
     * the stream against the clock (rdofradio.c clock_read) took the late ones for dropped samples and put zeros
     * into a whole stream, every second or two (the bench Cubie, 2026-11-11: rtl_test lost nothing). 16384 bytes
     * are 5 ms: no false loss */
    const char *stream = su->stream && *su->stream ? su->stream : pluto ? "bufflen=32768" : rtl ? "bufflen=16384" : "";
    SoapySDRKwargs sa = SoapySDRKwargs_fromString(stream);
    s->rx = SoapySDRDevice_setupStream(s->dev, SOAPY_SDR_RX, SOAPY_SDR_CF32, NULL, 0, &sa);
    if (tx)
        s->tx = SoapySDRDevice_setupStream(s->dev, SOAPY_SDR_TX, SOAPY_SDR_CF32, NULL, 0, &sa);
    SoapySDRKwargs_clear(&sa);
    if (!s->rx || (tx && !s->tx)) {
        snprintf(err, cap, "soapy streams: %s", SoapySDRDevice_lastError());
        close_dev(d);
        return NULL;
    }
    return d;
}

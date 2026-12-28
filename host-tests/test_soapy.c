// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* rdofradio's SoapySDR device against a fake SoapySDR (shim/SoapySDR): --setting reaches the driver (an RTL-SDR's
 * bias tee), and a setting the driver refuses stops the open. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SoapySDR/Device.h>

#include "rdofradio_dev.h"

static int checks, failures;
#define CHECK(c, ...)                         \
    do {                                      \
        checks++;                             \
        if (!(c)) {                           \
            failures++;                       \
            printf("FAIL %d: ", __LINE__);    \
            printf(__VA_ARGS__);              \
            printf("\n");                     \
        }                                     \
    } while (0)

static SoapySDRDevice *const DEV = (SoapySDRDevice *)&checks;
static SoapySDRStream *const STREAM = (SoapySDRStream *)&failures;
static char written[256];
static const char *refuse;
static bool sx; /* the fake is an SX1255's driver: six rates, no AGC, no bandwidth */
static int made, unmade;
static double rate_now = 2.4e6;
static const char *last_error = "";

const char *SoapySDR_errToStr(int e) { return "fake"; }
const char *SoapySDRDevice_lastError(void) { return last_error; }
SoapySDRKwargs SoapySDRKwargs_fromString(const char *s) { SoapySDRKwargs k = {0}; return k; }
void SoapySDRKwargs_clear(SoapySDRKwargs *k) {}
SoapySDRDevice *SoapySDRDevice_make(const SoapySDRKwargs *k)
{
    made++;
    return DEV;
}
int SoapySDRDevice_unmake(SoapySDRDevice *d)
{
    unmade++;
    return 0;
}
char *SoapySDRDevice_getDriverKey(const SoapySDRDevice *d) { return strdup(sx ? "sx" : "rtlsdr"); }
int SoapySDRDevice_writeSetting(SoapySDRDevice *d, const char *key, const char *value)
{
    if (refuse && !strcmp(key, refuse))
        return -2;
    size_t n = strlen(written);
    snprintf(written + n, sizeof written - n, "%s:%s;", key, value);
    return 0;
}
SoapySDRRange SoapySDRDevice_getGainRange(const SoapySDRDevice *d, int dir, size_t ch)
{
    SoapySDRRange r = {0, 50, 1};
    return r;
}
int SoapySDRDevice_setSampleRate(SoapySDRDevice *d, int dir, size_t ch, double rate)
{
    last_error = "";
    if (sx && rate != 150e3 && rate != 300e3 && rate != 600e3) {
        last_error = "Unsupported sample rate";
        return -1;
    }
    rate_now = rate;
    return 0;
}
/* sx: its three highest; an RTL-SDR's leaves out the 2.4 MS/s it takes, as SoapyRTLSDR's does */
SoapySDRRange *SoapySDRDevice_getSampleRateRange(const SoapySDRDevice *d, int dir, size_t ch, size_t *length)
{
    static const double r[2][3] = {{1.024e6, 2.048e6, 3.2e6}, {600e3, 300e3, 150e3}};
    SoapySDRRange *s = calloc(3, sizeof *s);
    for (int i = 0; i < 3; i++)
        s[i].minimum = s[i].maximum = r[sx][i];
    *length = 3;
    last_error = "";
    return s;
}
bool SoapySDRDevice_hasGainMode(const SoapySDRDevice *d, int dir, size_t ch) { return !sx; }
double SoapySDRDevice_getSampleRate(const SoapySDRDevice *d, int dir, size_t ch) { return rate_now; }
int SoapySDRDevice_setFrequency(SoapySDRDevice *d, int dir, size_t ch, double hz, const SoapySDRKwargs *a) { return 0; }
int SoapySDRDevice_setGainMode(SoapySDRDevice *d, int dir, size_t ch, bool automatic) { return 0; }
int SoapySDRDevice_setGain(SoapySDRDevice *d, int dir, size_t ch, double db) { return 0; }
double SoapySDRDevice_getGain(const SoapySDRDevice *d, int dir, size_t ch) { return 0; }
int SoapySDRDevice_setBandwidth(SoapySDRDevice *d, int dir, size_t ch, double hz) { return 0; }
double SoapySDRDevice_getBandwidth(const SoapySDRDevice *d, int dir, size_t ch) { return 0; }
char *SoapySDRDevice_getNativeStreamFormat(const SoapySDRDevice *d, int dir, size_t ch, double *fs)
{
    *fs = 128;
    return strdup("CS8");
}
SoapySDRStream *SoapySDRDevice_setupStream(SoapySDRDevice *d, int dir, const char *f, const size_t *c, size_t n,
                                           const SoapySDRKwargs *a) { return STREAM; }
int SoapySDRDevice_closeStream(SoapySDRDevice *d, SoapySDRStream *s) { return 0; }
int SoapySDRDevice_activateStream(SoapySDRDevice *d, SoapySDRStream *s, int f, long long t, size_t n) { return 0; }
int SoapySDRDevice_deactivateStream(SoapySDRDevice *d, SoapySDRStream *s, int f, long long t) { return 0; }
int SoapySDRDevice_readStream(SoapySDRDevice *d, SoapySDRStream *s, void *const *b, size_t n, int *f, long long *t,
                              long us) { return SOAPY_SDR_TIMEOUT; }
int SoapySDRDevice_writeStream(SoapySDRDevice *d, SoapySDRStream *s, const void *const *b, size_t n, int *f,
                               long long t, long us) { return (int)n; }

int main(void)
{
    static const char *const settings[] = {"biastee=true", "digital_agc=a=b"};
    rdofradio_dev_setup_t su = {.rate = 2.4e6, .rx_hz = 438e6, .tx_hz = 438e6, .gain = 30, .stream = "", .rx_only = true,
                                .settings = settings, .n_settings = 2};
    char err[200] = "";
    rdofradio_dev_t *d = rdofradio_soapy_open("driver=rtlsdr", &su, err, sizeof err);
    CHECK(d != NULL, "it opens: %s", err);
    CHECK(!strcmp(written, "biastee:true;digital_agc:a=b;"), "what the driver was told: %s", written);
    if (d)
        d->close(d);

    written[0] = 0;
    su.n_settings = 0;
    d = rdofradio_soapy_open("driver=rtlsdr", &su, err, sizeof err);
    CHECK(d && !written[0], "no settings, nothing written: %s", written);
    if (d)
        d->close(d);

    su.n_settings = 2;
    refuse = "biastee";
    err[0] = 0;
    d = rdofradio_soapy_open("driver=rtlsdr", &su, err, sizeof err);
    CHECK(!d && strstr(err, "biastee"), "a setting the driver refuses stops the open: %s", err);

    /* the rates, before the open: the device made once, whatever is asked first */
    refuse = NULL;
    su.n_settings = 0;
    made = unmade = 0;
    rdof_devrate_range_t r[8];
    CHECK(!rdofradio_soapy_probe("driver=rtlsdr", err, sizeof err) && rdofradio_soapy_rates(r, 8) == 3, "its list");
#if RDOF_RUST
    CHECK(rdofradio_soapy_takes(2.4e6, false), "not on the list, and it takes it");
#endif
    d = rdofradio_soapy_open("driver=rtlsdr", &su, err, sizeof err);
    CHECK(d && made == 1 && !unmade && !d->no_agc && d->lo_max_hz == 0, "the open takes the one probed");
    if (d)
        d->close(d);
    CHECK(unmade == 1, "and closes it");
    rdofradio_soapy_release();
    CHECK(unmade == 1, "nothing left to release");

    sx = true;
    CHECK(!rdofradio_soapy_probe("driver=sx", err, sizeof err) && rdofradio_soapy_rates(r, 8) == 3 && r[0].min == 600e3,
          "an SX1255's list");
#if RDOF_RUST
    CHECK(!rdofradio_soapy_takes(2.4e6, true) && rdofradio_soapy_takes(300e3, true), "what it takes");
#endif
    d = rdofradio_soapy_open("driver=sx", &su, err, sizeof err);
    CHECK(!d && strstr(err, "Unsupported sample rate") && strstr(err, "0.6, 0.3, 0.15 MS/s"), "refused: %s", err);
    su.rate = 600e3;
    d = rdofradio_soapy_open("driver=sx", &su, err, sizeof err);
    CHECK(d && d->rate == 600e3 && d->no_agc && d->lo_min_hz == 400e6 && d->lo_max_hz == 510e6, "opens: %s", err);
    CHECK(d && d->set_rx_freq(d, 146e6) && strstr(d->error, "400 to 510 MHz") && !d->set_rx_freq(d, 438.5e6),
          "past its synthesizer: %s", d ? d->error : "");
    if (d)
        d->close(d);
    su.rx_hz = 146e6;
    d = rdofradio_soapy_open("driver=sx", &su, err, sizeof err);
    CHECK(!d && strstr(err, "400 to 510 MHz"), "nor opened there: %s", err);
    CHECK(made == unmade, "each made is unmade: %d, %d", made, unmade);

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}

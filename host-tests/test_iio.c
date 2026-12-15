// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* rdofradio's libiio device against a fake libiio (shim/iio.h): a raw capture's receive port. The fake is an AD9361
 * with a four-channel receive DMA whose samples hold the channels that are on, in order, as libiio lays a buffer out;
 * each channel's samples count up from its own base, so what a capture holds says which channels it came from and
 * that none are missing. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <iio.h>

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

struct iio_channel {
    const char *id;
    bool output, scan, on, gained; /* gained: a receive port's gain and gain control */
    struct iio_device *dev;
    int index;
    double gain;
    char mode[32];
    long long rate, bw, freq;
};
struct iio_device {
    const char *name;
    struct iio_channel ch[6];
    int n;
};
struct iio_context {
    struct iio_device phy, rxd, txd;
};
struct iio_buffer {
    struct iio_device *dev;
    size_t samples, step;
    long at; /* the device's samples so far */
    char *mem;
};

static struct iio_context F;
static bool two_ports = true;  /* the chip in its two-receiver mode: ad9361-phy has voltage1 in */
static bool four_ch = true;    /* the design's receive DMA has the second port's channels */
static bool sticky;            /* a design whose first two channels can't be turned off */
static bool two_tx = true;     /* the chip's two-transmitter mode and a transmit DMA with TX2's channels */
static char wrote[512];        /* the gain writes, in order */
static int buffers;            /* receive buffers alive */
static char *tx_mem;           /* the last transmit buffer's samples */
static char ensm[24];          /* ad9361-phy's ensm_mode */
static bool lo_alerts;         /* an LO write leaves the chip in alert, as the driver did on a Pluto */

static void add(struct iio_device *d, const char *id, bool output, bool scan, bool gained)
{
    struct iio_channel *c = &d->ch[d->n];
    *c = (struct iio_channel){.id = id, .output = output, .scan = scan, .gained = gained, .dev = d, .index = d->n,
                              .gain = 71, .mode = "slow_attack", .rate = 19872000, .bw = 18000000, .freq = 438000000};
    d->n++;
}

static void fake_reset(void)
{
    memset(&F, 0, sizeof F);
    F.phy.name = "ad9361-phy", F.rxd.name = "cf-ad9361-lpc", F.txd.name = "cf-ad9361-dds-core-lpc";
    add(&F.phy, "voltage0", false, false, true);
    if (two_ports)
        add(&F.phy, "voltage1", false, false, true);
    add(&F.phy, "voltage0", true, false, false);
    if (two_tx)
        add(&F.phy, "voltage1", true, false, false);
    add(&F.phy, "altvoltage0", true, false, false);
    add(&F.phy, "altvoltage1", true, false, false);
    static const char *const v[] = {"voltage0", "voltage1", "voltage2", "voltage3"};
    for (int i = 0; i < (four_ch ? 4 : 2); i++)
        add(&F.rxd, v[i], false, true, false);
    add(&F.txd, "voltage0", true, true, false);
    add(&F.txd, "voltage1", true, true, false);
    if (two_tx) {
        add(&F.txd, "voltage2", true, true, false);
        add(&F.txd, "voltage3", true, true, false);
    }
    wrote[0] = 0;
    strcpy(ensm, "fdd");
}

/* channel k's sample i: I and Q of port 1 count up from 0 and down from 0, port 2's from 1000 and -1000 */
static int16_t fake_sample(int k, long i)
{
    const int16_t ramp = (int16_t)(i % 1000);
    return (int16_t)(k == 0 ? ramp : k == 1 ? -ramp : k == 2 ? 1000 + ramp : -1000 - ramp);
}

void iio_strerror(int err, char *dst, size_t len) { snprintf(dst, len, "fake error %d", err); }
struct iio_context *iio_create_context_from_uri(const char *uri) { return &F; }
struct iio_context *iio_create_default_context(void) { return &F; }
void iio_context_destroy(struct iio_context *ctx) {}
int iio_context_set_timeout(struct iio_context *ctx, unsigned int timeout_ms) { return 0; }
struct iio_device *iio_context_find_device(const struct iio_context *ctx, const char *name)
{
    struct iio_device *const all[] = {&F.phy, &F.rxd, &F.txd};
    for (int i = 0; i < 3; i++)
        if (!strcmp(all[i]->name, name))
            return all[i];
    return NULL;
}
struct iio_channel *iio_device_find_channel(const struct iio_device *dev, const char *name, bool output)
{
    for (int i = 0; i < dev->n; i++)
        if (!strcmp(dev->ch[i].id, name) && dev->ch[i].output == output)
            return (struct iio_channel *)&dev->ch[i];
    return NULL;
}
unsigned int iio_device_get_channels_count(const struct iio_device *dev) { return (unsigned)dev->n; }
struct iio_channel *iio_device_get_channel(const struct iio_device *dev, unsigned int index)
{
    return (struct iio_channel *)&dev->ch[index];
}
ssize_t iio_device_get_sample_size(const struct iio_device *dev)
{
    ssize_t n = 0;
    for (int i = 0; i < dev->n; i++)
        n += dev->ch[i].scan && dev->ch[i].on ? 2 : 0;
    return n;
}
int iio_device_set_kernel_buffers_count(const struct iio_device *dev, unsigned int nb_buffers) { return 0; }
int iio_device_reg_write(struct iio_device *dev, uint32_t address, uint32_t value) { return 0; }
ssize_t iio_device_attr_read(const struct iio_device *dev, const char *attr, char *dst, size_t len)
{
    if (dev != &F.phy || strcmp(attr, "ensm_mode"))
        return -2;
    return snprintf(dst, len, "%s\n", ensm) + 1;
}
ssize_t iio_device_attr_write(const struct iio_device *dev, const char *attr, const char *src)
{
    if (dev != &F.phy || strcmp(attr, "ensm_mode"))
        return -2;
    snprintf(ensm, sizeof ensm, "%s", src);
    return (ssize_t)strlen(src) + 1;
}
int iio_device_reg_read(struct iio_device *dev, uint32_t address, uint32_t *value)
{
    *value = 0;
    return 0;
}
bool iio_channel_is_scan_element(const struct iio_channel *chn) { return chn->scan; }
void iio_channel_enable(struct iio_channel *chn) { chn->on = true; }
void iio_channel_disable(struct iio_channel *chn)
{
    if (!(sticky && chn->dev == &F.rxd && chn->index < 2))
        chn->on = false;
}
const char *iio_channel_find_attr(const struct iio_channel *chn, const char *name)
{
    return chn->gained && (!strcmp(name, "hardwaregain") || !strcmp(name, "gain_control_mode")) ? name : NULL;
}
ssize_t iio_channel_attr_read(const struct iio_channel *chn, const char *attr, char *dst, size_t len)
{
    if (strcmp(attr, "gain_control_mode") || !chn->gained)
        return -2;
    return snprintf(dst, len, "%s", chn->mode) + 1;
}
ssize_t iio_channel_attr_write(const struct iio_channel *chn, const char *attr, const char *src)
{
    struct iio_channel *c = (struct iio_channel *)chn;
    if (strcmp(attr, "gain_control_mode") || !chn->gained)
        return -2;
    snprintf(c->mode, sizeof c->mode, "%s", src);
    snprintf(wrote + strlen(wrote), sizeof wrote - strlen(wrote), "%s.mode=%s;", chn->id, src);
    return (ssize_t)strlen(src) + 1;
}
int iio_channel_attr_read_longlong(const struct iio_channel *chn, const char *attr, long long *val)
{
    *val = !strcmp(attr, "sampling_frequency") ? chn->rate : !strcmp(attr, "rf_bandwidth") ? chn->bw : chn->freq;
    return 0;
}
int iio_channel_attr_read_double(const struct iio_channel *chn, const char *attr, double *val)
{
    *val = chn->gain;
    return 0;
}
int iio_channel_attr_write_longlong(const struct iio_channel *chn, const char *attr, long long val)
{
    struct iio_channel *c = (struct iio_channel *)chn;
    if (!strcmp(attr, "sampling_frequency"))
        c->rate = val;
    else if (!strcmp(attr, "rf_bandwidth"))
        c->bw = val;
    else {
        c->freq = val;
        if (lo_alerts)
            strcpy(ensm, "alert");
    }
    return 0;
}
int iio_channel_attr_write_double(const struct iio_channel *chn, const char *attr, double val)
{
    struct iio_channel *c = (struct iio_channel *)chn;
    if (chn->output) { /* the TX attenuation */
        c->gain = val;
        return 0;
    }
    if (!chn->gained || strcmp(c->mode, "manual")) /* the driver refuses a gain while its gain control runs */
        return -22;
    c->gain = val > 73 ? 73 : floor(val); /* the chip's table: whole dB, to its top */
    snprintf(wrote + strlen(wrote), sizeof wrote - strlen(wrote), "%s.gain=%.1f;", chn->id, val);
    return 0;
}
int iio_channel_attr_write_bool(const struct iio_channel *chn, const char *attr, bool val) { return 0; }

struct iio_buffer *iio_device_create_buffer(const struct iio_device *dev, size_t samples_count, bool cyclic)
{
    struct iio_buffer *b = calloc(1, sizeof *b);
    b->dev = (struct iio_device *)dev, b->samples = samples_count, b->step = (size_t)iio_device_get_sample_size(dev);
    b->mem = malloc(samples_count * b->step);
    buffers += dev == &F.rxd;
    if (dev == &F.txd)
        tx_mem = b->mem;
    return b;
}
void iio_buffer_destroy(struct iio_buffer *buf)
{
    buffers -= buf->dev == &F.rxd;
    free(buf->mem);
    free(buf);
}
ssize_t iio_buffer_refill(struct iio_buffer *buf)
{
    char *p = buf->mem;
    for (size_t i = 0; i < buf->samples; i++, buf->at++)
        for (int k = 0; k < buf->dev->n; k++)
            if (buf->dev->ch[k].on) {
                const int16_t v = fake_sample(k, buf->at);
                memcpy(p, &v, 2);
                p += 2;
            }
    return (ssize_t)(buf->samples * buf->step);
}
ssize_t iio_buffer_push(struct iio_buffer *buf) { return (ssize_t)(buf->samples * buf->step); }
void *iio_buffer_start(const struct iio_buffer *buf) { return buf->mem; }
void *iio_buffer_end(const struct iio_buffer *buf) { return buf->mem + buf->samples * buf->step; }
ptrdiff_t iio_buffer_step(const struct iio_buffer *buf) { return (ptrdiff_t)buf->step; }
void *iio_buffer_first(const struct iio_buffer *buf, const struct iio_channel *chn)
{
    size_t at = 0;
    for (int k = 0; k < chn->index; k++)
        at += buf->dev->ch[k].on ? 2 : 0;
    return buf->mem + at;
}

#define GUARD 8192 /* rdofradio_iio.c's RAW_GUARD: the samples a raw capture leaves off its front */

/* the n samples are port's, in a row from the capture's first kept sample */
static long wrong(const int16_t *x, long n, int port)
{
    long bad = 0;
    for (long i = 0; i < n; i++)
        bad += x[2 * i] != fake_sample(port == 2 ? 2 : 0, GUARD + i) ||
               x[2 * i + 1] != fake_sample(port == 2 ? 3 : 1, GUARD + i);
    return bad;
}

static const char *ensm_at_open; /* the mode a fresh fake starts in, when not "fdd" */

static rdofradio_dev_t *open_fake(double words_rate, char *err, size_t cap)
{
    const rdofradio_dev_setup_t su = {.rate = 19872000, .rx_hz = 438e6, .tx_hz = 438e6, .gain = NAN, .stream = "",
                                      .rx_only = true, .words_rate = words_rate};
    fake_reset();
    if (ensm_at_open)
        strcpy(ensm, ensm_at_open);
    return rdofradio_iio_open("local:", &su, err, cap);
}

int main(void)
{
    enum { N = 20000 };
    static int16_t x[2 * N];
    char err[200] = "";
    long after = 0;
    double got = NAN;

    /* a two-receiver chip under the FPGA channelizer's design: two ports */
    rdofradio_dev_t *d = open_fake(96000 * 16, err, sizeof err);
    CHECK(d != NULL, "it opens: %s", err);
    if (!d)
        return 1;
    CHECK(d->rx_ports == 2 && d->raw_port && d->raw_fill, "two receive ports: %d", d->rx_ports);
    CHECK(!d->start(d) && buffers == 1, "the stream starts");
    wrote[0] = 0;

    /* the receiver's own port, as before: voltage0 and voltage1 */
    d->rx_pause(d);
    CHECK(!d->raw_fill(d, N, d->rate, x, &after, err, sizeof err) && !wrong(x, N, 1), "port 1's samples, in a row: %ld wrong (%s)",
          wrong(x, N, 1), err);
    CHECK(buffers == 0, "its DMA blocks freed");

    /* the second: its gain fixed, the receiver's port untouched; voltage2 and voltage3 */
    CHECK(!d->raw_port(d, 2, 20.5, &got, err, sizeof err) && got == 20, "port 2 at 20.5 dB: the chip's 20 back (%.1f, %s)", got,
          err);
    CHECK(!strcmp(wrote, "voltage1.mode=manual;voltage1.gain=20.5;"), "only the second port's gain written: %s", wrote);
    memset(x, 0, sizeof x);
    CHECK(!d->raw_fill(d, N, d->rate, x, &after, err, sizeof err) && !wrong(x, N, 2), "port 2's samples, in a row: %ld wrong (%s)",
          wrong(x, N, 2), err);
    CHECK(F.rxd.ch[2].on && F.rxd.ch[3].on && !F.rxd.ch[0].on && !F.rxd.ch[1].on, "only its two channels on");
    wrote[0] = 0;
    CHECK(!d->raw_port(d, 1, NAN, NULL, err, sizeof err) && !strcmp(wrote, "voltage1.mode=slow_attack;"),
          "the second port's gain control back: %s", wrote);
    CHECK(!strcmp(F.phy.ch[0].mode, "slow_attack") && F.phy.ch[0].gain == 71, "the receiver's own never moved");
    wrote[0] = 0;
    CHECK(!d->raw_port(d, 1, NAN, NULL, err, sizeof err) && !wrote[0], "and nothing more to put back: %s", wrote);
    memset(x, 0, sizeof x);
    CHECK(!d->raw_fill(d, N, d->rate, x, &after, err, sizeof err) && !wrong(x, N, 1), "then port 1's again: %ld wrong (%s)",
          wrong(x, N, 1), err);
    CHECK(!d->rx_resume(d) && iio_device_get_sample_size(&F.rxd) == 8, "the stream back on every channel");

    /* a second port found at a fixed gain goes back to it */
    snprintf(F.phy.ch[1].mode, sizeof F.phy.ch[1].mode, "manual");
    F.phy.ch[1].gain = 33;
    wrote[0] = 0;
    CHECK(!d->raw_port(d, 2, 0, &got, err, sizeof err) && got == 0 && !d->raw_port(d, 1, NAN, NULL, err, sizeof err) &&
              F.phy.ch[1].gain == 33 && !strcmp(F.phy.ch[1].mode, "manual"),
          "a fixed gain put back: %s", wrote);
    CHECK(d->raw_port(d, 2, NAN, &got, err, sizeof err) == -1 && !wrote[strlen("voltage1.mode=manual;voltage1.gain=0.0;"
                                                                                "voltage1.mode=manual;voltage1.gain=33.0;")],
          "no gain, no second port: %s", wrote);

    /* a design that keeps the first port's channels on: 8-byte samples, the second port's two picked out of each */
    sticky = true;
    d->rx_pause(d);
    CHECK(!d->raw_port(d, 2, 10, &got, err, sizeof err), "port 2 again: %s", err);
    memset(x, 0, sizeof x);
    CHECK(!d->raw_fill(d, N, d->rate, x, &after, err, sizeof err) && !wrong(x, N, 2),
          "port 2 out of two ports' samples: %ld wrong (%s)", wrong(x, N, 2), err);
    CHECK(!d->raw_port(d, 1, NAN, NULL, err, sizeof err), "back: %s", err);
    memset(x, 0, sizeof x);
    CHECK(!d->raw_fill(d, N, d->rate, x, &after, err, sizeof err) && !wrong(x, N, 1), "port 1 as ever: %ld wrong (%s)",
          wrong(x, N, 1), err);
    sticky = false;

    /* both ports streaming with the block off (rx_dual): read2 deinterleaves each 8-byte sample */
    static rdof_cf_t y1[N], y2[N];
    CHECK(d->rx_dual && d->read2 && d->rx_gain2 && d->set_rx_gain2 && !d->rx_streams, "a mode switch, not a start mode");
    d->rx_pause(d);
    CHECK(!d->rx_dual(d, true) && !d->rx_resume(d) && iio_device_get_sample_size(&F.rxd) == 8, "plain: %s", d->error);
    long bad = 0, at = 0;
    for (int k = 0; k < 3 && !bad;) {
        const int n = d->read2(d, y1, y2, 5000, 100000);
        if (n <= 0)
            break;
        for (int i = 0; i < n; i++, at++)
            bad += lrintf(y1[i].re * 2048) != fake_sample(0, at) || lrintf(y1[i].im * 2048) != fake_sample(1, at) ||
                   lrintf(y2[i].re * 2048) != fake_sample(2, at) || lrintf(y2[i].im * 2048) != fake_sample(3, at);
        k++;
    }
    CHECK(at == 15000 && !bad, "both ports in step: %ld of %ld wrong", bad, at);
    wrote[0] = 0;
    CHECK(!d->set_rx_gain2(d, 30) && d->rx_gain2(d) == 30 && !strcmp(wrote, "voltage1.mode=manual;voltage1.gain=30.0;"),
          "port 2's gain its own: %s", wrote);
    CHECK(!d->set_rx_gain2(d, NAN) && !strcmp(F.phy.ch[1].mode, "slow_attack") && F.phy.ch[0].gain == 71,
          "and its AGC; port 1's untouched");
    d->rx_pause(d);
    CHECK(!d->rx_dual(d, false) && !d->rx_resume(d) && buffers == 1, "the words again: %s", d->error);
    d->close(d);

    /* no block: both ports from the start (rx_ports 2) */
    {
        const rdofradio_dev_setup_t su = {.rate = 768000, .rx_hz = 438e6, .tx_hz = 438e6, .gain = NAN, .stream = "",
                                          .rx_only = true, .rx_ports = 2};
        fake_reset();
        d = rdofradio_iio_open("local:", &su, err, sizeof err);
        CHECK(d && d->rx_streams == 2 && d->read2 && !d->start(d), "two ports streaming: %s", err);
        const int n = d ? d->read2(d, y1, y2, 100, 100000) : 0;
        CHECK(n == 100 && lrintf(y2[99].re * 2048) == fake_sample(2, 99), "port 2's samples: %d", n);
        if (d)
            d->close(d);
    }

    /* two transmit ports: a sample is I1, Q1, I2, Q2, the port not in use zeros; the gain follows the port */
    {
        const rdofradio_dev_setup_t su = {.rate = 768000, .rx_hz = 438e6, .tx_hz = 438e6, .gain = NAN, .stream = "",
                                          .tx_ports = 2};
        fake_reset();
        d = rdofradio_iio_open("local:", &su, err, sizeof err);
        CHECK(d && d->tx_ports == 2 && d->set_tx_port && !d->start(d), "two transmit ports: %s", err);
        struct iio_channel *t1 = iio_device_find_channel(&F.phy, "voltage0", true),
                           *t2 = iio_device_find_channel(&F.phy, "voltage1", true);
        CHECK(t2 && t2->gain == -89.75 && F.txd.ch[2].on && F.txd.ch[3].on, "TX2 at its least, its channels on");
        if (d && t1 && t2) {
            static rdof_cf_t x[4];
            for (int i = 0; i < 4; i++)
                x[i] = (rdof_cf_t){0.25f, -0.5f};
            d->set_tx_gain(d, 60);
            CHECK(t1->gain == -29 && t2->gain == -89.75, "port 1's gain: %.2f %.2f", t1->gain, t2->gain);
            CHECK(d->write(d, x, 2, 0) == 2, "two samples on port 1");
            CHECK(!d->set_tx_port(d, 2) && t1->gain == -89.75 && t2->gain == -29, "the gain moves to port 2: %.0f %.0f",
                  t1->gain, t2->gain);
            CHECK(d->write(d, x, 2, 0) == 2, "two samples on port 2");
            d->set_tx_gain(d, 80);
            CHECK(t1->gain == -89.75 && t2->gain == -9, "port 2's gain set: %.0f %.0f", t1->gain, t2->gain);
            int16_t want[16] = {8192, -16384, 0, 0, 8192, -16384, 0, 0, 0, 0, 8192, -16384, 0, 0, 8192, -16384};
            const int16_t *mem = (const int16_t *)tx_mem; /* the transmit buffer */
            CHECK(mem && !memcmp(mem, want, sizeof want), "the lanes: %d %d %d %d / %d %d %d %d", mem ? mem[0] : 0,
                  mem ? mem[1] : 0, mem ? mem[2] : 0, mem ? mem[3] : 0, mem ? mem[8] : 0, mem ? mem[9] : 0,
                  mem ? mem[10] : 0, mem ? mem[11] : 0);
            CHECK(!d->set_tx_port(d, 1) && t1->gain == -9 && t2->gain == -89.75, "back to port 1");
        }
        if (d)
            d->close(d);
        /* a one-transmitter chip: port 1 alone */
        two_tx = false;
        fake_reset();
        d = rdofradio_iio_open("local:", &su, err, sizeof err);
        CHECK(d && d->tx_ports <= 1 && !d->set_tx_port, "a one-transmitter chip: one port");
        if (d)
            d->close(d);
        two_tx = true;
    }

    /* the chip in its one-receiver mode (no voltage1 in), the same design: one port */
    two_ports = false;
    d = open_fake(96000 * 16, err, sizeof err);
    CHECK(d && d->rx_ports == 1 && !d->raw_port && d->raw_fill, "a one-receiver chip: one port");
    if (d)
        d->close(d);
    /* a stock design, no channelizer: no raw capture, one port */
    two_ports = true, four_ch = false;
    d = open_fake(0, err, sizeof err);
    CHECK(d && d->rx_ports == 1 && !d->raw_port && !d->raw_fill, "a two-channel DMA: one port");
    if (d)
        d->close(d);

    /* an LO change the driver leaves in alert (no RX, no TX): put back to the mode the chip started in */
    four_ch = true;
    d = open_fake(96000 * 16, err, sizeof err);
    CHECK(d != NULL, "open: %s", err);
    if (d) {
        lo_alerts = true;
        CHECK(!d->set_tx_freq(d, 136.6e6) && !strcmp(ensm, "fdd"), "TX LO: alert set back to fdd: %s", ensm);
        CHECK(!d->set_rx_freq(d, 461.3825e6) && !strcmp(ensm, "fdd"), "RX LO: alert set back to fdd: %s", ensm);
        lo_alerts = false;
        strcpy(ensm, "pinctrl_fdd_indep");
        CHECK(!d->set_tx_freq(d, 461.1875e6) && !strcmp(ensm, "pinctrl_fdd_indep"), "another mode stays: %s", ensm);
        d->close(d);
    }
    /* a chip that started in alert: left to whoever set it */
    ensm_at_open = "alert";
    d = open_fake(96000 * 16, err, sizeof err);
    ensm_at_open = NULL;
    if (d) {
        lo_alerts = true;
        CHECK(!d->set_tx_freq(d, 136.6e6) && !strcmp(ensm, "alert"), "started in alert: not touched: %s", ensm);
        lo_alerts = false;
        d->close(d);
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}

// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * rdofradio's device: one SDR that receives and transmits at one rate, each direction on its own LO, behind a few
 * calls (with a PlutoSDR's FPGA TX interpolator, the transmit stream at a fraction of it). Three of them:
 *   --soapy ARGS  any SoapySDR device (rdofradio_soapy.c)
 *   --iio URI     an AD9361 (the PlutoSDR family) through libiio straight (rdofradio_iio.c): only the libraries a
 *                 stock PlutoSDR already has, and with libad9361 its own FIR decimation below 2.083 MS/s (the
 *                 FPGA's decimator, which SoapyPlutoSDR uses there, is broken on some boards)
 *                 A device with no multiple of 48 kS/s runs behind a resampler (rdofradio_resamp.c), itself a device.
 *   --file RX[,TX] a recording played in real time, the transmitted samples written out (rdofradio_file.c): tests
 * Opened receive only (rx_only), any receiver does (an RTL-SDR through SoapySDR): write and stop_tx do nothing.
 * Samples are complex floats, full scale 1.0. TX gain is in dB above the device's least: the PlutoSDR's 0..89 is
 * its attenuation of 89..0 dB, on both. write is called from the transmit thread alone, the rest from the main
 * loop.
 */
#ifndef RDOFRADIO_DEV_H
#define RDOFRADIO_DEV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rdof/sdr/chzhw.h"   /* rdof_chzhw_io_t */
#include "rdof/sdr/devrate.h" /* rdof_devrate_range_t */
/* Whether a device off 48 kS/s can be there: through SoapySDR, or simulated. A Pluto's flash build has neither, and
 * no room for the resampler. */
#if RDOF_RUST && (defined(RDOF_SOAPY) || defined(RDOF_SIM))
#define RDOFRADIO_RESAMP 1
#else
#define RDOFRADIO_RESAMP 0
#endif
#include "rdof/sdr/fft.h"   /* rdof_cf_t */
#include "rdof/sdr/txguard.h"

#define RDOF_DEV_TIMEOUT (-1)  /* read: nothing in the time given */
#define RDOF_DEV_OVERFLOW (-2) /* read: samples were dropped before these */
#define RDOF_DEV_ERROR (-3)

typedef struct {
    double rate;         /* S/s, both directions */
    double rx_hz, tx_hz; /* the LOs */
    double gain;         /* RX gain, dB; NAN: the device's AGC */
    double bw;           /* analog bandwidth, Hz, both directions; 0: the device's own (iio: the rate) */
    const char *stream;  /* --stream: the backend's stream arguments, "" for its defaults */
    bool rx_only;        /* receive only (a radio transmits: --split-tx): no TX stream, the TX LO off */
    /* > 0: the receive DMA's 64-bit words as they come, about this many a second (the FPGA channelizer's frames,
     * libiio only): read_words in place of read */
    double words_rate;
    /* > 1: the transmit stream at rate / tx_interp (the FPGA's TX interpolator makes up the rest, libiio only) */
    int tx_interp;
    /* --setting KEY=VALUE, the driver's own (an RTL-SDR's biastee=true; SoapySDR only) */
    const char *const *settings;
    int n_settings;
    /* 2: both receive ports streaming from the start when the device has them (rx_streams 2; not with words_rate) */
    int rx_ports;
    /* 2: both transmit ports streamed when the device has them (tx_ports 2); with tx_interp, only when the
     * interpolator has its TX2 lane */
    int tx_ports;
} rdofradio_dev_setup_t;

typedef struct rdofradio_dev rdofradio_dev_t;
struct rdofradio_dev {
    char name[48];  /* for the log and the page: "SoapySDR plutosdr", "libiio AD9361" */
    double rate;    /* what it runs at */
    double tx_rate; /* the transmit stream's: rate, or rate / tx_interp */
    double tx_gain_min, tx_gain_max;
    double lo_min_hz, lo_max_hz; /* the RX LO's range (0: not known); a measure's sweep stays in it */
    bool no_agc;     /* the driver has no gain control of its own: with no --gain, the gain stays where the driver
                        put it */
    float iq_scale;  /* the bench history's cs8 gain (rdof_bl_ring_scale): 1 for an 8-bit ADC (an RTL-SDR), 16 for an
                        AD9361's 12 */
    char error[200]; /* the last failure */
    int (*set_rx_freq)(rdofradio_dev_t *d, double hz);
    int (*set_tx_freq)(rdofradio_dev_t *d, double hz); /* the TX LO (not opened rx_only) */
    int (*set_tx_gain)(rdofradio_dev_t *d, double db);
    double (*rx_gain)(rdofradio_dev_t *d);
    int (*set_rx_gain)(rdofradio_dev_t *d, double db); /* dB; NAN: the device's AGC. NULL: it keeps its gain */
    double (*bandwidth)(rdofradio_dev_t *d); /* RX analog, Hz */
    int (*start)(rdofradio_dev_t *d);        /* both streams */
    /* up to n samples: how many, or RDOF_DEV_* */
    int (*read)(rdofradio_dev_t *d, rdof_cf_t *x, int n, long timeout_us);
    /* words_rate: the next DMA buffer's words, *w valid until the next call: how many, or RDOF_DEV_* */
    int (*read_words)(rdofradio_dev_t *d, const uint64_t **w, long timeout_us);
    /* The ADC's own samples, once, in place of the receive stream (libiio with read_words; NULL elsewhere), from the
     * thread that has told the loop to stop reading: rx_pause ends the stream. raw_fill: n samples in a row, int16 I, Q,
     * into out, *after the samples that came after them before it returned; 0, or -1 with why in err. rx_resume starts
     * the stream again. */
    void (*rx_pause)(rdofradio_dev_t *d);
    int (*raw_fill)(rdofradio_dev_t *d, long n, double rate, int16_t *out, long *after, char *err, size_t cap);
    /* Set by the app (NULL: none): raw_fill calls it once its samples are being taken, first_in_s from then to the
     * first it keeps */
    void (*raw_flowing)(double first_in_s);
    /* Set by the app (NULL: none): raw_fill asks it between its blocks; true ends the fill early with the samples
     * taken so far (a client's {"op":"end"}). raw_got: how many raw_fill kept (n, or fewer when it ended early). */
    bool (*raw_cut)(void);
    long raw_got;
    /* For a raw capture: the chip at rate (0: as it is) with the RX LO at lo_hz (0: as it is), what it took in *got;
     * raw_untune puts back what raw_tune found. The TX shares the rate. 0, or -1 with why in err. */
    int (*raw_tune)(rdofradio_dev_t *d, double rate, double lo_hz, double *got, char *err, size_t cap);
    int (*raw_untune)(rdofradio_dev_t *d);
    /* A raw capture's receive port. rx_ports: how many the device has to take one from (0 or 1: the receiver's own
     * alone; 2: an AD936x in its two-receiver mode). raw_port, port 2: the second port at gain_db, fixed (its gain
     * control off), for the raw_fill that follows, with the gain the chip then reports in *got_db; the receiver's own
     * port, its gain and its gain control aren't touched. Port 1: raw_fill from the receiver's port again, the second
     * port's gain and gain control as they were found. 0, or -1 with why in err. NULL: one port. */
    int rx_ports;
    int (*raw_port)(rdofradio_dev_t *d, int port, double gain_db, double *got_db, char *err, size_t cap);
    /* Both receive ports streaming at once (rx_streams 2), on the one LO at the one rate: read2 in place of read, up
     * to n samples of each port, x1 and x2 in step (the same instants). rx_gain2 / set_rx_gain2: port 2's gain, as
     * rx_gain / set_rx_gain are port 1's. 0 and NULL: port 1 alone streams. */
    int rx_streams;
    int (*read2)(rdofradio_dev_t *d, rdof_cf_t *x1, rdof_cf_t *x2, int n, long timeout_us);
    double (*rx_gain2)(rdofradio_dev_t *d);
    int (*set_rx_gain2)(rdofradio_dev_t *d, double db);
    /* With read_words and two ports: the next rx_resume's stream both ports' plain samples (on: read2 reads it, the
     * FPGA block stopped by the caller between rx_pause and rx_resume), or the block's words again (off). 0, or -1
     * with why in error. NULL: the words alone. */
    int (*rx_dual)(rdofradio_dev_t *d, bool on);
    /* The transmit buffer anew, empty (after a rate change); 0 or -1 */
    int (*tx_restart)(rdofradio_dev_t *d);
    int (*rx_resume)(rdofradio_dev_t *d);
    /* up to n samples: how many were taken, or RDOF_DEV_* */
    int (*write)(rdofradio_dev_t *d, const rdof_cf_t *x, int n, long timeout_us);
    /* A second transmit port (tx_ports 2; 0 or 1 and NULL: one): set_tx_port, from the writer's thread between
     * writes, sends what's written from then on out of port 1 or 2. The other port gets zeros, its attenuation all
     * the way; the TX gain set goes with the samples' port. 0, or -1 with why in error. */
    int tx_ports;
    int (*set_tx_port)(rdofradio_dev_t *d, int port);
    void (*stop_tx)(rdofradio_dev_t *d);     /* the transmit stream down; the writer has stopped */
    /* A device that takes its transmit samples in blocks (rdof/sdr/txguard.h): tx_block samples a push, tx_nbuf
     * blocks queued when a push returns; tx_room the samples the block being filled still takes. 0 and NULL: no guard. The caller sets
     * txguard before start, and write reports each push to it. */
    int tx_block, tx_nbuf;
    int (*tx_room)(rdofradio_dev_t *d);
    rdof_txguard_t *txguard;
    void (*close)(rdofradio_dev_t *d);       /* everything, and frees d */
};

/* A device opened, its TX gain at the least, set up as asked, its streams ready to start. NULL with the reason
 * in err. */
rdofradio_dev_t *rdofradio_soapy_open(const char *args, const rdofradio_dev_setup_t *s, char *err, size_t cap);
/* Before the open: the device made (the next rdofradio_soapy_open with the same args takes it) and asked what it runs
 * at. rates: its receive rates, how many (0: it doesn't say). takes: whether it runs at rate, by its list or else by
 * trying it (tx: the transmitter too); true too when it doesn't list any. release: let go of one no open took. */
int rdofradio_soapy_probe(const char *args, char *err, size_t cap); /* 0, or -1 with why in err */
int rdofradio_soapy_rates(rdof_devrate_range_t *r, int cap);
bool rdofradio_soapy_takes(double rate, bool tx);
void rdofradio_soapy_release(void);
rdofradio_dev_t *rdofradio_iio_open(const char *uri, const rdofradio_dev_setup_t *s, char *err, size_t cap);
/* --file RX[,TX]: a recording in, the transmitted samples out (rdofradio_file.c), for tests without a radio */
rdofradio_dev_t *rdofradio_file_open(const char *spec, const rdofradio_dev_setup_t *s, char *err, size_t cap);
/* in, opened at dev_rate, as a device at rate, a multiple of 48000 at or under it (rdofradio_resamp.c; with
 * RDOFRADIO_RESAMP only). It has in from here on: closed with it, or at once on failure. in NULL: NULL, err left as it is. */
rdofradio_dev_t *rdofradio_resamp_open(rdofradio_dev_t *in, double dev_rate, double rate, char *err, size_t cap);
/* --sim-sdr: a receiver of noise, or of --sim-iq's recording, and a transmitter paced by the clock (--sim-tx keeps
 * what it sends), for no-RF tests (rdofradio_sim.c). */
rdofradio_dev_t *rdofradio_sim_open(const rdofradio_dev_setup_t *s, char *err, size_t cap);
/* --sim-iq FILE:MHZ: what it hears, a cu8 recording at the device's rate centered on MHZ (before the open). 0, or -1
 * with why in err. */
int rdofradio_sim_source(const char *spec, char *err, size_t cap);
/* --sim-rates A,B,...: the only rates (S/s) the simulated SDR takes, as an SDR with a few (before the open); 0, or -1
 * with why in err. rates_get: them, how many (0: any rate). */
int rdofradio_sim_rates(const char *spec, char *err, size_t cap);
int rdofradio_sim_rates_get(rdof_devrate_range_t *r, int cap);
/* --sim-iq2 FILE:MHZ: the same for a second receive port; the simulated SDR then streams both (read2). */
int rdofradio_sim_source2(const char *spec, char *err, size_t cap);
/* --sim-sdr --fpga-chz: the simulated FPGA channelizer's registers (rdof/sdr/chzhw.h); a device opened after with
 * words_rate hands over its DMA frames. */
void rdofradio_sim_chz(rdof_chzhw_io_t *io);
/* --sim-chz-ports (before the open): the block takes both ports' samples, a port bit per channel (CAPS2) */
void rdofradio_sim_chz_ports(void);
void rdofradio_sim_duc(rdof_chzhw_io_t *io);
int rdofradio_sim_tx(const char *path, char *err, size_t cap);
/* --sim-tx2 FILE (with --sim-tx): a second transmit port, what it sends (cf32), zeros while port 1 sends */
int rdofradio_sim_tx2(const char *path, char *err, size_t cap);
int rdofradio_sim_tx_stall(const char *spec, char *err, size_t cap);

#endif

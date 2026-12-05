// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The FPGA channelizer block on a Pluto (chzfx.h is its model): its registers, and the frames it writes to the RX
 * DMA. Portable C: the registers through two callbacks (a UIO mapping on the board, a fake in the host tests), the
 * frames from whatever buffers the DMA hands over.
 *
 * Use: rdof_chzhw_probe (starts the block's HLS control once, checks ID, reads CAPS), rdof_chzhw_start with a
 * rdof_chzfx_design configuration, rdof_chzhw_set_inc for the AFC or a retune (rdof_chzhw_set_steps to move channels
 * between the receivers too, on a block with two inputs), rdof_chzhw_stop on exit (the board looks like a stock
 * Pluto again). rdof_chzhw_rx_feed parses the DMA's words: frames may straddle buffers.
 */
#ifndef RDOF_SDR_CHZHW_H
#define RDOF_SDR_CHZHW_H

#include <stddef.h>
#include <stdint.h>

#include "rdof/sdr/chzfx.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The registers (fixed in the block's source, the same in every build) */
#define RDOF_CHZHW_AP_CTRL 0x000
#define RDOF_CHZHW_CTRL 0x010
#define RDOF_CHZHW_DECIM 0x018
#define RDOF_CHZHW_TAPS 0x020
#define RDOF_CHZHW_CHANNELS 0x028
#define RDOF_CHZHW_OUT_SHIFT 0x030
#define RDOF_CHZHW_SNAP_PERIOD 0x038
#define RDOF_CHZHW_SNAP_LEN 0x040
#define RDOF_CHZHW_ID 0x048
#define RDOF_CHZHW_CAPS0 0x058
#define RDOF_CHZHW_CAPS1 0x068
#define RDOF_CHZHW_STATUS 0x078
#define RDOF_CHZHW_FRAMES 0x088
#define RDOF_CHZHW_CIC_R 0x0A0     /* a block with a CIC (CAPS0's largest R not 0) */
#define RDOF_CHZHW_CIC_SHIFT 0x0A8
#define RDOF_CHZHW_PORTS 0x0B0     /* a block with two inputs (CAPS2): bit c, channel c takes the second */
#define RDOF_CHZHW_CAPS2 0x0C0     /* an older block reads 0 */
#define RDOF_CHZHW_INC 0x400
#define RDOF_CHZHW_PHASE0 0x800
#define RDOF_CHZHW_COEF 0x4000
#define RDOF_CHZHW_SPAN 0x8000 /* the register space */

#define RDOF_CHZHW_ID_RCH1 0x52434831u   /* "RCH1" */
#define RDOF_CHZHW_AP_RUN 0x81u          /* ap_start and auto-restart */
#define RDOF_CHZHW_CTRL_ENABLE 1u
#define RDOF_CHZHW_CTRL_APPLY 2u
#define RDOF_CHZHW_STATUS_RUNNING 1u
#define RDOF_CHZHW_STATUS_IN_OVF 2u      /* the input FIFO was full when a sample came */
#define RDOF_CHZHW_STATUS_DMA_OVF 4u     /* the DMA had no buffer for a word */
#define RDOF_CHZHW_CAPS1_NO_RAW 0x80000000u /* a build without RAW frames */
#define RDOF_CHZHW_CAPS2_PORTS 1u           /* two inputs, the AD9361's two receivers: PORTS */

typedef struct {
    uint32_t (*rd)(void *ctx, uint32_t off);
    void (*wr)(void *ctx, uint32_t off, uint32_t v);
    void *ctx;
} rdof_chzhw_io_t;

typedef struct {
    rdof_chzhw_io_t io;
    int channels, lanes, max_decim, max_taps, hist; /* CAPS0, CAPS1 */
    int max_cic;                                    /* CAPS0 31..24: the largest CIC R, 0 for none */
    int raw;                                        /* RAW frames: CAPS1 bit 31 clear */
    int ports;                                      /* two inputs: CAPS2 */
    uint32_t ctrl;                                  /* what CTRL holds */
    uint32_t port2;                                 /* what PORTS holds */
    int nch;                                        /* channels started */
} rdof_chzhw_t;

/* Start the block's control if it isn't running, ENABLE off, check ID and read CAPS. 0, or -1 with why in err. */
int rdof_chzhw_probe(rdof_chzhw_t *h, const rdof_chzhw_io_t *io, char *err, size_t cap);
/* Configure and ENABLE (which resets the block: frame 0 next). RAW frames: snap_len in a row every snap_period
 * output instants, 0 for none (none with a CIC, nor from a block without them). 0, or -1 with why in err (cfg past
 * the block's or the model's sizes, or channels on the second input of a block with one). */
int rdof_chzhw_start(rdof_chzhw_t *h, const rdof_chzfx_cfg_t *cfg, int snap_period, int snap_len, char *err,
                     size_t cap);
/* New steps for every started channel, taken after the next output instant (all at once: APPLY). */
void rdof_chzhw_set_inc(rdof_chzhw_t *h, const uint32_t *inc);
/* New steps (inc NULL: as they are) and inputs (port2 as rdof_chzfx_cfg_t's) together, taken after the next output
 * instant. -1 if port2 asks for a second input the block hasn't. */
int rdof_chzhw_set_steps(rdof_chzhw_t *h, const uint32_t *inc, uint32_t port2);
/* STATUS and FRAMES (output instants since ENABLE). */
uint32_t rdof_chzhw_status(const rdof_chzhw_t *h);
uint32_t rdof_chzhw_frames(const rdof_chzhw_t *h);
/* ENABLE off: the stock path to the DMA again. */
void rdof_chzhw_stop(rdof_chzhw_t *h);

/* The frame parser: what it's given goes to on_ch (a channel frame: one sample per channel) and on_raw. */
#define RDOF_CHZHW_RX_WORDS 64 /* the longest frame kept across buffers: 126 samples */

typedef struct {
    void (*on_ch)(void *ctx, uint32_t seq, const rdof_iq16_t *x, int n);
    void (*on_raw)(void *ctx, uint32_t seq, const rdof_iq16_t *x, int n);
    void *ctx;
    int channels;                         /* a channel frame of another size is junk */
    uint64_t part[RDOF_CHZHW_RX_WORDS];   /* a frame begun in the last buffer */
    size_t npart;
    uint32_t next_seq;                    /* the channel frame expected next */
    int have_seq;
    uint64_t ch_frames, raw_frames;
    uint64_t lost;                        /* output instants missing (gaps in the numbers) */
    uint64_t junk;                        /* words skipped to find a header */
} rdof_chzhw_rx_t;

void rdof_chzhw_rx_init(rdof_chzhw_rx_t *r, int channels,
                        void (*on_ch)(void *ctx, uint32_t seq, const rdof_iq16_t *x, int n),
                        void (*on_raw)(void *ctx, uint32_t seq, const rdof_iq16_t *x, int n), void *ctx);
void rdof_chzhw_rx_feed(rdof_chzhw_rx_t *r, const uint64_t *w, size_t n);

/* The TX interpolator beside the block (a build with both): between the TX DMA and the DAC, a CIC that takes the
 * DMA's samples at the DAC's rate over R, so the transmitter's stream is narrow while the receiver runs wide. Off,
 * the stock path. Its gain, R^(order - 1), is undone by GAIN = 2^shift / R^(order - 1), the hold's multiplier, so a
 * sample comes out at the level it went in. An older one interpolates TX1 only; a newer one (CAPS2) has a lane for
 * each TX channel, each with an NCO after it (INCn: a step of the DAC's rate times 2^32, 0 for none), so the two
 * send different signals on different frequencies inside the shared LO's window. */
#define RDOF_CHZHW_DUC_ID 0x00
#define RDOF_CHZHW_DUC_CAPS 0x04   /* 7..0 the order, 15..8 INTERP's bits, 23..16 GAIN's bits, 31..24 the shift */
#define RDOF_CHZHW_DUC_CTRL 0x08   /* bit 0 on; INTERP and GAIN are written while off */
#define RDOF_CHZHW_DUC_INTERP 0x0C /* R */
#define RDOF_CHZHW_DUC_GAIN 0x10
#define RDOF_CHZHW_DUC_STATUS 0x14
#define RDOF_CHZHW_DUC_INC0 0x18   /* TX1's NCO step (CAPS2 NCO) */
#define RDOF_CHZHW_DUC_INC1 0x1C   /* TX2's */
#define RDOF_CHZHW_DUC_CAPS2 0x20  /* an older one reads 0 */
#define RDOF_CHZHW_DUC_SPAN 0x1000

#define RDOF_CHZHW_DUC_ID_RTX1 0x52545831u /* "RTX1" */
#define RDOF_CHZHW_DUC_STATUS_ON 1u
#define RDOF_CHZHW_DUC_STATUS_UNDERFLOW 2u /* the DMA had no sample when one was read, since on */
#define RDOF_CHZHW_DUC_CTRL_ON 1u
#define RDOF_CHZHW_DUC_CTRL_TX2 2u         /* TX2's lane on (CAPS2 TX2) */
#define RDOF_CHZHW_DUC_CTRL_TX1_OFF 4u     /* TX1's lane off: zeros */
#define RDOF_CHZHW_DUC_CAPS2_TX2 1u        /* TX2 has a lane */
#define RDOF_CHZHW_DUC_CAPS2_NCO 2u        /* an NCO a lane */

typedef struct {
    rdof_chzhw_io_t io;
    int order, r_bits, gain_bits, shift; /* CAPS */
    int tx2, nco;                        /* CAPS2 */
    int r;                               /* started at, 0 off */
    unsigned lanes;                      /* bit 0 TX1, bit 1 TX2: the lanes on */
} rdof_chzhw_duc_t;

/* Check ID, read CAPS, and leave it off. 0, or -1 with why in err. */
int rdof_chzhw_duc_probe(rdof_chzhw_duc_t *d, const rdof_chzhw_io_t *io, char *err, size_t cap);
/* The R it takes: from the smallest whose GAIN fits to the largest INTERP holds. */
int rdof_chzhw_duc_min_r(const rdof_chzhw_duc_t *d);
int rdof_chzhw_duc_max_r(const rdof_chzhw_duc_t *d);
/* On at R (off first), TX1's lane only. 0, or -1 with why in err. */
int rdof_chzhw_duc_start(rdof_chzhw_duc_t *d, int r, char *err, size_t cap);
/* On at R (off first) with the lanes in `lanes` (bit 0 TX1, bit 1 TX2), the NCOs at 0. */
int rdof_chzhw_duc_start_lanes(rdof_chzhw_duc_t *d, int r, unsigned lanes, char *err, size_t cap);
/* While on: the lanes on now (one turned on starts from zero). -1 if TX2 is asked of one without its lane. */
int rdof_chzhw_duc_set_lanes(rdof_chzhw_duc_t *d, unsigned lanes);
/* TX channel `tx` (0 or 1)'s NCO step. -1 without NCOs (inc must then be 0). */
int rdof_chzhw_duc_set_nco(rdof_chzhw_duc_t *d, int tx, uint32_t inc);
uint32_t rdof_chzhw_duc_status(const rdof_chzhw_duc_t *d);
/* Off: the stock path. */
void rdof_chzhw_duc_stop(rdof_chzhw_duc_t *d);

#ifdef __cplusplus
}
#endif

#endif

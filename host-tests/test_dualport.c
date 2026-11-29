// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * Two receive ports on the FPGA channelizer's design (rust's dualport.rs, rdof/sdr/dualport.h; Rust only), through
 * the C interface rdofradio calls: the block's NCO steps as the float channelizer's offsets and corrections, a tone
 * through it at the block's output scale and steady at baseband, and the two-port ring.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/sdr/channelizer.h"
#include "rdof/sdr/chzfx.h"
#include "rdof/sdr/dualport.h"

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

#define RATE 240000.0
#define STEP 5

static void steer(void)
{
    const uint32_t inc[2] = {rdof_chzfx_inc(50000, RATE), rdof_chzfx_inc(-80000, RATE)};
    double base[2] = {NAN, -80000}, corr[2];
    uint32_t moved = rdof_dualport_steer(RATE, inc, base, corr, 2, 3000);
    CHECK(moved == 1 && fabs(base[0] - 50000) < 0.01 && fabs(corr[0]) < 0.01, "first: %x %.2f %.2f", moved, base[0],
          corr[0]);
    CHECK(base[1] == -80000 && fabs(corr[1]) < 0.01, "kept: %.2f %.2f", base[1], corr[1]);
    const uint32_t afc[2] = {rdof_chzfx_inc(50300, RATE), rdof_chzfx_inc(-90000, RATE)};
    moved = rdof_dualport_steer(RATE, afc, base, corr, 2, 3000);
    CHECK(moved == 2 && fabs(base[0] - 50000) < 0.01 && fabs(corr[0] - 300) < 0.01, "an AFC step: %x %.2f", moved,
          corr[0]);
    CHECK(fabs(base[1] + 90000) < 0.01 && fabs(corr[1]) < 0.01, "a calibration's: %.2f", base[1]);
}

/* A tone 300 Hz over a channel at 50 kHz, the AFC's step on it: the channel's output at baseband, steady, at the
 * block's scale (RDOF_CHZFX_OUT_SCALE a step) */
static void tone(void)
{
    enum { N = 48000 };
    rdof_cf_t *x = malloc(sizeof *x * N);
    for (int i = 0; i < N; i++)
        x[i] = (rdof_cf_t){0.5f * (float)cos(2 * M_PI * 50300.0 * i / RATE),
                           0.5f * (float)sin(2 * M_PI * 50300.0 * i / RATE)};
    const uint32_t inc[1] = {rdof_chzfx_inc(50300, RATE)};
    double base[1] = {NAN}, corr[1];
    rdof_dualport_steer(RATE, inc, base, corr, 1, 3000);
    CHECK(fabs(base[0] - 50300) < 0.01, "base %.2f", base[0]);
    rdof_chz_t chz;
    CHECK(!rdof_chz_init(&chz, RATE, base, 1, STEP, RDOF_CHZ_OUT_FFT, RDOF_CHZ_CUTOFF_HZ), "init");
    chz.correction_hz[0] = corr[0];
    const int stride = N / STEP + 256;
    rdof_cf_t *y = malloc(sizeof *y * stride);
    rdof_iq16_t *fr = malloc(sizeof *fr * stride);
    const int m = rdof_chz_process(&chz, x, N, y, stride);
    CHECK(m > N / STEP - 200 && m <= N / STEP, "outputs: %d", m);
    CHECK(rdof_dualport_frames(y, stride, 1, m, fr) == 0, "no clipping");
    double amin = 1e9, amax = 0, dph = 0;
    for (int k = m / 2; k < m; k++) {
        const double a = hypot(fr[k].i, fr[k].q);
        amin = a < amin ? a : amin, amax = a > amax ? a : amax;
        const double d = fabs(remainder(atan2(fr[k].q, fr[k].i) - atan2(fr[k - 1].q, fr[k - 1].i), 2 * M_PI));
        dph = d > dph ? d : dph;
    }
    const double want = 0.5 / RDOF_CHZFX_OUT_SCALE;
    CHECK(amin > 0.95 * want && amax < 1.05 * want, "level %.0f-%.0f, want %.0f", amin, amax, want);
    CHECK(dph < 0.01, "at baseband: %.4f rad a sample at most", dph);
    rdof_chz_free(&chz);
    free(x), free(y), free(fr);
}

static void fifo(void)
{
    rdof_cf_t r1[4], r2[4], a[6], b[6], o1[6], o2[6];
    for (int i = 0; i < 6; i++)
        a[i] = (rdof_cf_t){(float)i, 0}, b[i] = (rdof_cf_t){0, (float)-i};
    rdof_dualport_fifo_t f = {.p1 = r1, .p2 = r2, .cap = 4};
    rdof_dualport_put(&f, a, b, 3);
    int got = rdof_dualport_take(&f, o1, o2, 5);
    CHECK(got == 3 && o1[2].re == 2 && o2[1].im == -1 && o1[3].re == 0 && o2[4].im == 0, "short take: %d", got);
    rdof_dualport_put(&f, a, b, 6);
    CHECK(f.n == 4 && f.dropped == 2, "full: %ld held, %lld dropped", f.n, f.dropped);
    got = rdof_dualport_take(&f, o1, o2, 4);
    CHECK(got == 4 && o1[0].re == 2 && o1[3].re == 5 && o2[3].im == -5, "the newest, in order: %.0f %.0f", o1[0].re,
          o1[3].re);
}

int main(void)
{
    steer();
    tone();
    fifo();
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

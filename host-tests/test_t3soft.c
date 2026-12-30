// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A request a modem heard badly, repaired (rdof_t3hat_repair, rust's t3soft.rs; tier3-hat.md 3.8): requests and answers
 * with the symbol errors of real bursts, and what must not come out as one.
 */
#include "rdof/fec.h"
#include "rdof/pdu.h"
#include "rdof/t3hat.h"
#include "rdof/t3rf.h"
#include <stdio.h>
#include <string.h>

#define CC 1
static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

/* a registration, a group call and a private call's C_RAND, a C_ACKU and a BS_Dwn_Act (a sleeping TSCC woken) */
#define NREQ 5
static const uint8_t REQ[NREQ][10] = {{0x9F, 0, 0, 0x4E, 0xFF, 0xFE, 0xC6, 0x0F, 0x42, 0x41},
                                      {0x9F, 0, 0, 0x01, 0, 0, 0x5B, 0x0F, 0x42, 0x42},
                                      {0x9F, 0, 0, 0x00, 0x0F, 0x42, 0x43, 0x0F, 0x42, 0x44},
                                      {0xA1, 0, 0, 0x88, 0x0F, 0x42, 0x41, 0x0F, 0x42, 0x45},
                                      {0xB8, 0, 0, 0, 0, 0, 0, 0x0F, 0x42, 0x46}};
/* the 132 symbols of bursts one modem misheard: + read a level too high, - too low, P and M by two or more */
static const char *const HEARD[] = {
#include "t3soft_heard.inc"
};
#define NHEARD (int)(sizeof HEARD / sizeof *HEARD)

static uint32_t seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525 + 1013904223;
    return (seed >> 8) % n;
}
static int level(const uint8_t *b, int d) { return (int[]){1, 3, -1, -3}[b[d / 4] >> (6 - 2 * (d & 3)) & 3]; }
static void put(uint8_t *b, int d, int v)
{
    const int sh = 6 - 2 * (d & 3);
    v = v > 3 ? 3 : v < -3 ? -3 : v;
    b[d / 4] = (uint8_t)((b[d / 4] & ~(3 << sh)) | (v == 3 ? 1 : v == 1 ? 0 : v == -1 ? 2 : 3) << sh);
}
static bool payload(int d) { return d < 49 || d >= 83; }

int main(void)
{
    uint8_t b[RDOF_BURST_BYTES], pdu[10];
    int dt, cc;
    for (int way = 1; way >= -1; way -= 2) { /* as heard, and turned over: radios off to the other side */
        int lost = 0, fixed = 0, wrong = 0;
        for (int r = 0; r < NREQ; r++) {
            CHECK(rdof_t3rf_pdu_burst(RDOF_DT_CSBK, REQ[r], CC, RDOF_FAMILY_MS, b) && rdof_t3hat_repair(b, pdu) &&
                      !memcmp(pdu, REQ[r], 10),
                  "request %d undamaged", r);
            for (int h = 0; h < NHEARD; h++) {
                rdof_t3rf_pdu_burst(RDOF_DT_CSBK, REQ[r], CC, RDOF_FAMILY_MS, b);
                for (int d = 0; d < 132; d++) {
                    const char c = HEARD[h][d];
                    put(b, d, level(b, d) + way * (c == '+' ? 2 : c == '-' ? -2 : c == 'P' ? 4 : c == 'M' ? -4 : 0));
                }
                if (rdof_t3rf_burst_pdu(b, &dt, &cc, pdu) != RDOF_T3RF_PDU_BAD)
                    continue;
                lost++;
                if (rdof_t3hat_repair(b, pdu))
                    memcmp(pdu, REQ[r], 10) ? wrong++ : fixed++;
            }
        }
        printf("misheard%s: %d the usual decoder gives up on, %d repaired, %d wrong\n", way < 0 ? ", turned over" : "",
               lost, fixed, wrong);
        CHECK(lost > 40 && fixed * 100 >= lost * 85 && !wrong, "misheard requests");
    }

    /* a good block that isn't a request or an answer: a grant, another feature set's, a protected one */
    static const uint8_t NOT[3][10] = {{0xB1, 0, 0, 0x10, 0, 0, 0x5B, 0x0F, 0x42, 0x42},
                                       {0x9F, 0x10, 0, 0x01, 0, 0, 0x5B, 0x0F, 0x42, 0x42},
                                       {0xDF, 0, 0, 0x01, 0, 0, 0x5B, 0x0F, 0x42, 0x42}};
    for (int r = 0; r < 3; r++) {
        rdof_t3rf_pdu_burst(RDOF_DT_CSBK, NOT[r], CC, RDOF_FAMILY_MS, b);
        CHECK(!rdof_t3hat_repair(b, pdu), "block %d is no request", r);
    }
    /* noise, and requests with half their symbols wrong */
    int noise = 0;
    for (int i = 0; i < 6000; i++) {
        const uint8_t *q = REQ[rnd(NREQ)];
        rdof_t3rf_pdu_burst(RDOF_DT_CSBK, q, CC, RDOF_FAMILY_MS, b);
        for (int d = 0; d < 132; d++)
            if (payload(d) && ((i & 1) || rnd(2)))
                put(b, d, 2 * (int)rnd(4) - 3);
        if (rdof_t3hat_repair(b, pdu) && memcmp(pdu, q, 10))
            noise++;
    }
    CHECK(!noise, "%d requests out of noise", noise);
    printf("%s\n", fails ? "t3soft: FAILED" : "t3soft: ok");
    return fails ? 1 : 0;
}

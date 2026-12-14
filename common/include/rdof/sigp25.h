// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The `p25` signal mode, transmit only (docs/spec/bench-api.md 14.6): a P25 trunked site's channel, one a job or a
 * carrier of a `carriers` job: `chan` "cc" (a Phase 1 control channel, C4FM), "fdma" (Phase 1 voice, C4FM) or "tdma"
 * (Phase 2 voice, H-DQPSK), the job's `calls` granted on the control channel and carried on the voice channels. In
 * rust (src/sigp25.rs, on p25cc.rs, p25fdma.rs, p25tdma.rs, p25mod.rs), with no C twin: a build without the Rust has
 * no p25 mode.
 */
#ifndef RDOF_SIGP25_H
#define RDOF_SIGP25_H

#include <stddef.h>

#include "rdof/jsonp.h"
#include "rdof/sigmode.h"

#ifdef __cplusplus
extern "C" {
#endif

void *rdof_sigp25_tx_new(const rdof_jdoc_t *d, int job, double fs, double *seconds, char *error, size_t ecap);
void rdof_sigp25_tx_free(void *tx);
rdof_sig_src_t rdof_sigp25_tx_src(void *tx);
size_t rdof_sigp25_tx_report(void *tx, char *out, size_t cap);
size_t rdof_sigp25_tx_record(void *tx, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif

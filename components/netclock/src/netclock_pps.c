// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
#include "netclock_pps.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void nc_pps_init(nc_pps_t *p)
{
    memset(p, 0, sizeof(*p));
}

void nc_pps_hint(nc_pps_t *p, int64_t edge_t_us, int64_t utc_sec)
{
    p->hint_t = edge_t_us;
    p->hint_sec = utc_sec;
}

// The edge's second from the receiver's label: whole seconds after the named edge, by the local clock.
static bool by_hint(const nc_pps_t *p, int64_t t_us, int64_t *sec)
{
    int64_t dt = t_us - p->hint_t;
    if (!p->hint_t || dt < 0 || dt > NC_PPS_HINT_S * 1000000LL) {
        return false;
    }
    int64_t k = (dt + 500000) / 1000000;
    if (llabs(dt - k * 1000000) > NC_PPS_LABEL_US) {
        return false;
    }
    *sec = p->hint_sec + k;
    return true;
}

bool nc_pps_edge(nc_pps_t *p, int64_t t_us, bool clock_ok, int64_t clock_utc_us, int64_t *ref_utc_us)
{
    p->edges++;
    int64_t sec = 0;
    if (by_hint(p, t_us, &sec)) {
        p->by_hint++;  // the receiver's number wins over the clock's
    } else if (!clock_ok || llabs(clock_utc_us - (sec = (clock_utc_us + 500000) / 1000000) * 1000000) >
                                NC_PPS_LABEL_US) {
        // No clock, or too far from a whole second for it (or the pulse) to be trusted to name it.
        p->unlabeled++;
        p->last_t = 0;
        p->good = 0;
        return false;
    }
    if (p->last_t) {
        // Whole seconds since the last good edge, by both the local clock and the labels.
        int64_t dt = t_us - p->last_t;
        int64_t n = sec - p->last_sec;
        if (n < 1 || fabs((double)dt - (double)n * 1e6) > (double)n * 1e6 * NC_PPS_TOL) {
            // A glitch, a missed second the labels don't agree on, or a jump: start over from this edge.
            p->bad++;
            p->good = 0;
        }
    }
    p->last_t = t_us;
    p->last_sec = sec;
    if (++p->good < NC_PPS_EVERY) {
        return false;
    }
    p->good = 0;
    *ref_utc_us = sec * 1000000;
    return true;
}

void nc_gnss_init(nc_gnss_t *g)
{
    memset(g, 0, sizeof(*g));
}

bool nc_gnss_lag(nc_gnss_t *g, int64_t lag_us)
{
    if (g->n < NC_GNSS_LAG_LEARN) {
        g->n++;
        g->lag_us += ((double)lag_us - g->lag_us) / g->n;
        return true;
    }
    if (fabs((double)lag_us - g->lag_us) <= NC_GNSS_LAG_TOL_US) {
        g->off_run = 0;
        g->lag_us += ((double)lag_us - g->lag_us) / 16;
        return true;
    }
    g->rejected++;
    if (++g->off_run >= NC_GNSS_LAG_RESET) {
        g->n = 0;
        g->lag_us = 0;
        g->off_run = 0;
    }
    return false;
}

bool nc_gnss_ntp(nc_gnss_t *g, int64_t ntp_minus_clock_us)
{
    const int64_t k = (ntp_minus_clock_us + (ntp_minus_clock_us >= 0 ? 500000 : -500000)) / 1000000;
    if (k == 0 || llabs(ntp_minus_clock_us - k * 1000000) > NC_GNSS_FIX_US) {
        g->fix_pending = 0;
        return false;
    }
    if (g->fix_pending != k) {
        g->fix_pending = (int32_t)k;
        return false;
    }
    g->fix_pending = 0;
    g->fix_s += (int32_t)k;
    g->fixes++;
    return true;
}

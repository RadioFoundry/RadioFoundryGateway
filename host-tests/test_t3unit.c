// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* Two trunked sites (rdof/t3unit.h) with simulated MSs over the full burst path (rdof/t3sim.h), joined by an
 * in-process broker (retained messages, + wildcards, no local echo) with a stand-in router (pc/{dst} to dl/{the node
 * whose record has dst}; where/{id} from each record): registration and its records, a wide group call heard at the
 * other site, an individual call across the sites through the setup, packet data across the sites (the setup with
 * its data flag, the data_pdu item: tier3.md 5.10, checked byte for byte), provisioning (cfg/net), commands, a
 * restart that reads the records back, and an MS that roams from one site to the other. */
#define _DEFAULT_SOURCE /* memmem */
#define _DARWIN_C_SOURCE
#include <stdalign.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdof/ambe.h"
#include "rdof/fec.h"
#include "rdof/hblink.h"
#include "rdof/ipgw.h"
#include "rdof/pdu.h"
#include "rdof/t3cfg.h"
#include "rdof/t3sim.h"
#include "rdof/t3unit.h"

static int fails;

#define CHECK(cond, ...)                                                                                           \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            fails++;                                                                                               \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                                 \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

/* ── the broker ─────────────────────────────────────────────────────────── */

#define CLIENTS 3
#define FILTERS 32
#define RETAINED 256
#define QUEUE 4096

typedef struct {
    char topic[128];
    uint8_t *data;
    size_t len;
} msg_t;

static struct {
    char filt[CLIENTS][FILTERS][128];
    int nfilt[CLIENTS];
    msg_t retained[RETAINED];
    int nret;
    struct {
        int to;
        msg_t m;
    } q[QUEUE];
    int qn;
    rdof_t3unit_t *unit[CLIENTS];
    int published, pc_routed;
    msg_t pc[16]; /* the pc messages the sites publish, while capturing (npc >= 0) */
    int npc;
} B = {.npc = -1};

static bool match(const char *f, const char *t)
{
    while (*f && *t) {
        if (*f == '+') {
            while (*t && *t != '/')
                t++;
            f++;
            continue;
        }
        if (*f == '#')
            return true;
        if (*f != *t)
            return false;
        f++, t++;
    }
    return !*f && !*t;
}

static msg_t copy_msg(const char *topic, const void *data, size_t len)
{
    msg_t m;
    snprintf(m.topic, sizeof m.topic, "%s", topic);
    m.data = malloc(len + 1);
    memcpy(m.data, data, len);
    m.data[len] = 0;
    m.len = len;
    return m;
}

static void enqueue(int to, const char *topic, const void *data, size_t len)
{
    if (B.qn < QUEUE) {
        B.q[B.qn].to = to;
        B.q[B.qn++].m = copy_msg(topic, data, len);
    }
}

static int record_node(uint32_t id, char *node, size_t cap)
{
    char suffix[32];
    snprintf(suffix, sizeof suffix, "/ms/%u", (unsigned)id);
    for (int i = 0; i < B.nret; i++) {
        const char *t = B.retained[i].topic;
        const size_t n = strlen(t), sn = strlen(suffix);
        if (n > sn && !strcmp(t + n - sn, suffix) && !strncmp(t, "DMR/node/", 9) && B.retained[i].len) {
            snprintf(node, cap, "%.*s", (int)(n - sn - 9), t + 9);
            return 1;
        }
    }
    return 0;
}

static void broker_publish(int from, const char *topic, const void *data, size_t len, bool retain)
{
    B.published++;
    if (B.npc >= 0 && B.npc < 16 && from >= 0 && !strncmp(topic, "DMR/pc/", 7))
        B.pc[B.npc++] = copy_msg(topic, data, len);
    if (retain) {
        int i = 0;
        while (i < B.nret && strcmp(B.retained[i].topic, topic))
            i++;
        if (i < B.nret)
            free(B.retained[i].data);
        if (!len) {
            if (i < B.nret)
                B.retained[i] = B.retained[--B.nret];
        } else if (i < RETAINED) {
            B.retained[i] = copy_msg(topic, data, len);
            if (i == B.nret)
                B.nret++;
        }
    }
    for (int c = 0; c < CLIENTS; c++) {
        if (c == from || !B.unit[c])
            continue;
        for (int k = 0; k < B.nfilt[c]; k++)
            if (match(B.filt[c][k], topic)) {
                enqueue(c, topic, data, len);
                break;
            }
    }
    /* the router: a registration record moves where/{id} (mqtt-net.md: a trunked site drops a record a newer one
       elsewhere replaced) */
    unsigned rid;
    char rnode[48];
    const char *at = len ? memmem(data, len, "\"at\":\"", 6) : NULL;
    if (retain && at && sscanf(topic, "DMR/node/%47[^/]/ms/%u", rnode, &rid) == 2) {
        char wt[64], w[160];
        snprintf(wt, sizeof wt, "DMR/where/%u", rid);
        const int n = snprintf(w, sizeof w, "{\"node\":\"%s\",\"at\":\"%.24s\",\"source\":\"reg\"}", rnode, at + 6);
        broker_publish(-1, wt, w, (size_t)n, true);
    }
    /* the router: pc/{dst}/{node} to dl/{where dst is registered} */
    unsigned dst;
    char node[48], dl[128];
    if (sscanf(topic, "DMR/pc/%u/", &dst) == 1 && record_node(dst, node, sizeof node)) {
        snprintf(dl, sizeof dl, "DMR/dl/%s", node);
        B.pc_routed++;
        broker_publish(-1, dl, data, len, false);
    }
}

static void broker_deliver(void)
{
    for (int i = 0; i < B.qn; i++) {
        if (B.unit[B.q[i].to])
            rdof_t3unit_message(B.unit[B.q[i].to], B.q[i].m.topic, B.q[i].m.data, B.q[i].m.len);
        free(B.q[i].m.data);
    }
    B.qn = 0;
}

static const msg_t *retained(const char *topic)
{
    for (int i = 0; i < B.nret; i++)
        if (!strcmp(B.retained[i].topic, topic))
            return &B.retained[i];
    return NULL;
}

/* ── a site ─────────────────────────────────────────────────────────────── */

typedef struct {
    int client;
    rdof_t3unit_t *u;
    void *mem;
    rdof_t3sim_t sim;
    rdof_t3ms_t *ms[2];
    uint32_t id[2];
    int logs;
    struct {
        bool start;
        uint32_t src;
        int64_t k;
    } lh[64]; /* io.net_call: last heard's network rows */
    int nlh;
} site_t;

extern int64_t rdof_test_k;

static void io_net_call(void *ctx, bool start, int ch, uint32_t src, uint32_t dst, bool group)
{
    (void)ch, (void)dst, (void)group;
    site_t *s = ctx;
    if (s->nlh < 64)
        s->lh[s->nlh].start = start, s->lh[s->nlh].src = src, s->lh[s->nlh++].k = rdof_test_k;
}

/* Index of the first net_call row from i on: start (or end) for src; -1 none. */
static int lh_find(const site_t *s, int i, bool start, uint32_t src)
{
    for (; i < s->nlh; i++)
        if (s->lh[i].start == start && s->lh[i].src == src)
            return i;
    return -1;
}

static void io_publish(void *ctx, const char *topic, const void *data, size_t len, int qos, bool retain)
{
    site_t *s = ctx;
    broker_publish(s->client, topic, data, len, retain);
}

static void io_subscribe(void *ctx, const char *const *f, int n)
{
    site_t *s = ctx;
    B.nfilt[s->client] = 0;
    for (int i = 0; i < n && i < FILTERS; i++)
        snprintf(B.filt[s->client][B.nfilt[s->client]++], 128, "%s", f[i]);
    for (int r = 0; r < B.nret; r++) /* the retained ones, as a broker sends them on a subscribe */
        for (int i = 0; i < B.nfilt[s->client]; i++)
            if (match(B.filt[s->client][i], B.retained[r].topic)) {
                enqueue(s->client, B.retained[r].topic, B.retained[r].data, B.retained[r].len);
                break;
            }
}

static void io_log(void *ctx, const char *text)
{
    site_t *s = ctx;
    s->logs++;
    if (getenv("RDOF_TEST_VERBOSE"))
        printf("[%d] %s\n", s->client, text);
}

static uint32_t rng = 12345;
static uint32_t io_rand(void *ctx)
{
    rng ^= rng << 13, rng ^= rng >> 17, rng ^= rng << 5;
    return rng;
}

#define TG 9
#define T0 1793912651000LL

/* site A's IP gateway (tier3.md 3.16): packet data to the site goes in, what it sends goes down as the site's data */
static struct {
    rdof_ipgw_t *g;
    site_t *site;
    int bursts, sent, udp;
} GW;

static void io_data(void *ctx, int ch, int dt, const uint8_t *burst, uint32_t src, uint32_t dst)
{
    site_t *s = ctx;
    if (!GW.g || s != GW.site)
        return;
    GW.bursts++;
    extern int64_t rdof_test_k;
    const rdof_ipgw_where_t w = {.source = 0, .slot = (ch & 1) + 1, .freq = 0, .cc = 1};
    rdof_ipgw_burst(GW.g, &w, dt, burst, 1.0 + (double)rdof_test_k * 0.03); /* the slot clock, in s */
}

static int gw_fail_next; /* the next sends that fail (an ACK lost on its way) */
static bool gw_send_dmr(void *ctx, const rdof_ipgw_dmr_t *p)
{
    site_t *s = ctx;
    GW.sent++;
    if (gw_fail_next > 0) {
        gw_fail_next--;
        return false;
    }
    return rdof_t3unit_data_tx(s->u, p->src, p->dst, false, p->response, p->nbursts, p->control, &p->bursts[0][0]);
}

static bool gw_open(void *ctx, int flow) { return true; }
static bool gw_send_udp(void *ctx, int flow, uint32_t ip, uint16_t port, const uint8_t *data, size_t len, int ttl)
{
    GW.udp++;
    return true;
}

static int site_ip_upload; /* the next site_open's ip_upload */

static void site_open(site_t *s, int client, const char *node, int site_no, uint32_t id0, int64_t at_ms)
{
    memset(s, 0, sizeof *s);
    s->client = client;
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.site = (uint16_t)site_no;
    cfg.priority = (uint8_t)client; /* site-b radiates 1 with its neighbors (361-4 table 6.81) */
    cfg.ip_upload = (uint8_t)site_ip_upload;
    pol.wide_tg.all = 1;
    s->u = calloc(1, rdof_t3unit_size());
    s->mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    const rdof_t3unit_io_t io = {io_publish, io_subscribe, io_log, NULL, io_rand, s, io_data, NULL, io_net_call};
    char err[120];
    CHECK(rdof_t3unit_init(s->u, s->mem, &cfg, &pol, &io, "DMR", node, 0, "test", err, sizeof err), "init: %s",
          err);
    B.unit[client] = s->u;
    const uint32_t tg[1] = {TG};
    const uint16_t chans[1] = {1};
    for (int i = 0; i < 2; i++) {
        s->id[i] = id0 + (uint32_t)i;
        s->ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(s->ms[i], s->id[i], tg, 1, chans, 1, 7 + (uint32_t)client * 2 + (uint32_t)i);
        rdof_t3ms_do(s->ms[i], RDOF_T3MS_DO_REGISTER, TG, 0, 0, at_ms + 300 + 400 * i);
    }
    rdof_t3sim_init(&s->sim, s->u, 2, s->ms, s->id);
    rdof_t3unit_run(s->u, (at_ms - T0) / 30, at_ms);
    rdof_t3unit_link(s->u, true);
}

static void site_close(site_t *s)
{
    B.unit[s->client] = NULL;
    for (int i = 0; i < 2; i++)
        free(s->ms[i]);
    free(s->mem);
    free(s->u);
}

static site_t A, Bs;
int64_t rdof_test_k; /* the slot number (io_data's clock) */
#define K rdof_test_k

static void run(int ms)
{
    for (int64_t end = K + ms / 30; K < end; K++) {
        const int64_t now = T0 + K * 30;
        rdof_t3sim_slot(&A.sim, K, now);
        rdof_t3sim_slot(&Bs.sim, K, now);
        broker_deliver();
        if (K % 10 == 0) {
            rdof_t3unit_tick(A.u, now);
            rdof_t3unit_tick(Bs.u, now);
        }
    }
}

static rdof_t3ms_status_t ms_status(site_t *s, int i)
{
    rdof_t3ms_status_t st;
    rdof_t3ms_status(s->ms[i], &st);
    return st;
}

/* A group call on TG from A's first MS, talk_ms long: how long A's other MS stays on the payload channel. */
static int hang_ms(int talk_ms)
{
    rdof_t3ms_do(A.ms[0], RDOF_T3MS_DO_GROUP, TG, talk_ms, 0, T0 + K * 30);
    int waited = 0;
    while (ms_status(&A, 1).state != RDOF_T3MS_PAYLOAD && waited < 3000)
        run(30), waited += 30;
    int held = 0;
    while (ms_status(&A, 1).state == RDOF_T3MS_PAYLOAD && held < 20000)
        run(30), held += 30;
    run(1000);
    return held;
}


/* ── an external MS, through the sim's hooks only (rdofradio --sim-ext) ── */

static struct {
    rdof_t3ms_t *ms;
    int voice_n, dup, stray;
    uint32_t cach_bad, cach_ok, heard, fates[3];
} X;

static int ext_in(void *ctx, int64_t k, rdof_t3sim_in_t *in, int max)
{
    (void)ctx;
    int n = 0;
    rdof_t3ms_tx_t tx;
    if (X.stray && max > n) { /* a burst on the slot not on air */
        rdof_t3ms_tx_t t = {.ch = (uint8_t)(1 - (k & 1)), .kind = 2, .what = RDOF_T3_VOICE_FRAME};
        in[n].ch = t.ch;
        rdof_t3sim_ms_burst(&t, 1, 1, &in[n].b);
        n++;
    }
    if (!rdof_t3ms_tx(X.ms, k, T0 + k * 30, &tx))
        return n;
    int vn = X.voice_n;
    if (tx.kind != 1)
        X.voice_n = tx.what == RDOF_T3_VOICE_FRAME ? (vn + 1) % 6 : 0;
    for (int d = 0; d <= (X.dup && tx.kind == 1) && n < max; d++) {
        in[n].ch = tx.ch;
        if (rdof_t3sim_ms_burst(&tx, vn, rdof_t3unit_cfg(A.u)->cc, &in[n].b))
            n++;
    }
    return n;
}

static void ext_out(void *ctx, int64_t k, const rdof_t3sim_out_t *out, int ncar, int at_next,
                    const rdof_t3sim_in_t *in, int nin)
{
    (void)ctx;
    for (int e = 0; e < nin; e++)
        X.fates[in[e].fate]++;
    int at, slot, lcss;
    uint32_t p17;
    if (rdof_t3rf_cach_read(out[0].cach, &at, &slot, &lcss, &p17) && at == out[0].at && slot == (int)(k & 1) + 1)
        X.cach_ok++;
    else
        X.cach_bad++;
    rdof_t3ms_status_t st;
    rdof_t3ms_status(X.ms, &st);
    if ((st.ch & 1) != (int)(k & 1) || st.ch / 2 >= ncar)
        return;
    const rdof_t3sim_out_t *o = &out[st.ch / 2];
    X.heard += o->pdu_ok;
    rdof_t3ms_rx(X.ms, st.ch, k, (uint8_t)(o->pdu_ok ? o->dt : 0), o->blk, st.ch == 0 && at_next > 0);
}

/* ── the Rust's mirrors of the C structs, and its memory ─────────────────── */

#define LAYOUT(t) {#t, sizeof(t), _Alignof(t)}
#define HEAD(t) {#t " head", offsetof(t, ctx) + sizeof(void *), _Alignof(t)}

static void test_layouts(void)
{
    static const rdof_t3_layout_t c[] = {
        LAYOUT(rdof_t3unit_peer_t),     LAYOUT(rdof_t3unit_io_t),     LAYOUT(rdof_t3unit_counts_t),
        LAYOUT(rdof_mn_hdr_t),          LAYOUT(rdof_mn_setup_t),      LAYOUT(rdof_mn_ev_t),
        LAYOUT(rdof_mn_record_t),       LAYOUT(rdof_mn_where_t),      LAYOUT(rdof_mn_chan_status_t),
        LAYOUT(rdof_mn_trunk_status_t), LAYOUT(rdof_mn_status_t),     LAYOUT(rdof_mn_carrier_t),
        LAYOUT(rdof_mn_trunk_info_t),   LAYOUT(rdof_mn_timer_t),      LAYOUT(rdof_mn_site_cfg_t),
        LAYOUT(rdof_mn_tg_cfg_t),       LAYOUT(rdof_mn_ms_cfg_t),     LAYOUT(rdof_mn_cfg_t),
        LAYOUT(rdof_mn_cmd_t),          HEAD(rdof_mn_up_t),           HEAD(rdof_mn_down_t),
        LAYOUT(rdof_t3phone_cfg_t),     LAYOUT(rdof_t3unit_phone_counts_t),
    };
    const size_t n = sizeof c / sizeof c[0];
    size_t i = 0;
    for (const rdof_t3_layout_t *r; (r = rdof_t3unit_layout(i)) && r->name; i++) {
        CHECK(i < n, "rust lists %s, C doesn't", r->name);
        if (i >= n)
            break;
        CHECK(strcmp(r->name, c[i].name) == 0, "%zu: rust %s, C %s", i, r->name, c[i].name);
        CHECK(r->size == c[i].size && r->align == c[i].align, "%s: rust %zu/%zu, C %zu/%zu", c[i].name, r->size,
              r->align, c[i].size, c[i].align);
    }
    CHECK(i == n, "rust lists %zu structs, C %zu", i, n);
    CHECK(rdof_mn_up_size() == sizeof(rdof_mn_up_t) && rdof_mn_up_align() == _Alignof(rdof_mn_up_t) &&
              rdof_mn_down_size() == sizeof(rdof_mn_down_t) && rdof_mn_down_align() == _Alignof(rdof_mn_down_t),
          "mqtt-net's sizes");
}

/* The unit's memory: room for the uplinks and the downlink, malloc's alignment enough, less refused; a unit off the
   network publishes nothing. */
static int quiet_publishes;
static void quiet_publish(void *ctx, const char *topic, const void *data, size_t len, int qos, bool retain)
{
    quiet_publishes++;
}

static void test_memory(void)
{
    const size_t size = rdof_t3unit_size();
    CHECK(size > 4 * sizeof(rdof_mn_up_t) + sizeof(rdof_mn_down_t) + sizeof(rdof_mn_cfg_t), "size %zu", size);
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    const rdof_t3unit_io_t io = {quiet_publish, NULL, NULL, NULL, NULL, NULL};
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    uint8_t *raw = malloc(size + 16);
    char err[120] = "";
    CHECK(!rdof_t3unit_init((rdof_t3unit_t *)(raw + 1), mem, &cfg, &pol, &io, "DMR", "x", 0, NULL, err, sizeof err) &&
              strstr(err, "aligned"),
          "misaligned memory refused: %s", err);
    rdof_t3unit_t *u = (rdof_t3unit_t *)(raw + 8);
    memset(raw, 0xA5, size + 16);
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    CHECK(raw[8 + size] == 0xA5 && raw[7] == 0xA5, "init stays in its %zu bytes", size);
    CHECK(rdof_t3unit_cfg(u)->cc == cfg.cc && rdof_t3unit_cfg(u)->ncarriers == cfg.ncarriers, "cfg");
    CHECK(rdof_t3unit_rf(u)->tscc && rdof_t3unit_rf(u)->ncarriers == cfg.ncarriers, "the radio layer");
    int np = -1;
    const uint32_t *ids = NULL;
    CHECK(rdof_t3unit_peers(u, &np) && np == 0 && rdof_t3unit_neighbors(u) == 0 &&
              rdof_t3unit_tg_policies(u, &ids) == 0 && ids,
          "no peers, neighbors or cfg/tg (%d)", np);
    rdof_t3unit_run(u, 0, T0);
    rdof_t3unit_run(u, 40, T0 + 1200);
    rdof_t3unit_message(u, "DMR/cfg/net", "{\"rev\":1}", 9);
    rdof_t3unit_link(u, true);
    rdof_t3unit_tick(u, T0 + 20000);
    CHECK(quiet_publishes == 0 && rdof_t3unit_counts(u)->cfg_applied == 0, "off the network: %d published",
          quiet_publishes);
    char st[2048];
    CHECK(rdof_t3unit_status_json(u, st, sizeof st) > 0 && strstr(st, "\"uptime_s\":20"), "status: %s", st);
    rdof_t3unit_tick(u, T0 + 20000 + 1700000000000LL); /* the first time sync: a clock step isn't uptime */
    rdof_t3unit_tick(u, T0 + 21000 + 1700000000000LL);
    CHECK(rdof_t3unit_status_json(u, st, sizeof st) > 0 && strstr(st, "\"uptime_s\":21"), "after a step: %s", st);
    rdof_t3unit_tick(u, T0 + 15000 + 1700000000000LL); /* and back */
    CHECK(rdof_t3unit_status_json(u, st, sizeof st) > 0 && strstr(st, "\"uptime_s\":21"), "after a step back: %s", st);
    CHECK(rdof_t3unit_at(u, 40) >= 0 && rdof_t3unit_at(u, 40 - RDOF_T3UNIT_RING) == -1 && rdof_t3unit_at(u, -1) == -1,
          "the held slots");
    free(raw);
    free(mem);
}

/* rdof/t3sim.h's Rust (rust/src/t3sim.rs) mirrors its structs: the same layouts. */
const rdof_t3_layout_t *rdof_t3sim_layout(size_t i);

static void test_sim_layouts(void)
{
    static const rdof_t3_layout_t c[] = {LAYOUT(rdof_t3sim_in_t), LAYOUT(rdof_t3sim_out_t), LAYOUT(rdof_t3sim_t)};
    const size_t n = sizeof c / sizeof c[0];
    size_t i = 0;
    for (const rdof_t3_layout_t *r; (r = rdof_t3sim_layout(i)) && r->name; i++) {
        CHECK(i < n, "rust lists %s, C doesn't", r->name);
        if (i >= n)
            break;
        CHECK(strcmp(r->name, c[i].name) == 0, "%zu: rust %s, C %s", i, r->name, c[i].name);
        CHECK(r->size == c[i].size && r->align == c[i].align, "%s: rust %zu/%zu, C %zu/%zu", c[i].name, r->size,
              r->align, c[i].size, c[i].align);
    }
    CHECK(i == n, "rust lists %zu structs, C %zu", i, n);
}

/* A simulated MS's voice bursts B-E carry the call's LC embedded (361-1 7.1.4): a radio that hears the call late
 * still learns who talks to whom. */
static void test_sim_embedded(void)
{
    const rdof_t3ms_tx_t tx = {.ch = 1, .kind = 2, .what = RDOF_T3_VOICE_FRAME, .group = 0, .src = 1000002,
                               .dst = 1000001};
    uint8_t raw[128];
    for (int n = 1; n <= 4; n++) {
        rdof_burst_t b;
        CHECK(rdof_t3sim_ms_burst(&tx, n, 2, &b), "voice burst %d", n);
        rdof_embedded_signalling(b.burst, raw + (n - 1) * 32);
    }
    uint8_t lc[9];
    CHECK(rdof_embedded_lc_decode(raw, lc), "the embedded LC decodes");
    const uint32_t dst = (uint32_t)lc[3] << 16 | lc[4] << 8 | lc[5], src = (uint32_t)lc[6] << 16 | lc[7] << 8 | lc[8];
    CHECK(lc[0] == 3 && dst == 1000001 && src == 1000002, "unit to unit LC 1000002 -> 1000001: flco %d, %u -> %u",
          lc[0] & 0x3f, src, dst);

    /* the voice: valid AMBE+2 frames (no FEC errors), never one equal to the one before (a radio takes a repeated
       frame for a stale read) */
    uint8_t last[9] = {0};
    int repeats = 0, errors = 0;
    for (int n = 0; n < 12; n++) {
        rdof_burst_t b;
        rdof_t3sim_ms_burst(&tx, n % 6, 2, &b);
        uint8_t f[3][9];
        rdof_ambe_frames(b.burst, f);
        for (int k = 0; k < 3; k++) {
            errors += rdof_ambe_decode_frame(f[k], NULL);
            repeats += !memcmp(f[k], last, 9);
            memcpy(last, f[k], 9);
        }
    }
    CHECK(errors == 0 && repeats == 0, "varied voice: %d FEC errors, %d repeated frames", errors, repeats);

    /* a recording (rdof_t3sim_ambe): its frames in order, looped, from the first again at each call's header */
    uint8_t rec[4][9];
    for (int i = 0; i < 4; i++) {
        uint8_t p[49] = {0};
        p[i] = 1;
        rdof_ambe_encode_frame(p, rec[i]);
    }
    rdof_t3sim_ambe(rec[0], 4);
    rdof_t3ms_tx_t h = tx;
    h.what = RDOF_T3_VOICE_HEADER;
    rdof_burst_t b;
    rdof_t3sim_ms_burst(&h, 0, 2, &b);
    int at = 0, wrong = 0;
    for (int n = 0; n < 3; n++) {
        if (n == 2) { /* a new call */
            rdof_t3sim_ms_burst(&h, 0, 2, &b);
            at = 0;
        }
        rdof_t3sim_ms_burst(&tx, n, 2, &b);
        uint8_t f[3][9];
        rdof_ambe_frames(b.burst, f);
        for (int k = 0; k < 3; k++, at++)
            wrong += memcmp(f[k], rec[at % 4], 9) != 0;
    }
    rdof_t3sim_ambe(NULL, 0);
    rdof_t3sim_ms_burst(&tx, 1, 2, &b);
    uint8_t f[3][9];
    rdof_ambe_frames(b.burst, f);
    CHECK(wrong == 0 && memcmp(f[0], rec[1], 9), "recorded voice: %d frames out of place; off again", wrong);
}

/* Four carriers (7 payload channels) through the radio layer and the burst path: seven group calls fill every
   payload channel; an emergency then pre-empts one, its talker de-keyed by a Reverse Channel burst on the other
   slot of its carrier, read back from the air; and a status to a talkgroup. */
static void test_carriers4(void)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.ncarriers = 4;
    for (int c = 1; c < 4; c++)
        cfg.carriers[c] = (rdof_t3_carrier_t){438600000u + 25000u * (uint32_t)c, 431000000u + 25000u * (uint32_t)c,
                                              (uint16_t)(c + 1), 0, 1};
    cfg.preempt = 1;
    const rdof_t3unit_io_t io = {quiet_publish, NULL, NULL, NULL, NULL, NULL};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    CHECK(rdof_t3unit_rf(u)->ncarriers == 4, "4 carriers in the radio layer");
    enum { N = 9 };
    rdof_t3ms_t *ms[N];
    uint32_t id[N];
    const uint16_t chans[4] = {1, 2, 3, 4};
    for (int i = 0; i < N; i++) {
        const uint32_t tg[1] = {i == 8 ? 11u : 10u + (uint32_t)i};
        id[i] = 3100200 + (uint32_t)i;
        ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(ms[i], id[i], tg, 1, chans, 4, 50 + (uint32_t)i);
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_REGISTER, tg[0], 0, 0, T0 + 300 + 250 * i);
    }
    static rdof_t3sim_t sim;
    rdof_t3sim_init(&sim, u, N, ms, id);
    int64_t k = 0;
#define RUN(msec)                                                                                                  \
    for (int64_t end_ = k + (msec) / 30; k < end_; k++)                                                            \
    rdof_t3sim_slot(&sim, k, T0 + k * 30)
    RUN(8000);
    rdof_t3ms_status_t st;
    int regs = 0;
    for (int i = 0; i < N; i++)
        rdof_t3ms_status(ms[i], &st), regs += st.registered;
    CHECK(regs == N, "all registered (%d)", regs);
    /* seven group calls, on seven talkgroups: every payload channel, one each */
    for (int i = 0; i < 7; i++)
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_GROUP, 10 + (uint32_t)i, 40000, 0, T0 + k * 30 + 200 * i);
    RUN(6000);
    unsigned used = 0;
    int before[7];
    for (int i = 0; i < 7; i++) {
        rdof_t3ms_status(ms[i], &st);
        before[i] = st.ch;
        if (st.state == RDOF_T3MS_PAYLOAD)
            used |= 1u << st.ch;
    }
    CHECK(used == 0xFE, "channels 1-7 in use: 0x%02x", used);
    for (int c = 1; c < 4; c++)
        CHECK(rdof_t3unit_rf(u)->ch[2 * c].tx_traffic > 0 && rdof_t3unit_rf(u)->ch[2 * c + 1].tx_traffic > 0,
              "carrier %d repeats on both slots", c);
    rdof_t3ms_status(ms[8], &st);
    CHECK(st.state == RDOF_T3MS_PAYLOAD && st.ch == before[1], "MS 8 follows talkgroup 11 (ch %d)", st.ch);
    /* the emergency: no channel free, the call on a payload carrier's channel cleared, its talker told by RC */
    rdof_t3ms_do(ms[7], RDOF_T3MS_DO_GROUP, 99, 2000, RDOF_T3MS_F_EMERGENCY, T0 + k * 30);
    int waited = 0;
    do {
        RUN(30);
        waited += 30;
        rdof_t3ms_status(ms[7], &st);
    } while (st.state != RDOF_T3MS_PAYLOAD && waited < 10000);
    CHECK(st.state == RDOF_T3MS_PAYLOAD, "the emergency call got a channel (%d ms)", waited);
    int cleared = -1, ceased_ch = st.ch;
    for (int i = 0; i < 7; i++) {
        rdof_t3ms_status(ms[i], &st);
        if (st.clears)
            cleared = i;
    }
    /* the first call granted went on the TSCC carrier's LCN 1 (a keyed carrier first); the oldest after it goes */
    CHECK(before[0] == 1 && cleared == 1 && ceased_ch == before[1], "MS %d pre-empted, its channel %d to the emergency",
          cleared, ceased_ch);
    CHECK(sim.out_rc >= 1 && rdof_t3unit_rf(u)->ch[before[1] ^ 1].rc_sent >= 1, "RC on the other slot: %u %u",
          sim.out_rc, rdof_t3unit_rf(u)->ch[before[1] ^ 1].rc_sent);
    CHECK(sim.out_bad == 0, "no bad outbound blocks (%u)", sim.out_bad);
    rdof_t3ms_status(ms[8], &st);
    CHECK(st.clears == 1, "MS 8, a listener, back on the TSCC too");
    /* an emergency alarm to talkgroup 11, whose members are back on the TSCC */
    rdof_t3ms_status(ms[1], &st);
    const uint32_t done0 = st.calls_done;
    rdof_t3ms_do(ms[1], RDOF_T3MS_DO_STATUS, 11, 126, RDOF_T3MS_F_TO_GROUP, T0 + k * 30);
    RUN(2000);
    rdof_t3ms_status(ms[1], &st);
    CHECK(st.calls_done == done0 + 1 && st.last_reason == 0x60, "the alarm taken: done %u, reason 0x%02x", st.calls_done,
          st.last_reason);
#undef RUN
    for (int i = 0; i < N; i++)
        free(ms[i]);
    free(mem);
    free(u);
}

/* Voice LC headers aired on channel 0 (carrier 0, TS1). */
static int comp_headers;
static void comp_out(void *ctx, int64_t k, const rdof_t3sim_out_t *out, int ncar, int at_next,
                     const rdof_t3sim_in_t *in, int nin)
{
    (void)ctx, (void)ncar, (void)at_next, (void)in, (void)nin;
    comp_headers += (k & 1) == 0 && out[0].aired && out[0].dt == RDOF_DT_VOICE_LC_HEADER;
}

/* A composite TSCC through the radio layer (361-4 5.3.2; tier3.md 3.19): one carrier, A's call on TS2, then B's call
 * takes the TSCC's own slot. B's voice is repeated on channel 0, its header first (B sends it right after the grant,
 * while the TSCC may still be repeating the grant), a listener follows it there, the CACH says P_SYS_Parms with
 * Payload Channel Type 1, P_CLEAR ends it and the TSCC comes back and answers again. */
static void test_composite(void)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.composite = 1;
    const rdof_t3unit_io_t io = {quiet_publish, NULL, NULL, NULL, NULL, NULL};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    enum { N = 4 }; /* A tg 10, B tg 11, L tg 11 (listens), E tg 12 */
    rdof_t3ms_t *ms[N];
    uint32_t id[N];
    const uint16_t chans[1] = {1};
    const uint32_t tgs[N] = {10, 11, 11, 12};
    for (int i = 0; i < N; i++) {
        id[i] = 3100400 + (uint32_t)i;
        ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(ms[i], id[i], &tgs[i], 1, chans, 1, 90 + (uint32_t)i);
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_REGISTER, tgs[i], 0, 0, T0 + 300 + 250 * i);
    }
    static rdof_t3sim_t sim;
    rdof_t3sim_init(&sim, u, N, ms, id);
    sim.ext_out = comp_out;
    comp_headers = 0;
    int64_t k = 0;
#define RUN(msec)                                                                                                  \
    for (int64_t end_ = k + (msec) / 30; k < end_; k++)                                                            \
    rdof_t3sim_slot(&sim, k, T0 + k * 30)
    RUN(6000);
    rdof_t3ms_status_t st;
    for (int i = 0; i < N; i++) {
        rdof_t3ms_status(ms[i], &st);
        CHECK(st.registered, "MS %d registered", i);
    }
    rdof_t3ms_do(ms[0], RDOF_T3MS_DO_GROUP, 10, 30000, 0, T0 + k * 30);
    RUN(3000);
    rdof_t3ms_status(ms[0], &st);
    CHECK(st.state == RDOF_T3MS_PAYLOAD && st.ch == 1, "A on TS2 (state %d ch %d)", st.state, st.ch);
    const uint32_t sent0 = rdof_t3unit_rf(u)->tscc_sent;
    rdof_t3ms_do(ms[1], RDOF_T3MS_DO_GROUP, 11, 6000, 0, T0 + k * 30);
    RUN(3000);
    rdof_t3ms_status(ms[1], &st);
    CHECK(st.state == RDOF_T3MS_PAYLOAD && st.ch == 0, "B on the TSCC's slot (state %d ch %d)", st.state, st.ch);
    rdof_t3ms_status(ms[2], &st);
    CHECK(st.state == RDOF_T3MS_PAYLOAD && st.ch == 0, "L follows (state %d ch %d)", st.state, st.ch);
    CHECK(rdof_t3unit_rf(u)->ch[0].open && rdof_t3unit_rf(u)->ch[0].tx_traffic > 20, "channel 0 repeats B's voice (%u)",
          rdof_t3unit_rf(u)->ch[0].tx_traffic);
    CHECK(comp_headers >= 1, "B's voice header repeated on channel 0 (%d)", comp_headers);
    int64_t slc = -1;
    for (int64_t j = k - 8; j <= k && slc < 0; j++)
        if ((j & 3) == 0)
            slc = rdof_t3unit_slc(u, 0, j);
    CHECK(slc >= 0 && ((slc >> 24) & 0xF) == 3 && ((slc >> 9) & 1) == 1, "P_SYS_Parms, composite: %08llx",
          (long long)slc);
    const uint32_t sent1 = rdof_t3unit_rf(u)->tscc_sent;
    RUN(2000);
    CHECK(rdof_t3unit_rf(u)->tscc_sent == sent1, "no TSCC blocks while it carries the call");
    CHECK(sent1 > sent0, "its grant went on the TSCC");
    RUN(10000);
    rdof_t3ms_status(ms[1], &st);
    CHECK(st.calls_done == 1 && st.state == RDOF_T3MS_IDLE && st.ch == 0, "B's call done (%u, state %d)",
          st.calls_done, st.state);
    rdof_t3ms_status(ms[2], &st);
    CHECK(st.clears >= 1 && st.state == RDOF_T3MS_IDLE, "L back on the TSCC");
    CHECK(!rdof_t3unit_rf(u)->ch[0].open && rdof_t3unit_rf(u)->tscc_sent > sent1 + 50, "the TSCC is back (%u)",
          rdof_t3unit_rf(u)->tscc_sent - sent1);
    /* A still holds TS2: E's call takes the TSCC's slot again, through the TSCC that came back */
    rdof_t3ms_do(ms[3], RDOF_T3MS_DO_GROUP, 12, 2000, 0, T0 + k * 30);
    RUN(3000);
    rdof_t3ms_status(ms[3], &st);
    CHECK(st.state == RDOF_T3MS_PAYLOAD && st.ch == 0, "E granted (state %d ch %d)", st.state, st.ch);
    CHECK(sim.out_bad == 0, "no bad outbound blocks (%u)", sim.out_bad);
#undef RUN
    for (int i = 0; i < N; i++)
        free(ms[i]);
    free(mem);
    free(u);
}

/* A full-duplex call through the radio layer: carrier 2 in offset timing, each party's inbound repeated on the
 * other's slot (361-4 6.6.9). */
static void test_duplex(void)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.ncarriers = 2;
    cfg.carriers[1] = (rdof_t3_carrier_t){438625000u, 431025000u, 2, 0, 1};
    cfg.duplex = 1;
    const rdof_t3unit_io_t io = {quiet_publish, NULL, NULL, NULL, NULL, NULL};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    rdof_t3ms_t *ms[2];
    uint32_t id[2] = {3100301, 3100302};
    const uint16_t chans[2] = {1, 2};
    const uint32_t tg[1] = {10};
    for (int i = 0; i < 2; i++) {
        ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(ms[i], id[i], tg, 1, chans, 2, 70 + (uint32_t)i);
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_REGISTER, 10, 0, 0, T0 + 300 + 250 * i);
    }
    static rdof_t3sim_t sim;
    rdof_t3sim_init(&sim, u, 2, ms, id);
    int64_t k = 0;
#define RUN(msec)                                                                                                  \
    for (int64_t end_ = k + (msec) / 30; k < end_; k++)                                                            \
    rdof_t3sim_slot(&sim, k, T0 + k * 30)
    RUN(5000);
    rdof_t3ms_do(ms[0], RDOF_T3MS_DO_DUPLEX, id[1], 3000, 0, T0 + k * 30);
    RUN(3000);
    rdof_t3ms_status_t a, b;
    rdof_t3ms_status(ms[0], &a);
    rdof_t3ms_status(ms[1], &b);
    CHECK(a.state == RDOF_T3MS_PAYLOAD && b.state == RDOF_T3MS_PAYLOAD && a.ch == 2 && b.ch == 3,
          "both on carrier 2: %d/%d %d/%d", a.state, a.ch, b.state, b.ch);
    const rdof_t3rf_t *rf = rdof_t3unit_rf(u);
    CHECK(rf->ch[2].duplex && rf->ch[3].duplex, "offset timing on carrier 2");
    CHECK(rf->ch[2].rx_bursts > 20 && rf->ch[3].rx_bursts > 20, "each party heard on its own channel: %u %u",
          rf->ch[2].rx_bursts, rf->ch[3].rx_bursts);
    CHECK(rf->ch[2].tx_traffic > 20 && rf->ch[3].tx_traffic > 20, "each repeated on the other's slot: %u %u",
          rf->ch[2].tx_traffic, rf->ch[3].tx_traffic);
    RUN(5000);
    rdof_t3ms_status(ms[0], &a);
    rdof_t3ms_status(ms[1], &b);
    CHECK(a.calls_done == 1 && a.state == RDOF_T3MS_IDLE && b.state == RDOF_T3MS_IDLE, "cleared: %u %d %d",
          a.calls_done, a.state, b.state);
    CHECK(!rf->ch[2].open && !rf->ch[3].open && !rf->ch[2].duplex && !rf->ch[3].duplex, "both closed");
    CHECK(sim.out_bad == 0, "no bad outbound blocks (%u)", sim.out_bad);
#undef RUN
    for (int i = 0; i < 2; i++)
        free(ms[i]);
    free(mem);
    free(u);
}

/* Transmit interrupt through the radio layer and the burst path (tier3.md 3.20): A talks on a talkgroup, B
   interrupts by status 125, A is de-keyed by a Reverse Channel burst read back from the air, P_PROTECT(EN_PTT_ONE_MS)
   to B airs on the payload channel, and B's voice header follows. */
static struct {
    uint32_t b, protects, b_headers;
} I;

static void intr_out(void *ctx, int64_t k, const rdof_t3sim_out_t *out, int ncar, int at_next,
                     const rdof_t3sim_in_t *in, int nin)
{
    (void)ctx, (void)k, (void)at_next, (void)in, (void)nin;
    for (int c = 0; c < ncar; c++) {
        const uint8_t *p = out[c].pdu;
        /* 361-2 7.1.1: a voice LC header (BPTC; its RS checksum not checked here), the source in octets 6-8 */
        uint8_t lc[12];
        if (out[c].aired && out[c].dt == RDOF_DT_VOICE_LC_HEADER && rdof_bptc196_decode(out[c].burst, lc) &&
            ((uint32_t)lc[6] << 16 | (uint32_t)lc[7] << 8 | lc[8]) == I.b)
            I.b_headers++;
        if (!out[c].aired || !out[c].pdu_ok)
            continue;
        const uint32_t target = (uint32_t)p[4] << 16 | (uint32_t)p[5] << 8 | p[6];
        /* 361-4 table 7.31: LB PF 101111b, FID 0, 12 reserved bits, Protect_Kind 011b, G/I 0, Target, Source */
        if (out[c].dt == RDOF_DT_CSBK && p[0] == 0xAF && p[1] == 0 && p[2] == 0 && p[3] == 0x06 && target == I.b)
            I.protects++;
    }
}

static void test_interrupt(void)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.intr = 1;
    const rdof_t3unit_io_t io = {quiet_publish, NULL, NULL, NULL, NULL, NULL};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    enum { N = 3 };
    rdof_t3ms_t *ms[N];
    uint32_t id[N];
    const uint16_t chans[1] = {1};
    const uint32_t tg[1] = {10};
    for (int i = 0; i < N; i++) {
        id[i] = 3100300 + (uint32_t)i;
        ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(ms[i], id[i], tg, 1, chans, 1, 70 + (uint32_t)i);
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_REGISTER, tg[0], 0, 0, T0 + 300 + 250 * i);
    }
    static rdof_t3sim_t sim;
    rdof_t3sim_init(&sim, u, N, ms, id);
    I.b = id[1];
    sim.ext_out = intr_out;
    int64_t k = 0;
#define RUN(msec)                                                                                                  \
    for (int64_t end_ = k + (msec) / 30; k < end_; k++)                                                            \
    rdof_t3sim_slot(&sim, k, T0 + k * 30)
    RUN(6000);
    rdof_t3ms_do(ms[0], RDOF_T3MS_DO_GROUP, tg[0], 40000, 0, T0 + k * 30);
    RUN(3000);
    rdof_t3ms_status_t a, b, c;
    rdof_t3ms_status(ms[1], &b);
    rdof_t3ms_status(ms[2], &c);
    CHECK(b.state == RDOF_T3MS_PAYLOAD && c.state == RDOF_T3MS_PAYLOAD && b.ch == 1, "B and C listen: %d %d",
          b.state, c.state);
    const uint32_t rc0 = sim.out_rc;
    rdof_t3ms_do(ms[1], RDOF_T3MS_DO_INTERRUPT, tg[0], 2000, RDOF_T3MS_F_TO_GROUP, T0 + k * 30);
    RUN(5000);
    rdof_t3ms_status(ms[0], &a);
    rdof_t3ms_status(ms[1], &b);
    CHECK(b.calls_done == 1 && b.last_reason == 0x60 && b.state == RDOF_T3MS_PAYLOAD,
          "B's request accepted, back on the call: %u 0x%02x %d", b.calls_done, b.last_reason, b.state);
    CHECK(sim.out_rc > rc0 && rdof_t3unit_rf(u)->ch[0].rc_sent >= 1, "RC to A in the TSCC's slot: %u",
          sim.out_rc - rc0);
    CHECK(a.state == RDOF_T3MS_PAYLOAD && a.clears == 0, "A stays in the call");
    CHECK(I.protects >= 1 && I.protects <= 17, "P_PROTECT(EN_PTT_ONE_MS) to B aired: %u", I.protects);
    CHECK(I.b_headers >= 1, "B's voice header repeated: %u", I.b_headers);
    CHECK(sim.out_bad == 0, "no bad outbound blocks (%u)", sim.out_bad);
#undef RUN
    for (int i = 0; i < N; i++)
        free(ms[i]);
    free(mem);
    free(u);
}

/* The web page's view (rdof_t3unit_web_json) during site A's group call: both MSs, the talker and the one following,
   and the activity, newest first; a small buffer leaves out what doesn't fit and stays a whole document. */
static void test_web(void)
{
    static char j[65536];
    const size_t n = rdof_t3unit_web_json(A.u, j, sizeof j);
    CHECK(n > 0 && n == strlen(j) && !strncmp(j, "{\"now\":", 7) && !strcmp(j + n - 2, "]}"), "the document: %s", j);
    CHECK(strstr(j, "\"regs\":2,") && strstr(j, "\"carriers\":[{\"chan\":1,") && strstr(j, "\"radios_left_out\":0,"),
          "the counts: %.300s", j);
    const char *talker = strstr(j, "{\"id\":3100001,\"tgs\":[9],\"sub\":9,\"how\":\"register\",\"registered\":");
    const char *member = strstr(j, "{\"id\":3100002,\"tgs\":[9],\"sub\":9,\"how\":\"register\",\"registered\":");
    CHECK(talker && strstr(talker, "\"state\":\"talking\",\"carrier\":1,\"slot\":") &&
              strstr(talker, "\"peer\":9,\"group\":true}"),
          "the talker: %.300s", talker ? talker : j);
    CHECK(member && strstr(member, "\"state\":\"group\",\"carrier\":1,\"slot\":"), "the member: %.300s",
          member ? member : j);
    CHECK(talker && member && talker < member, "the most recently heard first");
    const char *act = strstr(j, "\"activity\":[");
    const char *grant = act ? strstr(act, "\"what\":\"grant\",\"id\":3100001,\"to\":9,\"group\":true,") : NULL;
    const char *rq = act ? strstr(act, "\"what\":\"heard\",\"id\":3100001,\"service\":\"group_voice\",\"to\":9,"
                                     "\"answer\":\"sent\"}") : NULL;
    const char *ans = act ? strstr(act, "\"what\":\"answer\",\"id\":3100001,\"pdu\":\"C_ACKD\",\"reason\":98,") : NULL;
    const char *reg = act ? strstr(act, "\"what\":\"register\",\"id\":3100001,\"tg\":9,\"reason\":98}") : NULL;
    const char *heard = act ? strstr(act, "\"what\":\"heard\",\"id\":3100001,\"service\":\"registration\",\"tg\":9,"
                                        "\"answer\":\"sent\"}") : NULL;
    CHECK(grant && rq && ans && reg && heard, "the activity: %s", act ? act : j);
    CHECK(grant < rq && rq < ans && ans < reg && reg < heard, "newest first");
    /* too small for the frame: nothing; for one radio: the other left out, counted, the document whole */
    CHECK(rdof_t3unit_web_json(A.u, j, 64) == 0 && j[0] == 0, "too small: %s", j);
    const size_t m = rdof_t3unit_web_json(A.u, j, 540);
    CHECK(m > 0 && m < 540 && strstr(j, "\"radios_left_out\":1,") && !strcmp(j + m - 2, "]}"), "cut: %s", j);
}

/* ── the BrandMeister login's talkgroups (tier3.md 5.11) ── */

static struct {
    int n;
    uint32_t src[256], dst[256], sid[256];
    int slot[256];
} DM; /* each key-up (a stream's first DMRD) the site sends the master */

static void dm_out(void *ctx, const uint8_t *pkt, size_t len)
{
    rdof_net_burst_t x;
    if (!rdof_parse_dmrd(pkt, len, &x) || DM.n == 256)
        return;
    const uint32_t sid = (uint32_t)x.stream_id[0] << 24 | x.stream_id[1] << 16 | x.stream_id[2] << 8 | x.stream_id[3];
    for (int i = 0; i < DM.n; i++)
        if (DM.sid[i] == sid)
            return;
    DM.src[DM.n] = x.src, DM.dst[DM.n] = x.dst, DM.slot[DM.n] = x.slot, DM.sid[DM.n] = sid, DM.n++;
}

static int DM_UNPLAYED, DM_STATIC, DM_PREEMPT; /* answers to the site's TG 4000 not played; statics; pre-emptions */
static bool BM_PREEMPT; /* bm_site: an emergency with no channel free clears another call */

static void dm_log(void *ctx, const char *text)
{
    if (getenv("RDOF_TEST_VERBOSE"))
        printf("[bm] %s\n", text);
    DM_UNPLAYED += strstr(text, "the master's answer to the site's TG 4000, not played") != NULL;
    DM_STATIC += strstr(text, "at the master: dropping the site's dynamic") != NULL;
    DM_PREEMPT += strstr(text, "pre-empting 3199999 -> 95 on channel") != NULL;
}

static int dm_keyed(uint32_t tg, uint32_t *src) /* key-ups on tg; src: the last one's source */
{
    int n = 0;
    for (int i = 0; i < DM.n; i++)
        if (DM.dst[i] == tg) {
            n++;
            if (src)
                *src = DM.src[i];
        }
    return n;
}

/* a call down from the master on tg, slot: its header, then its terminator */
static void dm_down(rdof_t3unit_t *u, uint32_t sid, uint32_t tg, int slot)
{
    uint8_t burst[RDOF_BURST_BYTES] = {0}, pkt[RDOF_DMRD_LEN];
    rdof_dmrd_packet(0, 3199999, tg, 0, slot, true, 1, 0, sid, burst, 0, 0, pkt);
    rdof_t3unit_bm_dmrd(u, pkt, sizeof pkt);
    rdof_dmrd_packet(1, 3199999, tg, 0, slot, true, 2, 0, sid, burst, 0, 0, pkt);
    rdof_t3unit_bm_dmrd(u, pkt, sizeof pkt);
}

/* a private call down from the master, src to dst on slot: its header, then its terminator */
static void dm_down_private(rdof_t3unit_t *u, uint32_t sid, uint32_t src, uint32_t dst, int slot)
{
    uint8_t burst[RDOF_BURST_BYTES] = {0}, pkt[RDOF_DMRD_LEN];
    rdof_dmrd_packet(0, src, dst, 0, slot, false, 1, 0, sid, burst, 0, 0, pkt);
    rdof_t3unit_bm_dmrd(u, pkt, sizeof pkt);
    rdof_dmrd_packet(1, src, dst, 0, slot, false, 2, 0, sid, burst, 0, 0, pkt);
    rdof_t3unit_bm_dmrd(u, pkt, sizeof pkt);
}

/* A site of two MSs on a login (peer 999013101, owner 9990131), MS 0 registered to tg0, MS 1 to tg1. */
static rdof_t3unit_t *bm_site(void **mem, rdof_t3ms_t *ms[2], rdof_t3sim_t *sim, uint32_t tg0, uint32_t tg1,
                              bool announce, bool wait_statics)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    pol.wide_tg.all = 1;
    cfg.preempt = BM_PREEMPT;
    const rdof_t3unit_io_t io = {.publish = quiet_publish, .log = dm_log, .dmrd = dm_out};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, *mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    rdof_t3unit_bm(u, 999013101, false, true, 6, 900, announce);
    static uint32_t id[2];
    const uint32_t tgs[2] = {tg0, tg1};
    const uint16_t chans[1] = {1};
    for (int i = 0; i < 2; i++) {
        id[i] = 3100500 + (uint32_t)i;
        ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(ms[i], id[i], &tgs[i], 1, chans, 1, 120 + (uint32_t)i);
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_REGISTER, tgs[i], 0, 0, T0 + 300 + 250 * i);
    }
    rdof_t3sim_init(sim, u, 2, ms, id);
    rdof_t3unit_run(u, 0, T0);
    rdof_t3unit_bm_link(u, true);
    if (wait_statics)
        rdof_t3unit_bm_statics_wait(u);
    DM.n = 0;
    return u;
}

static void bm_run(rdof_t3unit_t *u, rdof_t3sim_t *sim, int64_t *k, int ms)
{
    for (int64_t end = *k + ms / 30; *k < end; (*k)++) {
        rdof_t3sim_slot(sim, *k, T0 + *k * 30);
        if (*k % 10 == 0)
            rdof_t3unit_tick(u, T0 + *k * 30);
    }
}

static void bm_close(rdof_t3unit_t *u, void *mem, rdof_t3ms_t *ms[2])
{
    for (int i = 0; i < 2; i++)
        free(ms[i]);
    free(mem);
    free(u);
}

static void test_bm_statics(void)
{
    void *mem;
    rdof_t3ms_t *ms[2];
    static rdof_t3sim_t sim;
    int64_t k = 0;
    uint32_t src = 0;
    /* a login whose statics are being read: no talkgroup keyed meanwhile, even with radios registered to them; the
       answer lists 93: 94 is keyed, 93 never (renew_s 6 s, so a renewal would show) */
    rdof_t3unit_t *u = bm_site(&mem, ms, &sim, 93, 94, true, true);
    bm_run(u, &sim, &k, 4000);
    for (int i = 0; i < 2; i++) {
        rdof_t3ms_status_t st;
        rdof_t3ms_status(ms[i], &st);
        CHECK(st.registered, "BM: MS %d registered", i);
    }
    /* a radio's call on 94 meanwhile isn't sent either: a slot of its own choosing could double a static */
    rdof_t3ms_do(ms[1], RDOF_T3MS_DO_GROUP, 94, 2000, 0, T0 + k * 30);
    bm_run(u, &sim, &k, 4000);
    CHECK(!dm_keyed(93, NULL) && !dm_keyed(94, NULL), "BM: nothing keyed while the statics are read (93 %d, 94 %d)",
          dm_keyed(93, NULL), dm_keyed(94, NULL));
    const char *prof = "{\"staticSubscriptions\":[{\"talkgroup\":\"93\",\"slot\":\"1\"}]}";
    CHECK(rdof_t3unit_bm_statics(u, prof, strlen(prof)) == 1, "BM: one static read");
    bm_run(u, &sim, &k, 10000);
    CHECK(dm_keyed(94, &src) >= 1 && src == 3100501, "BM: 94 keyed from its radio (%d, from %u)", dm_keyed(94, NULL),
          src);
    CHECK(!dm_keyed(93, NULL), "BM: 93, a static, never keyed (%d)", dm_keyed(93, NULL));
    bm_close(u, mem, ms);

    /* a read that fails ends the wait too */
    k = 0;
    u = bm_site(&mem, ms, &sim, 93, 94, true, true);
    bm_run(u, &sim, &k, 3000);
    CHECK(!dm_keyed(93, NULL), "BM: still waiting for the read");
    CHECK(rdof_t3unit_bm_statics(u, NULL, 0) == -1, "BM: a failed read");
    bm_run(u, &sim, &k, 3000);
    CHECK(dm_keyed(93, NULL) && dm_keyed(94, NULL), "BM: keyed once the read failed");
    /* more statics than the site keeps: 64 taken, the rest said */
    static char big[4096];
    int n = snprintf(big, sizeof big, "{\"staticSubscriptions\":[");
    for (int i = 0; i < 70; i++)
        n += snprintf(big + n, sizeof big - (size_t)n, "%s{\"talkgroup\":%d,\"slot\":%d}", i ? "," : "", 1000 + i,
                      1 + i % 2);
    snprintf(big + n, sizeof big - (size_t)n, "]}");
    CHECK(rdof_t3unit_bm_statics(u, big, strlen(big)) == 64, "BM: 64 of 70 statics kept");
    bm_close(u, mem, ms);

    /* no list read (statics_h 0, a Homebrew login): 95, keyed on its slot, comes down on the other (static there at
       the master): it's renewed no more while it's heard; with announce off, key-ups come from the login's owner */
    k = 0;
    u = bm_site(&mem, ms, &sim, 95, 96, false, false);
    bm_run(u, &sim, &k, 4000);
    int s95 = 0;
    for (int i = 0; i < DM.n; i++)
        if (DM.dst[i] == 95)
            s95 = DM.slot[i];
    CHECK(s95 && dm_keyed(95, &src) == 1 && src == 9990131, "BM: 95 keyed once, from the owner (slot %d, from %u)", s95,
          src);
    CHECK(dm_keyed(96, &src) && src == 9990131, "BM: 96 from the owner too (%u)", src);
    for (int i = 0; i < 6; i++) { /* the master's static on the other slot, a call every 2 s */
        dm_down(u, 0x5150000u + (uint32_t)i, 95, 3 - s95);
        bm_run(u, &sim, &k, 2000);
    }
    const int n95 = dm_keyed(95, NULL);
    for (int i = 6; i < 12; i++) {
        dm_down(u, 0x5150000u + (uint32_t)i, 95, 3 - s95);
        bm_run(u, &sim, &k, 2000);
    }
    CHECK(dm_keyed(95, NULL) == n95, "BM: 95, static on slot %d, not renewed while heard (%d key-ups, then %d)",
          3 - s95, n95, dm_keyed(95, NULL));
    CHECK(dm_keyed(96, NULL) >= 2, "BM: 96, a dynamic, renewed (%d)", dm_keyed(96, NULL));
    bm_close(u, mem, ms);

    /* the same while a radio talks on 95 the whole time: its call keeps the site's key-up fresh, and the static on the
       other slot is still found */
    k = 0;
    u = bm_site(&mem, ms, &sim, 95, 96, false, false);
    bm_run(u, &sim, &k, 4000);
    s95 = 0;
    for (int i = 0; i < DM.n; i++)
        if (DM.dst[i] == 95)
            s95 = DM.slot[i];
    DM_STATIC = 0;
    rdof_t3ms_do(ms[0], RDOF_T3MS_DO_GROUP, 95, 20000, 0, T0 + k * 30);
    bm_run(u, &sim, &k, 2000);
    CHECK(DM_STATIC == 0 && dm_keyed(95, &src) == 2 && src == 3100500, "BM: 95's call up (%d key-ups, from %u)",
          dm_keyed(95, NULL), src);
    for (int i = 0; i < 6; i++) {
        dm_down(u, 0x5160000u + (uint32_t)i, 95, 3 - s95);
        bm_run(u, &sim, &k, 2000);
    }
    CHECK(s95 && DM_STATIC == 1, "BM: 95 static on slot %d found during a call up on %d (%d)", 3 - s95, s95,
          DM_STATIC);
    bm_close(u, mem, ms);

    /* a talkgroup static on both slots: calls down on either aren't a stray dynamic (no TG 4000); clusters and
       autoStatic count as statics too, timed subscriptions (only in their window) don't */
    k = 0;
    u = bm_site(&mem, ms, &sim, 97, 98, true, true);
    const char *both = "{\"autoStatic\":\"100\",\"clusters\":[{\"clusterName\":\"c\",\"talkgroup\":98,\"slot\":1}],"
                       "\"staticSubscriptions\":[{\"talkgroup\":97,\"slot\":1},{\"talkgroup\":97,\"slot\":2}],"
                       "\"timedSubscriptions\":[{\"talkgroup\":\"99\",\"slot\":\"2\",\"start\":\"x\"}]}";
    CHECK(rdof_t3unit_bm_statics(u, both, strlen(both)) == 5, "BM: 97 on both slots, 98, 100 on both; not 99");
    bm_run(u, &sim, &k, 4000);
    for (int i = 0; i < 4; i++) {
        dm_down(u, 0x5170000u + (uint32_t)i, 97, 1 + i % 2);
        bm_run(u, &sim, &k, 2000);
    }
    CHECK(!dm_keyed(4000, NULL) && !dm_keyed(97, NULL) && !dm_keyed(98, NULL),
          "BM: no TG 4000 for a static on both slots, 97 and 98 never keyed (4000 %d, 97 %d, 98 %d)",
          dm_keyed(4000, NULL), dm_keyed(97, NULL), dm_keyed(98, NULL));
    /* a radio's call on 97 while 98 comes down on slot 1: up on slot 2, 97's other static */
    rdof_t3ms_do(ms[0], RDOF_T3MS_DO_GROUP, 97, 2000, 0, T0 + k * 30);
    for (int i = 0; i < 12; i++) {
        uint8_t burst[RDOF_BURST_BYTES] = {0}, pkt[RDOF_DMRD_LEN];
        rdof_dmrd_packet(i, 3199999, 98, 0, 1, true, 1, 0, 0x5171000u, burst, 0, 0, pkt);
        rdof_t3unit_bm_dmrd(u, pkt, sizeof pkt);
        bm_run(u, &sim, &k, 300);
    }
    int s97 = 0;
    for (int i = 0; i < DM.n; i++)
        if (DM.dst[i] == 97)
            s97 = DM.slot[i];
    CHECK(s97 == 2, "BM: 97, static on both, up on slot 2 while slot 1 is busy (%d)", s97);
    bm_close(u, mem, ms);
    /* the site's TG 4000 (a dynamic doubling a pinned talkgroup): the master's answer to it isn't played, once; the
       radio's own TG 4000 soon after gets its answer */
    k = 0;
    u = bm_site(&mem, ms, &sim, 97, 98, true, false);
    CHECK(rdof_t3unit_bm_pin(u, 77, 1), "BM: 77 pinned to slot 1");
    bm_run(u, &sim, &k, 4000);
    DM_UNPLAYED = 0;
    dm_down(u, 0x5177000u, 77, 2);
    bm_run(u, &sim, &k, 2000);
    int u4000 = -1;
    for (int i = 0; i < DM.n; i++)
        if (DM.dst[i] == 4000)
            u4000 = i;
    CHECK(u4000 >= 0 && DM.slot[u4000] == 2, "BM: the site's TG 4000 on slot 2");
    const uint32_t un = u4000 >= 0 ? DM.src[u4000] : 0;
    dm_down_private(u, 0x5178000u, 4000, un, 2);
    bm_run(u, &sim, &k, 1000);
    CHECK(DM_UNPLAYED == 1, "BM: the master's answer to the site's TG 4000 not played (%d)", DM_UNPLAYED);
    const int who = un == 3100500 ? 0 : 1;
    rdof_t3ms_do(ms[who], RDOF_T3MS_DO_GROUP, 4000, 1000, 0, T0 + k * 30);
    bm_run(u, &sim, &k, 3000);
    CHECK(dm_keyed(4000, NULL) == 2, "BM: the radio's own TG 4000 up (%d)", dm_keyed(4000, NULL));
    dm_down_private(u, 0x5179000u, 4000, un, 2);
    bm_run(u, &sim, &k, 1000);
    CHECK(DM_UNPLAYED == 1, "BM: the answer to the radio's own TG 4000 played (%d not)", DM_UNPLAYED);
    bm_close(u, mem, ms);
    /* an emergency from the master (its header's LC says so) with the payload channel busy: it clears the call */
    k = 0;
    BM_PREEMPT = true;
    u = bm_site(&mem, ms, &sim, 95, 96, false, false);
    BM_PREEMPT = false;
    bm_run(u, &sim, &k, 4000);
    DM_PREEMPT = 0;
    for (int i = 0; i < 100; i++) {
        uint8_t burst[RDOF_BURST_BYTES] = {0}, lc9[9], pkt[RDOF_DMRD_LEN];
        for (int c = 0; c < 2; c++) {
            const int at = i - 20 * c; /* 95 from the start, the emergency on 96 a second and more later */
            if (at < 0)
                continue;
            const uint32_t tg = c ? 96 : 95, sid = 0x5180000u + (uint32_t)c;
            if (at < 2) {
                rdof_group_lc(3199999, tg, true, c ? 0x80 : 0, lc9);
                rdof_lc_burst(lc9, RDOF_DT_VOICE_LC_HEADER, 1, RDOF_BS_VOICE ^ RDOF_DATA_XOR, burst);
                rdof_dmrd_packet(at, 3199999, tg, 0, 1 + c, true, RDOF_DT_VOICE_LC_HEADER, 0, sid, burst, 0, 0, pkt);
            } else {
                memset(burst, 0, sizeof burst);
                const int n = (at - 2) % 6;
                rdof_dmrd_packet(at, 3199999, tg, 0, 1 + c, true, n ? RDOF_DT_VOICE : RDOF_DT_VOICE_SYNC, n, sid, burst,
                                 0, 0, pkt);
            }
            rdof_t3unit_bm_dmrd(u, pkt, sizeof pkt);
        }
        bm_run(u, &sim, &k, 60);
    }
    CHECK(DM_PREEMPT == 1, "BM: the master's emergency on 96 pre-empts 95's call (%d)", DM_PREEMPT);
    bm_close(u, mem, ms);
    const char *none = "{\"autoStatic\":null,\"staticSubscriptions\":[],\"clusters\":[]}";
    u = bm_site(&mem, ms, &sim, 97, 98, true, false);
    CHECK(rdof_t3unit_bm_statics(u, none, strlen(none)) == 0, "BM: an empty profile");
    CHECK(rdof_t3unit_bm_statics(u, "{\"clusters\":[]}", 15) == -1, "BM: not a profile");
    /* objects that hold arrays and objects of their own, and brackets in strings: every static read, and only an
       object's own talkgroup and slot */
    const char *nest = "{\"staticSubscriptions\":[{\"talkgroup\":91,\"slot\":1,\"tags\":[1,2],\"x\":\"a]}\"},"
                       "{\"by\":{\"talkgroup\":5,\"slot\":2},\"talkgroup\":92,\"slot\":2}],"
                       "\"clusters\":[{\"talkgroup\":93,\"members\":[{\"id\":1}],\"slot\":1}]}";
    CHECK(rdof_t3unit_bm_statics(u, nest, strlen(nest)) == 3, "BM: 3 statics in nested objects");
    bm_close(u, mem, ms);
}

/* ── the phone line in the unit: a stand-in server (200 to every REGISTER) and vocoder (PRODID, RATET and INIT
   answered) ── */

#define PH_SRV 0x0A000001u
#define PH_VOC 0x0A000002u
static struct {
    struct {
        int sock;
        uint8_t d[1500];
        size_t n;
    } q[16];
    int nq;
    char said[4096]; /* the line's and the site's phone lines since ph_clear */
} PH;

static void ph_udp(void *ctx, int sock, uint32_t ip, uint16_t port, const uint8_t *d, size_t len)
{
    if (PH.nq < 16 && len <= sizeof PH.q[0].d)
        PH.q[PH.nq].sock = sock, PH.q[PH.nq].n = len, memcpy(PH.q[PH.nq++].d, d, len);
}

static void ph_log(void *ctx, const char *text)
{
    if (strstr(text, "phone") && strlen(PH.said) + strlen(text) + 2 < sizeof PH.said)
        strcat(strcat(PH.said, text), "\n");
}

static void ph_clear(void) { PH.said[0] = 0; }

/* a vocoder packet of fields f (n bytes) with its parity field */
static void ph_voc_send(rdof_t3unit_t *u, int sock, uint32_t ip, const uint8_t *f, size_t n)
{
    uint8_t b[64] = {0x61, 0, (uint8_t)(n + 2), 0x00};
    memcpy(b + 4, f, n);
    b[4 + n] = 0x2F;
    uint8_t x = 0;
    for (size_t i = 1; i < 5 + n; i++)
        x ^= b[i];
    b[5 + n] = x;
    rdof_t3unit_phone_rx(u, sock, ip, 2460, b, n + 6);
}

/* the datagrams the line sent, answered */
static void ph_answer(rdof_t3unit_t *u)
{
    for (int i = 0; i < PH.nq; i++) {
        const uint8_t *d = PH.q[i].d;
        const size_t n = PH.q[i].n;
        if (PH.q[i].sock == RDOF_T3PHONE_SOCK_SIP && n > 9 && !memcmp(d, "REGISTER ", 9)) {
            char req[1501], resp[2048] = "SIP/2.0 200 OK\r\n";
            memcpy(req, d, n), req[n] = 0;
            for (char *l = strstr(req, "\r\n") + 2, *e; l && (e = strstr(l, "\r\n")) && e != l; l = e + 2) {
                *e = 0;
                if (!strncasecmp(l, "via:", 4) || !strncasecmp(l, "from:", 5) || !strncasecmp(l, "call-id:", 8) ||
                    !strncasecmp(l, "cseq:", 5))
                    strcat(strcat(resp, l), "\r\n");
                else if (!strncasecmp(l, "to:", 3))
                    strcat(strcat(resp, l), ";tag=srv\r\n");
            }
            strcat(resp, "Expires: 300\r\nContent-Length: 0\r\n\r\n");
            rdof_t3unit_phone_rx(u, RDOF_T3PHONE_SOCK_SIP, PH_SRV, 5060, (const uint8_t *)resp, strlen(resp));
        } else if (PH.q[i].sock == RDOF_T3PHONE_SOCK_VOCODER(0) && n > 5 && d[3] == 0x00) {
            static const uint8_t prodid[] = {0x30, 'A', 'M', 'B', 'E', '3', '0', '0', '0', 'R', 0};
            static const uint8_t set[] = {0x09, 0x00, 0x0B, 0x00};
            if (d[4] == 0x30)
                ph_voc_send(u, PH.q[i].sock, PH_VOC, prodid, sizeof prodid);
            else if (d[4] == 0x09)
                ph_voc_send(u, PH.q[i].sock, PH_VOC, set, sizeof set);
        }
    }
    PH.nq = 0;
}

static void ph_run(rdof_t3unit_t *u, rdof_t3sim_t *sim, int64_t *k, int ms)
{
    for (int64_t end = *k + ms / 30; *k < end; (*k)++) {
        rdof_t3sim_slot(sim, *k, T0 + *k * 30);
        if (*k % 10 == 0)
            rdof_t3unit_tick(u, T0 + *k * 30);
        ph_answer(u);
    }
}

static void test_phone_line(void)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.phone = 1;
    const rdof_t3unit_io_t io = {.publish = quiet_publish, .log = ph_log, .udp = ph_udp};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "phone: init: %s", err);
    static rdof_t3sim_t sim;
    rdof_t3ms_t *ms[1];
    static uint32_t id[1] = {3100600};
    const uint32_t tg = TG;
    const uint16_t chans[1] = {1};
    ms[0] = malloc(rdof_t3ms_size());
    rdof_t3ms_init(ms[0], id[0], &tg, 1, chans, 1, 140);
    rdof_t3ms_do(ms[0], RDOF_T3MS_DO_REGISTER, tg, 0, 0, T0 + 300);
    rdof_t3sim_init(&sim, u, 1, ms, id);
    rdof_t3unit_run(u, 0, T0);
    rdof_t3phone_cfg_t pc = {.on = true, .calls = 1, .port = 5060, .sip_port = 5060, .rtp_port = 40000,
                             .vocoder_port = 2460, .register_s = 300, .server_ip = PH_SRV, .vocoder_ip = PH_VOC,
                             .local_ip = 0x0A000003};
    strcpy(pc.server, "sip.example.com"), strcpy(pc.user, "site1"), strcpy(pc.vocoder, "vocoder.example.com");
    CHECK(rdof_t3unit_phone(u, &pc), "phone: the line starts");
    int64_t k = 0;
    ph_run(u, &sim, &k, 4000);
    CHECK(strstr(PH.said, "the line is up"), "phone: the line up (registered, the vocoder answering):\n%s", PH.said);

    /* a vocoder answer with a status (an error) from another host: dropped; the vocoder's own takes the line down */
    static const uint8_t bad[] = {0x09, 0x05};
    ph_clear();
    ph_voc_send(u, RDOF_T3PHONE_SOCK_VOCODER(0), 0x0A000009, bad, sizeof bad);
    ph_run(u, &sim, &k, 300);
    CHECK(!strstr(PH.said, "the line is down"), "phone: another host's vocoder packet taken:\n%s", PH.said);
    ph_voc_send(u, RDOF_T3PHONE_SOCK_VOCODER(0), PH_VOC, bad, sizeof bad);
    ph_run(u, &sim, &k, 300);
    CHECK(strstr(PH.said, "the line is down"), "phone: the vocoder's own error answer ignored:\n%s", PH.said);
    ph_run(u, &sim, &k, 4000);
    CHECK(strstr(PH.said, "the line is up"), "phone: the line up again:\n%s", PH.said);

    /* started again (a new address) or stopped: down at the site at once, so a dial is refused up front */
    ph_clear();
    CHECK(rdof_t3unit_phone(u, &pc), "phone: the line starts again");
    rdof_t3unit_tick(u, T0 + k * 30); /* the site's news logged */
    CHECK(strstr(PH.said, "the line is down"), "phone: the restarted line still up at the site:\n%s", PH.said);
    ph_run(u, &sim, &k, 4000);
    CHECK(strstr(PH.said, "the line is up"), "phone: the restarted line up:\n%s", PH.said);
    ph_clear();
    rdof_t3unit_phone_stop(u);
    rdof_t3unit_tick(u, T0 + k * 30); /* the site's news logged */
    CHECK(strstr(PH.said, "the line is down"), "phone: the stopped line still up at the site:\n%s", PH.said);
    free(ms[0]);
    free(mem);
    free(u);
}

/* The voice CW ID (tier3.md 3.25), read off the outbound: each carrier's voice LC and its AMBE frames, a tone frame
 * the key down, back to text. */
static struct {
    char text[64];       /* the last ID's Morse as heard */
    int ids, terms, on, off, grants;
    uint32_t src, dst;
    int64_t last_k, gap_max; /* the longest time without an ID's end, slots */
    char el[8];
    bool in_id;
    int slot;
} V[2];

static void vid_char(int c)
{
    static const char *const M[] = {".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..", ".---", "-.-",
        ".-..", "--", "-.", "---", ".--.", "--.-", ".-.", "...", "-", "..-", "...-", ".--", "-..-", "-.--", "--..",
        "-----", ".----", "..---", "...--", "....-", ".....", "-....", "--...", "---..", "----.", "-..-."};
    if (!V[c].el[0])
        return;
    char ch = '?';
    for (int i = 0; i < 37; i++)
        if (!strcmp(M[i], V[c].el))
            ch = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/"[i];
    const size_t n = strlen(V[c].text);
    if (n + 1 < sizeof V[c].text)
        V[c].text[n] = ch, V[c].text[n + 1] = 0;
    V[c].el[0] = 0;
}

static void vid_out(void *ctx, int64_t k, const rdof_t3sim_out_t *out, int ncar, int at_next,
                    const rdof_t3sim_in_t *in, int nin)
{
    for (int c = 0; c < ncar && c < 2; c++) {
        const rdof_t3sim_out_t *o = &out[c];
        const uint8_t op = o->pdu[0] & 0x3F;
        const uint32_t tgt = (uint32_t)o->pdu[4] << 16 | (uint32_t)o->pdu[5] << 8 | o->pdu[6];
        if (c == 0 && o->pdu_ok && o->dt == RDOF_DT_CSBK && op >= 48 && op <= 55 && tgt == 9999999)
            V[0].grants++;
        rdof_full_lc_t lc;
        if ((o->dt == RDOF_DT_VOICE_LC_HEADER || o->dt == RDOF_DT_TERMINATOR_WITH_LC) &&
            rdof_decode_voice_lc(o->burst, o->dt, &lc) && lc.dst_id == 9999999) {
            if (o->dt == RDOF_DT_VOICE_LC_HEADER) {
                V[c].in_id = true, V[c].slot = (int)(k & 1), V[c].text[0] = V[c].el[0] = 0, V[c].on = V[c].off = 0;
                V[c].src = (uint32_t)lc.src_id, V[c].dst = (uint32_t)lc.dst_id;
            } else if (V[c].in_id) {
                vid_char(c);
                V[c].in_id = false, V[c].ids++, V[c].terms++;
                if (V[c].ids > 1 && k - V[c].last_k > V[c].gap_max)
                    V[c].gap_max = k - V[c].last_k;
                V[c].last_k = k;
            }
            continue;
        }
        uint8_t f[3][9], p[49];
        if (!V[c].in_id || o->dt >= 0 || (k & 1) != V[c].slot)
            continue;
        rdof_ambe_frames(o->burst, f);
        CHECK(!memcmp(f[0], f[1], 9) && !memcmp(f[1], f[2], 9), "one frame three times");
        CHECK(rdof_ambe_decode_frame(f[0], p) == 0, "its FEC");
        static const uint8_t tone[9] = {0x9b, 0xcc, 0x8c, 0x86, 0xdd, 0x26, 0xcc, 0x4c, 0x0c};
        static const uint8_t silence[9] = {0xb9, 0xe8, 0x81, 0x52, 0x61, 0x73, 0x00, 0x2a, 0x6b};
        const bool down = !memcmp(f[0], tone, 9);
        CHECK(down || !memcmp(f[0], silence, 9), "the tone or silence");
        if (down) {
            if (V[c].off >= 3)
                vid_char(c);
            V[c].on++, V[c].off = 0;
        } else {
            if (V[c].on)
                strcat(V[c].el, V[c].on >= 3 ? "-" : ".");
            V[c].on = 0, V[c].off++;
        }
    }
}

static void test_voice_id(void)
{
    rdof_t3_cfg_t cfg;
    rdof_t3_policy_t pol;
    rdof_t3cfg_default(&cfg, &pol);
    cfg.ncarriers = 2;
    cfg.carriers[1] = (rdof_t3_carrier_t){438625000u, 431025000u, 2, 0, 1};
    cfg.cwid_dmr = 1;
    snprintf(cfg.voice_id, sizeof cfg.voice_id, "Q4ABC/R");
    cfg.voice_id_src = 312345;
    cfg.voice_id_early_s = 200; /* the call timer (180 s) and a little: no call holds an ID past cwid_every_s */
    const rdof_t3unit_io_t io = {quiet_publish, NULL, NULL, NULL, NULL, NULL};
    rdof_t3unit_t *u = calloc(1, rdof_t3unit_size());
    void *mem = aligned_alloc(8, (rdof_t3_site_size() + 7) / 8 * 8);
    char err[120] = "";
    CHECK(rdof_t3unit_init(u, mem, &cfg, &pol, &io, NULL, NULL, -1, NULL, err, sizeof err), "init: %s", err);
    enum { N = 4 }; /* four talkgroups' calls: more than the three payload channels take */
    rdof_t3ms_t *ms[N];
    uint32_t id[N];
    const uint16_t chans[2] = {1, 2};
    const uint32_t tgs[N] = {10, 11, 12, 13};
    for (int i = 0; i < N; i++) {
        id[i] = 3100500 + (uint32_t)i;
        ms[i] = malloc(rdof_t3ms_size());
        rdof_t3ms_init(ms[i], id[i], &tgs[i], 1, chans, 2, 190 + (uint32_t)i);
        rdof_t3ms_do(ms[i], RDOF_T3MS_DO_REGISTER, tgs[i], 0, 0, T0 + 300 + 250 * i);
    }
    static rdof_t3sim_t sim;
    rdof_t3sim_init(&sim, u, N, ms, id);
    sim.ext_out = vid_out;
    memset(V, 0, sizeof V);
    int64_t k = 0;
#define RUN(msec)                                                                                                  \
    for (int64_t end_ = k + (msec) / 30; k < end_; k++)                                                            \
    rdof_t3sim_slot(&sim, k, T0 + k * 30)
    const uint32_t tscc0 = rdof_t3unit_rf(u)->tscc_sent;
    int busy = 0; /* slots not quiet, with no calls: the ID's (a pause for a job or a CW ID would cut it) */
    for (int i = 0; i < 20000 / 30; i++) {
        RUN(30);
        busy += !rdof_t3unit_quiet(u);
    }
    CHECK(V[0].ids == 1 && !strcmp(V[0].text, "Q4ABC/R"), "the TSCC's carrier: %d, %s", V[0].ids, V[0].text);
    CHECK(busy >= 100, "not quiet while the ID is on (%d slots)", busy);
    CHECK(V[0].src == 312345 && V[0].dst == 9999999, "from %u to %u", V[0].src, V[0].dst);
    CHECK(V[1].ids == 0, "carrier 2 has sent nothing: no ID");
    CHECK(rdof_t3unit_rf(u)->tscc_sent - tscc0 >= 20000 / 60 - 2, "the TSCC never stopped (%u)",
          rdof_t3unit_rf(u)->tscc_sent - tscc0);
    rdof_t3ms_status_t st;
    for (int i = 0; i < N; i++) {
        rdof_t3ms_status(ms[i], &st);
        CHECK(st.registered && st.state == RDOF_T3MS_IDLE && st.ch == 0, "MS %d stays on the TSCC", i);
    }
    /* an hour of long calls over one another, 170 s each: every carrier within 10 minutes */
    for (int m = 0; m < 24; m++) {
        for (int i = 0; i < N; i++)
            rdof_t3ms_do(ms[i], RDOF_T3MS_DO_GROUP, tgs[i], 140000, 0, T0 + k * 30 + 700 * i);
        RUN(150000);
    }
    for (int c = 0; c < 2; c++) {
        CHECK(V[c].ids >= 6 && !strcmp(V[c].text, "Q4ABC/R"), "carrier %d: %d IDs, %s", c + 1, V[c].ids, V[c].text);
        CHECK(V[c].gap_max * 30 <= 600000 && (k - V[c].last_k) * 30 <= 600000, "carrier %d: %lld s at most", c + 1,
              (long long)V[c].gap_max * 30 / 1000);
    }
    uint32_t done = 0;
    for (int i = 0; i < N; i++) {
        rdof_t3ms_status(ms[i], &st);
        done += st.calls_done;
    }
    CHECK(done > 60, "the calls went on (%u)", done);
    CHECK(V[0].grants == 0, "no grant for an ID");
    /* quiet: the TSCC's carrier goes on, carrier 2 sends its last and stays down */
    RUN(700000);
    const int a = V[0].ids, b = V[1].ids;
    RUN(1300000);
    CHECK(V[0].ids >= a + 2 && V[1].ids == b, "quiet: %d and %d more", V[0].ids - a, V[1].ids - b);
    CHECK(sim.out_bad == 0, "no bad outbound blocks (%u)", sim.out_bad);
#undef RUN
    for (int i = 0; i < N; i++)
        free(ms[i]);
    free(mem);
    free(u);
}


int main(void)
{
    test_phone_line();
    test_bm_statics();
    test_sim_embedded();
    test_layouts();
    test_sim_layouts();
    test_memory();
    test_carriers4();
    test_duplex();
    test_composite();
    test_voice_id();
    test_interrupt();
    site_ip_upload = 1; /* the data to IPI below uploads the IP address first (6.6.3.2.4 b 2) */
    site_open(&A, 0, "site-a", 3, 3100001, T0);
    site_ip_upload = 0;
    site_open(&Bs, 1, "site-b", 4, 3100101, T0);
    run(6000);

    /* registration: each MS registered, its record retained under its site */
    for (int i = 0; i < 2; i++) {
        CHECK(ms_status(&A, i).registered && ms_status(&Bs, i).registered, "MS %d registered", i);
    }
    const msg_t *r = retained("DMR/node/site-a/ms/3100001");
    CHECK(r && strstr((char *)r->data, "\"sub\":9"), "site A's record: %s", r ? (char *)r->data : "none");
    CHECK(retained("DMR/node/site-b/ms/3100102") != NULL, "site B's record");
    CHECK(retained("DMR/node/site-a/status") != NULL, "status published");
    bool tg_sub = false;
    for (int k = 0; k < B.nfilt[1]; k++)
        tg_sub |= !strcmp(B.filt[1][k], "DMR/tg/9/+");
    CHECK(tg_sub, "site B subscribes the talkgroup its MSs registered with");

    /* a wide group call at A, carried to B: B's MSs follow it */
    rdof_t3ms_do(A.ms[0], RDOF_T3MS_DO_GROUP, TG, 2500, 0, T0 + K * 30);
    run(2000);
    rdof_t3ms_status_t b0 = ms_status(&Bs, 0), a1 = ms_status(&A, 1);
    CHECK(a1.state == RDOF_T3MS_PAYLOAD && a1.heard_src == 3100001, "A's other MS follows (%d, %u)", a1.state,
          (unsigned)a1.heard_src);
    CHECK(b0.state == RDOF_T3MS_PAYLOAD && b0.heard_src == 3100001 && b0.heard_dst == TG,
          "B's MS follows the call from A (state %d, heard %u -> %u)", b0.state, (unsigned)b0.heard_src,
          (unsigned)b0.heard_dst);
    test_web();
    CHECK(rdof_t3unit_counts(Bs.u)->net_in > 0 && rdof_t3unit_rf(Bs.u)->ch[1].net_bursts > 0, "B's payload channel carried the network's bursts (%u, %u)",
          rdof_t3unit_counts(Bs.u)->net_in, rdof_t3unit_rf(Bs.u)->ch[1].net_bursts);
    run(8000);
    CHECK(ms_status(&A, 0).calls_done == 1, "the call ended");
    CHECK(ms_status(&Bs, 0).state == RDOF_T3MS_IDLE, "B's MS back on the TSCC (%d)", ms_status(&Bs, 0).state);
    CHECK(lh_find(&Bs, 0, true, 3100001) >= 0 && lh_find(&Bs, 0, false, 3100001) >= 0, "B's last heard: A's call");


    /* an individual call from A's MS to B's, through the setup */
    const int routed = B.pc_routed;
    rdof_t3ms_do(A.ms[1], RDOF_T3MS_DO_PRIVATE, 3100101, 2000, 0, T0 + K * 30);
    run(4000);
    CHECK(B.pc_routed > routed, "the setup went through the router");
    CHECK(rdof_t3unit_counts(A.u)->setups_out > 0 && rdof_t3unit_counts(Bs.u)->setups_in > 0 && rdof_t3unit_counts(Bs.u)->setups_out > 0 && rdof_t3unit_counts(A.u)->setups_in > 0,
          "setups: A out %u, B in %u, B out %u, A in %u", rdof_t3unit_counts(A.u)->setups_out, rdof_t3unit_counts(Bs.u)->setups_in, rdof_t3unit_counts(Bs.u)->setups_out,
          rdof_t3unit_counts(A.u)->setups_in);
    rdof_t3ms_status_t called = ms_status(&Bs, 0);
    CHECK(called.ahoys >= 1, "B's MS was asked (ahoys %u)", called.ahoys);
    CHECK(ms_status(&A, 1).grants >= 1, "A's caller granted (%u)", ms_status(&A, 1).grants);
    run(10000);
    CHECK(ms_status(&A, 1).calls_done == 1, "the individual call done (failed %u)", ms_status(&A, 1).calls_failed);

    /* short data across the network (tier3.md 5.9): A's MS sends UDT short data and a status to B's, each over the
       air on both sites (upload, download as rate 1/2 bursts) and mqtt-net's sdata; the caller gets B's MS's
       C_ACKU mirrored */
    static const uint8_t text[] = "Short data from site A to site B";
    CHECK(rdof_t3ms_sdm(A.ms[1], 3100101, 0, 4, text, sizeof text - 1, T0 + K * 30), "short data queued");
    run(6000);
    rdof_t3ms_status_t sd = ms_status(&A, 1);
    CHECK(sd.calls_done == 2 && sd.last_reason == 0x44, "short data delivered (done %u, failed %u, reason 0x%02x)",
          sd.calls_done, sd.calls_failed, sd.last_reason);
    rdof_t3ms_do(A.ms[1], RDOF_T3MS_DO_STATUS, 3100101, 42, 0, T0 + K * 30);
    run(5000);
    sd = ms_status(&A, 1);
    CHECK(sd.calls_done == 3 && sd.last_reason == 0x44, "status delivered (done %u, failed %u, reason 0x%02x)",
          sd.calls_done, sd.calls_failed, sd.last_reason);

    /* packet data (tier3.md 3.16) over the burst path: A's MS to A's other MS (confirmed: the called MS's ACK
       comes back through the site's repeat), then to the site itself, whose IP gateway takes the datagram and
       answers the confirmed message with an ACK the site sends down on the data channel */
    static const uint8_t pd[] = "Packet data from one MS to another, 52 octets long..";
    CHECK(rdof_t3ms_data(A.ms[1], 3100001, RDOF_T3MS_F_CONFIRMED, pd, sizeof pd - 1, T0 + K * 30), "data queued");
    run(6000);
    uint8_t got[160];
    uint32_t from = 0;
    int n = rdof_t3ms_data_inbox(A.ms[0], got, sizeof got, &from);
    CHECK(n == (int)sizeof pd - 1 && from == 3100002 && !memcmp(got, pd, sizeof pd - 1), "MS to MS data (%d from %u)",
          n, (unsigned)from);
    sd = ms_status(&A, 1);
    CHECK(sd.calls_done == 4 && sd.state == RDOF_T3MS_IDLE, "confirmed data acknowledged (done %u, failed %u)",
          sd.calls_done, sd.calls_failed);
    run(4000);

    rdof_ipgw_config_t gc;
    rdof_ipgw_config_default(&gc);
    gc.on = true;
    gc.nat = true;
    GW.g = calloc(1, sizeof *GW.g);
    rdof_ipgw_init(GW.g, &gc);
    GW.g->send_dmr = gw_send_dmr;
    GW.g->open = gw_open;
    GW.g->send_udp = gw_send_udp;
    GW.g->ctx = &A;
    GW.g->sync48 = 0xDFF57D75DF5DULL; /* BS data */
    GW.site = &A;
    uint8_t dg[64], hello[] = "datagram up";
    const size_t dlen = rdof_ipgw_udp_datagram(rdof_ipgw_radio_ip(&gc.radio_net, 3100001), 4000, 0x09090909, 53, 1,
                                               hello, sizeof hello - 1, dg, sizeof dg);
    CHECK(dlen == 28 + sizeof hello - 1, "datagram built");
    const uint32_t done0 = ms_status(&A, 0).calls_done;
    CHECK(rdof_t3ms_data(A.ms[0], 0xFFFECA, RDOF_T3MS_F_CONFIRMED, dg, dlen, T0 + K * 30), "data to the site queued");
    run(6000);
    CHECK(GW.g->n.rx_messages == 1 && GW.udp == 1 && GW.g->n.acks == 1 && GW.sent == 1,
          "the IP gateway took it (bursts %d, messages %u, bad %u, udp %d, acks %u)", GW.bursts,
          GW.g->n.rx_messages, GW.g->n.rx_bad, GW.udp, GW.g->n.acks);
    rdof_t3ms_status_t pd0 = ms_status(&A, 0);
    CHECK(pd0.calls_done == done0 + 1 && pd0.state == RDOF_T3MS_IDLE,
          "the site's ACK reached the MS (done %u, failed %u)", pd0.calls_done, pd0.calls_failed);
    run(4000);
    /* the same to IPI (6.6.3.2.4: the destination is the datagram's), at rate 3/4 as radios send confirmed data */
    const uint32_t ipi0 = GW.g->n.rx_messages;
    gw_fail_next = 1; /* its first ACK lost, as on air: the MS sends it again in the channel's hold and is answered */
    CHECK(rdof_t3ms_data(A.ms[0], 0xFFFEC3, RDOF_T3MS_F_CONFIRMED | RDOF_T3MS_F_RATE34, dg, dlen, T0 + K * 30),
          "data to IPI queued");
    run(6000);
    CHECK(GW.g->n.rx_messages == ipi0 + 1, "the IP gateway took the data to IPI (bursts %d, messages %u, bad %u)",
          GW.bursts, GW.g->n.rx_messages, GW.g->n.rx_bad);
    CHECK(GW.g->n.rx_headers == GW.g->n.rx_messages + GW.g->n.rx_dup && GW.g->n.rx_dup == 1 && GW.g->n.rx_blocks > 0 &&
              !GW.g->n.rx_header_crc,
          "the gateway's header and block counts, the retry one (headers %u, dup %u, blocks %u)", GW.g->n.rx_headers,
          GW.g->n.rx_dup, GW.g->n.rx_blocks);
    pd0 = ms_status(&A, 0);
    CHECK(GW.g->n.acks == 3 && GW.g->n.no_tx == 1 && pd0.calls_done == done0 + 2 && pd0.calls_failed == 0 &&
              pd0.state == RDOF_T3MS_IDLE,
          "the retry's ACK reached the MS (acks %u, no_tx %u, done %u, failed %u)", GW.g->n.acks, GW.g->n.no_tx,
          pd0.calls_done, pd0.calls_failed);
    run(4000);
    GW.site = NULL;
    free(GW.g);
    GW.g = NULL;

    /* packet data across the sites (tier3.md 5.10): A's MS to B's, confirmed. A asks B through the setup (flag
       data), B checks its MS and accepts, A grants its caller and answers the message on its air, then publishes it
       whole as a data_pdu; B grants its MS and sends it confirmed, and reports data_result */
    B.npc = 0;
    static const uint8_t across[] = "Packet data to an MS at the other site";
    const uint32_t a_out = rdof_t3unit_counts(A.u)->data_out, b_in = rdof_t3unit_counts(Bs.u)->data_in;
    CHECK(rdof_t3ms_data(A.ms[1], 3100101, RDOF_T3MS_F_CONFIRMED, across, sizeof across - 1, T0 + K * 30), "queued");
    run(10000);
    n = rdof_t3ms_data_inbox(Bs.ms[0], got, sizeof got, &from);
    CHECK(n == (int)sizeof across - 1 && from == 3100002 && !memcmp(got, across, sizeof across - 1),
          "B's MS got A's MS's data (%d from %u)", n, (unsigned)from);
    sd = ms_status(&A, 1);
    CHECK(sd.calls_done == 5 && sd.state == RDOF_T3MS_IDLE, "the caller's message acknowledged at A (done %u, failed %u)",
          sd.calls_done, sd.calls_failed);
    CHECK(rdof_t3unit_counts(A.u)->data_out == a_out + 1 && rdof_t3unit_counts(Bs.u)->data_in == b_in + 1,
          "one message over the network (A out %u, B in %u)", rdof_t3unit_counts(A.u)->data_out,
          rdof_t3unit_counts(Bs.u)->data_in);
    /* the setup request, byte for byte but its stream (mqtt-net.md 9.4): from 3100002 (2F4D62) to 3100101
       (2F4DC5), A's path 0, flags data (04) */
    static const uint8_t setup_req[] = {0x03, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0x62, 0x4D, 0x2F, 0xC5, 0x4D, 0x2F,
                                        0x0C, 0x08, 0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
    /* the data_pdu (mqtt-net.md 4.2, 4.4): part 0, rate 1/2, one header: confirmed (DPF 3, A set), SAP 4, pad 8 (38
       octets and the CRC-32 in a confirmed rate 1/2 block's 10s: 5 blocks), dst, src, F 1 and 5 blocks, N(S) and
       FSN as the MS sent them; the data with no serial numbers, CRCs or pad */
    uint8_t pdu_msg[14 + 5 + 10 + sizeof across - 1] = {0x03, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0x62, 0x4D, 0x2F,
                                                        0xC5, 0x4D, 0x2F, 0x07, 3 + 10 + sizeof across - 1, 0x00,
                                                        0x00, 0x01, 0x43, 0x48, 0x2F, 0x4D, 0xC5, 0x2F, 0x4D,
                                                        0x62, 0x85, 0x00};
    memcpy(pdu_msg + 29, across, sizeof across - 1);
    const msg_t *req = NULL, *pdm = NULL;
    for (int i = 0; i < B.npc; i++) {
        if (B.pc[i].len == sizeof setup_req && B.pc[i].data[14] == 0x0C && B.pc[i].data[16] == 1)
            req = &B.pc[i];
        if (B.pc[i].len > 14 && B.pc[i].data[14] == 0x07)
            pdm = &B.pc[i];
    }
    CHECK(req && !strcmp(req->topic, "DMR/pc/3100101/site-a") && !memcmp(req->data, setup_req, 4) &&
              !memcmp(req->data + 8, setup_req + 8, sizeof setup_req - 8),
          "the setup request's bytes (%s)", req ? req->topic : "none");
    if (pdm) {
        /* N(S) and FSN are the MS's (octet 9): take them from the message, the rest is fixed */
        pdu_msg[14 + 5 + 9] = pdm->len > 28 ? pdm->data[28] : 0;
    }
    CHECK(pdm && !strcmp(pdm->topic, "DMR/pc/3100101/site-a") && pdm->len == sizeof pdu_msg &&
              !memcmp(pdm->data, pdu_msg, 4) && !memcmp(pdm->data + 8, pdu_msg + 8, sizeof pdu_msg - 8),
          "the data_pdu message's bytes (%s, %zu)", pdm ? pdm->topic : "none", pdm ? pdm->len : 0);
    if (pdm && getenv("RDOF_TEST_VERBOSE")) {
        for (size_t i = 0; i < pdm->len; i++)
            printf("%02X%s", pdm->data[i], i + 1 < pdm->len ? " " : "\n");
    }

    /* the site's IP gateway answers an MS at the other site (tier3.md 3.16): its packet goes over the network as a
       data_pdu, unconfirmed, and B sends it on after checking its MS */
    rdof_ipgw_dmr_t reply;
    static const uint8_t back[] = "reply";
    CHECK(rdof_ipgw_build_dmr(9999, 3100101, 4, back, sizeof back - 1, 1, 0xDFF57D75DF5DULL, &reply), "reply built");
    const int npc = B.npc;
    CHECK(rdof_t3unit_data_tx(A.u, 9999, 3100101, false, false, reply.nbursts, reply.control, &reply.bursts[0][0]),
          "the gateway's packet taken for the network");
    run(6000);
    n = rdof_t3ms_data_inbox(Bs.ms[0], got, sizeof got, &from);
    CHECK(n == (int)sizeof back - 1 && from == 9999 && !memcmp(got, back, sizeof back - 1),
          "B's MS got the gateway's reply (%d from %u)", n, (unsigned)from);
    /* its bytes: from 9999 (00270F), unconfirmed (DPF 2), SAP 4, pad 3 (5 octets and the CRC-32 in 12), one block,
       FSN 8 (the gateway's: its last fragment) */
    static const uint8_t reply_msg[] = {0x03, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0x0F, 0x27, 0x00, 0xC5, 0x4D, 0x2F,
                                        0x07, 3 + 10 + 5, 0x00, 0x00, 0x01, 0x02, 0x43, 0x2F, 0x4D, 0xC5, 0x00,
                                        0x27, 0x0F, 0x81, 0x08, 'r', 'e', 'p', 'l', 'y'};
    const msg_t *rm = B.npc > npc ? &B.pc[B.npc - 1] : NULL;
    CHECK(rm && rm->len == sizeof reply_msg && !memcmp(rm->data, reply_msg, 4) &&
              !memcmp(rm->data + 8, reply_msg + 8, sizeof reply_msg - 8),
          "the reply's bytes (%zu)", rm ? rm->len : 0);
    if (rm && getenv("RDOF_TEST_VERBOSE")) {
        for (size_t i = 0; i < rm->len; i++)
            printf("%02X%s", rm->data[i], i + 1 < rm->len ? " " : "\n");
    }
    for (int i = 0; i < B.npc; i++)
        free(B.pc[i].data);
    B.npc = -1;
    run(4000);

    /* provisioning: cfg/net's hang time reaches both sites */
    const char *net = "{\"rev\":2,\"at\":\"2026-11-06T10:00:00Z\",\"timers\":{\"hang_s\":5}}";
    broker_publish(2, "DMR/cfg/net", net, strlen(net), true);
    broker_deliver();
    CHECK(rdof_t3unit_cfg(A.u)->hang_ms == 5000 && rdof_t3unit_cfg(Bs.u)->hang_ms == 5000, "hang from cfg/net: %u %u", rdof_t3unit_cfg(A.u)->hang_ms,
          rdof_t3unit_cfg(Bs.u)->hang_ms);

    /* cfg/tg: talkgroup 9 hangs 8 s (the network's 5 s for the rest); a call's channel held about talk + 8 s */
    const char *tgdoc = "{\"rev\":1,\"at\":\"2026-11-06T10:00:00Z\",\"name\":\"Ops\",\"hang_s\":8,\"priority\":2}";
    broker_publish(2, "DMR/cfg/tg/9", tgdoc, strlen(tgdoc), true);
    broker_deliver();
    const uint32_t *tgids = NULL;
    CHECK(rdof_t3unit_tg_policies(A.u, &tgids) == 1 && tgids[0] == TG && rdof_t3unit_tg_policies(Bs.u, NULL) == 1, "cfg/tg applied: %d %d", rdof_t3unit_tg_policies(A.u, NULL), rdof_t3unit_tg_policies(Bs.u, NULL));
    int held = hang_ms(1500);
    CHECK(held > 9000 && held < 11000, "tg 9's channel held %d ms (1.5 s talk, 8 s hang)", held);
    broker_publish(2, "DMR/cfg/tg/9", "", 0, true); /* deleted: the network's again */
    broker_deliver();
    CHECK(rdof_t3unit_tg_policies(A.u, NULL) == 0, "cfg/tg deleted");
    held = hang_ms(1500);
    CHECK(held > 6000 && held < 8000, "then held %d ms (1.5 s talk, 5 s hang)", held);

    /* neighbors: each site's info names the other as an adjacent site; online 0 makes it inactive; cfg/node's
       neighbors list leaves out the ones it doesn't name */
    char tj[1024], info[1200];
    rdof_t3unit_trunk_json(Bs.u, tj, sizeof tj);
    snprintf(info, sizeof info, "{\"schema\":1,\"trunk\":%s}", tj);
    broker_publish(1, "DMR/node/site-b/info", info, strlen(info), true);
    broker_publish(1, "DMR/node/site-b/online", "1", 1, true);
    rdof_t3unit_trunk_json(A.u, tj, sizeof tj);
    snprintf(info, sizeof info, "{\"schema\":1,\"trunk\":%s}", tj);
    broker_publish(0, "DMR/node/site-a/info", info, strlen(info), true);
    broker_deliver();
    CHECK(rdof_t3unit_neighbors(A.u) == 1 && rdof_t3unit_neighbors(Bs.u) == 1, "neighbors: A %d, B %d", rdof_t3unit_neighbors(A.u), rdof_t3unit_neighbors(Bs.u));
    int npeers = 0;
    const rdof_t3unit_peer_t *pb = rdof_t3unit_peers(A.u, &npeers);
    CHECK(npeers >= 1 && !strcmp(pb->node, "site-b") && pb->site == 4 && pb->chan == 1 && pb->online &&
              pb->syscode == rdof_t3_syscode(rdof_t3unit_cfg(A.u)->model, rdof_t3unit_cfg(A.u)->net, 4, rdof_t3unit_cfg(A.u)->par),
          "A's neighbor: %s site %u chan %u syscode 0x%04x", pb->node, pb->site, pb->chan, pb->syscode);
    /* its TSCC's frequencies and color code from its info's tscc[0], its priority from trunk.priority (tier3.md 5.6) */
    const rdof_t3_carrier_t *btscc = &rdof_t3unit_cfg(Bs.u)->carriers[0];
    CHECK(pb->tx_hz == btscc->tx_hz && pb->rx_hz == btscc->rx_hz && pb->tx_hz && pb->cc == rdof_t3unit_cfg(Bs.u)->cc &&
              pb->priority == 1 && rdof_t3unit_cfg(Bs.u)->priority == 1,
          "A's neighbor: %lu / %lu Hz, cc %u, priority %u", (unsigned long)pb->tx_hz, (unsigned long)pb->rx_hz, pb->cc,
          pb->priority);
    broker_publish(1, "DMR/node/site-b/online", "0", 1, true);
    broker_deliver();
    CHECK(!rdof_t3unit_peers(A.u, NULL)[0].online && rdof_t3unit_neighbors(A.u) == 1, "B offline: still listed, inactive");
    const char *nodedoc = "{\"rev\":1,\"at\":\"2026-11-06T10:00:00Z\",\"neighbors\":[7]}";
    broker_publish(2, "DMR/cfg/node/site-a", nodedoc, strlen(nodedoc), true);
    broker_deliver();
    CHECK(rdof_t3unit_neighbors(A.u) == 0 && rdof_t3unit_neighbors(Bs.u) == 1, "cfg/node's neighbors [7]: A %d, B %d", rdof_t3unit_neighbors(A.u),
          rdof_t3unit_neighbors(Bs.u));
    broker_publish(2, "DMR/cfg/node/site-a", "", 0, true);
    broker_deliver();
    CHECK(rdof_t3unit_neighbors(A.u) == 1, "the list from info again (%d)", rdof_t3unit_neighbors(A.u));

    /* last heard's network rows follow the network's talkers (tier3.md 5.6): A's two MSs over back to back on one
       channel at B, then B's own MS keys up in the hang: a row each for A's talkers, each ended with its stream,
       none for B's MS */
    Bs.nlh = 0;
    rdof_t3ms_do(A.ms[0], RDOF_T3MS_DO_GROUP, TG, 1500, 0, T0 + K * 30);
    run(2400);
    const int64_t k_first = K;
    const uint32_t done1 = ms_status(&A, 1).calls_done;
    rdof_t3ms_do(A.ms[1], RDOF_T3MS_DO_GROUP, TG, 1500, 0, T0 + K * 30);
    for (int i = 0; i < 60 && ms_status(&A, 1).calls_done == done1; i++)
        run(300);
    rdof_t3ms_do(Bs.ms[0], RDOF_T3MS_DO_GROUP, TG, 1000, 0, T0 + K * 30); /* in the network call's hang at B */
    run(10000);
    const int s1 = lh_find(&Bs, 0, true, 3100001), e1 = lh_find(&Bs, 0, false, 3100001);
    const int s2 = lh_find(&Bs, 0, true, 3100002), e2 = lh_find(&Bs, 0, false, 3100002);
    CHECK(s1 >= 0 && e1 > s1 && s2 > e1 && e2 > s2, "B's rows: A's first talker, then its second (%d %d %d %d)", s1,
          e1, s2, e2);
    CHECK(e1 >= 0 && Bs.lh[e1].k <= k_first, "the first row ended with its stream, before the next over");
    CHECK(lh_find(&Bs, 0, true, 3100101) < 0, "no network row for B's own MS");

    /* commands: status, and deregister (the record goes) */
    const char *cmd = "{\"id\":\"c-1\",\"cmd\":\"deregister\",\"ms\":3100002}";
    broker_publish(2, "DMR/node/site-a/cmd", cmd, strlen(cmd), false);
    broker_deliver();
    CHECK(retained("DMR/node/site-a/ms/3100002") == NULL, "the deregistered MS's record deleted");
    rdof_t3_record_t rec;
    CHECK(!rdof_t3_record(A.mem, 3100002, &rec), "and gone from the controller");

    /* a restart of A: the records come back from the broker */
    site_close(&A);
    site_open(&A, 0, "site-a", 3, 3100001, T0 + K * 30);
    broker_deliver();
    CHECK(rdof_t3_record(A.mem, 3100001, &rec) && rec.sub_tg == TG, "A read its record back after a restart");
    CHECK(rdof_t3unit_cfg(A.u)->hang_ms == 5000, "and the retained provisioning (%u)", rdof_t3unit_cfg(A.u)->hang_ms);


    /* an external MS on A, through the hooks: a forced collision first (its C_RAND twice), then it registers */
    {
        const uint32_t tg[1] = {TG};
        const uint16_t chans[1] = {1};
        X.ms = malloc(rdof_t3ms_size());
        rdof_t3ms_init(X.ms, 3100009, tg, 1, chans, 1, 99);
        rdof_t3ms_do(X.ms, RDOF_T3MS_DO_REGISTER, TG, 0, 0, T0 + K * 30);
        A.sim.ext_in = ext_in;
        A.sim.ext_out = ext_out;
        X.dup = 1;
        const uint32_t coll = A.sim.collisions;
        run(1500);
        rdof_t3ms_status_t xs;
        rdof_t3ms_status(X.ms, &xs);
        CHECK(A.sim.collisions > coll && !xs.registered && X.fates[RDOF_T3SIM_COLLIDED] >= 2,
              "the doubled request collided (%u, fates %u)", A.sim.collisions - coll, X.fates[RDOF_T3SIM_COLLIDED]);
        X.dup = 0;
        run(8000);
        rdof_t3ms_status(X.ms, &xs);
        CHECK(xs.registered && rdof_t3_record(A.mem, 3100009, &rec), "the external MS registered");
        CHECK(X.cach_ok > 100 && X.cach_bad == 0, "its CACH: %u read, %u wrong", X.cach_ok, X.cach_bad);
        /* a group call from it: A's own MS follows it */
        rdof_t3ms_do(X.ms, RDOF_T3MS_DO_GROUP, TG, 1500, 0, T0 + K * 30);
        int waited = 0;
        while (ms_status(&A, 0).heard_src != 3100009 && waited < 4000)
            run(30), waited += 30;
        CHECK(ms_status(&A, 0).heard_src == 3100009, "A's MS heard the external MS's call (%u)", ms_status(&A, 0).heard_src);
        run(8000);
        rdof_t3ms_status(X.ms, &xs);
        CHECK(xs.calls_done == 1 && xs.state == RDOF_T3MS_IDLE, "its call ended (%u, state %d)", xs.calls_done, xs.state);
        /* a burst on the slot not on air is dropped */
        const uint32_t drop = A.sim.ext_drop;
        X.stray = 1;
        run(300);
        X.stray = 0;
        CHECK(A.sim.ext_drop >= drop + 10 && X.fates[RDOF_T3SIM_DROPPED] == A.sim.ext_drop - drop,
              "stray bursts dropped (%u)", A.sim.ext_drop - drop);
        CHECK(X.fates[RDOF_T3SIM_HEARD] > 5, "its bursts heard (%u)", X.fates[RDOF_T3SIM_HEARD]);
        A.sim.ext_in = NULL;
        A.sim.ext_out = NULL;

        /* a roam (tier3.md 7): it moves to B's coverage and registers there. B writes its record, the router moves
           where/, and A drops its own record (the controller's and the retained one). A call from A's MS to it then
           goes to B, and its group call from B reaches A's MS. */
        Bs.sim.ext_in = ext_in;
        Bs.sim.ext_out = ext_out;
        run(1000);
        rdof_t3ms_do(X.ms, RDOF_T3MS_DO_REGISTER, TG, 0, 0, T0 + K * 30);
        run(6000);
        rdof_t3ms_status(X.ms, &xs);
        CHECK(xs.registered && rdof_t3_record(Bs.mem, 3100009, &rec), "registered at B after the move");
        const msg_t *w = retained("DMR/where/3100009");
        CHECK(w && memmem(w->data, w->len, "\"site-b\"", 8), "where/ names B");
        CHECK(!rdof_t3_record(A.mem, 3100009, &rec), "A's controller dropped the record");
        CHECK(retained("DMR/node/site-a/ms/3100009") == NULL, "and A's retained record");
        CHECK(retained("DMR/node/site-b/ms/3100009") != NULL, "B's record retained");
        const uint32_t ahoys = xs.ahoys, done = ms_status(&A, 0).calls_done;
        rdof_t3ms_do(A.ms[0], RDOF_T3MS_DO_PRIVATE, 3100009, 1500, 0, T0 + K * 30);
        run(4000);
        rdof_t3ms_status(X.ms, &xs);
        CHECK(xs.ahoys > ahoys, "A's call reached it at B (ahoys %u)", xs.ahoys - ahoys);
        run(8000);
        CHECK(ms_status(&A, 0).calls_done == done + 1, "the call done (failed %u)", ms_status(&A, 0).calls_failed);
        rdof_t3ms_do(X.ms, RDOF_T3MS_DO_GROUP, TG, 1500, 0, T0 + K * 30);
        waited = 0;
        while (ms_status(&A, 1).heard_src != 3100009 && waited < 5000)
            run(30), waited += 30;
        CHECK(ms_status(&A, 1).heard_src == 3100009, "its group call from B heard at A (%u)",
              ms_status(&A, 1).heard_src);
        run(8000);
        Bs.sim.ext_in = NULL;
        Bs.sim.ext_out = NULL;
        free(X.ms);
    }

    /* A logged in to a master too (tier3.md 5.11): a setup the router took to B is B's to answer, however long B's
       MS takes, and the master never gets it; one nobody on the MQTT network answers goes to the master in time, and
       with the MQTT network down, at once */
    {
        rdof_t3unit_bm(A.u, 999000301, true, false, 6, 900, false);
        rdof_t3unit_bm_link(A.u, true);
        rdof_t3unit_bm_mqtt_link(A.u, true);
        rdof_t3ms_answer(Bs.ms[0], RDOF_T3MS_ANSWER_SILENT, 0);
        const uint32_t grants = ms_status(&A, 1).grants, failed = ms_status(&A, 1).calls_failed;
        rdof_t3ms_do(A.ms[1], RDOF_T3MS_DO_PRIVATE, 3100101, 1500, 0, T0 + K * 30);
        run(8000);
        rdof_t3ms_status_t c = ms_status(&A, 1);
        CHECK(ms_status(&Bs, 0).ahoys > 0, "B asked its MS");
        CHECK(c.grants == grants && c.calls_failed == failed + 1 && c.last_reason == 0x25 /* MSaway_Refused */,
              "no answer at B: A's caller refused, never granted (grants %u, failed %u, reason 0x%02x)",
              c.grants - grants, c.calls_failed - failed, c.last_reason);
        rdof_t3ms_answer(Bs.ms[0], RDOF_T3MS_ANSWER_ACCEPT, 0);
        rdof_t3ms_do(A.ms[1], RDOF_T3MS_DO_PRIVATE, 3100999, 1500, 0, T0 + K * 30);
        run(8000);
        CHECK(ms_status(&A, 1).grants > c.grants, "an ID nobody here answers for: the master's call");
        rdof_t3unit_bm_mqtt_link(A.u, false);
        const uint32_t g = ms_status(&A, 1).grants;
        rdof_t3ms_do(A.ms[1], RDOF_T3MS_DO_PRIVATE, 3100998, 1500, 0, T0 + K * 30);
        run(1500);
        CHECK(ms_status(&A, 1).grants > g, "the MQTT network down: the master's call at once");
        run(6000);
        rdof_t3unit_bm_link(A.u, false);
    }

    site_close(&A);
    site_close(&Bs);
    for (int i = 0; i < B.nret; i++)
        free(B.retained[i].data);
    if (fails)
        printf("rdof_t3unit_tests: %d failed\n", fails);
    else
        printf("rdof_t3unit_tests: all passed\n");
    return fails != 0;
}

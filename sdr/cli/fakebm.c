// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * fakebm: a simulated BrandMeister master for tests (docs/spec/fw/brandmeister.md, "Tests"). Never the real
 * network: the gateway's HIL runs point a board or rdofradio here on the LAN.
 *
 *   fakebm [--dialect dl5di|homebrew] [--port 62030] [--password P] [--ids ID,ID...]
 *          [--nak-step login|auth|config] [--no-pong] [--reply-s 3] [--reply TEXT] [--no-tms-ack]
 *          [--min-preambles 12] [--log FILE] [--close-on-data] [--close-s S]
 *
 * It speaks the Homebrew login (RPTL, an acknowledgment + salt, RPTK checked against SHA-256(salt || password),
 * RPTC, ping / pong, MSTNAK, RPTCL), any number of logins at once, each by its ID and address, in one of two dialects
 * (rdof/hbpeer.h):
 *   - dl5di (the default; port 62030): the 2015 specification's, as BrandMeister's port 62030 answers it: IDs as hex
 *     text (answered in lower case), MSTACK, MSTPING / RPTPONG, the salt as 8 hex characters, a 306-byte RPTC with
 *     any package ID, 53-byte DMRD with the slot in bit 0; its DMRD down carry stream ID 0, as BrandMeister's parrot
 *     sends them;
 *   - homebrew (port 62031): HBlink's: binary IDs, RPTACK, RPTPING / MSTPONG, a 302-byte RPTC whose package ID must
 *     be MMDVM (BrandMeister's port 62031 refuses others), 55-byte DMRD.
 * Inside, everything is the second kind: packets are converted as they come in and go out. What a logged-in peer
 * sends:
 *   - a private call to 9990 (voice or data) is recorded and played back to that peer (the gateway's own parrot);
 *   - packet data to 262993 (the SMS service) is taken as the IP gateway takes it (rate 1/2, 3/4 or 1, confirmed or
 *     not, CRC checked): a confirmed packet gets the link-level ACK; a TMS text (UDP 4007) gets the TMS ACK
 *     (`BF 00 <seq>`), then after --reply-s an answer text, as BrandMeister's service does (§7). Unlike
 *     BrandMeister, its own packets go down unconfirmed at rate 1/2 (the IP gateway's). As BrandMeister, it ignores
 *     a packet whose data header came after fewer than --min-preambles preamble CSBKs (12; 0: any), a radio's
 *     response header (its ACK) excepted; that link ACK counts as not received when another transmission of the
 *     radio's (a preamble CSBK or a data header) starts within 1 s of it (brandmeister.md §7);
 *   - a group call goes to every other login that keyed the same TG in the last 15 minutes (BrandMeister's dynamic
 *     talkgroup and its default timer) or has it static (--static PEER:SLOT:TG, as set in SelfCare): a repeater's
 *     on each slot it's on there (both: two copies, with one stream ID, or each its own with --twin-sid), a simplex
 *     hotspot's on slot 2;
 *   - a group call to TG 4000 drops every dynamic talkgroup of that login on its slot (and goes nowhere); one to
 *     TG 9 goes nowhere (the repeater's own);
 *   - a private call (but to 9990 and the SMS service) goes to the login that last heard the called ID, on the slot
 *     it was heard on;
 *   - every packet is logged one line each (stdout, and --log).
 * Each peer's DMRD down carry its own peer ID. Single threaded; POSIX sockets.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "rdof/bits.h"
#include "rdof/fec.h"
#include "rdof/hblink.h"
#include "rdof/hbpeer.h"
#include "rdof/ipgw.h"
#include "rdof/ipgwtx.h"
#include "rdof/layer2.h"
#include "rdof/mmdvm.h"
#include "rdof/parrot.h"
#include "rdof/pdu.h"
#include "rdof/sha256.h"

#define MAX_PEERS 16
#define SMS_ID 262993u
#define PARROT_ID 9990u
#define TMS_PORT 4007
#define DYN_TGS 16
#define HEARD 32
#define UNLINK_TG 4000u
#define LOCAL_TG 9u
#define DYN_S 900.0 /* BrandMeister's default dynamic talkgroup timer: 15 minutes */

enum { ST_FREE = 0, ST_SALTED, ST_AUTHED, ST_UP };

typedef struct {
    int state;
    uint32_t id;
    struct sockaddr_in addr;
    uint8_t salt[4];
    char salt_hex[9]; /* dl5di: the salt as sent, 8 hex characters */
    double last;
    double up_at; /* when its login came up */
    uint8_t rptc[RDOF_RPTC_LEN];
    unsigned dmrd_in, dmrd_out;
    uint32_t last_src; /* who was heard here last: the SMS answers go to the peer that heard the radio */
    struct {
        uint32_t tg;
        int slot;
        double at;
    } dyn[DYN_TGS]; /* the TGs keyed here: dynamic subscriptions */
    struct {
        uint32_t id;
        int slot;
        double at;
    } heard[HEARD];     /* the sources heard here: where a private call to them goes */
    uint32_t relay_sid; /* the last stream relayed here, for its log line */
    int relay_slots;    /* the slots it went down on (bits 1, 2) */
    uint32_t unlink_sid; /* the last TG 4000 stream taken */
    int preambles[3];   /* per slot: preamble CSBKs to the SMS service since its last data header */
    bool ignoring[3];   /* per slot: the packet under way came after too few: its blocks are dropped */
    struct {
        bool on;
        double at;
        uint32_t src;
        uint8_t burst[33];
    } ack[3]; /* per slot: a radio's response header held for a second, until nothing of its own follows it */
} peer_t;

static struct {
    int sock;
    bool dl5di;
    const char *password;
    uint32_t ids[MAX_PEERS];
    int nids;
    int nak_step; /* -1 none, else ST_FREE (RPTL), ST_SALTED (RPTK), ST_AUTHED (RPTC) */
    int no_pong, no_tms_ack;
    int close_on_data; /* the first data header up closes its login (MSTCL) */
    double close_s;    /* a login closed (MSTCL) this long after it came up, once; 0 never */
    int min_preambles;
    double reply_s;
    const char *reply;
    FILE *log;
    peer_t peers[MAX_PEERS];
    rdof_parrot_t parrot;
    peer_t *parrot_peer;
    rdof_ipgw_t gw;
    uint32_t sid;
    struct {
        uint32_t peer, tg;
        int slot;
    } statics[8]; /* --static: talkgroups a login has on a slot for good */
    int nstatic;
    int twin_sid; /* a call down on both slots of a login: the second copy with a stream ID of its own */
    /* the answer due: to the flow, at a time */
    int ans_flow;
    double ans_at;
    uint32_t ans_radio;
    uint8_t ans_seq;
} F;

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void say(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    char ts[32];
    snprintf(ts, sizeof ts, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
    printf("%s %s\n", ts, line);
    fflush(stdout);
    if (F.log) {
        fprintf(F.log, "%s %s\n", ts, line);
        fflush(F.log);
    }
}

static void send_to(const peer_t *p, const uint8_t *d, size_t n)
{
    uint8_t x[RDOF_DMRD_LEN];
    if (F.dl5di && n >= RDOF_DMRD_DL5DI_LEN && !memcmp(d, "DMRD", 4)) { /* 53 bytes, the flags in its order */
        memcpy(x, d, RDOF_DMRD_DL5DI_LEN);
        x[15] = rdof_dmrd_flags_to_dl5di(d[15]);
        memset(x + 16, 0, 4); /* stream ID 0, as BrandMeister's parrot */
        d = x;
        n = RDOF_DMRD_DL5DI_LEN;
    }
    sendto(F.sock, d, n, 0, (const struct sockaddr *)&p->addr, sizeof p->addr);
}

static void answer(const struct sockaddr_in *a, const char *tag, uint32_t id, const uint8_t *extra, size_t ne)
{
    uint8_t out[32];
    if (F.dl5di) { /* its names, the ID as lower-case hex text */
        if (!strcmp(tag, "RPTACK"))
            tag = "MSTACK";
        else if (!strcmp(tag, "MSTPONG"))
            tag = "RPTPONG";
        const int n = snprintf((char *)out, sizeof out, "%s%08lx%.*s", tag, (unsigned long)id, (int)ne,
                               extra ? (const char *)extra : "");
        sendto(F.sock, out, (size_t)n, 0, (const struct sockaddr *)a, sizeof *a);
        return;
    }
    size_t n = strlen(tag);
    memcpy(out, tag, n);
    if (extra) {
        memcpy(out + n, extra, ne);
        n += ne;
    } else {
        rdof_put_be32(out + n, id);
        n += 4;
    }
    sendto(F.sock, out, n, 0, (const struct sockaddr *)a, sizeof *a);
}

static peer_t *by_id(uint32_t id)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (F.peers[i].state != ST_FREE && F.peers[i].id == id)
            return &F.peers[i];
    return NULL;
}

static bool id_allowed(uint32_t id)
{
    if (!F.nids)
        return true;
    for (int i = 0; i < F.nids; i++)
        if (F.ids[i] == id)
            return true;
    return false;
}

static const char *rptc_text(const uint8_t *r, int off, int len, char *buf)
{
    memcpy(buf, r + off, (size_t)len);
    buf[len] = 0;
    for (int i = len - 1; i >= 0 && buf[i] == ' '; i--)
        buf[i] = 0;
    return buf;
}

/* ---- DMRD down ---- */

static void dmrd_down(peer_t *p, const rdof_net_burst_t *b, uint32_t src, uint32_t dst, bool group, int slot)
{
    uint8_t out[RDOF_DMRD_LEN];
    const int ft = (b->control >> 4) & 0x0F; /* the MMDVM control byte: 0x20 voice sync, 0x40|dt data sync */
    int dt, n = 0;
    if (b->control & 0x40)
        dt = b->control & 0x0F;
    else if (b->control & 0x20)
        dt = RDOF_DT_VOICE_SYNC;
    else
        dt = RDOF_DT_VOICE, n = b->control & 0x0F;
    (void)ft;
    uint32_t sid = rdof_be32(b->stream_id);
    rdof_dmrd_packet(b->seq, src, dst, p->id, slot, group, dt, n, sid, b->burst, 0, 0, out);
    send_to(p, out, sizeof out);
    p->dmrd_out++;
}

/* The master's spoken answer to TG 4000: a short private call from 4000 to the key-up's source on its slot (a header,
 * a superframe of silence, a terminator; all at once: the site decides on its first voice burst). */
static void unlink_answer(peer_t *p, uint32_t to, int slot)
{
    const uint8_t lc[9] = {0x03, 0, 0, (uint8_t)(to >> 16), (uint8_t)(to >> 8), (uint8_t)to, 0, 0x0F, 0xA0};
    const uint32_t sid = 0x4000u << 16 | ((uint32_t)rand() & 0xFFFF);
    uint8_t burst[RDOF_BURST_BYTES], out[RDOF_DMRD_LEN];
    int seq = 0;
    rdof_lc_burst(lc, RDOF_DT_VOICE_LC_HEADER, 1, rdof_data_sync(RDOF_BS_VOICE), burst);
    rdof_dmrd_packet(seq++, 4000, to, p->id, slot, false, RDOF_DT_VOICE_LC_HEADER, 0, sid, burst, 0, 0, out);
    send_to(p, out, sizeof out);
    for (int n = 0; n < 6; n++) {
        rdof_silence_burst(n, 1, true, NULL, burst);
        rdof_dmrd_packet(seq++, 4000, to, p->id, slot, false, n ? RDOF_DT_VOICE : RDOF_DT_VOICE_SYNC, n, sid, burst, 0,
                         0, out);
        send_to(p, out, sizeof out);
    }
    rdof_lc_burst(lc, RDOF_DT_TERMINATOR_WITH_LC, 1, rdof_data_sync(RDOF_BS_VOICE), burst);
    rdof_dmrd_packet(seq++, 4000, to, p->id, slot, false, RDOF_DT_TERMINATOR_WITH_LC, 0, sid, burst, 0, 0, out);
    send_to(p, out, sizeof out);
    p->dmrd_out += (unsigned)seq;
    say("unlink: answer to peer %u: 4000 -> %u PC s%d", (unsigned)p->id, (unsigned)to, slot);
}

/* The replay's own addresses: a private call or data comes back from 9990 to the caller (the parrot swapped them). */
static void parrot_send(void *ctx, const rdof_net_burst_t *b)
{
    if (F.parrot_peer)
        dmrd_down(F.parrot_peer, b, b->src, b->dst, b->group, b->slot);
}

static void parrot_start(void *ctx, const uint8_t sid[4], int slot, uint32_t src, uint32_t dst, bool group)
{
    if (F.parrot_peer)
        say("parrot: back to peer %u: %u -> %u %s s%d, %d bursts", (unsigned)F.parrot_peer->id, (unsigned)src,
            (unsigned)dst, group ? "TG" : "PC", slot, F.parrot.n);
}

static bool gw_send_dmr(void *ctx, const rdof_ipgw_dmr_t *pk)
{
    peer_t *p = NULL;
    for (int i = 0; i < MAX_PEERS && !p; i++)
        if (F.peers[i].state == ST_UP && F.peers[i].last_src == pk->dst)
            p = &F.peers[i];
    for (int i = 0; i < MAX_PEERS && !p; i++)
        if (F.peers[i].state == ST_UP)
            p = &F.peers[i];
    if (!p)
        return false;
    uint8_t sid[4];
    rdof_put_be32(sid, ++F.sid | 0x5A000000u);
    const int slot = pk->slot ? pk->slot : 2;
    for (int i = 0; i < pk->nbursts; i++) {
        rdof_net_burst_t b;
        rdof_ipgw_net_burst(pk, i, sid, slot, (uint8_t)i, &b);
        dmrd_down(p, &b, pk->src, pk->dst, false, slot);
    }
    say("down %u -> %u to peer %u: %s, %d bursts, slot %d", (unsigned)pk->src, (unsigned)pk->dst, (unsigned)p->id,
        pk->response ? "response (link ACK)" : "data", pk->nbursts, slot);
    return true;
}

static bool gw_open(void *ctx, int flow) { return true; }
static void gw_close(void *ctx, int flow) {}

/* A TMS packet's text (UTF-16LE to ASCII, '?' for the rest). */
static void tms_text(const uint8_t *t, size_t n, char *out, size_t cap)
{
    size_t k = 0;
    for (size_t i = 0; i + 1 < n && k + 1 < cap; i += 2) {
        const unsigned c = t[i] | t[i + 1] << 8;
        if (c == '\r' || c == '\n')
            continue;
        out[k++] = c >= 32 && c < 127 ? (char)c : '?';
    }
    out[k] = 0;
}

/* What the route to 262993 sends: the UDP payload of the radio's datagram, on flow. */
static bool gw_send_udp(void *ctx, int flow, uint32_t ip, uint16_t port, const uint8_t *d, size_t n, int ttl)
{
    const uint32_t radio = F.gw.flows[flow].radio;
    if (n < 5) {
        say("sms from %u: %zu bytes, too short for TMS", (unsigned)radio, n);
        return true;
    }
    const unsigned len = (unsigned)d[0] << 8 | d[1], h = d[2];
    size_t i = 4 + d[3];
    int seq = -1;
    if (h & 0x80 && i < n) {
        seq = d[i] & 0x1F;
        const bool ext = d[i] & 0x80;
        i++;
        if (ext && i < n)
            seq |= d[i] & 0x60, i++;
    }
    if ((h & 0x1F) == 0x1F) {
        say("sms from %u: TMS ACK, sequence %d", (unsigned)radio, seq);
        return true;
    }
    char text[200];
    tms_text(d + i, n > i ? (len + 2 < n ? len + 2 : n) - i : 0, text, sizeof text);
    say("sms from %u: TMS text (header %02X%s, sequence %d) \"%s\"", (unsigned)radio, h,
        h & 0x40 ? ", ACK asked" : "", seq, text);
    if (h & 0x40 && seq >= 0 && !F.no_tms_ack) {
        uint8_t ack[6];
        size_t an = 0;
        ack[an++] = 0;
        ack[an++] = 0;
        ack[an++] = 0xBF;
        ack[an++] = 0x00;
        if (seq >= 32) {
            ack[an++] = (uint8_t)(0x80 | (seq & 0x1F));
            ack[an++] = (uint8_t)(seq & 0x60);
        } else {
            ack[an++] = (uint8_t)seq;
        }
        ack[1] = (uint8_t)(an - 2);
        rdof_ipgw_from_net(&F.gw, flow, ip, port, ack, an, now_s());
        say("sms to %u: TMS ACK, sequence %d", (unsigned)radio, seq);
    }
    if (F.reply && F.reply[0]) {
        F.ans_flow = flow;
        F.ans_at = now_s() + F.reply_s;
        F.ans_radio = radio;
    }
    return true;
}

static void sms_answer_due(double now)
{
    if (F.ans_flow < 0 || now < F.ans_at)
        return;
    const int flow = F.ans_flow;
    F.ans_flow = -1;
    if (!F.gw.flows[flow].used)
        return;
    uint8_t m[256];
    size_t n = 2;
    const uint8_t seq = (uint8_t)(F.ans_seq++ & 0x1F);
    m[n++] = 0xE0; /* text, ACK asked */
    m[n++] = 0x00;
    m[n++] = (uint8_t)(0x80 | seq);
    m[n++] = 0x04; /* UTF-16LE */
    const char *t = "\r\n";
    for (int pass = 0; pass < 2; pass++, t = F.reply)
        for (; *t && n + 2 < sizeof m; t++) {
            m[n++] = (uint8_t)*t;
            m[n++] = 0;
        }
    m[0] = (uint8_t)((n - 2) >> 8);
    m[1] = (uint8_t)(n - 2);
    rdof_ipgw_from_net(&F.gw, flow, F.gw.flows[flow].peer_ip, F.gw.flows[flow].peer_port, m, n, now);
    say("sms to %u: TMS text, sequence %u \"%s\"", (unsigned)F.ans_radio, seq, F.reply);
}

/* ---- packets from the peers ---- */

static const char *dt_name(int dt)
{
    static const char *const N[] = {"PI",   "VLC",  "TLC",  "CSBK", "MBCH", "MBCC", "DATA", "R12",
                                    "R34",  "IDLE", "R1",   "dt11", "dt12", "dt13", "dt14", "dt15"};
    return N[dt & 15];
}

static void relay_group(peer_t *from, const uint8_t *d, size_t n, const rdof_net_burst_t *b, double now);
static void relay_private(peer_t *from, const uint8_t *d, size_t n, const rdof_net_burst_t *b, double now);

/* Source id was heard on this login's slot. */
static void heard(peer_t *p, uint32_t id, int slot, double now)
{
    int k = 0;
    for (int i = 0; i < HEARD; i++) {
        if (p->heard[i].id == id) {
            k = i;
            break;
        }
        if (p->heard[i].at < p->heard[k].at)
            k = i;
    }
    p->heard[k].id = id, p->heard[k].slot = slot, p->heard[k].at = now;
}

static void dmrd_up(peer_t *p, const uint8_t *d, size_t n, double now)
{
    rdof_net_burst_t b;
    if (!rdof_parse_dmrd(d, n, &b))
        return;
    p->dmrd_in++;
    p->last_src = b.src;
    const int ft = (d[15] >> 4) & 3, dt = d[15] & 0x0F;
    const uint32_t sid = rdof_be32(d + 16);
    if (ft == 2) /* data sync: a line each; voice: only the first */
        say("DMRD peer %u %u -> %u %s s%d %s sid=%08x", (unsigned)p->id, (unsigned)b.src, (unsigned)b.dst,
            b.group ? "TG" : "PC", b.slot, dt_name(dt), (unsigned)sid);
    else if (ft == 1 && d[4] == 0)
        say("DMRD peer %u %u -> %u %s s%d voice sid=%08x", (unsigned)p->id, (unsigned)b.src, (unsigned)b.dst,
            b.group ? "TG" : "PC", b.slot, (unsigned)sid);
    if (b.dst == PARROT_ID && !b.group) {
        F.parrot_peer = p;
        rdof_parrot_heard(&F.parrot, b.slot, b.control, b.burst, now);
    }
    heard(p, b.src, b.slot, now);
    if (b.group && b.dst == UNLINK_TG) {
        if (sid != p->unlink_sid) {
            p->unlink_sid = sid;
            int dropped = 0;
            for (int i = 0; i < DYN_TGS; i++)
                if (p->dyn[i].tg && p->dyn[i].slot == b.slot) {
                    p->dyn[i].tg = 0, p->dyn[i].at = 0;
                    dropped++;
                }
            say("unlink: peer %u s%d: %d dynamic TGs dropped", (unsigned)p->id, b.slot, dropped);
            unlink_answer(p, b.src, b.slot);
        }
    } else if (b.group && b.dst != LOCAL_TG) { /* TG 9: the repeater's own, nowhere else */
        relay_group(p, d, n, &b, now);
    } else if (b.dst != PARROT_ID && b.dst != SMS_ID) {
        relay_private(p, d, n, &b, now);
    }
    if (b.dst == SMS_ID && !b.group && ft == 2) {
        const int s = b.slot == 1 ? 1 : 2;
        if (p->ack[s].on && (dt == RDOF_DT_CSBK || dt == RDOF_DT_DATA_HEADER)) {
            p->ack[s].on = false;
            say("sms from %u: link ACK ignored, another transmission %.2f s behind it (BrandMeister counts it not "
                "received)",
                (unsigned)b.src, now - p->ack[s].at);
        }
        if (dt == RDOF_DT_CSBK) {
            p->preambles[s]++;
        } else if (dt == RDOF_DT_DATA_HEADER) {
            uint8_t h[12];
            const bool response = rdof_bptc196_decode(b.burst, h) && (h[0] & 0x0F) == 1;
            p->ignoring[s] = !response && p->preambles[s] < F.min_preambles;
            if (p->ignoring[s])
                say("sms from %u: ignored, %d preamble CSBKs before its header (BrandMeister answers after %d)",
                    (unsigned)b.src, p->preambles[s], F.min_preambles);
            p->preambles[s] = 0;
            if (response) {
                p->ack[s].on = true;
                p->ack[s].at = now;
                p->ack[s].src = b.src;
                memcpy(p->ack[s].burst, b.burst, sizeof p->ack[s].burst);
                return;
            }
        }
        if (p->ignoring[s])
            return;
        const rdof_ipgw_where_t w = {.source = (int)(p - F.peers), .slot = b.slot, .freq = 0, .cc = -1};
        rdof_ipgw_burst(&F.gw, &w, dt, b.burst, now);
    }
}

/* A radio's link ACK with nothing of its own starting within a second of it is taken (brandmeister.md §7). */
static void acks_due(double now)
{
    for (int i = 0; i < MAX_PEERS; i++)
        for (int s = 1; s <= 2; s++) {
            peer_t *p = &F.peers[i];
            if (!p->ack[s].on || now - p->ack[s].at < 1.0)
                continue;
            p->ack[s].on = false;
            if (p->state != ST_UP)
                continue;
            say("sms from %u: link ACK taken", (unsigned)p->ack[s].src);
            const rdof_ipgw_where_t w = {.source = i, .slot = s, .freq = 0, .cc = -1};
            rdof_ipgw_burst(&F.gw, &w, RDOF_DT_DATA_HEADER, p->ack[s].burst, p->ack[s].at);
        }
}

/* A group call: this login subscribes to its TG on its slot, and it goes to every other login subscribed to it. */
static void relay_group(peer_t *from, const uint8_t *d, size_t n, const rdof_net_burst_t *b, double now)
{
    int k = 0;
    for (int i = 0; i < DYN_TGS; i++) {
        if (from->dyn[i].tg == b->dst) {
            k = i;
            break;
        }
        if (from->dyn[i].at < from->dyn[k].at)
            k = i;
    }
    if (from->dyn[k].tg != b->dst || from->dyn[k].slot != b->slot || now - from->dyn[k].at >= DYN_S)
        say("dynamic: TG %u on peer %u s%d", (unsigned)b->dst, (unsigned)from->id, b->slot);
    from->dyn[k].tg = b->dst;
    from->dyn[k].slot = b->slot;
    from->dyn[k].at = now;
    for (int i = 0; i < MAX_PEERS; i++) {
        peer_t *p = &F.peers[i];
        if (p == from || p->state != ST_UP)
            continue;
        int slots = 0; /* bit 1: slot 1, bit 2: slot 2 */
        for (int j = 0; j < DYN_TGS; j++)
            if (p->dyn[j].tg == b->dst && now - p->dyn[j].at < DYN_S)
                slots |= 1 << p->dyn[j].slot;
        for (int j = 0; j < F.nstatic; j++)
            if (F.statics[j].peer == p->id && F.statics[j].tg == b->dst)
                slots |= 1 << F.statics[j].slot;
        if (!slots)
            continue;
        if (p->rptc[97] == '4')
            slots = 1 << 2; /* a simplex hotspot: slot 2 */
        const uint32_t sid = rdof_be32(d + 16);
        for (int slot = 1; slot <= 2; slot++) {
            if (!(slots >> slot & 1))
                continue;
            uint8_t out[RDOF_DMRD_LEN + 2];
            const size_t m = n < sizeof out ? n : sizeof out;
            memcpy(out, d, m);
            rdof_put_be32(out + 11, p->id);
            out[15] = (uint8_t)((out[15] & 0x7F) | (slot == 2 ? 0x80 : 0));
            if (F.twin_sid && slot == 2 && (slots & 2))
                rdof_put_be32(out + 16, sid ^ 0x5A5A0000u); /* the second copy's own stream ID */
            send_to(p, out, m);
            p->dmrd_out++;
            if (sid != p->relay_sid)
                p->relay_sid = sid, p->relay_slots = 0;
            if (!(p->relay_slots >> slot & 1)) {
                p->relay_slots |= 1 << slot;
                say("relay TG %u from peer %u s%d to peer %u s%d", (unsigned)b->dst, (unsigned)from->id, b->slot,
                    (unsigned)p->id, slot);
            }
        }
    }
}

/* A private call: to the login that last heard the called ID, on that slot. */
static void relay_private(peer_t *from, const uint8_t *d, size_t n, const rdof_net_burst_t *b, double now)
{
    peer_t *to = NULL;
    int slot = 0;
    double at = 0;
    for (int i = 0; i < MAX_PEERS; i++) {
        peer_t *p = &F.peers[i];
        if (p == from || p->state != ST_UP)
            continue;
        for (int j = 0; j < HEARD; j++)
            if (p->heard[j].id == b->dst && p->heard[j].at > at)
                to = p, slot = p->heard[j].slot, at = p->heard[j].at;
    }
    if (!to)
        return;
    if (to->rptc[97] == '4')
        slot = 2;
    uint8_t out[RDOF_DMRD_LEN + 2];
    const size_t m = n < sizeof out ? n : sizeof out;
    memcpy(out, d, m);
    rdof_put_be32(out + 11, to->id);
    out[15] = (uint8_t)((out[15] & 0x7F) | (slot == 2 ? 0x80 : 0));
    send_to(to, out, m);
    to->dmrd_out++;
    const uint32_t sid = rdof_be32(d + 16);
    if (sid != to->relay_sid) {
        to->relay_sid = sid;
        say("relay PC %u -> %u from peer %u s%d to peer %u s%d", (unsigned)b->src, (unsigned)b->dst,
            (unsigned)from->id, b->slot, (unsigned)to->id, slot);
    }
}

/* 8 hex characters at s as an ID; false when they aren't */
static bool hex_id(const uint8_t *s, uint32_t *id)
{
    char h[9];
    memcpy(h, s, 8);
    h[8] = 0;
    char *end;
    *id = (uint32_t)strtoul(h, &end, 16);
    return end == h + 8;
}

/* A dl5di packet in the homebrew form, into x: the ID binary, MSTPING as RPTPING, RPTC as 302 bytes (no slots field:
   '4' when RX and TX are the same, else '3'), DMRD as 55 bytes. RPTK keeps its 64 hex characters (72 bytes). Returns
   the length, 0 when it isn't one. */
static size_t from_dl5di(const uint8_t *d, size_t n, uint8_t *x)
{
    uint32_t id;
    if (n == 12 && !memcmp(d, "RPTL", 4) && hex_id(d + 4, &id)) {
        memcpy(x, "RPTL", 4);
        rdof_put_be32(x + 4, id);
        return 8;
    }
    if (n == 76 && !memcmp(d, "RPTK", 4) && hex_id(d + 4, &id)) {
        memcpy(x, "RPTK", 4);
        rdof_put_be32(x + 4, id);
        memcpy(x + 8, d + 12, 64);
        return 72;
    }
    if (n == 15 && !memcmp(d, "MSTPING", 7) && hex_id(d + 7, &id)) {
        memcpy(x, "RPTPING", 7);
        rdof_put_be32(x + 7, id);
        return 11;
    }
    if (n == 13 && !memcmp(d, "RPTCL", 5) && hex_id(d + 5, &id)) {
        memcpy(x, "RPTCL", 5);
        rdof_put_be32(x + 5, id);
        return 9;
    }
    if (n == RDOF_RPTC_DL5DI_LEN && !memcmp(d, "RPTC", 4) && hex_id(d + 12, &id)) {
        memcpy(x, "RPTC", 4);
        rdof_put_be32(x + 4, id);
        memcpy(x + 8, d + 4, 8);      /* callsign */
        memcpy(x + 16, d + 20, 22);   /* RX, TX, power, color code */
        memcpy(x + 38, d + 42, 20);   /* latitude, longitude, height */
        memcpy(x + 58, d + 62, 20);   /* location */
        memcpy(x + 78, d + 82, 19);   /* description, cut to 19 */
        x[97] = memcmp(d + 20, d + 29, 9) ? '3' : '4';
        memcpy(x + 98, d + 102, 124); /* URL */
        memcpy(x + 222, d + 226, 80); /* software and package IDs */
        return RDOF_RPTC_LEN;
    }
    if (n == RDOF_DMRD_DL5DI_LEN && !memcmp(d, "DMRD", 4)) {
        memcpy(x, d, n);
        x[15] = rdof_dmrd_flags_from_dl5di(d[15]);
        x[53] = x[54] = 0;
        return RDOF_DMRD_LEN;
    }
    return 0;
}

static void received(const struct sockaddr_in *a, const uint8_t *d, size_t n, double now)
{
    uint8_t x[RDOF_RPTC_LEN];
    if (F.dl5di) {
        const size_t k = from_dl5di(d, n, x);
        if (!k) {
            say("%.7s (%zu bytes) from %s: not the 2015 dialect: ignored", (const char *)d, n, inet_ntoa(a->sin_addr));
            return;
        }
        d = x;
        n = k;
    }
    if (n >= 8 && !memcmp(d, "RPTL", 4)) {
        const uint32_t id = rdof_be32(d + 4);
        if (F.nak_step == ST_FREE || !id_allowed(id)) {
            say("RPTL %u from %s: MSTNAK", (unsigned)id, inet_ntoa(a->sin_addr));
            answer(a, "MSTNAK", id, NULL, 0);
            return;
        }
        peer_t *p = by_id(id);
        for (int i = 0; i < MAX_PEERS && !p; i++)
            if (F.peers[i].state == ST_FREE)
                p = &F.peers[i];
        if (!p) {
            answer(a, "MSTNAK", id, NULL, 0);
            return;
        }
        memset(p, 0, sizeof *p);
        p->id = id;
        p->addr = *a;
        p->state = ST_SALTED;
        p->last = now;
        for (int i = 0; i < 4; i++)
            p->salt[i] = (uint8_t)rand();
        snprintf(p->salt_hex, sizeof p->salt_hex, "%02X%02X%02X%02X", p->salt[0], p->salt[1], p->salt[2], p->salt[3]);
        if (F.dl5di) /* MSTACK + the ID + the salt as hex text */
            answer(a, "RPTACK", id, (const uint8_t *)p->salt_hex, 8);
        else
            answer(a, "RPTACK", 0, p->salt, 4);
        say("RPTL %u from %s:%d: salt %02x%02x%02x%02x", (unsigned)id, inet_ntoa(a->sin_addr), ntohs(a->sin_port),
            p->salt[0], p->salt[1], p->salt[2], p->salt[3]);
        return;
    }
    const uint32_t id = n >= 11 && !memcmp(d, "RPTPING", 7) ? rdof_be32(d + 7)
                        : n >= 9 && !memcmp(d, "RPTCL", 5)  ? rdof_be32(d + 5)
                        : n >= 8                            ? rdof_be32(d + (memcmp(d, "DMRD", 4) ? 4 : 11))
                                                            : 0;
    peer_t *p = by_id(id);
    if (!p || p->addr.sin_addr.s_addr != a->sin_addr.s_addr || p->addr.sin_port != a->sin_port) {
        if (!memcmp(d, "DMRD", 4))
            return; /* not logged in: ignored, as BrandMeister does */
        say("%.7s from %s for %u: not logged in: MSTNAK", (const char *)d, inet_ntoa(a->sin_addr), (unsigned)id);
        answer(a, "MSTNAK", id, NULL, 0);
        return;
    }
    p->last = now;
    if (n == (F.dl5di ? 72u : 40u) && !memcmp(d, "RPTK", 4)) {
        uint8_t want[32];
        rdof_sha256_t h;
        rdof_sha256_init(&h);
        if (F.dl5di) /* the salt's text, the hash as hex text */
            rdof_sha256_update(&h, p->salt_hex, 8);
        else
            rdof_sha256_update(&h, p->salt, 4);
        rdof_sha256_update(&h, F.password, strlen(F.password));
        rdof_sha256_final(&h, want);
        bool good = true;
        if (F.dl5di) {
            char hx[65];
            for (int i = 0; i < 32; i++)
                snprintf(hx + 2 * i, 3, "%02x", want[i]);
            good = !strncasecmp(hx, (const char *)d + 8, 64);
        } else {
            good = !memcmp(want, d + 8, 32);
        }
        if (p->state != ST_SALTED || !good || F.nak_step == ST_SALTED) {
            say("RPTK %u: %s: MSTNAK", (unsigned)id, p->state != ST_SALTED ? "out of order" : "wrong password");
            answer(a, "MSTNAK", id, NULL, 0);
            p->state = ST_FREE;
            return;
        }
        p->state = ST_AUTHED;
        answer(a, "RPTACK", id, NULL, 0);
        say("RPTK %u: password good", (unsigned)id);
    } else if (n >= RDOF_RPTC_LEN && !memcmp(d, "RPTC", 4)) {
        /* BrandMeister's port 62031 refuses an RPTC whose package ID isn't MMDVM; 62030 takes any
           (docs/spec/fw/brandmeister.md §3, RPTC) */
        static const char mmdvm[] = "MMDVM                                   ";
        const bool pkg_ok = F.dl5di || !memcmp(d + 262, mmdvm, 40);
        if (p->state < ST_AUTHED || F.nak_step == ST_AUTHED || !pkg_ok) {
            say("RPTC %u: MSTNAK%s", (unsigned)id, pkg_ok ? "" : " (package ID not MMDVM)");
            answer(a, "MSTNAK", id, NULL, 0);
            p->state = ST_FREE;
            return;
        }
        memcpy(p->rptc, d, RDOF_RPTC_LEN);
        p->state = ST_UP;
        p->up_at = now;
        answer(a, "RPTACK", id, NULL, 0);
        char c[9], rx[10], tx[10], cc[3], loc[21], desc[20], sw[41], pkg[41];
        say("RPTC %u: up: %s rx %s tx %s cc %s slots %c \"%s\" \"%s\" sw \"%s\" pkg \"%s\"", (unsigned)id,
            rptc_text(d, 8, 8, c), rptc_text(d, 16, 9, rx), rptc_text(d, 25, 9, tx), rptc_text(d, 36, 2, cc), d[97],
            rptc_text(d, 58, 20, loc), rptc_text(d, 78, 19, desc), rptc_text(d, 222, 40, sw),
            rptc_text(d, 262, 40, pkg));
    } else if (n >= 11 && !memcmp(d, "RPTPING", 7)) {
        if (p->state == ST_UP && !F.no_pong)
            answer(a, "MSTPONG", id, NULL, 0);
    } else if (n >= 9 && !memcmp(d, "RPTCL", 5)) {
        say("RPTCL %u: closed", (unsigned)id);
        p->state = ST_FREE;
    } else if (n >= 53 && !memcmp(d, "DMRD", 4)) {
        if (p->state == ST_UP)
            dmrd_up(p, d, n, now);
        if (p->state == ST_UP && F.close_on_data && ((d[15] >> 4) & 3) == 2 && (d[15] & 0x0F) == 6) {
            F.close_on_data = 0;
            say("peer %u: closed at its data header (MSTCL)", (unsigned)id);
            answer(a, "MSTCL", id, NULL, 0);
            p->state = ST_FREE;
        }
    } else {
        say("%.4s from %u: ignored (%zu bytes)", (const char *)d, (unsigned)id, n);
    }
}

static void usage(void)
{
    fprintf(stderr, "usage: fakebm [--dialect dl5di|homebrew] [--port 62030] [--password P] [--ids ID,...]\n"
                    "              [--nak-step login|auth|config] [--no-pong] [--reply-s S] [--reply TEXT]\n"
                    "              [--no-tms-ack] [--min-preambles 12] [--log FILE]\n"
                    "              [--static PEER:SLOT:TG ...] [--twin-sid] [--close-on-data] [--close-s S]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int port = 0;
    F.dl5di = true;
    F.password = "passw0rd";
    F.nak_step = -1;
    F.min_preambles = 12;
    F.reply_s = 3.0;
    F.reply = "fakebm got it";
    F.ans_flow = -1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--port") && v)
            port = atoi(v), i++;
        else if (!strcmp(a, "--dialect") && v && (!strcmp(v, "dl5di") || !strcmp(v, "homebrew")))
            F.dl5di = !strcmp(v, "dl5di"), i++;
        else if (!strcmp(a, "--password") && v)
            F.password = v, i++;
        else if (!strcmp(a, "--ids") && v) {
            for (char *s = argv[++i]; *s && F.nids < MAX_PEERS;) {
                F.ids[F.nids++] = (uint32_t)strtoul(s, &s, 10);
                if (*s == ',')
                    s++;
            }
        } else if (!strcmp(a, "--nak-step") && v) {
            F.nak_step = !strcmp(v, "login") ? ST_FREE : !strcmp(v, "auth") ? ST_SALTED : ST_AUTHED;
            i++;
        } else if (!strcmp(a, "--no-pong"))
            F.no_pong = 1;
        else if (!strcmp(a, "--close-on-data"))
            F.close_on_data = 1;
        else if (!strcmp(a, "--close-s") && v)
            F.close_s = atof(v), i++;
        else if (!strcmp(a, "--min-preambles") && v)
            F.min_preambles = atoi(v), i++;
        else if (!strcmp(a, "--no-tms-ack"))
            F.no_tms_ack = 1;
        else if (!strcmp(a, "--reply-s") && v)
            F.reply_s = atof(v), i++;
        else if (!strcmp(a, "--reply") && v)
            F.reply = v, i++;
        else if (!strcmp(a, "--log") && v)
            F.log = fopen(v, "a"), i++;
        else if (!strcmp(a, "--static") && v && F.nstatic < 8) {
            unsigned long peer, slot, tg;
            if (sscanf(argv[++i], "%lu:%lu:%lu", &peer, &slot, &tg) != 3 || (slot != 1 && slot != 2))
                usage();
            F.statics[F.nstatic].peer = (uint32_t)peer, F.statics[F.nstatic].slot = (int)slot;
            F.statics[F.nstatic++].tg = (uint32_t)tg;
        } else if (!strcmp(a, "--twin-sid"))
            F.twin_sid = 1;
        else
            usage();
    }
    if (!port)
        port = F.dl5di ? 62030 : 62031;
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    F.sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = INADDR_ANY};
    if (F.sock < 0 || bind(F.sock, (struct sockaddr *)&me, sizeof me) < 0) {
        perror("fakebm: bind");
        return 1;
    }
    rdof_parrot_init(&F.parrot, PARROT_ID);
    F.parrot.send = parrot_send;
    F.parrot.start = parrot_start;
    rdof_ipgw_config_t gc;
    rdof_ipgw_config_default(&gc);
    gc.on = true;
    gc.ack = true;
    gc.id = SMS_ID;
    gc.up_pps = gc.down_pps = 0;
    rdof_ipgw_route_t *r = &gc.routes[gc.nroutes++];
    memset(r, 0, sizeof *r);
    snprintf(r->name, sizeof r->name, "sms");
    r->dst_kind = RDOF_IPGW_DST_PRIVATE;
    r->dst_lo = r->dst_hi = SMS_ID;
    snprintf(r->host, sizeof r->host, "127.0.0.1");
    r->ip = 0x7F000001u;
    r->port = TMS_PORT;
    r->payload = RDOF_IPGW_PAYLOAD_UDP;
    rdof_ipgw_init(&F.gw, &gc);
    F.gw.open = gw_open;
    F.gw.close = gw_close;
    F.gw.send_udp = gw_send_udp;
    F.gw.send_dmr = gw_send_dmr;
    say("fakebm on UDP %d, %s dialect%s%s", port, F.dl5di ? "the 2015 (dl5di)" : "the homebrew", F.nids ? ", IDs limited" : "", F.nak_step >= 0 ? ", refusing a step" : "");
    double last_status = now_s();
    for (;;) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(F.sock, &fds);
        struct timeval tv = {0, 20000};
        if (select(F.sock + 1, &fds, NULL, NULL, &tv) > 0) {
            uint8_t buf[1500];
            struct sockaddr_in a;
            socklen_t al = sizeof a;
            const ssize_t n = recvfrom(F.sock, buf, sizeof buf, 0, (struct sockaddr *)&a, &al);
            if (n > 0)
                received(&a, buf, (size_t)n, now_s());
        }
        const double now = now_s();
        rdof_parrot_poll(&F.parrot, now);
        rdof_ipgw_tick(&F.gw, now);
        sms_answer_due(now);
        acks_due(now);
        for (int i = 0; i < MAX_PEERS; i++)
            if (F.close_s > 0 && F.peers[i].state == ST_UP && now - F.peers[i].up_at >= F.close_s) {
                F.close_s = 0;
                say("peer %u: closed (MSTCL)", (unsigned)F.peers[i].id);
                answer(&F.peers[i].addr, "MSTCL", F.peers[i].id, NULL, 0);
                F.peers[i].state = ST_FREE;
            }
        for (int i = 0; i < MAX_PEERS; i++)
            if (F.peers[i].state != ST_FREE && now - F.peers[i].last > 60) {
                say("peer %u: nothing for 60 s: dropped", (unsigned)F.peers[i].id);
                F.peers[i].state = ST_FREE;
            }
        if (now - last_status > 60) {
            last_status = now;
            for (int i = 0; i < MAX_PEERS; i++)
                if (F.peers[i].state == ST_UP)
                    say("peer %u up: %u DMRD in, %u out", (unsigned)F.peers[i].id, F.peers[i].dmrd_in,
                        F.peers[i].dmrd_out);
        }
    }
}

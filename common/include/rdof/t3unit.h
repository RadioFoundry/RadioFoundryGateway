// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A trunked site, joined up (docs/spec/fw/tier3.md sections 2, 5 and 9): the controller (rdof/t3.h), its radio layer
 * (rdof/t3rf.h) and its part of the MQTT network (rdof/mqttnet.h, rdof/mnctl.h). The platform gives the slot
 * clock, the bursts heard, the MQTT messages and a way to publish; this does the rest:
 *
 *   per slot, the controller's blocks (held a few slots ahead, so carriers with different leads can ask), the
 *   payload channels opened and closed from its events, the payload PDUs queued;
 *   heard bursts to the radio layer, its PDUs and voice activity to the controller, regenerated voice up to the
 *   network (a carrier's mqtt-net uplink, its two slots its two LCNs) when the controller says the call is wide;
 *   call messages down (group streams for the talkgroups the site's MSs need, private streams on dl) to the
 *   controller and, once it gives a channel, the channel's outbound;
 *   setup messages both ways, registration records written and read back, where/{id}, provisioning (cfg/...) over
 *   the settings, commands and their results, status every 10 s, the activity events.
 *
 * The platform publishes online and info itself (rdof_t3unit_trunk_json gives info's trunk object) and keeps the
 * provisioning cache (rdof_mn_cfg_cache on rdof_t3unit_mc, rdof_t3unit_apply after loading it).
 *
 * Rust (rust/src/t3unit.rs, the tier3 feature of rdof_rust, in rdof_common). No I/O, no allocation, no locking: the
 * platform serializes the calls. About 200 KB (the provisioning and the uplinks): allocate it.
 */
#ifndef RDOF_T3UNIT_H
#define RDOF_T3UNIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rdof/features.h"
#include "rdof/idset.h"

#include "rdof/mnctl.h"
#include "rdof/mqttnet.h"
#include "rdof/t3.h"
#include "rdof/t3cfg.h"
#include "rdof/t3rf.h"

#ifdef __cplusplus
extern "C" {
#endif

#if RDOF_FEATURE_REPEATER

#define RDOF_T3UNIT_RING 16    /* slots of the controller's output held: the most a carrier asks ahead, plus one */
#define RDOF_T3UNIT_STREAMS 16 /* network streams in progress */
#define RDOF_T3UNIT_HOLD 12    /* a network stream's bursts held until it has a channel (720 ms) */
#define RDOF_T3UNIT_TGS 20     /* talkgroups subscribed one by one; more: {root}/tg/+/+, filtered here */
#define RDOF_T3UNIT_FILTERS (10 + RDOF_T3UNIT_TGS)
#define RDOF_T3UNIT_PEERS 32   /* other trunked sites seen in info (the neighbor list) */
#define RDOF_T3UNIT_STATUS_S 10

/* another node as its info and online show it */
typedef struct {
    char node[RDOF_MN_NODE_MAX + 1];
    bool trunk, online;            /* trunk: its info has a trunk object with a valid system */
    uint16_t syscode, chan, site;  /* its C_SYScode, TSCC channel, SITE */
    uint8_t cc;                    /* its TSCC's color code; 255: not given */
    uint8_t priority;              /* its trunk.priority (361-4 table 6.81); 0 when not given */
    uint32_t tx_hz, rx_hz;         /* its TSCC's outbound and inbound; 0: not given */
} rdof_t3unit_peer_t;

typedef struct {
    /* An MQTT publish (qos 0 or 1). */
    void (*publish)(void *ctx, const char *topic, const void *data, size_t len, int qos, bool retain);
    /* The topic filters to hold, all of them (those not listed any more dropped). */
    void (*subscribe)(void *ctx, const char *const *filters, int n);
    /* A line for the log (no newline). */
    void (*log)(void *ctx, const char *text);
    /* Provisioning changed: write the cache (rdof_mn_cfg_cache on rdof_t3unit_mc). NULL: none kept. */
    void (*cache)(void *ctx);
    uint32_t (*rand32)(void *ctx);
    void *ctx;
    /* Packet data the site is a party to (tier3.md 3.16): each burst of it heard on payload channel ch (dt 6 a data
     * header, 7, 8 or 10 a block; BS sync), for the IP gateway. NULL: none taken. */
    void (*data)(void *ctx, int ch, int dt, const uint8_t burst[RDOF_BURST_BYTES], uint32_t src, uint32_t dst);
    /* A DMRD packet (HBlink's 55 bytes) for the site's BrandMeister login (rdof_t3unit_bm). NULL: none. */
    void (*dmrd)(void *ctx, const uint8_t *pkt, size_t len);
    /* A network call the site airs on channel ch starts (start) or ends, for last heard. NULL: none. */
    void (*net_call)(void *ctx, bool start, int ch, uint32_t src, uint32_t dst, bool group);
    /* A datagram from phone calls' socket sock (RDOF_T3PHONE_SOCK_*) to ip (host order):port. NULL: no phone line. */
    void (*udp)(void *ctx, int sock, uint32_t ip, uint16_t port, const uint8_t *d, size_t len);
} rdof_t3unit_io_t;

/* phone calls' sockets (tier3.md 3.23): UDP, each bound to its local port (RTCP rtp_port + 1, the vocoder's any) */
#define RDOF_T3PHONE_SOCK_SIP 0
/* call k's (0 to RDOF_T3PHONE_CALLS - 1): RTP on rtp_port + 2k, RTCP the next, the vocoder's on any port */
#define RDOF_T3PHONE_SOCK_RTP(k) (1 + 3 * (k))
#define RDOF_T3PHONE_SOCK_RTCP(k) (2 + 3 * (k))
#define RDOF_T3PHONE_SOCK_VOCODER(k) (3 + 3 * (k))
#define RDOF_T3PHONE_CALLS 4
#define RDOF_T3PHONE_SOCKS (1 + 3 * RDOF_T3PHONE_CALLS)

/* phone calls' counters */
typedef struct {
    uint32_t calls_out, calls_in, refused, rtp_in, rtp_out;
    uint32_t frames_up;   /* the MS's voice frames, decoded */
    uint32_t frames_down; /* the line's, coded and sent on the channel */
    uint32_t dropped;     /* the line's frames the channel didn't take (the MS talking) */
} rdof_t3unit_phone_counts_t;

/* counters */
typedef struct {
    uint32_t net_in, net_held, net_dropped, setups_out, setups_in, records_out, records_in, cfg_applied, cfg_bad,
        cmds, tg_filtered;
    /* packet data across sites (tier3.md 5.10): messages from the network sent on here, published, dropped */
    uint32_t data_in, data_out, data_dropped;
} rdof_t3unit_counts_t;

/* Opaque (Rust, rust/src/t3unit.rs): rdof_t3unit_size() bytes, aligned to 8 (malloc's), kept by the caller. It
   holds the mqtt-net uplinks and downlink (rdof/mqttnet.h) and the provisioning (rdof/mnctl.h). */
typedef struct rdof_t3unit rdof_t3unit_t;

size_t rdof_t3unit_size(void);

/* site_mem: rdof_t3_site_size() bytes, aligned to 8, kept by the caller. cfg, pol: the settings file's (rdof/t3cfg.h
   rdof_t3cfg_plan). root and node: the MQTT network's (NULL: none, the site alone). path: the trunk's path on
   the site (-1 none). firmware: for status. False with err set (the controller refused the settings). */
bool rdof_t3unit_init(rdof_t3unit_t *u, void *site_mem, const rdof_t3_cfg_t *cfg, const rdof_t3_policy_t *pol,
                         const rdof_t3unit_io_t *io, const char *root, const char *node, int path,
                         const char *firmware, char *err, size_t cap);

/* The controller up to slot k_upto (each slot once, in order; the first call starts at k_upto), now_ms the wall clock
   in ms. Call before asking for a slot: rdof_t3unit_slot needs its k done and held. */
void rdof_t3unit_run(rdof_t3unit_t *u, int64_t k_upto, int64_t now_ms);
/* Carrier c's burst for slot k (rdof_t3rf_slot), the controller run up to k first. */
bool rdof_t3unit_slot(rdof_t3unit_t *u, int c, int64_t k, uint8_t burst[RDOF_BURST_BYTES], uint8_t *control,
                         int *at, int32_t *slc28);
/* A payload carrier on a split TX half: the controller run to k_now + 4, then rdof_t3rf_split_pump (k_now: the UTC
   slot on air now). */
void rdof_t3unit_split_pump(rdof_t3unit_t *u, rdof_t3rf_split_t *o, struct rdof_split *s, int64_t k_now,
                               double now);
/* The settings that run (the settings file's, provisioning over them). */
const rdof_t3_cfg_t *rdof_t3unit_cfg(const rdof_t3unit_t *u);
/* The AT bit of the TSCC carrier's CACH after slot k (before k + 1): 0, 1; -1 not held. */
int rdof_t3unit_at(const rdof_t3unit_t *u, int64_t k);
/* Carrier c's CACH short LC from slot k (k % 4 == 0) as the controller set it, or -1: what an MS there reads
 * (C_SYS_Parms; P_SYS_Parms, Payload Channel Type 1 while a composite TSCC carries a call). */
int64_t rdof_t3unit_slc(const rdof_t3unit_t *u, int c, int64_t k);
/* A burst heard on carrier c's inbound under slot k. */
void rdof_t3unit_rx(rdof_t3unit_t *u, int c, int64_t k, const rdof_burst_t *b, int rssi);
/* Whether carrier c may be unkeyed now: nothing to send on it in the newest slot run (a TSCC's carrier: the TSCC
 * hibernates, tier3.md 3.12, and its other slot is idle). While it is down, run the controller on the wall clock
 * (rdof_t3unit_run) and key the carrier again when this turns false. */
bool rdof_t3unit_carrier_off(rdof_t3unit_t *u, int c);
/* Carrier c keying again after it was off, nothing on the air yet (a modem placing its slots anew): the TSCC sends
 * only Alohas until rdof_t3unit_carrier_keyed. */
void rdof_t3unit_carrier_keying(rdof_t3unit_t *u, int c);
/* Carrier c keyed again from slot k after it was off: a TSCC the site woke itself sends its lead of Alohas (360 ms)
 * from there, however long the front end took to key. Call it before asking for slot k. */
void rdof_t3unit_carrier_keyed(rdof_t3unit_t *u, int c, int64_t k);
/* Carrier c off the air, or back (dark false), while its TSCC is awake: a pause or a front end placing its slots. A
 * TSCC doesn't go to sleep while its carrier is dark, so its Hibernating_Flag notices are heard first. */
void rdof_t3unit_carrier_dark(rdof_t3unit_t *u, int c, bool dark);
/* A burst heard on carrier c's inbound while its slot can't be numbered (the carrier down): a good CSBK of the
 * site's color code wakes a hibernating TSCC. True: it woke. */
bool rdof_t3unit_rx_wake(rdof_t3unit_t *u, int c, const rdof_burst_t *b);
/* The site sends packet data (tier3.md 3.16): a data header and its n - 1 blocks (control as MMDVM's DMR_DATA, as the
 * IP gateway builds them; up to RDOF_T3UNIT_DATA_BURSTS) from src (the site's data ID or TSI) to an MS or, group, a
 * talkgroup. The controller asks for a channel (an MS's availability check first) and the packet goes once it is open.
 * A response (an ACK, up to 4 bursts) goes at once and only on the open data channel it answers, beside a packet
 * waiting for its own. One of each at a time; false: one is waiting, it doesn't fit, or the controller can't (not
 * registered here, busy, no channel for a response). */
bool rdof_t3unit_data_tx(rdof_t3unit_t *u, uint32_t src, uint32_t dst, bool group, bool response, int n,
                         const uint8_t *control, const uint8_t *bursts);
#define RDOF_T3UNIT_DATA_BURSTS 128
/* True while the site's packet (rdof_t3unit_data_tx) waits for its channel or goes down: the next one waits. A
 * response doesn't count. */
bool rdof_t3unit_data_busy(const rdof_t3unit_t *u);
/* Carrier c's transmitter sent a slot, a call's or idle bursts: the carrier owes a voice CW ID (tier3.md 3.25). For a
 * transmitter that stays keyed between calls; the controller counts the calls and the TSCC's carrier itself. */
void rdof_t3unit_carrier_sent(rdof_t3unit_t *u, int c);
/* No call, call hang or clear on any channel, no call queued and no packet of the site's going: the carrier may stop
 * for a CW ID (tier3-hat.md 3.9) without cutting anything. */
bool rdof_t3unit_quiet(const rdof_t3unit_t *u);

/* An MQTT message (any topic the subscriptions bring). */
void rdof_t3unit_message(rdof_t3unit_t *u, const char *topic, const void *data, size_t len);
/* The link came up (after each connect: subscriptions, status, the records again) or went down. */
void rdof_t3unit_link(rdof_t3unit_t *u, bool up);
/* Timers: the network's streams and uplinks, status every RDOF_T3UNIT_STATUS_S. now_ms: the wall clock. */
void rdof_t3unit_tick(rdof_t3unit_t *u, int64_t now_ms);

/* The site's own BrandMeister login (tier3.md 5.11), one repeater of two slots: the site's wide calls go up as DMRD
 * (io.dmrd), the master's calls for talkgroups the site carries come down (rdof_t3unit_bm_dmrd). peer_id: the
 * login's. mqtt: an MQTT network too (a private call's setup waits for it first). activate: key a talkgroup a radio
 * registers to so the master carries it, TG 4000 when none wants it and none called on it for unlink_s; renew_s: key
 * it again after that long with nothing keyed on it here (0 never). announce: a radio that registers is keyed from
 * its ID on TG 9 (the repeater's own) so the master routes its private calls here. After rdof_t3unit_init. */
void rdof_t3unit_bm(rdof_t3unit_t *u, uint32_t peer_id, bool mqtt, bool activate, int renew_s, int unlink_s,
                    bool announce);
/* Ranges a network doesn't carry, from the site's rules (config-v3.md 8.1): net 0 the MQTT network, 1 the login;
   kind 0 talkgroups, 1 private calls (by the ID called going out, the ID calling coming in). Replaces what was set.
   False: more than 16, the rest not kept. */
bool rdof_t3unit_deny(rdof_t3unit_t *u, int net, int kind, const rdof_idrange_t *r, size_t n);
/* Talkgroup tg always goes up on slot (1, 2) of the login; 0 unpins it. False: no room (16). After rdof_t3unit_bm. */
bool rdof_t3unit_bm_pin(rdof_t3unit_t *u, uint32_t tg, int slot);
/* The login's statics from the master's API: a device profile's JSON (its staticSubscriptions), replacing the last
   ones; never keyed, as pinned ones aren't. The number taken; -1: not a profile, or text NULL (the read failed), the
   last ones kept. Either way talkgroups wait no longer for it. */
int rdof_t3unit_bm_statics(rdof_t3unit_t *u, const char *text, size_t len);
/* A read of the statics starts at a login: no talkgroup is keyed until rdof_t3unit_bm_statics answers (25 s at most),
   so a static isn't keyed before the site knows it. */
void rdof_t3unit_bm_statics_wait(rdof_t3unit_t *u);
/* The site's parrot (a parrot app beside it, tier3.md 3.24): private calls to id come back; 0 none. After
   rdof_t3unit_init. */
void rdof_t3unit_parrot(rdof_t3unit_t *u, uint32_t id);
/* Phone calls' line (tier3.md 3.23) from c, its addresses resolved: false when it's off or they aren't. After
   rdof_t3unit_init; io's udp sends its datagrams. */
bool rdof_t3unit_phone(rdof_t3unit_t *u, const rdof_t3phone_cfg_t *c);
/* A datagram on phone calls' socket sock from ip (host order):port. */
void rdof_t3unit_phone_rx(rdof_t3unit_t *u, int sock, uint32_t ip, uint16_t port, const uint8_t *d, size_t len);
const rdof_t3unit_phone_counts_t *rdof_t3unit_phone_counts(const rdof_t3unit_t *u);
/* The line stops before its sockets close: its calls end, and phone calls are refused until it starts again. */
void rdof_t3unit_phone_stop(rdof_t3unit_t *u);
/* No phone call in hand: rdof_t3unit_phone may start the line again (on a new address) losing nothing. */
bool rdof_t3unit_phone_idle(rdof_t3unit_t *u);
/* The login came up (logged in) or went down. Call rdof_t3unit_link too with whether any network is up. */
void rdof_t3unit_bm_link(rdof_t3unit_t *u, bool up);
/* The site's MQTT network connected or lost: a private call's setup waits for a site there only while it's up. */
void rdof_t3unit_bm_mqtt_link(rdof_t3unit_t *u, bool up);
/* A DMRD packet from the master (HBlink's form). */
void rdof_t3unit_bm_dmrd(rdof_t3unit_t *u, const uint8_t *pkt, size_t len);
/* The login's status: {"up", counters, "tgs": [{"tg", "slot", "keyed_s", "heard_s"}]}. */
size_t rdof_t3unit_bm_json(const rdof_t3unit_t *u, char *out, size_t cap);

/* Provisioning (rdof_t3unit_mc) over the settings again, into the controller: after loading the cache. False with the
   reason logged (the controller keeps what it had). */
bool rdof_t3unit_apply(rdof_t3unit_t *u);
/* info's trunk object (rdof_mn_info_t.trunk). */
size_t rdof_t3unit_trunk_json(const rdof_t3unit_t *u, char *out, size_t cap);
/* The status document (node/{node}/status), as published. */
size_t rdof_t3unit_status_json(const rdof_t3unit_t *u, char *out, size_t cap);
/* The web page's view (GET /api/trunk, interfaces-http.md): the registered MSs, the most recently heard first, and the
   recent activity, newest first. Its length, NUL terminated; 0 (and "") when cap can't hold the document's frame. */
size_t rdof_t3unit_web_json(const rdof_t3unit_t *u, char *out, size_t cap);

/* The wall clock in ms for what follows (rdof_t3unit_slot and rdof_t3unit_split_pump keep the last one given). */
void rdof_t3unit_set_now(rdof_t3unit_t *u, int64_t now_ms);
/* The wall clock for the site's Local_Time broadcasts (tier3.md 3.2): ok, synced to UTC; utc_offset_min, local minus
 * UTC now; slot_utc, slot k starts at UTC k * 30 ms (the UTC slot grid), so each says the time it goes on the air. */
void rdof_t3unit_clock(rdof_t3unit_t *u, bool ok, int utc_offset_min, bool slot_utc);
/* The short LC goes out up to slots behind the site's own: what waits for a power save frame goes that much later. */
void rdof_t3unit_slc_late(rdof_t3unit_t *u, int slots);
/* The settings that run (provisioning over the settings file's). */
const rdof_t3_cfg_t *rdof_t3unit_cfg(const rdof_t3unit_t *u);
/* Provisioning as received: for rdof_mn_cfg_cache and rdof_mn_cfg_cache_line (rdof_t3unit_apply after loading). */
rdof_mn_cfg_t *rdof_t3unit_mc(rdof_t3unit_t *u);
/* The records file (registrations kept through a restart with no network): rdof_t3unit_records_gen moves at each
   record change; rdof_t3unit_records gives each record as a line of the network's record JSON (no newline) and
   returns how many; rdof_t3unit_record_line loads one back (false: bad, expired or older than the site's own). */
uint32_t rdof_t3unit_records_gen(const rdof_t3unit_t *u);
int rdof_t3unit_records(const rdof_t3unit_t *u, void (*line)(void *ctx, const char *text, size_t len), void *ctx);
bool rdof_t3unit_record_line(rdof_t3unit_t *u, const char *text, size_t len);
const rdof_t3rf_t *rdof_t3unit_rf(const rdof_t3unit_t *u);
const rdof_t3unit_counts_t *rdof_t3unit_counts(const rdof_t3unit_t *u);
/* The other nodes seen in info and online (*n of them). */
const rdof_t3unit_peer_t *rdof_t3unit_peers(const rdof_t3unit_t *u, int *n);
/* The sites in the controller's adjacent-site list. */
int rdof_t3unit_neighbors(const rdof_t3unit_t *u);
/* The cfg/tg documents applied: their talkgroups (*ids, at most RDOF_T3_TG_POLICIES). */
int rdof_t3unit_tg_policies(const rdof_t3unit_t *u, const uint32_t **ids);

/* The structs the Rust shares with C, by name, with their Rust size and alignment (i from 0; NULL name at the end);
   host-tests/test_t3unit.c compares them with this header's and mqttnet.h's, mnctl.h's. */
const rdof_t3_layout_t *rdof_t3unit_layout(size_t i);

#endif /* RDOF_FEATURE_REPEATER */

#ifdef __cplusplus
}
#endif

#endif

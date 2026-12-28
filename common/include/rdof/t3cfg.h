// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * A trunked site's settings (docs/spec/fw/tier3.md sections 3.8 and 4): the `tier3` app's object, and the manager's
 * provisioning documents (cfg/net, cfg/node/{node}: section 5.7), into the controller's settings and policy
 * (rdof/t3.h). In Rust (rust/src/t3cfg.rs, the tier3 feature), no allocation; its defaults are the controller's (a
 * host test checks they match).
 */
#ifndef RDOF_TRUNKCFG_H
#define RDOF_TRUNKCFG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rdof/jsonp.h"
#include "rdof/mnctl.h"
#include "rdof/t3.h"

#ifdef __cplusplus
extern "C" {
#endif

struct rdof_plan;

/* tier3.md 3.8's defaults, one carrier (rdof_t3_cfg_default's, without the controller), and the open policy. */
void rdof_t3cfg_default(rdof_t3_cfg_t *cfg, rdof_t3_policy_t *pol);

/* The keys of one object over cfg and pol: those it has, the rest left as they are. Takes the app's keys (system,
   registration, ms, require_registration, refuse_unlisted, private, tg, wide_tg, static_tg, foacsu, timers,
   broadcast, services, auth) and, for cfg/node, a top-level site and area_bits; carriers, rev, at, neighbors and enabled are the
   caller's. path names the object in errors ("apps.site", "cfg/net"). false with err set ("path.key: why"); cfg
   and pol may then be half applied. The ranges are checked once all keys are in (rdof_t3cfg_check). */
bool rdof_t3cfg_apply(const rdof_jdoc_t *doc, int obj, const char *path, rdof_t3_cfg_t *cfg,
                          rdof_t3_policy_t *pol, char *err, size_t cap);

/* The settings' ranges (tier3.md 3.8, the model's NET and SITE bits): false with err set. */
bool rdof_t3cfg_check(const rdof_t3_cfg_t *cfg, char *err, size_t cap);

/* A plan's Tier III unit: the defaults, its app's keys, its carriers (frequencies, chan, the TSCC's first) and the
   site's color code. unit: the Tier III unit's index (-1: the plan's one). false with err set: no Tier III unit, or a key
   refused. */
bool rdof_t3cfg_plan(const struct rdof_plan *p, int unit, rdof_t3_cfg_t *cfg, rdof_t3_policy_t *pol, char *err,
                         size_t cap);

/* Phone calls' line (tier3.md 3.23): the tier3 app's "phone". Text NUL-padded; the three addresses (IPv4, host
   order) are the application's to resolve and fill in. Mirrored by rust/src/t3phline.rs PhoneCfg. */
typedef struct {
    bool on;
    uint8_t codec;    /* the RTP payload type offered first: 0 PCMU, 8 PCMA */
    int8_t vox_dbfs;  /* with vox: the line's level that keys the channel */
    uint8_t calls;    /* calls at once, 1 to RDOF_T3PHONE_CALLS ("max_calls", 1) */
    uint16_t port;         /* the SIP server's (5060) */
    uint16_t sip_port;     /* ours (5060) */
    uint16_t rtp_port;     /* ours, even (40000): the first call's, RTCP the next; each call after it two more */
    uint16_t vocoder_port; /* the vocoder's (2460) */
    uint32_t register_s;
    uint32_t ms; /* a call from the line naming no MS goes to it; 0: the caller dials one, then # */
    uint32_t server_ip, vocoder_ip, local_ip;
    char server[64], domain[64], user[32], auth_user[32], password[64], vocoder[64];
    bool vox; /* the line keys the channel only while it talks (vox_dbfs); false: the call's outbound runs throughout */
} rdof_t3phone_cfg_t;

/* The plan's trunked site's line (unit -1: the plan's one) into o; o->on false when it has none. False with err set:
   a key refused. */
bool rdof_t3cfg_phone(const struct rdof_plan *p, int unit, rdof_t3phone_cfg_t *o, char *err, size_t cap);

/* The manager's provisioning, resolved (rdof/mnctl.h rdof_mn_cfg_site), over cfg and pol: the values it has; its
   timers by name. Neighbors and enabled are the caller's. false with err set (cfg and pol may be half applied: keep a
   copy). */
bool rdof_t3cfg_site(const rdof_mn_site_cfg_t *sc, rdof_t3_cfg_t *cfg, rdof_t3_policy_t *pol, char *err,
                         size_t cap);

/* The plan's Tier III unit, -1 none. */
int rdof_t3cfg_unit(const struct rdof_plan *p);

#ifdef __cplusplus
}
#endif

#endif

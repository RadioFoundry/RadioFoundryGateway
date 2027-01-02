// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Scenario tests: the site and simulated MSs on the slot-exact air (docs/spec/fw/tier3.md section 12, the
//! controller list).

use std::boxed::Box;
use std::vec::Vec;

use crate::t3air::Air;
use crate::t3ms::{self, Ms};
use crate::t3pdu::*;
use crate::t3site::*;

const T0: i64 = 1_793_912_651_000; // 2026-11-05 21:04:11 UTC
const TG: u32 = 9;

fn site_with(f: impl FnOnce(&mut Cfg)) -> Box<Site> {
    let mut c = cfg_default();
    f(&mut c);
    new_site(&c)
}

/// Two carriers: the TSCC on chan 1 LCN 0, payload channels 1, 2 and 3.
fn two_carriers(c: &mut Cfg) {
    c.ncarriers = 2;
    c.carriers[1] = Carrier { tx_hz: 438_600_000, rx_hz: 431_000_000, chan: 2, tscc: 0, enabled: 1 };
}

fn ms(id: u32, tg: &[u32], chans: &[u16]) -> Ms {
    Ms::new(id, tg, chans, id.wrapping_mul(2654435761))
}

#[derive(Default)]
struct Log(Vec<Event>);

impl Log {
    fn f(&mut self) -> impl FnMut(&Event) + '_ {
        |e| self.0.push(*e)
    }
    fn of(&self, ty: u8) -> Vec<Event> {
        self.0.iter().filter(|e| e.r#type == ty).copied().collect()
    }
    fn setups(&self, op: u8) -> Vec<Event> {
        self.of(EV_NET_SETUP).into_iter().filter(|e| e.op == op).collect()
    }
    fn refused(&self, reason: u8) -> bool {
        self.of(EV_ACTIVITY).iter().any(|e| e.kind == ACT_REFUSE && e.reason == reason)
    }
    /// The events the site holds now (between steps).
    fn take<const N: usize>(&mut self, air: &mut Air<N>) -> &Self {
        while let Some(e) = air.site.next_event() {
            self.0.push(e);
        }
        self
    }
}

/// Every MS registers, a little apart.
fn register_all<const N: usize>(air: &mut Air<N>, log: &mut Log) {
    let now = air.now();
    for (i, m) in air.ms.iter_mut().enumerate() {
        m.act(t3ms::DO_REGISTER, 0, 0, 0, now + 100 * i as i64);
    }
    assert!(air.until(20_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)), "registration");
}

fn reg_tg<const N: usize>(air: &mut Air<N>, log: &mut Log, i: usize, tg: u32) {
    let now = air.now();
    air.ms[i].act(t3ms::DO_REGISTER, tg, 0, 0, now);
    let id = air.ms[i].id();
    let ok = air.until(10_000, &mut log.f(), |a| {
        a.site.record(id).is_some_and(|r| r.sub_tg == tg) && a.ms[i].status().registered != 0 && a.ms[i].state() == t3ms::IDLE
    });
    assert!(ok, "subscribe {tg}");
}

fn all_idle<const N: usize>(a: &Air<N>) -> bool {
    a.ms.iter().all(|m| m.state() == t3ms::IDLE)
}

fn all_payload<const N: usize>(a: &Air<N>) -> bool {
    a.ms.iter().all(|m| m.state() == t3ms::PAYLOAD)
}

fn last_aloha<const N: usize>(a: &Air<N>) -> Option<Aloha> {
    (a.last.tscc_dt == DT_CSBK).then(|| Aloha::decode(&a.last.tscc_pdu)).flatten()
}

// ── registration ──

#[test]
fn registration_open() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    reg_tg(&mut air, &mut log, 0, TG);
    let r = air.site.record(1001).unwrap();
    assert_eq!((r.how, r.sub_tg, r.tgs()), (HOW_REGISTER, TG, &[TG][..]));
    assert!(log.of(EV_RECORD).iter().any(|e| e.src == 1001 && e.why == 0));
    assert!(!log.of(EV_NET_SUBS).is_empty());
    let mut subs = [0u32; 8];
    let n = air.site.subs(&mut subs);
    assert_eq!(&subs[..n], &[TG]);
    assert_eq!(air.ms[0].status().registered, 1);
    assert_eq!(air.ms[0].status().last_reason, R_REG_ACCEPTED);

    // deregistration: Reg_Accepted, the record goes
    let now = air.now();
    air.ms[0].act(t3ms::DO_DEREGISTER, 0, 0, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().registered == 0));
    assert!(air.site.record(1001).is_none());
    assert!(log.of(EV_RECORD).iter().any(|e| e.src == 1001 && e.why == 1));
}

/// A registration to another talkgroup moves what the MS listens to: it joins a call on the new one, not the old.
#[test]
fn registration_moves_the_ms() {
    let (old, new) = (TG, TG + 1);
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[old], &[1]), ms(1002, &[old], &[1]), ms(1003, &[old], &[1])], T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 1, new);
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, new, 1500, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "on the new talkgroup's call");
    assert_ne!(air.ms[0].state(), t3ms::PAYLOAD, "not on the old one's");
    assert!(air.until(8000, &mut log.f(), all_idle));
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, old, 1500, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    air.run(1000, &mut log.f());
    assert_ne!(air.ms[1].state(), t3ms::PAYLOAD, "the old talkgroup's call isn't its");
    assert_eq!(air.ms[2].status().heard_src, 1001);

}

/// The web page's view (tier3.md 9.5): a C_RAND heard and its answer on air, in that order; a call's request and
/// grant; what each MS is doing (Site::radio_view).
#[test]
fn heard_answered_and_radio_view() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    reg_tg(&mut air, &mut log, 0, TG);
    reg_tg(&mut air, &mut log, 1, TG);
    let acts = log.of(EV_ACTIVITY);
    let at = |k: u8| acts.iter().position(|e| e.kind == k && e.src == 1001).expect("an event");
    let (h, a) = (acts[at(ACT_HEARD)], acts[at(ACT_ANSWER)]);
    assert_eq!((h.svc, h.why & SO_REG, h.dst, h.op, h.reason), (SK_REG, SO_REG, TG, HEARD_ANSWERED, 0));
    assert_eq!((a.op, a.reason, a.dst), (OP_ACKD, R_REG_ACCEPTED, REGI));
    assert!(a.r#ref > 0 && a.r#ref < 2 * u32::from(nwait_frames(6)), "answered after {} slots", a.r#ref);
    assert!(at(ACT_HEARD) < at(ACT_REG) && at(ACT_REG) < at(ACT_ANSWER));

    let view = |s: &Site, id: u32| (0..REGS).find_map(|i| s.radio_view(i).filter(|v| v.rec.id == id)).expect("listed");
    let v = view(air.site, 1001);
    assert_eq!((v.role, v.ch, v.rec.sub_tg, v.reg_ms > T0), (ROLE_IDLE, -1, TG, true));
    let i = (0..REGS).find(|&i| air.site.radio_view(i).is_some_and(|v| v.rec.id == 1001)).unwrap();
    assert_eq!(air.site.reg_heard(i), Some(v.rec.at_ms));

    let now = air.now();
    air.ms[1].act(t3ms::DO_GROUP, TG, 3000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[1].state() == t3ms::PAYLOAD));
    air.run(600, &mut log.f());
    let acts = log.of(EV_ACTIVITY);
    let rq = acts.iter().find(|e| e.kind == ACT_HEARD && e.src == 1002 && e.svc == SK_TG_VOICE).expect("call heard");
    assert_eq!((rq.dst, rq.op), (TG, HEARD_ANSWERED));
    let g = acts.iter().find(|e| e.kind == ACT_GRANT && e.src == 1002).expect("granted");
    let (talker, member) = (view(air.site, 1002), view(air.site, 1001));
    assert_eq!((talker.role, talker.ch as u8, talker.peer, talker.group), (ROLE_TALKING, g.ch, TG, true));
    assert_eq!((member.role, member.ch as u8, member.peer), (ROLE_GROUP, g.ch, TG));
}

/// A registration for another system's C_SYScode is discarded: heard, unanswered, and why.
#[test]
fn heard_other_system() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    air.run(300, &mut log.f());
    let other = u32::from(SysCode { model: MODEL_SMALL, net: 2, site: 3, par: 3 }.encode());
    let r = Rand { service_options: SO_REG, service_kind: SK_REG, target: other, source: 1234567, ..Rand::default() };
    air.site.rx_pdu(0, DT_CSBK, &r.encode());
    log.take(&mut air);
    air.run(600, &mut log.f());
    let acts = log.of(EV_ACTIVITY);
    let h = acts.iter().find(|e| e.kind == ACT_HEARD && e.src == 1234567).expect("heard");
    assert_eq!((h.op, h.reason, h.dst), (HEARD_NONE, HEARD_OTHER_SYSTEM, other));
    assert!(!acts.iter().any(|e| e.kind == ACT_ANSWER && e.src == 1234567));
    assert!(air.site.record(1234567).is_none());
}

#[test]
fn registration_listed_and_denied() {
    let mut s = site_with(|_| {});
    let mut p = Policy::default_open();
    p.open = 0;
    p.ms = IdSet::of(&[(1000, 1009)]);
    s.policy_set(&p);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(2001, &[TG], &[1])], T0);
    let now = air.now();
    air.ms[0].act(t3ms::DO_REGISTER, 0, 0, 0, now);
    air.ms[1].act(t3ms::DO_REGISTER, 0, 0, 0, now + 200);
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].status().registered == 1 && a.ms[1].status().last_reason != 0));
    assert_eq!(air.ms[1].status().last_reason, R_REG_DENIED);
    assert!(air.site.record(2001).is_none());

    // refuse_unlisted: Reg_Refused instead
    p.refuse_unlisted = 1;
    air.site.policy_set(&p);
    let now = air.now();
    air.ms[1].act(t3ms::DO_REGISTER, 0, 0, 0, now);
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[1].status().last_reason == R_REG_REFUSED));
    assert!(log.of(EV_ACTIVITY).iter().any(|e| e.kind == ACT_REG && e.op == REG_DENY && e.src == 2001));
    assert!(log.of(EV_ACTIVITY).iter().any(|e| e.kind == ACT_REG && e.op == REG_REFUSE && e.src == 2001));
}

#[test]
fn calls_need_registration_when_the_site_says_so() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().last_reason != 0));
    assert_eq!(air.ms[0].status().last_reason, R_MS_NOT_REGISTERED);

    // without the Reg flag: an implicit registration, and the call goes
    let mut s = site_with(|c| c.reg_required = 0);
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let r = air.site.record(1001).unwrap();
    assert_eq!((r.how, r.tgs()), (HOW_CALL, &[TG][..]));
}

#[test]
fn collisions_and_backoff() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mss: [Ms; 12] = core::array::from_fn(|i| ms(1001 + i as u32, &[TG], &[1]));
    let mut air = Air::new(&mut s, mss, T0);
    air.run(500, &mut log.f());
    let now = air.now();
    for m in air.ms.iter_mut() {
        m.act(t3ms::DO_REGISTER, 0, 0, 0, now); // all at once
    }
    let mut max_backoff = 0;
    let ok = air.until(30_000, &mut log.f(), |a| {
        if let Some(x) = last_aloha(a) {
            max_backoff = max_backoff.max(x.backoff);
        }
        a.ms.iter().all(|m| m.status().registered != 0)
    });
    let n = air.ms.iter().filter(|m| m.status().registered != 0).count();
    assert!(ok, "registered: {n}");
    assert!(air.collisions > 0);
    assert!(max_backoff > 3, "{max_backoff}");
    assert_eq!(air.site.status().collisions, air.collisions);
    assert_eq!(air.site.status().regs, 12);
}

#[test]
fn backoff_rises_with_load() {
    let mut s = site_with(|_| {});
    let a0 = (0..10).map(|k| s.slot(k, T0 + k * 30)).find(|o| o.tscc_dt == DT_CSBK && Aloha::decode(&o.tscc_pdu).is_some());
    assert_eq!(Aloha::decode(&a0.unwrap().tscc_pdu).unwrap().backoff, 3);
    for _ in 0..10 {
        s.rx_bad(s.tscc_ch());
    }
    let mut max = 0;
    for k in 10..30 {
        let o = s.slot(k, T0 + k * 30);
        if let Some(a) = (o.tscc_dt == DT_CSBK).then(|| Aloha::decode(&o.tscc_pdu)).flatten() {
            max = max.max(a.backoff);
        }
    }
    assert_eq!(max, 8);
    // 2 s later the load has gone
    let o = (100..110)
        .map(|k| s.slot(k, T0 + 3000 + k * 30))
        .find(|o| o.tscc_dt == DT_CSBK && Aloha::decode(&o.tscc_pdu).is_some());
    assert_eq!(Aloha::decode(&o.unwrap().tscc_pdu).unwrap().backoff, 3);
}

// ── group calls ──

#[test]
fn group_call_hang_and_clear() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    assert!(air.until(5000, &mut log.f(), all_payload));
    let open = log.of(EV_CH_OPEN);
    assert_eq!(open.len(), 1);
    assert_eq!((open[0].ch, open[0].chan, open[0].lcn, open[0].src, open[0].dst), (1, 1, 1, 1001, TG));
    assert_eq!(open[0].flags & (F_GROUP | F_NET), F_GROUP);
    air.run(1000, &mut log.f());
    assert_eq!(air.site.status().ch[1].r#use, USE_CALL);
    assert_eq!(air.ms[1].status().heard_src, 1001);
    // talk 2 s, hang 3 s, then P_CLEAR takes them all back
    assert!(air.until(8000, &mut log.f(), all_idle));
    air.run(600, &mut log.f()); // the rest of the P_CLEARs
    let close = log.of(EV_CH_CLOSE);
    assert_eq!((close.len(), close[0].why), (1, CLOSE_HANG));
    assert_eq!(air.ms[0].status().calls_done, 1);
    assert!(air.ms.iter().all(|m| m.status().clears == 1));
    assert_eq!(air.site.status().ch[1].r#use, USE_IDLE);
    // the call's talkgroup went into the caller's record
    assert_eq!(air.site.record(1001).unwrap().tgs(), &[TG]);
}

#[test]
fn called_talkgroups_leave_the_network() {
    // a talkgroup a radio called stays carried for CALLED_MS after the call; its subscription as long as it lasts
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG + 1], &[1])], T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 0, TG);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG + 1, 1000, 0, now);
    assert!(air.until(8000, &mut log.f(), all_payload));
    assert!(air.until(10_000, &mut log.f(), all_idle));
    let subs = |a: &Air<2>| {
        let mut t = [0u32; 8];
        let n = a.site.subs(&mut t);
        let mut v = t[..n].to_vec();
        v.sort_unstable();
        v
    };
    assert_eq!(subs(&air), [TG, TG + 1]);
    assert_eq!(air.site.record(1001).unwrap().tgs(), &[TG + 1, TG]);
    air.run(CALLED_MS + 1000, &mut log.f());
    assert_eq!(subs(&air), [TG]);
    // the record still has it (a roaming radio's talkgroups), only the network no longer carries it
    assert_eq!(air.site.record(1001).unwrap().tgs(), &[TG + 1, TG]);
}

#[test]
fn group_queue_and_grant_on_release() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 3000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 600);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].status().last_reason == R_QUEUED));
    assert_eq!(air.ms[1].state(), t3ms::WAITING);
    assert_eq!(air.site.status().queue, 1);
    // A's call ends (talk, hang, clear): B gets the channel
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    let opens = log.of(EV_CH_OPEN);
    assert_eq!(opens.iter().map(|e| e.dst).collect::<Vec<_>>(), [TG, 10]);
    let q = log.of(EV_ACTIVITY).into_iter().filter(|e| e.kind == ACT_QUEUE && e.src == 1002).collect::<Vec<_>>();
    // in, then out, both naming a talkgroup (mqtt-net's "group": true)
    let got = q.iter().map(|e| (e.op, e.dst, e.flags & F_GROUP)).collect::<Vec<_>>();
    assert_eq!(got, [(QUEUE_IN, 10, F_GROUP), (QUEUE_OUT, 10, F_GROUP)]);
    assert_eq!(air.site.status().queued, 1);
}

#[test]
fn queue_expires_with_sysbusy() {
    let mut s = site_with(|c| c.queue_ms = 2000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 8000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 600);
    assert!(air.until(6000, &mut log.f(), |a| a.ms[1].status().last_reason == R_SYSBUSY));
    assert!(log.of(EV_ACTIVITY).iter().any(|e| e.kind == ACT_QUEUE && e.op == QUEUE_DROP));
}

/// A full queue (queue_max 1, 6.6.10, 6.2.1.1.2): the C_ALOHA's Service Function says registration only, so a
/// conforming MS holds its call request; one that sends it anyway gets C_NACKD(SYSbusy) at once, not a place in the
/// queue; a network group call isn't queued either (dropped, congestion). When the queue empties the Service Function
/// is 0 again and the held request goes.
#[test]
fn full_queue_refuses_and_holds() {
    let mut s = site_with(|c| c.queue_max = 1);
    s.set_link(true);
    let mut log = Log::default();
    let tgs = [TG, 10, 11, 12, 13];
    let mut air: Air<5> = Air::new(&mut s, core::array::from_fn(|i| ms(1001 + i as u32, &[tgs[i]], &[1])), T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 4, 13);
    assert_eq!(air.ms[2].service_function(), 0);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 6000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 600);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].status().last_reason == R_QUEUED));
    assert!(air.until(1000, &mut log.f(), |a| a.ms[2].service_function() == 3), "registration only");
    // C holds; D (ignoring the Service Function) is refused at once
    air.ms[3].set_any_service(true);
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 11, 1000, 0, now);
    air.ms[3].act(t3ms::DO_GROUP, 12, 1000, 0, now);
    assert!(air.until(1500, &mut log.f(), |a| a.ms[3].status().last_reason == R_SYSBUSY), "D refused");
    assert_eq!((air.ms[2].state(), air.ms[2].status().calls_failed), (t3ms::ACCESS, 0), "C holds its request");
    assert_eq!(air.site.status().queue, 1);
    let drop = log.of(EV_ACTIVITY).into_iter().find(|e| e.kind == ACT_QUEUE && e.src == 1004).expect("D's drop");
    assert_eq!((drop.op, drop.reason), (QUEUE_DROP, R_SYSBUSY));
    // a network call to TG 13: not queued
    let now = air.now();
    air.site.net_group_in(77, 5555, 13, 0, now);
    assert!(log.take(&mut air).of(EV_NET_DROP).iter().any(|e| e.stream == 77 && e.why == WHY_CONGESTION));
    assert!(!log.of(EV_ACTIVITY).iter().any(|e| e.kind == ACT_QUEUE && e.src == 5555));
    // A's call ends: B gets the channel, the Aloha invites calls again, C's request goes and is served in turn
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    assert!(air.until(2000, &mut log.f(), |a| a.ms[2].service_function() == 0));
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD), "C served");
    assert_eq!(air.ms[2].status().calls_failed, 0);
}

#[test]
fn emergency_goes_first_in_the_queue() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1]), ms(1003, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 500);
    air.ms[2].act(t3ms::DO_GROUP, 11, 1000, t3ms::F_EMERGENCY, now + 1000);
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD));
    let opens = log.of(EV_CH_OPEN);
    assert_eq!(opens.iter().map(|e| e.dst).collect::<Vec<_>>(), [TG, 11]);
    assert!(opens[1].flags & F_EMERGENCY != 0);
}

#[test]
fn talkgroup_priority_in_the_queue() {
    // cfg/tg's priority: tg 11 (priority 2) asked after tg 10 and still gets the channel first
    let mut s = site_with(|_| {});
    s.set_tg_policy(11, Some(&TgPolicy { tg: 11, hang_ms: 0, priority: 2, pad: [0; 3] }));
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1]), ms(1003, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 500);
    air.ms[2].act(t3ms::DO_GROUP, 11, 1000, 0, now + 1000);
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD));
    let opens = log.of(EV_CH_OPEN);
    assert_eq!(opens.iter().map(|e| e.dst).collect::<Vec<_>>(), [TG, 11]);
}

#[test]
fn talkgroup_hang() {
    // cfg/tg's hang: tg 9 hangs 6 s, not the site's 3 s; removed, the site's again
    let mut s = site_with(|_| {});
    s.set_tg_policy(TG, Some(&TgPolicy { tg: TG, hang_ms: 6000, priority: 0, pad: [0; 3] }));
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), all_payload));
    let t_open = air.now();
    assert!(air.until(15_000, &mut log.f(), all_idle));
    let held = air.now() - t_open;
    assert!((6500..8500).contains(&held), "held {held} ms");
    air.site.set_tg_policy(TG, None);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), all_payload));
    let t_open = air.now();
    assert!(air.until(15_000, &mut log.f(), all_idle));
    let held = air.now() - t_open;
    assert!((3500..5500).contains(&held), "held {held} ms");
}

#[test]
fn late_entry_grant_repeats() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 8000, 0, now);
    // B is busy registering again while the grant goes out, then joins from a Late_Entry repeat
    air.ms[1].act(t3ms::DO_REGISTER, 0, 0, 0, now);
    let mut late = 0;
    let ok = air.until(6000, &mut log.f(), |a| {
        if a.last.tscc_dt == DT_CSBK && Grant::decode(&a.last.tscc_pdu).is_some_and(|g| g.late_entry) {
            late += 1;
        }
        a.ms[1].state() == t3ms::PAYLOAD && late > 0
    });
    assert!(ok, "late {late}, B state {}", air.ms[1].state());
    // they repeat every grant_every_s while the call lasts
    let mut late = 0;
    air.until(4000, &mut log.f(), |a| {
        if a.last.tscc_dt == DT_CSBK && Grant::decode(&a.last.tscc_pdu).is_some_and(|g| g.late_entry && g.target == TG) {
            late += 1;
        }
        false
    });
    assert!((3..=4).contains(&late), "{late}");
}

/// 6.6.2.4.2: CallTimer_Parms with the time the call has left goes just before a Late_Entry grant, the site's own
/// right after, so a late entrant's call timer ends with the call's, and the others' (6.6.2.3.2.9 c).
#[test]
fn late_entrants_timer_ends_with_the_call() {
    let mut s = site_with(|c| {
        c.call_ms = 20_000;
        c.hang_ms = 30_000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(12_000, &mut log.f(), |a| a.ms[1].bcasts(BC_CALL_TIMERS) > 0), "B has the site's timers");
    air.off = 2; // B away while the call starts
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 4000, 0, now);
    air.run(8000, &mut log.f());
    air.off = 0;
    let mut tscc: Vec<[u8; 10]> = Vec::new();
    while air.now() < now + 15_000 {
        air.step(&mut log.f());
        if (air.k - 1) & 1 == 0 && air.last.tscc_dt == DT_CSBK {
            tscc.push(air.last.tscc_pdu);
        }
    }
    assert_eq!(air.ms[1].state(), t3ms::PAYLOAD, "B joined late");
    let timers = |p: &[u8; 10]| Bcast::decode(p).filter(|b| b.ann == BC_CALL_TIMERS).map(|b| call_timers_of(&b)[2]);
    let not_aloha = |p: &&[u8; 10]| opcode(p) != OP_ALOHA;
    // a repeat every LE_TIMERS_EVERY_MS goes between the time left (rounded up) and the site's own; the rest alone
    let late: Vec<usize> =
        (1..tscc.len()).filter(|&i| Grant::decode(&tscc[i]).is_some_and(|g| g.late_entry)).collect();
    let paired: Vec<(u32, Option<u32>)> = late
        .iter()
        .filter_map(|&i| {
            // (the site's own periodic one may come just before a grant too)
            let before = tscc[..i].iter().rev().find(not_aloha).and_then(timers).flatten().filter(|&s| s != 20)?;
            Some((before, tscc[i + 1..].iter().find(not_aloha).and_then(timers).flatten()))
        })
        .collect();
    assert!(late.len() > paired.len(), "{} repeats, {} paired", late.len(), paired.len());
    assert!(matches!(paired[..], [(s, Some(20))] if (6..=12).contains(&s)), "{paired:?}");
    // and the site's own once more a second later (TSCC blocks are 60 ms apart), for an idle MS that missed the one
    // after the grant in a fade
    let own = |p: &[u8; 10]| timers(p).flatten() == Some(20);
    let i = (1..tscc.len())
        .find(|&i| own(&tscc[i]) && Grant::decode(&tscc[i - 1]).is_some_and(|g| g.late_entry))
        .expect("the pair's own");
    let again = tscc[i + 1..].iter().position(|p| own(p)).map(|n| (n + 1) * 60);
    assert!(again.is_some_and(|ms| (900..2000).contains(&ms)), "the site's own again after {again:?} ms");
    // both leave when the call's timer runs out (not the hang)
    assert!(air.until(12_000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
    let t = air.now() - now;
    assert!((18_500..21_000).contains(&t), "left at {t} ms");
    // B's timer (the time left, rounded up) doesn't end before the call's: the site's P_CLEAR ends B's call, never
    // B's P_MAINT the others'
    assert!(log.of(EV_CH_CLOSE).iter().all(|e| e.why == CLOSE_TIMER), "{:?}", log.of(EV_CH_CLOSE));
}

/// 6.6.2.4.1: the TSCC may send Late_Entry grants "at intervals while the call is active"; the call holds its payload
/// channel through TV_Hangtime (6.6.2, quasi-transmission trunking), so the repeats go on in the hang time (the
/// captured site sends them up to P_CLEAR). None once the call is cleared. A member talking in the hang time is the
/// same call.
#[test]
fn grant_repeats_through_hang_time() {
    let mut s = site_with(|c| c.hang_ms = 6000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_CALL), "A talks");
    assert!(air.until(4000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_HANG), "hang time");
    let late_entry = |a: &Air<3>| {
        a.last.tscc_dt == DT_CSBK && Grant::decode(&a.last.tscc_pdu).is_some_and(|g| g.late_entry && g.target == TG)
    };
    let mut late = 0;
    air.until(3000, &mut log.f(), |a| {
        late += late_entry(a) as u32;
        false
    });
    assert_eq!(air.site.status().ch[1].r#use, USE_HANG, "still in hang time");
    assert!(late >= 2, "Late_Entry repeats in hang time (every 1.2 s): {late}");
    // C (on the TSCC, the talkgroup not in its list) talks to it in hang time: the same call, the repeats go on
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, TG, 4000, 0, now);
    let mut late = 0;
    let mut hang_held = true;
    air.until(4000, &mut log.f(), |a| {
        hang_held &= a.site.status().ch[1].r#use != USE_CLEAR;
        late += late_entry(a) as u32;
        false
    });
    assert!(hang_held, "C talked in A's hang time, the same call");
    assert!(late >= 2, "repeats with the next talker: {late}");
    // the hang runs out: P_CLEAR, and no repeat after it
    assert!(air.until(15_000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_CLEAR), "cleared");
    let mut late = 0;
    air.until(3000, &mut log.f(), |a| {
        late += late_entry(a) as u32;
        false
    });
    assert_eq!(late, 0, "no Late_Entry grant after P_CLEAR");
}

#[test]
fn call_timer() {
    let mut s = site_with(|c| c.call_ms = 3000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 20_000, 0, now);
    air.run(6000, &mut log.f());
    let close = log.of(EV_CH_CLOSE);
    assert_eq!((close.len(), close[0].why), (1, CLOSE_TIMER));
    assert_eq!(air.ms[0].state(), t3ms::IDLE);
    // the CallTimer_Parms gave it the same timer: it ended its over and left on its own (6.6.2.3.2.9 c)
    assert_eq!(air.ms[0].timeouts(), 1);
}

#[test]
fn two_carriers_three_calls() {
    let mut s = site_with(two_carriers);
    let mut log = Log::default();
    let c = [1u16, 2];
    let mut air =
        Air::new(&mut s, [ms(1001, &[9], &c), ms(1002, &[10], &c), ms(1003, &[11], &c), ms(1004, &[12], &c)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    for (i, tg) in [9u32, 10, 11, 12].iter().enumerate() {
        air.ms[i].act(t3ms::DO_GROUP, *tg, 6000, 0, now + 200 * i as i64);
    }
    assert!(air.until(5000, &mut log.f(), |a| a.ms[3].status().last_reason == R_QUEUED));
    let mut chs: Vec<_> = log.of(EV_CH_OPEN).iter().map(|e| (e.ch, e.chan, e.lcn)).collect();
    chs.sort();
    assert_eq!(chs, [(1, 1, 1), (2, 2, 0), (3, 2, 1)]);
    assert!(air.ms[..3].iter().all(|m| m.state() == t3ms::PAYLOAD));
}

// ── individual calls ──

/// P_AHOY on a voice payload channel in the hang time (t3pcheck.rs): the radio check of a party (6.6.2.3.1.1,
/// table 6.42) and of the talkgroup (table 6.43: the members' P_ACKUs collide, the burst counts), the selective clear
/// of one MS (6.6.2.3.1.8, table 6.44: it answers and leaves, the call goes on) and of the talkgroup (table 6.45:
/// they leave, the call clears).
#[test]
fn payload_radio_check_and_selective_clear() {
    let mut s = site_with(|c| c.hang_ms = 10_000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let said = |log: &Log, t: &str| log.of(EV_LOG).iter().any(|e| e.text().contains(t));
    let wait = |air: &mut Air<3>, log: &mut Log, t: &str| {
        for _ in 0..80 {
            if said(log, t) {
                return;
            }
            air.run(100, &mut log.f());
        }
        panic!("no \"{t}\"");
    };
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1500, 0, now);
    assert!(air.until(5000, &mut log.f(), all_payload));
    assert!(air.site.command("radio_check", 1001, 0), "the caller, on the payload channel");
    assert!(!air.site.command("radio_check", TG, 1), "one at a time");
    wait(&mut air, &mut log, "radio check of 1001 on payload: answered");
    assert_eq!(air.ms[0].payload_ahoys(), (1, 0));
    assert_eq!(air.site.status().ch[1].r#use, USE_HANG, "sent in the hang time, not over the talker");
    assert!(air.site.command("radio_check", TG, 1));
    wait(&mut air, &mut log, &format!("radio check of TG {TG} on payload: answers collided"));
    assert!(air.ms.iter().all(|m| m.payload_ahoys().0 >= 1));
    assert!(air.site.command("clear_ms", 1001, 0));
    wait(&mut air, &mut log, "selective clear of 1001 on payload: answered");
    air.run(200, &mut log.f());
    assert_eq!((air.ms[0].state(), air.ms[0].payload_ahoys().1), (t3ms::IDLE, 1));
    assert!(air.ms[1..].iter().all(|m| m.state() == t3ms::PAYLOAD), "the call goes on for the others");
    assert!(log.of(EV_CH_CLOSE).is_empty());
    assert!(air.site.command("clear_ms", TG, 1));
    wait(&mut air, &mut log, &format!("selective clear of TG {TG} on payload: answers collided"));
    assert!(air.until(3000, &mut log.f(), all_idle));
    air.run(600, &mut log.f());
    assert!(air.ms.iter().all(|m| m.payload_ahoys().1 == 1));
    assert_eq!(log.of(EV_CH_CLOSE)[0].why, CLOSE_CMD);
    // no call: a selective clear is refused, a radio check goes on the TSCC (6.4.12)
    assert!(!air.site.command("clear_ms", 1002, 0));
    assert!(air.site.command("radio_check", 1002, 0));
    wait(&mut air, &mut log, "radio check of 1002: answered");
    assert_eq!(air.ms[1].radio_checks(), 1);
}

#[test]
fn individual_oacsu() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 2000, 0, now);
    assert!(air.until(5000, &mut log.f(), all_payload));
    assert_eq!(air.ms[1].status().ahoys, 1);
    let open = log.of(EV_CH_OPEN);
    assert_eq!((open[0].src, open[0].dst, open[0].flags & F_GROUP), (1001, 1002, 0));
    // the caller ends with P_MAINT: the channel clears at once, no hang
    assert!(air.until(4000, &mut log.f(), all_idle));
    air.run(600, &mut log.f());
    assert_eq!(log.of(EV_CH_CLOSE)[0].why, CLOSE_DISCON);
    assert_eq!(air.ms[0].status().calls_done, 1);
}

#[test]
fn individual_foacsu() {
    let mut s = site_with(|c| c.foacsu = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    air.ms[1].set_answer(t3ms::ANSWER_FOACSU, 1500);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().last_reason == R_MS_ALERTING));
    assert_eq!(air.ms[0].state(), t3ms::WAITING);
    assert!(air.until(5000, &mut log.f(), all_payload));
    assert!(air.now() - now >= 1500);
    assert!(air.until(5000, &mut log.f(), all_idle));
    assert_eq!(air.ms[0].status().calls_done, 1);
}

#[test]
fn individual_refused_busy_and_no_answer() {
    for (answer, reason) in
        [(t3ms::ANSWER_REFUSE, R_RECIPIENT_REFUSED), (t3ms::ANSWER_BUSY, R_EQUIP_BUSY), (t3ms::ANSWER_SILENT, R_MSAWAY)]
    {
        let mut s = site_with(|_| {});
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
        air.ms[1].set_answer(answer, 0);
        register_all(&mut air, &mut log);
        let now = air.now();
        air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
        assert!(air.until(8000, &mut log.f(), |a| a.ms[0].status().calls_failed == 1), "answer {answer}");
        assert_eq!(air.ms[0].status().last_reason, reason, "answer {answer}");
        let tries = if answer == t3ms::ANSWER_SILENT { 3 } else { 1 };
        assert_eq!(air.ms[1].status().ahoys, tries);
        assert!(log.of(EV_CH_OPEN).is_empty());
    }
}

#[test]
fn called_party_busy() {
    let mut s = site_with(two_carriers);
    let mut log = Log::default();
    let c = [1u16, 2];
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &c), ms(1002, &[TG], &c), ms(1003, &[TG], &c)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 5000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    let now = air.now();
    air.ms[2].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[2].status().calls_failed == 1));
    assert_eq!(air.ms[2].status().last_reason, R_CALLED_PARTY_BUSY);
}

#[test]
fn cancel_while_alerting() {
    let mut s = site_with(|c| c.foacsu = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    air.ms[1].set_answer(t3ms::ANSWER_FOACSU, 8000);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
    air.ms[0].act(t3ms::DO_CANCEL, 1002, 0, 0, now + 2500);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE
        && a.ms[0].status().last_reason == R_MESSAGE_ACCEPTED));
    // the called MS was told (C_AHOY cancel): it never answers, no channel opens
    air.run(10_000, &mut log.f());
    assert!(log.of(EV_CH_OPEN).is_empty());
    assert_eq!(air.ms[1].status().grants, 0);
}

#[test]
fn not_supported() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, PSTNI, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().calls_failed == 1));
    assert_eq!(air.ms[0].status().last_reason, R_NOT_SUPPORTED);
    // a service the site doesn't offer (a status message)
    let r = Rand { service_kind: 0b1011, target: 1002, source: 1001, ..Default::default() };
    let ch = air.site.tscc_ch();
    air.site.rx_pdu(ch, DT_CSBK, &r.encode());
    assert!(air.until(500, &mut log.f(), |a| a.last.tscc_dt == DT_CSBK
        && Ack::decode(&a.last.tscc_pdu).is_some_and(|k| k.reason == R_NOT_SUPPORTED && k.target == 1001)));
    assert!(log.refused(R_NOT_SUPPORTED));
}

// ── the network ──

#[test]
fn network_group_in_and_out() {
    let mut s = site_with(|_| {});
    let mut p = Policy::default_open();
    p.wide_tg = IdSet::of(&[(TG, TG)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 1, TG);

    // in: a stream for a talkgroup an MS here needs opens a channel, already talking
    let now = air.now();
    air.site.net_group_in(77, 5555, TG, 0, now);
    assert!(air.until(3000, &mut log.f(), all_payload));
    let open = log.of(EV_CH_OPEN);
    assert_eq!((open[0].stream, open[0].src, open[0].dst), (77, 5555, TG));
    assert_eq!(open[0].flags & (F_NET | F_GROUP), F_NET | F_GROUP);
    assert_eq!(air.site.status().ch[1].r#use, USE_CALL);
    air.site.net_end_in(77);
    assert!(air.until(5000, &mut log.f(), all_idle));
    // a talkgroup no one here needs: dropped
    let now = air.now();
    air.site.net_group_in(78, 5555, 4000, 0, now);
    assert!(log.take(&mut air).of(EV_NET_DROP).iter().any(|e| e.stream == 78 && e.why == WHY_NOT_FOUND));

    // out: a local call on a wide talkgroup is marked wide (the caller sends it on)
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let open = *log.of(EV_CH_OPEN).last().unwrap();
    assert_eq!((open.src, open.stream, open.flags & (F_WIDE | F_NET)), (1001, 0, F_WIDE));

    // network voice during local talk is refused; after it, it joins the call
    air.run(500, &mut log.f());
    let now = air.now();
    air.site.net_group_in(79, 5555, TG, 0, now);
    assert!(log.take(&mut air).of(EV_NET_DROP).iter().any(|e| e.stream == 79 && e.why == WHY_BUSY));
    air.run(1500, &mut log.f()); // the talker stopped: hang time
    let now = air.now();
    air.site.net_group_in(80, 5556, TG, 0, now);
    assert!(log.take(&mut air).of(EV_CH_STREAM).iter().any(|e| e.stream == 80 && e.src == 5556));
}

/// The composite TSCC with a call from the network (one carrier, as on day 1): TS2 busy with a local call on TG 8,
/// a stream for TG arrives. It opens on the TSCC's own slot (3.19: any call that finds no payload channel free),
/// B, a member, follows it there, and when the stream ends and the call clears the TSCC is back.
#[test]
fn network_group_on_composite_tscc() {
    let mut s = site_with(|c| c.composite = 1);
    let mut p = Policy::default_open();
    p.wide_tg = IdSet::of(&[(TG, TG)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[8], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 1, TG);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 8, 20_000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[0].status().ch == 1));
    let now = air.now();
    air.site.net_group_in(77, 5555, TG, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "B follows the network call");
    assert_eq!(air.ms[1].status().ch, 0, "on the TSCC's slot");
    let open = *log.of(EV_CH_OPEN).iter().find(|e| e.stream == 77).expect("opened");
    assert_eq!((open.ch, open.src, open.dst), (0, 5555, TG));
    assert!(air.until(1000, &mut log.f(), |a| a.site.tscc_payload()));
    air.site.net_end_in(77);
    assert!(air.until(8000, &mut log.f(), |a| !a.site.tscc_payload() && a.ms[1].state() == t3ms::IDLE), "TSCC back");
    assert_eq!(air.ms[0].state(), t3ms::PAYLOAD, "A's call on TS2 goes on");
}

/// The same from the BrandMeister login: it doesn't take the TSCC's slot unless composite_brandmeister allows it (a
/// busy talkgroup's overs could hold the TSCC for minutes, with no Aloha, access or registration meanwhile); it waits
/// for a payload channel and the TSCC stays the control channel.
#[test]
fn brandmeister_group_on_composite_tscc() {
    for allow in [false, true] {
        let mut s = site_with(|c| {
            c.composite = 1;
            c.composite_bm = allow as u8;
        });
        let mut p = Policy::default_open();
        p.wide_tg = IdSet::of(&[(TG, TG)]);
        s.policy_set(&p);
        s.set_link(true);
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[8], &[1]), ms(1002, &[TG], &[1])], T0);
        register_all(&mut air, &mut log);
        reg_tg(&mut air, &mut log, 1, TG);
        let now = air.now();
        air.ms[0].act(t3ms::DO_GROUP, 8, 20_000, 0, now);
        assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[0].status().ch == 1));
        let now = air.now();
        air.site.net_group_in(77, 5555, TG, F_FROM_BM, now);
        let follows = air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD);
        assert_eq!(follows, allow, "B follows it on the TSCC's slot only when allowed");
        assert_eq!(log.of(EV_CH_OPEN).iter().any(|e| e.stream == 77 && e.ch == 0), allow);
        assert_eq!(air.ms[0].state(), t3ms::PAYLOAD, "A's call on TS2 goes on");
    }
}

/// Nor does a call from the BrandMeister login join a call on its talkgroup already on the TSCC's slot (one from the
/// air, lent the slot with the payload channel busy): its over is dropped, unless composite_brandmeister allows it.
#[test]
fn brandmeister_group_joins_tscc_slot_call_only_when_allowed() {
    for allow in [false, true] {
        let mut s = site_with(|c| {
            c.composite = 1;
            c.composite_bm = allow as u8;
        });
        let mut p = Policy::default_open();
        p.wide_tg = IdSet::of(&[(TG, TG)]);
        s.policy_set(&p);
        s.set_link(true);
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[8], &[1]), ms(1002, &[TG], &[1])], T0);
        register_all(&mut air, &mut log);
        reg_tg(&mut air, &mut log, 1, TG);
        let now = air.now();
        air.ms[0].act(t3ms::DO_GROUP, 8, 20_000, 0, now);
        assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[0].status().ch == 1));
        let now = air.now();
        air.ms[1].act(t3ms::DO_GROUP, TG, 1000, 0, now);
        assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD && a.ms[1].status().ch == 0));
        air.until(1300, &mut log.f(), |_| false); // its over ends: the slot in hang
        assert!(air.site.tscc_payload(), "the TSCC's slot still lent");
        let now = air.now();
        air.site.net_group_in(78, 5555, TG, F_FROM_BM, now);
        air.until(300, &mut log.f(), |_| false);
        let joined = log.of(EV_CH_STREAM).iter().any(|e| e.stream == 78);
        assert_eq!(joined, allow, "the master's over joins the TSCC slot's call only when allowed");
    }
}

/// A network group call with no channel free waits `net_queue_s` (2 s) in the queue, then is dropped (congestion,
/// SYSbusy in the queue event); with net_queue_s 0 it's dropped at once. A static talkgroup is carried with no member
/// here (tier3.md 3.14); one nobody wants isn't.
#[test]
fn network_group_wait_drop_and_static() {
    for wait in [true, false] {
        let mut s = site_with(|c| c.net_queue_ms = if wait { 2000 } else { 0 });
        let mut p = Policy::default_open();
        p.wide_tg = IdSet::of(&[(TG, TG), (30, 31)]);
        p.static_tg = IdSet::of(&[(30, 30)]);
        s.policy_set(&p);
        s.set_link(true);
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[8], &[1]), ms(1002, &[TG], &[1])], T0);
        register_all(&mut air, &mut log);
        reg_tg(&mut air, &mut log, 1, TG);
        let now = air.now();
        air.ms[0].act(t3ms::DO_GROUP, 8, 4000, 0, now);
        assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "A on TS2");
        let now = air.now();
        air.site.net_group_in(77, 5555, TG, 0, now);
        let dropped = |l: &Log| l.of(EV_NET_DROP).iter().any(|e| e.stream == 77 && e.why == WHY_CONGESTION);
        let queued =
            |l: &Log| l.of(EV_ACTIVITY).iter().any(|e| e.kind == ACT_QUEUE && e.op == QUEUE_IN && e.src == 5555);
        if wait {
            assert!(queued(log.take(&mut air)) && !dropped(&log), "queued");
            air.run(1800, &mut log.f());
            assert!(!dropped(&log), "still waiting at 1.8 s");
            air.run(400, &mut log.f());
            assert!(dropped(&log), "dropped at 2 s");
            let d = log.of(EV_ACTIVITY).into_iter().find(|e| e.kind == ACT_QUEUE && e.op == QUEUE_DROP).expect("drop");
            assert_eq!((d.src, d.dst, d.reason), (5555, TG, R_SYSBUSY));
        } else {
            assert!(dropped(log.take(&mut air)) && !queued(&log), "dropped at once");
        }
        assert!(!log.of(EV_CH_OPEN).iter().any(|e| e.dst == TG));
        // A's call ends: the static talkgroup's call opens with no member here; TG 31 has none and isn't static
        assert!(air.until(10_000, &mut log.f(), all_idle));
        air.run(2000, &mut log.f());
        let now = air.now();
        air.site.net_group_in(78, 5555, 30, 0, now);
        air.site.net_group_in(79, 5555, 31, 0, now);
        air.run(500, &mut log.f());
        assert!(log.of(EV_CH_OPEN).iter().any(|e| e.dst == 30 && e.stream == 78), "static TG 30 carried");
        assert!(log.of(EV_NET_DROP).iter().any(|e| e.stream == 79 && e.why == WHY_NOT_FOUND), "TG 31 not");
    }
}

#[test]
fn network_setup_out() {
    let mut s = site_with(|_| {});
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    // accepted
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 7777, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::WAITING));
    let rq = log.setups(SETUP_REQUEST);
    assert_eq!((rq.len(), rq[0].src, rq[0].dst, rq[0].r#ref), (1, 1001, 7777, 0));
    let now = air.now();
    let m = Setup { op: SETUP_ACCEPT, src: 1001, dst: 7777, stream: 900, r#ref: rq[0].stream, ..Default::default() };
    air.site.net_setup_in(&m, now);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    assert_eq!(log.of(EV_CH_OPEN)[0].flags & F_PRIVATE_NET, F_PRIVATE_NET);
    // a second acceptor is released
    let now = air.now();
    air.site.net_setup_in(&Setup { stream: 901, ..m }, now);
    assert!(log.take(&mut air).setups(SETUP_CANCEL).iter().any(|e| e.r#ref == rq[0].stream));
    assert!(air.until(5000, &mut log.f(), all_idle));

    // rejected: busy
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 7778, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::WAITING));
    let rq = *log.setups(SETUP_REQUEST).last().unwrap();
    let now = air.now();
    let m = Setup { op: SETUP_REJECT, reason: WHY_BUSY, src: 1001, dst: 7778, stream: 902, r#ref: rq.stream, ..Default::default() };
    air.site.net_setup_in(&m, now);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[0].status().last_reason == R_CALLED_PARTY_BUSY));

    // no answer from the network: MSaway, and a cancel
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 7779, 1000, 0, now);
    assert!(air.until(9000, &mut log.f(), |a| a.ms[0].status().last_reason == R_MSAWAY));
    let rq = *log.setups(SETUP_REQUEST).last().unwrap();
    assert!(log.setups(SETUP_CANCEL).iter().any(|e| e.r#ref == rq.stream));

    // not connected: NoregMSaway at once
    air.site.set_link(false);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 7780, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().last_reason == R_NOREG_MSAWAY));
}

#[test]
fn network_setup_in() {
    let mut s = site_with(|_| {});
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.site.net_setup_in(&Setup { op: SETUP_REQUEST, src: 7777, dst: 1001, stream: 500, ..Default::default() }, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let acc = log.setups(SETUP_ACCEPT);
    assert_eq!((acc.len(), acc[0].r#ref, acc[0].src, acc[0].dst), (1, 500, 7777, 1001));
    let open = log.of(EV_CH_OPEN);
    assert_eq!((open[0].src, open[0].dst, open[0].flags & F_NET), (7777, 1001, F_NET));
    // the caller's voice arrives
    let now = air.now();
    air.site.net_private_in(600, 7777, 1001, now);
    assert!(log.take(&mut air).of(EV_CH_STREAM).iter().any(|e| e.stream == 600));
    assert_eq!(air.site.status().ch[1].r#use, USE_CALL);
    air.site.net_end_in(600);
    assert!(air.until(6000, &mut log.f(), all_idle));

    // an MS not here: not found
    let now = air.now();
    air.site.net_setup_in(&Setup { op: SETUP_REQUEST, src: 7777, dst: 4242, stream: 501, ..Default::default() }, now);
    assert!(log.take(&mut air).setups(SETUP_REJECT).iter().any(|e| e.r#ref == 501 && e.reason == WHY_NOT_FOUND));
    // the network caller gives up before the answer: no reject, no more C_AHOY
    air.ms[0].set_answer(t3ms::ANSWER_SILENT, 0);
    let now = air.now();
    air.site.net_setup_in(&Setup { op: SETUP_REQUEST, src: 7777, dst: 1001, stream: 502, ..Default::default() }, now);
    air.run(500, &mut log.f());
    let now = air.now();
    air.site.net_setup_in(&Setup { op: SETUP_CANCEL, src: 7777, dst: 1001, stream: 503, r#ref: 502, ..Default::default() }, now);
    air.run(5000, &mut log.f());
    assert_eq!(air.ms[0].status().ahoys, 2); // the first call's, and one before the cancel
    assert!(!log.setups(SETUP_REJECT).iter().any(|e| e.r#ref == 502));
}

/// Two sites linked for call setups (tier3.md 5.4): each step relays the setups each site sent to the other. Runs
/// for `ms` or until `stop`.
fn two_sites<const N: usize, const M: usize>(
    a: &mut Air<N>,
    b: &mut Air<M>,
    la: &mut Log,
    lb: &mut Log,
    ms: i64,
    mut stop: impl FnMut(&Air<N>, &Air<M>) -> bool,
) -> bool {
    let end = a.now() + ms;
    while a.now() < end {
        if stop(a, b) {
            return true;
        }
        let (na, nb) = (la.0.len(), lb.0.len());
        a.step(&mut la.f());
        b.step(&mut lb.f());
        let now = a.now();
        let setups = |l: &Log, n: usize| -> Vec<Setup> {
            let of = |e: &Event| Setup {
                op: e.op,
                reason: e.reason,
                flags: e.flags,
                svc: e.svc,
                src: e.src,
                dst: e.dst,
                stream: e.stream,
                r#ref: e.r#ref,
            };
            l.0[n..].iter().filter(|e| e.r#type == EV_NET_SETUP).map(of).collect()
        };
        for m in setups(la, na) {
            b.site.net_setup_in(&m, now);
        }
        for m in setups(lb, nb) {
            a.site.net_setup_in(&m, now);
        }
    }
    stop(a, b)
}

/// FOACSU across sites (tier3.md 5.4, 361-4 6.6.3.1.2): A at site 1 calls B at site 2, both full off-air call
/// setup. B alerts (the caller hears MS_Alerting through the network), then answers: both on payload. B refuses, is
/// busy or doesn't answer: the caller gets that reason, and no channel opens on either site.
#[test]
fn foacsu_across_sites() {
    let cases = [
        (t3ms::ANSWER_FOACSU, 0),
        (t3ms::ANSWER_REFUSE, R_RECIPIENT_REFUSED),
        (t3ms::ANSWER_BUSY, R_CALLED_PARTY_BUSY), // the network's `busy` (tier3.md 5.4), not Equip_Busy
        (t3ms::ANSWER_SILENT, R_MSAWAY),
    ];
    for (answer, reason) in cases {
        let (mut sa, mut sb) = (site_with(|c| c.foacsu = 1), site_with(|c| c.foacsu = 1));
        sa.set_link(true);
        sb.set_link(true);
        let (mut la, mut lb) = (Log::default(), Log::default());
        let mut a = Air::new(&mut sa, [ms(1001, &[TG], &[1])], T0);
        let mut b = Air::new(&mut sb, [ms(2002, &[TG], &[1])], T0);
        b.ms[0].set_answer(answer, 1500);
        register_all(&mut a, &mut la);
        register_all(&mut b, &mut lb);
        while b.now() < a.now() {
            b.step(&mut lb.f());
        }
        let now = a.now();
        a.ms[0].act(t3ms::DO_PRIVATE, 2002, 2000, 0, now);
        if reason == 0 {
            let alerting = |a: &Air<1>, _: &Air<1>| a.ms[0].status().last_reason == R_MS_ALERTING;
            assert!(two_sites(&mut a, &mut b, &mut la, &mut lb, 5000, alerting), "the caller hears alerting");
            assert_eq!((a.ms[0].state(), b.ms[0].state()), (t3ms::WAITING, t3ms::IDLE));
            let t = a.now();
            let both = |a: &Air<1>, b: &Air<1>| a.ms[0].state() == t3ms::PAYLOAD && b.ms[0].state() == t3ms::PAYLOAD;
            assert!(two_sites(&mut a, &mut b, &mut la, &mut lb, 6000, both), "answered: both on payload");
            assert!(a.now() - t >= 1000, "after B's answer");
            assert!(la.setups(SETUP_ALERTING).is_empty() && !lb.setups(SETUP_ALERTING).is_empty());
            assert!(!lb.setups(SETUP_ANSWERED).is_empty() || !lb.setups(SETUP_ACCEPT).is_empty());
        } else {
            let failed = |a: &Air<1>, _: &Air<1>| a.ms[0].status().calls_failed == 1;
            assert!(two_sites(&mut a, &mut b, &mut la, &mut lb, 30_000, failed), "answer {answer}: fails");
            assert_eq!(a.ms[0].status().last_reason, reason, "answer {answer}");
            assert!(la.of(EV_CH_OPEN).is_empty() && lb.of(EV_CH_OPEN).is_empty(), "answer {answer}: no channel");
            two_sites(&mut a, &mut b, &mut la, &mut lb, 3000, |_, _| false);
            assert!(all_idle(&a) && all_idle(&b), "answer {answer}: nothing held");
        }
    }
}

#[test]
fn tier2_caller_implicit_setup() {
    let mut s = site_with(|_| {});
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.site.net_private_in(700, 8888, 1001, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let open = log.of(EV_CH_OPEN);
    assert_eq!((open[0].stream, open[0].src, open[0].dst), (700, 8888, 1001));
    assert_eq!(air.site.status().ch[1].r#use, USE_CALL);
    assert!(log.setups(SETUP_ACCEPT).is_empty()); // no setup to answer
    // to an MS that isn't here: dropped
    let now = air.now();
    air.site.net_private_in(701, 8888, 4242, now);
    assert!(log.take(&mut air).of(EV_NET_DROP).iter().any(|e| e.stream == 701 && e.why == WHY_NOT_FOUND));
}

// ── state and provisioning ──

#[test]
fn records_reload() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let rec = {
        let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
        reg_tg(&mut air, &mut log, 0, TG);
        air.site.record(1001).unwrap()
    };
    // a restarted site loads it: the MS calls without registering again
    let mut s2 = site_with(|_| {});
    assert!(s2.load_record(&rec, 0));
    let mut subs = [0u32; 4];
    let n = s2.subs(&mut subs);
    assert_eq!(&subs[..n], &[TG]);
    let mut air = Air::new(&mut s2, [ms(1001, &[TG], &[1])], T0 + 1000);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now + 300);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    // an expired record isn't loaded
    assert!(!air.site.load_record(&Record { id: 1002, exp_ms: T0 - 1, ..rec }, 0));
    // resend_records writes every record again
    let mut l2 = Log::default();
    assert!(air.site.command("resend_records", 0, 0));
    assert!(l2.take(&mut air).of(EV_RECORD).iter().any(|e| e.src == 1001));
    // records expire
    let mut s3 = site_with(|c| c.reg_hold_s = 60);
    assert!(s3.load_record(&Record { exp_ms: T0 + 60_000, ..rec }, 0));
    let mut air = Air::new(&mut s3, [], T0);
    air.run(65_000, &mut log.f());
    assert!(air.site.record(1001).is_some(), "kept while a registration is demanded of it (6.4.5.0)");
    air.run(30_000, &mut log.f());
    assert!(air.site.record(1001).is_none(), "no answer: gone");
}

#[test]
fn provisioning_changes() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    // a talkgroup not allowed
    let mut p = Policy::default_open();
    p.tg = IdSet::of(&[(1, 9)]);
    air.site.policy_set(&p);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 10, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().last_reason == R_GROUP_NOT_ALLOWED));
    // no individual calls for this MS
    let mp = MsPolicy { enabled: 1, private_ok: 0, ..Default::default() };
    assert!(air.site.set_ms_policy(1001, Some(&mp)));
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().last_reason == R_PERM_USER_REFUSED));
    // provisioned talkgroups count for the subscriptions
    let mp = MsPolicy { enabled: 1, private_ok: 1, ntg: 1, tg: [44, 0, 0, 0, 0, 0, 0, 0], ..Default::default() };
    air.site.set_ms_policy(1001, Some(&mp));
    let mut subs = [0u32; 8];
    let n = air.site.subs(&mut subs);
    assert!(subs[..n].contains(&44));
    // disabled: the record goes, calls are refused
    let mp = MsPolicy { enabled: 0, ..Default::default() };
    air.site.set_ms_policy(1001, Some(&mp));
    assert!(air.site.record(1001).is_none());
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().last_reason == R_PERM_USER_REFUSED));
    // the entry removed: back to the defaults
    assert!(air.site.set_ms_policy(1001, None));
    reg_tg(&mut air, &mut log, 0, TG);
    // where/: registered at another site since
    let at = air.site.record(1001).unwrap().at_ms + 1;
    air.site.where_in(1001, false, at);
    assert!(air.site.record(1001).is_none());
}

/// The unit's own ID (its parrot): a call to it needs no network, and its playback, set up as a network call to the
/// MS in its hang time, isn't cut when the network goes down (tier3.md 3.24).
#[test]
fn the_parrots_calls_outlast_the_network() {
    let mut s = site_with(|c| c.hang_ms = 5000);
    unsafe { rdof_t3_local_id(&mut *s, 9990999) };
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 9990999, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::WAITING), "no network: the unit's call");
    let rq = *log.setups(SETUP_REQUEST).last().unwrap();
    let now = air.now();
    let m = Setup { op: SETUP_ACCEPT, src: 1001, dst: 9990999, stream: 900, r#ref: rq.stream, ..Default::default() };
    air.site.net_setup_in(&m, now);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    air.until(2000, &mut log.f(), |_| false); // the MS's call over, its channel in its hang time
    air.site.set_link(true);
    // the playback: from the parrot's ID to the MS, onto the caller's channel
    let now = air.now();
    let m = Setup { op: SETUP_REQUEST, src: 9990999, dst: 1001, stream: 500, ..Default::default() };
    air.site.net_setup_in(&m, now);
    air.until(3000, &mut log.f(), |_| false);
    assert!(log.setups(SETUP_ACCEPT).iter().any(|e| e.r#ref == 500), "the MS takes it");
    let now = air.now();
    air.site.net_private_in(600, 9990999, 1001, now);
    assert!(log.take(&mut air).of(EV_CH_STREAM).iter().any(|e| e.stream == 600));
    let ch = (0..4).find(|&i| air.site.status().ch[i].r#use == USE_CALL).expect("the playback's channel");
    air.site.set_link(false);
    air.until(200, &mut log.f(), |_| false);
    assert_eq!(air.site.status().ch[ch].r#use, USE_CALL, "the playback goes on");
    air.site.net_end_in(600);
    assert!(air.until(9000, &mut log.f(), all_idle));
}

#[test]
fn link_loss() {
    let mut s = site_with(|_| {});
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let mut seen = None;
    air.until(500, &mut log.f(), |a| {
        seen = last_aloha(a).map(|x| x.active_connection).or(seen);
        false
    });
    assert_eq!(seen, Some(true));
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 7777, 1000, 0, now);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[0].state() == t3ms::WAITING));
    air.site.set_link(false);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[0].status().last_reason == R_MSAWAY));
    let mut seen = None;
    air.until(500, &mut log.f(), |a| {
        seen = last_aloha(a).map(|x| x.active_connection).or(seen);
        false
    });
    assert_eq!(seen, Some(false));
    // local service goes on
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(3000, &mut log.f(), all_payload));
}

#[test]
fn broadcasts() {
    let mut s = site_with(|c| {
        two_carriers(c);
        c.clock_ok = 1;
        c.utc_offset_min = -360;
    });
    let n = SysCode { model: MODEL_SMALL, net: 1, site: 2, par: 3 }.encode();
    s.set_neighbors(&[Neighbor { syscode: n, chan: 7, active_known: 1, active: 1, ..Default::default() }]);
    let (mut adj, mut freq, mut time, mut gen) = (None, Vec::new(), None, false);
    let mut prev_hdr = false;
    for k in 0..2000i64 {
        let o = s.slot(k, T0 + k * 30);
        if k & 1 == 1 {
            continue;
        }
        if o.tscc_dt == DT_MBC_CONT {
            assert!(prev_hdr);
            freq.push(BcAp::decode(&o.tscc_pdu).unwrap());
        }
        prev_hdr = o.tscc_dt == DT_MBC_HDR;
        if o.tscc_dt == DT_CSBK {
            if let Some(b) = Bcast::decode(&o.tscc_pdu) {
                match b.ann {
                    BC_ADJACENT_SITE => adj = Some(b),
                    BC_LOCAL_TIME => time = time.or(Some(b)),
                    BC_GEN_SITE_PARAMS => gen = true,
                    _ => {}
                }
            }
        }
    }
    let adj = adj.unwrap();
    assert_eq!((adj.parms1, adj.parms2 & 0xFFF, adj.parms2 >> 22), (n >> 2, 7, 0b11));
    assert!(freq.contains(&BcAp { chan: 2, tx_hz: 431_000_000, rx_hz: 438_600_000 }));
    assert!(freq.iter().any(|f| f.chan == 1 && f.rx_hz == 438_750_000));
    // 15:04 local, 6 h behind UTC
    let t = time.unwrap();
    assert_eq!((t.parms2 >> 19, (t.parms2 >> 13) & 63, t.parms1 & 0x1F), (15, 4, (6 << 1) | 1));
    assert!(gen);
}

/// Local_Time: only while the radio layer's clock is synced; its offset (daylight saving time from the layer); on the
/// UTC slot grid, its slot's start time, else the time it's built.
#[test]
fn local_time_follows_the_clock() {
    let mut s = site_with(|c| {
        two_carriers(c);
        c.local_time_ms = 1000;
    });
    let hms = |ms: i64| {
        let t = civil_from_ms(ms);
        (u32::from(t.hour), u32::from(t.minute), u32::from(t.second))
    };
    // (hour, minute, second, offset field) of each Local_Time from k0 for n slots
    let run = |s: &mut Site, k0: i64, n: i64, late_ms: i64| {
        let mut v = Vec::new();
        for k in k0..k0 + n {
            let o = s.slot(k, k * 30 + late_ms);
            if k & 1 == 0 && o.tscc_dt == DT_CSBK {
                if let Some(b) = Bcast::decode(&o.tscc_pdu).filter(|b| b.ann == BC_LOCAL_TIME) {
                    let p2 = b.parms2;
                    v.push((p2 >> 19, (p2 >> 13) & 63, (p2 >> 7) & 63, u32::from(b.parms1) & 0x1F, (p2 >> 2) & 3, k));
                }
            }
        }
        v
    };
    let k0 = T0 / 30 + 1; // 21:04:11.030 UTC
    assert!(run(&mut s, k0, 200, 0).is_empty(), "no Local_Time before the clock is known good");
    // synced, 5 h behind (daylight saving time), on the grid: each says its slot's start
    s.set_clock(true, -300, true);
    let v = run(&mut s, k0 + 200, 200, 990);
    assert!(v.len() >= 4, "one a second: {v:?}");
    for &(h, m, sec, off, frac, k) in &v {
        assert_eq!(((h, m, sec), off, frac), (hms(k * 30 - 300 * 60_000), (5 << 1) | 1, 0));
    }
    assert_eq!(v[0].0, 16);
    // off the grid: the time it's built (the slot's now)
    s.set_clock(true, 330, false);
    let v = run(&mut s, k0 + 400, 200, 990);
    assert!(!v.is_empty());
    for &(h, m, sec, off, frac, k) in &v {
        assert_eq!(((h, m, sec), off, frac), (hms(k * 30 + 990 + 330 * 60_000), 5 << 1, 2));
    }
    // sync lost: none
    s.set_clock(false, -300, true);
    assert!(run(&mut s, k0 + 600, 200, 0).is_empty());
}

#[test]
fn withdraw_and_restore() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 10_000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    assert!(air.site.command("withdraw", 0, 0));
    air.run(1000, &mut log.f());
    assert_eq!(air.last.tscc_dt, 0);
    assert_eq!(air.site.status().withdrawn, 1);
    // the talker can't hear the P_CLEARs: they go on until its over ends, and it hears the ones after
    assert!(log.of(EV_CH_CLOSE).is_empty() && air.ms[0].state() == t3ms::PAYLOAD);
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE));
    air.run(600, &mut log.f());
    assert!(log.of(EV_CH_CLOSE).iter().any(|e| e.why == CLOSE_WITHDRAW));
    assert!(air.site.command("restore", 0, 0));
    assert!(air.until(200, &mut log.f(), |a| a.last.tscc_dt == DT_CSBK));
    assert!(!air.site.command("nonsense", 0, 0));
}

#[test]
fn reconfigure_keeps_calls() {
    let mut s = site_with(two_carriers);
    let mut log = Log::default();
    let c = [1u16, 2];
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &c)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 5000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    air.run(300, &mut log.f());
    let mut cfg = *air.site.cfg();
    cfg.hang_ms = 2000;
    cfg.carriers[1].enabled = 0;
    let mut err = [0u8; 64];
    assert!(air.site.reconfigure(&cfg, &mut err));
    assert_eq!(air.site.status().ch[1].r#use, USE_CALL);
    assert_eq!(air.site.status().ch[2].r#use, USE_OFF);
    cfg.tp_ms = 1;
    assert!(!air.site.reconfigure(&cfg, &mut err));
    assert!(std::str::from_utf8(&err).unwrap().starts_with("timers.tp_s"));
}

#[test]
fn an_expiring_record_demands_a_registration() {
    // 6.4.5.0: before the site drops a record it demands a registration of that MS (C_BCAST MassReg, Mask 24, its
    // address): an MS on the TSCC answers and keeps its record, with its talkgroup; one that's gone loses it
    let mut s = site_with(|c| c.reg_hold_s = 60);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let now = air.now();
    air.ms[0].act(t3ms::DO_REGISTER, TG, 0, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.site.record(1001).is_some()));
    let rec = air.site.record(1001).unwrap();
    assert_eq!(rec.tgs(), &[TG][..]);
    assert!(air.site.load_record(&Record { id: 1002, ..rec }, 0));
    air.run(rec.exp_ms - air.now() + 3000, &mut log.f());
    assert_eq!(air.ms[0].mass_regs(), 1, "the demand reached 1001");
    let r = air.site.record(1001).unwrap();
    assert!(r.exp_ms > rec.exp_ms + 55_000, "1001 registered again");
    assert_eq!(r.tgs(), &[TG][..]);
    assert!(air.site.record(1002).is_some(), "1002 waits for its answer");
    air.run(40_000, &mut log.f());
    assert!(air.site.record(1002).is_none(), "1002 never answered");
    assert!(air.site.record(1001).is_some());
}

#[test]
fn an_ms_told_it_isnt_registered_registers() {
    // MS_Not_Registered (7.2.6): the MS must register (6.4.4.1.0); the site demands it too (6.4.5.0). Once
    // registered, its call goes.
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().last_reason == R_MS_NOT_REGISTERED));
    assert!(air.until(5000, &mut log.f(), |a| a.site.record(1001).is_some_and(|r| r.how == HOW_REGISTER)));
    let regs_of = |log: &Log| {
        log.of(EV_ACTIVITY).iter().filter(|e| e.kind == ACT_REG && e.op == REG_REGISTER && e.src == 1001).count()
    };
    let regs = regs_of(&log);
    air.run(3000, &mut log.f());
    let after = regs_of(&log);
    assert_eq!((regs, after), (1, 1), "one registration answers both");
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
}

/// Supplementary user data (6.4.13) on a voice call: SUPED_SV in the C_RAND; after the availability check the C_AHOY
/// from SUPLI (table 6.29) asks the caller for it, the caller uploads C_UDTHU (SF 1) to SUPLI, the site sends it from
/// SUPLI to the called MS (table 6.31), which answers C_ACKU to SUPLI; then the grant. To a talkgroup: the same
/// download to the members, repeated, no answer.
#[test]
fn supplementary_user_data() {
    use crate::t3udt::{UdtHead, OP_UDTHD, SUPLI};
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    const GPS: &[u8] = b"33.5994N 086.6847W 12m"; // 22 octets: 2 UDTs (2 x 12 less the CRC)
    assert!(air.ms[0].set_supp(Some(GPS)));
    let tscc = core::cell::RefCell::new(Vec::new());
    let run = |air: &mut Air<3>, log: &mut Log, ms: i64, until: &dyn Fn(&Air<3>) -> bool| {
        let end = air.now() + ms;
        while air.now() < end {
            air.step(&mut log.f());
            if (air.k - 1) & 1 == 0 && matches!(air.last.tscc_dt, DT_CSBK | 6) {
                tscc.borrow_mut().push((air.last.tscc_dt, air.last.tscc_pdu));
            }
            if until(air) {
                return true;
            }
        }
        false
    };
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1500, 0, now);
    assert!(run(&mut air, &mut log, 6000, &|a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[1].state() == t3ms::PAYLOAD));
    let (got, n, _) = air.ms[1].supp();
    let (d, len) = got.expect("the called MS took it");
    assert_eq!((&d[..len], n), (GPS, 1));
    assert_eq!(air.ms[0].supp().2, 1, "uploaded once");
    let ahoys: Vec<Ahoy> = tscc.borrow().iter().filter(|b| b.0 == DT_CSBK).filter_map(|b| Ahoy::decode(&b.1)).collect();
    let check = ahoys.iter().position(|a| a.source == 1001 && a.target == 1002).expect("availability check");
    let up = ahoys.iter().position(|a| a.source == SUPLI).expect("C_AHOY from SUPLI");
    assert!(check < up, "after the availability check (6.4.13.1)");
    let want = Ahoy { appended: 1, service_kind: SK_IND_VOICE, target: 1001, source: SUPLI, ..Default::default() };
    assert_eq!(ahoys[up], want, "table 6.29");
    let heads: Vec<UdtHead> = tscc.borrow().iter().filter(|b| b.0 == 6).filter_map(|b| UdtHead::decode(&b.1)).collect();
    let h = heads.iter().find(|h| h.op == OP_UDTHD).expect("the download");
    assert_eq!((h.source, h.target, h.sf, h.response, h.group, h.blocks), (SUPLI, 1002, true, true, false, 2));
    assert!(log.of(EV_LOG).iter().any(|e| e.text().contains("supplementary data from 1001 to 1002: delivered")));
    assert!(run(&mut air, &mut log, 8000, &|a| all_idle(a)));

    // to a talkgroup: both members take it, then the call
    let now = air.now();
    assert!(air.ms[0].set_supp(Some(b"to the talkgroup")));
    air.ms[0].act(t3ms::DO_GROUP, TG, 1500, 0, now);
    assert!(run(&mut air, &mut log, 8000, &|a| all_payload(a)));
    let took = |m: &Ms| m.supp().0.is_some_and(|(d, _)| d.starts_with(b"to the talkgroup"));
    assert!(air.ms[1..].iter().all(took));
    let h = tscc.borrow().iter().filter(|b| b.0 == 6).filter_map(|b| UdtHead::decode(&b.1)).last();
    let h = h.expect("the download");
    assert_eq!((h.source, h.target, h.group, h.response, h.sf), (SUPLI, TG, true, false, true));
    assert!(run(&mut air, &mut log, 8000, &|a| all_idle(a)));

    // ISO 8-bit, as a radio sends it (12 characters, 2 UDTs, 20 pad nibbles), and the same twice on two calls:
    // taken twice, the pad gone
    assert!(air.ms[0].set_supp_as(crate::t3udt::FMT_ISO8, Some(b"RF supl test")));
    let before = air.ms[1].supp().1;
    for k in 1..=2 {
        let now = air.now();
        air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
        assert!(run(&mut air, &mut log, 6000, &|a| a.ms[1].state() == t3ms::PAYLOAD));
        let (got, n, _) = air.ms[1].supp();
        let (d, len) = got.unwrap();
        assert_eq!((&d[..len], n), (&b"RF supl test"[..], before + k));
        assert!(run(&mut air, &mut log, 8000, &|a| all_idle(a)));
    }

    // without SUPED_SV, no C_AHOY from SUPLI
    assert!(air.ms[0].set_supp(None));
    let before = tscc.borrow().len();
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
    assert!(run(&mut air, &mut log, 6000, &|a| a.ms[1].state() == t3ms::PAYLOAD));
    assert!(tscc.borrow()[before..].iter().filter_map(|b| Ahoy::decode(&b.1)).all(|a| a.source != SUPLI));
}

/// A one-carrier composite site (tier3.md 3.19): A's group call on TG 8 holds TS2 for `a_ms`, then B's call to C
/// takes the TSCC's own slot for `bc_ms`. D (on TG 9) and E idle.
fn composite_lent<'a>(log: &mut Log, s: &'a mut Site, a_ms: u32, bc_ms: u32) -> Air<'a, 5> {
    let ch = [1];
    let mss = [ms(1001, &[8], &ch), ms(1002, &[], &ch), ms(1003, &[], &ch), ms(1004, &[9], &ch), ms(1005, &[], &ch)];
    let mut air = Air::new(s, mss, T0);
    register_all(&mut air, log);
    reg_tg(&mut air, log, 3, 9);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 8, a_ms, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[0].status().ch == 1), "A");
    let now = air.now();
    air.ms[1].act(t3ms::DO_PRIVATE, 1003, bc_ms, 0, now);
    assert!(air.until(8000, &mut log.f(), |a| a.site.tscc_payload() && a.ms[2].state() == t3ms::PAYLOAD), "B-C lent");
    air
}

fn composite_site() -> Box<Site> {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.hang_ms = 1000;
        c.net_queue_ms = 8000; // a network call waits out A's call
    });
    let mut p = Policy::default_open();
    p.wide_tg = IdSet::of(&[(9, 9)]);
    s.policy_set(&p);
    s.set_link(true);
    s
}

/// A call from the network (a Tier II caller, no setup) to D while the TSCC's slot is lent: its availability check
/// (C_AHOY on the TSCC) waits for the TSCC, its tries kept, rather than running out unsent (MSaway); once the TSCC is
/// back D is asked, answers and joins the call on TS2.
#[test]
fn composite_ahoy_waits_while_lent() {
    let mut s = composite_site();
    let mut log = Log::default();
    let mut air = composite_lent(&mut log, &mut s, 2000, 9000);
    let now = air.now();
    air.site.net_private_in(700, 8888, 1004, now);
    air.run(6000, &mut log.f());
    assert!(air.site.tscc_payload(), "still lent");
    assert_eq!(air.ms[3].status().ahoys, 0, "D not asked while lent");
    assert!(!log.of(EV_NET_DROP).iter().any(|e| e.stream == 700), "the call not dropped meanwhile");
    assert!(
        air.until(20_000, &mut log.f(), |a| a.ms[3].state() == t3ms::PAYLOAD && a.ms[3].status().ch == 1),
        "D asked once the TSCC is back, and on TS2"
    );
    assert_eq!(air.ms[3].status().ahoys, 1);
    // the return's summary whole (the event text once cut it at 63 octets, before the lends' total)
    let back: Vec<_> =
        log.of(EV_LOG).iter().map(|e| e.text().to_string()).filter(|t| t.contains("again after")).collect();
    assert!(!back.is_empty() && back.iter().all(|t| t.ends_with(" s in all)")), "{back:?}");
}

/// A network group call to TG 9 while TS2 and the TSCC's slot are both busy waits in the queue. A's call ends while
/// the slot is still lent: TS2 goes to TG 9's call, but its grant can't go on the lent TSCC. When the TSCC is back the
/// grant goes out at once, and D joins on TS2. (A group call's Late_Entry repeat, long due, would carry it too; the
/// grant sent again at the return is what an individual or data call opened meanwhile has.)
#[test]
fn composite_grant_owed_while_lent() {
    let mut s = composite_site();
    let mut log = Log::default();
    let mut air = composite_lent(&mut log, &mut s, 1500, 9000);
    let now = air.now();
    air.site.net_group_in(77, 5555, 9, 0, now);
    assert!(
        air.until(10_000, &mut log.f(), |a| a.site.status().ch[1].dst == 9 && a.site.status().ch[1].r#use != USE_IDLE),
        "TG 9's call opens on TS2"
    );
    assert!(air.site.tscc_payload(), "while the TSCC's slot is lent");
    assert_ne!(air.ms[3].state(), t3ms::PAYLOAD, "D can't hear its grant yet");
    assert!(air.until(15_000, &mut log.f(), |a| !a.site.tscc_payload()), "the TSCC back");
    // the owed grant, not the first Late_Entry repeat (grant_every after the open, long past)
    assert!(air.until(300, &mut log.f(), |a| a.ms[3].state() == t3ms::PAYLOAD && a.ms[3].status().ch == 1), "D joins");
}

/// No lend mid-way through a short data transfer (tier3.md 3.19: the TSCC isn't free to go while one is under way):
/// TS2 busy, B's message to C goes on the TSCC; D's group call asked meanwhile waits, and takes the TSCC's slot only
/// once the transfer is done. C has the message.
#[test]
fn composite_no_lend_during_short_data() {
    let mut s = composite_site();
    let mut log = Log::default();
    let tgs = [8, 0, 0, 9, 9];
    let mut air: Air<5> = Air::new(&mut s, core::array::from_fn(|i| ms(1001 + i as u32, &[tgs[i]], &[1])), T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 4, 9);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 8, 8000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.ms[0].status().ch == 1), "A");
    let now = air.now();
    assert!(air.ms[1].send_sdm(1003, 0, crate::t3udt::FMT_BINARY, &[0x5A; 40], now));
    assert!(air.until(3000, &mut log.f(), |a| a.site.sd_pending()), "the transfer under way");
    let now = air.now();
    air.ms[3].act(t3ms::DO_GROUP, 9, 1000, 0, now);
    let (mut overlap, mut lent_mid) = (false, false);
    let joined = air.until(15_000, &mut log.f(), |a| {
        let sd = a.site.sd_pending();
        overlap |= sd && a.ms[3].state() != t3ms::IDLE;
        lent_mid |= sd && a.site.status().ch[0].r#use != USE_TSCC;
        a.ms[3].state() == t3ms::PAYLOAD
    });
    assert!(overlap, "D asked while the transfer was under way");
    assert!(!lent_mid, "the TSCC's slot not lent mid-way");
    assert!(joined && air.ms[3].status().ch == 0, "D's call then on the TSCC's slot");
    assert!(air.ms[2].inbox().is_some(), "C has the message");
}

// ── lost on the air (the air's lose_out / lose_in) ──

/// An individual call (OACSU) from A to B with `lose_out` / `lose_in` on the air, run for `ms`: (A's call reached
/// payload, A's calls done, A's calls failed, the C_AHOYs B heard, the site's channels all idle at the end).
fn lossy_call(lose_out: (u8, u32), lose_in: (u8, u32), ms_run: i64) -> (bool, u32, u32, u32, bool) {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    air.lose_out = lose_out;
    air.lose_in = lose_in;
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 2000, 0, now);
    let ok = air.until(8000, &mut log.f(), all_payload);
    air.run(ms_run, &mut log.f());
    assert_eq!(air.lose_out.1 + air.lose_in.1, 0, "the losses happened");
    let (a, b) = (air.ms[0].status(), air.ms[1].status());
    let idle = air.site.status().ch.iter().all(|c| matches!(c.r#use, USE_OFF | USE_IDLE | USE_TSCC));
    (ok, a.calls_done, a.calls_failed, b.ahoys, idle)
}

/// One CSBK lost each way: the site's repeats and the MS's retries carry the call (6.6.3.1: C_AHOY repeated;
/// 6.2.1: random access retried; the grant goes twice).
#[test]
fn lost_csbks_recovered() {
    assert_eq!(lossy_call((OP_AHOY, 1), (0, 0), 6000), (true, 1, 0, 1, true), "B's first C_AHOY lost: asked again");
    assert_eq!(lossy_call((0, 0), (OP_ACKU, 1), 6000), (true, 1, 0, 2, true), "B's C_ACKU lost: asked again");
    assert_eq!(lossy_call((OP_PV_GRANT, 1), (0, 0), 6000), (true, 1, 0, 1, true), "one grant lost: the second");
    assert_eq!(lossy_call((0, 0), (OP_RAND, 1), 6000), (true, 1, 0, 1, true), "A's C_RAND lost: A tries again");
}

/// Too much lost: the call fails cleanly. Every C_AHOY lost: MSaway to A, no channel opened. Both grants lost: the
/// channel opened clears unused (start grace, hang), and A gives up when its wait runs out; nothing is left held.
#[test]
fn lost_csbks_fail_cleanly() {
    assert_eq!(lossy_call((OP_AHOY, 3), (0, 0), 6000), (false, 0, 1, 0, true), "every C_AHOY lost");
    assert_eq!(lossy_call((OP_PV_GRANT, 2), (0, 0), 35_000), (false, 0, 1, 1, true), "both grants lost");
}

/// A registration's C_ACKD lost: the MS asks again and is answered again; one record.
#[test]
fn lost_registration_answer() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    air.lose_out = (OP_ACKD, 1);
    register_all(&mut air, &mut log);
    assert_eq!(air.lose_out.1, 0, "the first answer was lost");
    assert!(air.site.record(1001).is_some());
    assert_eq!(air.site.status().regs, 1, "one record");
    // the site saw two registrations (the second a repeat, answered again)
    let regs = log.of(EV_ACTIVITY).into_iter().filter(|e| e.kind == ACT_REG).map(|e| e.op).collect::<Vec<_>>();
    assert_eq!(regs, [REG_REGISTER, REG_REGISTER]);
}

fn voice_id(c: &mut Cfg) {
    c.cwid_dmr = 1;
    c.voice_id[..5].copy_from_slice(b"Q4ABC");
    c.voice_id_src = 312_345;
}

fn vids(log: &Log, op: u8) -> usize {
    log.of(EV_VOICE_ID).iter().filter(|e| e.op == op).count()
}

/// A waiting emergency cuts the ID and gets the slot; the ID goes again after.
#[test]
fn voice_id_gives_way_to_an_emergency() {
    let mut s = site_with(voice_id);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    air.run(3000, &mut log.f());
    register_all(&mut air, &mut log);
    assert!(air.until(20_000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_IDLE && a.now() - T0 > 5200));
    assert!(vids(&log, VID_START) == 1 && vids(&log, VID_END) == 0, "the ID is on");
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, t3ms::F_EMERGENCY, now);
    assert!(air.until(1500, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "the emergency call at once");
    assert_eq!(vids(&log, VID_CUT), 1);
    air.run(30_000, &mut log.f());
    assert!(vids(&log, VID_START) == 2 && vids(&log, VID_END) == 1, "sent after it");
}

/// An ordinary call that meets the ID waits for its slot and then goes.
#[test]
fn voice_id_holds_its_slot() {
    let mut s = site_with(voice_id);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    air.run(3000, &mut log.f());
    register_all(&mut air, &mut log);
    assert!(air.until(20_000, &mut log.f(), |a| a.now() - T0 > 5200));
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    assert!(air.until(9000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "the call after the ID");
    assert!(vids(&log, VID_END) == 1 && vids(&log, VID_CUT) == 0);
}

/// A payload carrier with no calls identifies while its transmitter stays keyed (an SDR's), and not once it is off.
#[test]
fn voice_id_of_an_idle_keyed_carrier() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.ncarriers = 2;
        c.carriers[1] = Carrier { tx_hz: 438_625_000, rx_hz: 431_025_000, chan: 2, tscc: 0, enabled: 1 };
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    let ids =
        |log: &Log, c: u8| log.of(EV_VOICE_ID).iter().filter(|e| e.op == VID_END && e.ch / 2 == c).count();
    let every_ms = i64::from(cfg_default().voice_id_every_s) * 1000;
    let end = air.now() + 2 * every_ms;
    while air.now() < end {
        air.site.vid_sent(1);
        air.run(30, &mut log.f());
    }
    let (one, two) = (ids(&log, 0), ids(&log, 1));
    assert!(one >= 2 && two >= 2, "{one} and {two} IDs, each carrier its own");
    air.run(every_ms, &mut log.f()); // off: the one it still owes
    let owed = ids(&log, 1);
    assert!(owed <= two + 1);
    air.run(2 * every_ms, &mut log.f());
    assert_eq!(ids(&log, 1), owed, "nothing sent, no ID");
    assert!(ids(&log, 0) >= one + 3, "the TSCC's carrier goes on");
}

/// When the TSCC carrier's first n IDs start, in seconds, with calls of talk_ms one after another (0: none).
fn voice_id_starts(early_s: u32, talk_ms: u32, n: usize) -> Vec<i64> {
    let mut s = site_with(|c| {
        voice_id(c);
        c.voice_id_early_s = early_s;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let mut at = Vec::new();
    while at.len() < n && air.now() - T0 < 3_600_000 {
        if talk_ms != 0 && air.ms[0].state() == t3ms::IDLE {
            let now = air.now();
            air.ms[0].act(t3ms::DO_GROUP, TG, talk_ms, 0, now);
        }
        air.run(300, &mut log.f());
        if vids(&log, VID_START) > at.len() {
            at.push((air.now() - T0) / 1000);
        }
    }
    at
}

/// The interval is the settings': cwid_every_s, or cwid_early_s sooner; a call that holds the slot delays the ID to
/// its end.
#[test]
fn voice_id_interval() {
    let gaps = |v: Vec<i64>| v.windows(2).map(|w| w[1] - w[0]).collect::<Vec<_>>();
    let near = |v: &[i64], lo: i64, hi: i64| v.len() == 3 && v.iter().all(|g| (lo..=hi).contains(g));
    let g = gaps(voice_id_starts(0, 0, 4));
    assert!(near(&g, 599, 601), "every 600 s: {g:?}");
    let g = gaps(voice_id_starts(60, 0, 4));
    assert!(near(&g, 539, 541), "60 s early: {g:?}");
    let g = gaps(voice_id_starts(60, 20_000, 4));
    assert!(near(&g, 539, 580), "at a call's end: {g:?}");
    let g = gaps(voice_id_starts(0, 20_000, 4));
    assert!(near(&g, 599, 640), "at a call's end, past the time: {g:?}");
}

#[test]
fn voice_id_settings() {
    let bad = |f: fn(&mut Cfg)| {
        let mut c = cfg_default();
        voice_id(&mut c);
        f(&mut c);
        let mut s = site_with(|_| {});
        let mut err = [0u8; 120];
        !s.reconfigure(&c, &mut err)
    };
    assert!(!bad(|_| {}));
    assert!(bad(|c| c.voice_id_src = 0));
    assert!(bad(|c| c.voice_id_tg = 0));
    assert!(bad(|c| c.voice_id_every_s = 60));
    assert!(bad(|c| c.voice_id_early_s = 600));
    assert!(bad(|c| c.voice_id[0] = b'q'));
    assert!(bad(|c| c.voice_id_sleep_s = 601));
    assert!(!bad(|c| c.voice_id_sleep_s = 0));
}

/// With services.hibernate_s, an owed ID whose last went cwid_sleep_s ago goes before the TSCC sleeps: it ends the
/// transmission, and the notices after it owe none. Woken by a call, the same again at the next sleep.
#[test]
fn voice_id_before_the_sleep() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.voice_id_sleep_s = 0;
        c.hibernate_ms = 3000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(30_000, &mut log.f(), |a| a.site.hibernation().0));
    assert!(vids(&log, VID_START) == 1 && vids(&log, VID_END) == 1, "the ID first, then the sleep");
    let every_ms = i64::from(cfg_default().voice_id_every_s) * 1000;
    air.run(2 * every_ms, &mut log.f());
    assert!(air.site.hibernation().0 && vids(&log, VID_START) == 1, "asleep, nothing owed");
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].status().calls_done == 1), "woken by a call");
    assert!(!air.site.hibernation().0);
    assert!(air.until(30_000, &mut log.f(), |a| a.site.hibernation().0));
    assert!(vids(&log, VID_START) == 2 && vids(&log, VID_END) == 2, "its ID before the next sleep");
}

/// An ID before the sleep that the radio layer didn't send whole goes once: the TSCC sleeps, and the retry waits for
/// the carrier to key again (a wake), not keying it from cold.
#[test]
fn voice_id_before_the_sleep_goes_once() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.voice_id_sleep_s = 0;
        c.hibernate_ms = 3000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    while vids(&log, VID_END) == 0 && air.now() - T0 < 60_000 {
        air.run(30, &mut log.f());
    }
    assert!(!air.site.hibernation().0 && vids(&log, VID_END) == 1);
    let ch = usize::from(log.of(EV_VOICE_ID).last().unwrap().ch);
    air.site.vid_again(ch);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0), "asleep, the ID not tried again first");
    air.run(60_000, &mut log.f());
    assert!(vids(&log, VID_START) == 1 && air.site.hibernation().0, "asleep, no retry from cold");
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    air.run(30_000, &mut log.f());
    assert_eq!(vids(&log, VID_START), 2, "the retry once woken");
}

/// The first ID, sent while awake, didn't all go out: it isn't taken for an ID, so one goes before the sleep.
#[test]
fn voice_id_not_all_sent_is_made_up_before_the_sleep() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.hibernate_ms = 8000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    while vids(&log, VID_END) == 0 && air.now() - T0 < 60_000 {
        air.run(30, &mut log.f());
    }
    assert!(!air.site.hibernation().0 && vids(&log, VID_END) == 1, "the first ID while awake");
    let ch = usize::from(log.of(EV_VOICE_ID).last().unwrap().ch);
    air.site.vid_again(ch);
    assert!(air.until(30_000, &mut log.f(), |a| a.site.hibernation().0));
    assert_eq!(vids(&log, VID_END), 2, "made up before the sleep");
}

/// A retry owed while the TSCC sleeps keeps no slot from a network call: the call wakes the TSCC and goes.
#[test]
fn voice_id_retry_asleep_keeps_no_slot() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.voice_id_sleep_s = 0;
        c.hibernate_ms = 3000;
    });
    let mut p = Policy::default_open();
    p.wide_tg = IdSet::of(&[(TG, TG)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    reg_tg(&mut air, &mut log, 0, TG);
    while vids(&log, VID_END) == 0 && air.now() - T0 < 60_000 {
        air.run(30, &mut log.f());
    }
    let ch = usize::from(log.of(EV_VOICE_ID).last().unwrap().ch);
    air.site.vid_again(ch);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0));
    air.run(15_000, &mut log.f()); // the retry's time passed, asleep
    let now = air.now();
    air.site.net_group_in(77, 5555, TG, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "the call on the slot");
}

/// A duplex call takes a whole carrier: not one with an ID on its slot, whose end would close the call's channel.
#[test]
fn voice_id_keeps_its_carrier_from_a_duplex_call() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.duplex = 1;
        c.ncarriers = 2;
        c.carriers[1] = Carrier { tx_hz: 438_625_000, rx_hz: 431_025_000, chan: 2, tscc: 0, enabled: 1 };
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1, 2]), ms(3_100_002, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    let on2 = |log: &Log, op: u8| log.of(EV_VOICE_ID).iter().filter(|e| e.op == op && e.ch / 2 == 1).count();
    while on2(&log, VID_START) == 0 && air.now() - T0 < 60_000 {
        air.site.vid_sent(1); // keyed, as an SDR's: its ID comes
        air.run(30, &mut log.f());
    }
    assert_eq!(on2(&log, VID_START), 1, "carrier 2's ID on");
    let now = air.now();
    air.ms[0].act(t3ms::DO_DUPLEX, 3_100_002, 3000, 0, now);
    for _ in 0..600 {
        air.step(&mut log.f());
        if log.of(EV_CH_OPEN).iter().any(|e| e.why == OPEN_DUPLEX) {
            assert_eq!(on2(&log, VID_END), 1, "the duplex call opened during the ID");
            break;
        }
    }
}

/// The last ID newer than cwid_sleep_s covers the transmission's end: the TSCC sleeps at once and owes none.
#[test]
fn voice_id_recent_covers_the_sleep() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.hibernate_ms = 3000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(30_000, &mut log.f(), |a| a.site.hibernation().0));
    assert_eq!(vids(&log, VID_END), 1, "none since the start: the ID before the sleep");
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].status().calls_done == 1), "woken by a call");
    assert!(air.until(30_000, &mut log.f(), |a| a.site.hibernation().0));
    assert_eq!(vids(&log, VID_START), 1, "asleep again, the last ID recent");
    let every_ms = i64::from(cfg_default().voice_id_every_s) * 1000;
    air.run(2 * every_ms, &mut log.f());
    assert!(vids(&log, VID_START) == 1 && air.site.hibernation() == (true, 1), "nothing owed");
}

/// A payload carrier that keys for calls only (a split half's) and identified recently: its call before the sleep is
/// covered by that ID, so it keys for none while the TSCC sleeps.
#[test]
fn voice_id_settles_at_the_sleep() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.hibernate_ms = 3000;
        c.ncarriers = 2;
        c.carriers[1] = Carrier { tx_hz: 438_625_000, rx_hz: 431_025_000, chan: 2, tscc: 0, enabled: 1 };
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1, 2]), ms(3_100_002, &[TG + 1], &[1, 2])], T0);
    let ids = |log: &Log, c: u8| log.of(EV_VOICE_ID).iter().filter(|e| e.op == VID_END && e.ch / 2 == c).count();
    while ids(&log, 1) == 0 && air.now() - T0 < 30_000 {
        air.site.vid_sent(1); // keyed at the start: its first ID
        air.run(30, &mut log.f());
    }
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 3000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, TG + 1, 3000, 0, now);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.status().ch[2..4].iter().any(|c| c.r#use != USE_IDLE)));
    assert!(air.until(60_000, &mut log.f(), |a| a.site.hibernation().0));
    let two = ids(&log, 1);
    let every_ms = i64::from(cfg_default().voice_id_every_s) * 1000;
    air.run(2 * every_ms, &mut log.f());
    assert!(ids(&log, 1) == two && air.site.hibernation() == (true, 0), "carrier 2 owes nothing asleep");
}

/// The TSCC asleep, carriers the radio layer keeps keyed (an SDR's, carrier 1 with them) identify at their times.
#[test]
fn voice_id_of_keyed_carriers_while_asleep() {
    let mut s = site_with(|c| {
        voice_id(c);
        c.hibernate_ms = 3000;
        c.ncarriers = 2;
        c.carriers[1] = Carrier { tx_hz: 438_625_000, rx_hz: 431_025_000, chan: 2, tscc: 0, enabled: 1 };
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(3_100_001, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(30_000, &mut log.f(), |a| a.site.hibernation().0));
    let ids = |log: &Log, c: u8| log.of(EV_VOICE_ID).iter().filter(|e| e.op == VID_END && e.ch / 2 == c).count();
    let (one, two) = (ids(&log, 0), ids(&log, 1));
    let every_ms = i64::from(cfg_default().voice_id_every_s) * 1000;
    let end = air.now() + 2 * every_ms;
    while air.now() < end {
        air.site.vid_sent(0);
        air.site.vid_sent(1);
        air.run(30, &mut log.f());
    }
    assert!(ids(&log, 0) >= one + 1 && ids(&log, 1) >= two + 1, "each carrier its own, asleep");
    assert_eq!(air.site.hibernation(), (true, 0), "the TSCC slept through");
}

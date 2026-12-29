// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Scenario tests for phone calls through the PSTN gateway (docs/spec/fw/tier3.md 3.23, ETSI TS 102 361-4
//! 6.6.2.1.2, 6.6.2.1.5, 6.6.1.4.1.2), on the slot-exact air: an MS dials, the line calls an MS, both hang-ups,
//! refusals.

use std::boxed::Box;
use std::vec::Vec;

use crate::t3air::Air;
use crate::t3ms::{self, Ms};
use crate::t3pdu::*;
use crate::t3site::*;
use crate::t3udt::*;

const T0: i64 = 1_793_912_651_000;
const TG: u32 = 9;

fn site_with(f: impl FnOnce(&mut Cfg)) -> Box<Site> {
    let mut c = cfg_default();
    c.phone = 1;
    f(&mut c);
    let mut s = new_site(&c);
    s.phone_ready(1);
    s
}

fn ms(id: u32) -> Ms {
    Ms::new(id, &[TG], &[1, 2], id.wrapping_mul(2654435761))
}

#[derive(Default)]
struct Log(Vec<Event>);

impl Log {
    fn f(&mut self) -> impl FnMut(&Event) + '_ {
        |e| self.0.push(*e)
    }
    fn phone(&self) -> Vec<Event> {
        self.0.iter().filter(|e| e.r#type == EV_PHONE).copied().collect()
    }
    fn phone_op(&self, op: u8) -> Option<Event> {
        self.0.iter().rev().find(|e| e.r#type == EV_PHONE && e.op == op).copied()
    }
}

fn register_all<const N: usize>(air: &mut Air<N>, log: &mut Log) {
    let now = air.now();
    for (i, m) in air.ms.iter_mut().enumerate() {
        m.act(t3ms::DO_REGISTER, 0, 0, 0, now + 100 * i as i64);
    }
    assert!(air.until(20_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)), "registration");
}

/// Every TSCC block the site sends while running ms milliseconds: (dt, the first 10 octets).
fn tscc_out<const N: usize>(air: &mut Air<N>, log: &mut Log, ms: i64) -> Vec<(u8, [u8; 10])> {
    let mut v = Vec::new();
    let end = air.now() + ms;
    while air.now() < end {
        air.step(&mut log.f());
        if (air.k - 1) & 1 == 0 {
            v.push((air.last.tscc_dt, air.last.tscc_pdu));
        }
    }
    v
}

fn csbks(v: &[(u8, [u8; 10])]) -> impl Iterator<Item = &[u8; 10]> + '_ {
    v.iter().filter(|(dt, _)| *dt == DT_CSBK).map(|(_, p)| p)
}

fn acks(v: &[(u8, [u8; 10])], target: u32) -> Vec<Ack> {
    csbks(v).filter_map(Ack::decode).filter(|a| a.target == target).collect()
}

/// The field form: a radio's C_RAND to PSTNI (Service_Kind 0000b, Proxy Flag as its digits need), nothing appended.
/// The site answers with the C_AHOY from PSTNI that asks for the digits (table 6.41: Service_Kind 0000b, UAB 0 for
/// 1 to 20 digits, 1 for 21 to 44), takes the BCD upload and passes the digits on.
#[test]
fn a_radio_dials_the_pstn() {
    for (digits, proxy) in [(&b"5550123"[..], false), (&b"0015550123456789012345678"[..], true)] {
        let mut s = site_with(|_| {});
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001)], T0);
        register_all(&mut air, &mut log);
        let now = air.now();
        assert!(air.ms[0].dial(digits, 2000, now));
        let mut ahoy = None;
        let mut rand = None;
        let end = air.now() + 4000;
        while air.now() < end && log.phone_op(PH_DIAL).is_none() {
            air.step(&mut log.f());
            if (air.k - 1) & 1 == 0 && air.last.tscc_dt == DT_CSBK {
                ahoy = ahoy.or(Ahoy::decode(&air.last.tscc_pdu).filter(|a| a.source == PSTNI));
            }
            for t in air.inbound.iter().flatten() {
                rand = rand.or(Rand::decode(&t.pdu).filter(|r| r.target == PSTNI));
            }
        }
        let r = rand.expect("its C_RAND");
        assert_eq!((r.service_kind, r.proxy, r.source), (SK_IND_VOICE, proxy, 1001), "table 6.40");
        let a = ahoy.expect("C_AHOY from PSTNI");
        let (appended, service_kind) = (u8::from(proxy), SK_IND_VOICE);
        let want = Ahoy { appended, service_kind, target: 1001, source: PSTNI, ..Default::default() };
        assert_eq!(a, want, "table 6.41");
        let e = log.phone_op(PH_DIAL).expect("the digits passed on");
        assert_eq!((e.src, e.dst, e.text()), (1001, PSTNI, core::str::from_utf8(digits).unwrap()));
    }
}

/// An MS dials; the line rings (C_ACKD MS_Alerting, figure 6.49), answers (the PV_GRANT: target PSTNI, source the
/// MS, table 7.9), the MS talks and hangs up (P_MAINT DISCON): PH_CONNECT then PH_END.
#[test]
fn ms_dials_line_answers_ms_hangs_up() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].dial(b"5550123", 1500, now));
    air.run(5000, &mut log.f());
    let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
    air.site.phone_progress(e.r#ref, LINE_RINGING, 0);
    let out = tscc_out(&mut air, &mut log, 1000);
    assert!(acks(&out, 1001).iter().any(|a| a.reason == R_MS_ALERTING && a.source == PSTNI), "local ringing");
    assert_eq!(air.ms[0].state(), t3ms::WAITING);
    air.site.phone_progress(e.r#ref, LINE_ANSWERED, 0);
    let out = tscc_out(&mut air, &mut log, 600);
    let g = csbks(&out).find_map(Grant::decode).expect("PV_GRANT");
    assert_eq!((g.op, g.target, g.source), (OP_PV_GRANT, PSTNI, 1001));
    let c = log.phone_op(PH_CONNECT).expect("PH_CONNECT");
    assert_eq!((c.r#ref, c.src, c.dst), (e.r#ref, 1001, PSTNI));
    assert_eq!(air.site.phone_on(i32::from(c.ch)), e.r#ref, "its channel carries it");
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    // the call has no hang time: it lasts while the MS keeps quiet
    let ch = usize::from(c.ch);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE), "the MS hangs up");
    air.run(1000, &mut log.f());
    let end = log.phone_op(PH_END).expect("PH_END");
    assert_eq!((end.r#ref, end.why, usize::from(end.ch)), (e.r#ref, CLOSE_DISCON, ch));
    assert_eq!(air.site.phone_on(i32::from(end.ch)), 0, "the channel the call's no more");
    assert_eq!(air.ms[0].status().calls_done, 1);
}

/// The network (MQTT or BrandMeister) goes down while the line rings: the call's other party is PSTNI, not the
/// network, so it goes on and the MS is granted when the line answers.
#[test]
fn the_network_going_down_leaves_a_phone_call() {
    let mut s = site_with(|_| {});
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].dial(b"5550123", 1500, now));
    air.run(5000, &mut log.f());
    let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
    air.site.phone_progress(e.r#ref, LINE_RINGING, 0);
    air.run(500, &mut log.f());
    air.site.set_link(false);
    air.run(500, &mut log.f());
    assert!(log.phone_op(PH_CANCEL).is_none() && log.phone_op(PH_END).is_none(), "the line not told to hang up");
    air.site.phone_progress(e.r#ref, LINE_ANSWERED, 0);
    air.run(600, &mut log.f());
    assert!(log.phone_op(PH_CONNECT).is_some_and(|c| c.r#ref == e.r#ref), "PH_CONNECT");
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "the MS on its call");
}

/// A phone call and an emergency network call both wait for the one payload slot: the emergency call gets it first
/// (a phone call only beats the network's other calls).
#[test]
fn an_emergency_from_the_network_goes_before_a_waiting_phone_call() {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.hang_ms = 1000;
        c.net_queue_ms = 10_000; // the network's call waits out the local one
    });
    let mut p = Policy::default_open();
    p.wide_tg = IdSet::of(&[(7, 9)]);
    p.static_tg = IdSet::of(&[(7, 9)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [Ms::new(1001, &[8], &[1, 2], 7), ms(1002)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[1].act(t3ms::DO_GROUP, TG, 3000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "TS2 busy");
    air.site.phone_call(1001);
    air.run(500, &mut log.f());
    let now = air.now();
    // from BrandMeister, which doesn't take the control slot (composite_bm off): it waits for the payload slot
    air.site.net_group_in(78, 5556, 7, F_EMERGENCY | F_FROM_BM, now);
    let first = |l: &Log| {
        l.0.iter().find_map(|e| match e.r#type {
            EV_PHONE if e.op == PH_CONNECT => Some("phone"),
            EV_CH_OPEN if e.dst == 7 => Some("emergency"),
            _ => None,
        })
    };
    air.run(12_000, &mut log.f());
    assert_eq!(first(&log), Some("emergency"), "the emergency call first");
}

/// A phone call's channel stays up past hang time with no one talking; the line's end clears it.
#[test]
fn line_hangs_up_a_quiet_call() {
    let mut s = site_with(|c| c.hang_ms = 1000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001), ms(1002)], T0);
    register_all(&mut air, &mut log);
    // a call from the line to 1002, which takes it and never talks
    let r = air.site.phone_call(1002);
    let out = tscc_out(&mut air, &mut log, 1500);
    let a = csbks(&out).find_map(Ahoy::decode).expect("C_AHOY from PSTNI");
    assert_eq!((a.source, a.target, a.service_kind), (PSTNI, 1002, SK_IND_VOICE));
    let g = csbks(&out).find_map(Grant::decode).expect("PV_GRANT");
    assert_eq!((g.op, g.target, g.source), (OP_PV_GRANT, 1002, PSTNI), "table 7.9: from the gateway");
    let c = log.phone_op(PH_CONNECT).expect("PH_CONNECT");
    assert_eq!((c.r#ref, c.src, c.dst), (r, PSTNI, 1002));
    air.run(5000, &mut log.f());
    assert!(log.phone_op(PH_END).is_none(), "no hang time");
    assert_eq!(air.ms[1].state(), t3ms::PAYLOAD);
    assert_eq!(air.ms[1].status().heard_src, PSTNI);
    air.site.phone_end(r);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[1].state() == t3ms::IDLE), "P_CLEAR");
    air.run(1000, &mut log.f());
    let end = log.phone_op(PH_END).expect("PH_END");
    assert_eq!((end.r#ref, end.why), (r, CLOSE_CMD));
}

/// A call from the line with a caller's number: it goes to the MS first as a UDT download from PSTNI (table 6.33:
/// BCD, Supplementary_Flag 1, no answer asked), then the call's C_AHOY; a caller that isn't digits sends none.
#[test]
fn line_call_sends_the_callers_number() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001), ms(1002)], T0);
    register_all(&mut air, &mut log);
    assert!(air.site.phone_cli(1002, b"5550199"));
    let r = air.site.phone_call(1002);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "the call goes on");
    let (h, d, n) = air.ms[1].inbox().expect("the caller's number");
    assert_eq!((h.source, h.target, h.format, h.sf, h.response, n), (PSTNI, 1002, FMT_BCD, true, false, 1));
    let mut out = [0u8; DIGITS_MAX];
    let k = bcd_digits(&d[..usize::from(h.blocks) * 12 - 2], h.pad_nibble, &mut out).unwrap();
    assert_eq!(&out[..k], b"5550199");
    air.site.phone_end(r);
    assert!(air.until(2000, &mut log.f(), |a| a.ms[1].state() == t3ms::IDLE));
    assert!(!air.site.phone_cli(1002, b"anonymous"), "not digits: none sent");
}

/// FOACSU: the called MS alerts (PH_ALERTING), answers with Call Answer; refusals and absences come back as
/// PH_FAILED.
#[test]
fn line_calls_ms_foacsu_and_refusals() {
    let mut s = site_with(|c| c.foacsu = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001), ms(1002)], T0);
    register_all(&mut air, &mut log);
    air.ms[1].set_answer(t3ms::ANSWER_FOACSU, 1000);
    let r = air.site.phone_call(1002);
    air.run(3000, &mut log.f());
    let al = log.phone_op(PH_ALERTING).expect("PH_ALERTING");
    assert_eq!((al.r#ref, al.dst), (r, 1002));
    let c = log.phone_op(PH_CONNECT).expect("answered: PH_CONNECT");
    assert_eq!(c.r#ref, r);
    air.site.phone_end(r);
    air.run(1000, &mut log.f());
    // refused by the MS
    air.ms[1].set_answer(t3ms::ANSWER_REFUSE, 0);
    let r = air.site.phone_call(1002);
    air.run(2000, &mut log.f());
    let f = log.phone_op(PH_FAILED).expect("PH_FAILED");
    assert_eq!((f.r#ref, f.reason, f.why), (r, R_RECIPIENT_REFUSED, WHY_REFUSED));
    // not registered here
    let r = air.site.phone_call(5555);
    air.run(100, &mut log.f());
    let f = log.phone_op(PH_FAILED).unwrap();
    assert_eq!((f.r#ref, f.why), (r, WHY_NOT_FOUND));
    // no answer
    air.ms[1].set_answer(t3ms::ANSWER_SILENT, 0);
    let r = air.site.phone_call(1002);
    air.run(6000, &mut log.f());
    let f = log.phone_op(PH_FAILED).unwrap();
    assert_eq!((f.r#ref, f.reason), (r, R_MSAWAY));
}

/// A busy MS: a call from the line is refused busy (in an individual call, or a group call it made); one in a phone
/// call can't dial again.
#[test]
fn busy_both_ways() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001), ms(1002)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 6000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    let r = air.site.phone_call(1002);
    air.run(100, &mut log.f());
    let f = log.phone_op(PH_FAILED).unwrap();
    assert_eq!((f.r#ref, f.reason, f.why), (r, R_CALLED_PARTY_BUSY, WHY_BUSY));
    assert!(air.until(9000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
    // a group call's caller is on its payload channel too, through the hang: busy, not a C_AHOY it can't hear
    let now = air.now();
    air.ms[1].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    let r = air.site.phone_call(1002);
    air.run(100, &mut log.f());
    let f = log.phone_op(PH_FAILED).unwrap();
    assert_eq!((f.r#ref, f.reason, f.why), (r, R_CALLED_PARTY_BUSY, WHY_BUSY));
    assert!(air.until(9000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
    // the line in use: a second MS's dial refused at once, no digits asked
    let now = air.now();
    assert!(air.ms[0].dial(b"5550123", 2000, now));
    log.0.clear();
    air.run(4000, &mut log.f());
    let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
    air.site.phone_progress(e.r#ref, LINE_ANSWERED, 0);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let now = air.now();
    assert!(air.ms[1].dial(b"5550124", 2000, now));
    log.0.clear();
    air.run(3000, &mut log.f());
    assert_eq!(air.ms[1].state(), t3ms::IDLE);
    assert_eq!(air.ms[1].status().last_reason, R_SYSBUSY);
    assert!(log.phone_op(PH_DIAL).is_none());
}

/// A line taking two calls (phone_ready 2), on a site with channels for both: two MSs dial and talk at once, each
/// on its own payload channel; a third is refused (SYSbusy) before its digits; one ending frees its place.
#[test]
fn two_calls_on_the_line() {
    let mut s = site_with(|c| {
        c.ncarriers = 2;
        c.carriers[1] = Carrier { tx_hz: 438_600_000, rx_hz: 431_000_000, chan: 2, tscc: 0, enabled: 1 };
    });
    s.phone_ready(2);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001), ms(1002), ms(1003)], T0);
    register_all(&mut air, &mut log);
    let mut refs = [0u32; 2];
    for i in 0..2 {
        let now = air.now();
        assert!(air.ms[i].dial(b"5550123", 20_000, now));
        log.0.clear();
        air.run(4000, &mut log.f());
        let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
        assert_eq!(e.src, 1001 + i as u32);
        refs[i] = e.r#ref;
        air.site.phone_progress(e.r#ref, LINE_ANSWERED, 0);
        assert!(air.until(3000, &mut log.f(), |a| a.ms[i].state() == t3ms::PAYLOAD), "call {i} granted");
    }
    let chs: Vec<u8> = log.phone().iter().filter(|e| e.op == PH_CONNECT).map(|e| e.ch).collect();
    assert!(air.ms[..2].iter().all(|m| m.state() == t3ms::PAYLOAD), "both at once");
    assert_eq!(chs.len(), 1, "the second's connect in this log");
    // the third: both of the line's calls in use
    let now = air.now();
    assert!(air.ms[2].dial(b"5550124", 2000, now));
    log.0.clear();
    air.run(3000, &mut log.f());
    assert_eq!(air.ms[2].status().last_reason, R_SYSBUSY);
    assert!(log.phone_op(PH_DIAL).is_none());
    // one ends: the third gets through
    air.site.phone_end(refs[0]);
    // it talks (20 s) deaf to the P_CLEARs, and hears the ones after its terminator (6.6.2.3.1.6 c)
    assert!(air.until(20_000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE));
    let now = air.now();
    assert!(air.ms[2].dial(b"5550124", 2000, now));
    log.0.clear();
    air.run(4000, &mut log.f());
    assert_eq!(log.phone_op(PH_DIAL).expect("PH_DIAL").src, 1003);
}

/// The line refuses (busy, not found), or doesn't answer in ring_s: C_NACKD with the reason, PH_FAILED for the
/// last (the line's call to drop).
#[test]
fn line_refuses_or_rings_out() {
    let mut s = site_with(|c| c.ring_ms = 5000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001)], T0);
    register_all(&mut air, &mut log);
    for (why, reason) in [(WHY_BUSY, R_CALLED_PARTY_BUSY), (WHY_NOT_FOUND, R_NOREG_MSAWAY)] {
        let now = air.now();
        assert!(air.ms[0].dial(b"5550199", 1000, now));
        log.0.clear();
        air.run(5000, &mut log.f());
        let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
        air.site.phone_progress(e.r#ref, LINE_REJECTED, why);
        assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE));
        assert_eq!(air.ms[0].status().last_reason, reason);
    }
    let now = air.now();
    assert!(air.ms[0].dial(b"5550199", 1000, now));
    log.0.clear();
    air.run(4000, &mut log.f());
    let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
    air.site.phone_progress(e.r#ref, LINE_RINGING, 0);
    assert!(air.until(9000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE), "rings out");
    let f = log.phone_op(PH_FAILED).expect("PH_FAILED to the line");
    assert_eq!(f.r#ref, e.r#ref);
    assert_eq!(air.ms[0].status().last_reason, R_MSAWAY);
}

/// No gateway: Not_Supported (as before); a gateway whose line is down: Transient_Sys_Refused; the MS cancels
/// while it rings: C_ACKD and PH_CANCEL.
#[test]
fn refused_without_a_line_and_cancel() {
    let mut s = site_with(|c| c.phone = 0);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].dial(b"5550100", 1000, now));
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE && a.ms[0].status().calls_failed > 0));
    assert_eq!(air.ms[0].status().last_reason, R_NOT_SUPPORTED);
    assert!(log.phone().is_empty());
    let mut s = site_with(|_| {});
    s.phone_ready(0);
    let mut air = Air::new(&mut s, [ms(1001)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].dial(b"5550100", 1000, now));
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE && a.ms[0].status().calls_failed > 0));
    assert_eq!(air.ms[0].status().last_reason, R_TRANSIENT_SYS_REFUSED);
    // up again; it dials, then cancels while the line rings
    air.site.phone_ready(1);
    let now = air.now();
    assert!(air.ms[0].dial(b"5550100", 1000, now));
    air.run(4000, &mut log.f());
    let e = log.phone_op(PH_DIAL).expect("PH_DIAL");
    air.site.phone_progress(e.r#ref, LINE_RINGING, 0);
    air.run(300, &mut log.f());
    let now = air.now();
    air.ms[0].act(t3ms::DO_CANCEL, 0, 0, 0, now);
    air.run(2000, &mut log.f());
    let c = log.phone_op(PH_CANCEL).expect("PH_CANCEL");
    assert_eq!(c.r#ref, e.r#ref);
}

/// The CallTimer_Parms carries T_MS-LINE_TIMER (table 7.70), and the call ends on it (6.6.2.3.1.6 a).
#[test]
fn line_timer() {
    let t = crate::t3site::CallTimers { emergency_ms: 300_000, packet_ms: 300_000, call_ms: 180_000, line_ms: 60_000 };
    let b = crate::t3site::call_timers(true, 3, 0x1234, &t);
    assert_eq!(crate::t3site::call_timers_of(&b)[3], Some(60), "T_MS-LINE_TIMER set");
    let mut s = site_with(|c| c.line_ms = 3000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001)], T0);
    register_all(&mut air, &mut log);
    let r = air.site.phone_call(1001);
    air.run(8000, &mut log.f());
    let end = log.phone_op(PH_END).expect("the line timer ends it");
    assert_eq!((end.r#ref, end.why), (r, CLOSE_TIMER));
}

/// An MS that left its phone call for the TSCC (it lost the payload) and asks for PSTNI again is granted back to
/// its call, on the same channel.
#[test]
fn ms_back_on_the_tscc_rejoins_its_call() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001), ms(1002)], T0);
    register_all(&mut air, &mut log);
    let r = air.site.phone_call(1002);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "the call goes on");
    let ch = air.ms[1].ch();
    let rand = Rand { service_options: 0, proxy: false, dep: 0, service_kind: 0, target: PSTNI, source: 1002 };
    air.site.rx_pdu(0, DT_CSBK, &rand.encode());
    let out = tscc_out(&mut air, &mut log, 500);
    let g: Vec<Grant> = csbks(&out).filter_map(Grant::decode).filter(|g| g.target == 1002).collect();
    assert!(!g.is_empty(), "a PV_GRANT back to its call");
    assert!(g.iter().all(|g| g.op == OP_PV_GRANT && g.source == PSTNI), "{g:?} (ch {ch})");
    assert!(acks(&out, 1002).is_empty(), "no refusal");
    air.site.phone_end(r);
}

/// A phone call beside the one payload slot of a composite TSCC (tier3.md 3.23, 3.19), with every setting that puts
/// a CSBK on a payload slot on. The call never takes the TSCC's slot: it lasts minutes, with no Aloha, access or
/// registration meanwhile. Its outbound is the line's voice from answer to clear, so no CSBK goes between its bursts,
/// and a quiet call isn't cleared as parked. A network call on the payload slot is cleared for it (RF beats the
/// network); a local call isn't: the phone call waits for it.
#[test]
fn phone_call_beside_a_busy_payload_slot() {
    const IDLE: u8 = 0;
    const NET: u8 = 1;
    const LOCAL: u8 = 2;
    for case in [IDLE, NET, LOCAL] {
        let mut s = site_with(|c| {
            c.composite = 1;
            c.composite_le = 1;
            c.payload_le = 1;
            c.park_ms = 2000;
            c.hang_ms = 1000;
        });
        let mut p = Policy::default_open();
        p.wide_tg = IdSet::of(&[(TG, TG)]);
        p.static_tg = IdSet::of(&[(TG, TG)]);
        s.policy_set(&p);
        s.set_link(true);
        let mut log = Log::default();
        // 1001 takes the phone call (not in TG 9); 1002 talks on TG 9 or follows the network's call
        let mut air = Air::new(&mut s, [Ms::new(1001, &[8], &[1, 2], 7), ms(1002)], T0);
        register_all(&mut air, &mut log);
        let now = air.now();
        match case {
            NET => air.site.net_group_in(77, 5555, TG, F_FROM_BM, now),
            LOCAL => {
                air.ms[1].act(t3ms::DO_GROUP, TG, 4000, 0, now);
            }
            _ => {}
        }
        if case != IDLE {
            assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "case {case}: TS2 busy");
            assert_eq!(air.ms[1].status().ch, 1, "case {case}: on TS2");
        }
        let r = air.site.phone_call(1001);
        let mut ch: Option<usize> = None;
        let mut between = 0;
        let end = air.now() + if case == LOCAL { 15_000 } else { 9000 };
        while air.now() < end {
            air.step(&mut log.f());
            assert!(!air.site.tscc_payload(), "case {case}: the TSCC's slot lent");
            if let Some(c) = ch {
                between += usize::from(air.last.ch[c].dt != 0);
            } else {
                // from the slot after it opened (the one before's last P_CLEAR goes out in the slot it opens)
                ch = log.phone_op(PH_CONNECT).map(|e| usize::from(e.ch));
                if ch.is_some() && case == LOCAL {
                    assert_eq!(air.ms[1].status().calls_done, 1, "case {case}: connected after 1002's call");
                }
            }
        }
        let c = ch.unwrap_or_else(|| panic!("case {case}: the phone call connected"));
        assert_eq!(c, 1, "case {case}: on TS2");
        assert_eq!(between, 0, "case {case}: CSBKs between the line's bursts");
        assert!(log.phone_op(PH_END).is_none(), "case {case}: the quiet call goes on");
        assert_eq!(air.ms[0].state(), t3ms::PAYLOAD, "case {case}");
        let preempted = log.0.iter().any(|e| e.r#type == EV_CH_CLOSE && e.why == CLOSE_PREEMPT);
        assert_eq!(preempted, case == NET, "case {case}: only the network's call cleared for it");
        air.site.phone_end(r);
        assert!(air.until(2000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE), "case {case}: P_CLEAR");
    }
}

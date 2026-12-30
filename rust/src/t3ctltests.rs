// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Scenario tests of the control channel features (docs/spec/fw/tier3.md section 12): emergency pre-emption, N
//! carriers, the broadcasts, power save, mass registration, the composite TSCC and duplex calls. The same air and
//! MS simulator as t3tests.rs; the helpers are this file's own.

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

/// n carriers, chan 1..=n, the TSCC on chan 1 LCN 0.
fn carriers(c: &mut Cfg, n: usize) {
    c.ncarriers = n as u8;
    for k in 1..n {
        let off = k as u32 * 25_000;
        c.carriers[k] = Carrier { tx_hz: 438_600_000 + off, rx_hz: 431_000_000 + off, chan: k as u16 + 1, tscc: 0, enabled: 1 };
    }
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
}

fn register_all<const N: usize>(air: &mut Air<N>, log: &mut Log) {
    let now = air.now();
    for (i, m) in air.ms.iter_mut().enumerate() {
        m.act(t3ms::DO_REGISTER, 0, 0, 0, now + 100 * i as i64);
    }
    assert!(air.until(30_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)), "registration");
}

// ── emergency pre-emption (361-4 6.4.14.3.1, 6.4.15) ──

/// One carrier: the only payload channel is the TSCC carrier's LCN 1, so the RC goes in the TSCC's slot.
#[test]
fn preemption_dekeys_the_talker_on_the_tscc_carrier() {
    let mut s = site_with(|c| c.preempt = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 30_000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_CALL));
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 11, 2000, t3ms::F_EMERGENCY, now);
    // the emergency is queued, the talker hears RC cease in the TSCC's slot, stops, P_CLEAR, then the grant
    let mut rc_slots = 0;
    let mut tscc_gave_way = false;
    let ok = air.until(10_000, &mut log.f(), |a| {
        if a.last.ch[0].rc != 0 {
            assert_eq!(a.last.ch[0].rc, RC_SEND | crate::t3rc::RC_CEASE);
            rc_slots += 1;
            tscc_gave_way |= a.last.tscc_dt == 0;
        }
        a.ms[2].state() == t3ms::PAYLOAD
    });
    assert!(ok, "the emergency call got the channel");
    assert!(rc_slots >= 1 && tscc_gave_way, "RC in the TSCC's slot: {rc_slots}");
    assert_eq!(air.ms[0].ceased(), 1, "the talker ceased");
    assert_eq!(air.ms[2].status().last_reason, R_QUEUED);
    let close = log.of(EV_CH_CLOSE);
    assert_eq!((close.len(), close[0].why, close[0].dst), (1, CLOSE_PREEMPT, TG));
    let opens = log.of(EV_CH_OPEN);
    assert_eq!(opens.iter().map(|e| (e.ch, e.dst)).collect::<Vec<_>>(), [(1, TG), (1, 11)]);
    assert!(opens[1].flags & F_EMERGENCY != 0);
    assert_eq!((opens[0].svc, opens[1].svc), (0, 0x80), "361-2 table 7.11: the LC's Emergency option");
    // the pre-empted parties went back to the TSCC on P_CLEAR
    assert!(air.ms[..2].iter().all(|m| m.status().clears == 1));
}

/// Two carriers, all three payload channels busy: the call in hang time goes first, without an RC.
#[test]
fn preemption_takes_a_hanging_call_first() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.preempt = 1;
        c.hang_ms = 20_000;
    });
    let mut log = Log::default();
    let ch = [1u16, 2];
    let mut air =
        Air::new(&mut s, [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[11], &ch), ms(1004, &[12], &ch)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 9, 30_000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 300); // talks 1 s, then hangs 20 s
    air.ms[2].act(t3ms::DO_GROUP, 11, 30_000, 0, now + 600);
    assert!(air.until(8000, &mut log.f(), |a| {
        let st = a.site.status();
        st.ch.iter().filter(|c| c.r#use == USE_CALL).count() == 2 && st.ch.iter().any(|c| c.r#use == USE_HANG && c.dst == 10)
    }));
    let now = air.now();
    air.ms[3].act(t3ms::DO_GROUP, 12, 2000, t3ms::F_EMERGENCY, now);
    let mut rc = 0;
    assert!(air.until(8000, &mut log.f(), |a| {
        rc += a.last.ch.iter().filter(|c| c.rc != 0).count();
        a.ms[3].state() == t3ms::PAYLOAD
    }));
    assert_eq!(rc, 0, "nobody to de-key");
    let close = log.of(EV_CH_CLOSE);
    assert_eq!((close.len(), close[0].why, close[0].dst), (1, CLOSE_PREEMPT, 10));
    assert!(air.ms[0].ceased() + air.ms[2].ceased() == 0, "the talkers go on");
    assert_eq!(air.ms[0].state(), t3ms::PAYLOAD);
}

/// Two carriers, three talkers: the RC goes on the alternate slot of a payload carrier (not the TSCC's).
#[test]
fn preemption_rc_on_the_payload_carrier() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.preempt = 1;
    });
    let mut log = Log::default();
    let ch = [1u16, 2];
    let mut air =
        Air::new(&mut s, [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[11], &ch), ms(1004, &[12], &ch)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    for i in 0..3 {
        air.ms[i].act(t3ms::DO_GROUP, 9 + i as u32, 30_000, 0, now + 300 * i as i64);
    }
    assert!(air.until(8000, &mut log.f(), |a| a.site.status().ch.iter().filter(|c| c.r#use == USE_CALL).count() == 3));
    let now = air.now();
    air.ms[3].act(t3ms::DO_GROUP, 12, 2000, t3ms::F_EMERGENCY, now);
    let mut rc_ch = None;
    assert!(air.until(8000, &mut log.f(), |a| {
        if let Some(i) = a.last.ch.iter().position(|c| c.rc != 0) {
            rc_ch = Some(i);
        }
        a.ms[3].state() == t3ms::PAYLOAD
    }));
    // the oldest call whose talker hears a payload slot: tg 10 on chan 2 LCN 0, its RC on chan 2 LCN 1
    let close = log.of(EV_CH_CLOSE);
    assert_eq!((close.len(), close[0].ch, close[0].dst, close[0].why), (1, 2, 10, CLOSE_PREEMPT));
    assert_eq!(rc_ch, Some(3));
    assert_eq!(air.ms[1].ceased(), 1);
    let open = log.of(EV_CH_OPEN);
    assert_eq!((open[3].ch, open[3].dst), (2, 12));
}

/// A talker that ignores the RC (6.4.14.0: an MS without it): P_CLEAR goes out after the de-key wait, but the
/// emergency call gets the channel only once the inbound stops (6.4.14.3.1, "following the cessation of inbound
/// PDUs"), never on top of the talker.
#[test]
fn preemption_waits_for_a_talker_that_wont_cease() {
    let mut s = site_with(|c| c.preempt = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 9000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_CALL));
    air.ms[0].rc_deaf(true);
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 11, 2000, t3ms::F_EMERGENCY, now);
    let (mut talker_end, mut cleared, mut granted) = (0, 0, 0);
    while air.now() < now + 12_000 {
        air.step(&mut log.f());
        let t = air.now();
        if air.inbound[0].is_some() {
            talker_end = t;
        }
        if cleared == 0 && air.site.status().ch[1].r#use == USE_CLEAR {
            cleared = t;
        }
        if granted == 0 && air.ms[2].state() == t3ms::PAYLOAD {
            granted = t;
        }
    }
    assert!(granted != 0, "the emergency call got the channel");
    assert_eq!(air.ms[0].ceased(), 0, "deaf to the RC");
    assert!(cleared != 0 && cleared < talker_end, "P_CLEAR went out over the talker");
    assert!(granted > talker_end, "the grant only after the talker stopped: granted {granted}, talker until {talker_end}");
    let opens = log.of(EV_CH_OPEN);
    assert_eq!(opens.iter().map(|e| (e.ch, e.dst)).collect::<Vec<_>>(), [(1, TG), (1, 11)]);
}

/// Two carriers, three talkers, the first victim deaf to the RC: its channel is held, and another call is
/// pre-empted for the emergency in the meantime.
#[test]
fn preemption_takes_another_call_while_one_is_held() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.preempt = 1;
    });
    let mut log = Log::default();
    let ch = [1u16, 2];
    let mut air =
        Air::new(&mut s, [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[11], &ch), ms(1004, &[12], &ch)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    for i in 0..3 {
        air.ms[i].act(t3ms::DO_GROUP, 9 + i as u32, 30_000, 0, now + 300 * i as i64);
    }
    assert!(air.until(8000, &mut log.f(), |a| a.site.status().ch.iter().filter(|c| c.r#use == USE_CALL).count() == 3));
    air.ms[1].rc_deaf(true); // the first victim (preemption_rc_on_the_payload_carrier)
    let now = air.now();
    air.ms[3].act(t3ms::DO_GROUP, 12, 2000, t3ms::F_EMERGENCY, now);
    assert!(air.until(12_000, &mut log.f(), |a| a.ms[3].state() == t3ms::PAYLOAD));
    let st = air.site.status();
    assert_eq!(st.ch[2].r#use, USE_CLEAR, "the deaf talker's channel still held");
    assert!(air.ms[1].ceased() == 0 && air.inbound[1].is_some(), "it still talks");
    let open = log.of(EV_CH_OPEN);
    let em = open.iter().find(|e| e.dst == 12).unwrap();
    assert_ne!(em.ch, 2, "not on the held channel");
    assert_eq!(air.ms.iter().map(|m| m.ceased()).sum::<u32>(), 1, "a second talker de-keyed");
}

/// Off (the default), an emergency waits in the queue as before; an emergency call is never pre-empted.
#[test]
fn preemption_off_and_emergency_calls_kept() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 8000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 11, 1000, t3ms::F_EMERGENCY, now + 1500);
    air.run(5000, &mut log.f());
    assert!(log.of(EV_CH_CLOSE).is_empty());
    assert_eq!(air.ms[1].status().last_reason, R_QUEUED);

    let mut s = site_with(|c| c.preempt = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 8000, t3ms::F_EMERGENCY, now);
    air.ms[1].act(t3ms::DO_GROUP, 11, 1000, t3ms::F_EMERGENCY, now + 1500);
    air.run(5000, &mut log.f());
    assert!(log.of(EV_CH_CLOSE).is_empty(), "an emergency call isn't pre-empted");
    assert_eq!(air.ms[0].ceased(), 0);
}

/// 6.6.2.3.1.6 b: a P_MAINT DISCON from any party clears the call: each MS sends them when its call timer runs out
/// (6.6.2.3.2.9 c), a talkgroup call's listeners too, with the CallTimer_Parms broadcast or without it.
#[test]
fn any_partys_discon_clears_the_call() {
    for bcast in [true, false] {
        let mut s = site_with(|c| {
            if !bcast {
                c.call_timers_ms = 0;
            }
        });
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[TG], &[1])], T0);
        register_all(&mut air, &mut log);
        let now = air.now();
        air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
        assert!(air.until(8000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD));
        air.run(2000, &mut log.f());
        assert!(log.of(EV_CH_CLOSE).is_empty());
        let ch = air.ms[2].status().ch as usize;
        let m = Maint { kind: MAINT_DISCON, target: TSI, source: 1003 }; // a listener's
        air.site.rx_pdu(ch, DT_CSBK, &m.encode());
        air.run(1000, &mut log.f());
        let why: Vec<u8> = log.of(EV_CH_CLOSE).iter().map(|e| e.why).collect();
        assert_eq!(why, [CLOSE_DISCON], "broadcast {bcast}");
    }
}

/// An upgraded call ends no later than the emergency call timer from the upgrade: a late entrant on a plain
/// Late_Entry grant fixes T_EMERG_TIMER from it, and its P_MAINT DISCON would end the call for all.
#[test]
fn an_upgraded_call_ends_by_the_emergency_timer() {
    let mut s = site_with(|c| {
        c.call_ms = 60_000;
        c.emergency_call_ms = 8000;
        c.hang_ms = 30_000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 3000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, TG, 500, t3ms::F_EMERGENCY, now + 1000);
    // (60 s call timer, 30 s hang: only the emergency timer from the upgrade, at 9 s, ends it by 12 s)
    air.run(12_000, &mut log.f());
    let close = log.of(EV_CH_CLOSE);
    assert_eq!(close.len(), 1, "the call ends on the emergency timer");
    assert!(matches!(close[0].why, CLOSE_TIMER | CLOSE_DISCON), "on the call timer: {}", close[0].why);
    assert!(air.ms.iter().all(|m| m.state() == t3ms::IDLE));
}

#[test]
fn emergency_upgrades_an_open_group_call() {
    let mut s = site_with(|c| {
        c.call_ms = 4000;
        c.emergency_call_ms = 60_000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 3000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, TG, 500, t3ms::F_EMERGENCY, now + 1000);
    air.run(12_000, &mut log.f());
    let grants: Vec<_> = log.of(EV_ACTIVITY).into_iter().filter(|e| e.kind == ACT_GRANT).collect();
    assert!(grants.iter().any(|e| e.src == 1002 && e.flags & (F_LATE | F_EMERGENCY) == F_LATE | F_EMERGENCY));
    // 361-2 table 7.11: an LC the site makes for the call from then on carries Emergency (the radio layer takes it
    // from the grant's svc)
    assert_eq!(log.of(EV_CH_OPEN)[0].svc, 0, "a normal call at first");
    assert!(grants.iter().any(|e| e.src == 1002 && e.svc == 0x80));
    // the call keeps the timer it started with (4 s): A's, which the site broadcast, ends with it; B got the time
    // left (rounded up) before its grant (6.6.2.4.2), so the call's end clears it
    let close = log.of(EV_CH_CLOSE);
    assert_eq!(close.len(), 1);
    assert!(matches!(close[0].why, CLOSE_TIMER | CLOSE_DISCON), "on the call timer: {}", close[0].why);
    assert!(air.ms.iter().all(|m| m.state() == t3ms::IDLE));
}

/// An emergency past a full queue when pre-emption is on.
#[test]
fn emergency_past_a_full_queue() {
    let mut s = site_with(|c| {
        c.preempt = 1;
        c.queue_max = 1;
    });
    let mut log = Log::default();
    let mut air =
        Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1]), ms(1003, &[11], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 20_000, 0, now);
    air.ms[1].act(t3ms::DO_GROUP, 10, 1000, 0, now + 1000);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].status().last_reason == R_QUEUED));
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 11, 1000, t3ms::F_EMERGENCY, now);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD));
    // and the queued normal call is still waiting behind it
    assert_eq!(air.ms[1].state(), t3ms::WAITING);
}

// ── status delivery and the emergency alarm (361-4 6.6.6.1, 6.6.6.3) ──

fn statuses(log: &Log) -> Vec<(u8, u32, u32, u8, bool)> {
    let acts = log.of(EV_ACTIVITY);
    acts.iter().filter(|e| e.kind == ACT_STATUS).map(|e| (e.op, e.src, e.dst, e.reason, e.flags & F_GROUP != 0)).collect()
}

/// The emergency alarm to a talkgroup: its members store it, nobody answers, the caller gets C_ACKD.
#[test]
fn emergency_alarm_to_a_talkgroup() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act_status(STATUS_EMERGENCY_ALARM, true, TG, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    air.run(500, &mut log.f());
    assert_eq!(air.ms[0].status().last_reason, R_MESSAGE_ACCEPTED);
    assert_eq!(air.ms[1].statuses(), (1, (1001, TG, STATUS_EMERGENCY_ALARM)));
    assert_eq!(air.ms[2].statuses().0, 0, "another talkgroup's member");
    assert_eq!(statuses(&log), [(STATUS_EMERGENCY_ALARM, 1001, TG, R_MESSAGE_ACCEPTED, true)]);
    assert!(log.of(EV_LOG).iter().any(|e| e.text().contains("emergency alarm from 1001")));
    // and the cancel to the TSCC: a system message, taken there
    let now = air.now();
    air.ms[0].act_status(STATUS_CANCEL_ALARM, false, TSI, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_done == 2));
    assert_eq!(statuses(&log)[1], (STATUS_CANCEL_ALARM, 1001, TSI, R_MESSAGE_ACCEPTED, false));
}

/// A status to an MS: C_AHOY, its C_ACKU mirrored to the caller; refused, its C_NACKU mirrored; silent, MSaway.
#[test]
fn status_to_an_ms() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act_status(42, false, 1002, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    assert_eq!(air.ms[0].status().last_reason, R_MS_ACCEPTED);
    assert_eq!(air.ms[1].statuses(), (1, (1001, 1002, 42)));
    air.ms[1].set_answer(t3ms::ANSWER_REFUSE, 0);
    let now = air.now();
    air.ms[0].act_status(7, false, 1002, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_failed == 1));
    assert_eq!(air.ms[0].status().last_reason, R_RECIPIENT_REFUSED);
    air.ms[1].set_answer(t3ms::ANSWER_SILENT, 0);
    let now = air.now();
    air.ms[0].act_status(8, false, 1002, now);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[0].status().calls_failed == 2));
    assert_eq!(air.ms[0].status().last_reason, R_MSAWAY);
    assert_eq!(air.ms[1].statuses().0, 3, "each C_AHOY heard");
    let st = statuses(&log);
    assert_eq!(st.iter().map(|s| (s.0, s.3)).collect::<Vec<_>>(), [(42, R_MS_ACCEPTED), (7, R_RECIPIENT_REFUSED), (8, R_MSAWAY)]);
}

/// A status to an MS in a call waits (C_QACKD) until it's back on the TSCC; polling and unknown MSs are refused.
#[test]
fn status_stored_while_the_called_ms_talks() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1]), ms(1003, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[1].act(t3ms::DO_GROUP, 10, 3000, 0, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    let now = air.now();
    air.ms[0].act_status(STATUS_EMERGENCY_ALARM, false, 1002, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().last_reason == R_QUEUED_BUSY));
    assert_eq!(air.ms[1].statuses().0, 0);
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    assert_eq!(air.ms[0].status().last_reason, R_MS_ACCEPTED);
    assert_eq!(air.ms[1].statuses(), (1, (1001, 1002, STATUS_EMERGENCY_ALARM)));
    // a poll (127) is answered by the polled MS (6.6.6.2); an MS not registered here, with no network to look in,
    // is NoregMSaway_Refused (table 7.29: not in radio contact and not registered)
    let now = air.now();
    air.ms[0].act_status(127, false, 1002, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_done == 2));
    assert_eq!(air.ms[0].status().last_reason, crate::t3udt::R_POLL_MS);
    let now = air.now();
    air.ms[0].act_status(5, false, 1999, now);
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_failed == 1));
    assert_eq!(air.ms[0].status().last_reason, R_NOREG_MSAWAY);
}

#[test]
fn status_pdus_round_trip() {
    for st in [0u8, 1, 42, 99, 124, 126] {
        for group in [false, true] {
            let r = Rand::decode(&status_rand(st, group, 9, 1001).encode()).unwrap();
            assert_eq!((r.service_kind, r.service_options & 0x40 != 0, status_of(&r)), (SK_STATUS, group, st));
            let a = Ahoy::decode(&status_ahoy(st, group, 9, 1001).encode()).unwrap();
            assert_eq!((a.service_kind, a.group, ahoy_status(&a)), (SK_STATUS, group, st));
        }
    }
    // table 6.57: 126 = 111 1110b: STATUS(5) 11111 in Service_Options' low bits, STATUS(2) 10
    let r = status_rand(126, false, 9, 1001);
    assert_eq!((r.service_options, r.dep), (0x1F, 0b10));
}

// ── N carriers ──

/// Three carriers, five payload channels: five calls fill them, a sixth queues and gets the first freed; a carrier
/// out of service isn't granted.
#[test]
fn three_carriers_fill_queue_and_free() {
    let mut s = site_with(|c| carriers(c, 3));
    let mut log = Log::default();
    let ch = [1u16, 2, 3];
    let mut air = Air::new(
        &mut s,
        [ms(1001, &[10], &ch), ms(1002, &[11], &ch), ms(1003, &[12], &ch), ms(1004, &[13], &ch), ms(1005, &[14], &ch), ms(1006, &[15], &ch)],
        T0,
    );
    register_all(&mut air, &mut log);
    let now = air.now();
    for i in 0..5 {
        let talk = if i == 2 { 2000 } else { 30_000 };
        air.ms[i].act(t3ms::DO_GROUP, 10 + i as u32, talk, 0, now + 200 * i as i64);
    }
    air.ms[5].act(t3ms::DO_GROUP, 15, 1000, 0, now + 1500);
    assert!(air.until(4000, &mut log.f(), |a| a.ms[5].status().last_reason == R_QUEUED));
    let busy: Vec<_> = air.ms[..5].iter().map(|m| (m.state(), m.ch())).collect();
    assert!(busy.iter().all(|&(st, _)| st == t3ms::PAYLOAD), "{busy:?}");
    let mut chs: Vec<_> = busy.iter().map(|&(_, c)| c).collect();
    chs.sort();
    assert_eq!(chs, [1, 2, 3, 4, 5]);
    // the 2 s call ends (hang 3 s): the queued one takes its channel
    let freed = air.ms[2].ch();
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[5].state() == t3ms::PAYLOAD));
    assert_eq!(air.ms[5].ch(), freed);

    // carrier 3 out of service: only channels 1-3
    let mut s = site_with(|c| {
        carriers(c, 3);
        c.carriers[2].enabled = 0;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[10], &ch), ms(1002, &[11], &ch), ms(1003, &[12], &ch), ms(1004, &[13], &ch)], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    for i in 0..4 {
        air.ms[i].act(t3ms::DO_GROUP, 10 + i as u32, 30_000, 0, now + 200 * i as i64);
    }
    assert!(air.until(4000, &mut log.f(), |a| a.ms[3].status().last_reason == R_QUEUED));
    let mut chs: Vec<_> = air.ms[..3].iter().map(|m| m.ch()).collect();
    chs.sort();
    assert_eq!(chs, [1, 2, 3]);
}

/// Four carriers: the Chan_Freq broadcast names each carrier's frequencies in turn.
#[test]
fn four_carriers_chan_freq_each() {
    let mut s = site_with(|c| {
        carriers(c, 4);
        c.chan_freq_ms = 2000;
    });
    let mut seen = [false; 5];
    let mut air = Air::new(&mut s, [ms(1001, &[10], &[1, 2, 3, 4])], T0);
    let mut hdr = false;
    for _ in 0..400 {
        air.step(&mut |_| {});
        let o = air.last;
        if o.tscc_dt == DT_MBC_HDR {
            hdr = Bcast::decode(&o.tscc_pdu).is_some_and(|b| b.ann == BC_CHAN_FREQ);
        } else if o.tscc_dt == DT_MBC_CONT && hdr {
            let ap = BcAp::decode(&o.tscc_pdu).unwrap();
            assert_eq!(ap.rx_hz, if ap.chan == 1 { 438_750_000 } else { 438_600_000 + (ap.chan as u32 - 1) * 25_000 }, "{ap:?}");
            seen[ap.chan as usize] = true;
        }
    }
    assert_eq!(seen, [false, true, true, true, true]);
}

// ── C_BCAST announcements, mass re-registration, power save (6.7.1, 6.4.5, 6.4.7) ──

fn regs(log: &Log, from: usize) -> Vec<u32> {
    log.0[from..].iter().filter(|e| e.r#type == EV_ACTIVITY && e.kind == ACT_REG && e.op == REG_REGISTER).map(|e| e.src).collect()
}

/// Mass re-registration (6.4.5): every MS re-registers within the window; one MS by its address; a Reg_Window 0
/// cancels the pending ones.
#[test]
fn mass_reregistration() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[10], &[1]), ms(1004, &[10], &[1])], T0);
    register_all(&mut air, &mut log);
    let mark = log.0.len();
    assert!(air.site.command("mass_reg", 10, 0));
    air.run(14_000, &mut log.f());
    let mut r = regs(&log, mark);
    r.sort();
    assert_eq!(r, [1001, 1002, 1003, 1004], "each once in the 10 s window");
    assert!(air.ms.iter().all(|m| m.mass_regs() == 1 && m.status().registered != 0));
    assert!(air.ms.iter().all(|m| m.bcasts(BC_MASS_REG) >= 2), "repeated, the repeats ignored");
    // one MS (Mask 24)
    let mark = log.0.len();
    assert!(air.site.command("mass_reg", 2, 1003));
    air.run(5000, &mut log.f());
    assert_eq!(regs(&log, mark), [1003]);
    // a long window, then cancelled: nobody registers
    let mark = log.0.len();
    assert!(air.site.command("mass_reg", 1000, 0));
    air.run(4000, &mut log.f());
    assert!(air.site.command("mass_reg", 0, 0));
    air.run(5000, &mut log.f());
    let early = regs(&log, mark).len();
    air.run(30_000, &mut log.f());
    assert_eq!(regs(&log, mark).len(), early, "none after the cancel");
}

/// Mass re-registration with power save (6.4.5.1, 6.4.7): sleeping MSs hear the demand in their wake frames (one
/// sent in each frame of the longest cycle, the window stretched to it), so each MS, asleep or not, registers once.
#[test]
fn mass_reregistration_with_power_save() {
    let mut s = site_with(|c| c.power_save = 3);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[10], &[1])], T0);
    air.ms[1].set_power_save(2); // 1:4
    air.ms[2].set_power_save(3); // 1:8, the site's longest
    register_all(&mut air, &mut log);
    assert!(air.ms[1].power_save().1 > 0 && air.ms[2].power_save().1 > 0, "both granted power save");
    air.run(3000, &mut log.f()); // asleep
    let mark = log.0.len();
    assert!(air.site.command("mass_reg", 2, 0));
    air.run(20_000, &mut log.f());
    let mut r = regs(&log, mark);
    r.sort();
    assert_eq!(r, [1001, 1002, 1003], "each once, the sleeping ones too");
    assert!(air.ms.iter().all(|m| m.mass_regs() == 1 && m.status().registered != 0));
    assert!(air.ms.iter().all(|m| m.bcasts(BC_MASS_REG) >= 1));
}

/// At start (services.mass_reg_at_start_s): the MSs a restarted site no longer knows register again.
#[test]
fn mass_reregistration_at_start() {
    let mut s = site_with(|c| c.mass_reg_start = reg_window_of(5.0));
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    // they heard the site before: simply confirmed on it, not registered
    air.run(8000, &mut log.f());
    let mut r = regs(&log, 0);
    r.sort();
    assert_eq!(r, [1001, 1002]);
}

/// CallTimer_Parms (6.7.1.2) carries the site's call timers as annex A tokens.
#[test]
fn call_timer_parms_broadcast() {
    let mut s = site_with(|c| c.call_timers_ms = 2000);
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let mut got = None;
    for _ in 0..200 {
        air.step(&mut |_| {});
        let o = air.last;
        if let Some(b) = (o.tscc_dt == DT_CSBK).then(|| Bcast::decode(&o.tscc_pdu)).flatten() {
            if b.ann == BC_CALL_TIMERS {
                got = Some(call_timers_of(&b));
            }
        }
    }
    // the defaults: emergency 300 s, packet 300 s, MS-MS 300 s, line 10 min; none left to the MS
    assert_eq!(got, Some([Some(300), Some(300), Some(300), Some(600)]));
    assert!(air.ms[0].bcasts(BC_CALL_TIMERS) >= 2);
}

fn nb(syscode: u16, chan: u16, active: Option<bool>) -> Neighbor {
    Neighbor {
        syscode,
        chan,
        active_known: active.is_some() as u8,
        active: active.unwrap_or(false) as u8,
        cc: cfg_default().cc,
        ..Default::default()
    }
}

/// Vote_Now (6.7.1.3) for each adjacent site, then VOTE_BLK frames (the default 6) of C_ALOHA that lets no MS in,
/// one TSCC slot each, and no more.
#[test]
fn vote_now_blocks_random_access() {
    let mut s = site_with(|c| {
        c.vote_now_ms = 2000;
        c.adjacent_ms = 0;
    });
    s.set_neighbors(&[nb(0x0123, 21, Some(true)), nb(0x0456, 22, None)]);
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let mut chans = Vec::new();
    let mut after = -1; // TSCC blocks checked after a Vote_Now
    let mut blocked = 0;
    for _ in 0..400 {
        air.step(&mut |_| {});
        let o = air.last;
        if air.k & 1 == 0 {
            continue; // slot k - 1 was odd: no TSCC block
        }
        let held = Aloha::decode(&o.tscc_pdu).is_some_and(|a| (a.mask, a.addr) == (24, ADRNULL));
        if after > 0 {
            assert!(held, "only a C_ALOHA that lets no MS in");
            after -= 1;
            blocked += 1;
        } else if after == 0 {
            assert!(!held, "random access again after VOTE_BLK frames");
            after = -1;
        } else if let Some(b) = Bcast::decode(&o.tscc_pdu).filter(|b| b.ann == BC_VOTE_NOW) {
            chans.push(b.parms2 & 0xFFF);
            after = 6;
        }
    }
    assert!(chans.len() >= 4 && chans.contains(&21) && chans.contains(&22), "{chans:?}");
    assert!(blocked >= 24);
}

/// Ann_WD_TSCC (6.7.1.1): the adjacent TSCCs two to a CSBK; a site known to be off is withdrawn.
#[test]
fn ann_wd_tscc_broadcast() {
    let mut s = site_with(|c| c.ann_tscc_ms = 2000);
    s.set_neighbors(&[nb(0x0123, 21, Some(true)), nb(0x0456, 22, Some(false)), nb(0x0789, 23, None)]);
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1])], T0);
    let mut seen = Vec::new();
    for _ in 0..200 {
        air.step(&mut |_| {});
        let o = air.last;
        if let Some(b) = (o.tscc_dt == DT_CSBK).then(|| Bcast::decode(&o.tscc_pdu)).flatten().filter(|b| b.ann == BC_ANN_WD_TSCC) {
            seen.push((b.parms1, b.parms2));
        }
    }
    let cc = u16::from(cfg_default().cc);
    assert!(seen.contains(&(cc << 6 | 1, 21 << 12 | 22)), "21 added, 22 withdrawn: {seen:x?}");
    assert!(seen.contains(&(cc << 6, 23 << 12)), "23 alone, CH_2 CHNULL: {seen:x?}");
}

/// Power save (6.4.7): the offset in the registration's C_ACKD; C_AHOYs to the sleeping MS only in its wake
/// frame; a call and a status reach it; a ratio over services.power_save gets offset 0.
#[test]
fn power_save_wake_frames() {
    let mut s = site_with(|c| c.power_save = 3);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[10], &[1]), ms(1003, &[11], &[1])], T0);
    air.ms[1].set_power_save(2); // 1:4
    air.ms[2].set_power_save(4); // 1:16: over the site's 1:8
    register_all(&mut air, &mut log);
    let (rq, off) = air.ms[1].power_save();
    assert!(rq == 2 && (1..=3).contains(&off), "{rq} {off}");
    assert_eq!(air.site.power_save_of(1002), (2, off));
    assert_eq!(air.ms[2].power_save(), (4, 0), "registered, power save not available");
    // let it fall asleep, then call it: every C_AHOY to it is in its wake frame
    air.run(3000, &mut log.f());
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 1000, 0, now);
    let mut ahoys = 0;
    for _ in 0..400 {
        air.step(&mut log.f());
        let o = air.last;
        if let Some(a) = (air.k & 1 == 1 && o.tscc_dt == DT_CSBK).then(|| Ahoy::decode(&o.tscc_pdu)).flatten() {
            if a.target == 1002 && ahoys == 0 {
                assert!(ps_wake(air.k - 1, rq, off), "the first C_AHOY in the wake frame, slot {}", air.k - 1);
            }
            ahoys += (a.target == 1002) as u32;
        }
        if air.ms[1].state() == t3ms::PAYLOAD {
            break;
        }
    }
    assert!(ahoys >= 1 && air.ms[1].state() == t3ms::PAYLOAD, "the called MS woke and joined");
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    // and a status after it fell asleep again
    air.run(4000, &mut log.f());
    let now = air.now();
    air.ms[0].act_status(9, false, 1002, now);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[0].status().calls_done == 2));
    assert_eq!(air.ms[1].statuses(), (1, (1001, 1002, 9)));
    // packet data (its C_AHOY), UDT short data (the C_UDTHD) and a UDT poll (its C_AHOY), each after it fell asleep
    // again: the first PDU to it in its wake frame
    assert!(air.ms[1].set_poll_reply(4, b"awake"));
    for (n, what) in [(3, "packet data"), (4, "short data"), (5, "a poll")] {
        air.run(4000, &mut log.f());
        // start just after its wake frame: the next is 3 frames (1.44 s) away, past the caller's random access
        while !ps_wake(air.k, rq, off) {
            air.step(&mut log.f());
        }
        while ps_wake(air.k, rq, off) {
            air.step(&mut log.f());
        }
        let now = air.now();
        match n {
            3 => assert!(air.ms[0].send_data(1002, 0, b"ps data", now)),
            4 => assert!(air.ms[0].send_sdm(1002, 0, 4, b"ps text", now)),
            _ => assert!(air.ms[0].send_upoll(1002, 4, 1, now)),
        }
        let mut first = None;
        let mut waited = false; // a poll: C_WACKD to the caller while its C_AHOY waits for the wake frame
        let end = air.now() + 12_000;
        while air.now() < end && air.ms[0].status().calls_done < n {
            air.step(&mut log.f());
            let o = air.last;
            if first.is_none() && air.k & 1 == 1 {
                let to = match o.tscc_dt {
                    DT_CSBK => Ahoy::decode(&o.tscc_pdu).map(|a| a.target),
                    crate::t3udt::DT_DATA_HDR => crate::t3udt::UdtHead::decode(&o.tscc_pdu).map(|h| h.target),
                    _ => None,
                };
                if to == Some(1002) {
                    first = Some(air.k - 1);
                }
                let ack = (o.tscc_dt == DT_CSBK).then(|| Ack::decode(&o.tscc_pdu)).flatten();
                waited |= ack.is_some_and(|a| a.target == 1001 && a.reason == R_WAIT);
            }
        }
        assert_eq!(air.ms[0].status().calls_done, n, "{what} done");
        let k = first.unwrap_or_else(|| panic!("{what}: nothing to it"));
        assert!(ps_wake(k, rq, off), "{what}: the first PDU to it in its wake frame, slot {k}");
        assert!(n != 5 || waited, "{what}: C_WACKD to the caller before the C_AHOY");
    }
    assert_eq!(air.ms[1].inbox().map(|(h, _, _)| h.source), Some(1001));
    assert_eq!(air.ms[0].inbox().map(|(h, _, _)| h.source), Some(1002), "the poll's answer");
}

/// A short LC on air 1 slot early to 3 late (a modem whose CACH cycle isn't known): what waits for the wake frame, a
/// C_AHOY and a group grant, still goes inside the frame the sleeping MS counts.
#[test]
fn power_save_with_a_late_short_lc() {
    for late in -1..=3 {
        let mut s = site_with(|c| c.power_save = 3);
        s.set_slc_late(4);
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
        air.ms[1].set_power_save(2);
        air.ms[1].set_slc_late(late);
        let now = air.now();
        for (i, m) in air.ms.iter_mut().enumerate() {
            m.act(t3ms::DO_REGISTER, TG, 0, 0, now + 100 * i as i64);
        }
        assert!(air.until(30_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)));
        let (rq, off) = air.ms[1].power_save();
        assert!(rq == 2 && off != 0);
        for n in 1..=12 {
            air.run(4000 + 130 * i64::from(n), &mut log.f()); // asleep; the next at another place in the cycle
            let now = air.now();
            if n % 2 == 0 {
                air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
            } else {
                air.ms[0].act_status(9, false, 1002, now);
            }
            let mut first = None;
            assert!(air.until(12_000, &mut log.f(), |a| {
                let o = a.last;
                if first.is_none() && a.k & 1 == 1 && o.tscc_dt == DT_CSBK {
                    let to = Ahoy::decode(&o.tscc_pdu).map(|x| x.target);
                    let g = Grant::decode(&o.tscc_pdu).map(|g| g.target);
                    if to == Some(1002) || g == Some(TG) {
                        first = Some(a.k - 1);
                    }
                }
                a.ms[0].status().calls_done == n
            }));
            let k = first.expect("sent to it");
            assert!(ps_wake(k - late, rq, off), "late {late}, {n}: slot {k} not in its frame");
        }
    }
}

/// Power save and group calls (6.4.7.1: a transaction to a sleeping "group of MSs shall be queued on the TSCC until
/// the designated power save frame"): the call to a talkgroup whose members sleep waits for their wake frame, so its
/// first grant reaches them. With no wait (services.power_save_group_hold_s 0, as for a call from another site), the
/// grant repeat goes in their wake frame, though timers.grant_every_s is 5 s. The record keeps the grant: a site
/// that loads it pages the MS in the same frame.
#[test]
fn power_save_group_call_waits_for_the_wake_frame() {
    for hold in [true, false] {
        let mut s = site_with(|c| {
            c.power_save = 3;
            c.grant_every_ms = 5000;
            if !hold {
                c.ps_hold_ms = 0;
            }
        });
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1]), ms(1003, &[TG], &[1])], T0);
        air.ms[1].set_power_save(2); // 1:4, 1.92 s
        air.ms[2].set_power_save(2);
        let now = air.now();
        for (i, m) in air.ms.iter_mut().enumerate() {
            m.act(t3ms::DO_REGISTER, TG, 0, 0, now + 100 * i as i64); // subscribed to TG
        }
        assert!(air.until(30_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)));
        let (rq, off) = air.ms[1].power_save();
        assert!(rq == 2 && off != 0, "{rq} {off}");
        assert_eq!(air.ms[2].power_save(), (rq, off), "one talkgroup subscribed, one wake frame");
        air.run(3000, &mut log.f()); // asleep
        assert!((0..8).all(|d| !ps_wake(air.k + d, rq, off)), "not in the wake frame yet: try another start");
        let t0 = air.now();
        air.ms[0].act(t3ms::DO_GROUP, TG, 3000, 0, t0);
        let mut first = None;
        let joined = air.until(4000, &mut log.f(), |a| {
            let o = a.last;
            if first.is_none() && o.tscc_dt == DT_CSBK && Grant::decode(&o.tscc_pdu).is_some_and(|g| g.target == TG) {
                first = Some((a.k - 1, a.now()));
            }
            a.ms[1].state() == t3ms::PAYLOAD && a.ms[2].state() == t3ms::PAYLOAD
        });
        let (k, at) = first.expect("a grant");
        assert!(joined, "hold {hold}: the sleepers joined within 4 s (the grant repeat is 5 s)");
        if hold {
            assert!(ps_wake(k, rq, off), "the first grant in their wake frame, slot {k}");
            assert!(at - t0 > 100, "it waited: {} ms", at - t0);
            assert!(air.now() - at < 400, "they took the first grant: joined {} ms after it", air.now() - at);
        } else {
            assert!(at - t0 < 300, "no wait: the grant at once ({} ms)", at - t0);
        }
        assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
        if !hold {
            continue;
        }
        let r = air.site.record(1002).expect("a record");
        assert_eq!((r.ps_rq, r.ps_off), (rq, off), "the record holds the grant");
        let mut s2 = site_with(|c| c.power_save = 3);
        assert!(s2.load_record(&r, 0));
        assert_eq!(s2.power_save_of(1002), (rq, off), "and a site that loads it");
    }
}

// ── the composite TSCC (361-4 5.3.2) ──

/// Two carriers, three payload channels busy with A, B and C's calls: D's call takes the TSCC's own slot (5.3.2),
/// D talks there and E, idle on the TSCC, waits through it on P_SYS_Parms (Payload Channel Type 1) rather than
/// hunting. After D's call the TSCC is back: E's call goes through it.
#[test]
fn composite_tscc_carries_the_fourth_call() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.composite = 1;
    });
    let mut log = Log::default();
    let ch = [1, 2];
    let mut air = Air::new(
        &mut s,
        [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[11], &ch), ms(1004, &[12], &ch), ms(1005, &[13], &ch)],
        T0,
    );
    register_all(&mut air, &mut log);
    let now = air.now();
    for (i, tg) in [9, 10, 11].into_iter().enumerate() {
        air.ms[i].act(t3ms::DO_GROUP, tg, 20_000, 0, now + 600 * i as i64);
    }
    assert!(
        air.until(10_000, &mut log.f(), |a| (0..3).all(|i| a.ms[i].state() == t3ms::PAYLOAD)),
        "three calls on the three payload channels"
    );
    let now = air.now();
    air.ms[3].act(t3ms::DO_GROUP, 12, 10_000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[3].state() == t3ms::PAYLOAD), "D granted");
    assert_eq!(air.ms[3].status().ch, 0, "D on the TSCC's slot");
    assert!(air.until(500, &mut log.f(), |a| a.site.tscc_payload()), "the slot turns payload after its grants");
    // through D's call (longer than the MS's hunt, 100 TSCC slots): E stays on the TSCC
    let mut rev_slots = 0;
    let ok = air.until(15_000, &mut log.f(), |a| {
        assert_eq!(a.ms[4].status().ch, 0, "E hunted");
        rev_slots += (a.last.rev != 0) as u32;
        a.ms[3].status().calls_done == 1
    });
    assert!(ok, "D's call done");
    assert!(rev_slots > 200, "{rev_slots} slots reverted");
    assert!(air.until(3000, &mut log.f(), |a| !a.site.tscc_payload() && a.ms[3].state() == t3ms::IDLE));
    let now = air.now();
    air.ms[4].act(t3ms::DO_GROUP, 13, 2000, 0, now);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[4].state() == t3ms::PAYLOAD), "the TSCC answers again");
}

/// A one-carrier site with the composite TSCC on, as on day 1 (TS1 the TSCC, TS2 the only payload channel), five
/// MSs registered (A on TG 9, B on TG 10, C, D, E with none), and A's call on TG 9 holding TS2 for `talk_ms`.
fn one_carrier_busy<'a>(log: &mut Log, s: &'a mut Site, talk_ms: u32) -> Air<'a, 5> {
    let ch = [1];
    let mut air = Air::new(s, [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[], &ch), ms(1004, &[], &ch), ms(1005, &[], &ch)], T0);
    register_all(&mut air, log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 9, talk_ms, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "A on TS2");
    assert_eq!(air.ms[0].status().ch, 1, "TS2: the dedicated payload channel first");
    assert!(air.until(1000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_CALL), "A talks");
    air
}

/// 5.3.2 with an individual call: TS2 busy, C calls D. The availability check (C_AHOY to D) goes on the TSCC, then
/// PV_GRANT to both names the TSCC's own slot; C talks to D there; the call clears and the TSCC returns, and D can
/// then make a call of its own.
#[test]
fn composite_tscc_individual_call() {
    let mut s = site_with(|c| c.composite = 1);
    let mut log = Log::default();
    let mut air = one_carrier_busy(&mut log, &mut s, 20_000);
    let now = air.now();
    air.ms[2].act(t3ms::DO_PRIVATE, 1004, 3000, 0, now);
    assert!(
        air.until(8000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD && a.ms[3].state() == t3ms::PAYLOAD),
        "both parties granted"
    );
    assert_eq!((air.ms[2].status().ch, air.ms[3].status().ch), (0, 0), "on the TSCC's slot");
    assert!(air.until(6000, &mut log.f(), |a| a.ms[3].status().heard_src == 1003), "D hears C");
    let mid = air.site.status();
    assert_eq!(mid.lends, 1, "one lend so far");
    assert!(mid.lent_ms > 0 && mid.lent_max_ms == mid.lent_ms, "the lend going on counted: {}", mid.lent_ms);
    assert!(air.until(20_000, &mut log.f(), |a| a.ms[2].status().calls_done == 1), "C's call done");
    assert!(air.until(5000, &mut log.f(), |a| !a.site.tscc_payload() && a.ms[3].state() == t3ms::IDLE), "TSCC back");
    let st = air.site.status();
    // the 3 s call, its hang time and P_CLEARs (5.3.2: the cost to throughput "shall be assessed")
    assert!(st.lends == 1 && st.lent_ms > 3000 && st.lent_ms < 15_000, "{} lends, {} ms", st.lends, st.lent_ms);
    assert_eq!(st.lent_max_ms, st.lent_ms);
    let now = air.now();
    air.ms[3].act(t3ms::DO_PRIVATE, 1005, 1000, 0, now);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[3].state() == t3ms::PAYLOAD), "the TSCC answers again");
}

/// A call timer clears TS2 while A, on a longer timer of its own, talks on deaf to the P_CLEARs: TS2 isn't about
/// to be free, so C's call takes the TSCC's slot rather than queueing behind it. Then C's call is cleared over C
/// too, and the lent slot comes back as the TSCC within CLEAR_CAP_TSCC_MS, though C still talks.
#[test]
fn a_clear_held_by_a_talker_frees_nothing_soon() {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.call_ms = 8000;
        c.call_timers_ms = 0; // the MSs keep their own (longer) timers
    });
    let mut log = Log::default();
    let mut air = one_carrier_busy(&mut log, &mut s, 30_000);
    assert!(air.until(9000, &mut log.f(), |a| a.site.status().ch[1].r#use == USE_CLEAR), "A's call timer");
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 10, 30_000, 0, now);
    assert!(air.until(4000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD), "C's call not held up");
    assert_eq!(air.ms[2].status().ch, 0, "on the TSCC's slot");
    assert!(air.until(9000, &mut log.f(), |a| a.site.status().ch[0].r#use == USE_CLEAR), "C's call timer");
    let cleared = air.now();
    assert!(air.until(5000, &mut log.f(), |a| !a.site.tscc_payload()), "the TSCC back");
    let back = air.now() - cleared;
    assert!((2900..3500).contains(&back), "after {back} ms");
    assert!(air.ms[2].state() == t3ms::PAYLOAD, "C talks on");
}

/// 5.3.2 a): random access waits while the TSCC's slot carries a call. E asks for a group call while C's group call
/// has the lent slot (its hang time: the inbound free); it sends nothing until the TSCC is back (its CACH says P_SYS_Parms, composite), then gets its call,
/// no tries lost (on air, 2026-11-14, an air MS gave up during a 6 s lend).
#[test]
fn composite_tscc_access_waits_for_the_tscc() {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.hang_ms = 6000; // the lent slot idle long enough for the MS to give up, as on air
    });
    let mut log = Log::default();
    let mut air = one_carrier_busy(&mut log, &mut s, 30_000);
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 10, 3000, 0, now);
    assert!(air.until(8000, &mut log.f(), |a| a.site.tscc_payload() && a.ms[2].state() == t3ms::PAYLOAD));
    air.run(500, &mut log.f());
    let now = air.now();
    air.ms[4].act(t3ms::DO_GROUP, 77, 1000, 0, now);
    let rands = air.site.status().rand;
    assert!(air.until(15_000, &mut log.f(), |a| !a.site.tscc_payload()), "TSCC back");
    assert_eq!(air.ms[4].status().calls_failed, 0, "E waited");
    assert_eq!(air.site.status().rand, rands, "no C_RAND while the TSCC was lent");
    assert!(air.until(8000, &mut log.f(), |a| a.ms[4].state() == t3ms::PAYLOAD), "E's call after, the slot lent again");
    assert_eq!(air.ms[4].status().ch, 0);
}

/// Late entry on a lent composite slot (`services.composite_late_entry`, 6.6.2.5.2). D (TG 9) is off while A's
/// call on TG 9 is set up on TS2 and still off when C's call on TG 10 takes the TSCC's slot, so it missed every
/// grant. Switched on, it waits on that slot (P_SYS_Parms, Payload Channel Type 1). With the setting, a P_GRANT
/// (Late_Entry) for A's call goes out there in C's hang time and D follows it to TS2; without, D joins only once
/// the TSCC is back. Returns whether D was on TS2 before the TSCC came back, and the P_GRANTs on the lent slot.
fn composite_late_entry(le: bool) -> (bool, u32) {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.composite_le = le as u8;
    });
    let mut log = Log::default();
    let ch = [1];
    let mss = [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[], &ch), ms(1004, &[9], &ch)];
    let mut air = Air::new(&mut s, mss, T0);
    register_all(&mut air, &mut log);
    air.off = 1 << 3;
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 9, 30_000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "A on TS2");
    air.run(3000, &mut log.f()); // A's Late_Entry grants on the TSCC: D misses them
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 10, 2000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.site.tscc_payload() && a.ms[2].state() == t3ms::PAYLOAD), "C lent");
    air.off = 0;
    let (mut early, mut grants) = (false, 0);
    let back = air.until(15_000, &mut log.f(), |a| {
        let o = &a.last.ch[0];
        grants += (a.last.rev == REV_CALL && o.dt == DT_CSBK && Grant::decode(&o.pdu).is_some()) as u32;
        early |= a.site.tscc_payload() && a.ms[3].state() == t3ms::PAYLOAD && a.ms[3].status().ch == 1;
        !a.site.tscc_payload()
    });
    assert!(back, "the TSCC back after C's call");
    assert!(air.until(5000, &mut log.f(), |a| a.ms[3].status().heard_src == 1001), "D in A's call, hearing A");
    (early, grants)
}

#[test]
fn composite_late_entry_on_the_lent_slot() {
    let (early, grants) = composite_late_entry(true);
    assert!(early, "D followed a P_GRANT on the lent slot into A's call");
    assert!(grants >= 2, "{grants} P_GRANTs in C's hang time");
    let (early, grants) = composite_late_entry(false);
    assert!(!early && grants == 0, "off by default: nothing on the lent slot ({grants}); D waits for the TSCC");
}

/// 5.3.2 with packet data: TS2 busy, C sends confirmed data to D. The data grant names the TSCC's slot; the blocks,
/// the site's ACK and the download to D all go there; D takes the message.
#[test]
fn composite_tscc_confirmed_data() {
    let mut s = site_with(|c| c.composite = 1);
    let mut log = Log::default();
    let mut air = one_carrier_busy(&mut log, &mut s, 20_000);
    let now = air.now();
    let text = b"data on the composite TSCC's slot";
    assert!(air.ms[2].send_data(1004, t3ms::F_CONFIRMED, text, now));
    assert!(air.until(8000, &mut log.f(), |a| a.site.tscc_payload()), "the TSCC's slot lent to the data call");
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[3].data_inbox().is_some()), "D takes the message");
    let (h, d, n, _) = air.ms[3].data_inbox().unwrap();
    assert_eq!((h.src, &d[..n]), (1003, &text[..]));
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[2].status().calls_done == 1), "C's data acknowledged");
    assert!(air.until(15_000, &mut log.f(), |a| !a.site.tscc_payload()), "TSCC back");
    assert!(air.ms[0].status().calls_failed == 0, "A's call on TS2 untouched");
}

/// An emergency call with TS2 busy: a free payload channel is always used first, and the composite slot counts as
/// one (3.19), so the emergency takes the TSCC's slot and A's call on TS2 isn't pre-empted.
#[test]
fn composite_tscc_emergency_before_preemption() {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.preempt = 1;
    });
    let mut log = Log::default();
    let mut air = one_carrier_busy(&mut log, &mut s, 20_000);
    let now = air.now();
    air.ms[1].act(t3ms::DO_GROUP, 10, 2000, t3ms::F_EMERGENCY, now);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD), "B's emergency granted");
    assert_eq!(air.ms[1].status().ch, 0, "on the TSCC's slot");
    assert_eq!(air.ms[0].state(), t3ms::PAYLOAD, "A still on TS2");
    assert_eq!(air.ms[0].ceased(), 0, "A not pre-empted");
}

/// A BrandMeister emergency with TS2 busy and composite_brandmeister off: it may not take the TSCC's slot, so A's call
/// on TS2 is pre-empted for it (the composite slot being free doesn't count for it), and it goes on TS2.
#[test]
fn composite_tscc_brandmeister_emergency_preempts() {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.preempt = 1;
        c.net_queue_ms = 10_000;
    });
    let mut p = Policy::default_open();
    p.wide_tg = IdSet::of(&[(9, 10)]);
    p.static_tg = IdSet::of(&[(10, 10)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = one_carrier_busy(&mut log, &mut s, 20_000);
    let now = air.now();
    air.site.net_group_in(77, 5555, 10, F_FROM_BM | F_EMERGENCY, now);
    let opened = air.until(3000, &mut log.f(), |a| a.site.status().ch[1].dst == 10);
    assert!(opened, "the emergency on TS2 at once");
    let close = log.of(EV_CH_CLOSE);
    assert!(close.iter().any(|e| e.ch == 1 && e.why == CLOSE_PREEMPT && e.dst == 9), "A's call pre-empted");
    let open = *log.of(EV_CH_OPEN).iter().find(|e| e.stream == 77).expect("opened");
    assert_eq!(open.ch, 1, "on TS2, not the TSCC's slot");
}

/// A sleeping member and the composite slot: B (TG 10, registered with it) sleeps 1:4. With TS2 busy, C's call on TG
/// 10 takes the TSCC's slot, and once the slot is lent the TSCC sends nothing, so no Late_Entry grant (6.6.2.4) can
/// reach B later. So the composite grant, like any group call's, waits for B's wake frame (6.4.7.1; C_WACKD to C
/// meanwhile), and B joins.
#[test]
fn composite_tscc_sleeping_member_joins() {
    let mut s = site_with(|c| {
        c.composite = 1;
        c.power_save = 3;
    });
    let mut log = Log::default();
    let ch = [1];
    let mut air = Air::new(&mut s, [ms(1001, &[9], &ch), ms(1002, &[10], &ch), ms(1003, &[10], &ch)], T0);
    air.ms[1].set_power_save(2);
    let now = air.now();
    for (i, tg) in [9, 10, 10].into_iter().enumerate() {
        air.ms[i].act(t3ms::DO_REGISTER, tg, 0, 0, now + 100 * i as i64); // with its talkgroup: the site knows B is a member
    }
    assert!(air.until(30_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)));
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, 9, 20_000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "A on TS2");
    // C asks when B has just gone to sleep: B's next wake is a few frames away
    let mut waited = 0;
    while waited < 3000 && !air.ms[1].sleeps(air.k) {
        air.run(30, &mut log.f());
        waited += 30;
    }
    assert!(air.ms[1].sleeps(air.k), "B asleep");
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 10, 6000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD), "C granted");
    assert_eq!(air.ms[2].status().ch, 0, "on the TSCC's slot");
    assert!(air.until(8000, &mut log.f(), |a| a.ms[1].status().heard_src == 1003), "B joins C's call");
    assert_eq!(air.ms[1].status().ch, 0, "B on the TSCC's slot");
}

// ── C_MOVE and the asynchronous TSCC (6.3.3.1 e, 6.1.1.2) ──

/// C_MOVE to one MS: it leaves for the named TSCC; the others stay. (No TSCC there: it hunts back later.)
#[test]
fn c_move_one_ms() {
    let mut s = site_with(|c| carriers(c, 2));
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2]), ms(1002, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    assert!(air.site.command("move", 2, 1002));
    assert!(!air.site.command("move", 0, 1002), "CHNULL");
    assert!(air.until(1000, &mut log.f(), |a| a.ms[1].activations().1 == 1));
    assert_eq!(air.ms[1].ch(), 2, "on carrier 2's LCN 0");
    assert_eq!((air.ms[0].activations().1, air.ms[0].ch()), (0, 0));
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[1].ch() == 0), "nothing there: back to the TSCC");
}

/// With services.hibernate_s, the idle TSCC says so and goes quiet; an MS with a call to make wakes it with
/// BS_Dwn_Act and the call goes on.
#[test]
fn asynchronous_tscc_hibernates_and_wakes() {
    let mut s = site_with(|c| c.hibernate_ms = 3000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let mut flagged = false;
    let mut quiet = 0;
    for _ in 0..300 {
        air.step(&mut log.f());
        let o = air.last;
        if let Some(b) = (o.tscc_dt == DT_CSBK).then(|| Bcast::decode(&o.tscc_pdu)).flatten() {
            flagged |= b.ann == BC_GEN_SITE_PARAMS && b.parms2 >> 22 & 1 == 1;
        }
        if air.site.hibernation().0 {
            assert_eq!((o.tscc_dt, o.has_slc), (0, 0), "nothing on the TSCC");
            quiet += 1;
        }
    }
    assert!(flagged, "Gen_Site_Params with the Hibernating_Flag first");
    assert!(quiet > 100);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    assert!(air.ms[0].activations().0 >= 1);
    assert_eq!(air.site.hibernation(), (false, 1));
    assert_eq!(air.ms[1].state(), t3ms::PAYLOAD, "the talkgroup's other member follows");
    assert!(air.until(10_000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0), "and back to sleep");
}

/// Hibernating until the site itself has something to send (a network call): every slot says asleep, then the TSCC
/// wakes and sends only Alohas for the key-up lead before the grant.
#[test]
fn hibernating_tscc_wakes_itself_with_a_lead() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.hibernate_ms = 3000;
    });
    let mut p = Policy::default_open();
    p.static_tg = IdSet::of(&[(TG, TG)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0));
    for _ in 0..20 {
        air.step(&mut log.f());
        assert_eq!(air.last.asleep, 1, "each slot says so");
    }
    let now = air.now();
    air.site.net_group_in(77, 3_100_001, TG, 0, now);
    let mut alohas = 0;
    let mut woke = false;
    for _ in 0..200 {
        air.step(&mut log.f());
        let o = air.last;
        if o.asleep != 0 {
            assert!(!woke, "asleep again before the call");
            continue;
        }
        woke = true;
        if o.tscc_dt == 0 {
            continue; // TS2
        }
        if o.tscc_dt == DT_CSBK && opcode(&o.tscc_pdu) == OP_ALOHA {
            alohas += 1;
            continue;
        }
        break;
    }
    assert!(woke, "awake for the network call");
    assert!(alohas >= 6, "6 Alohas (360 ms) before anything else: {alohas}");
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD), "the member hears the grant");
}

/// A front end slow to key after the wake (a modem placing its slots anew): only Alohas while it keys, then the lead
/// from the first slot on the air, then the grant.
#[test]
fn hibernating_tscc_holds_while_its_carrier_keys() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.hibernate_ms = 3000;
    });
    let mut p = Policy::default_open();
    p.static_tg = IdSet::of(&[(TG, TG)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0));
    let now = air.now();
    air.site.net_group_in(77, 3_100_001, TG, 0, now);
    air.site.carrier_keying();
    let only_alohas = |o: &SlotOut| o.tscc_dt == 0 || o.tscc_dt == DT_CSBK && opcode(&o.tscc_pdu) == OP_ALOHA;
    for _ in 0..60 {
        air.step(&mut log.f()); // 1.8 s keying: the grant waits
        assert!(only_alohas(&air.last), "only Alohas while the carrier keys");
    }
    let k = air.k;
    air.site.carrier_keyed(k);
    let mut alohas = 0;
    loop {
        air.step(&mut log.f());
        if !only_alohas(&air.last) {
            break;
        }
        alohas += u32::from(air.last.tscc_dt != 0);
        assert!(air.k < k + 100, "the grant after the lead");
    }
    assert!(alohas >= 6, "the lead from the first slot on the air: {alohas}");
}

/// The TSCC's carrier off the air (a pause, a front end placing its slots): the TSCC doesn't sleep, as its notices
/// would go unheard; back on the air it stays awake T_BS_Inactive again, then sends them and sleeps.
#[test]
fn hibernating_tscc_waits_out_a_dark_carrier() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.hibernate_ms = 3000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    air.site.carrier_dark(true);
    assert!(!air.until(8_000, &mut log.f(), |a| a.site.hibernation().0), "no sleep while dark");
    air.site.carrier_dark(false);
    let back = air.now();
    assert!(air.until(6_000, &mut log.f(), |a| a.site.hibernation().0), "asleep once back");
    assert!(air.now() - back >= 3_000, "awake T_BS_Inactive once back: {} ms", air.now() - back);
}

/// Woken by the site while its carrier stayed keyed (another slot's call held it), the lead goes out at once; a later
/// key-up of that carrier (a front end placed anew) holds nothing back.
#[test]
fn hibernating_tscc_keyed_through_a_wake_takes_one_lead() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.hibernate_ms = 3000;
    });
    let mut p = Policy::default_open();
    p.static_tg = IdSet::of(&[(TG, TG)]);
    s.policy_set(&p);
    s.set_link(true);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0));
    let now = air.now();
    air.site.net_group_in(77, 3_100_001, TG, 0, now);
    let only_alohas = |o: &SlotOut| o.tscc_dt == 0 || o.tscc_dt == DT_CSBK && opcode(&o.tscc_pdu) == OP_ALOHA;
    assert!(air.until(2_000, &mut log.f(), |a| !only_alohas(&a.last)), "the grant after the lead");
    air.run(500, &mut log.f());
    air.site.net_end_in(77);
    air.run(1_500, &mut log.f()); // the call cleared, the TSCC still awake
    assert!(!air.site.hibernation().0);
    let k = air.k;
    air.site.carrier_keyed(k); // keyed anew, no carrier_keying before it
    let net = air.now();
    air.site.net_group_in(78, 3_100_002, TG, 0, net);
    let mut alohas = 0;
    loop {
        air.step(&mut log.f());
        if air.last.tscc_dt == DT_CSBK && !only_alohas(&air.last) {
            break;
        }
        alohas += u32::from(air.last.tscc_dt != 0);
        assert!(air.k < k + 100, "the second call's grant");
    }
    assert!(alohas < 6, "no second lead: {alohas} Alohas first");
}

/// An MS whose BS_Dwn_Acts go unheard (out of range) gives up after a few and hunts, as for any TSCC gone quiet.
#[test]
fn ms_hunts_after_unanswered_wakes() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.hibernate_ms = 3000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    assert!(air.until(10_000, &mut log.f(), |a| a.site.hibernation().0));
    air.run(1000, &mut log.f()); // long enough quiet that it wakes the TSCC before its access
    air.lose_in = (OP_BS_DWN_ACT, 1000);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1000, 0, now);
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[0].ch() != 0), "hunts to the next carrier");
    assert_eq!(air.ms[0].activations().0, 5, "after its 5 tries");
    assert_eq!(air.site.hibernation(), (true, 0), "never woken");
}

// ── full-duplex MS to MS calls (6.6.9) ──

/// Two carriers: the duplex call takes carrier 2 whole, each party on its own slot in offset timing; each hears
/// the other while it talks; the caller's disconnect clears both slots.
#[test]
fn duplex_call_both_talk() {
    let mut s = site_with(|c| {
        carriers(c, 2);
        c.duplex = 1;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2]), ms(1002, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_DUPLEX, 1002, 3000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::PAYLOAD)));
    assert_eq!((air.ms[0].ch(), air.ms[1].ch()), (2, 3), "carrier 2: LCN 1 the caller's, LCN 2 the called MS's");
    let st = air.site.status();
    assert!(st.ch[2].r#use != USE_IDLE && st.ch[3].r#use != USE_IDLE);
    let opens = log.of(EV_CH_OPEN);
    assert!(opens.len() == 2 && opens.iter().all(|e| e.why == OPEN_DUPLEX));
    assert!((opens[0].src, opens[0].dst, opens[1].src, opens[1].dst) == (1001, 1002, 1002, 1001));
    air.run(1500, &mut log.f());
    assert!(air.ms[0].voice_heard() > 20 && air.ms[1].voice_heard() > 20, "both directions at once");
    assert!(air.until(8000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    assert!(air.until(2000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
    assert!(air.until(2000, &mut log.f(), |a| a.site.status().ch[2].r#use == USE_IDLE && a.site.status().ch[3].r#use == USE_IDLE));
}

/// Off (the default): refused, as before. A called MS without the service: its reason mirrored. One carrier:
/// no carrier free (the TSCC's has one payload slot), busy.
#[test]
fn duplex_refusals() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_DUPLEX, 1002, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().calls_failed == 1));
    assert_eq!(air.ms[0].status().last_reason, R_NOT_SUPPORTED);

    let mut s = site_with(|c| c.duplex = 1);
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_DUPLEX, 1002, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().calls_failed == 1));
    assert_eq!(air.ms[0].status().last_reason, R_SYSBUSY, "one carrier: none free");
    air.ms[1].set_no_duplex(true);
    let now = air.now();
    air.ms[0].act(t3ms::DO_DUPLEX, 1002, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].status().calls_failed == 2));
    assert_eq!(air.ms[0].status().last_reason, R_DUPLEX_NOT_SUPPORTED, "mirrored");
}

/// A broadcast call to a talkgroup (BCAST_SV, 6.6.2): BTV_GRANT, which the talkgroup's members follow and the
/// others don't; an all-call (ALLMSIDL) still takes everyone.
#[test]
fn broadcast_call_to_a_talkgroup() {
    let mut s = site_with(|c| carriers(c, 2));
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2]), ms(1002, &[TG], &[1, 2]), ms(1003, &[11], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 1500, t3ms::F_BROADCAST, now);
    let mut btv = 0;
    let saw = air.until(5000, &mut log.f(), |a| {
        let o = a.last;
        if o.tscc_dt == DT_CSBK && Grant::decode(&o.tscc_pdu).is_some_and(|g| g.op == OP_BTV_GRANT && g.target == TG) {
            btv += 1;
        }
        a.ms[1].state() == t3ms::PAYLOAD
    });
    assert!(saw && btv >= 1, "BTV_GRANT to the talkgroup");
    air.run(300, &mut log.f());
    assert_eq!(air.ms[2].state(), t3ms::IDLE, "not its talkgroup");
    assert!(air.until(8000, &mut log.f(), |a| a.ms[0].status().calls_done == 1));
    assert!(air.until(8000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, ALLMSIDL, 1000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::PAYLOAD)), "an all-call: everyone");
    // 361-2 5.3.2.1, 5.3.3.1: the Broadcast Service Option in an LC the site makes for either call
    let opens = log.of(EV_CH_OPEN);
    assert_eq!(opens.iter().map(|e| (e.dst, e.svc)).collect::<Vec<_>>(), [(TG, 0x08), (ALLMSIDL, 0x08)]);
}

/// 361-2 5.3.3.0, 5.3.3.1: a broadcast call has no hang time, so P_CLEAR follows the caller's terminator. A
/// normal group call on the same site keeps its hang (3 s here).
#[test]
fn broadcast_call_has_no_hang() {
    let mut s = site_with(|c| carriers(c, 2));
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1, 2]), ms(1002, &[TG], &[1, 2])], T0);
    register_all(&mut air, &mut log);
    for (flags, done, hang) in [(t3ms::F_BROADCAST, 1, false), (0, 2, true)] {
        let now = air.now();
        air.ms[0].act(t3ms::DO_GROUP, TG, 1000, flags, now);
        assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
        assert!(air.until(5000, &mut log.f(), |a| a.site.status().ch.iter().any(|c| c.r#use == USE_CALL)));
        assert!(air.until(5000, &mut log.f(), |a| a.site.status().ch.iter().all(|c| c.r#use != USE_CALL)));
        let ended = air.now(); // the talker's terminator
        assert!(air.until(5000, &mut log.f(), |a| a.site.status().ch.iter().all(|c| c.r#use != USE_HANG)));
        let held = air.now() - ended;
        assert_eq!(held > 2000, hang, "held {held} ms after the talker stopped (broadcast: {})", flags != 0);
        assert!(air.until(4000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
        assert_eq!(air.ms[0].status().calls_done, done);
    }
}

// ── field-site behaviors on a payload channel (tier3.md 3.22) ──

/// One carrier, every 3.22 setting on: A asks for a group call and goes quiet after the grant. TS2 sends Late_Entry
/// grants and P_PROTECT(ILLEGALLY_PARKED) for the parking time, then C_ACKD(Message_Accepted) to A from the
/// talkgroup, then P_CLEAR naming clear_lpcn. Off by default: none of it, and P_CLEAR names 0.
fn parked(on: bool) -> (u32, u32, Option<Ack>, Option<Clear>, i64) {
    let mut s = site_with(|c| {
        if on {
            c.payload_le = 1;
            c.park_ms = 8000;
            c.clear_chan = 622;
        }
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    air.off = 0b10; // B off; A asks, then is off too: no voice
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 5000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.site.status().ch[1].r#use != USE_IDLE), "the call opens on TS2");
    air.off = 0b11;
    let t_open = air.now();
    let (mut protects, mut les, mut ack, mut clear, mut t_ack) = (0, 0, None, None, 0);
    let done = air.until(20_000, &mut log.f(), |a| {
        let o = &a.last.ch[1];
        if o.dt == DT_CSBK {
            if let Some(p) = Protect::decode(&o.pdu) {
                assert_eq!((p.kind, p.group, p.target, p.source), (PROTECT_ILLEGALLY_PARKED, true, TG, 1001));
                protects += 1;
            } else if let Some(g) = Grant::decode(&o.pdu) {
                assert!(g.late_entry && g.target == TG && g.lcn == 1, "{g:?}");
                les += 1;
            } else if let Some(k) = Ack::decode(&o.pdu) {
                ack = Some(k);
                t_ack = a.now();
            } else if let Some(c) = Clear::decode(&o.pdu) {
                clear = Some(c);
            }
        }
        clear.is_some()
    });
    assert!(done, "the call clears");
    (protects, les, ack, clear, t_ack - t_open)
}

#[test]
fn parked_call_protects_then_acks_and_clears() {
    let (protects, les, ack, clear, t) = parked(true);
    assert!((55..=70).contains(&protects), "{protects} P_PROTECTs: every other slot of 8 s");
    assert!(les >= 5, "{les} Late_Entry grants on TS2");
    let a = ack.expect("C_ACKD before the clear");
    assert_eq!((a.reason, a.target, a.source), (R_MESSAGE_ACCEPTED, 1001, TG));
    assert!((7900..9000).contains(&t), "C_ACKD {t} ms after the open");
    assert_eq!(clear.unwrap().chan, 622);
    let (protects, les, ack, clear, _) = parked(false);
    assert!(protects == 0 && les == 0 && ack.is_none(), "off: {protects} {les} {ack:?}");
    assert_eq!(clear.unwrap().chan, 0);
}

/// services.ack_before_grant: A's group call gets C_ACKD(Message_Accepted, A, TG) on the TSCC, then the TV_GRANT at
/// least the gap after it. Off: the grant comes first, no C_ACKD, and A talks on TS2. On, this MS model takes the
/// final C_ACKD as its request's answer and doesn't follow the grant, so that isn't checked.
fn ack_then_grant(on: bool) -> (Option<i64>, i64, bool) {
    let mut s = site_with(|c| c.ack_first = on as u8);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG], &[1]), ms(1002, &[TG], &[1])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[0].act(t3ms::DO_GROUP, TG, 2000, 0, now);
    let (mut t_ack, mut t_grant) = (None, 0);
    let ok = air.until(5000, &mut log.f(), |a| {
        let (dt, pdu) = (a.last.tscc_dt, a.last.tscc_pdu);
        if dt == DT_CSBK && t_grant == 0 {
            if let Some(k) = Ack::decode(&pdu) {
                if k.reason == R_MESSAGE_ACCEPTED {
                    assert_eq!((k.target, k.source), (1001, TG));
                    t_ack.get_or_insert(a.now());
                }
            } else if Grant::decode(&pdu).is_some() {
                t_grant = a.now();
            }
        }
        t_grant != 0
    });
    assert!(ok, "the grant");
    let talks = air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD && a.site.status().ch[1].r#use == USE_CALL);
    (t_ack, t_grant, talks)
}

#[test]
fn ack_before_grant() {
    let (ack, grant, talks) = ack_then_grant(true);
    let ack = ack.expect("C_ACKD before the grant");
    assert!(grant - ack >= 120, "the grant {} ms after the C_ACKD", grant - ack);
    assert!(grant - ack <= 300, "the grant {} ms after the C_ACKD", grant - ack);
    let _ = talks;
    let (ack, _, talks) = ack_then_grant(false);
    assert!(ack.is_none() && talks, "off: no C_ACKD first");
}

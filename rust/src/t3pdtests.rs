// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Scenario tests for packet data calls (docs/spec/fw/tier3.md 3.16): ETSI TS 102 361-4 6.6.3 on the slot-exact
//! air, with 361-1 9.2 messages (unconfirmed and confirmed) that the air's radio layer counts and repeats.

use std::boxed::Box;
use std::vec::Vec;

use crate::t3air::Air;
use crate::t3ms::{self, Ms};
use crate::t3pdu::*;
use crate::t3site::*;
use crate::t3udt::{IPI, R_MS_NOT_SUPPORTED, SK_IND_PD, SK_IND_UDT, SK_TG_PD};

const T0: i64 = 1_793_912_651_000;
const TG: u32 = 9;
const GW: u32 = 9_999_999;
const DATA: &[u8] = b"an IP datagram's worth of packet data, 52 octets long";

fn site_with(f: impl FnOnce(&mut Cfg)) -> Box<Site> {
    let mut c = cfg_default();
    c.ncarriers = 2;
    c.carriers[1] = Carrier { tx_hz: 438_600_000, rx_hz: 431_000_000, chan: 2, tscc: 0, enabled: 1 };
    f(&mut c);
    new_site(&c)
}

fn ms(id: u32, tg: &[u32]) -> Ms {
    Ms::new(id, tg, &[1, 2], id.wrapping_mul(2654435761))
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
    assert!(air.until(20_000, &mut log.f(), |a| a.ms.iter().all(|m| m.status().registered != 0)), "registration");
}

fn settled<const N: usize>(i: usize, before: u32) -> impl FnMut(&Air<N>) -> bool {
    move |a| a.ms[i].state() == t3ms::IDLE && a.ms[i].status().calls_done + a.ms[i].status().calls_failed > before
}

/// Every TSCC block the site sends while running ms milliseconds (events to log).
fn tscc_blocks<const N: usize>(air: &mut Air<N>, log: &mut Log, ms: i64) -> Vec<[u8; 10]> {
    let mut v = Vec::new();
    let end = air.now() + ms;
    while air.now() < end {
        air.step(&mut log.f());
        if (air.k - 1) & 1 == 0 && air.last.tscc_dt == 3 {
            v.push(air.last.tscc_pdu);
        }
    }
    v
}

fn data_grants(v: &[[u8; 10]]) -> Vec<DataGrant> {
    v.iter().filter_map(DataGrant::decode).collect()
}

/// The time (ms) from the first data channel open to its close, and the close's reason.
fn channel_life(log: &Log) -> Option<(u8, usize)> {
    let open = log.of(EV_CH_OPEN).into_iter().find(|e| e.flags & F_DATA != 0)?;
    let close = log.of(EV_CH_CLOSE).into_iter().find(|e| e.ch == open.ch)?;
    Some((close.why, open.ch as usize))
}

// ── individual packet data (6.6.3.1.1, 6.6.3.1.4) ──

#[test]
fn packet_data_ms_to_ms_unconfirmed() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(1002, 0, DATA, now));
    let blocks = tscc_blocks(&mut air, &mut log, 3000);
    // the availability check: C_AHOY to the called MS, Service_Kind 0010b, source the caller (table 6.49)
    let ahoy = blocks.iter().filter_map(Ahoy::decode).find(|a| a.service_kind == SK_IND_PD).expect("C_AHOY");
    assert_eq!((ahoy.target, ahoy.source, ahoy.group), (1002, 1001, false));
    assert_eq!(air.ms[1].status().ahoys, 1);
    // then PD_GRANT, single item, single slot (7.1.1.1.1.4)
    let g = data_grants(&blocks);
    assert!(!g.is_empty());
    assert_eq!((g[0].op, g[0].target, g[0].source, g[0].hi_rate), (OP_PD_GRANT, 1002, 1001, false));
    assert!(air.until(3000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().calls_done, 1);
    let (h, d, n, count) = air.ms[1].data_inbox().expect("delivered");
    assert_eq!((h.src, h.dst, h.dpf, h.group, count), (1001, 1002, DPF_UNCONFIRMED, false, 1));
    assert_eq!(&d[..n], DATA);
    assert!(air.ms[2].data_inbox().is_none());
    // 6.6.3.3.1.6 b 2): the unconfirmed single item sent, the channel clears at once
    air.run(2000, &mut log.f());
    let (why, _) = channel_life(&log).expect("cleared");
    assert_eq!(why, CLOSE_HANG);
    let open = log.of(EV_PD);
    assert_eq!((open[0].op, open[0].kind, open[0].src, open[0].dst), (PD_OPEN, 0, 1001, 1002));
}

#[test]
fn packet_data_confirmed_and_hang_time() {
    let mut s = site_with(|c| c.data_hang_ms = 4000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED, DATA, now));
    assert!(air.until(8000, &mut log.f(), settled(0, 0)));
    // 361-1 9.2.3: the called MS's ACK reached the caller through the site's repeat
    assert_eq!(air.ms[0].status().calls_done, 1);
    let (h, d, n, _) = air.ms[1].data_inbox().expect("delivered");
    assert_eq!((h.dpf, h.response), (DPF_CONFIRMED, true));
    assert_eq!(&d[..n], DATA);
    // 6.6.3.3.1.6 b 1): confirmed data holds the channel for the data hang time
    let t_end = air.now();
    let ch = log.of(EV_CH_OPEN)[0].ch as usize;
    assert!(air.until(8000, &mut log.f(), |a| a.site.status().ch[ch].r#use == USE_IDLE));
    let held = air.now() - t_end;
    assert!((3000..6000).contains(&held), "held {held} ms");
}

/// 6.6.3.3.1.0: a packet data channel runs T_PACKET_TIMER, and the call clears when it ends, hang time or not.
#[test]
fn packet_timer_ends_a_data_call() {
    let mut s = site_with(|c| {
        c.data_hang_ms = 20_000;
        c.packet_ms = 2000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED, DATA, now));
    air.run(8000, &mut log.f());
    let open = log.of(EV_CH_OPEN);
    let close = log.of(EV_CH_CLOSE);
    assert_eq!((open.len(), close.len()), (1, 1));
    assert_eq!(close[0].why, CLOSE_TIMER, "the packet timer (2 s), not the data hang time (20 s)");
    assert!(air.ms[1].data_inbox().is_some(), "delivered first");
}

#[test]
fn packet_data_to_a_talkgroup() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[TG]), ms(1004, &[77])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(TG, t3ms::F_GROUP, DATA, now));
    let blocks = tscc_blocks(&mut air, &mut log, 2000);
    let g = data_grants(&blocks);
    assert_eq!((g[0].op, g[0].target, g[0].source), (OP_TD_GRANT, TG, 1001));
    assert!(blocks.iter().filter_map(Ahoy::decode).all(|a| a.service_kind != SK_IND_PD), "no availability check");
    assert!(air.until(3000, &mut log.f(), |a| a.ms[1].data_inbox().is_some() && a.ms[2].data_inbox().is_some()));
    assert!(air.until(3000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().calls_done, 1);
    assert!(air.ms[3].data_inbox().is_none(), "another talkgroup");
    let (h, ..) = air.ms[2].data_inbox().unwrap();
    assert!(h.group);
    // a voice call to the talkgroup meanwhile gets a channel of its own
    let open = log.of(EV_CH_OPEN);
    assert_eq!(open.len(), 1);
    assert_eq!(open[0].flags & (F_DATA | F_GROUP), F_DATA | F_GROUP);
}

#[test]
fn packet_data_to_the_site() {
    for target in [TSI, GW, IPI] {
        let mut s = site_with(|c| c.data_id = GW);
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG])], T0);
        register_all(&mut air, &mut log);
        let now = air.now();
        assert!(air.ms[0].send_data(target, t3ms::F_CONFIRMED, DATA, now));
        let blocks = tscc_blocks(&mut air, &mut log, 2000);
        let g = data_grants(&blocks);
        assert_eq!((g[0].op, g[0].target, g[0].source), (OP_PD_GRANT, target, 1001), "the gateway as the called party");
        let pd = log.of(EV_PD);
        assert_eq!((pd[0].op, pd[0].kind, pd[0].dst), (PD_OPEN, 1, target), "the site is a party");
        // the site's IP gateway answers confirmed data; nobody here does: the MS sends it again (the channel held
        // for it, CONFIRMED_HOLD_MS) and gives up after its last try
        assert!(air.until(20_000, &mut log.f(), settled(0, 0)));
        assert_eq!(air.ms[0].status().calls_failed, 1);
    }
    // without a data ID, that ID is just an MS that isn't here
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(GW, 0, DATA, now));
    assert!(air.until(5000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().last_reason, R_NOREG_MSAWAY);
}

/// A UDP/IPv4 datagram to 10.1.2.3 (port 5016 to 5016) carrying text.
fn datagram() -> Vec<u8> {
    let text = b"to the IP gateway";
    let n = 28 + text.len();
    let mut d = std::vec![0x45, 0, 0, n as u8, 0, 1, 0, 0, 64, 17, 0, 0, 10, 0, 0, 1, 10, 1, 2, 3];
    d.extend_from_slice(&[0x13, 0x98, 0x13, 0x98, 0, (8 + text.len()) as u8, 0, 0]);
    d.extend_from_slice(text);
    d
}

/// services.ip_address_upload (6.6.3.2.4 b 2, 6.6.3.1.2 b, B.3.7): packet data to IPI first gets C_AHOY from IPI
/// (target the caller, Service_Kind 0010b, Appended_Blocks 0, Service_Options mirrored); the caller uploads C_UDTHU
/// with UDT_Format IP and the IPv4 address; then the grant. The upload refused: C_NACKD, the reason mirrored. Off
/// (the default): the grant at once.
#[test]
fn packet_data_to_ipi_uploads_the_address() {
    for (on, refuse) in [(true, false), (true, true), (false, false)] {
        let mut s = site_with(|c| c.ip_upload = on as u8);
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG])], T0);
        register_all(&mut air, &mut log);
        air.ms[0].refuse_ip_upload(refuse);
        let now = air.now();
        assert!(air.ms[0].send_data(IPI, 0, &datagram(), now));
        let mut ahoy = None;
        let mut nack = None;
        let mut granted = false;
        let end = air.now() + 6000;
        while air.now() < end && !granted && nack.is_none() {
            air.step(&mut log.f());
            let o = air.last;
            if air.k & 1 == 1 && o.tscc_dt == DT_CSBK {
                if let Some(a) = Ahoy::decode(&o.tscc_pdu) {
                    ahoy = ahoy.or(Some(a));
                }
                if let Some(a) = Ack::decode(&o.tscc_pdu) {
                    if reason_type(a.reason) == 0 && a.target == 1001 {
                        nack = Some(a);
                    }
                }
                granted |= DataGrant::decode(&o.tscc_pdu).is_some_and(|g| g.op == OP_PD_GRANT && g.target == IPI);
            }
        }
        let logged = log.of(EV_LOG).iter().any(|e| e.text().contains("from 1001 to IPI: IP address 10.1.2.3"));
        if !on {
            assert!(granted && ahoy.is_none() && !logged, "off: the grant at once");
            continue;
        }
        let a = ahoy.expect("C_AHOY from IPI");
        assert_eq!((a.source, a.target, a.service_kind, a.appended, a.group), (IPI, 1001, SK_IND_PD, 0, false));
        if refuse {
            let n = nack.expect("C_NACKD");
            assert_eq!((n.reason, granted), (R_MS_NOT_SUPPORTED, false), "the MS's reason mirrored, no grant");
            assert!(air.until(5000, &mut log.f(), settled(0, 0)));
            assert_eq!(air.ms[0].status().last_reason, R_MS_NOT_SUPPORTED);
        } else {
            assert!(granted && logged, "the address taken, then the grant");
            assert!(air.until(8000, &mut log.f(), settled(0, 0)));
            assert_eq!(air.ms[0].status().calls_done, 1);
        }
    }
}

/// Runs until ms i settles, returning the TSCC's C_AHOYs and acknowledgements to it.
fn advice_run<const N: usize>(air: &mut Air<N>, log: &mut Log, i: usize) -> (Vec<Ahoy>, Vec<Ack>) {
    let id = air.ms[i].id();
    let (mut ahoys, mut acks) = (Vec::new(), Vec::new());
    let end = air.now() + 8000;
    while air.now() < end && !(air.ms[i].state() == t3ms::IDLE && !acks.is_empty()) {
        air.step(&mut log.f());
        if (air.k - 1) & 1 == 0 && air.last.tscc_dt == 3 {
            let pdu = air.last.tscc_pdu;
            ahoys.extend(Ahoy::decode(&pdu).filter(|a| a.target == id));
            acks.extend(Ack::decode(&pdu).filter(|a| a.target == id && reason_type(a.reason) < 2));
        }
    }
    (ahoys, acks)
}

#[test]
fn ip_connection_advice() {
    // 6.4.11: registration with IP_Inform 1; C_AHOY from IPI; the address uploaded; the final answer from IPI
    let ip = u32::from_be_bytes([10, 9, 8, 7]);
    let mut s = site_with(|c| {
        c.ip_upload = 1;
        c.power_save = 3;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    air.ms[0].set_power_save(2);
    let now = air.now();
    assert!(air.ms[0].ip_advice(ip, true, now));
    let (ahoys, acks) = advice_run(&mut air, &mut log, 0);
    let a = ahoys.first().expect("C_AHOY from IPI");
    assert_eq!((a.source, a.service_kind, a.appended, a.service_kind_flag), (IPI, SK_IND_UDT, 0, false));
    assert_eq!(a.service_options & SO_IP_INFORM, SO_IP_INFORM, "Service_Options mirrored");
    let f = acks.last().expect("the final answer");
    assert_eq!((f.op, f.reason, f.source), (OP_ACKD, R_REG_ACCEPTED, IPI));
    assert_ne!(f.response_info, 0, "PowerSave_Offset granted, as for a registration");
    assert!(acks.iter().all(|a| a.source != REGI), "no Reg_Accepted from REGI as well");
    assert_eq!(air.site.ip_owner(ip), Some(1001));
    assert!(air.ms[0].status().registered != 0 && air.ms[0].power_save().1 != 0);
    assert!(log.of(EV_LOG).iter().any(|e| e.text().contains("IP connection advice from 1001: 10.9.8.7 added")));

    // the same address from another MS: IP_Connection_failed from IPI, still registered (6.4.11.1.4)
    let now = air.now();
    assert!(air.ms[1].ip_advice(ip, true, now));
    let (_, acks) = advice_run(&mut air, &mut log, 1);
    let f = acks.last().expect("the final answer");
    assert_eq!((f.op, f.reason, f.source), (OP_ACKD, R_IP_CONN_FAILED, IPI));
    assert!(air.ms[1].status().registered != 0);
    assert_eq!(air.site.ip_owner(ip), Some(1001));

    // deleting it: Reg_Dereg 0 with IP_Inform 1 keeps the MS registered (6.4.11.0 b)
    let now = air.now();
    assert!(air.ms[0].ip_advice(ip, false, now));
    let (ahoys, acks) = advice_run(&mut air, &mut log, 0);
    assert!(ahoys.iter().any(|a| a.source == IPI));
    let f = acks.last().expect("the final answer");
    assert_eq!((f.op, f.reason, f.source), (OP_ACKD, R_REG_ACCEPTED, IPI));
    assert_eq!(air.site.ip_owner(ip), None);
    assert!(air.ms[0].status().registered != 0, "still registered");
    assert!(air.site.record(1001).is_some());
    // deleting one it doesn't hold: IP_Connection_failed
    let now = air.now();
    assert!(air.ms[0].ip_advice(ip, false, now));
    let (_, acks) = advice_run(&mut air, &mut log, 0);
    assert_eq!(acks.last().map(|a| (a.reason, a.source)), Some((R_IP_CONN_FAILED, IPI)));

    // no IP bearer service (ip_address_upload off): IP_Connection_failed from IPI at once, registered (6.4.11.2.2 c)
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG])], T0);
    let now = air.now();
    assert!(air.ms[0].ip_advice(ip, true, now));
    let (ahoys, acks) = advice_run(&mut air, &mut log, 0);
    assert!(ahoys.is_empty());
    assert_eq!(acks.last().map(|a| (a.op, a.reason, a.source)), Some((OP_ACKD, R_IP_CONN_FAILED, IPI)));
    assert!(air.ms[0].status().registered != 0 && air.site.record(1001).is_some());
}

#[test]
fn packet_data_refusals() {
    // the called MS's C_NACKU, mirrored; no answer: MSaway (6.6.3.1.4)
    for (answer, reason) in [(t3ms::ANSWER_REFUSE, R_RECIPIENT_REFUSED), (t3ms::ANSWER_SILENT, R_MSAWAY)] {
        let mut s = site_with(|_| {});
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
        register_all(&mut air, &mut log);
        air.ms[1].set_answer(answer, 0);
        let now = air.now();
        assert!(air.ms[0].send_data(1002, 0, DATA, now));
        assert!(air.until(15_000, &mut log.f(), settled(0, 0)));
        assert_eq!((air.ms[0].status().calls_failed, air.ms[0].status().last_reason), (1, reason));
        assert!(log.of(EV_CH_OPEN).is_empty());
    }
    let mut s = site_with(|c| c.ahoy_tries = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    s_refuse(&mut air, &mut log, 7777, 0, R_NOREG_MSAWAY); // not registered here
    s_refuse(&mut air, &mut log, PSTNI, 0, R_NOT_SUPPORTED); // a multi-part call (extended addressing): not built
    s_refuse(&mut air, &mut log, 1001, 0, R_NOT_SUPPORTED); // itself
    let mut p = Policy::default_open();
    p.tg = IdSet::of(&[(1, 8)]);
    air.site.policy_set(&p);
    s_refuse(&mut air, &mut log, TG, t3ms::F_GROUP, R_GROUP_NOT_ALLOWED);
}

fn s_refuse<const N: usize>(air: &mut Air<N>, log: &mut Log, dst: u32, flags: u8, reason: u8) {
    let before = air.ms[0].status().calls_failed;
    let now = air.now();
    assert!(air.ms[0].send_data(dst, flags, DATA, now));
    assert!(air.until(5000, &mut log.f(), settled(0, before)), "dst {dst}");
    assert_eq!((air.ms[0].status().calls_failed, air.ms[0].status().last_reason), (before + 1, reason), "dst {dst}");
}

#[test]
fn packet_data_called_party_busy() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[1].act(t3ms::DO_PRIVATE, 1003, 8000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[1].state() == t3ms::PAYLOAD));
    let now = air.now();
    assert!(air.ms[0].send_data(1002, 0, DATA, now));
    assert!(air.until(5000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().last_reason, R_CALLED_PARTY_BUSY);
}

#[test]
fn packet_data_queued_for_a_channel() {
    // one carrier: the TSCC on TS1, one payload channel; a voice call has it
    let mut s = site_with(|c| c.ncarriers = 1);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[77])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 77, 3000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD));
    let now = air.now();
    assert!(air.ms[0].send_data(TG, t3ms::F_GROUP, DATA, now));
    let blocks = tscc_blocks(&mut air, &mut log, 1500);
    let q = blocks.iter().filter_map(Ack::decode).find(|a| a.target == 1001).expect("an answer");
    assert_eq!(q.reason, R_QUEUED, "C_QACKD Queued_for_Resource (6.6.3.1.3)");
    // the voice call ends and hangs; then the data gets the channel
    assert!(air.until(12_000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().calls_done, 1);
    assert!(air.ms[1].data_inbox().is_some());
    // and a queued request can be cancelled
    let now = air.now();
    air.ms[2].act(t3ms::DO_GROUP, 77, 3000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[2].state() == t3ms::PAYLOAD));
    let now = air.now();
    assert!(air.ms[0].send_data(TG, t3ms::F_GROUP, DATA, now));
    air.run(1000, &mut log.f());
    let now = air.now();
    air.ms[0].act(t3ms::DO_CANCEL, 0, 0, 0, now);
    assert!(air.until(5000, &mut log.f(), settled(0, 1)));
    assert_eq!(air.ms[0].status().last_reason, R_MESSAGE_ACCEPTED);
}

#[test]
fn packet_data_multi_item() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_MULTI, DATA, now));
    let blocks = tscc_blocks(&mut air, &mut log, 3000);
    assert_eq!(data_grants(&blocks)[0].op, OP_PD_GRANT_MI);
    // after its item the caller ends the call with P_MAINT (6.6.3.3.2.5); the site clears it
    assert!(air.until(8000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().calls_done, 1);
    assert!(air.ms[1].data_inbox().is_some());
    assert_eq!(channel_life(&log).map(|c| c.0), Some(CLOSE_DISCON));
}

#[test]
fn site_sends_packet_data() {
    let mut s = site_with(|c| c.data_id = GW);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.site.pd_send(GW, 1001, false, false, now));
    let blocks = tscc_blocks(&mut air, &mut log, 3000);
    let ahoy = blocks.iter().filter_map(Ahoy::decode).find(|a| a.service_kind == SK_IND_PD).expect("C_AHOY");
    assert_eq!((ahoy.target, ahoy.source), (1001, GW));
    let g = data_grants(&blocks);
    assert_eq!((g[0].target, g[0].source), (1001, GW));
    let pd = log.of(EV_PD);
    assert_eq!((pd[0].op, pd[0].kind, pd[0].src, pd[0].dst), (PD_OPEN, 1, GW, 1001));
    assert_eq!(air.ms[0].state(), t3ms::PAYLOAD);
    // to a talkgroup: TD_GRANT at once
    let now = air.now();
    assert!(air.site.pd_send(GW, TG, true, false, now));
    air.run(500, &mut log.f());
    assert!(log.of(EV_PD).iter().any(|e| e.op == PD_OPEN && e.dst == TG && e.kind == 0));
    // not here, or no answer
    let now = air.now();
    assert!(!air.site.pd_send(GW, 4242, false, false, now));
    air.ms[1].set_answer(t3ms::ANSWER_SILENT, 0);
    assert!(air.site.pd_send(GW, 1002, false, false, now));
    air.run(8000, &mut log.f());
    let f: Vec<Event> = log.of(EV_PD).into_iter().filter(|e| e.op == PD_FAILED).collect();
    assert_eq!((f.len(), f[0].reason, f[0].dst), (1, R_MSAWAY, 1002));
}

// ── rate 3/4 and rate 1 (361-1 8.2.2; 361-3 5.3.1.2, 5.3.1.3, 5.4.1.2, 5.4.1.2A) ──

/// Steps the air, keeping every packet data burst an MS sends (its dt, its decoded header if one).
fn data_bursts<const N: usize>(air: &mut Air<N>, log: &mut Log, ms: i64) -> Vec<(usize, u8, Option<DataHead>)> {
    let mut v = Vec::new();
    let end = air.now() + ms;
    while air.now() < end {
        air.step(&mut log.f());
        for (i, t) in air.inbound.iter().enumerate() {
            if let Some(t) = t.filter(|t| t.kind == t3ms::TX_DATA) {
                v.push((i, t.dt, if t.dt == 6 { DataHead::decode(&t.pdu) } else { None }));
            }
        }
    }
    v
}

const LONG: &[u8] = b"a longer datagram for the faster rates: rate 3/4 carries sixteen octets a confirmed block";

#[test]
fn packet_data_rate34_confirmed_selective_retry() {
    let mut s = site_with(|c| c.data_hang_ms = 4000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED | t3ms::F_RATE34, LONG, now));
    // 91 octets and the CRC-32 in 16s: 6 blocks; the third arrives damaged
    air.damage = 0b100;
    let v = data_bursts(&mut air, &mut log, 8000);
    assert!(air.ms[0].state() == t3ms::IDLE);
    assert_eq!(air.ms[0].status().calls_done, 1, "acknowledged after the retry");
    let (h, d, n, count) = air.ms[1].data_inbox().expect("delivered");
    assert_eq!((h.dpf, h.src, count), (DPF_CONFIRMED, 1001, 1));
    assert_eq!(&d[..n], LONG);
    let heads: Vec<(usize, DataHead)> = v.iter().filter_map(|&(i, _, h)| h.map(|h| (i, h))).collect();
    // C_HEAD, F = 1, 6 blocks (9.2.2): rate 3/4 blocks after it (DT 1000b)
    let (i, c) = heads[0];
    assert_eq!((i, c.dpf, c.full, c.blocks, c.response), (0, DPF_CONFIRMED, true, 6, true));
    assert_eq!(c.pad as usize, 6 * 16 - 4 - LONG.len());
    let first: Vec<u8> = v.iter().skip_while(|b| b.2.is_none()).skip(1).take(6).map(|b| b.1).collect();
    assert_eq!(first, [8; 6]);
    // the called MS's SACK (class 10b) and its C_RDATA (rate 1/2) listing block 2 (8.2.2.3, figure 8.17)
    let (i, r) = heads[1];
    assert_eq!((i, r.dpf, r.class, r.rtype, r.blocks, r.dst), (1, DPF_RESPONSE, 2, 0, 1, 1001));
    let k = v.iter().position(|b| b.2 == Some(r)).unwrap();
    assert_eq!((v[k + 1].0, v[k + 1].1), (1, 7));
    // the caller sends block 2 again after a C_HEAD with F = 0 and one block to follow (361-3 5.4.1)
    let (i, c2) = heads[2];
    assert_eq!((i, c2.dpf, c2.full, c2.blocks, c2.ns), (0, DPF_CONFIRMED, false, 1, c.ns));
    let k = v.iter().position(|b| b.2 == Some(c2)).unwrap();
    assert_eq!((v[k + 1].0, v[k + 1].1), (0, 8));
    // then the ACK (class 00b type 001b)
    let (i, a) = heads[3];
    assert_eq!((i, a.class, a.rtype, a.blocks), (1, 0, 1, 0));
    assert_eq!(heads.len(), 4);
}

#[test]
fn packet_data_rate34_and_rate1_unconfirmed() {
    for (flag, dt, per) in [(t3ms::F_RATE34, 8u8, 18usize), (t3ms::F_RATE1, 10, 24)] {
        let mut s = site_with(|_| {});
        let mut log = Log::default();
        let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[TG])], T0);
        register_all(&mut air, &mut log);
        let now = air.now();
        assert!(air.ms[0].send_data(1002, flag, LONG, now));
        let v = data_bursts(&mut air, &mut log, 4000);
        assert_eq!(air.ms[0].status().calls_done, 1);
        let (h, d, n, _) = air.ms[1].data_inbox().expect("delivered");
        assert_eq!((h.dpf, h.blocks as usize), (DPF_UNCONFIRMED, (LONG.len() + 4).div_ceil(per)));
        assert_eq!(&d[..n], LONG);
        assert!(v.iter().skip(1).all(|b| b.1 == dt), "every block at the one rate");
        // to a talkgroup, rate 1 or 3/4 too
        let now = air.now();
        assert!(air.ms[0].send_data(TG, flag | t3ms::F_GROUP, b"to all", now));
        assert!(air.until(4000, &mut log.f(), |a| a.ms[2].data_inbox().is_some_and(|x| &x.1[..x.2] == b"to all")));
        // a damaged block: the CRC-32 fails, nothing is taken (unconfirmed: no retry)
        let before = air.ms[1].data_inbox().unwrap().3;
        let now = air.now();
        assert!(air.ms[0].send_data(1002, flag, b"lost on the air, all of it", now));
        air.damage = 0b1;
        air.run(4000, &mut log.f());
        assert_eq!(air.ms[1].data_inbox().unwrap().3, before);
    }
}

#[test]
fn packet_data_rate1_confirmed_retries_end() {
    // every first block arrives damaged: SACK, F = 0 retries, then the caller gives up after its sends (N_RtryLmt)
    let mut s = site_with(|c| c.data_hang_ms = 4000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED | t3ms::F_RATE1, LONG, now));
    // 5 blocks of 22, then the SACK's C_RDATA and each retry's single block in turn
    air.damage = 0b1 | 0b1 << 6 | 0b1 << 8 | 0b1 << 10;
    let v = data_bursts(&mut air, &mut log, 10_000);
    assert_eq!((air.ms[0].status().calls_done, air.ms[0].status().calls_failed), (0, 1));
    assert!(air.ms[1].data_inbox().is_none());
    let c_heads = v.iter().filter(|b| b.0 == 0 && b.2.is_some()).count();
    assert_eq!(c_heads, 4, "four sends");
    assert!(v.iter().filter(|b| b.0 == 0 && b.2.is_none()).all(|b| b.1 == 10));
    // with one damaged block only, it gets through on the retry
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED | t3ms::F_RATE1, LONG, now + 500));
    air.damage = 0b10000;
    assert!(air.until(10_000, &mut log.f(), settled(0, 1)));
    assert_eq!(air.ms[0].status().calls_done, 1);
    assert_eq!(&air.ms[1].data_inbox().unwrap().1[..LONG.len()], LONG);
}

/// P_AHOY on a packet data channel (6.6.3.3.1.1, 6.6.3.3.1.6): in a multi-item call's data hang time (single
/// item parties leave after their item, 6.6.3.3.2.5), the radio check of a called MS (table 6.51), of the talkgroup
/// (6.52), the selective clear of an MS (6.53); no talkgroup clear there.
#[test]
fn packet_data_radio_check_and_selective_clear() {
    let mut s = site_with(|c| c.data_hang_ms = 10_000);
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[TG])], T0);
    register_all(&mut air, &mut log);
    air.ms[0].pd_hold(8000);
    let said = |log: &Log, t: &str| log.of(EV_LOG).iter().any(|e| e.text().contains(t));
    let mut ahoys = Vec::new();
    let mut wait = |air: &mut Air<3>, log: &mut Log, t: &str| {
        for _ in 0..8000 {
            air.step(&mut log.f());
            let (lcn, o) = (((air.k - 1) & 1) as usize, air.last.ch);
            let csbk = |&c: &usize| o[c].dt == DT_CSBK;
            ahoys.extend((lcn..CHANNELS).step_by(2).filter(csbk).filter_map(|c| Ahoy::decode(&o[c].pdu)));
            if said(log, t) {
                return;
            }
        }
        panic!("no \"{t}\"");
    };
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED | t3ms::F_MULTI, DATA, now));
    assert!(air.until(8000, &mut log.f(), |a| a.ms[1].data_inbox().is_some()));
    let ch = log.of(EV_CH_OPEN)[0].ch as usize;
    assert!(air.site.command("radio_check", 1002, 0), "the called MS, on the data channel");
    wait(&mut air, &mut log, "radio check of 1002 on payload: answered");
    assert_eq!(air.site.status().ch[ch].r#use, USE_HANG, "in the data hang time");
    assert_eq!(air.ms[1].payload_ahoys(), (1, 0));
    assert!(air.site.command("clear_ms", 1002, 0));
    wait(&mut air, &mut log, "selective clear of 1002 on payload: answered");
    air.run(200, &mut log.f());
    assert_eq!((air.ms[1].state(), air.ms[1].payload_ahoys().1), (t3ms::IDLE, 1));
    assert_eq!(air.ms[0].state(), t3ms::PAYLOAD, "the caller stays");
    assert!(air.until(15_000, &mut log.f(), |a| a.site.status().ch[ch].r#use == USE_IDLE));

    // a talkgroup's data: the radio check (6.52); a talkgroup clear isn't in 361-4 for a data channel
    let now = air.now();
    assert!(air.ms[0].send_data(TG, t3ms::F_GROUP | t3ms::F_MULTI, DATA, now));
    let ch = |a: &Air<3>| a.site.status().ch.iter().position(|c| c.r#use == USE_HANG);
    assert!(air.until(8000, &mut log.f(), |a| a.ms[2].data_inbox().is_some() && ch(a).is_some()));
    assert!(!air.site.command("clear_ms", TG, 1), "no table for it");
    assert!(air.site.command("radio_check", TG, 1));
    wait(&mut air, &mut log, &format!("radio check of TG {TG} on payload: "));
    let check = |sk, group, target| Ahoy { group, service_kind: sk, target, source: TSI, ..Default::default() };
    assert_eq!(ahoys[0], check(SK_IND_PD, false, 1002), "table 6.51");
    assert!(ahoys.contains(&check(SK_CANCEL, false, 1002)), "table 6.53");
    assert_eq!(ahoys.last().copied(), Some(check(SK_TG_PD, true, TG)), "table 6.52");
}

// ── supplementary user data on a packet data call (6.4.13, table 6.50 SUPED_SV / SUPED_VAL) ──

/// SUPED_SV on a data call: after the availability check, the C_AHOY from SUPLI with the call's Service_Kind
/// (0010b, table 6.29), the upload, the download to the called MS from SUPLI; then the grant and the data. To a
/// talkgroup: the members take it (repeated), then TD_GRANT. To the site: nobody to give it to, the call goes on.
#[test]
fn packet_data_with_supplementary_data() {
    let mut s = site_with(|_| {});
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG]), ms(1003, &[TG])], T0);
    register_all(&mut air, &mut log);
    const GPS: &[u8] = b"33.5994N 086.6847W 12m";
    assert!(air.ms[0].set_supp(Some(GPS)));
    let now = air.now();
    assert!(air.ms[0].send_data(1002, t3ms::F_CONFIRMED, DATA, now));
    let blocks = tscc_blocks(&mut air, &mut log, 4000);
    let ahoys: Vec<Ahoy> = blocks.iter().filter_map(Ahoy::decode).collect();
    let check = ahoys.iter().position(|a| a.source == 1001 && a.service_kind == SK_IND_PD).expect("availability check");
    let up = ahoys.iter().position(|a| a.source == crate::t3udt::SUPLI).expect("C_AHOY from SUPLI");
    assert!(check < up, "after the availability check (6.4.13.1)");
    assert_eq!((ahoys[up].service_kind, ahoys[up].target, ahoys[up].appended), (SK_IND_PD, 1001, 1));
    assert!(air.until(8000, &mut log.f(), settled(0, 0)));
    assert_eq!(air.ms[0].status().calls_done, 1);
    let (got, n, _) = air.ms[1].supp();
    let (d, len) = got.expect("the called MS took it");
    assert_eq!((&d[..len], n), (GPS, 1));
    assert_eq!(air.ms[0].supp().2, 1, "uploaded once");
    let (_, d, n, _) = air.ms[1].data_inbox().expect("then the data");
    assert_eq!(&d[..n], DATA);
    let said = |log: &Log, t: &str| log.of(EV_LOG).iter().any(|e| e.text().contains(t));
    assert!(said(&log, "supplementary data from 1001 to 1002: delivered"));
    air.run(3000, &mut log.f());

    // to a talkgroup
    assert!(air.ms[0].set_supp(Some(b"to the talkgroup")));
    let now = air.now();
    assert!(air.ms[0].send_data(TG, t3ms::F_GROUP, DATA, now));
    let blocks = tscc_blocks(&mut air, &mut log, 4000);
    let up = blocks.iter().filter_map(Ahoy::decode).find(|a| a.source == crate::t3udt::SUPLI).expect("SUPLI");
    assert_eq!((up.service_kind, up.target), (SK_TG_PD, 1001));
    assert!(air.until(5000, &mut log.f(), settled(0, 1)));
    let took = |m: &Ms| m.supp().0.is_some_and(|(d, len)| d[..len].starts_with(b"to the talkgroup"));
    assert!(air.ms[1..].iter().all(took));
    assert!(air.ms[1..].iter().all(|m| m.data_inbox().is_some_and(|(h, ..)| h.group)));
    air.run(3000, &mut log.f());

    // to the site: not taken, the data goes
    let now = air.now();
    assert!(air.ms[0].send_data(TSI, 0, DATA, now));
    assert!(air.until(5000, &mut log.f(), settled(0, 2)));
    assert_eq!(air.ms[0].status().calls_done, 3);
    assert!(said(&log, &std::format!("supplementary data from 1001 to {TSI}: not taken")));
    air.run(3000, &mut log.f());

    // to IPI the same: SUPED_VAL in the dependent bits isn't an Appended_UDT (table 6.50; refused on air before)
    let now = air.now();
    assert!(air.ms[0].send_data(IPI, 0, DATA, now));
    assert!(air.until(5000, &mut log.f(), settled(0, 3)));
    assert_eq!(air.ms[0].status().calls_done, 4);
    assert!(said(&log, &std::format!("supplementary data from 1001 to {IPI}: not taken")));
}

/// The site's data to an MS that sent it a single item: the response (the gateway's ACK) on the MS's open data
/// channel, with no availability check; a new message (the gateway's reply) held until the MS is back on the TSCC,
/// as it may leave the channel once the item ends (6.6.3.3.2.5), then the check and a channel. An MS on a voice
/// call: the same.
#[test]
fn site_reply_on_the_open_channel_or_after_the_call() {
    let mut s = site_with(|c| {
        c.data_id = GW;
        c.data_hang_ms = 4000;
    });
    let mut log = Log::default();
    let mut air = Air::new(&mut s, [ms(1001, &[TG]), ms(1002, &[TG])], T0);
    register_all(&mut air, &mut log);
    let now = air.now();
    assert!(air.ms[0].send_data(IPI, t3ms::F_CONFIRMED, DATA, now));
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let open = log.of(EV_PD).into_iter().find(|e| e.op == PD_OPEN && e.dst == IPI).expect("the uplink's channel");
    assert!(matches!(air.site.status().ch[open.ch as usize].r#use, USE_CALL | USE_HANG), "still open");
    let now = air.now();
    let n = log.of(EV_PD).len();
    assert!(air.site.pd_send(GW, 1001, false, true, now), "the ACK");
    assert!(air.site.pd_send(GW, 1001, false, false, now), "the reply: held, not refused");
    let blocks = tscc_blocks(&mut air, &mut log, 300);
    let opens = |log: &Log| log.of(EV_PD)[n..].iter().filter(|e| e.op == PD_OPEN && e.src == GW && e.dst == 1001).count();
    let ack = log.of(EV_PD)[n..].iter().find(|e| e.op == PD_OPEN && e.src == GW && e.dst == 1001).copied();
    assert_eq!(ack.expect("the ACK's channel").ch, open.ch, "the MS's open channel");
    assert_eq!(opens(&log), 1, "only the ACK there");
    assert!(blocks.iter().filter_map(Ahoy::decode).all(|a| a.target != 1001), "no availability check yet");
    let blocks = tscc_blocks(&mut air, &mut log, 20_000);
    let ahoy = blocks.iter().filter_map(Ahoy::decode).find(|a| a.source == GW).expect("the check once it's back");
    assert_eq!((ahoy.target, ahoy.service_kind), (1001, SK_IND_PD));
    assert_eq!(opens(&log), 2, "then the reply's channel");
    assert!(air.until(15_000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));
    tscc_blocks(&mut air, &mut log, 8000);
    assert!(!air.site.pd_send(GW, 1001, false, true, air.now()), "a response with no channel: dropped");

    // on a voice call: held, then the check and its own channel
    let now = air.now();
    air.ms[0].act(t3ms::DO_PRIVATE, 1002, 3000, 0, now);
    assert!(air.until(5000, &mut log.f(), |a| a.ms[0].state() == t3ms::PAYLOAD));
    let n = log.of(EV_PD).len();
    let now = air.now();
    assert!(air.site.pd_send(GW, 1001, false, false, now), "held, not refused");
    let blocks = tscc_blocks(&mut air, &mut log, 2000);
    assert!(blocks.iter().filter_map(Ahoy::decode).all(|a| a.source != GW), "no check while it talks");
    assert!(air.until(15_000, &mut log.f(), |a| a.ms[0].state() == t3ms::IDLE));
    let blocks = tscc_blocks(&mut air, &mut log, 8000);
    let ahoy = blocks.iter().filter_map(Ahoy::decode).find(|a| a.source == GW).expect("the check once it's back");
    assert_eq!((ahoy.target, ahoy.service_kind), (1001, SK_IND_PD));
    assert!(log.of(EV_PD)[n..].iter().any(|e| e.op == PD_OPEN && e.src == GW && e.dst == 1001), "then the channel");
    assert!(air.until(15_000, &mut log.f(), |a| a.ms.iter().all(|m| m.state() == t3ms::IDLE)));

    // an unconfirmed single item (the on-air case, 2026-11-14 05:59): its channel drains at once, so the reply
    // doesn't go there; it waits for the clear, then the check and a channel of its own
    let now = air.now();
    let before = air.ms[0].status().calls_done;
    assert!(air.ms[0].send_data(IPI, 0, DATA, now));
    let n = log.of(EV_PD).len();
    assert!(air.until(3000, &mut log.f(), |a| a.ms[0].status().calls_done > before), "item sent");
    assert!(log.of(EV_PD)[n..].iter().any(|e| e.op == PD_OPEN && e.dst == IPI), "the uplink");
    let now = air.now();
    assert!(air.site.pd_send(GW, 1001, false, false, now));
    let blocks = tscc_blocks(&mut air, &mut log, 6000);
    assert!(blocks.iter().filter_map(Ahoy::decode).any(|a| a.source == GW && a.target == 1001), "the check");
    let reply: Vec<Event> =
        log.of(EV_PD)[n..].iter().filter(|e| e.op == PD_OPEN && e.src == GW && e.dst == 1001).copied().collect();
    assert_eq!(reply.len(), 1, "one channel for the reply");
}

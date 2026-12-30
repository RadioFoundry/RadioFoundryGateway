// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The site's own login to a BrandMeister master, or any master that speaks the Homebrew repeater protocol
//! (tier3.md 5.11). A child of the unit (t3unit.rs): it sees the unit's state. Sans-IO: DMRD packets in
//! (rdof_t3unit_bm_dmrd) and out (the io's dmrd hook), HBlink's 55-byte form both ways (rdofradio converts the
//! dialect at the socket).
//!
//! The login is one repeater (two slots) for the whole site:
//! - Up: a call on a payload channel that goes beyond the site (wide_tg, or a private call to an ID not here) goes
//!   up on a slot of the login: the one its talkgroup is on at the master, else a free one. Two at a time; a third
//!   waits for a slot (not sent).
//! - Down: a group call for a talkgroup in wide_tg that the site carries (its radios' subscriptions, static_tg) is
//!   granted as a network call; a private call to a radio registered here as an implicit setup. A call that comes
//!   on the MQTT network too (the same source and destination) plays once: whichever came first.
//! - Private calls: a setup for an ID not at the site is answered (accepted) for the master, at once with no MQTT
//!   network or while it's down; with one, only when nothing there takes it: on a not-found (the router's, at once,
//!   for an ID it can't place), or when no answer came just before the caller's setup_s ends. A site the router took
//!   it to answers within its C_AHOY tries (ahoy_tries times ahoy_every_s) however its MS answers: the call is its
//!   (one held for a power-saving MS or a lent composite TSCC past setup_s is the master's, as the site gives up on it).
//!   A router that floods setups instead lets any gateway's not-found through, which this can't tell from its own.
//! - Talkgroups (activate): the master carries a talkgroup to a login dynamically, once it is keyed there. So when a
//!   radio registers to a talkgroup in wide_tg that isn't on the login yet, the site keys it: voice headers and a
//!   terminator, no voice, from a radio registered to it (radio_src: the master takes a radio's call, not the
//!   login's). A stream down with no voice before its end (another site's key-up) isn't played. When no radio wants a
//!   talkgroup any more and none called on it for unlink_s, the site keys TG 4000 on its slot (it drops every
//!   dynamic talkgroup on that slot: Homebrew has no way to drop one) and keys the slot's others again. renew_s keys
//!   a wanted talkgroup again when nothing was keyed on it for that long (the master's dynamic timer). A talkgroup
//!   pinned to a slot (ts1_tg / ts2_tg) or listed by the master's API is the login's static there: never keyed.

use super::*;
use crate::t3site::{DataHead, DataMsg};
use crate::hblink::{rdof_dmrd_packet, rdof_hb_sink_init, rdof_hb_sink_on_frame, rdof_parse_dmrd, RdofHbSink};
use crate::layer2::{rdof_group_lc, rdof_lc_burst, RDOF_BS_VOICE, RDOF_DATA_XOR};
use crate::mmdvm::rdof_control_to_dt;
use crate::pdu::{rdof_decode_voice_lc, RdofFullLc};

pub const BM_TGS: usize = 24;
pub const BM_PINS: usize = 16;
/// The login's statics the master's API lists that are kept; more are said and left out.
pub const BM_STATICS: usize = 64;
/// After a login, talkgroups wait this long at most for the first read of the API's statics (curl's 20 s and a slot).
const STATICS_HOLD_MS: i64 = 25_000;
/// A slot with nothing up or down for this long is free.
const SLOT_QUIET_MS: i64 = 1000;
/// With an MQTT network too: a setup no site there answered goes to the master this long before the caller's setup_s
/// ends (half of setup_s at most), so the master's accept beats the site's own timer.
const SETUP_MARGIN_MS: i64 = 1000;
/// The master's own dynamic timer (BrandMeister's default): a talkgroup heard down within it is on the login.
const DYNAMIC_MS: i64 = 900_000;
/// The master answers a TG 4000 key-up with a private call from 4000 to its source ("unlinked") within this.
const UNLINK_ANSWER_MS: i64 = 15_000;
/// A stream down on the slot a talkgroup was just moved from is the old slot's, not a static there: one that starts
/// this long after the site keyed it on the other is.
const MOVE_SETTLE_MS: i64 = 3000;
/// One DMRD of a key-up this often.
const KEY_GAP_MS: i64 = 60;
const UNLINK_TG: u32 = 4000;
/// The repeater's own talkgroup: the master keeps it on the login (a radio's announcement goes nowhere else).
const LOCAL_TG: u32 = 9;
const ANNOUNCED: usize = 32;
const ANNOUNCE_Q: usize = 8;
/// Setups waiting for the MQTT network: one per call the site can have pending (voice, and packet data's own).
const WAITS: usize = t3::PENDING + t3::PDS;
/// Packet data calls the master took, kept for their messages: one per data call the site can have.
const DATA_OKS: usize = t3::PDS;
const HEADS: usize = 3;
const KEY_BURSTS: usize = 3; // 2 headers, the terminator
const DATA_OK_MS: i64 = 30_000; // a data call the master took: its message goes up within this
const DATA_WAITS: usize = 2; // packet data messages waiting to go up behind the one going, or for a free slot
const DATA_WAIT_MS: i64 = 20_000; // how long one waits
const DATA_PRE: usize = 15; // preamble CSBKs before a data header going up: the master answers only after a long one

#[derive(Clone, Copy, Default)]
pub struct BmTg {
    tg: u32,
    slot: u8,      // 1, 2: where the master carries it to the login; 0 unknown
    keyed_ms: i64, // the last stream up on it (a key-up or a call); 0 never
    call_ms: i64,  // the last call up on it from a radio here
    heard_ms: i64, // the last stream down for it
    keyed_slot: u8, // the slot the site keyed it on (the master's dynamic there); 0 none
    slot_ms: i64,   // when the site first keyed it on keyed_slot: the master may still send it on the other a moment
    fixed: u8,      // a slot the master carries it on that the site never keyed (a static there); 0 none
    stray: u8,      // a slot whose dynamic doubles it, for tg_tick to drop; 0 none
    stray_done: u8, // the slot last dropped for it (once: a static on both slots stays)
}

#[derive(Clone, Copy, Default)]
struct UpSlot {
    ch: i8, // the payload channel whose call is going up on it; -1 none
    last_ms: i64,
}

#[derive(Clone, Copy, Default)]
struct DownSlot {
    stream: u32,
    last_ms: i64,
    start_ms: i64, // its stream's first frame
}

#[derive(Clone, Copy, Default)]
struct Wait {
    used: bool,
    stream: u32, // the request's
    src: u32,
    dst: u32,
    svc: u8,
    flags: u8, // SETUP_F_DATA: a packet data call
    due_ms: i64,
}

/// A packet data message going up: preamble CSBKs, its header, then its blocks, one each KEY_GAP_MS.
/// A packet data message waiting to go up (the unit's memory starts zeroed: none).
#[derive(Clone, Copy)]
struct DataWait {
    used: bool,
    until_ms: i64,
    nd: NetData,
}

#[derive(Clone, Copy)]
struct DataUp {
    on: bool,
    slot: u8,
    stream: u32,
    pos: usize,
    next_ms: i64,
    msg: DataMsg,
    pre: [[u8; 33]; DATA_PRE],
}

/// A key-up under way: its bursts, one each KEY_GAP_MS.
#[derive(Clone, Copy)]
struct KeyUp {
    on: bool,
    slot: u8,
    src: u32,
    tg: u32,
    stream: u32,
    next: usize,
    next_ms: i64,
    dt: [c_int; KEY_BURSTS],
    n: [c_int; KEY_BURSTS],
    bursts: [[u8; 33]; KEY_BURSTS],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct BmCounts {
    pub calls_up: u32,
    pub calls_down: u32,
    pub no_slot: u32,
    pub duplicates: u32,
    pub not_carried: u32,
    pub keyups_heard: u32,
    pub data_dropped: u32,
    pub setups_answered: u32,
    pub activations: u32,
    pub unlinks: u32,
}

pub struct Bm {
    pub on: bool,
    pub up: bool,
    pub mqtt: bool, // the site has an MQTT network too
    mqtt_link: bool, // and it's connected now: a setup waits for it only then
    pub activate: bool,
    pub renew_ms: i64,
    pub announce: bool, // a radio that registers here is keyed on TG 9 so the master routes its private calls here
    announced: [(u32, i64); ANNOUNCED],
    q: [u32; ANNOUNCE_Q],
    nq: usize,
    pub unlink_ms: i64, // a talkgroup no radio wants any more is dropped this long after the last call on it here
    pub peer_id: u32,
    pub owner: u32, // the login's owner (a hotspot's ID without its two digits): a key-up's source with no radio
    last_src: u32,  // the radio the last key-up came from (radio_src)
    unlinked: (u32, i64, u8), // the source, time and slot of the site's last TG 4000: the master's answer isn't played
    unlink_ans: u32,          // that answer's stream, dropped to its end
    sink: RdofHbSink,
    ups: [UpSlot; 2],
    downs: [DownSlot; 2],
    pins: [(u32, u8); BM_PINS], // (talkgroup, slot) from the settings: statics at the master, never keyed
    statics: [(u32, u8); BM_STATICS], // (talkgroup, slot): the login's statics as the master's API lists them
    statics_known: bool,  // the API's list was read: a talkgroup down on a slot not keyed isn't taken as static
    statics_hold_ms: i64, // no talkgroup keyed until then: the first read after a login is under way
    twins: [u32; 4],            // streams dropped as another network's copy of a call
    heads: [[RdofNetBurst; HEADS]; 2], // per slot: a new stream's headers, held until its voice comes
    nheads: [usize; 2],
    ntwin: usize,
    ch_slot: [u8; CHANNELS], // the slot each channel's call goes up on; 0 none
    ch_held: [bool; CHANNELS], // a channel's call held back while the statics are read (said once)
    pub tgs: [BmTg; BM_TGS],
    waits: [Wait; WAITS],
    data_ok: [(u32, u32, i64); DATA_OKS], // packet data calls the master took: (caller, called, until)
    data: DataUp,
    data_q: [DataWait; DATA_WAITS],
    key: KeyUp,
    next_check_ms: i64,
    pub n: BmCounts,
}

unsafe fn bm(u: *mut Unit) -> *mut Bm {
    addr_of_mut!((*u).bm)
}

unsafe extern "C" fn sink_send(ctx: *mut c_void, d: *const u8, n: usize) {
    let u: *mut Unit = ctx.cast();
    if let Some(f) = (*u).io.dmrd {
        f((*u).io.ctx, d, n);
    }
}

unsafe extern "C" fn sink_rand(ctx: *mut c_void) -> u32 {
    rnd(ctx.cast())
}

pub unsafe fn bm_init(u: *mut Unit, peer_id: u32, mqtt: bool, activate: bool, renew_s: c_int, unlink_s: c_int) {
    let b = bm(u);
    ptr::write_bytes(b, 0, 1);
    (*b).on = true;
    (*b).mqtt = mqtt;
    (*b).activate = activate;
    (*b).renew_ms = i64::from(renew_s.max(0)) * 1000;
    (*b).unlink_ms = i64::from(unlink_s.max(0)) * 1000;
    (*b).peer_id = peer_id;
    (*b).owner = if peer_id > 0xFF_FFFF { peer_id / 100 } else { peer_id };
    rdof_hb_sink_init(addr_of_mut!((*b).sink), peer_id);
    (*b).sink.send = Some(sink_send);
    (*b).sink.rand32 = Some(sink_rand);
    (*b).sink.ctx = u.cast();
    (*b).ups = [UpSlot { ch: -1, last_ms: 0 }; 2];
}

fn busy(b: &Bm, s: usize, now: i64) -> bool {
    (b.ups[s].ch >= 0 && now - b.ups[s].last_ms < SLOT_QUIET_MS)
        || (b.downs[s].stream != 0 && now - b.downs[s].last_ms < SLOT_QUIET_MS)
        || (b.key.on && usize::from(b.key.slot) == s + 1)
        || (b.data.on && usize::from(b.data.slot) == s + 1)
}

fn tg_find(b: &Bm, tg: u32) -> Option<usize> {
    b.tgs.iter().position(|t| t.tg == tg && tg != 0)
}

/// Its entry, made when there is none (the oldest unwanted one goes for it).
fn tg_entry(b: &mut Bm, tg: u32) -> usize {
    if let Some(i) = tg_find(b, tg) {
        return i;
    }
    let i = b.tgs.iter().position(|t| t.tg == 0).unwrap_or_else(|| {
        let mut k = 0;
        for (i, t) in b.tgs.iter().enumerate() {
            if t.keyed_ms.max(t.heard_ms) < b.tgs[k].keyed_ms.max(b.tgs[k].heard_ms) {
                k = i;
            }
        }
        k
    });
    b.tgs[i] = BmTg { tg, ..Default::default() };
    i
}

/// tg's slot as a static of the login at the master: pinned in the settings, else listed by its API. 0: not one.
fn pin_of(b: &Bm, tg: u32) -> u8 {
    b.pins.iter().chain(b.statics.iter()).find(|p| p.0 == tg && tg != 0).map_or(0, |p| p.1)
}

/// Whether tg is a static of the login on slot s (a talkgroup can be static on both).
fn pinned_on(b: &Bm, tg: u32, s: u8) -> bool {
    b.pins.iter().chain(b.statics.iter()).any(|p| p.0 == tg && tg != 0 && p.1 == s)
}

/// A talkgroup's slot at the master: a static's, else the one it was last on (keyed or heard). 0: none.
fn tg_slot(b: &Bm, tg: u32) -> u8 {
    match pin_of(b, tg) {
        0 => tg_find(b, tg).map_or(0, |i| b.tgs[i].slot),
        s => s,
    }
}

/// The slot for something new up on tg. A talkgroup keeps its slot (the master carries it there, and a talkgroup on
/// both would come down twice): when that one is busy, nothing (0); a static on both, either free one. A new one, or
/// a private call: the free slot with fewer talkgroups.
fn slot_for(b: &Bm, tg: Option<u32>, now: i64) -> u8 {
    if tg.is_some_and(|t| pinned_on(b, t, 1) && pinned_on(b, t, 2)) {
        return (1..=2u8).find(|&s| !busy(b, usize::from(s - 1), now)).unwrap_or(0);
    }
    let own = tg.map_or(0, |t| tg_slot(b, t));
    if own != 0 {
        return if busy(b, usize::from(own - 1), now) { 0 } else { own };
    }
    let load = |s: u8| {
        b.tgs.iter().filter(|t| t.tg != 0 && t.slot == s).count()
            + b.pins.iter().filter(|p| p.1 == s).count()
            + b.statics.iter().filter(|p| p.1 == s && !b.pins.iter().any(|q| q.0 == p.0)).count()
    };
    let mut best = 0u8;
    for s in 1..=2u8 {
        if !busy(b, usize::from(s - 1), now) && (best == 0 || load(s) < load(best)) {
            best = s;
        }
    }
    best
}

// ── up: the site's calls ──────────────────────────────────────────────────────

/// A frame of a call on payload channel ch that goes beyond the site (io_uplink).
pub unsafe fn bm_frame(u: *mut Unit, ch: usize, f: &RdofFrame) {
    let b = &mut *bm(u);
    if !b.on || !b.up || ch >= CHANNELS {
        return;
    }
    let now = (*u).now_ms;
    let mut s = b.ch_slot[ch];
    let fresh = f.new_stream || s == 0;
    if fresh {
        if s != 0 && b.ups[usize::from(s - 1)].ch == ch as i8 {
            b.ups[usize::from(s - 1)].ch = -1;
        }
        if !f.has_addr {
            return; // voice before its LC: the sink would hold it on a slot not chosen yet
        }
        if denied(u, NET_BM, f.group, f.dst) {
            return; // the site's rules keep it off the master
        }
        if f.group && now < b.statics_hold_ms && pin_of(b, f.dst) == 0 {
            // the API's statics still being read: a talkgroup up on a slot of its own choosing may double a static
            if !b.ch_held[ch] {
                b.ch_held[ch] = true;
                b.n.no_slot += 1;
                log(u, |o| {
                    o.bytes(b"tier3: brandmeister: ");
                    o.int(i64::from(f.src), 0);
                    o.bytes(b" -> TG ");
                    o.int(i64::from(f.dst), 0);
                    o.bytes(b": the login's statics are still being read, not sent");
                });
            }
            return;
        }
        b.ch_held[ch] = false;
        s = slot_for(b, if f.group { Some(f.dst) } else { None }, now);
        b.ch_slot[ch] = s;
        if s == 0 {
            b.n.no_slot += 1;
            log(u, |o| {
                o.bytes(b"tier3: brandmeister: ");
                o.int(i64::from(f.src), 0);
                o.bytes(if f.group { b" -> TG " } else { b" -> " });
                o.int(i64::from(f.dst), 0);
                o.bytes(b": both slots busy, not sent");
            });
            return;
        }
        b.n.calls_up += 1;
        b.ups[usize::from(s - 1)] = UpSlot { ch: ch as i8, last_ms: now };
        if f.group && f.dst == UNLINK_TG {
            b.unlinked = (0, 0, 0); // a radio's own TG 4000: the master's answer is its to hear
        }
        if f.group {
            let i = tg_entry(b, f.dst);
            b.tgs[i].slot = s;
            b.tgs[i].keyed_ms = now;
            b.tgs[i].call_ms = now;
            if b.tgs[i].keyed_slot != s {
                b.tgs[i].keyed_slot = s;
                b.tgs[i].slot_ms = now;
            }
        }
    }
    let k = usize::from(s - 1);
    if b.ups[k].ch != ch as i8 {
        return; // the slot went to another channel's call
    }
    b.ups[k].last_ms = now;
    if f.group {
        if let Some(i) = tg_find(b, f.dst) {
            b.tgs[i].keyed_ms = now;
            b.tgs[i].call_ms = now;
        }
    }
    let mut g = *f;
    g.slot = c_int::from(s);
    g.new_stream = fresh;
    rdof_hb_sink_on_frame(addr_of_mut!((*bm(u)).sink), &g);
    if f.dt == crate::ffi::RDOF_DT_TERMINATOR_WITH_LC {
        let b = &mut *bm(u);
        b.ups[k].ch = -1;
        b.ch_slot[ch] = 0;
    }
}

/// The channel closed: whatever it had up is over.
pub unsafe fn bm_ch_closed(u: *mut Unit, ch: usize) {
    let b = &mut *bm(u);
    if ch < CHANNELS {
        b.ch_held[ch] = false;
    }
    if ch < CHANNELS && b.ch_slot[ch] != 0 {
        let k = usize::from(b.ch_slot[ch] - 1);
        if b.ups[k].ch == ch as i8 {
            b.ups[k].ch = -1;
        }
        b.ch_slot[ch] = 0;
    }
}

// ── down: the master's calls ──────────────────────────────────────────────────

/// Whether the site carries talkgroup tg from the network: in wide_tg, and wanted (its radios', static_tg).
pub unsafe fn bm_wants(u: *mut Unit, tg: u32) -> bool {
    if !tg_in(&(*u).pol.wide_tg, tg) || denied(u, NET_BM, true, tg) {
        return false;
    }
    if tg_in(&(*u).pol.static_tg, tg) {
        return true;
    }
    let mut t = [0u32; TGS];
    let (n, all) = want_tgs(u, &mut t);
    all || t[..n].contains(&tg)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_dmrd(u: *mut Unit, d: *const u8, n: usize) {
    let b = &mut *bm(u);
    if !b.on || !b.up {
        return;
    }
    let mut x: RdofNetBurst = core::mem::zeroed();
    if !rdof_parse_dmrd(d, n, &mut x) || !(1..=2).contains(&x.slot) {
        return;
    }
    let now = (*u).now_ms;
    let k = (x.slot - 1) as usize;
    let id = u32::from_be_bytes(x.stream_id);
    if id != 0 && b.downs[1 - k].stream == id && now - b.downs[1 - k].last_ms < SLOT_QUIET_MS {
        return; // the same stream on the other slot too (the talkgroup is on both there): played from that one
    }
    let new = b.downs[k].stream != id;
    let start_ms = if new { now } else { b.downs[k].start_ms };
    b.downs[k] = DownSlot { stream: if x.terminator { 0 } else { id }, last_ms: now, start_ms };
    if x.group {
        let i = tg_entry(b, x.dst);
        let pin = pin_of(b, x.dst);
        let s = x.slot as u8;
        let pinned_here = pinned_on(b, x.dst, s);
        let t = &mut b.tgs[i];
        if pin != 0 && !pinned_here && t.stray_done != s && t.stray == 0 {
            // pinned to the other slot: a dynamic here (keyed before a restart, or by hand) doubles it
            t.stray = s;
            log(u, |o| {
                o.bytes(b"tier3: brandmeister: TG ");
                o.int(i64::from(x.dst), 0);
                o.bytes(b" is pinned to slot ");
                o.int(i64::from(pin), 0);
                o.bytes(b": dropping the dynamic on slot ");
                o.int(i64::from(s), 0);
            });
        } else if pin == 0
            && t.keyed_slot != 0
            && t.keyed_slot != s
            && t.keyed_ms != 0
            && now - t.keyed_ms < DYNAMIC_MS
            && start_ms - t.slot_ms >= MOVE_SETTLE_MS
            && t.fixed != s
        {
            // down on a slot the site didn't key: a static there, so the site's dynamic on the other comes down
            // twice; calls go up on the static's slot, and tg_tick drops the dynamic
            t.fixed = s;
            t.stray = t.keyed_slot;
            log(u, |o| {
                o.bytes(b"tier3: brandmeister: TG ");
                o.int(i64::from(x.dst), 0);
                o.bytes(b" is static on slot ");
                o.int(i64::from(s), 0);
                o.bytes(b" at the master: dropping the site's dynamic on slot ");
                o.int(i64::from(3 - s), 0);
            });
        }
        let b = &mut *bm(u);
        let t = &mut b.tgs[i];
        // heard on the other slot just now: the master has it on both, and that slot stays the one it's keyed on
        if t.fixed != 0 {
            t.slot = t.fixed;
            t.heard_ms = now;
        } else if t.slot == s || now - t.heard_ms >= SLOT_QUIET_MS {
            t.slot = s;
            t.heard_ms = now;
        }
        if !bm_wants(u, x.dst) {
            if new {
                (*bm(u)).n.not_carried += 1;
            }
            return;
        }
    } else if x.src == UNLINK_TG
        && ((id != 0 && id == b.unlink_ans)
            || (new && x.dst == b.unlinked.0 && x.slot as u8 == b.unlinked.2 && now - b.unlinked.1 < UNLINK_ANSWER_MS))
    {
        if new {
            // one answer: a TG 4000 the radio sends itself later gets its own
            b.unlink_ans = id;
            b.unlinked = (0, 0, 0);
            b.n.not_carried += 1;
            log(u, |o| {
                o.bytes(b"tier3: brandmeister: 4000 -> ");
                o.int(i64::from(x.dst), 0);
                o.bytes(b": the master's answer to the site's TG 4000, not played");
            });
        }
        return;
    } else if denied(u, NET_BM, false, x.src) {
        if new {
            (*bm(u)).n.not_carried += 1;
        }
        return;
    }
    let b = &mut *bm(u);
    if new {
        b.nheads[k] = 0;
    }
    let mut flags = 0;
    if stream_find(u, id).is_none() && !bm_is_twin(u, id) {
        // a new stream starts with its voice: the headers wait for it, and one that ends first is a key-up
        let (mut dt, mut vn) = (0, 0);
        rdof_control_to_dt(x.control, &mut dt, &mut vn);
        if dt == crate::ffi::RDOF_DT_VOICE_LC_HEADER || dt == crate::ffi::RDOF_DT_PI_HEADER {
            if b.nheads[k] < HEADS {
                b.heads[k][b.nheads[k]] = x;
                b.nheads[k] += 1;
            }
            return;
        }
        if (crate::ffi::RDOF_DT_CSBK..=crate::ffi::RDOF_DT_RATE_1).contains(&dt) {
            if new {
                b.n.data_dropped += 1; // packet data from the master: not carried (yet)
            }
            return;
        }
        if x.terminator {
            if b.nheads[k] != 0 {
                b.n.keyups_heard += 1;
            }
            b.nheads[k] = 0;
            return;
        }
        b.n.calls_down += 1;
        let held = b.heads[k];
        let nh = core::mem::take(&mut b.nheads[k]);
        flags = emergency_of(&held[..nh]);
        for h in &held[..nh] {
            net_burst_in(u, h, flags, true, false);
        }
    }
    net_burst_in(u, &x, flags, true, false);
}

/// MN_F_EMERGENCY when a voice header's LC has the emergency service option (TS 102 361-2 7.2.1, bit 7): the
/// stream is an emergency call, as one from the MQTT network that says so. A stream that starts without its headers
/// isn't one.
fn emergency_of(heads: &[RdofNetBurst]) -> u8 {
    let mut lc: RdofFullLc = unsafe { core::mem::zeroed() };
    let emergency = heads.iter().any(|h| {
        let (mut dt, mut n) = (0, 0);
        rdof_control_to_dt(h.control, &mut dt, &mut n);
        dt == crate::ffi::RDOF_DT_VOICE_LC_HEADER
            && rdof_decode_voice_lc(&h.burst, dt, &mut lc)
            && lc.service_options & 0x80 != 0
    });
    if emergency { MN_F_EMERGENCY } else { 0 }
}

// ── private calls: the setup answered for the master ──────────────────────────

/// A setup the controller sent (EV_NET_SETUP): a request for an ID not here is the master's to answer.
pub unsafe fn bm_setup_out(u: *mut Unit, e: &Event) {
    let b = &mut *bm(u);
    if !b.on || !b.up {
        return;
    }
    if e.op == t3::SETUP_CANCEL {
        for w in b.waits.iter_mut() {
            if w.used && w.stream == e.r#ref {
                w.used = false;
            }
        }
        return;
    }
    if e.op != t3::SETUP_REQUEST || e.flags & t3::SETUP_F_ALS != 0 {
        return; // ambient listening stays on the MQTT network
    }
    // a new call between the two: whichever network takes it carries its data (the master's take is kept anew)
    for d in b.data_ok.iter_mut().filter(|d| d.0 == e.src && d.1 == e.dst) {
        *d = (0, 0, 0);
    }
    if denied(u, NET_BM, false, e.dst) {
        return; // the site's rules keep calls to it off the master
    }
    // the MQTT network asked first, unless the rules keep the call off it: a call a site there takes isn't the master's
    let wait = if b.mqtt && b.mqtt_link && !denied(u, NET_MQTT, false, e.dst) {
        let setup = i64::from((*(*u).site).cfg().setup_ms);
        setup - SETUP_MARGIN_MS.min(setup / 2)
    } else {
        0
    };
    let due = (*u).now_ms + wait;
    let flags = e.flags & t3::SETUP_F_DATA;
    let w = Wait { used: true, stream: e.stream, src: e.src, dst: e.dst, svc: e.svc, flags, due_ms: due };
    // full: the soonest due goes to the master now rather than being lost; its answer's drain may take the slot
    // freed for another setup, so look again
    loop {
        let b = &mut *bm(u);
        if let Some(i) = b.waits.iter().position(|w| !w.used) {
            b.waits[i] = w;
            return;
        }
        let i = (0..WAITS).min_by_key(|&i| b.waits[i].due_ms).unwrap_or(0);
        b.waits[i].due_ms = (*u).now_ms;
        waits_due(u);
    }
}

/// A setup answer from the MQTT network for a request the master may answer: true to drop it (a not-found: the
/// master is asked instead); any other answer is the network's, and the master's wait ends.
pub unsafe fn bm_setup_in(u: *mut Unit, op: u8, reason: u8, r#ref: u32) -> bool {
    let b = &mut *bm(u);
    let Some(i) = b.waits.iter().position(|w| w.used && w.stream == r#ref) else { return false };
    if op == t3::SETUP_REJECT && reason == t3::WHY_NOT_FOUND {
        b.waits[i].due_ms = b.waits[i].due_ms.min((*u).now_ms);
        return true;
    }
    b.waits[i].used = false;
    false
}

unsafe fn waits_due(u: *mut Unit) {
    for i in 0..WAITS {
        let b = &mut *bm(u);
        let w = b.waits[i];
        if !w.used || (*u).now_ms < w.due_ms {
            continue;
        }
        b.waits[i].used = false;
        if !b.up {
            continue;
        }
        b.n.setups_answered += 1;
        log(u, |o| {
            o.bytes(b"tier3: brandmeister: ");
            o.int(i64::from(w.src), 0);
            o.bytes(b" -> ");
            o.int(i64::from(w.dst), 0);
            o.bytes(if w.flags != 0 {
                b": not at a site here, packet data through the master" as &[u8]
            } else {
                b": not at a site here, called through the master"
            });
        });
        if w.flags != 0 {
            let b = &mut *bm(u);
            let now = (*u).now_ms;
            let left = |i: usize| if b.data_ok[i].2 < now { i64::MIN } else { b.data_ok[i].2 };
            let i = (0..DATA_OKS).min_by_key(|&i| left(i)).unwrap_or(0);
            b.data_ok[i] = (w.src, w.dst, (*u).now_ms + DATA_OK_MS);
        }
        let m = Setup {
            op: t3::SETUP_ACCEPT,
            reason: t3::WHY_OK,
            flags: w.flags,
            svc: w.svc,
            src: w.src,
            dst: w.dst,
            stream: rnd(u) | 1,
            r#ref: w.stream,
        };
        t3::rdof_t3_net_setup((*u).site, &m, (*u).now_ms);
        drain(u);
    }
}

// ── packet data: a message to an ID the master took ───────────────────────────

/// A whole message from an MS here for the network (the relay's): true when it goes up to the master, a call it
/// took (bm_setup_out); a talkgroup's, or one the MQTT network took, isn't the master's.
pub unsafe fn bm_data_out(u: *mut Unit, nd: &NetData) -> bool {
    let now = (*u).now_ms;
    let b = &mut *bm(u);
    if !b.on || !b.up || nd.head.group {
        return false;
    }
    let Some(i) = b.data_ok.iter().position(|d| d.0 == nd.head.src && d.1 == nd.head.dst && d.2 >= now) else {
        return false;
    };
    b.data_ok[i].2 = now + DATA_OK_MS; // the call's next message (a retry from the MS) goes the same way
    if b.data.on || slot_for(b, None, now) == 0 || b.data_q.iter().any(|w| w.used) {
        // behind the message going up, or both slots busy (never a second stream on a slot): waits its turn
        match b.data_q.iter().position(|w| !w.used) {
            Some(q) => {
                b.data_q[q] = DataWait { used: true, until_ms: now + DATA_WAIT_MS, nd: *nd };
                log(u, |o| {
                    o.bytes(b"tier3: brandmeister: packet data ");
                    o.int(i64::from(nd.head.src), 0);
                    o.bytes(b" -> ");
                    o.int(i64::from(nd.head.dst), 0);
                    o.bytes(b" waits to go up");
                });
            }
            None => data_lost(u, nd.head.src, nd.head.dst, b"dropped: the queue to the master is full"),
        }
        return true;
    }
    data_start(u, nd);
    true
}

/// A message the site took from an MS (acknowledged on the air) that can't go up: said and counted.
unsafe fn data_lost(u: *mut Unit, src: u32, dst: u32, why: &[u8]) {
    (*bm(u)).n.data_dropped += 1;
    log(u, |o| {
        o.bytes(b"tier3: brandmeister: packet data ");
        o.int(i64::from(src), 0);
        o.bytes(b" -> ");
        o.int(i64::from(dst), 0);
        o.bytes(b" ");
        o.bytes(why);
    });
}

/// The next message waiting goes up once the last is done and a slot is free; one waiting too long is lost.
unsafe fn data_next(u: *mut Unit) {
    let now = (*u).now_ms;
    let b = &mut *bm(u);
    while b.data_q[0].used && b.data_q[0].until_ms < now {
        let w = b.data_q[0];
        b.data_q.rotate_left(1);
        b.data_q[DATA_WAITS - 1].used = false;
        data_lost(u, w.nd.head.src, w.nd.head.dst, b"dropped: no slot to the master for 20 s");
    }
    let b = &mut *bm(u);
    if b.data.on || !b.data_q[0].used || slot_for(b, None, now) == 0 {
        return;
    }
    let w = b.data_q[0];
    b.data_q.rotate_left(1);
    b.data_q[DATA_WAITS - 1].used = false;
    data_start(u, &w.nd);
}

/// A message starts up on a free slot.
unsafe fn data_start(u: *mut Unit, nd: &NetData) {
    let now = (*u).now_ms;
    let Some(msg) = nd.msg() else {
        return data_lost(u, nd.head.src, nd.head.dst, b"dropped: not a message the site can send");
    };
    let slot = slot_for(&*bm(u), None, now);
    let mut pre = [[0u8; 33]; DATA_PRE];
    let cc = c_int::from((*u).cfg.cc);
    crate::mmdvm::rdof_csbk_preambles(msg.head.src, msg.head.dst, false, DATA_PRE as c_int, cc, pre.as_mut_ptr());
    let b = &mut *bm(u);
    b.data = DataUp { on: true, slot, stream: rnd(u) | 1, pos: 0, next_ms: now, msg, pre };
    log(u, |o| {
        o.bytes(b"tier3: brandmeister: packet data ");
        o.int(i64::from(nd.head.src), 0);
        o.bytes(b" -> ");
        o.int(i64::from(nd.head.dst), 0);
        o.bytes(b" up on slot ");
        o.int(i64::from(slot), 0);
        o.bytes(b" (");
        o.int(i64::from(msg.n), 0);
        o.bytes(if msg.n == 1 { b" block)" } else { b" blocks)" });
    });
    data_pump(u);
}

/// The message going up: its data header, then its blocks, as DMRD data bursts.
unsafe fn data_pump(u: *mut Unit) {
    let cc = c_int::from((*u).cfg.cc);
    let b = &mut *bm(u);
    while b.data.on && (*u).now_ms >= b.data.next_ms {
        let d = &mut b.data;
        let mut blk = [0u8; t3::BLOCK_MAX];
        let mut burst = [0u8; 33];
        let (dt, ok) = if d.pos < DATA_PRE {
            burst = d.pre[d.pos];
            (crate::ffi::RDOF_DT_CSBK as u8, true)
        } else {
            let dt = if d.pos == DATA_PRE {
                blk[..10].copy_from_slice(&DataHead { full: true, ..d.msg.head }.encode());
                crate::t3udt::DT_DATA_HDR
            } else {
                blk = d.msg.b[d.pos - DATA_PRE - 1];
                d.msg.rate()
            };
            (dt, crate::t3rf::rdof_t3rf_block_burst(c_int::from(dt), blk.as_ptr(), cc, 0, &mut burst))
        };
        let mut pkt = [0u8; crate::hblink::RDOF_DMRD_LEN];
        let h = d.msg.head;
        rdof_dmrd_packet(d.pos as u8 as c_int, h.src, h.dst, b.peer_id, c_int::from(d.slot), false, c_int::from(dt), 0,
            d.stream, &burst, 0, 0, &mut pkt);
        d.pos += 1;
        d.next_ms += KEY_GAP_MS;
        if d.pos > DATA_PRE + usize::from(d.msg.n) {
            d.on = false;
        }
        if ok {
            sink_send(u.cast(), pkt.as_ptr(), pkt.len());
        }
    }
}

// ── talkgroups: keyed so the master carries them ──────────────────────────────

/// A key-up of tg on slot: two voice headers and the terminator, no voice: the master takes the call's start, and a
/// radio that hears it has nothing to unmute for (this site's own don't hear it either: rdof_t3unit_bm_dmrd).
unsafe fn key_up(u: *mut Unit, src: u32, tg: u32, slot: u8) {
    let mut lc = [0u8; 9];
    rdof_group_lc(src, tg, true, 0, &mut lc);
    let cc = c_int::from((*u).cfg.cc);
    let data_sync = RDOF_BS_VOICE ^ RDOF_DATA_XOR;
    let mut k = KeyUp {
        on: true,
        slot,
        src,
        tg,
        stream: rnd(u) | 1,
        next: 0,
        next_ms: (*u).now_ms,
        dt: [0; KEY_BURSTS],
        n: [0; KEY_BURSTS],
        bursts: [[0; 33]; KEY_BURSTS],
    };
    for h in 0..2 {
        rdof_lc_burst(&lc, crate::ffi::RDOF_DT_VOICE_LC_HEADER, cc, data_sync, &mut k.bursts[h]);
        k.dt[h] = crate::ffi::RDOF_DT_VOICE_LC_HEADER;
    }
    rdof_lc_burst(&lc, crate::ffi::RDOF_DT_TERMINATOR_WITH_LC, cc, data_sync, &mut k.bursts[2]);
    k.dt[2] = crate::ffi::RDOF_DT_TERMINATOR_WITH_LC;
    (*bm(u)).key = k;
    log(u, |o| {
        if tg == LOCAL_TG {
            o.bytes(b"tier3: brandmeister: ");
            o.int(i64::from(src), 0);
            o.bytes(b" registered here: announced on slot ");
            o.int(i64::from(slot), 0);
            return;
        }
        o.bytes(if tg == UNLINK_TG { b"tier3: brandmeister: TG 4000 on slot " } else { b"tier3: brandmeister: keying TG " });
        if tg == UNLINK_TG {
            o.int(i64::from(slot), 0);
            o.bytes(b" (drops its dynamic talkgroups)");
        } else {
            o.int(i64::from(tg), 0);
            o.bytes(b" on slot ");
            o.int(i64::from(slot), 0);
            o.bytes(b" for the radios registered to it, from ");
            o.int(i64::from(src), 0);
        }
    });
}

unsafe fn key_pump(u: *mut Unit) {
    let b = &mut *bm(u);
    while b.key.on && (*u).now_ms >= b.key.next_ms {
        let k = &mut b.key;
        let i = k.next;
        let mut pkt = [0u8; crate::hblink::RDOF_DMRD_LEN];
        rdof_dmrd_packet(
            i as c_int,
            k.src,
            k.tg,
            b.peer_id,
            c_int::from(k.slot),
            true,
            k.dt[i],
            k.n[i],
            k.stream,
            &k.bursts[i],
            0,
            0,
            &mut pkt,
        );
        k.next += 1;
        k.next_ms += KEY_GAP_MS;
        if k.next == KEY_BURSTS {
            k.on = false;
        }
        sink_send(u.cast(), pkt.as_ptr(), pkt.len());
    }
}

/// The talkgroups the site's radios want from the network: their subscriptions and static_tg, in wide_tg.
unsafe fn wanted(u: *mut Unit, out: &mut [u32; TGS]) -> usize {
    let mut t = [0u32; TGS];
    let (m, _) = want_tgs(u, &mut t);
    let mut n = 0;
    for &g in &t[..m] {
        if g != UNLINK_TG && tg_in(&(*u).pol.wide_tg, g) && !denied(u, NET_BM, true, g) {
            out[n] = g;
            n += 1;
        }
    }
    n
}

unsafe fn tg_tick(u: *mut Unit) {
    let now = (*u).now_ms;
    let b = &mut *bm(u);
    if b.key.on || now < b.next_check_ms {
        return;
    }
    if b.nq > 0 {
        let s = slot_for(b, None, now);
        if s != 0 {
            let id = b.q[0];
            b.q.copy_within(1.., 0);
            b.nq -= 1;
            key_up(u, id, LOCAL_TG, s);
            return;
        }
    }
    if !b.activate {
        return;
    }
    b.next_check_ms = now + 500;
    let mut want = [0u32; TGS];
    let nw = wanted(u, &mut want);
    let want = &want[..nw];
    let b = &mut *bm(u);
    // a dynamic on one slot for a talkgroup pinned or static on the other: drop that slot's dynamics
    for i in 0..BM_TGS {
        let t = b.tgs[i];
        if t.tg == 0 || t.stray == 0 {
            continue;
        }
        let s = t.stray;
        if busy(b, usize::from(s - 1), now) {
            continue;
        }
        b.tgs[i].stray = 0;
        b.tgs[i].stray_done = s;
        for x in b.tgs.iter_mut() {
            if x.keyed_slot == s {
                x.keyed_ms = 0;
                x.keyed_slot = 0;
            }
            if x.slot == s && x.fixed == 0 {
                x.heard_ms = 0;
                x.slot = 0;
            }
        }
        b.n.unlinks += 1;
        unlink(u, s);
        return;
    }
    // a talkgroup the site keyed that no radio wants: drop its slot's, unless it was called on lately
    for i in 0..BM_TGS {
        let t = b.tgs[i];
        if t.tg == 0 || t.keyed_ms == 0 || t.slot == 0 || want.contains(&t.tg) || now - t.call_ms < b.unlink_ms
        {
            continue;
        }
        if busy(b, usize::from(t.slot - 1), now) {
            continue;
        }
        let s = t.slot;
        for x in b.tgs.iter_mut() {
            if x.slot == s {
                x.keyed_ms = 0;
                x.heard_ms = 0;
                x.slot = 0;
                x.keyed_slot = 0;
            }
        }
        b.tgs[i] = BmTg::default();
        b.n.unlinks += 1;
        unlink(u, s);
        return;
    }
    // a wanted talkgroup not on the login (never keyed, or past renew_s with nothing heard); none while the API's
    // statics are being read after a login (a static keyed would air on the network)
    if now < b.statics_hold_ms {
        return;
    }
    for &g in want {
        if pin_of(b, g) != 0 {
            continue; // static on its slot at the master: a key-up would only air on the network
        }
        let i = tg_find(b, g);
        let t = i.map(|i| b.tgs[i]).unwrap_or_default();
        // the master's timer runs from the last call keyed here, not from what it sends. One down on a slot the site
        // didn't key (fixed): with the API's statics read (and it not among them, skipped above) a dynamic left
        // from before a restart, timing out unseen, keyed on that slot as well; with no list read, taken as a static
        // while it's heard
        let live = t.keyed_ms != 0 && (b.renew_ms == 0 || now - t.keyed_ms < b.renew_ms.min(DYNAMIC_MS));
        let fixed = !b.statics_known && t.fixed != 0 && now - t.heard_ms < DYNAMIC_MS;
        if live || fixed {
            continue;
        }
        let s = slot_for(b, Some(g), now);
        if s == 0 {
            continue; // its slot is busy: next time
        }
        let i = tg_entry(b, g);
        b.tgs[i].slot = s;
        b.tgs[i].keyed_ms = now;
        if b.tgs[i].keyed_slot != s {
            b.tgs[i].keyed_slot = s;
            b.tgs[i].slot_ms = now;
        }
        b.tgs[i].fixed = 0;
        if b.tgs[i].call_ms == 0 {
            b.tgs[i].call_ms = now; // the unlink's hold counts from here
        }
        b.n.activations += 1;
        key_up(u, radio_src(u, g), g, s);
        return;
    }
}

/// TG 4000 on slot s from a radio here; the master's spoken answer to that radio isn't played.
unsafe fn unlink(u: *mut Unit, s: u8) {
    let src = radio_src(u, 0);
    (*bm(u)).unlinked = (src, (*u).now_ms, s);
    key_up(u, src, UNLINK_TG, s);
}

/// A key-up's source: the master takes a radio's call, not one from a repeater's login ID. A radio registered here to
/// tg (0: any radio registered here), else the radio of the last key-up while it's still registered here (a key-up
/// from a radio gone elsewhere would route its private calls back here), else the login's owner. With announce off,
/// always the owner: a key-up from a radio would route its private calls here, as an announcement does.
unsafe fn radio_src(u: *mut Unit, tg: u32) -> u32 {
    if !(*bm(u)).announce {
        return (*bm(u)).owner;
    }
    let here = |id: u32| (0..t3::REGS).filter_map(|i| (*(*u).site).record_at(i)).any(|r| r.id == id);
    let id = (*(*u).site).radio_for(tg).unwrap_or(0);
    if id != 0 {
        (*bm(u)).last_src = id;
    }
    let last = (*bm(u)).last_src;
    if last != 0 && here(last) {
        return last;
    }
    (*bm(u)).owner
}

/// A radio's registration record was written (del: it left). Its first, and one each renew_s, is announced to the
/// master: a key-up from it on TG 9, so its private calls come here.
pub unsafe fn bm_record(u: *mut Unit, id: u32, del: bool) {
    let b = &mut *bm(u);
    if !b.on || !b.announce {
        return;
    }
    let now = (*u).now_ms;
    let i = b.announced.iter().position(|a| a.0 == id);
    if del && b.last_src == id {
        b.last_src = 0; // gone: no key-up from it any more
    }
    if del {
        if let Some(i) = i {
            b.announced[i] = (0, 0);
        }
        return;
    }
    let every = if b.renew_ms > 0 { b.renew_ms } else { DYNAMIC_MS };
    if i.is_some_and(|i| now - b.announced[i].1 < every) || b.q[..b.nq].contains(&id) || b.nq == ANNOUNCE_Q {
        return;
    }
    let k = i.or_else(|| b.announced.iter().position(|a| a.0 == 0)).unwrap_or_else(|| {
        (0..ANNOUNCED).min_by_key(|&k| b.announced[k].1).unwrap_or(0)
    });
    b.announced[k] = (id, now);
    if b.up {
        b.q[b.nq] = id;
        b.nq += 1;
    }
}

/// The login came up or went down.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_link(u: *mut Unit, up: bool) {
    let b = &mut *bm(u);
    if !b.on || b.up == up {
        return;
    }
    if !up {
        // the messages going up and waiting are lost with the login
        if b.data.on {
            let h = b.data.msg.head;
            data_lost(u, h.src, h.dst, b"dropped: the login went down");
        }
        for i in 0..DATA_WAITS {
            let w = (*bm(u)).data_q[i];
            if w.used {
                data_lost(u, w.nd.head.src, w.nd.head.dst, b"dropped: the login went down");
            }
        }
    }
    let b = &mut *bm(u);
    // whatever the master had is unknown after a new login: key again what's wanted
    for t in b.tgs.iter_mut() {
        *t = BmTg::default();
    }
    b.up = up;
    b.key.on = false;
    b.downs = [DownSlot::default(); 2];
    b.ups = [UpSlot { ch: -1, last_ms: 0 }; 2];
    b.ch_slot = [0; CHANNELS];
    b.ch_held = [false; CHANNELS];
    b.waits = [Wait::default(); WAITS];
    b.data_ok = [(0, 0, 0); DATA_OKS];
    b.data.on = false;
    b.data_q.iter_mut().for_each(|w| w.used = false);
    b.announced = [(0, 0); ANNOUNCED];
    b.nq = 0;
    log(u, |o| (o.bytes(b"tier3: brandmeister: "), o.bytes(if up { b"logged in" } else { b"down" })).1);
}

impl Bm {
    /// Whether the site's calls go to the MQTT network too: it has one (or no BrandMeister login).
    pub fn mqtt_up(&self) -> bool {
        !self.on || self.mqtt
    }
}

/// Whether stream id was dropped as a copy of a call already playing.
pub unsafe fn bm_is_twin(u: *const Unit, id: u32) -> bool {
    (*u).bm.twins.contains(&id) && id != 0
}

/// Stream id (b) is dropped: the other network's copy of the call plays.
pub unsafe fn bm_twin(u: *mut Unit, id: u32, x: &RdofNetBurst, from_bm: bool) {
    log(u, |o| {
        o.bytes(b"tier3: brandmeister: ");
        o.int(i64::from(x.src), 0);
        o.bytes(if x.group { b" -> TG " } else { b" -> " });
        o.int(i64::from(x.dst), 0);
        o.bytes(if from_bm { b": playing from the MQTT network" } else { b": playing from brandmeister" });
    });
    let b = &mut *bm(u);
    b.n.duplicates += 1;
    b.twins[b.ntwin % 4] = id;
    b.ntwin += 1;
}

/// Stream id (b) is the master's second copy of a call already playing (the talkgroup is on both slots there).
pub unsafe fn bm_slot_twin(u: *mut Unit, id: u32, x: &RdofNetBurst) {
    log(u, |o| {
        o.bytes(b"tier3: brandmeister: ");
        o.int(i64::from(x.src), 0);
        o.bytes(if x.group { b" -> TG " } else { b" -> " });
        o.int(i64::from(x.dst), 0);
        o.bytes(b": also down on slot ");
        o.int(i64::from(x.slot), 0);
        o.bytes(b", played once (the talkgroup is on both slots at the master)");
    });
    let b = &mut *bm(u);
    b.n.duplicates += 1;
    b.twins[b.ntwin % 4] = id;
    b.ntwin += 1;
}

pub unsafe fn bm_tick(u: *mut Unit) {
    if !(*bm(u)).on {
        return;
    }
    waits_due(u);
    if (*bm(u)).up {
        data_pump(u);
        data_next(u);
        key_pump(u);
        tg_tick(u);
        key_pump(u);
    }
}

/// The login's static talkgroups from the master's API: the device profile's staticSubscriptions, each
/// {"talkgroup": "91", "slot": "1", ...} (numbers or strings). They replace the last ones. The number taken, or -1
/// when the text isn't a profile or is NULL (the read failed): the last ones stay. Either way talkgroups wait no
/// longer for it (rdof_t3unit_bm_statics_wait).
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_statics(u: *mut Unit, text: *const c_char, len: usize) -> c_int {
    (*bm(u)).statics_hold_ms = 0;
    if text.is_null() {
        return -1;
    }
    let t = core::slice::from_raw_parts(text.cast::<u8>(), len);
    let Some((list, more)) = statics_of(t) else { return -1 };
    let b = &mut *bm(u);
    b.statics_known = true;
    if list == b.statics {
        return list.iter().filter(|p| p.0 != 0).count() as c_int;
    }
    b.statics = list;
    let n = list.iter().filter(|p| p.0 != 0).count();
    log(u, |o| {
        o.bytes(b"tier3: brandmeister: the master lists ");
        o.int((n + more) as i64, 0);
        o.bytes(if n + more == 1 { b" static" } else { b" statics" });
        if more > 0 {
            o.bytes(b" (");
            o.int(more as i64, 0);
            o.bytes(b" past the site's room left out: those may be keyed)");
        }
        for s in 1..=2u8 {
            let mut first = true;
            for p in list.iter().filter(|p| p.0 != 0 && p.1 == s) {
                o.bytes(if first { if s == 1 { b": TS1 " } else { b"; TS2 " } } else { b", " });
                first = false;
                o.int(i64::from(p.0), 0);
            }
        }
        o.bytes(b" (never keyed)");
    });
    n as c_int
}

/// A read of the API's statics started at a login: talkgroups wait for its answer (rdof_t3unit_bm_statics), at most
/// STATICS_HOLD_MS.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_statics_wait(u: *mut Unit) {
    (*bm(u)).statics_hold_ms = (*u).now_ms + STATICS_HOLD_MS;
}

/// What a device profile carries at all times with no key-up: its staticSubscriptions and clusters, each (talkgroup,
/// slot) on slot 1 or 2, and an autoStatic talkgroup on both; and how many past the room. None: no
/// staticSubscriptions (not a profile).
fn statics_of(t: &[u8]) -> Option<([(u32, u8); BM_STATICS], usize)> {
    let (mut out, mut n, mut more) = ([(0u32, 0u8); BM_STATICS], 0, 0);
    let mut add = |tg: u64, slot: u64| {
        let p = (tg as u32, slot as u8);
        if tg == 0 || tg > u64::from(u32::MAX) || !(1..=2).contains(&slot) || out[..n].contains(&p) {
            return;
        }
        if n == BM_STATICS {
            more += 1;
            return;
        }
        out[n] = p;
        n += 1;
    };
    // what the master carries to the login at all times with no key-up: its statics and the clusters it's in (not
    // timedSubscriptions: only in their window, and a radio's talkgroup outside it must be keyed)
    let mut any = false;
    for key in [&b"\"staticSubscriptions\""[..], b"\"clusters\""] {
        let Some(mut list) = array_of(t, key) else { continue };
        any |= key == b"\"staticSubscriptions\"";
        // each object in it, whole (one may hold arrays or objects of its own)
        while let Some(o) = list.iter().position(|&c| c == b'{') {
            let Some(e) = span(&list[o..]) else { break };
            let obj = &list[o..=o + e];
            if let (Some(tg), Some(slot)) = (field_num(obj, b"\"talkgroup\""), field_num(obj, b"\"slot\"")) {
                add(tg, slot);
            }
            list = &list[o + e + 1..];
        }
    }
    if !any {
        return None;
    }
    // an autoStatic talkgroup (a number, not null): static on whichever slot it's used on
    if let Some(tg) = field_num(t, b"\"autoStatic\"") {
        add(tg, 1);
        add(tg, 2);
    }
    Some((out, more))
}

/// The text inside the array after key ("key": [ ... ]), to its own ']'. None: no such array.
fn array_of<'a>(t: &'a [u8], key: &[u8]) -> Option<&'a [u8]> {
    let at = t.windows(key.len()).position(|w| w == key)? + key.len();
    let open = at + t[at..].iter().position(|&c| c == b'[')?;
    if t[at..open].iter().any(|&c| !(c == b':' || c.is_ascii_whitespace())) {
        return None;
    }
    let close = open + span(&t[open..])?;
    Some(&t[open + 1..close])
}

/// Where the '[' or '{' at t[0] closes (those inside counted, strings skipped). None: it doesn't.
fn span(t: &[u8]) -> Option<usize> {
    let (mut depth, mut s, mut esc) = (0usize, false, false);
    for (i, &c) in t.iter().enumerate() {
        if s {
            (esc, s) = (!esc && c == b'\\', esc || c != b'"');
            continue;
        }
        match c {
            b'"' => s = true,
            b'[' | b'{' => depth += 1,
            b']' | b'}' => {
                depth = depth.checked_sub(1)?;
                if depth == 0 {
                    return Some(i);
                }
            }
            _ => {}
        }
    }
    None
}

/// The number after key in an object's text, among its own fields: "key": 12 or "key": "12".
fn field_num(obj: &[u8], key: &[u8]) -> Option<u64> {
    let at = own_key(obj, key)? + key.len();
    let v = obj[at..].iter().skip_while(|&&c| c == b':' || c == b'"' || c.is_ascii_whitespace());
    let mut x = 0u64;
    let mut any = false;
    for &c in v.take_while(|c| c.is_ascii_digit()) {
        x = x.checked_mul(10)?.checked_add(u64::from(c - b'0'))?;
        any = true;
    }
    any.then_some(x)
}

/// Where key ("name", quotes included) is one of the object's own fields (not one inside a value); the whole text when
/// it isn't an object.
fn own_key(obj: &[u8], key: &[u8]) -> Option<usize> {
    let top = usize::from(obj.first() == Some(&b'{'));
    let (mut depth, mut s, mut esc) = (0usize, false, false);
    for (i, &c) in obj.iter().enumerate() {
        if s {
            (esc, s) = (!esc && c == b'\\', esc || c != b'"');
            continue;
        }
        match c {
            b'"' if depth == top && obj[i..].starts_with(key) => return Some(i),
            b'"' => s = true,
            b'[' | b'{' => depth += 1,
            b']' | b'}' => depth = depth.saturating_sub(1),
            _ => {}
        }
    }
    None
}

/// Talkgroup tg always goes on slot (1, 2) of the login; 0 unpins it. False: no room.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_pin(u: *mut Unit, tg: u32, slot: c_int) -> bool {
    let b = &mut *bm(u);
    if let Some(i) = b.pins.iter().position(|p| p.0 == tg) {
        b.pins[i] = if (1..=2).contains(&slot) { (tg, slot as u8) } else { (0, 0) };
        return true;
    }
    if !(1..=2).contains(&slot) || tg == 0 {
        return slot == 0;
    }
    match b.pins.iter().position(|p| p.0 == 0) {
        Some(i) => {
            b.pins[i] = (tg, slot as u8);
            true
        }
        None => false,
    }
}

/// Ranges network net (0 MQTT, 1 the master) doesn't carry: kind 0 talkgroups, 1 private calls (the ID called up,
/// calling down). Replaces what was set; false: more than fit (16), the rest not kept.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_deny(
    u: *mut Unit,
    net: c_int,
    kind: c_int,
    r: *const crate::plan::RdofIdrange,
    n: usize,
) -> bool {
    if !(0..=1).contains(&net) || !(0..=1).contains(&kind) {
        return false;
    }
    let d = &mut (*u).deny[net as usize][kind as usize];
    d.n = 0;
    let src = if r.is_null() { &[][..] } else { core::slice::from_raw_parts(r, n) };
    for g in src {
        if d.n == d.r.len() {
            return false;
        }
        d.r[d.n] = (g.lo, g.hi);
        d.n += 1;
    }
    true
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm(
    u: *mut Unit,
    peer_id: u32,
    mqtt: bool,
    activate: bool,
    renew_s: c_int,
    unlink_s: c_int,
    announce: bool,
) {
    bm_init(u, peer_id, mqtt, activate, renew_s, unlink_s);
    (*bm(u)).announce = announce;
}

/// The site's MQTT network connected or lost: while it's down, the master answers setups at once, those waiting too.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_mqtt_link(u: *mut Unit, up: bool) {
    let b = &mut *bm(u);
    b.mqtt_link = up;
    if !up {
        let now = (*u).now_ms;
        for w in b.waits.iter_mut().filter(|w| w.used) {
            w.due_ms = w.due_ms.min(now);
        }
        waits_due(u);
    }
}

/// {"up", "calls_up", ...,"tgs": [{"tg", "slot", "keyed_s", "heard_s"}]}: the status page's brandmeister part.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_bm_json(u: *const Unit, out: *mut c_char, cap: usize) -> usize {
    let b = &(*u).bm;
    let now = (*u).now_ms;
    c_out(out, cap, |o| {
        o.bytes(b"{\"up\": ");
        o.bytes(if b.up { b"true" } else { b"false" });
        let n = &b.n;
        for (k, v) in [
            (&b"calls_up"[..], n.calls_up),
            (b"calls_down", n.calls_down),
            (b"no_slot", n.no_slot),
            (b"duplicates", n.duplicates),
            (b"not_carried", n.not_carried),
            (b"keyups_heard", n.keyups_heard),
            (b"data_dropped", n.data_dropped),
            (b"setups_answered", n.setups_answered),
            (b"activations", n.activations),
            (b"unlinks", n.unlinks),
        ] {
            o.bytes(b", \"");
            o.bytes(k);
            o.bytes(b"\": ");
            o.int(i64::from(v), 0);
        }
        o.bytes(b", \"tgs\": [");
        let mut first = true;
        for t in b.tgs.iter().filter(|t| t.tg != 0 && t.slot != 0) {
            if !first {
                o.bytes(b", ");
            }
            first = false;
            o.bytes(b"{\"tg\": ");
            o.int(i64::from(t.tg), 0);
            o.bytes(b", \"slot\": ");
            o.int(i64::from(t.slot), 0);
            for (k, at) in [(&b"keyed_s"[..], t.keyed_ms), (b"heard_s", t.heard_ms)] {
                if at != 0 {
                    o.bytes(b", \"");
                    o.bytes(k);
                    o.bytes(b"\": ");
                    o.int((now - at) / 1000, 0);
                }
            }
            o.bytes(b"}");
        }
        o.bytes(b"]}");
    })
}

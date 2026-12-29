// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The TSCC's other C_BCAST announcements and power save (docs/spec/fw/tier3.md section 3.11), ETSI TS 102 361-4:
//! - CallTimer_Parms (6.7.1.2, table 7.70): the site's call timers as the tokens of annex A tables A.2 and A.4;
//! - Vote_Now (6.7.1.3, table 7.71): an adjacent site's TSCC to assess, then VOTE_BLK TDMA frames (one TSCC slot
//!   each) of blocked random access (C_ALOHA with ADRNULL and Mask 24); the VN_AP form (table 7.72) when its
//!   logical channel can't be used here;
//! - Ann_WD_TSCC (6.7.1.1, table 7.69): the adjacent sites' TSCCs for the MSs' hunt lists, two to a CSBK;
//! - which of the adjacent sites' TSCC channels Chan_Freq announces (6.1.2: broadcasts may add to the MS's plan);
//! - MassReg (6.4.5, tables 7.76 and 6.12): a mass re-registration, on command or at start, repeated in every
//!   power save frame while power save is offered (6.4.5.1 f);
//! - power save (6.4.7): PowerSave_RQ in a registration, the PowerSave_Offset in its C_ACKD's Response_Info, and
//!   the C_AHOYs to a sleeping MS held for its wake frame (PS_Counter, the Common_Slot_Counter's 7 high bits).
//!
//! A child module of t3site: it works on the site's own state.

use super::*;

/// Mass registration broadcasts without power save, a second apart (the MS ignores repeats in its window).
const MASS_SENDS: u16 = 3;
/// A registration demanded of one MS: within 1 s (table 7.77 Reg_Window 2)
const DEMAND_WINDOW_S: u32 = 1;
/// Slots of a power save frame: 4 Common_Slot_Counter steps of 120 ms (figure 6.29).
const PS_FRAME_K: i64 = 16;
/// The first slots of a wake frame in which a held C_AHOY is let go: it airs within the frame.
const PS_SEND_K: i64 = 8;

/// Table 6.12: Treg_Window in ms for Reg_Window 1-15 (0 cancels).
const REG_WINDOW_MS: [u32; 16] =
    [0, 500, 1000, 2000, 5000, 10_000, 20_000, 30_000, 100_000, 300_000, 1_000_000, 3_000_000, 10_000_000, 30_000_000, 100_000_000, 200_000_000];

/// The Reg_Window of a window in seconds: the smallest that covers it (0: cancel; 15 at most).
pub fn reg_window_of(secs: f64) -> u8 {
    if secs <= 0.0 {
        return 0;
    }
    (1..16).find(|&w| f64::from(REG_WINDOW_MS[w]) >= secs * 1000.0).unwrap_or(15) as u8
}

/// Treg_Window in ms (table 6.12).
pub fn reg_window_ms(w: u8) -> u32 {
    REG_WINDOW_MS[usize::from(w & 15)]
}

/// Table A.2: T_EMERG_TIMER's seconds for a token 1-510.
fn emerg_secs(t: u32) -> u32 {
    match t {
        0..=10 => t,
        11..=20 => 15 + 5 * (t - 11),
        21..=28 => 75 + 15 * (t - 21),
        29..=40 => 210 + 30 * (t - 29),
        41..=51 => 600 + 60 * (t - 41),
        _ => 1500 + 300 * (t - 52),
    }
}

/// Table A.3: T_PACKET_TIMER's seconds for a token 1-30.
fn packet_secs(t: u32) -> u32 {
    match t {
        0..=5 => t,
        6..=10 => 10 + 5 * (t - 6),
        11..=12 => 45 + 15 * (t - 11),
        13..=20 => 90 + 30 * (t - 13),
        21..=25 => 360 + 60 * (t - 21),
        _ => 900 + 300 * (t - 26),
    }
}

/// Table A.4 (and A.5): T_MS-MS_TIMER's seconds for a token 1-4094.
fn msms_secs(t: u32) -> u32 {
    match t {
        0..=59 => t,
        60..=107 => 60 + 5 * (t - 60),
        108..=138 => 300 + 30 * (t - 108),
        _ => 1260 + 60 * (t - 139),
    }
}

/// The smallest token whose time reaches ms, max at most.
fn token_up(ms: u32, max: u32, secs: fn(u32) -> u32) -> u32 {
    (1..=max).find(|&t| u64::from(secs(t)) * 1000 >= u64::from(ms)).unwrap_or(max)
}

/// The largest token whose time doesn't pass ms (the MS's timer ends first, before the site's), 1 at least;
/// 0 ms is infinity.
fn token(ms: u32, max: u32, secs: fn(u32) -> u32) -> u32 {
    if ms == 0 {
        return max + 1;
    }
    let s = ms / 1000;
    let (mut lo, mut hi) = (1, max);
    while lo < hi {
        let mid = (lo + hi).div_ceil(2);
        if secs(mid) <= s {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    lo
}

/// CallTimer_Parms (table 7.70): T_EMERG_TIMER (9), T_PACKET_TIMER (5) in Parms 1, T_MS-MS_TIMER (12) and
/// T_MS-LINE_TIMER (12) in Parms 2: the site's own timers, so the MS's end with them (0 ms: infinity).
pub fn call_timers(reg: bool, backoff: u8, syscode: u16, t: &CallTimers) -> Bcast {
    let p1 = token(t.emergency_ms, 510, emerg_secs) << 5 | token(t.packet_ms, 30, packet_secs);
    let p2 = token(t.call_ms, 4094, msms_secs) << 12 | token(t.line_ms, 4094, msms_secs);
    Bcast { lb: true, ann: BC_CALL_TIMERS, parms1: p1 as u16, reg, backoff, syscode, parms2: p2 }
}

/// The site's overall call timers, in ms (0: infinity).
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct CallTimers {
    pub emergency_ms: u32,
    pub packet_ms: u32,
    pub call_ms: u32,
    pub line_ms: u32,
}

/// A CallTimer_Parms field's seconds: None the MS's own, u32::MAX infinity.
fn field_secs(t: u32, inf: u32, secs: fn(u32) -> u32) -> Option<u32> {
    match t {
        0 => None,
        t if t == inf => Some(u32::MAX),
        t => Some(secs(t)),
    }
}

/// A CallTimer_Parms' emergency, packet, MS-MS and line timers in seconds (None: the MS's own; u32::MAX: infinity).
pub fn call_timers_of(b: &Bcast) -> [Option<u32>; 4] {
    let (p1, p2) = (u32::from(b.parms1), b.parms2);
    [
        field_secs(p1 >> 5 & 0x1FF, 511, emerg_secs),
        field_secs(p1 & 31, 31, packet_secs),
        field_secs(p2 >> 12 & 0xFFF, 4095, msms_secs),
        field_secs(p2 & 0xFFF, 4095, msms_secs),
    ]
}

/// CH_VOTE's value for "the frequencies follow in a VN_AP block" (7.2.19.3 c).
pub const CH_ABSOLUTE: u16 = 0xFFF;

/// Vote_Now (table 7.71): the adjacent TSCC's 14 syscode bits, its Active_Connection when known, the confirmed
/// channel priority (this site's, `prio`) and the adjacent one (the neighbor's; table 6.81), and CH_VOTE: its logical
/// channel in a single CSBK, or with `absolute` 4095 in the header of an MBC whose VN_AP block (vn_ap) follows.
pub fn vote_now(reg: bool, backoff: u8, syscode: u16, n: &Neighbor, prio: u8, absolute: bool) -> Bcast {
    let ch = if absolute { CH_ABSOLUTE } else { n.chan & 0xFFF };
    let p2 = (u32::from(n.active_known != 0) << 23)
        | (u32::from(n.active_known != 0 && n.active != 0) << 22)
        | (u32::from(prio & 7) << 19)
        | (u32::from(n.prio_adjacent & 7) << 16)
        | u32::from(ch);
    Bcast { lb: !absolute, ann: BC_VOTE_NOW, parms1: n.syscode >> 2, reg, backoff, syscode, parms2: p2 }
}

/// VN_AP (7.2.19.3.1, table 7.72): the second block of an absolute Vote_Now, the neighbor TSCC's color code and its
/// CdefParms (7.2.42: its logical number and frequencies, the MS's view as in BC_AP). The layout is BC_AP's with the
/// color code in the low 4 bits of BC_AP's reserved octet.
pub fn vn_ap(n: &Neighbor) -> [u8; 10] {
    let mut b = BcAp { chan: n.chan, tx_hz: n.rx_hz, rx_hz: n.tx_hz }.encode();
    b[1] = n.cc & 15;
    b
}

/// A VN_AP block's color code and CdefParms.
pub fn vn_ap_of(b: &[u8; 10]) -> Option<(u8, BcAp)> {
    Some((b[1] & 15, BcAp::decode(b)?))
}

/// How the site names an adjacent site's TSCC channel (tier3.md 3.11).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum NbChan {
    /// By its logical number, which Chan_Freq announces: its frequencies are known and no carrier here, nor an
    /// earlier neighbor, has the number.
    Announced,
    /// By its logical number, not announced: its frequencies aren't known, or the number already names the same
    /// frequencies (a carrier here, or an earlier neighbor's).
    Logical,
    /// Only by its frequencies (Vote_Now's VN_AP): the number names other frequencies here (a carrier's, or an
    /// earlier neighbor's). Chan_Freq, Adjacent_Site and Ann_WD_TSCC leave it out.
    Clash,
}

/// Ann_WD_TSCC as a CSBK (table 7.69): up to two TSCCs, each with its color code (0 for a withdrawal) and AW_FLAG
/// (0 add, 1 withdraw); CHNULL (0) for none.
pub fn ann_wd_tscc(reg: bool, backoff: u8, syscode: u16, ch: [(u16, u8, bool); 2]) -> Bcast {
    let cc = |(c, cc, wd): (u16, u8, bool)| if c == 0 || wd { 0 } else { u16::from(cc & 15) };
    let p1 = cc(ch[0]) << 6 | cc(ch[1]) << 2 | u16::from(ch[0].2) << 1 | u16::from(ch[1].2);
    let p2 = u32::from(ch[0].0 & 0xFFF) << 12 | u32::from(ch[1].0 & 0xFFF);
    Bcast { lb: true, ann: BC_ANN_WD_TSCC, parms1: p1, reg, backoff, syscode, parms2: p2 }
}

/// MassReg (table 7.76): Reg_Window (4) and the Aloha-style Mask (5) in Parms 1, the address in Parms 2.
pub fn mass_reg(reg: bool, backoff: u8, syscode: u16, window: u8, mask: u8, addr: u32) -> Bcast {
    let p1 = u16::from(window & 15) << 5 | u16::from(mask.min(24));
    Bcast { lb: true, ann: BC_MASS_REG, parms1: p1, reg, backoff, syscode, parms2: addr & 0xFF_FFFF }
}

/// A MassReg's Reg_Window, Mask and address.
pub fn mass_reg_of(b: &Bcast) -> (u8, u8, u32) {
    ((b.parms1 >> 5 & 15) as u8, (b.parms1 & 31) as u8, b.parms2)
}

/// Whether a MassReg's Mask and address take in this MS (6.4.5.1, as 6.1.3).
pub fn mass_reg_applies(mask: u8, addr: u32, id: u32) -> bool {
    let m = if mask >= 24 { 0xFF_FFFF } else { (1u32 << mask) - 1 };
    (addr ^ id) & m == 0
}

/// PS_Counter (6.4.7.1): the Common_Slot_Counter (one step a 120 ms short LC) without its 2 low bits, 0-127.
pub fn ps_counter(k: i64) -> u8 {
    (k.div_euclid(PS_FRAME_K).rem_euclid(128)) as u8
}

/// Whether slot k is in the wake frame of PowerSave_RQ rq with PowerSave_Offset off (table 6.14).
pub fn ps_wake(k: i64, rq: u8, off: u8) -> bool {
    let mask = (1u8 << rq.min(7)) - 1;
    ps_counter(k) & mask == off & mask
}

#[derive(Clone, Copy, Default)]
pub(super) struct BcState {
    next_timers_ms: i64,
    next_vote_ms: i64,
    vote_idx: usize,
    vote_blk_k: i64,
    next_ann_ms: i64,
    ann_idx: usize,
    mass_window: u8,
    mass_mask: u8,
    mass_addr: u32,
    mass_left: u16,
    mass_frame: i64,
    next_mass_ms: i64,
    started: bool,
    slc_late: i64,       // slots the short LC on air may run behind (set_slc_late)
    ps_grant_frame: i64, // the last power save frame whose sleepers' calls were looked at (ps_regrant)
}

impl Site {
    /// CallTimer_Parms: the site's timers, or (left Some(ch)) with ch's call's own timer at the time it has left, for
    /// a late entrant's timer to end with the call's (6.6.2.4.2). That one rounds up: a late entrant's timer ending
    /// first would end the call for all with its P_MAINT; the site's P_CLEAR ends it instead.
    pub(super) fn timers_bcast(&self, left: Option<usize>) -> [u8; 10] {
        let c = &self.cfg;
        let t =
            CallTimers { emergency_ms: c.emergency_call_ms, packet_ms: c.packet_ms, call_ms: c.call_ms, line_ms: c.line_ms };
        let mut b = call_timers(self.reg_bit(), self.backoff(), self.syscode, &t);
        if let Some(ch) = left {
            let ch = &self.chans[ch];
            let ms = (ch.call_end_ms - self.now).clamp(1000, i64::from(u32::MAX)) as u32;
            match ch.flags {
                f if f & F_DATA != 0 => b.parms1 = b.parms1 & !31 | token_up(ms, 30, packet_secs) as u16,
                f if f & F_EMERGENCY != 0 => b.parms1 = b.parms1 & 31 | (token_up(ms, 510, emerg_secs) << 5) as u16,
                _ if ch.phone != 0 => b.parms2 = b.parms2 & !0xFFF | token_up(ms, 4094, msms_secs),
                _ => b.parms2 = b.parms2 & 0xFFF | token_up(ms, 4094, msms_secs) << 12,
            }
        }
        b.encode()
    }

    /// Whether a grant into ch's running call goes between CallTimer_Parms with its time left and the site's own:
    /// the timers broadcast, the call's timer neither infinite nor past, and no such sequence under way.
    pub(super) fn timers_left(&self, ch: usize) -> bool {
        let end = self.chans[ch].call_end_ms;
        self.cfg.call_timers_ms > 0
            && end != i64::MAX
            && end - self.now >= LE_MIN_LEFT_MS
            && self.le_left == 0
            && !self.withdrawn
    }

    /// Starts the time-left sequence for ch's grants (6.6.2.4.2): CallTimer_Parms with its time left, the grants,
    /// the site's own, in the TSCC's next blocks with nothing else between (an Aloha at most), so no new call's grant
    /// takes the time left.
    pub(super) fn le_start(&mut self, ch: usize, grants: &[[u8; 10]]) {
        self.chans[ch].le_timers_ms = self.now;
        let n = grants.len() + 2;
        self.le_seq[0] = self.timers_bcast(Some(ch));
        self.le_seq[1..n - 1].copy_from_slice(grants);
        self.le_seq[n - 1] = self.timers_bcast(None);
        (self.le_n, self.le_left) = (n, n);
    }

    /// The time-left sequence's next block.
    pub(super) fn le_next(&mut self) -> [u8; 10] {
        self.le_left -= 1;
        if self.le_left == 0 {
            self.bc.next_timers_ms = self.now; // the site's own once more, at the next broadcast
        }
        self.le_seq[self.le_n - 1 - self.le_left]
    }

    /// A time-left sequence cut short (the TSCC lent or withdrawn): the site's own timers go out as soon as they can.
    pub(super) fn le_drop(&mut self) {
        if self.le_left > 0 {
            self.bc.next_timers_ms = self.now;
        }
        self.le_left = 0;
    }

    /// 6.4.5.0: demands a registration from one MS (Mask 24, its address) when no mass re-registration is under
    /// way; false when one is (try again later).
    pub(super) fn demand_registration(&mut self, ms: u32) -> bool {
        if self.bc.mass_left > 0 || ms == 0 {
            return false;
        }
        self.mass_registration(DEMAND_WINDOW_S, ms)
    }

    /// A registration from ms: a demand of it alone is answered, its repeats stop.
    pub(super) fn demand_answered(&mut self, ms: u32) {
        if self.bc.mass_left > 0 && self.bc.mass_mask == 24 && self.bc.mass_addr == ms && self.bc.mass_window != 0 {
            self.bc.mass_left = 0;
        }
    }

    /// Starts a mass re-registration: every MS (ms 0) or one MS, within secs (0 cancels one under way).
    pub(super) fn mass_registration(&mut self, secs: u32, ms: u32) -> bool {
        if ms > 0xFF_FFFF {
            return false;
        }
        // the repeats all fall in the window, so an MS that heard one ignores the rest (6.4.5.1 e): with power save
        // one in each frame for the longest cycle, and the window at least that long
        let left = if self.cfg.power_save > 0 { 1u16 << self.cfg.power_save } else { MASS_SENDS };
        let span_s = if self.cfg.power_save > 0 { f64::from(left) * PS_FRAME_K as f64 * 0.03 } else { 0.0 };
        let w = if secs == 0 { 0 } else { reg_window_of(f64::from(secs).max(span_s)) };
        self.bc.mass_window = w;
        self.bc.mass_mask = if ms != 0 { 24 } else { 0 };
        self.bc.mass_addr = ms;
        self.bc.mass_left = left; // a cancel too: every sleeping MS hears it
        self.bc.mass_frame = -1;
        self.bc.next_mass_ms = self.now;
        self.log(format_args!("mass re-registration, window {} s, {}", reg_window_ms(w) / 1000, ms));
        true
    }

    /// The announcements of this module that are due (at most one a call), for due_bcast.
    pub(super) fn due_bcast_more(&mut self, reg: bool, bo: u8, sc: u16) -> Option<([u8; 10], u8, Option<[u8; 10]>)> {
        let now = self.now;
        if !self.bc.started {
            self.bc.started = true;
            if self.cfg.mass_reg_start != 0 {
                let secs = reg_window_ms(self.cfg.mass_reg_start).div_ceil(1000);
                self.mass_registration(secs, 0);
            }
        }
        if self.bc.mass_left > 0 && now >= self.bc.next_mass_ms {
            let frame = self.ps_k().div_euclid(PS_FRAME_K);
            if self.cfg.power_save == 0 || frame != self.bc.mass_frame {
                // with power save: once in each frame, so every wake frame hears one
                self.bc.mass_frame = frame;
                self.bc.mass_left -= 1;
                let every = (i64::from(reg_window_ms(self.bc.mass_window)) / i64::from(MASS_SENDS)).clamp(60, 1000);
                self.bc.next_mass_ms = if self.cfg.power_save > 0 { now } else { now + every };
                let b = mass_reg(reg, bo, sc, self.bc.mass_window, self.bc.mass_mask, self.bc.mass_addr);
                return Some((b.encode(), DT_CSBK, None));
            }
        }
        if self.cfg.call_timers_ms > 0 && now >= self.bc.next_timers_ms {
            self.bc.next_timers_ms = now + self.cfg.call_timers_ms as i64;
            return Some((self.timers_bcast(None), DT_CSBK, None));
        }
        let nn = self.nneighbors;
        if self.cfg.vote_now_ms > 0 && nn > 0 && now >= self.bc.next_vote_ms {
            let i = self.bc.vote_idx % nn;
            self.bc.vote_idx = (i + 1) % nn;
            self.bc.next_vote_ms = now + (self.cfg.vote_now_ms as i64 / nn as i64).max(1000);
            let n = self.neighbors[i];
            let abs = self.nb_chan(i) == NbChan::Clash;
            // this block (and VN_AP's), then VOTE_BLK TDMA frames: one TSCC slot each, every other k
            self.bc.vote_blk_k = self.k + 2 * (i64::from(self.cfg.vote_blk) + 1 + i64::from(abs));
            let b = vote_now(reg, bo, sc, &n, self.cfg.priority, abs).encode();
            return Some(if abs { (b, DT_MBC_HDR, Some(vn_ap(&n))) } else { (b, DT_CSBK, None) });
        }
        if self.cfg.ann_tscc_ms > 0 && nn > 0 && now >= self.bc.next_ann_ms {
            // the ones a logical number names rightly (the MBC form with BC_AP isn't built)
            let mut ix = [0usize; NEIGHBORS];
            let mut m = 0;
            for i in (0..nn).filter(|&i| self.nb_chan(i) != NbChan::Clash) {
                ix[m] = i;
                m += 1;
            }
            self.bc.next_ann_ms = now + (self.cfg.ann_tscc_ms as i64 / m.div_ceil(2).max(1) as i64).max(1000);
            if m > 0 {
                let pairs = m.div_ceil(2);
                let j = self.bc.ann_idx % pairs * 2;
                self.bc.ann_idx = (self.bc.ann_idx + 1) % pairs;
                let one = |n: &Neighbor| (n.chan, n.cc, n.active_known != 0 && n.active == 0);
                let a = one(&self.neighbors[ix[j]]);
                let b = if j + 1 < m { one(&self.neighbors[ix[j + 1]]) } else { (0, 0, false) };
                return Some((ann_wd_tscc(reg, bo, sc, [a, b]).encode(), DT_CSBK, None));
            }
        }
        None
    }

    /// How the site names neighbor i's TSCC channel.
    pub(super) fn nb_chan(&self, i: usize) -> NbChan {
        let n = &self.neighbors[i];
        if n.tx_hz == 0 || n.rx_hz == 0 || n.chan == 0 || n.chan > 4094 {
            return NbChan::Logical;
        }
        let same = |tx: u32, rx: u32| if tx == n.tx_hz && rx == n.rx_hz { NbChan::Logical } else { NbChan::Clash };
        let ours = &self.cfg.carriers[..usize::from(self.cfg.ncarriers).min(CARRIERS)];
        if let Some(c) = ours.iter().find(|c| c.chan == n.chan) {
            return same(c.tx_hz, c.rx_hz);
        }
        match self.neighbors[..i].iter().find(|m| m.chan == n.chan && m.tx_hz != 0 && m.rx_hz != 0) {
            Some(m) => same(m.tx_hz, m.rx_hz),
            None => NbChan::Announced,
        }
    }

    /// Chan_Freq's rotation: the site's carriers, then the neighbors' TSCC channels it announces.
    pub(super) fn chan_freq_count(&self) -> usize {
        let nc = usize::from(self.cfg.ncarriers).min(CARRIERS);
        nc + (0..self.nneighbors).filter(|&i| self.nb_chan(i) == NbChan::Announced).count()
    }

    /// Entry j of the rotation: a logical channel and its frequencies as the site gives them (tx_hz outbound).
    pub(super) fn chan_freq_at(&self, j: usize) -> (u16, u32, u32) {
        let nc = usize::from(self.cfg.ncarriers).min(CARRIERS);
        if j < nc {
            let c = &self.cfg.carriers[j];
            return (c.chan, c.tx_hz, c.rx_hz);
        }
        let i = (0..self.nneighbors).filter(|&i| self.nb_chan(i) == NbChan::Announced).nth(j - nc).unwrap_or(0);
        let n = &self.neighbors[i];
        (n.chan, n.tx_hz, n.rx_hz)
    }

    /// Logs each neighbor whose channel clashes, unless it was in the list before (old) as it is.
    pub(super) fn log_clashes(&mut self, old: &[Neighbor]) {
        for i in 0..self.nneighbors {
            let n = self.neighbors[i];
            if self.nb_chan(i) == NbChan::Clash && !old.contains(&n) {
                // the text holds 63 characters
                self.log(format_args!("neighbor {:04x}: chan {} taken here: only Vote_Now names it", n.syscode, n.chan));
            }
        }
    }

    /// The TSCC's block in the VOTE_BLK TDMA frames after a Vote Now Advice: a C_ALOHA that lets no MS in (ADRNULL,
    /// Mask 24), so a voting MS misses nothing addressed to it (6.7.1.3 allows that and C_WACKD only).
    /// The slot the Vote_Now block ends (k), the current one or earlier when none is on.
    pub(super) fn bc_vote_blk_k(&self) -> i64 {
        self.bc.vote_blk_k
    }

    pub(super) fn vote_blocked(&mut self) -> Option<[u8; 10]> {
        if self.k >= self.bc.vote_blk_k {
            return None;
        }
        let mut a = Aloha::decode(&self.aloha())?;
        a.mask = 24;
        a.addr = ADRNULL;
        Some(a.encode())
    }

    /// The registration's C_ACKD, with PowerSave_Offset in Response_Info (6.4.7.2.1, table 6.13): granted when the
    /// MS asks for 1:2^rq with rq up to services.power_save; 0 (registered, power save not available) otherwise.
    /// The offset spreads the MSs over the frames by subscribed talkgroup (one frame for a talkgroup's members).
    /// Only Reg_Accepted carries it (table 7.41): a talkgroup refused (Reg_Subscription/Attachment) gets
    /// Response_Info 000 0000 (6.4.4.1.13.1) and no power save (the MS may not ask for both: PS_RQ 000b there).
    pub(super) fn reg_ack(&mut self, i: usize, r: &Rand, reason: u8) {
        self.reg_ack_from(i, r, reason, REGI);
    }

    /// reg_ack from source: REGI, or IPI ending an IP connection advice (6.4.11.2.3 a).
    pub(super) fn reg_ack_from(&mut self, i: usize, r: &Rand, reason: u8, source: u32) {
        let rq = (r.service_options & SO_PS_RQ) >> 1;
        let off = if reason == R_REG_ACCEPTED && rq != 0 && rq <= self.cfg.power_save {
            let key = if self.regs[i].rec.sub_tg != 0 { self.regs[i].rec.sub_tg } else { self.regs[i].rec.id };
            let n = (1u32 << rq) - 1; // offsets 1 to 2^rq - 1
            (1 + key.wrapping_mul(2_654_435_761) % n) as u8
        } else {
            0
        };
        let g = &mut self.regs[i];
        (g.rec.ps_rq, g.rec.ps_off) = if off != 0 { (rq, off) } else { (0, 0) };
        g.awake_ms = self.now + self.cfg.awake_ms as i64;
        let a = Ack { op: OP_ACKD, response_info: off, reason, target: r.source, source };
        self.push(DT_CSBK, a.encode(), false, None);
    }

    /// The short LC on air runs up to n slots behind the site's own (a modem whose CACH cycle isn't known): a sleeping
    /// MS counts its frames from it, so what waits for a wake frame goes n slots later, inside the MS's frame too.
    pub fn set_slc_late(&mut self, n: i64) {
        self.bc.slc_late = n.clamp(0, PS_SEND_K / 2);
    }

    /// The slot power save frames are told from.
    fn ps_k(&self) -> i64 {
        self.k - self.bc.slc_late
    }

    /// Whether a C_AHOY to ms may go now: it isn't in power save, or it's awake (heard from or signalled within
    /// services.power_save_awake_s), or this is early in its wake frame. Marks it awake when it may.
    pub(super) fn ps_awake(&mut self, ms: u32) -> bool {
        let Some(i) = self.reg_index(ms) else { return true };
        let (now, k) = (self.now, self.ps_k());
        let g = &mut self.regs[i];
        if g.rec.ps_rq == 0 {
            return true;
        }
        let awake = now < g.awake_ms
            || now - g.rec.at_ms < self.cfg.awake_ms as i64
            || (ps_wake(k, g.rec.ps_rq, g.rec.ps_off) && k.rem_euclid(PS_FRAME_K) < PS_SEND_K);
        if awake {
            g.awake_ms = g.awake_ms.max(now + self.cfg.awake_ms as i64);
        }
        awake
    }

    /// The PowerSave_RQ and PowerSave_Offset the site holds for ms.
    pub fn power_save_of(&self, ms: u32) -> (u8, u8) {
        self.reg_index(ms).map_or((0, 0), |i| (self.regs[i].rec.ps_rq, self.regs[i].rec.ps_off))
    }

    /// Whether record i's MS is a member of tg (its subscription or one of its talkgroups; everyone for an all
    /// call) and asleep: in power save, and neither heard from nor signalled within T_Awake.
    fn ps_sleeper(&self, i: usize, tg: u32) -> bool {
        let g = &self.regs[i];
        g.used
            && g.rec.ps_rq != 0
            && self.now >= g.awake_ms
            && self.now - g.rec.at_ms >= self.cfg.awake_ms as i64
            && (is_allcall(tg) || g.rec.sub_tg == tg || g.rec.tgs().contains(&tg))
    }

    /// A group call to tg: 6.4.7.1, a "transaction to a sleeping MS (or group of MSs) shall be queued on the TSCC
    /// until the designated power save frame has been reached". The slots to wait for a frame that every sleeping
    /// member is awake in, early enough in it for the grant: Some(0) when none sleeps (or it's that frame now); None
    /// when no such frame comes within services.power_save_group_hold_s (members with different wake frames).
    pub(super) fn ps_group_wait(&self, tg: u32) -> Option<i64> {
        let mut frames = [(0u8, 0u8); 16]; // the sleepers' distinct (PowerSave_RQ, PowerSave_Offset)
        let mut n = 0;
        for i in 0..REGS {
            if self.ps_sleeper(i, tg) {
                let f = (self.regs[i].rec.ps_rq, self.regs[i].rec.ps_off);
                if !frames[..n].contains(&f) {
                    if n == frames.len() {
                        return None;
                    }
                    frames[n] = f;
                    n += 1;
                }
            }
        }
        if n == 0 {
            return Some(0);
        }
        // the grant in the first half of the frame's signalling slots: the response queue may hold it a few slots
        let early = |k: i64| k.rem_euclid(PS_FRAME_K) < PS_SEND_K / 2;
        (0..=self.cfg.ps_hold_ms as i64 / 30)
            .find(|&d| early(self.ps_k() + d) && frames[..n].iter().all(|&(rq, off)| ps_wake(self.ps_k() + d, rq, off)))
    }

    /// Once a power save frame, early in it: a group call whose talkgroup has a member asleep that wakes in this
    /// frame sends its grant repeat now (Late_Entry), so a call it missed the start of reaches it in its wake frame
    /// whatever timers.grant_every_s is (a network call, or one that couldn't wait for it).
    pub(super) fn ps_regrant(&mut self) {
        let k = self.ps_k();
        let frame = k.div_euclid(PS_FRAME_K);
        if frame == self.bc.ps_grant_frame || k.rem_euclid(PS_FRAME_K) >= PS_SEND_K / 2 {
            return;
        }
        self.bc.ps_grant_frame = frame;
        if self.cfg.power_save == 0 {
            return;
        }
        for ch in 0..CHANNELS {
            let c = self.chans[ch];
            if !Self::live(&c) || matches!(c.kind, KIND_PRIVATE | KIND_DUPLEX) || c.flags & F_GROUP == 0 {
                continue;
            }
            let waking = (0..REGS).any(|i| {
                self.ps_sleeper(i, c.dst) && ps_wake(k, self.regs[i].rec.ps_rq, self.regs[i].rec.ps_off)
            });
            if waking {
                self.chans[ch].grant_next_ms = self.now;
            }
        }
    }

    /// The longest wait for an MS's wake frame, in ms (added to a call's set-up time limit while it sleeps).
    pub(super) fn ps_wait_ms(&self, ms: u32) -> i64 {
        let (rq, _) = self.power_save_of(ms);
        if rq == 0 {
            0
        } else {
            (1i64 << rq) * PS_FRAME_K * 30
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn call_timer_tokens() {
        // table A.2 / A.4 end points
        assert_eq!(emerg_secs(510), 2315 * 60);
        assert_eq!(emerg_secs(40), 9 * 60);
        assert_eq!(msms_secs(4094), 3976 * 60);
        assert_eq!(msms_secs(107), 295);
        assert_eq!(msms_secs(138), 20 * 60);
        // the largest that doesn't pass: 180 s is 60 + 5 x 24 (84); 1800 s, 21 min + 9 x 1 min (148)
        assert_eq!(token(180_000, 4094, msms_secs), 84);
        assert_eq!(token(1_800_000, 4094, msms_secs), 148);
        assert_eq!(token(300_000, 510, emerg_secs), 32); // 3.5 min + 3 x 30 s
        assert_eq!(token(0, 4094, msms_secs), 4095);
        assert_eq!(token(500, 4094, msms_secs), 1);
        assert_eq!((packet_secs(6), packet_secs(10), packet_secs(12), packet_secs(20)), (10, 30, 60, 300));
        assert_eq!((packet_secs(21), packet_secs(25), packet_secs(26), packet_secs(30)), (360, 600, 900, 2100));
        let t = CallTimers { emergency_ms: 300_000, packet_ms: 300_000, call_ms: 180_000, line_ms: 600_000 };
        let b = Bcast::decode(&call_timers(true, 2, 0x1234, &t).encode()).unwrap();
        assert_eq!(b.ann, BC_CALL_TIMERS);
        assert_eq!(call_timers_of(&b), [Some(300), Some(300), Some(180), Some(600)]);
        assert_eq!((b.parms1 & 31, b.parms2 & 0xFFF), (20, 118), "packet 300 s (A.3), line 10 min (A.5)");
        let inf = CallTimers::default();
        let b = Bcast::decode(&call_timers(true, 2, 0x1234, &inf).encode()).unwrap();
        assert_eq!(call_timers_of(&b), [Some(u32::MAX); 4], "0 ms: infinity in each");
    }

    #[test]
    fn mass_reg_fields() {
        let b = Bcast::decode(&mass_reg(false, 0, 1, 9, 24, 3_100_123).encode()).unwrap();
        assert_eq!((b.ann, mass_reg_of(&b)), (BC_MASS_REG, (9, 24, 3_100_123)));
        assert_eq!(b.parms1 >> 9, 0, "5 reserved bits");
        assert!(mass_reg_applies(24, 3_100_123, 3_100_123));
        assert!(!mass_reg_applies(24, 3_100_123, 3_100_124));
        assert!(mass_reg_applies(0, ADRNULL, 3_100_124));
        assert!(mass_reg_applies(1, 0, 3_100_124) && !mass_reg_applies(1, 0, 3_100_123));
        assert_eq!(reg_window_of(0.0), 0);
        assert_eq!(reg_window_of(0.4), 1);
        assert_eq!(reg_window_of(30.0), 7);
        assert_eq!(reg_window_of(31.0), 8);
        assert_eq!(reg_window_of(1e9), 15);
        assert_eq!(reg_window_ms(9), 300_000);
    }

    #[test]
    fn vote_now_and_ann_wd_fields() {
        let n = Neighbor { syscode: 0x2A5D, chan: 77, active_known: 1, active: 1, prio_adjacent: 5, cc: 9, tx_hz: 0, rx_hz: 0 };
        let b = Bcast::decode(&vote_now(true, 1, 0x1111, &n, 2, false).encode()).unwrap();
        assert_eq!((b.ann, b.parms1, b.lb), (BC_VOTE_NOW, 0x2A5D >> 2, true));
        assert_eq!(b.parms2, 1 << 23 | 1 << 22 | 2 << 19 | 5 << 16 | 77, "confirmed 2 (ours), adjacent 5 (its)");
        let b = Bcast::decode(&ann_wd_tscc(true, 1, 0x1111, [(77, 3, false), (0, 0, false)]).encode()).unwrap();
        assert_eq!((b.ann, b.parms1, b.parms2), (BC_ANN_WD_TSCC, 3 << 6, 77 << 12));
        let b = Bcast::decode(&ann_wd_tscc(true, 1, 0x1111, [(77, 3, true), (78, 3, false)]).encode()).unwrap();
        assert_eq!((b.parms1, b.parms2), (3 << 2 | 1 << 1, 77 << 12 | 78), "a withdrawal has color code 0");
        assert_eq!(b.parms1 >> 10, 0, "4 reserved bits");
    }

    /// 7.2.19.3 c and table 7.72: CH_VOTE 4095 in an MBC header, then VN_AP: LB 1, C_BCAST's opcode, 4 reserved
    /// bits, the color code, Cdeftype 0, 2 reserved bits, CdefParms (CHAN, TXMHz, TXKHz, RXMHz, RXKHz; table 7.103).
    #[test]
    fn vote_now_absolute_fields() {
        let n = Neighbor {
            syscode: 0x2A5D,
            chan: 3,
            active_known: 0,
            active: 1,
            prio_adjacent: 3,
            cc: 9,
            tx_hz: 461_287_500,
            rx_hz: 461_137_500,
        };
        let h = vote_now(false, 1, 0x1111, &n, 0, true);
        let b = Bcast::decode(&h.encode()).unwrap();
        assert!(!b.lb, "an MBC header");
        assert_eq!(b.parms2, 3 << 16 | 0xFFF, "no Active_Connection information; confirmed 0, adjacent 3; 4095");
        let c = vn_ap(&n);
        assert_eq!(c[0], 0x80 | OP_BCAST, "LB 1, PF 0, the header's CSBKO");
        assert_eq!(c[1], 9, "4 reserved bits, then the color code");
        let bit = |i: usize| u32::from(c[i / 8] >> (7 - i % 8) & 1);
        let field = |at: usize, len: usize| (at..at + len).fold(0, |v, i| v << 1 | bit(i));
        assert_eq!((field(16, 4), field(20, 2)), (0, 0), "Cdeftype 0000b, reserved");
        assert_eq!(field(22, 12), 3, "CHAN");
        // the MS's view: it transmits on the neighbor's inbound
        assert_eq!((field(34, 10), field(44, 13) * 125), (461, 137_500), "TXMHz, TXKHz");
        assert_eq!((field(57, 10), field(67, 13) * 125), (461, 287_500), "RXMHz, RXKHz");
        let (cc, ap) = vn_ap_of(&c).unwrap();
        assert_eq!((cc, ap), (9, BcAp { chan: 3, tx_hz: 461_137_500, rx_hz: 461_287_500 }));
    }

    #[test]
    fn power_save_frames() {
        // table 6.14: PowerSave_RQ 2 (1:4), offset 2: PS_Counter 66 and 70 wake, 65, 67, 68, 69 sleep
        let k = |ps: i64| ps * 16;
        for (ps, wake) in [(65, false), (66, true), (67, false), (68, false), (69, false), (70, true)] {
            assert_eq!(ps_wake(k(ps), 2, 2), wake, "PS_Counter {ps}");
            assert_eq!(ps_counter(k(ps) + 15), ps as u8);
        }
        // it counts the Common_Slot_Counter's high bits: 512 counts of 4 slots roll over
        assert_eq!(ps_counter(512 * 4), 0);
    }
}

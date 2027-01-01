// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A Tier III carrier on a stock duplex MMDVM modem (docs/spec/fw/tier3-hat.md; C header rdof/t3hat.h).
//!
//! The modem keeps its own slot clock, sends its own CACH and plays the host's bursts from a queue per timeslot,
//! filling a slot whose queue is empty with its own idle burst. Once keyed it stays keyed on that fill as long as the
//! host polls GET_STATUS (its watchdog drops it to IDLE after about 1 s without one). The host can't name the slot a
//! burst goes in: it can only choose when to write it. This places the writes: the receiver (an SDR beside the
//! modem) hears the carrier, its bursts give the modem's slot grid on the receiver's sample clock, and each burst is
//! written a lead before its slot's air time, after the modem has taken the burst before it on that timeslot and
//! before it takes this one (about 110 ms ahead of the air). Written late in that window, its queue is empty when the
//! modem builds the CACH before the other timeslot's slot, so the AT there says idle; written early in it, the queue
//! holds it then and the AT says busy. Each burst heard is matched to the one written for it, which checks where it
//! went; a timeslot that runs behind (its queue holds one too many) is flushed with DMR_ABORT before its next write.
//!
//! With no receiver (`set_alone`), the grid comes from the modem's own status instead (t3fetch.rs): its queues' free
//! space says when it takes each burst, so on which slot it airs; and what the modem hears is placed by its report's
//! time and timeslot tag.
//!
//! `Sim` is the modem as expected (tier3-hat.md section 4), for the host tests.
//!
//! No I/O, no allocation; the platform serializes the calls.

use crate::t3fetch::{Fetch, Watch, TOL_S};
use core::ffi::c_int;

pub const BURST: usize = 33;
const PEND: usize = 16; // bursts written and not yet heard, per timeslot
const FIT: usize = 128; // the bursts heard that the grid's line is fitted to
const EVQ: usize = 512;
const GONE: usize = 16; // no receiver: bursts taken, kept for a check
const INB: usize = 16; // inbound bursts placed, for the modem's own reports to match
const SLOT48: f64 = 1440.0; // a 30 ms slot at 48 kS/s
const RESTART_GAP48: i64 = 96000; // 2 s with nothing heard: start the grid over (the modem's status says first)
const OUTLIER48: f64 = 96.0; // 2 ms off the line
const MATCH_BITS: u32 = 24; // a heard burst is a written one with at most this many bits different
const INBOUND_OFF48: f64 = 60.0; // an inbound burst starts 1.25 ms before its outbound slot's burst
const INBOUND_END_S: f64 = 0.02625; // and ends 26.25 ms after that burst starts
const FETCH_S: f64 = 0.110; // the modem takes a burst this long before it airs (the bench, tier3-hat.md H8: 114 ms host)
pub const SLOT_S: f64 = 0.03;
const KEEP_S: f64 = 0.5; // unplaced and not keyed: a write to key it at most this often
const POLL_S: f64 = 0.25; // GET_STATUS this often with a receiver: the modem's watchdog drops it to IDLE at about 1 s
const SETTLE_S: f64 = 0.3; // no receiver: a key-up's first slots don't hold their phase (tier3-hat.md H12)
const SILENT_S: f64 = 1.5; // no status reply for this long: the modem unkeyed itself, or is gone
const RX_EARLY_S: f64 = 0.01; // no receiver: the modem's report of an inbound burst comes from this long before its end
const RX_ON_S: f64 = 0.02; // to this long after it (its latency, the serial line, the host); later, the tag is in doubt
const WRITE_S: f64 = 0.0032; // a DMR_DATA's time on the serial line at 115200 baud

// a burst airs at least this long after its write (the modem takes it about 110 ms ahead): what was written later is
// no match for it, though alike (the host's idle burst and the modem's own fill are the same)
const MIN_AIR_S: f64 = 0.08;
const REALIGN_S: f64 = 2.0; // a timeslot airing early: one slot left unwritten at most this often
const SLCQ: usize = 8; // the short LCs written per cycle, for the cycles heard to be checked against
// no receiver: a modem's status may free a burst's place in its queue well after the fetch, a different time on each
// timeslot (tier3-hat.md H16). That lag is learned per timeslot in steps of LEARN_S, from bursts that keep reading a
// slot pair off, or a queue that keeps reading too deep, and taken off the fetch bounds read from the status
const LEARN_S: f64 = 0.03;
const TS_LAG_MIN_S: f64 = -0.06;
const TS_LAG_MAX_S: f64 = 0.18;
const DEEP_N: u32 = 3; // flushes for a queue too deep within DEEP_S that lengthen the lag
const DEEP_S: f64 = 3.0;
/// No receiver: every this many TS1 slots, one that carries only an Aloha or idle while the controller wants its
/// inbound AT idle is left unwritten (tier3-hat.md 3.7).
const AT_GAP_EVERY: i64 = 2;

// events (rdof_t3hat_event)
pub const EV_WRITE: c_int = 1; // k, ts; v: written at, lead, air time
pub const EV_AIR: c_int = 2; // k, m, ts; v: e (slots late), air time less written at, lead, AT of the CACH before it
pub const EV_FILL: c_int = 3; // m, ts: the modem's own burst (none of ours matched); v: AT before it
pub const EV_LOST: c_int = 4; // k, ts: written, never heard
pub const EV_GRID: c_int = 5; // m: the grid (re)started; v: position, slot length (48 kS/s samples), its host time (NaN: not known)
pub const EV_PLACE: c_int = 6; // k, m: trunk slot k is modem slot m from now; v: d, the short LC's cycle start (k % 4)
pub const EV_SKIP: c_int = 7; // k, ts: not written; v[0]: why (0 too late for it, 1 its timeslot airs early)
pub const EV_REKEY: c_int = 8; // the modem unkeyed under the site (its status): placed again on its next key-up
pub const EV_ABORT: c_int = 9; // k, ts: DMR_ABORT before slot k's write; v[0]: why (0 heard late, 1 status, 2 NAK, 3 placed,
                               // 4 asked), v[1]: the bursts written that it drops (the timeslot's lag)

/// rdof_t3hat_stats_t
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Stats {
    pub written: u32,
    pub matched: u32,
    pub on_time: u32,
    pub late: u32,
    pub early: u32,
    pub lost: u32,
    pub fills: u32,
    pub skipped: u32,
    pub grids: u32,
    pub placed: bool,
    pub d: i64,
    pub ppm: f64, // the modem's slot clock against the receiver's sample clock (+: slots shorter), 0 unknown
    pub delay_min: f64, // air time less write time of the bursts on time, s
    pub delay_max: f64,
    pub delay_sum: f64,
    // GET_STATUS
    pub polls: u32,          // replies
    pub idle: u32,           // replies with the modem in IDLE (its watchdog fired)
    pub unkeyed: u32,        // replies with the transmitter off while placed (each a re-key: placed again)
    pub overflows: u32,      // replies with an overflow flag (RX or TX bit buffer)
    pub depth_max: [u32; 2], // the most bursts a timeslot's queue held (from its free space), since window()
    pub aborts: u32,         // DMR_ABORT sent
    pub naks: u32,           // writes NAKed (a queue full)
    // the modem's own inbound reports against the receiver's (tier3-hat.md 3.5)
    pub rx_n: u32,
    pub rx_same: u32,      // matched an inbound burst placed by the receiver, tagged with its timeslot
    pub rx_other: u32,     // matched, tagged with the other timeslot
    pub rx_unmatched: u32, // the receiver placed none like it
    pub rx_delay_min: f64, // report time less the inbound burst's end (host s), matched ones
    pub rx_delay_max: f64,
    // since the last window(), per timeslot: the report's detail
    pub e_n: [[u32; 5]; 2], // bursts matched, by where they aired: -4, -2, 0, +2, +4 slots (beyond: the ends)
    pub fills_ts: [u32; 2], // the modem's own bursts
    pub ambiguous: u32,     // matched among alike bursts written (the oldest taken)
    pub at_n: [[u32; 2]; 2], // the AT heard 0 / 1 in the CACH before each slot heard
    pub depth_n: [[u32; 4]; 2], // the status's queue depth 0, 1, 2, 3 or more
    pub space_min: [c_int; 2], // the status's free space as read
    pub space_max: [c_int; 2],
    pub ts_delay_min: [f64; 2], // write to air of the bursts on their slot
    pub ts_delay_max: [f64; 2],
    pub slc_on: u32,    // short LC cycles heard as written for them
    pub slc_late: u32,  // as written for the cycle before
    pub slc_null: u32,  // Null
    pub slc_other: u32, // anything else
    // no receiver: the grid from the modem's status
    pub alone: bool,
    pub clock_w: f64, // how far apart the bounds on its slot clock are, s
    // no receiver used, one there all the same: bursts heard and matched, those over half a slot from where the status
    // said, and the others' air time heard less that, s
    pub chk_n: u32,
    pub chk_off: u32,
    pub chk_min: f64,
    pub chk_max: f64,
    pub ts_lag: [f64; 2], // no receiver: each timeslot's status lag behind the fetch, as learned, s
    pub gaps: u32,        // no receiver: TS1 slots left to the modem's own idle for an idle inbound AT (gap())
}

#[derive(Clone, Copy)]
struct Pending {
    k: i64,
    t: f64,
    lead: f64,
    n: u32, // no receiver: its serial on its timeslot
    burst: [u8; BURST],
}

const NO_PENDING: Pending = Pending { k: 0, t: 0.0, lead: 0.0, n: 0, burst: [0; BURST] };

#[derive(Clone, Copy, Default)]
struct Ev {
    kind: c_int,
    ts: c_int,
    k: i64,
    m: i64,
    v: [f64; 4],
}

fn floor(x: f64) -> f64 {
    let i = x as i64 as f64;
    if i > x {
        i - 1.0
    } else {
        i
    }
}
pub fn round(x: f64) -> i64 {
    floor(x + 0.5) as i64
}
fn ceil(x: f64) -> i64 {
    -(floor(-x) as i64)
}
pub fn absf(x: f64) -> f64 {
    if x < 0.0 {
        -x
    } else {
        x
    }
}
pub fn maxf(a: f64, b: f64) -> f64 {
    if a > b {
        a
    } else {
        b
    }
}

pub fn minf(a: f64, b: f64) -> f64 {
    if a < b {
        a
    } else {
        b
    }
}

pub fn bit_distance(a: &[u8; BURST], b: &[u8; BURST]) -> u32 {
    a.iter().zip(b.iter()).map(|(x, y)| (x ^ y).count_ones()).sum()
}

pub struct Hat {
    alone: bool,    // no receiver: the grid from f
    f: Fetch,
    gone: [Pending; GONE], // no receiver: the bursts taken last, t their air time (check)
    gone_i: usize,
    last_poll: f64,
    lead: [f64; 2], // by the AT wanted in the CACH before the other timeslot's next slot: 0 idle, 1 busy
    min_lead: f64,  // a burst due with less than this left is skipped
    // the receiver's clock: host time = off + position / 48000 (the earliest arrival, over 2 s windows)
    off: f64,
    off_ok: bool,
    win_min: f64,
    win_t: f64,
    // the modem's slot grid: modem slot m's burst starts at position a_p + (m - a_m) * per
    grid: bool,
    fit_m: [i64; FIT],
    fit_p: [i64; FIT],
    nfit: usize,
    fit_i: usize,
    a_m: i64,
    a_p: f64,
    per: f64,
    last_m: i64,
    last_pos: i64,
    bad: u32,
    first_m: i64,
    first_p: i64,
    long: [f64; 5], // the slope over the whole grid: n, sum x, sum y, sum xx, sum xy (from the first burst)
    lc_phase: i64,  // m % 4 of the slots whose CACH carries LCSS 1 (the modem's own count), -1 unknown
    // the trunk's slots: trunk k is modem slot k - d
    placed: bool,
    d: i64,
    next_k: i64,
    pend: [[Pending; PEND]; 2],
    np: [usize; 2],
    slip: [i64; 2],
    slip_n: [u32; 2],
    // a timeslot airing a slot pair early: its next slot not written, so the modem fills it (at most once a REALIGN_S)
    skip_ts: [bool; 2],
    last_reply: f64, // the last status reply
    skip_t: [f64; 2],
    ts_lag: [f64; 2],    // no receiver: each timeslot's status lag behind the fetch (learned)
    ts_adj_k: [i64; 2],  // the last slot written before it last ran off its slot or changed: only later ones change it
    deep_n: [u32; 2],    // its queue too deep for the leads, flushed, since deep_t
    deep_t: [f64; 2],
    abort: [c_int; 2], // a DMR_ABORT due before the timeslot's next write: 0 none, else 1 + why
    // the modem's status
    keyed: i8, // the transmitter, as the last GET_STATUS said: -1 not known
    last_key: f64,
    catchup: bool, // DMR_ABORT when a timeslot runs behind (off while measuring the edges)
    slc_k: [i64; SLCQ],
    slc_v: [[u8; 9]; SLCQ],
    slc_i: usize,
    lc_k: i64, // no receiver: the cycle (k % 4 == 0) whose short LC was written last, -1 none
    gap_k: i64, // no receiver: the last slot left unwritten for the AT (asked again until its air time), -1 none
    // inbound bursts placed by the receiver: trunk slot, burst
    inb_k: [i64; INB],
    inb_b: [[u8; BURST]; INB],
    inb_i: usize,
    ev: [Ev; EVQ],
    ev_h: usize,
    ev_n: usize,
    st: Stats,
}

impl Hat {
    pub fn new(lead_idle: f64, lead_busy: f64) -> Hat {
        let mut h = Hat {
            alone: false,
            f: Fetch::new(),
            gone: [NO_PENDING; GONE],
            gone_i: 0,
            last_poll: f64::NEG_INFINITY,
            lead: [lead_idle, lead_busy],
            min_lead: lead_idle - 0.01,
            off: 0.0,
            off_ok: false,
            win_min: f64::INFINITY,
            win_t: 0.0,
            grid: false,
            fit_m: [0; FIT],
            fit_p: [0; FIT],
            nfit: 0,
            fit_i: 0,
            a_m: 0,
            a_p: 0.0,
            per: SLOT48,
            last_m: 0,
            last_pos: 0,
            bad: 0,
            first_m: 0,
            first_p: 0,
            long: [0.0; 5],
            lc_phase: -1,
            placed: false,
            d: 0,
            next_k: 0,
            pend: [[NO_PENDING; PEND]; 2],
            np: [0; 2],
            slip: [0; 2],
            slip_n: [0; 2],
            skip_ts: [false; 2],
            last_reply: f64::NEG_INFINITY,
            skip_t: [f64::NEG_INFINITY; 2],
            ts_lag: [0.0; 2],
            ts_adj_k: [i64::MAX; 2], // none until a flush or skip: a backlog of the host's own clears with one
            deep_n: [0; 2],
            deep_t: [0.0; 2],
            abort: [0; 2],
            keyed: -1,
            last_key: f64::NEG_INFINITY,
            catchup: true,
            slc_k: [-1; SLCQ],
            slc_v: [[0; 9]; SLCQ],
            slc_i: 0,
            lc_k: -1,
            gap_k: -1,
            inb_k: [-1; INB],
            inb_b: [[0; BURST]; INB],
            inb_i: 0,
            ev: [Ev::default(); EVQ],
            ev_h: 0,
            ev_n: 0,
            st: Stats {
                delay_min: f64::INFINITY,
                rx_delay_min: f64::INFINITY,
                rx_delay_max: f64::NEG_INFINITY,
                chk_min: f64::INFINITY,
                chk_max: f64::NEG_INFINITY,
                ..Stats::default()
            },
        };
        h.window();
        h
    }

    /// No receiver beside the modem: its slot grid from its GET_STATUS, the inbound from its own reports.
    pub fn set_alone(&mut self) {
        self.alone = true;
        self.st.alone = true;
    }

    /// Start the report's detail over (Stats from e_n on, and depth_max).
    pub fn window(&mut self) {
        let s = &mut self.st;
        s.e_n = [[0; 5]; 2];
        s.fills_ts = [0; 2];
        s.ambiguous = 0;
        s.at_n = [[0; 2]; 2];
        s.depth_n = [[0; 4]; 2];
        s.depth_max = [0; 2];
        s.space_min = [c_int::MAX; 2];
        s.space_max = [c_int::MIN; 2];
        s.ts_delay_min = [f64::INFINITY; 2];
        s.ts_delay_max = [f64::NEG_INFINITY; 2];
        s.slc_on = 0;
        s.slc_late = 0;
        s.slc_null = 0;
        s.slc_other = 0;
    }

    /// DMR_ABORT when a timeslot runs behind (on by default; off to measure where bursts air at a fixed lead).
    pub fn set_catchup(&mut self, on: bool) {
        self.catchup = on;
        if !on {
            for a in self.abort.iter_mut() {
                if *a <= 3 {
                    *a = 0;
                }
            }
        }
    }

    /// Both queues flushed (DMR_ABORT) before each timeslot's next write, catch-up on or not: a lead sweep's step
    /// starts from empty queues.
    pub fn flush(&mut self) {
        self.abort = [5; 2];
    }

    /// The short LC written for the modem's cycle whose LCSS 1 CACH comes before trunk slot k; with no receiver, for
    /// the 4 slots k is in.
    pub fn slc_wrote(&mut self, k: i64, s9: &[u8; 9]) {
        let k = if alone!(self) { k - k.rem_euclid(4) } else { k };
        if alone!(self) {
            self.lc_k = k;
        }
        if let Some(i) = (0..SLCQ).find(|&i| self.slc_k[i] == k) {
            self.slc_v[i] = *s9;
            return;
        }
        self.slc_k[self.slc_i] = k;
        self.slc_v[self.slc_i] = *s9;
        self.slc_i = (self.slc_i + 1) % SLCQ;
    }

    /// A whole short LC cycle heard, its LCSS 1 CACH before modem slot m (null: the Null short LC): against what
    /// was written for it.
    pub fn slc_heard(&mut self, m: i64, s9: &[u8; 9], null: bool) {
        if !self.placed {
            return;
        }
        let mut k = m + self.d;
        if alone!(self) {
            k -= k.rem_euclid(4); // written for k % 4 == 0; the modem's cycle carries it from up to 3 slots later
        }
        let find = |kk: i64| (0..SLCQ).find(|&i| self.slc_k[i] == kk);
        let (now, before) = (find(k), find(k - 4));
        // alone, written at the AT-busy lead it can make a cycle that starts a slot before its own
        let early = alone!(self) && find(k + 4).is_some_and(|i| self.slc_v[i] == *s9);
        if early || now.is_some_and(|i| self.slc_v[i] == *s9) {
            self.st.slc_on += 1;
        } else if before.is_some_and(|i| self.slc_v[i] == *s9) {
            self.st.slc_late += 1;
        } else if null {
            self.st.slc_null += 1;
        } else if now.is_some() {
            self.st.slc_other += 1;
        }
    }

    pub fn set_leads(&mut self, lead_idle: f64, lead_busy: f64, min_lead: f64) {
        self.lead = [lead_idle, lead_busy];
        self.min_lead = min_lead;
    }

    pub fn lead(&self, at: c_int) -> f64 {
        self.lead[if at > 0 { 1 } else { 0 }]
    }

    fn event(&mut self, kind: c_int, ts: c_int, k: i64, m: i64, v: [f64; 4]) {
        if self.ev_n == EVQ {
            self.ev_h = (self.ev_h + 1) % EVQ; // the oldest goes
            self.ev_n -= 1;
        }
        self.ev[(self.ev_h + self.ev_n) % EVQ] = Ev { kind, ts, k, m, v };
        self.ev_n += 1;
    }

    pub fn next_event(&mut self) -> Option<(c_int, c_int, i64, i64, [f64; 4])> {
        if self.ev_n == 0 {
            return None;
        }
        let e = self.ev[self.ev_h];
        self.ev_h = (self.ev_h + 1) % EVQ;
        self.ev_n -= 1;
        Some((e.kind, e.ts, e.k, e.m, e.v))
    }

    /// The receiver's position now48 is the host's now (each turn of the loop that reads it).
    pub fn clock(&mut self, now: f64, now48: i64) {
        let v = now - now48 as f64 / 48000.0;
        if !self.off_ok {
            self.off = v;
            self.off_ok = true;
            self.win_min = v;
            self.win_t = now;
            return;
        }
        if v < self.off {
            self.off = v;
        }
        if v < self.win_min {
            self.win_min = v;
        }
        if now - self.win_t >= 2.0 {
            self.off = self.win_min;
            self.win_min = f64::INFINITY;
            self.win_t = now;
        }
    }

    pub fn host_of(&self, pos48: f64) -> f64 {
        self.off_of() + pos48 / 48000.0
    }

    /// The grid's positions' offset to the host's time: the receiver's clock, or (no receiver) the host's own.
    fn off_of(&self) -> f64 {
        if alone!(self) {
            0.0
        } else {
            self.off
        }
    }

    fn pos_of_m(&self, m: i64) -> f64 {
        self.a_p + (m - self.a_m) as f64 * self.per
    }

    /// The host time trunk slot k's burst goes on air; None before the grid is placed.
    pub fn air(&self, k: i64) -> Option<f64> {
        if !self.placed {
            return None;
        }
        Some(self.host_of(self.pos_of_m(k - self.d)))
    }

    fn lose_all(&mut self) {
        for ts in 0..2 {
            for i in 0..self.np[ts] {
                let k = self.pend[ts][i].k;
                self.st.lost += 1;
                self.event(EV_LOST, ts as c_int + 1, k, 0, [0.0; 4]);
            }
            self.np[ts] = 0;
            self.slip_n[ts] = 0;
            self.abort[ts] = 0;
            self.skip_ts[ts] = false;
        }
    }

    /// Start over (a bench job took the modem, or it unkeyed): a new grid and a new placing.
    pub fn reset(&mut self) {
        self.lose_all();
        self.grid = false;
        self.placed = false;
        self.st.placed = false;
        self.nfit = 0;
        self.lc_phase = -1;
        self.keyed = -1;
        self.last_key = f64::NEG_INFINITY;
        self.last_poll = f64::NEG_INFINITY;
        self.f.reset();
    }

    fn fit(&mut self) {
        let n = self.nfit;
        let (rm, rp) = (self.last_m, self.last_pos);
        let (mut sx, mut sy, mut sxx, mut sxy) = (0.0, 0.0, 0.0, 0.0);
        for i in 0..n {
            let x = (self.fit_m[i] - rm) as f64;
            let y = (self.fit_p[i] - rp) as f64;
            sx += x;
            sy += y;
            sxx += x * x;
            sxy += x * y;
        }
        let nf = n as f64;
        let den = nf * sxx - sx * sx;
        if n >= 8 && den > 0.0 {
            let per = (nf * sxy - sx * sy) / den;
            if absf(per / SLOT48 - 1.0) < 200e-6 {
                self.per = per;
            }
        }
        // the line through the points' mean with that slope
        let b = (sy - self.per * sx) / nf;
        self.a_m = rm;
        self.a_p = rp as f64 + b;
    }

    fn restart(&mut self, pos48: i64, slot: c_int) {
        let had = self.grid;
        self.lose_all();
        let mut m = if had { self.last_m + 1000 } else { 0 };
        if (m & 1) != i64::from(slot - 1) {
            m += 1;
        }
        self.grid = true;
        self.placed = false;
        self.st.placed = false;
        self.nfit = 0;
        self.fit_i = 0;
        self.a_m = m;
        self.a_p = pos48 as f64;
        self.last_m = m;
        self.last_pos = pos48;
        self.first_m = m;
        self.first_p = pos48;
        self.long = [0.0; 5];
        self.bad = 0;
        self.lc_phase = -1;
        self.st.grids += 1;
        let per = self.per;
        let t = if self.off_ok { self.host_of(pos48 as f64) } else { f64::NAN };
        self.event(EV_GRID, slot, 0, m, [pos48 as f64, per, t, 0.0]);
    }

    /// An outbound burst the receiver heard on the carrier: its position, timeslot (from the CACH's TC), the CACH's
    /// AT and LCSS (-1: none read), the burst. Returns its modem slot (None: not on the grid).
    pub fn heard(&mut self, pos48: i64, slot: c_int, at: c_int, lcss: c_int, burst: &[u8; BURST]) -> Option<i64> {
        if slot != 1 && slot != 2 {
            return None;
        }
        if alone!(self) {
            return self.check(pos48, slot, burst).map(|k| k - self.d);
        }
        // one key-up holds for the run: a gap in what's heard is the receiver's, and the grid carries over it
        if !self.grid || pos48 - self.last_pos > RESTART_GAP48 || pos48 < self.last_pos - RESTART_GAP48 {
            self.restart(pos48, slot);
        }
        let mut m = self.a_m + round((pos48 as f64 - self.a_p) / self.per);
        let r = pos48 as f64 - self.pos_of_m(m);
        if (m & 1) != i64::from(slot - 1) || absf(r) > OUTLIER48 {
            self.bad += 1;
            if self.bad < 3 {
                return None;
            }
            self.restart(pos48, slot); // the exception: the modem keyed again at a new phase
            m = self.a_m;
        }
        self.bad = 0;
        if m <= self.last_m && self.nfit > 0 {
            return None; // a repeat
        }
        self.fit_m[self.fit_i] = m;
        self.fit_p[self.fit_i] = pos48;
        self.fit_i = (self.fit_i + 1) % FIT;
        if self.nfit < FIT {
            self.nfit += 1;
        }
        self.last_m = m;
        self.last_pos = pos48;
        self.fit();
        let (x, y) = ((m - self.first_m) as f64, (pos48 - self.first_p) as f64);
        let l = &mut self.long;
        l[0] += 1.0;
        l[1] += x;
        l[2] += y;
        l[3] += x * x;
        l[4] += x * y;
        let den = l[0] * l[3] - l[1] * l[1];
        if x > 300.0 && den > 0.0 {
            let per = (l[0] * l[4] - l[1] * l[2]) / den;
            self.st.ppm = (SLOT48 / per - 1.0) * 1e6;
        }
        // the modem's short LC count runs on its own (never reset): where its cycle starts is heard, either timeslot
        if lcss == 1 {
            self.lc_phase = m.rem_euclid(4);
        }
        if self.placed {
            if at >= 0 {
                self.st.at_n[(slot - 1) as usize][usize::from(at > 0)] += 1;
            }
            self.match_heard(m, slot, at, burst);
        }
        Some(m)
    }

    /// The site running on the modem alone and a receiver there all the same (a bench): a burst it heard against where
    /// the modem's status said that one airs. A check of the clock, nothing placed from it. Its trunk slot, when it is
    /// on it.
    fn check(&mut self, pos48: i64, slot: c_int, burst: &[u8; BURST]) -> Option<i64> {
        if !self.off_ok || !self.placed {
            return None;
        }
        let t = self.off + pos48 as f64 / 48000.0;
        let (mut best, mut k) = (f64::INFINITY, 0);
        for a in self.gone.iter().filter(|a| (a.k & 1) + 1 == i64::from(slot)) {
            let e = t - a.t;
            if absf(e) < absf(best) && absf(e) < 0.3 && bit_distance(&a.burst, burst) <= MATCH_BITS {
                best = e;
                k = a.k;
            }
        }
        if best == f64::INFINITY {
            return None;
        }
        self.st.chk_n += 1;
        if absf(best) > SLOT_S / 2.0 {
            self.st.chk_off += 1;
            return None;
        }
        self.st.chk_min = minf(self.st.chk_min, best);
        self.st.chk_max = maxf(self.st.chk_max, best);
        Some(k)
    }

    fn match_heard(&mut self, m: i64, slot: c_int, at: c_int, burst: &[u8; BURST]) {
        let ts = (slot - 1) as usize;
        let air = self.host_of(self.pos_of_m(m));
        let n = if self.np[ts] < 6 { self.np[ts] } else { 6 };
        // the nearest written early enough, the oldest of those
        let dist = |p: &Pending| if p.t < air - MIN_AIR_S { bit_distance(&p.burst, burst) } else { u32::MAX };
        let mut hit = None;
        let mut best = MATCH_BITS + 1;
        for i in 0..n {
            let dd = dist(&self.pend[ts][i]);
            if dd < best {
                hit = Some(i);
                best = dd;
            }
        }
        // alike bursts written (a TSCC's repeats, idle bursts unmarked): the oldest, as the modem's queue plays them;
        // a run of them shifted early (a lead past the fetch before) would read as on its slot
        if let Some(i) = hit {
            if (i + 1..n).any(|j| dist(&self.pend[ts][j]) == best) {
                self.st.ambiguous += 1;
            }
        }
        let Some(i) = hit else {
            self.st.fills += 1;
            self.st.fills_ts[ts] += 1;
            self.event(EV_FILL, slot, m + self.d, m, [f64::from(at), 0.0, 0.0, 0.0]);
            return;
        };
        for j in 0..i {
            let k = self.pend[ts][j].k;
            self.st.lost += 1;
            self.event(EV_LOST, slot, k, 0, [0.0; 4]);
        }
        let p = self.pend[ts][i];
        let np = self.np[ts];
        self.pend[ts].copy_within(i + 1..np, 0);
        self.np[ts] = np - i - 1;
        self.aired_on(ts, &p, m, air, at);
    }

    /// p, a burst written, aired on modem slot m of its timeslot at air: where that is against its own slot.
    fn aired_on(&mut self, ts: usize, p: &Pending, m: i64, air: f64, at: c_int) {
        let e = m + self.d - p.k;
        let delay = air - p.t;
        self.st.matched += 1;
        self.st.e_n[ts][(e / 2 + 2).clamp(0, 4) as usize] += 1;
        if e == 0 {
            if delay < self.st.ts_delay_min[ts] {
                self.st.ts_delay_min[ts] = delay;
            }
            if delay > self.st.ts_delay_max[ts] {
                self.st.ts_delay_max[ts] = delay;
            }
            self.st.on_time += 1;
            if delay < self.st.delay_min {
                self.st.delay_min = delay;
            }
            if delay > self.st.delay_max {
                self.st.delay_max = delay;
            }
            self.st.delay_sum += delay;
            self.slip[ts] = 0;
            self.slip_n[ts] = 0;
        } else {
            if e > 0 {
                self.st.late += 1;
            } else {
                self.st.early += 1;
            }
            // no receiver: off its slot again after a flush or skip, so its status lags the fetch by more (less)
            // than taken off; from the next one written on, a step more (less)
            if alone!(self) && self.catchup && p.k > self.ts_adj_k[ts] {
                let l = self.ts_lag[ts] + LEARN_S * (e / 2) as f64;
                self.ts_lag[ts] = l.clamp(TS_LAG_MIN_S, TS_LAG_MAX_S);
                self.st.ts_lag[ts] = self.ts_lag[ts];
                self.ts_adj_k[ts] = self.next_k - 1;
            }
            if e == self.slip[ts] {
                self.slip_n[ts] += 1;
            } else {
                self.slip[ts] = e;
                self.slip_n[ts] = 1;
            }
            if e > 0 && self.slip_n[ts] >= 2 && self.ts_adj_k[ts] == i64::MAX {
                self.ts_adj_k[ts] = self.next_k - 1;
            }
            // two in a row a slot behind: the queue holds one too many; DMR_ABORT before the next write flushes it
            if e > 0 && self.slip_n[ts] >= 2 && self.abort[ts] == 0 && self.catchup {
                self.abort[ts] = 1;
                self.slip_n[ts] = 0;
                self.ts_adj_k[ts] = self.next_k - 1;
            }
            // two in a row a slot pair early (the modem takes them a pair sooner, as after some key-ups, tier3-hat.md H13): the
            // timeslot's next slot not written, the modem's one fill there puts it back
            if e < 0 && self.slip_n[ts] >= 2 && self.catchup && air - self.skip_t[ts] > REALIGN_S {
                self.skip_ts[ts] = true;
                self.skip_t[ts] = air;
                self.slip_n[ts] = 0;
                self.ts_adj_k[ts] = self.next_k - 1;
            }
        }
        self.event(EV_AIR, ts as c_int + 1, p.k, m, [e as f64, delay, p.lead, f64::from(at)]);
    }

    /// The grid from the modem's clock (t3fetch.rs).
    fn grid_of_fetch(&mut self) {
        let (m, t) = self.f.slot();
        self.a_m = m;
        self.a_p = (t + FETCH_S) * 48000.0;
        self.per = SLOT48;
        self.last_m = m;
        self.st.clock_w = self.f.width();
        if let Some(x) = self.f.ppm() {
            self.st.ppm = x;
        }
        if !self.grid && self.f.locked() {
            self.grid = true;
            self.st.grids += 1;
            self.event(EV_GRID, (m & 1) as c_int + 1, 0, m, [self.a_p, SLOT48, t + FETCH_S, 0.0]);
        }
    }

    /// A status reply with no receiver: the bursts the modem took since the last, each on the slot it was due to take
    /// then.
    fn took(&mut self, now: f64, space: [c_int; 2]) {
        let r = self.f.reply(now, space);
        if self.keyed != 1 || now < self.last_key + SETTLE_S {
            return;
        }
        // the older first: the clock goes on in order
        let order = if r[0].hi - r[0].lo > r[1].hi - r[1].lo { [0, 1] } else { [1, 0] };
        for ts in order {
            let mut x = r[ts]; // when the modem fetched them: the status's lag taken off
            x.lo -= self.ts_lag[ts];
            x.hi -= self.ts_lag[ts];
            if x.to == x.from {
                continue;
            }
            if x.to == x.from + 1 {
                if self.f.observe(ts, x.lo, x.hi, self.last_m + 1000) {
                    self.bad = 0;
                    self.grid_of_fetch();
                } else {
                    self.bad += 1;
                    if self.bad >= 3 {
                        // the modem's slots moved: a new grid, placed again
                        self.bad = 0;
                        self.lose_all();
                        self.grid = false;
                        self.placed = false;
                        self.st.placed = false;
                        self.f.unlock();
                        return;
                    }
                }
            }
            while self.placed && self.np[ts] > 0 && self.pend[ts][0].n <= x.to {
                let p = self.pend[ts][0];
                let np = self.np[ts];
                self.pend[ts].copy_within(1..np, 0);
                self.np[ts] -= 1;
                // its own slot's time inside the bounds: on it; else the slot nearest them
                let own = p.k - self.d;
                let t = self.f.at(own);
                let m = if t >= x.lo - TOL_S && t <= x.hi + TOL_S {
                    own
                } else {
                    self.f.nearest(ts, (x.lo + x.hi) / 2.0)
                };
                // the AT of the CACH before it, built 24 bits before it was taken: whether the other timeslot's next
                // burst was in by then (worked out, not heard)
                let built = self.f.at(m) - 24.0 / 9600.0;
                let at = c_int::from(self.np[1 - ts] > 0 && self.pend[1 - ts][0].t + WRITE_S < built);
                self.st.at_n[ts][at as usize] += 1;
                let air = self.f.at(m) + FETCH_S;
                self.gone[self.gone_i] = Pending { t: air, ..p };
                self.gone_i = (self.gone_i + 1) % GONE;
                self.aired_on(ts, &p, m, air, at);
            }
        }
    }

    /// The modem's own report of an inbound burst with no receiver, at now, slot its tag: the trunk slot it was under,
    /// the last one of that timeslot whose burst can have ended by now. None before the grid is placed.
    fn modem_in(&mut self, now: f64, slot: c_int) -> Option<i64> {
        self.st.rx_n += 1;
        if !self.placed || (slot != 1 && slot != 2) {
            self.st.rx_unmatched += 1;
            return None;
        }
        let k0 = self.d + self.a_m;
        let k0 = k0 + i64::from((k0 & 1) + 1 != i64::from(slot));
        let end = |k: i64| self.host_of(self.pos_of_m(k - self.d)) + INBOUND_END_S;
        let k = k0 + 2 * floor((now + RX_EARLY_S - end(k0)) / (2.0 * SLOT_S)) as i64;
        let delay = now - end(k);
        if delay < RX_ON_S {
            self.st.rx_same += 1;
        } else {
            self.st.rx_other += 1;
        }
        self.st.rx_delay_min = minf(self.st.rx_delay_min, delay);
        self.st.rx_delay_max = maxf(self.st.rx_delay_max, delay);
        Some(k)
    }

    /// The trunk slot an inbound burst at pos48 is under (aligned timing), None before the grid is placed.
    pub fn inbound_k(&self, pos48: i64) -> Option<i64> {
        if !self.placed {
            return None;
        }
        let m = self.a_m + round((pos48 as f64 + INBOUND_OFF48 - self.a_p) / self.per);
        Some(m + self.d)
    }

    /// An inbound burst placed under trunk slot k (the receiver's), for the modem's own report of it to match.
    pub fn inbound(&mut self, k: i64, burst: &[u8; BURST]) {
        self.inb_k[self.inb_i] = k;
        self.inb_b[self.inb_i] = *burst;
        self.inb_i = (self.inb_i + 1) % INB;
    }

    /// The modem's own report of an inbound burst (DMR_DATA1/2 from it, slot its tag), at now: matched to one the
    /// receiver placed, a cross-check of the timeslot and a coarse check of the phase. Returns that one's trunk slot.
    /// With no receiver, placed by its time and tag.
    pub fn modem_rx(&mut self, now: f64, slot: c_int, burst: &[u8; BURST]) -> Option<i64> {
        if alone!(self) {
            return self.modem_in(now, slot);
        }
        self.st.rx_n += 1;
        // the same burst may come again (a call's repeats): the one whose end is nearest now
        let mut hit = None;
        let mut best = f64::INFINITY;
        for i in 0..INB {
            if self.inb_k[i] < 0 || bit_distance(&self.inb_b[i], burst) > MATCH_BITS {
                continue;
            }
            let dt = self.air(self.inb_k[i]).map_or(0.0, |a| absf(now - (a + INBOUND_END_S)));
            if hit.is_none() || dt < best {
                hit = Some(i);
                best = dt;
            }
        }
        let Some(i) = hit else {
            self.st.rx_unmatched += 1;
            return None;
        };
        let k = self.inb_k[i];
        self.inb_k[i] = -1;
        if i64::from(slot) == (k & 1) + 1 {
            self.st.rx_same += 1;
        } else {
            self.st.rx_other += 1;
        }
        if let Some(a) = self.air(k) {
            let delay = now - (a + INBOUND_END_S);
            if delay < self.st.rx_delay_min {
                self.st.rx_delay_min = delay;
            }
            if delay > self.st.rx_delay_max {
                self.st.rx_delay_max = delay;
            }
        }
        Some(k)
    }

    /// A GET_STATUS reply at now: the modem's state (2 DMR, 0 IDLE, -1 not known), its flags (bit 0 the
    /// transmitter on, 2 and 3 an overflow), each timeslot's free space (bursts). A queue deeper than the leads
    /// allow is a backlog: flushed before its next write. The transmitter off while placed is a re-key: placed
    /// again on the grid its next key-up starts.
    /// A timeslot's queue read too deep, flushed. No receiver: too deep again and again, so its status still counts
    /// bursts the modem has fetched (H16), and a longer lag allows for them. Bursts on their slot in between don't
    /// clear the count: on a board whose status lags, the flushes alternate with them. A host's own backlog clears at
    /// once.
    fn too_deep(&mut self, ts: usize, now: f64) {
        if !alone!(self) {
            return;
        }
        if self.deep_n[ts] == 0 || now - self.deep_t[ts] > DEEP_S {
            self.deep_n[ts] = 0;
            self.deep_t[ts] = now;
        }
        self.deep_n[ts] += 1;
        if self.deep_n[ts] >= DEEP_N {
            self.deep_n[ts] = 0;
            self.ts_lag[ts] = (self.ts_lag[ts] + LEARN_S).min(TS_LAG_MAX_S);
            self.st.ts_lag[ts] = self.ts_lag[ts];
        }
    }

    pub fn status(&mut self, now: f64, state: c_int, flags: c_int, space: [c_int; 2]) {
        self.st.polls += 1;
        self.last_reply = now;
        if state == 0 {
            self.st.idle += 1;
        }
        if flags & 0x0C != 0 {
            self.st.overflows += 1;
        }
        // the queue holds a burst from its write to its fetch (and, with no receiver, its status the lag after): one at
        // most while every lead is under a slot pair
        let lead = maxf(self.lead[0], self.lead[1]);
        for (ts, sp) in space.iter().enumerate() {
            let allowed = ceil((lead + self.ts_lag[ts] - FETCH_S) / (2.0 * SLOT_S)).max(1);
            // empty reads 28 (its free bytes / 35); with no receiver, the most it has read
            let depth = if alone!(self) { self.f.depth(ts, *sp) } else { (28 - sp).max(0) as u32 };
            if depth > self.st.depth_max[ts] {
                self.st.depth_max[ts] = depth;
            }
            self.st.depth_n[ts][depth.min(3) as usize] += 1;
            self.st.space_min[ts] = self.st.space_min[ts].min(*sp);
            self.st.space_max[ts] = self.st.space_max[ts].max(*sp);
            if self.placed && i64::from(depth) > allowed && self.abort[ts] == 0 && self.catchup {
                self.abort[ts] = 2;
                self.too_deep(ts, now);
            }
        }
        let keyed = flags & 1 != 0;
        if self.placed && !keyed && self.keyed == 1 {
            self.st.unkeyed += 1;
            self.reset();
            self.event(EV_REKEY, 0, 0, 0, [0.0; 4]);
        }
        if alone!(self) {
            if !keyed && self.keyed == 1 {
                self.grid = false;
                self.f.unlock();
            }
            self.keyed = i8::from(keyed);
            self.took(now, space);
            return;
        }
        self.keyed = i8::from(keyed);
    }

    /// Whether to send GET_STATUS now; true counts it sent. Every 250 ms with a receiver; without, as the modem's
    /// clock needs.
    pub fn poll(&mut self, now: f64) -> bool {
        if alone!(self) {
            if self.keyed == 1 && now - self.last_reply > SILENT_S {
                // no answer: its watchdog has it off the air by now, or it is gone
                self.st.unkeyed += 1;
                self.keyed = 0;
                self.reset();
                self.grid = false;
                self.f.unlock();
                self.event(EV_REKEY, 0, 0, 0, [1.0, 0.0, 0.0, 0.0]);
            }
            return self.f.poll(now);
        }
        if now - self.last_poll < POLL_S {
            return false;
        }
        self.last_poll = now;
        true
    }

    /// The timeslot (1, 2) to write an idle burst to now, 0 none, while the grid isn't placed: TS1 to key the modem;
    /// with no receiver, then each timeslot as its queue empties, for the clock to be read from.
    pub fn feed(&mut self, now: f64) -> c_int {
        let ts = if self.keep(now) {
            0
        } else if alone!(self) && !self.placed && self.keyed == 1 && !self.f.locked() {
            match (0..2).find(|&t| self.f.queued(t) == 0) {
                Some(t) => t,
                None => return 0,
            }
        } else {
            return 0;
        };
        if alone!(self) {
            self.f.wrote(ts, now);
        }
        ts as c_int + 1
    }

    /// A write to timeslot slot NAKed (its queue full): flushed before its next write.
    pub fn nak(&mut self, slot: c_int) {
        self.st.naks += 1;
        if (slot == 1 || slot == 2) && self.placed && self.catchup {
            self.abort[(slot - 1) as usize] = 3;
        }
    }

    /// Whether to write an idle burst on TS1 now to key the modem: not placed and not keyed (as its status says),
    /// at most every 0.5 s. Placed, the slots written hold the key.
    pub fn keep(&mut self, now: f64) -> bool {
        if self.placed || self.keyed == 1 || now - self.last_key < KEEP_S {
            return false;
        }
        self.last_key = now;
        true
    }

    /// The next slot to write and its air time; None while the grid isn't known. k_min: the first trunk slot it
    /// may place on (the next after the last the controller gave). Slots too late to make are skipped here.
    pub fn next(&mut self, now: f64, k_min: i64) -> Option<(i64, f64)> {
        // wait for the short LC's cycle to place on it (a modem that sends none: 40 slots)
        let known = if alone!(self) {
            self.grid // its short LC's cycle can't be heard
        } else {
            self.grid && self.nfit >= 6 && self.off_ok && (self.lc_phase >= 0 || self.nfit >= 40)
        };
        if !known {
            return None;
        }
        if !self.placed {
            let lead = maxf(self.lead[0], self.lead[1]);
            let want48 = (now + lead + 0.01 - self.off_of()) * 48000.0;
            let mut m = self.a_m + ceil((want48 - self.a_p) / self.per);
            m += m & 1; // TS1
            let mut k0 = k_min;
            k0 += k0 & 1;
            if alone!(self) {
                k0 += k0 & 2; // the first slot written carries a short LC (lc_start)
                self.lc_k = -1;
            }
            let mut d = k0 - m;
            // the modem's short LC cycle on trunk slots k % 4 == 0 when it starts before TS1, else k % 4 == 1
            if self.lc_phase >= 0 && (self.lc_phase + d).rem_euclid(4) >= 2 {
                d += 2;
            }
            self.d = d;
            self.next_k = m + d;
            self.placed = true;
            self.st.placed = true;
            self.st.d = d;
            let c = if self.lc_phase >= 0 { (self.lc_phase + d).rem_euclid(4) as f64 } else { -1.0 };
            self.event(EV_PLACE, 1, m + d, m, [d as f64, c, 0.0, 0.0]);
            // whatever the queues hold from before (a key-up's writes, a run before this one) goes first
            self.abort = [4; 2];
        }
        loop {
            let k = self.next_k;
            let air = self.air(k)?;
            let ts = (k & 1) as usize;
            if self.skip_ts[ts] {
                self.skip_ts[ts] = false;
                self.skip(k, 1.0);
                continue;
            }
            if air - now >= self.min_lead {
                return Some((k, air));
            }
            self.skip(k, 0.0);
        }
    }

    fn skip(&mut self, k: i64, why: f64) {
        self.st.skipped += 1;
        self.event(EV_SKIP, (k & 1) as c_int + 1, k, 0, [why, 0.0, 0.0, 0.0]);
        self.next_k = k + 1;
    }

    /// Whether the CACH before trunk slot k starts the modem's short LC cycle (LCSS 1): DMR_SHORTLC for that cycle
    /// goes with slot k's write, before the modem latches it. With no receiver that isn't known: true on k % 4 == 0, so
    /// the cycle that starts on any of the 4 slots from k carries k's short LC, up to 3 slots late. That slot not
    /// written, the next one is true for it (until slc_wrote).
    pub fn lc_start(&self, k: i64) -> bool {
        if alone!(self) {
            return self.placed && k - k.rem_euclid(4) != self.lc_k;
        }
        self.placed && self.lc_phase >= 0 && (k - self.d - self.lc_phase).rem_euclid(4) == 0
    }

    /// No receiver: whether slot k goes unwritten, so the modem airs its own idle there. A board that needs its
    /// bursts queued well ahead always holds one in TS1's queue when it builds the CACH, so the inbound AT it sends
    /// reads busy; an empty queue there sends it idle (tier3-hat.md 3.7). Only a TS1 slot the controller wants the AT
    /// idle for (`at` 0) whose burst is an Aloha or idle (`filler`), not a short LC cycle's start or an abort's,
    /// every AT_GAP_EVERY TS1 slots.
    pub fn gap(&mut self, k: i64, at: c_int, aborting: bool, filler: bool) -> bool {
        if !alone!(self) || !self.placed || at != 0 || aborting || !filler || k & 1 != 0 {
            return false;
        }
        if (k >> 1).rem_euclid(AT_GAP_EVERY) != 1 % AT_GAP_EVERY || self.lc_start(k) {
            return false;
        }
        if k != self.gap_k {
            self.gap_k = k;
            self.st.gaps += 1;
        }
        true
    }

    /// Whether DMR_ABORT for slot k's timeslot goes just before its write (that timeslot ran behind): true once.
    pub fn abort(&mut self, k: i64) -> bool {
        let ts = (k & 1) as usize;
        let why = self.abort[ts];
        if why == 0 {
            return false;
        }
        self.abort[ts] = 0;
        self.st.aborts += 1;
        // a timeslot n slot pairs behind holds n bursts more than it should, the newest written: those never air, and
        // left pending, alike ones heard after (a TSCC's repeats) would match them and read late
        let n = if alone!(self) {
            self.f.abort(ts);
            self.np[ts] // all that isn't known taken
        } else if self.slip[ts] > 0 {
            ((self.slip[ts] + 1) / 2) as usize
        } else {
            0
        };
        let n = n.min(self.np[ts]);
        self.np[ts] -= n;
        self.slip[ts] = 0;
        self.slip_n[ts] = 0;
        // no receiver to hear a timeslot airing a slot pair early (H13): its next slot left unwritten after each flush,
        // so the modem's fill there puts it back
        if alone!(self) {
            self.skip_ts[ts] = true;
        }
        self.event(EV_ABORT, ts as c_int + 1, k, 0, [f64::from(why - 1), n as f64, 0.0, 0.0]);
        true
    }

    /// Slot k's burst written at now, lead before its air time.
    pub fn wrote(&mut self, k: i64, burst: &[u8; BURST], now: f64, lead: f64) {
        let ts = (k & 1) as usize;
        if self.np[ts] == PEND {
            let old = self.pend[ts][0].k;
            self.pend[ts].copy_within(1..PEND, 0);
            self.np[ts] -= 1;
            self.st.lost += 1;
            self.event(EV_LOST, ts as c_int + 1, old, 0, [0.0; 4]);
        }
        let n = if alone!(self) { self.f.wrote(ts, now) } else { 0 };
        self.pend[ts][self.np[ts]] = Pending { k, t: now, lead, n, burst: *burst };
        self.np[ts] += 1;
        self.st.written += 1;
        self.next_k = k + 1;
        let air = self.air(k).unwrap_or(0.0);
        self.event(EV_WRITE, ts as c_int + 1, k, k - self.d, [now, lead, air, 0.0]);
    }

    /// With no receiver: whether the modem's transmitter is running, as its slot clock tells (t3fetch.rs). One that
    /// isn't still takes its bursts, in some runs on a clock 200 ppm off (tier3-hat.md H15).
    pub fn watch(&mut self) -> Watch {
        if alone!(self) && self.placed {
            self.f.watch()
        } else {
            Watch::Unknown
        }
    }

    /// The host's clock (now's) read just before and just after one nothing slews: for watch.
    pub fn host_clock(&mut self, before: f64, raw: f64, after: f64) {
        if cfg!(not(feature = "t3_no_alone")) { self.f.host_clock(before, raw, after) }
    }

    pub fn stats(&self) -> Stats {
        self.st
    }
    pub fn placed(&self) -> bool {
        self.placed
    }
    pub fn d(&self) -> i64 {
        self.d
    }
}

// ── the modem, simulated ────────────────────────────────────────────────────────────────────────────────────
//
// The stock modem as expected (tier3-hat.md section 4; what isn't measured yet is marked so there). Its time is the
// host's: a frame from the host takes effect when its last byte is in (115200 baud); a slot is fetched from its
// timeslot's queue `fetch` before its air time (the TX bit buffer kept full, a few bits' jitter), and the CACH before
// it is built 24 bits before that.

const SIM_FIFO_BYTES: usize = 1000; // each timeslot's queue; a burst takes 33
const SIM_CAP_MAX: usize = SIM_FIFO_BYTES / BURST;
const SIM_AIRQ: usize = 16;
const SIM_DEAD_PPM: f64 = 200.0;
const SIM_RXQ: usize = 8;
const SIM_BYTE_S: f64 = 10.0 / 115200.0;
const SIM_BIT_S: f64 = 1.0 / 9600.0;
const SIM_CACH_LEAD: f64 = 24.0 * SIM_BIT_S; // the CACH before a slot is built this long before its burst's fetch
const SIM_BURST_S: f64 = 264.0 * SIM_BIT_S;
const SIM_TAG_S: f64 = 72.0 * SIM_BIT_S; // the inbound tag moves to the outbound timeslot 9 bytes into its burst
const SIM_RX_LATENCY: f64 = 0.001;
const SIM_WATCHDOG: f64 = 1.0;
const SIM_CW_S: f64 = 1.5; // a CW ID's air time
const SIM_HOLD: u32 = 20; // slots after a key-up by DMR_START 1: the queues not read, the AT 0
const SIM_JITTER: f64 = 0.0008; // the fetch lead's spread (the bit buffer 1016-1023 bits)
const IDLE_BURST: [u8; BURST] = [0x55; BURST]; // the sim's own fill: not a valid burst, never one of the host's

/// A slot the simulated modem sent.
#[derive(Clone, Copy)]
pub struct SimAir {
    pub m: i64,
    pub slot: c_int,
    pub t: f64,
    pub burst: [u8; BURST],
    pub host: bool, // the host's burst (false: its idle fill)
    pub at: c_int,  // the CACH before it (-1: none, the first slot of a key-up)
    pub lcss: c_int,
    pub frag: c_int, // which of the short LC's 4 rows
    pub slc: [u8; 9],
}

const NO_AIR: SimAir =
    SimAir { m: 0, slot: 0, t: 0.0, burst: [0; BURST], host: false, at: -1, lcss: -1, frag: -1, slc: [0; 9] };

#[derive(Clone, Copy)]
struct SimRx {
    t: f64, // its sync's end
    control: u8,
    burst: [u8; BURST],
}

pub struct Sim {
    ppm: f64,
    fetch: f64,
    cap: usize,
    dead: bool,       // tuned while keyed: no RF, its slot clock 200 ppm off, until tuned with the transmitter off
    configured: bool, // false once restarted, until a SET_CONFIG: it refuses modes and bursts (assumed)
    dmr: bool,     // in DMR mode (else IDLE)
    dmr_t: f64,    // when it went to DMR
    status_t: f64, // the last GET_STATUS
    keyed: bool,
    feeding: bool,  // taking slots from the queues (false: draining what it took, then unkeyed)
    key_t: f64,     // slots due to be fetched before this are fetched at it (a key-up, a resume)
    drain_end: f64, // the end of the last burst it took
    t0: f64,
    m_next: i64,
    m_base: i64,
    jit: f64, // m_next's fetch lead
    cach_built: bool,
    cur_at: c_int,
    cur_lcss: c_int,
    cur_frag: c_int,
    hold: u32,
    q: [[[u8; BURST]; SIM_CAP_MAX]; 2],
    qn: [usize; 2],
    abort: [bool; 2],
    cach_n: u64, // its short LC count: never reset
    slc: [u8; 9],
    slc_cycle: [u8; 9],
    rng: u32,
    uart_t: f64,
    out: [u8; 1024],
    nout: usize,
    air: [SimAir; SIM_AIRQ],
    air_h: usize,
    air_n: usize,
    rx: [SimRx; SIM_RXQ],
    rx_n: usize,
    rd: [u8; 256],
    nrd: usize,
    pub naks: u32,
    pub keyups: u32,
    pub unkeys: u32,
    pub drops: u32,       // the watchdog fired while keyed
    pub idles: u32,       // the watchdog fired
    pub nulls: u32,       // short LC cycles latched Null (both queues empty) while the host writes
    last_write: [f64; 2], // the host's last two writes
    slip: (i64, f64),     // from this slot of a key-up on, its slots this much later (tier3-hat.md H12)
    space_lag: [f64; 2],  // each timeslot's status counts a burst queued this long after it's fetched (H16)
    took_t: [[f64; 8]; 2], // when each timeslot's last bursts were fetched
    pub cws: u32,         // CW IDs sent
    cw_until: f64,        // transmitting a CW ID until then
    pub cw_lost: u32,     // the next SEND_CWIDs lost on the way: no reply, no CW
    pub idle_tag: c_int,  // the timeslot it tags what it hears with while unkeyed (1; unmeasured, tier3-hat.md 2.3)
}

const ACK: u8 = 0x70;
const NAK: u8 = 0x7F;

impl Sim {
    pub fn new(ppm: f64, fetch: f64, cap: usize) -> Sim {
        Sim {
            ppm,
            fetch,
            cap: if cap == 0 || cap > SIM_CAP_MAX { SIM_CAP_MAX } else { cap },
            dead: false,
            configured: true,
            dmr: false,
            dmr_t: 0.0,
            status_t: 0.0,
            keyed: false,
            feeding: false,
            key_t: 0.0,
            drain_end: 0.0,
            t0: 0.0,
            m_next: 0,
            m_base: 0,
            jit: fetch,
            cach_built: false,
            cur_at: -1,
            cur_lcss: -1,
            cur_frag: -1,
            hold: 0,
            q: [[[0; BURST]; SIM_CAP_MAX]; 2],
            qn: [0; 2],
            abort: [false; 2],
            cach_n: 0,
            slc: [0; 9],
            slc_cycle: [0; 9],
            rng: 12345,
            uart_t: f64::NEG_INFINITY,
            out: [0; 1024],
            nout: 0,
            air: [NO_AIR; SIM_AIRQ],
            air_h: 0,
            air_n: 0,
            rx: [SimRx { t: 0.0, control: 0, burst: [0; BURST] }; SIM_RXQ],
            rx_n: 0,
            rd: [0; 256],
            nrd: 0,
            naks: 0,
            keyups: 0,
            unkeys: 0,
            drops: 0,
            idles: 0,
            nulls: 0,
            last_write: [f64::NEG_INFINITY; 2],
            slip: (0, 0.0),
            space_lag: [0.0; 2],
            took_t: [[f64::NEG_INFINITY; 8]; 2],
            cws: 0,
            cw_until: f64::NEG_INFINITY,
            cw_lost: 0,
            idle_tag: 1,
        }
    }

    /// Its short LC count, so a test can start a key-up at another phase of it.
    pub fn set_lc_count(&mut self, n: u64) {
        self.cach_n = n;
    }

    /// Its slots move s later at slot m of each key-up, or once from now on (m < 0).
    /// Each timeslot's status counting a burst as queued this long after its fetch (a modem that frees its queue
    /// later than it fetches).
    pub fn set_space_lag(&mut self, lag: [f64; 2]) {
        self.space_lag = lag;
    }

    pub fn set_slip(&mut self, m: i64, s: f64) {
        if m < 0 {
            self.t0 += s;
        } else {
            self.slip = (m, s);
        }
    }

    /// Its clock ppm fast from its next slot on.
    pub fn set_ppm(&mut self, ppm: f64) {
        let t = self.slot_t(self.m_next);
        self.ppm = ppm;
        self.t0 = t - self.m_next as f64 * self.slot_len();
    }

    /// Its transmitter not running, all else as before (what SET_FREQ while keyed does).
    pub fn set_dead(&mut self, dead: bool) {
        if dead != self.dead {
            self.dead = dead;
            self.set_ppm(self.ppm + if dead { SIM_DEAD_PPM } else { -SIM_DEAD_PPM });
        }
    }

    /// As another host left it a moment ago: in DMR, keyed.
    pub fn left_keyed(&mut self, now: f64) {
        self.dmr = true;
        self.dmr_t = now;
        self.status_t = now;
        self.key(now, 0);
    }

    /// Started over (a power dip, a watchdog reset): off the air at once, its settings gone.
    pub fn restart(&mut self) {
        self.dmr = false;
        self.keyed = false;
        self.feeding = false;
        self.configured = false;
        self.qn = [0; 2];
        self.abort = [false; 2];
        self.cach_n = 0;
        self.slc = [0; 9];
        self.air_n = 0;
        self.rx_n = 0;
        self.nout = 0;
        self.nrd = 0;
    }

    fn reply(&mut self, cmd: u8, p: &[u8]) {
        let n = p.len() + 3;
        if self.nout + n > self.out.len() {
            return;
        }
        self.out[self.nout..self.nout + 3].copy_from_slice(&[0xE0, n as u8, cmd]);
        self.out[self.nout + 3..self.nout + n].copy_from_slice(p);
        self.nout += n;
    }

    fn slot_len(&self) -> f64 {
        SLOT_S / (1.0 + self.ppm * 1e-6)
    }

    fn slot_t(&self, m: i64) -> f64 {
        self.t0 + m as f64 * self.slot_len()
    }

    fn new_jitter(&mut self) {
        self.rng = self.rng.wrapping_mul(1103515245).wrapping_add(12345);
        let u = f64::from(self.rng >> 8 & 0xffff) / 65536.0;
        self.jit = self.fetch + (u - 0.5) * SIM_JITTER;
    }

    fn key(&mut self, t: f64, hold: u32) {
        self.keyed = true;
        self.feeding = true;
        self.key_t = t;
        self.t0 = t; // TS1 first, no CACH before it (the transmitter's own turn-on delay isn't modeled)
        self.m_base += 1000;
        self.m_next = 0;
        self.cach_built = false;
        self.hold = hold;
        self.keyups += 1;
        self.new_jitter();
    }

    /// Stop taking slots: what it took plays out, then it unkeys.
    fn stop(&mut self) {
        self.feeding = false;
        self.qn = [0; 2];
    }

    fn command(&mut self, cmd: u8, p: &[u8], t: f64) {
        match cmd {
            0x00 => {
                let mut v = [0u8; 24];
                v[0] = 1;
                v[1..21].copy_from_slice(b"MMDVM_HS sim duplex ");
                self.reply(0x00, &v[..21]);
            }
            0x01 => {
                self.status_t = t;
                let flags = u8::from(self.keyed || t < self.cw_until);
                let space = |n: usize| ((SIM_FIFO_BYTES - n * BURST) / 35) as u8;
                let held = |ts: usize| self.took_t[ts].iter().filter(|&&f| t - f < self.space_lag[ts]).count();
                let (s1, s2) = (space(self.qn[0] + held(0)), space(self.qn[1] + held(1)));
                let s = [0x02, if self.dmr { 2 } else { 0 }, flags, 0, s1, s2, 0, 0, 0, 0];
                self.reply(0x01, &s);
            }
            0x02 => {
                self.configured = true;
                self.reply(ACK, &[cmd]);
            }
            0x04 => {
                self.set_dead(self.keyed);
                self.reply(ACK, &[cmd]);
            }
            0x03 | 0x18 | 0x1A if !self.configured => {
                self.naks += 1;
                self.reply(NAK, &[cmd, 4]);
            }
            0x03 => {
                if p.first().copied() == Some(2) {
                    if !self.dmr {
                        self.dmr = true;
                        self.dmr_t = t;
                    }
                } else if self.dmr {
                    self.dmr = false;
                    self.stop();
                }
                self.reply(ACK, &[cmd]);
            }
            0x18 | 0x1A => {
                let ts = if cmd == 0x18 { 0 } else { 1 };
                if !self.dmr {
                    self.dmr = true; // a write in IDLE goes back to DMR
                    self.dmr_t = t;
                }
                if self.abort[ts] {
                    self.abort[ts] = false;
                    self.qn[ts] = 0;
                }
                if p.len() < 1 + BURST || self.qn[ts] >= self.cap {
                    self.naks += 1;
                    self.reply(NAK, &[cmd, 5]);
                    return;
                }
                let n = self.qn[ts];
                self.q[ts][n].copy_from_slice(&p[1..1 + BURST]);
                self.qn[ts] += 1;
                self.last_write = [self.last_write[1], t];
                if !self.keyed {
                    self.key(t, 0);
                } else if !self.feeding {
                    self.feeding = true; // still draining: it takes slots again, on the same grid
                    self.key_t = t;
                }
            }
            0x1C => {
                if p.len() >= 9 {
                    self.slc.copy_from_slice(&p[..9]);
                }
            }
            0x1D => {
                if p.first().copied().unwrap_or(0) != 0 {
                    if self.dmr && !self.keyed {
                        self.key(t, SIM_HOLD);
                    }
                } else if self.keyed {
                    self.stop();
                }
            }
            0x1E => {
                let ts = if p.first().copied().unwrap_or(1) == 2 { 1 } else { 0 };
                self.abort[ts] = true;
            }
            0x0A if self.cw_lost > 0 => self.cw_lost -= 1,
            0x0A if self.dmr || self.keyed || t < self.cw_until => {
                self.naks += 1;
                self.reply(NAK, &[cmd, 2]); // CW only from idle, unkeyed
            }
            0x0A => {
                self.cws += 1;
                self.cw_until = t + SIM_CW_S; // taken: no reply (only a refusal has one)
            }
            _ => self.reply(ACK, &[cmd]),
        }
    }

    /// Bytes from the host, sent at now.
    pub fn input(&mut self, now: f64, d: &[u8]) {
        for &b in d {
            if self.nrd == 0 && b != 0xE0 {
                continue;
            }
            if self.nrd < self.rd.len() {
                self.rd[self.nrd] = b;
                self.nrd += 1;
            }
            if self.nrd >= 3 && self.nrd == self.rd[1] as usize {
                let (cmd, n) = (self.rd[2], self.nrd);
                let mut p = [0u8; 256];
                p[..n - 3].copy_from_slice(&self.rd[3..n]);
                self.nrd = 0;
                // in when its last byte is: the serial line one frame after another
                let t = maxf(self.uart_t, now) + n as f64 * SIM_BYTE_S;
                self.uart_t = t;
                self.run(t);
                self.command(cmd, &p[..n - 3], t);
            } else if self.nrd >= 2 && (self.rd[1] < 3) {
                self.nrd = 0;
            }
        }
    }

    /// Bytes to the host (replies, NAKs, what it heard), up to out.len(); returns how many.
    pub fn output(&mut self, out: &mut [u8]) -> usize {
        let n = if self.nout < out.len() { self.nout } else { out.len() };
        out[..n].copy_from_slice(&self.out[..n]);
        self.out.copy_within(n..self.nout, 0);
        self.nout -= n;
        n
    }

    /// An MS's burst on the inbound, its sync ending at t_sync (host s): reported as DMR_DATA1/2 when the burst ends,
    /// tagged with the outbound timeslot it was sending then (TS1 unkeyed).
    pub fn hear(&mut self, t_sync: f64, control: u8, burst: &[u8; BURST]) {
        if self.rx_n < SIM_RXQ {
            self.rx[self.rx_n] = SimRx { t: t_sync, control, burst: *burst };
            self.rx_n += 1;
        }
    }

    fn next_fetch(&self) -> f64 {
        maxf(self.key_t, self.slot_t(self.m_next) - self.jit)
    }

    fn next_step(&self) -> f64 {
        let f = self.next_fetch();
        if self.m_next > 0 && !self.cach_built {
            maxf(self.key_t, f - SIM_CACH_LEAD)
        } else {
            f
        }
    }

    fn step(&mut self, t: f64) {
        let m = self.m_next;
        let ts = (m & 1) as usize;
        if m > 0 && !self.cach_built {
            // the CACH before slot m: TC its timeslot, the AT the other timeslot's queue, the short LC's count
            let pos = (self.cach_n % 4) as usize;
            if pos == 0 {
                if self.qn[0] + self.qn[1] == 0 {
                    self.slc_cycle = [0; 9];
                    if t - self.last_write[0] < 0.1 {
                        self.nulls += 1;
                    }
                } else {
                    self.slc_cycle = self.slc;
                }
            }
            self.cur_at = if self.hold > 0 { 0 } else { c_int::from(self.qn[1 - ts] > 0) };
            self.cur_lcss = [1, 3, 3, 2][pos];
            self.cur_frag = pos as c_int;
            self.cach_n += 1;
            self.cach_built = true;
            return;
        }
        let mut a =
            SimAir { m: self.m_base + m, slot: ts as c_int + 1, t: self.slot_t(m), slc: self.slc_cycle, ..NO_AIR };
        if m > 0 {
            a.at = self.cur_at;
            a.lcss = self.cur_lcss;
            a.frag = self.cur_frag;
        }
        if self.hold > 0 {
            self.hold -= 1;
            a.burst = IDLE_BURST;
        } else if self.qn[ts] > 0 {
            a.burst = self.q[ts][0];
            a.host = true;
            let n = self.qn[ts];
            self.q[ts].copy_within(1..n, 0);
            self.qn[ts] -= 1;
            self.took_t[ts].copy_within(1.., 0);
            self.took_t[ts][7] = t;
        } else {
            a.burst = IDLE_BURST;
            self.abort[ts] = false; // an idle fill clears a DMR_ABORT, nothing flushed
        }
        if !self.dead {
            self.air[(self.air_h + self.air_n) % SIM_AIRQ] = a;
            self.air_n += 1;
        }
        self.drain_end = a.t + SIM_BURST_S;
        self.m_next += 1;
        if self.m_next == self.slip.0 {
            self.t0 += self.slip.1;
        }
        self.cach_built = false;
        self.new_jitter();
    }

    /// The modem run to t: its watchdog, each CACH built and each slot taken from its queue (or filled), the key
    /// dropped once it stops taking and what it took has aired, its reports of what it heard.
    pub fn run(&mut self, t: f64) {
        loop {
            let ev = if self.keyed && self.feeding { self.next_step() } else { f64::INFINITY };
            if self.dmr {
                let wd = maxf(self.status_t, self.dmr_t) + SIM_WATCHDOG;
                if wd <= t && wd <= ev {
                    self.dmr = false;
                    self.idles += 1;
                    if self.keyed && self.feeding {
                        self.drops += 1;
                    }
                    self.stop(); // IDLE: it stops taking slots (its queues emptied: assumed)
                    continue;
                }
            }
            if !self.keyed {
                break;
            }
            if !self.feeding {
                if self.drain_end <= t {
                    self.keyed = false;
                    self.unkeys += 1;
                }
                break;
            }
            if ev > t || self.air_n == SIM_AIRQ {
                break;
            }
            self.step(ev);
        }
        // what it heard, out when the burst has ended (108 bits after its sync) and a little latency
        let mut i = 0;
        while i < self.rx_n {
            let r = self.rx[i];
            let t_out = r.t + 108.0 * SIM_BIT_S + SIM_RX_LATENCY;
            if t_out > t {
                i += 1;
                continue;
            }
            let mut slot = i64::from(self.idle_tag);
            if self.keyed {
                let m = floor((r.t - SIM_TAG_S - self.t0) / self.slot_len()) as i64;
                if m >= 0 {
                    slot = (m & 1) + 1;
                }
            }
            let mut p = [0u8; 1 + BURST];
            p[0] = r.control;
            p[1..].copy_from_slice(&r.burst);
            self.reply(if slot == 1 { 0x18 } else { 0x1A }, &p);
            self.rx.copy_within(i + 1..self.rx_n, i);
            self.rx_n -= 1;
        }
    }

    /// The next slot sent by now (its air time passed), in order.
    pub fn aired(&mut self, now: f64) -> Option<SimAir> {
        if self.air_n == 0 || self.air[self.air_h].t > now {
            return None;
        }
        let a = self.air[self.air_h];
        self.air_h = (self.air_h + 1) % SIM_AIRQ;
        self.air_n -= 1;
        Some(a)
    }

    pub fn keyed(&self) -> bool {
        self.keyed
    }
    pub fn queued(&self, ts: usize) -> usize {
        self.qn[ts]
    }
}

// ── C ───────────────────────────────────────────────────────────────────────────────────────────────────────

#[no_mangle]
pub extern "C" fn rdof_t3hat_size() -> usize {
    core::mem::size_of::<Hat>()
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_init(h: *mut Hat, lead_idle_s: f64, lead_busy_s: f64) {
    h.write(Hat::new(lead_idle_s, lead_busy_s));
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_set_alone(h: *mut Hat) {
    (*h).set_alone();
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_poll(h: *mut Hat, now: f64) -> bool {
    (*h).poll(now)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_set_leads(h: *mut Hat, lead_idle_s: f64, lead_busy_s: f64, min_lead_s: f64) {
    (*h).set_leads(lead_idle_s, lead_busy_s, min_lead_s);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_lead(h: *const Hat, at: c_int) -> f64 {
    (*h).lead(at)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_clock(h: *mut Hat, now: f64, now48: i64) {
    (*h).clock(now, now48);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_heard(
    h: *mut Hat,
    pos48: i64,
    slot: c_int,
    at: c_int,
    lcss: c_int,
    burst: *const u8,
    m: *mut i64,
) -> i64 {
    let b = &*(burst as *const [u8; BURST]);
    match (*h).heard(pos48, slot, at, lcss, b) {
        Some(mm) => {
            if !m.is_null() {
                *m = mm;
            }
            if (*h).placed {
                mm + (*h).d
            } else {
                -1
            }
        }
        None => -1,
    }
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_inbound_k(h: *const Hat, pos48: i64) -> i64 {
    (*h).inbound_k(pos48).unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_inbound(h: *mut Hat, k: i64, burst: *const u8) {
    (*h).inbound(k, &*(burst as *const [u8; BURST]));
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_modem_rx(h: *mut Hat, now: f64, slot: c_int, burst: *const u8) -> i64 {
    (*h).modem_rx(now, slot, &*(burst as *const [u8; BURST])).unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_status(
    h: *mut Hat,
    now: f64,
    state: c_int,
    flags: c_int,
    space1: c_int,
    space2: c_int,
) {
    (*h).status(now, state, flags, [space1, space2]);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_nak(h: *mut Hat, slot: c_int) {
    (*h).nak(slot);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_window(h: *mut Hat) {
    (*h).window();
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_set_catchup(h: *mut Hat, on: bool) {
    (*h).set_catchup(on);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_flush(h: *mut Hat) {
    (*h).flush();
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_slc_wrote(h: *mut Hat, k: i64, s9: *const u8) {
    (*h).slc_wrote(k, &*(s9 as *const [u8; 9]));
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_slc_heard(h: *mut Hat, m: i64, s9: *const u8, null: bool) {
    (*h).slc_heard(m, &*(s9 as *const [u8; 9]), null);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_feed(h: *mut Hat, now: f64) -> c_int {
    (*h).feed(now)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_next(h: *mut Hat, now: f64, k_min: i64, k: *mut i64, air: *mut f64) -> bool {
    match (*h).next(now, k_min) {
        Some((kk, a)) => {
            *k = kk;
            *air = a;
            true
        }
        None => false,
    }
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_lc_start(h: *const Hat, k: i64) -> bool {
    (*h).lc_start(k)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_gap(h: *mut Hat, k: i64, at: c_int, aborting: bool, filler: bool) -> bool {
    (*h).gap(k, at, aborting, filler)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_abort(h: *mut Hat, k: i64) -> bool {
    (*h).abort(k)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_wrote(h: *mut Hat, k: i64, burst: *const u8, now: f64, lead: f64) {
    (*h).wrote(k, &*(burst as *const [u8; BURST]), now, lead);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_air(h: *const Hat, k: i64) -> f64 {
    (*h).air(k).unwrap_or(f64::NAN)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_reset(h: *mut Hat) {
    (*h).reset();
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_stats(h: *const Hat, out: *mut Stats) {
    *out = (*h).stats();
}

#[no_mangle]
pub extern "C" fn rdof_t3hat_stats_size() -> usize {
    core::mem::size_of::<Stats>()
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_event(
    h: *mut Hat,
    kind: *mut c_int,
    ts: *mut c_int,
    k: *mut i64,
    m: *mut i64,
    v: *mut f64,
) -> bool {
    match (*h).next_event() {
        Some((a, b, c, d, e)) => {
            *kind = a;
            *ts = b;
            *k = c;
            *m = d;
            core::ptr::copy_nonoverlapping(e.as_ptr(), v, 4);
            true
        }
        None => false,
    }
}

#[no_mangle]
pub extern "C" fn rdof_t3hatsim_size() -> usize {
    core::mem::size_of::<Sim>()
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_init(s: *mut Sim, ppm: f64, fetch_s: f64, cap: c_int) {
    s.write(Sim::new(ppm, fetch_s, cap.max(0) as usize));
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_input(s: *mut Sim, now: f64, d: *const u8, n: usize) {
    (*s).input(now, core::slice::from_raw_parts(d, n));
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_output(s: *mut Sim, out: *mut u8, cap: usize) -> usize {
    (*s).output(core::slice::from_raw_parts_mut(out, cap))
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_host_clock(h: *mut Hat, before: f64, raw: f64, after: f64) {
    (*h).host_clock(before, raw, after);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hat_watch(h: *mut Hat, ppm: *mut f64) -> c_int {
    let (r, p) = match (*h).watch() {
        Watch::Unknown => (0, 0.0),
        Watch::Fine => (1, 0.0),
        Watch::Off(p) => (2, p),
        Watch::Dead(p) => (3, p),
    };
    *ppm = p;
    r
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_left_keyed(s: *mut Sim, now: f64) {
    (*s).left_keyed(now);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_dead(s: *mut Sim) {
    (*s).set_dead(true);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_cw_lost(s: *mut Sim, n: u32) {
    (*s).cw_lost = n;
}

/// Tests: the timeslot (1 or 2) it tags what it hears with while unkeyed.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_idle_tag(s: *mut Sim, slot: c_int) {
    (*s).idle_tag = if slot == 2 { 2 } else { 1 };
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_restart(s: *mut Sim) {
    (*s).restart();
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_run(s: *mut Sim, now: f64) {
    (*s).run(now);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_hear(s: *mut Sim, t_sync: f64, control: u8, burst: *const u8) {
    (*s).hear(t_sync, control, &*(burst as *const [u8; BURST]));
}

/// Its counts: key-ups, unkeys, watchdog drops (while keyed), short LC cycles latched Null, NAKs, CW IDs.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_counts(s: *const Sim, out: *mut u32) {
    let s = &*s;
    let c = [s.keyups, s.unkeys, s.drops, s.nulls, s.naks, s.cws];
    core::ptr::copy_nonoverlapping(c.as_ptr(), out, c.len());
}

/// The next slot sent by now: its modem slot, timeslot, air time, burst, whether the host's, the AT and LCSS of the
/// CACH before it (-1: none), the short LC (9 bytes, as DMR_SHORTLC took it) and which of its rows that CACH carries.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3hatsim_aired(
    s: *mut Sim,
    now: f64,
    m: *mut i64,
    slot: *mut c_int,
    t: *mut f64,
    burst: *mut u8,
    host: *mut bool,
    at: *mut c_int,
    lcss: *mut c_int,
    slc9: *mut u8,
    frag: *mut c_int,
) -> bool {
    let Some(a) = (*s).aired(now) else { return false };
    *m = a.m;
    *slot = a.slot;
    *t = a.t;
    core::ptr::copy_nonoverlapping(a.burst.as_ptr(), burst, BURST);
    *host = a.host;
    *at = a.at;
    *lcss = a.lcss;
    core::ptr::copy_nonoverlapping(a.slc.as_ptr(), slc9, 9);
    *frag = a.frag;
    true
}

// Whether a Hat's site runs with no receiver: never in a build that leaves that out (Cargo.toml). A macro, so that the
// other builds' code is the plain field's.
#[cfg(not(feature = "t3_no_alone"))]
macro_rules! alone {
    ($h:expr) => {
        $h.alone
    };
}
#[cfg(feature = "t3_no_alone")]
macro_rules! alone {
    ($h:expr) => {{
        let _ = &$h.alone;
        false
    }};
}
use alone;

#[cfg(test)]
mod tests {
    use super::*;

    fn frame(cmd: u8, p: &[u8]) -> ([u8; 64], usize) {
        let mut f = [0u8; 64];
        f[0] = 0xE0;
        f[1] = (p.len() + 3) as u8;
        f[2] = cmd;
        f[3..3 + p.len()].copy_from_slice(p);
        (f, p.len() + 3)
    }

    fn send(s: &mut Sim, t: f64, cmd: u8, p: &[u8]) {
        let (f, n) = frame(cmd, p);
        s.input(t, &f[..n]);
    }

    fn burst_for(k: i64) -> [u8; BURST] {
        let mut b = [0u8; BURST];
        for (i, x) in b.iter_mut().enumerate() {
            *x = (k as u8).wrapping_mul(31).wrapping_add(i as u8 * 7) ^ ((k >> 8) as u8);
        }
        b
    }

    fn data(b: &[u8; BURST]) -> [u8; 34] {
        let mut p = [0u8; 34];
        p[0] = 0x40;
        p[1..].copy_from_slice(b);
        p
    }

    fn slc_for(k: i64) -> [u8; 9] {
        [((k >> 2) as u8) | 0x80; 9]
    }

    const KEY_BURST: [u8; BURST] = [0x40; BURST];
    // a frame's time on the serial line: DMR_DATA 37 bytes
    const DATA_S: f64 = 37.0 * SIM_BYTE_S;

    /// The host and the simulated modem: the receiver hears every slot (position on a 48 kS/s clock that is the
    /// host's, plus a constant receive delay), the writer polls GET_STATUS and writes each slot lead before its air
    /// time, the short LC with the slot whose CACH starts its cycle.
    struct Bench {
        h: Hat,
        s: Sim,
        now: f64,
        aired_ok: u32,
        aired_at: [[u32; 2]; 2], // [ts][at]
        fills: u32,
        ts1_at: [u32; 2],
        slc_ok: u32,
        strict: bool,
        alike: bool, // TS1's bursts all the same (a TSCC's repeats)
        polling: bool,
        next_poll: f64,
        rx_k: [i64; 64],
        rx_n: usize,
    }

    impl Bench {
        fn new(ppm: f64, lc_count: u64) -> Bench {
            let mut s = Sim::new(ppm, FETCH_S, 0);
            s.set_lc_count(lc_count);
            send(&mut s, 0.0, 0x03, &[2]); // DMR
            Bench {
                h: Hat::new(0.125, 0.155),
                s,
                now: 0.0,
                aired_ok: 0,
                aired_at: [[0; 2]; 2],
                fills: 0,
                ts1_at: [0; 2],
                slc_ok: 0,
                strict: true,
                alike: false,
                polling: true,
                next_poll: 0.0,
                rx_k: [0; 64],
                rx_n: 0,
            }
        }

        /// the modem's replies: status, NAKs, what it heard
        fn replies(&mut self) {
            let mut out = [0u8; 1024];
            let n = self.s.output(&mut out);
            let mut i = 0;
            while i + 3 <= n {
                let len = out[i + 1] as usize;
                let (cmd, p) = (out[i + 2], &out[i + 3..i + len]);
                match cmd {
                    0x01 => self.h.status(self.now, c_int::from(p[1]), c_int::from(p[2]), [p[4].into(), p[5].into()]),
                    0x7F => self.h.nak(if p[0] == 0x18 { 1 } else { 2 }),
                    0x18 | 0x1A => {
                        let b: [u8; BURST] = p[1..1 + BURST].try_into().unwrap();
                        if let Some(k) = self.h.modem_rx(self.now, if cmd == 0x18 { 1 } else { 2 }, &b) {
                            self.rx_k[self.rx_n % 64] = k;
                            self.rx_n += 1;
                        }
                    }
                    _ => {}
                }
                i += len;
            }
        }

        /// one ms of time; at_of: the AT wanted after slot k
        fn step(&mut self, k_min: &mut i64, at_of: &dyn Fn(i64) -> c_int) {
            self.now += 0.001;
            let now = self.now;
            let rx_delay = 0.004;
            self.h.clock(now, ((now - rx_delay) * 48000.0) as i64);
            self.s.run(now);
            self.replies();
            while let Some(a) = self.s.aired(now - rx_delay - 0.0001) {
                let pos = (a.t * 48000.0) as i64;
                let m = self.h.heard(pos, a.slot, a.at, a.lcss, &a.burst);
                let (Some(m), true) = (m, self.h.placed()) else { continue };
                let k = m + self.h.d();
                if self.strict && a.lcss == 1 {
                    assert!(self.h.lc_start(k), "the short LC's cycle starts before slot {k}");
                    assert!(k.rem_euclid(4) <= 1, "the cycle starts on slot {k}");
                    if a.host {
                        assert_eq!(a.slc, slc_for(k), "the short LC from slot {k}");
                        self.slc_ok += 1;
                    }
                }
                if a.host && a.burst == KEY_BURST {
                    // the burst that keyed the modem before the placing
                } else if a.host {
                    if self.strict {
                        assert_eq!(a.burst, burst_for(k), "slot {k} aired someone else's burst");
                    }
                    self.aired_ok += 1;
                    if a.slot == 2 && a.at >= 0 {
                        // the CACH before this TS2 slot carries the AT after TS1 slot k - 1
                        self.aired_at[1][a.at as usize] += 1;
                        let want = at_of(k - 1);
                        if want >= 0 && self.strict {
                            assert_eq!(a.at, want, "the AT after TS1 slot {}", k - 1);
                            self.ts1_at[a.at as usize] += 1;
                        }
                    }
                } else {
                    self.fills += 1;
                }
            }
            // the writer, as the platform's thread runs it
            if self.polling && now >= self.next_poll {
                send(&mut self.s, now, 0x01, &[]);
                self.next_poll = now + 0.25;
            }
            match self.h.next(now, *k_min) {
                None => {
                    if self.h.keep(now) {
                        send(&mut self.s, now, 0x18, &data(&KEY_BURST));
                    }
                }
                Some((k, air)) => {
                    let lead = self.h.lead(at_of(k - 2));
                    if now >= air - lead {
                        if self.h.abort(k) {
                            send(&mut self.s, now, 0x1E, &[(k & 1) as u8 + 1]);
                        }
                        if self.h.lc_start(k) {
                            send(&mut self.s, now, 0x1C, &slc_for(k));
                        }
                        let b = burst_for(if self.alike && k & 1 == 0 { 0 } else { k });
                        send(&mut self.s, now, if k & 1 == 0 { 0x18 } else { 0x1A }, &data(&b));
                        self.h.wrote(k, &b, now, air - now);
                        *k_min = k + 1;
                    }
                }
            }
        }

        fn run(&mut self, ms: u32, k_min: &mut i64, at_of: &dyn Fn(i64) -> c_int) {
            for _ in 0..ms {
                self.step(k_min, at_of);
            }
        }
    }

    /// At a fixed lead with no catch-up, where each timeslot's bursts air (the report's -4..+4 counts) and the AT
    /// heard before them, over a second.
    fn at_lead(lead: f64) -> ([[u32; 5]; 2], [[u32; 2]; 2]) {
        let mut b = Bench::new(0.0, 3);
        b.strict = false;
        let mut k_min = 0;
        b.h.set_catchup(false);
        b.run(3000, &mut k_min, &|_| 0);
        b.h.set_leads(lead, lead, lead - 0.01);
        b.h.flush(); // as a sweep's step: from empty queues
        b.run(1000, &mut k_min, &|_| 0);
        b.h.window();
        b.run(1000, &mut k_min, &|_| 0);
        let st = b.h.stats();
        (st.e_n, st.at_n)
    }

    #[test]
    fn a_lead_sweep_finds_the_edges() {
        let (e, at) = at_lead(0.125);
        assert!(e[0][2] >= 15 && e[1][2] >= 15 && e[0][3] + e[1][3] + e[0][1] + e[1][1] == 0, "125: {e:?}");
        assert!(at[0][1] + at[1][1] == 0, "125: AT {at:?}");
        let (e, at) = at_lead(0.155);
        assert!(e[0][2] >= 15 && e[1][2] >= 15 && e[0][1] + e[1][1] == 0, "155: {e:?}");
        assert!(at[0][0] + at[1][0] == 0, "155: AT {at:?}");
        // past the fetch: each a slot pair late
        let (e, _) = at_lead(0.100);
        assert!(e[0][3] >= 15 && e[1][3] >= 15 && e[0][2] + e[1][2] == 0, "100: {e:?}");
        // before the fetch of the slot pair before: on its slot while the queue holds two, else a pair early (after
        // a slot not written, as the jump of the lead makes); never late
        let (e, _) = at_lead(0.180);
        assert!(e[0][3] + e[1][3] == 0 && e[0][1] + e[1][1] >= 15, "180: {e:?}");
    }

    #[test]
    fn a_flush_brings_a_late_timeslot_back() {
        // a pair late (written past the fetch), then a lead inside the window and both flushed: on their slot again,
        // the flushed bursts no longer pending (alike ones heard after read on time)
        let mut b = Bench::new(0.0, 3);
        b.strict = false;
        b.alike = true;
        b.h.set_catchup(false);
        let mut k_min = 0;
        b.run(3000, &mut k_min, &|_| 0);
        b.h.set_leads(0.100, 0.100, 0.09);
        b.h.flush();
        b.run(1000, &mut k_min, &|_| 0);
        assert!(b.h.stats().late > 20);
        b.h.set_leads(0.130, 0.130, 0.12);
        b.h.flush();
        b.run(300, &mut k_min, &|_| 0);
        b.h.window();
        b.run(1000, &mut k_min, &|_| 0);
        let e = b.h.stats().e_n;
        assert!(e[0][2] >= 15 && e[1][2] >= 15 && e[0][3] + e[1][3] == 0, "{e:?}");
    }

    #[test]
    fn a_timeslot_airing_early_gets_a_slot_unwritten() {
        // past the far edge, catch-up on: two early in a row leave the timeslot's next slot unwritten, at most once
        // every 2 s per timeslot
        let mut b = Bench::new(0.0, 3);
        b.strict = false;
        let mut k_min = 0;
        b.run(3000, &mut k_min, &|_| 0);
        let s0 = b.h.stats().skipped;
        b.h.set_leads(0.185, 0.185, 0.175);
        b.h.flush();
        b.run(4500, &mut k_min, &|_| 0);
        let n = b.h.stats().skipped - s0;
        assert!((4..=8).contains(&n), "skipped {n}"); // 2 too late at the lead's jump, then 1 per timeslot per 2 s
    }

    #[test]
    fn placing_flushes_even_without_catch_up() {
        // what the key-up queued goes at placing, catch-up on or off (a sweep's start had it 4 deep, H-2026-11-13)
        let mut b = Bench::new(0.0, 3);
        b.h.set_catchup(false);
        let mut k_min = 100;
        b.run(6000, &mut k_min, &|_| 0);
        let st = b.h.stats();
        assert!(st.placed && st.aborts == 2, "aborts {}", st.aborts);
        assert_eq!(st.late + st.early, 0, "late {} early {}", st.late, st.early);
        // asked: both again, catch-up off
        b.h.flush();
        b.run(200, &mut k_min, &|_| 0);
        assert_eq!(b.h.stats().aborts, 4);
    }

    #[test]
    fn places_and_keeps_every_burst_on_its_slot() {
        let mut b = Bench::new(3.6, 3); // the short LC's cycle before TS1, as on the bench (H5)
        let mut k_min = 100;
        b.run(20000, &mut k_min, &|_| 0);
        let st = b.h.stats();
        assert!(st.placed);
        assert!(b.aired_ok > 600, "aired {}", b.aired_ok);
        assert_eq!(st.late + st.early, 0, "late {} early {}", st.late, st.early);
        assert!(st.on_time + 10 >= st.written, "on time {} written {}", st.on_time, st.written);
        // all in the idle window: the AT after each TS1 slot idle
        assert!(b.aired_at[1][1] <= 2, "AT busy {}", b.aired_at[1][1]);
        assert!(st.ppm > 3.4 && st.ppm < 3.8, "ppm {}", st.ppm);
        assert!(b.slc_ok > 100, "short LCs {}", b.slc_ok);
        // one key-up, held all the way by the status polls
        assert_eq!((b.s.keyups, b.s.unkeys, b.s.drops, b.s.nulls), (1, 0, 0, 0));
        assert!(
            st.polls > 70 && st.idle == 0 && st.aborts == 2,
            "polls {} idle {} aborts {}",
            st.polls,
            st.idle,
            st.aborts
        );
        assert!(st.depth_max[0] <= 1 && st.depth_max[1] <= 1);
        assert!(st.delay_min > 0.11 && st.delay_max < 0.14, "{} {}", st.delay_min, st.delay_max);
    }

    #[test]
    fn the_short_lc_cycle_may_start_before_ts2() {
        let mut b = Bench::new(-1.0, 0); // the count at a key-up puts LCSS 1 before TS2
        let mut k_min = 0;
        b.run(8000, &mut k_min, &|_| 0);
        let st = b.h.stats();
        assert_eq!(st.late + st.early, 0);
        assert!(b.slc_ok > 40, "short LCs {}", b.slc_ok);
        assert_eq!(b.s.nulls, 0);
    }

    #[test]
    fn a_burst_written_early_sets_the_at() {
        let mut b = Bench::new(-2.0, 3);
        let mut k_min = 0;
        // the AT busy after every 4th TS1 slot (a soliciting PDU), idle otherwise
        let at = |k: i64| if k & 1 == 0 && k % 8 == 4 { 1 } else { 0 };
        b.run(20000, &mut k_min, &at);
        let st = b.h.stats();
        assert_eq!(st.late + st.early, 0);
        assert!(b.ts1_at[1] > 50 && b.ts1_at[0] > 150, "AT busy {} idle {}", b.ts1_at[1], b.ts1_at[0]);
        assert_eq!((b.s.keyups, b.s.unkeys), (1, 0));
    }

    #[test]
    fn a_late_write_is_caught_up() {
        let mut b = Bench::new(0.0, 3);
        b.strict = false;
        let mut k_min = 0;
        b.run(8000, &mut k_min, &|_| 0);
        // a stall: the writer misses 70 ms, then writes the slots it can still make, some past their fetch
        b.h.set_leads(0.125, 0.155, -1.0); // as a writer that doesn't check how late it is
        for _ in 0..70 {
            b.now += 0.001;
        }
        b.run(200, &mut k_min, &|_| 0);
        b.h.set_leads(0.125, 0.155, 0.115);
        b.run(8000, &mut k_min, &|_| 0);
        let st = b.h.stats();
        assert!(st.late >= 2, "late {}", st.late);
        assert!(st.aborts >= 3, "aborts {}", st.aborts);
        // caught up: the last second all on time, on the same key-up
        let before = st.on_time;
        b.run(1000, &mut k_min, &|_| 0);
        let st2 = b.h.stats();
        assert_eq!(st2.late, st.late, "still late after the catch-up");
        assert!(st2.on_time > before + 25);
        assert_eq!(b.s.keyups, 1);
    }

    #[test]
    fn a_host_stall_past_the_watchdog_places_again() {
        let mut b = Bench::new(2.0, 3);
        b.strict = false;
        let mut k_min = 0;
        b.run(5000, &mut k_min, &|_| 0);
        // 1.5 s with nothing written and no status: the modem goes IDLE, drains, unkeys
        for _ in 0..1500 {
            b.now += 0.001;
            b.s.run(b.now);
            while b.s.aired(b.now).is_some() {}
        }
        assert!(!b.s.keyed() && b.s.drops == 1);
        b.run(8000, &mut k_min, &|_| 0);
        let st = b.h.stats();
        assert!(st.grids >= 2, "grids {}", st.grids);
        assert!(st.placed);
        let before = (st.on_time, st.late, st.early);
        b.run(2000, &mut k_min, &|_| 0);
        let st2 = b.h.stats();
        assert_eq!((st2.late, st2.early), (before.1, before.2), "placed again, all on time");
        assert!(st2.on_time > before.0 + 50);
        assert_eq!(b.s.keyups, 2);
    }

    #[test]
    fn the_modem_tags_an_inbound_burst_with_its_timeslot() {
        let mut b = Bench::new(1.0, 3);
        let mut k_min = 0;
        b.run(3000, &mut k_min, &|_| 0);
        assert!(b.h.placed());
        let k0 = k_min + 8;
        for i in 0..20 {
            let k = k0 + 3 * i;
            let mut x = burst_for(k);
            x[0] ^= 0xA5; // not one of the outbound's
            b.h.inbound(k, &x);
            // the MS's burst starts 1.25 ms before slot k's, its sync ends 156 bits in
            let t_sync = b.h.air(k).unwrap() - 0.004 - 0.00125 + 156.0 * SIM_BIT_S;
            b.s.hear(t_sync, 0x40 | 6, &x);
            b.run(90, &mut k_min, &|_| 0);
        }
        b.run(500, &mut k_min, &|_| 0);
        let st = b.h.stats();
        assert_eq!((st.rx_n, st.rx_same, st.rx_other, st.rx_unmatched), (20, 20, 0, 0));
        // reported 1 ms after the burst ends (and a ms step); the receiver's 4 ms delay puts its end that late
        assert!(st.rx_delay_min > -0.0035 && st.rx_delay_max < -0.001, "{} {}", st.rx_delay_min, st.rx_delay_max);
        assert_eq!(b.rx_k[0], k0);
    }

    #[test]
    fn inbound_slot_from_its_position() {
        let mut b = Bench::new(1.0, 3);
        let mut k_min = 10;
        b.run(3000, &mut k_min, &|_| 0);
        let k = k_min + 4;
        let air = b.h.air(k).unwrap();
        // an inbound burst under slot k starts 1.25 ms before its outbound burst, 1 ms of timing error either way
        for err in [-0.001, 0.0, 0.001] {
            let pos = ((air - b.h.off + err - 0.00125) * 48000.0) as i64;
            assert_eq!(b.h.inbound_k(pos), Some(k));
        }
    }

    // ── the simulated modem alone ──

    /// Runs the sim to t in 1 ms steps, polling GET_STATUS every 250 ms when poll; collects what aired.
    fn sim_to(s: &mut Sim, t0: f64, t1: f64, poll: bool, aired: &mut [SimAir; 512], n: &mut usize) {
        let mut t = t0;
        while t < t1 {
            t += 0.001;
            if poll && ((t * 1000.0).round() as i64) % 250 == 0 {
                send(s, t, 0x01, &[]);
            }
            s.run(t);
            let mut out = [0u8; 1024];
            s.output(&mut out);
            while let Some(a) = s.aired(t) {
                if *n < aired.len() {
                    aired[*n] = a;
                }
                *n += 1;
            }
        }
    }

    #[test]
    fn sim_holds_the_key_while_polled_and_drops_it_on_the_watchdog() {
        let mut s = Sim::new(0.0, FETCH_S, 0);
        send(&mut s, 0.0, 0x03, &[2]);
        send(&mut s, 0.0, 0x18, &data(&KEY_BURST)); // a write keys it: TS1 first, no hold
        let mut a = [NO_AIR; 512];
        let mut n = 0;
        sim_to(&mut s, 0.0, 3.0, true, &mut a, &mut n);
        assert!(s.keyed());
        assert_eq!((s.keyups, s.unkeys), (1, 0));
        assert!(a[0].host && a[0].slot == 1 && a[0].at < 0, "the written burst first, on TS1, no CACH before it");
        assert!(n > 95 && a[1..n].iter().all(|x| !x.host), "idle filled after: {n}");
        // the last poll at 3.0: IDLE at 4.0, then what it took (about 110 ms) plays out and it unkeys
        let mut t = 3.0;
        while s.keyed() {
            t += 0.001;
            s.run(t);
            while s.aired(t).is_some() {}
        }
        assert!(t > 4.1 && t < 4.16, "unkeyed at {t}");
        assert_eq!((s.drops, s.unkeys), (1, 1));
        // a write keys it again, a new grid, TS1 first
        send(&mut s, 5.0, 0x1A, &data(&burst_for(1)));
        n = 0;
        sim_to(&mut s, 5.0, 5.2, true, &mut a, &mut n);
        assert_eq!(s.keyups, 2);
        assert!(a[0].slot == 1 && !a[0].host && a[1].slot == 2 && a[1].host);
        assert!(a[0].t > 5.0 && a[0].t < 5.01);
    }

    #[test]
    fn sim_dmr_start_holds_twenty_slots() {
        let mut s = Sim::new(0.0, FETCH_S, 0);
        send(&mut s, 0.0, 0x03, &[2]);
        send(&mut s, 0.0, 0x1D, &[1]);
        let mut a = [NO_AIR; 512];
        let mut n = 0;
        let mut t = 0.0;
        for i in 0..40 {
            // a burst a slot on each timeslot from the start
            send(&mut s, t, if i & 1 == 0 { 0x18 } else { 0x1A }, &data(&burst_for(i)));
            sim_to(&mut s, t, t + 0.03, true, &mut a, &mut n);
            t += 0.03;
        }
        assert!(a[..20].iter().all(|x| !x.host && x.at <= 0), "the hold: idle fill, AT 0");
        assert!(a[20].host && a[20].burst == burst_for(0), "then the backlog plays");
        assert!(a[21].at == 1, "the AT from the queues again");
    }

    #[test]
    fn sim_fetch_and_at_edges() {
        let mut s = Sim::new(0.0, FETCH_S, 0);
        send(&mut s, 0.0, 0x03, &[2]);
        send(&mut s, 0.0, 0x18, &data(&KEY_BURST));
        let mut a = [NO_AIR; 512];
        let mut n = 0;
        sim_to(&mut s, 0.0, 0.5, true, &mut a, &mut n);
        // TS1 slots m (air T): the burst in the queue (its last byte) at T - lead
        let mut t = 0.5;
        let cases = [(40, 0.105), (48, 0.115), (56, 0.138), (64, 0.147), (72, 0.165), (80, 0.175)];
        for &(m, lead) in &cases {
            let at = s.slot_t(m) - lead - DATA_S;
            sim_to(&mut s, t, at, true, &mut a, &mut n);
            send(&mut s, at, 0x18, &data(&burst_for(m)));
            t = at;
        }
        sim_to(&mut s, t, 3.0, true, &mut a, &mut n);
        let find = |m: i64| a[..n].iter().position(|x| x.m == 1000 + m).unwrap();
        // under 110 ms: misses its fetch, airs on the next TS1 slot
        assert!(!a[find(40)].host && a[find(42)].burst == burst_for(40));
        // 110-142.5 ms: on its slot, the AT before the slot ahead of it idle
        for m in [48, 56] {
            assert!(a[find(m)].burst == burst_for(m) && a[find(m - 1)].at == 0, "slot {m}");
        }
        // 142.5-170 ms: on its slot, that AT busy
        for m in [64, 72] {
            assert!(a[find(m)].burst == burst_for(m) && a[find(m - 1)].at == 1, "slot {m}");
        }
        // over 170 ms: taken a slot pair early
        assert!(a[find(78)].burst == burst_for(80));
    }

    #[test]
    fn sim_latches_the_short_lc_and_never_resets_its_count() {
        let mut s = Sim::new(0.0, FETCH_S, 0);
        send(&mut s, 0.0, 0x03, &[2]);
        send(&mut s, 0.0, 0x1C, &[7; 9]);
        send(&mut s, 0.0, 0x1A, &data(&burst_for(1))); // keys it: TS1 first, its idle fill
        let mut a = [NO_AIR; 512];
        let mut n = 0;
        sim_to(&mut s, 0.0, 0.6, true, &mut a, &mut n);
        // the first cycle: TS2's burst queued at the latch; the next, both queues empty: Null
        assert!(a[1].lcss == 1 && a[1].slc == [7; 9] && a[1].slot == 2);
        assert!(a[5].lcss == 1 && a[5].slc == [0; 9]);
        // a burst a slot from now on: the short LC latched each cycle
        let mut t = 0.6;
        let m0 = (s.m_next + 8) & !1;
        for m in m0..m0 + 16 {
            let at = s.slot_t(m) - 0.125;
            sim_to(&mut s, t, at, true, &mut a, &mut n);
            send(&mut s, at, if m & 1 == 0 { 0x18 } else { 0x1A }, &data(&burst_for(m)));
            t = at;
        }
        sim_to(&mut s, t, 1.6, true, &mut a, &mut n);
        let lc1 = a[..n].iter().filter(|x| x.lcss == 1 && x.m > 1000 + m0 && x.m < 1000 + m0 + 16);
        assert!(lc1.clone().count() >= 3 && lc1.clone().all(|x| x.slc == [7; 9]));
        // unkeyed (DMR_START 0) after an odd number of CACH, keyed again: its cycle starts before the other timeslot
        let count = s.cach_n;
        send(&mut s, t, 0x1D, &[0]);
        sim_to(&mut s, t, 2.0, true, &mut a, &mut n);
        assert!(!s.keyed());
        s.set_lc_count(count | 1); // (the count there as if one more CACH had gone)
        send(&mut s, 2.0, 0x18, &data(&KEY_BURST));
        n = 0;
        sim_to(&mut s, 2.0, 2.3, true, &mut a, &mut n);
        let first = a[..n].iter().find(|x| x.lcss == 1).unwrap();
        assert_eq!(first.slot, if (count | 1) % 4 == 3 { 2 } else { 1 });
    }

    #[test]
    fn sim_queue_is_thirty_bursts_and_status_reads_its_space() {
        let mut s = Sim::new(0.0, FETCH_S, 0);
        send(&mut s, 0.0, 0x03, &[2]);
        send(&mut s, 0.0, 0x1D, &[1]); // the hold: nothing taken from the queues for 20 slots
        s.output(&mut [0u8; 64]);
        let space = |s: &mut Sim, t: f64| {
            send(s, t, 0x01, &[]);
            let mut out = [0u8; 64];
            let n = s.output(&mut out);
            assert_eq!(n, 13);
            (out[4], out[5], out[7], out[8])
        };
        assert_eq!(space(&mut s, 0.0), (2, 1, 28, 28));
        for i in 0..31 {
            send(&mut s, 0.001, 0x18, &data(&burst_for(i)));
        }
        let mut out = [0u8; 64];
        let n = s.output(&mut out);
        assert_eq!(&out[..n], &[0xE0, 5, 0x7F, 0x18, 5], "the 31st NAKed");
        assert_eq!(s.queued(0), 30);
        assert_eq!(space(&mut s, 0.2), (2, 1, 0, 28));
        // DMR_ABORT: the next write to that timeslot empties its queue first
        send(&mut s, 0.2, 0x1E, &[1]);
        assert_eq!(s.queued(0), 30);
        send(&mut s, 0.2, 0x18, &data(&burst_for(99)));
        assert_eq!(s.queued(0), 1);
        assert_eq!(space(&mut s, 0.21).2, 27);
    }

    // ── no receiver ──

    /// The host and the simulated modem with no receiver: the host wakes every `wake` s and at times stalls, reads the
    /// modem's replies a serial line and a read delay late, polls, feeds and writes as the platform's thread does.
    struct Alone {
        h: Hat,
        s: Sim,
        now: f64,
        wake: f64,
        rng: u32,
        read_s: f64,       // a reply read up to this long after it's in
        stall: (f64, f64), // the share of wakes that stall, and for how long at most
        lose: f64,         // the share of status replies lost
        lag: (f64, f64),   // the share of replies read late, and how late
        tick: f64,         // replies handed over only at multiples of this (a USB adapter's latency timer); 0 at once
        inq: Vec<(f64, Vec<u8>)>,
        wrote: Vec<(i64, f64, [u8; BURST], c_int)>, // k, its air time as thought, the burst, the AT wanted after k - 2
        k_min: i64,
        polls: u32,
        on: u32,
        off: u32,
        at_ok: u32,
        at_bad: u32,
        err: (f64, f64), // air time less what it was thought, at the write
        off_t: f64,      // the last one off its slot
        slc: [u32; 5],   // short LC cycles by how many slots late they start; the last: older
        slew: f64,       // how much the host's clock is slowed, ppm
        raw_off: f64,    // its other clock stepped by this
        nulls: u32,      // Null cycles, their last CACH sent once the site had placed its slots
        rx: Vec<(i64, i64)>, // inbound: the slot it was under, the one it was placed under
        heard: Vec<(i64, [u8; BURST])>,
        tol: f64, // aired this far from where it was thought: off its slot
        off_e: (f64, f64),
    }

    impl Alone {
        fn new(ppm: f64, seed: u32) -> Alone {
            let mut s = Sim::new(ppm, FETCH_S, 0);
            s.set_lc_count(u64::from(seed));
            s.set_slip(4, 0.0123 * f64::from(seed % 5)); // the first slots don't hold their phase (H12)
            send(&mut s, 0.0, 0x03, &[2]);
            let mut h = Hat::new(0.132, 0.161);
            h.set_alone();
            Alone {
                h,
                s,
                now: 0.0,
                wake: 0.001,
                rng: seed.wrapping_mul(7919).wrapping_add(1),
                read_s: 0.002,
                stall: (0.0, 0.0),
                lose: 0.0,
                lag: (0.0, 0.0),
                tick: 0.0,
                inq: Vec::new(),
                wrote: Vec::new(),
                k_min: 100,
                polls: 0,
                on: 0,
                off: 0,
                at_ok: 0,
                at_bad: 0,
                err: (f64::INFINITY, f64::NEG_INFINITY),
                off_t: 0.0,
                slc: [0; 5],
                slew: 0.0,
                raw_off: 0.0,
                nulls: 0,
                rx: Vec::new(),
                heard: Vec::new(),
                tol: 0.015,
                off_e: (f64::INFINITY, f64::NEG_INFINITY),
            }
        }

        fn rnd(&mut self) -> f64 {
            self.rng = self.rng.wrapping_mul(1103515245).wrapping_add(12345);
            f64::from(self.rng >> 8 & 0xffff) / 65536.0
        }

        /// the modem run to t in small steps: its replies queued for when the host can have read them; what aired
        fn modem_to(&mut self, t: f64) {
            let mut x = self.now;
            while x < t {
                x = minf(x + 0.0002, t);
                self.s.run(x);
                let mut out = [0u8; 1024];
                let n = self.s.output(&mut out);
                if n > 0 {
                    let mut d = n as f64 * SIM_BYTE_S + self.rnd() * self.read_s;
                    if self.rnd() < self.lag.0 {
                        d += self.lag.1;
                    }
                    let mut at = maxf(x + d, self.inq.last().map_or(0.0, |q| q.0));
                    if self.tick > 0.0 {
                        at = ceil(at / self.tick) as f64 * self.tick;
                    }
                    if out[2] != 0x01 || self.rnd() >= self.lose {
                        self.inq.push((at, out[..n].to_vec()));
                    }
                }
                while let Some(a) = self.s.aired(x) {
                    let ours = self.wrote.first().is_some_and(|w| a.t > w.1);
                    self.nulls += u32::from(ours && a.frag == 3 && a.slc == [0; 9]);
                    if !a.host || a.burst == KEY_BURST {
                        continue;
                    }
                    let i = self.wrote.iter().position(|w| w.2 == a.burst).expect("aired a burst never written");
                    let w = self.wrote[i];
                    let e = a.t - w.1;
                    if absf(e) > self.tol {
                        self.off += 1;
                        self.off_t = a.t;
                        self.off_e = (minf(self.off_e.0, e), maxf(self.off_e.1, e));
                    } else {
                        self.on += 1;
                        self.err = (minf(self.err.0, e), maxf(self.err.1, e));
                        // the CACH before slot k: the AT after slot k - 1, set by when k + 1 was written
                        if let Some(n) = self.wrote.iter().find(|n| n.0 == w.0 + 1) {
                            if a.at == n.3 {
                                self.at_ok += 1;
                            } else {
                                self.at_bad += 1;
                            }
                        }
                        if a.lcss == 1 {
                            let late = (0..4).find(|&i| a.slc == slc_for(w.0 - i) && (w.0 - i).rem_euclid(4) == 0);
                            self.slc[late.unwrap_or(4) as usize] += 1;
                        }
                    }
                }
            }
        }

        fn wake(&mut self, at_of: &dyn Fn(i64) -> c_int) {
            let mut dt = self.wake * (1.0 + 0.3 * self.rnd());
            if self.rnd() < self.stall.0 {
                dt += self.rnd() * self.stall.1;
            }
            let t = self.now + dt;
            self.modem_to(t);
            self.now = t;
            while !self.inq.is_empty() && self.inq[0].0 <= t {
                let (at, o) = self.inq.remove(0);
                let mut i = 0;
                while i + 3 <= o.len() {
                    let len = o[i + 1] as usize;
                    let (cmd, p) = (o[i + 2], &o[i + 3..i + len]);
                    match cmd {
                        0x01 => self.h.status(at, p[1].into(), p[2].into(), [p[4].into(), p[5].into()]),
                        0x7F => self.h.nak(if p[0] == 0x18 { 1 } else { 2 }),
                        0x18 | 0x1A => {
                            let b: [u8; BURST] = p[1..1 + BURST].try_into().unwrap();
                            let k = self.h.modem_rx(at, if cmd == 0x18 { 1 } else { 2 }, &b).unwrap_or(-1);
                            let i = self.heard.iter().position(|x| x.1 == b).unwrap();
                            self.rx.push((self.heard.remove(i).0, k));
                        }
                        _ => {}
                    }
                    i += len;
                }
            }
            self.h.host_clock(t, t * (1.0 + self.slew * 1e-6) + self.raw_off, t);
            if self.h.poll(t) {
                self.polls += 1;
                send(&mut self.s, t, 0x01, &[]);
            }
            let ts = self.h.feed(t);
            if ts > 0 {
                send(&mut self.s, t, if ts == 1 { 0x18 } else { 0x1A }, &data(&KEY_BURST));
            }
            while let Some((k, air)) = self.h.next(t, self.k_min) {
                let at = at_of(k - 2);
                if t < air - self.h.lead(at) {
                    break;
                }
                if self.h.abort(k) {
                    send(&mut self.s, t, 0x1E, &[(k & 1) as u8 + 1]);
                }
                if self.h.lc_start(k) {
                    send(&mut self.s, t, 0x1C, &slc_for(k));
                    self.h.slc_wrote(k, &slc_for(k));
                }
                let b = burst_for(k);
                send(&mut self.s, t, if k & 1 == 0 { 0x18 } else { 0x1A }, &data(&b));
                self.h.wrote(k, &b, t, air - t);
                self.wrote.push((k, air, b, at));
                if self.wrote.len() > 40 {
                    self.wrote.remove(0);
                }
                self.k_min = k + 1;
            }
        }

        fn run(&mut self, s: f64, at_of: &dyn Fn(i64) -> c_int) {
            let end = self.now + s;
            while self.now < end {
                self.wake(at_of);
            }
        }

        /// An MS's burst under trunk slot k, by the modem's real slots, dt late.
        fn ms(&mut self, k: i64, dt: f64) {
            let m = round((self.h.air(k).unwrap() - self.s.t0) / self.s.slot_len());
            assert_eq!(m & 1, k & 1);
            let mut b = burst_for(k);
            b[0] ^= 0xA5;
            self.heard.push((k, b));
            self.s.hear(self.s.slot_t(m) - 0.00125 + dt + 156.0 * SIM_BIT_S, 0x40 | 6, &b);
        }
    }

    #[test]
    fn alone_every_burst_is_on_its_slot() {
        for seed in 0..12 {
            for ppm in [-50.0, -3.6, 0.0, 3.6, 50.0] {
                let mut b = Alone::new(ppm, seed);
                b.run(20.0, &|_| 0);
                let st = b.h.stats();
                let at = format!("seed {seed} ppm {ppm}: {} on {} off, err {:?}, w {}", b.on, b.off, b.err, st.clock_w);
                assert!(st.placed && b.on > 590, "{at}"); // under 2 s to place
                assert_eq!((b.off, st.late, st.early, st.lost, st.grids), (0, 0, 0, 0, 1), "{at}");
                assert!(b.err.0 > -0.003 && b.err.1 < 0.003, "{at}");
                assert!(b.at_bad == 0 && b.at_ok > 550, "{at}: AT {} bad", b.at_bad);
                assert_eq!((b.s.keyups, b.s.unkeys, b.s.idles, b.s.naks), (1, 0, 0, 0), "{at}");
                assert!(b.slc[4] <= 1, "{at}: short LC {:?}", b.slc);
            }
        }
    }

    #[test]
    fn alone_the_lead_sets_the_at() {
        let mut b = Alone::new(3.6, 4);
        b.run(30.0, &|k| c_int::from(k % 8 == 4 || k % 6 == 1));
        assert!(b.at_bad == 0 && b.at_ok > 800, "{} {}", b.at_ok, b.at_bad);
        assert_eq!((b.off, b.h.stats().late), (0, 0));
    }

    #[test]
    fn alone_host_stalls_and_late_reads() {
        // 3% of wakes stall up to 15 ms, replies read up to 4 ms late: still every burst on its slot
        for seed in 0..8 {
            let mut b = Alone::new(12.0, seed);
            b.read_s = 0.004;
            b.stall = (0.03, 0.015);
            b.run(60.0, &|_| 0);
            let st = b.h.stats();
            let at = format!("seed {seed}: {} on {} off {} skipped, err {:?}", b.on, b.off, st.skipped, b.err);
            assert!(b.on > 1850 && b.off == 0 && st.grids == 1, "{at}");
            assert!(b.err.0 > -0.004 && b.err.1 < 0.004, "{at}");
        }
        // up to 60 ms: slots missed, none left running late
        for seed in 0..8 {
            let mut b = Alone::new(-12.0, seed);
            b.stall = (0.005, 0.06);
            b.run(60.0, &|_| 0);
            let st = b.h.stats();
            let at = format!("seed {seed}: {} on {} off, {} skipped, err {:?}", b.on, b.off, st.skipped, b.err);
            assert!(b.on > 1500 && b.off < 20 && st.grids == 1, "{at}");
            b.stall = (0.0, 0.0);
            b.run(0.5, &|_| 0);
            let off = b.off;
            b.run(5.0, &|_| 0);
            assert_eq!(b.off, off, "{at}: still late");
        }
    }

    #[test]
    fn alone_each_cycle_has_a_short_lc() {
        for seed in 0..8 {
            for k_min in 100..104 {
                let mut b = Alone::new(3.6, seed);
                b.k_min = k_min;
                while b.wrote.is_empty() {
                    b.wake(&|_| 0);
                }
                assert_eq!(b.wrote[0].0 % 4, 0, "the controller has a short LC from here on");
                b.run(8.0, &|_| 0);
                // Null: the one latched before the slots were placed, and one that starts on a slot left to the modem
                let at = format!("seed {seed} from {k_min}: {} Null, {:?}", b.nulls, b.slc);
                assert!(b.nulls <= 2 && b.slc[4] == 0 && b.slc.iter().sum::<u32>() > 50, "{at}");
                // slots missed: only a cycle starting on one is Null, and none carries a short LC over 3 slots old
                let (nulls, skipped) = (b.nulls, b.h.stats().skipped);
                b.stall = (0.01, 0.06);
                b.run(20.0, &|_| 0);
                let (n, sk) = (b.nulls - nulls, b.h.stats().skipped - skipped);
                assert!(sk > 0 && n <= sk && b.slc[4] == 0, "{at}, then {n} in {sk} skipped, {:?}", b.slc);
            }
        }
    }

    #[test]
    fn alone_a_moved_slot_clock_is_followed() {
        for s in [0.007, 0.013, 0.021, 0.041] {
            let mut b = Alone::new(3.6, 1);
            b.run(5.0, &|_| 0);
            b.s.set_slip(-1, s);
            b.run(3.0, &|_| 0);
            let (off, g) = (b.off, b.h.stats().grids);
            b.run(5.0, &|_| 0);
            assert!(b.off == off && g >= 1 && b.h.placed(), "{s}: off {off} -> {}, grids {g}", b.off);
            assert!(b.now - b.off_t > 5.0);
        }
    }

    /// Placed and every burst on its slot over the next s seconds.
    fn alone_steady(b: &mut Alone, s: f64, what: &str) {
        let (on, off, g) = (b.on, b.off, b.h.stats().grids);
        b.run(s, &|_| 0);
        let st = b.h.stats();
        let (sk, ab, uk) = (st.skipped, st.aborts, st.unkeyed); let at = format!( "{what}: {} on {} off, {} grids, err {:?}; in all {sk} skipped {ab} flushed {uk} unkeyed", b.on - on, b.off - off, st.grids - g, b.err );
        assert!(st.placed && b.off == off && st.grids == g && f64::from(b.on - on) > s * 32.0, "{at}");
    }

    #[test]
    fn alone_lost_and_late_replies() {
        for seed in 0..6 {
            let mut b = Alone::new(3.6, seed);
            b.run(4.0, &|_| 0);
            b.lose = 0.2;
            alone_steady(&mut b, 30.0, "a fifth of the replies lost");
            b.lose = 0.0;
            // a reply after its poll was given up: read against no other
            for lag in [0.05, 0.31, 0.35, 0.45] {
                b.lag = (0.002, lag);
                b.run(20.0, &|_| 0);
                b.lag.0 = 0.0;
                b.run(1.0, &|_| 0);
                alone_steady(&mut b, 5.0, &format!("seed {seed}: after replies {lag} s late"));
            }
        }
    }

    #[test]
    fn alone_a_slow_serial_adapter() {
        for seed in 0..6 {
            for tick in [0.004, 0.008, 0.016] {
                let mut b = Alone::new(3.6, seed);
                b.tick = tick;
                b.run(6.0, &|_| 0);
                alone_steady(&mut b, 30.0, &format!("seed {seed}: replies every {tick} s"));
            }
        }
    }

    #[test]
    fn alone_a_status_that_lags_is_learned() {
        // a full-size board: its status frees TS1's queue 40 ms and TS2's 100 ms after the fetch (H16). Once learned,
        // nothing flushed or skipped, each burst aired once on its slot: the two lags' difference is learned, what they
        // share isn't (no receiver), so up to 25 ms from where the site thinks
        for seed in 0..6 {
            let mut b = Alone::new(3.6, seed);
            b.tol = 0.025;
            b.s.set_space_lag([0.04, 0.10]);
            b.run(20.0, &|_| 0);
            let st0 = b.h.stats();
            let (on, off, n) = (b.on, b.off, b.wrote.last().unwrap().0);
            b.run(30.0, &|_| 0);
            let st = b.h.stats();
            let aired = b.on - on + b.off - off;
            let wrote = (b.wrote.last().unwrap().0 - n) as u32;
            let at = format!("seed {seed}: lags {:?}, {aired} aired of {wrote}, {} skipped {} flushed {} grids",
                             st.ts_lag, st.skipped - st0.skipped, st.aborts - st0.aborts, st.grids - st0.grids);
            assert!(st.ts_lag[0] > 0.02 && st.ts_lag[1] > st.ts_lag[0] + 0.03, "{at}");
            assert_eq!((st.skipped - st0.skipped, st.aborts - st0.aborts, st.grids - st0.grids), (0, 0, 0), "{at}");
            assert!(aired + 4 >= wrote && b.off == off, "{at}, {} off {:?} err {:?}", b.off - off, b.off_e, b.err);
        }
    }

    #[test]
    fn alone_flushes_for_depth_lengthen_the_lag() {
        // a full-size board's startup: depth flushes alternate with bursts on their slot (a pair late, flushed, two on
        // their slot, a pair late again), so the lag is learned from flushes close together, whatever airs between
        let mut h = Hat::new(0.132, 0.161);
        h.set_alone();
        let mut t = 100.0;
        let mut k = 1000;
        for _ in 0..3 {
            for _ in 0..DEEP_N {
                h.too_deep(0, t);
                for _ in 0..2 {
                    let p = Pending { k, t: t - 0.132, lead: 0.132, ..NO_PENDING };
                    h.aired_on(0, &p, k - h.d, t, 0); // on its slot
                    k += 2;
                }
                t += 0.24;
            }
        }
        assert!((h.ts_lag[0] - 3.0 * LEARN_S).abs() < 1e-9 && h.ts_lag[1] == 0.0, "{:?}", h.ts_lag);
        // flushes further apart than DEEP_S (a host's stalls) never add up
        let mut h = Hat::new(0.132, 0.161);
        h.set_alone();
        for i in 0..10 {
            h.too_deep(1, 100.0 + f64::from(i) * (DEEP_S / 2.0 + 0.1));
        }
        assert_eq!(h.ts_lag, [0.0, 0.0]);
    }

    #[test]
    fn alone_at_gaps() {
        // alone, a TS1 Aloha the controller wants the AT idle for goes unwritten every second TS1 slot, never the
        // one whose CACH starts a short LC cycle; nothing else ever does
        let mut h = Hat::new(0.132, 0.161);
        h.set_alone();
        h.placed = true;
        let mut gaps = vec![];
        for k in 1000..1016i64 {
            if k.rem_euclid(4) == 0 {
                h.lc_k = k; // the short LC written before the cycle's first slot
            }
            assert!(!h.lc_start(k) || k.rem_euclid(4) == 0);
            assert!(!h.gap(k, 1, false, true) && !h.gap(k, 0, true, true) && !h.gap(k, 0, false, false), "{k}");
            if h.gap(k, 0, false, true) {
                gaps.push(k);
            }
        }
        assert_eq!(gaps, [1002, 1006, 1010, 1014]);
        assert!(h.gap(1014, 0, false, true), "asked again until its air time");
        assert_eq!(h.st.gaps, 4);
        // with a receiver, never
        let mut h = Hat::new(0.132, 0.161);
        h.placed = true;
        assert!((1000..1016).all(|k| !h.gap(k, 0, false, true)));
    }

    #[test]
    fn alone_a_full_queue() {
        // a queue that takes only one burst refuses the second: flushed, nothing left on another slot
        for seed in 0..6 {
            let mut b = Alone::new(3.6, seed);
            b.run(4.0, &|_| 0);
            let x = burst_for(7);
            for _ in 0..40 {
                send(&mut b.s, b.now, 0x18, &data(&x)); // not the site's: a backlog, then NAKs
                b.wrote.push((-1000, 0.0, x, 0));
            }
            b.run(4.0, &|_| 0);
            assert!(b.s.naks > 0);
            alone_steady(&mut b, 10.0, &format!("seed {seed}: after a full queue"));
        }
    }

    #[test]
    fn alone_its_clock_drifts_for_hours() {
        // 4 hours, its error moving between -8 and +8 ppm
        let mut b = Alone::new(0.0, 5);
        b.run(4.0, &|_| 0);
        for i in 0..240 {
            b.s.set_ppm(8.0 * (f64::from(i) * 0.05).sin());
            alone_steady(&mut b, 60.0, &format!("minute {i}"));
        }
    }

    #[test]
    fn alone_a_dead_transmitter_shows_in_the_clock() {
        // the least and the most a silent modem's clock was off (H15), and one on the air as far off as any was
        for (seed, tick) in [(1, 0.0), (2, 0.0), (4, 0.0), (5, 0.0), (3, 0.016)] {
            for (ppm, dead) in [(3.6, false), (23.0, false), (92.0, true), (112.0, true), (204.0, true)] {
                let mut b = Alone::new(3.6, seed);
                b.tick = tick;
                b.s.set_dead(dead);
                b.s.set_ppm(ppm);
                // a slow adapter's wide bounds take many minutes to tell it
                let (mut w, mut told) = (Vec::new(), 0);
                for t in 1..=if tick > 0.0 { 4800 } else { 600 } {
                    b.run(1.0, &|_| 0);
                    match b.h.watch() {
                        Watch::Unknown => {}
                        x => w.push(x),
                    }
                    if told == 0 && matches!(w.last(), Some(Watch::Dead(_))) {
                        told = t;
                    }
                }
                let at = format!("seed {seed}, {tick} s, {ppm} ppm: told at {told} s, {:?}", w.first());
                println!("{at}");
                if dead {
                    let off = |x: &Watch| matches!(x, Watch::Off(_) | Watch::Dead(_));
                    assert!(told > 0 && w.iter().all(off) && matches!(w[0], Watch::Off(_)), "{at}");
                } else {
                    assert!(!w.is_empty() && w.iter().all(|x| *x == Watch::Fine), "{at}");
                }
                assert!(b.h.placed(), "nothing else shows it");
            }
        }
    }

    #[test]
    fn alone_a_host_held_up_never_looks_like_a_dead_transmitter() {
        // held up for so long between reading its two clocks, once a second from then on
        for (seed, held) in [0.001, 0.004, 0.016, 0.06].into_iter().enumerate() {
            for from in [1.0, 14.0, 50.0] {
                // its own clock slewed, or the other one's crystal far off
                for (ppm, slew) in [(3.6, 0.0), (-296.4, -300.0), (303.6, 300.0), (3.6, -90.0), (3.6, 90.0)] {
                    let mut b = Alone::new(ppm, seed as u32);
                    b.slew = slew;
                    b.stall = (0.01, 0.03);
                    let mut fine = 0;
                    for _ in 0..120 {
                        b.run(1.0, &|_| 0);
                        if b.now > from {
                            b.h.host_clock(b.now, (b.now + held) * (1.0 + slew * 1e-6), b.now + held);
                        }
                        let w = b.h.watch();
                        assert!(matches!(w, Watch::Unknown | Watch::Fine), "{held} s from {from}, slew {slew}: {w:?}");
                        fine += u32::from(w == Watch::Fine);
                    }
                    assert!(fine > 0, "{held} s from {from}, slew {slew}: fine {fine}");
                }
            }
        }
    }

    #[test]
    fn alone_one_odd_measurement_ends_nothing() {
        // its clock off for one measurement, right again before the next
        for seed in 0..4 {
            let mut b = Alone::new(204.0, seed);
            let mut t = 0;
            while !matches!(b.h.watch(), Watch::Off(_)) {
                b.run(1.0, &|_| 0);
                t += 1;
                assert!(t < 60, "seed {seed}: not seen");
            }
            b.s.set_ppm(3.6);
            let mut fine = 0;
            for _ in 0..200 {
                b.run(1.0, &|_| 0);
                let w = b.h.watch();
                assert!(matches!(w, Watch::Unknown | Watch::Fine), "seed {seed}: {w:?}");
                fine += u32::from(w == Watch::Fine);
            }
            assert!(fine > 0, "seed {seed}");
        }
        // one of the host's clocks stepped: the other still says it is right
        for step in [-0.05, 0.05] {
            let mut b = Alone::new(3.6, 1);
            b.run(20.0, &|_| 0);
            b.raw_off = step;
            for _ in 0..200 {
                b.run(1.0, &|_| 0);
                let w = b.h.watch();
                assert!(matches!(w, Watch::Unknown | Watch::Fine), "{step}: {w:?}");
            }
        }
    }

    #[test]
    fn alone_a_silent_modem_is_noticed() {
        let mut b = Alone::new(3.6, 2);
        b.run(4.0, &|_| 0);
        b.lose = 1.0;
        b.run(2.0, &|_| 0);
        assert!(!b.h.placed());
        b.lose = 0.0;
        b.run(4.0, &|_| 0);
        alone_steady(&mut b, 5.0, "after it answers again");
    }

    #[test]
    fn alone_the_watchdog_places_again() {
        let mut b = Alone::new(3.6, 2);
        b.run(5.0, &|_| 0);
        b.modem_to(b.now + 1.6); // the host gone: IDLE after 1 s, unkeyed
        b.now += 1.6;
        assert!(!b.s.keyed());
        b.run(4.0, &|_| 0);
        assert!(b.h.placed() && b.s.keyups == 2, "key-ups {}", b.s.keyups);
        let (on, off) = (b.on, b.off);
        b.run(5.0, &|_| 0);
        assert!(b.on > on + 160 && b.off == off);
    }

    #[test]
    fn alone_a_bench_job_and_back() {
        let mut b = Alone::new(3.6, 2);
        b.run(5.0, &|_| 0);
        // the job has the modem 3 s: it unkeys it
        b.h.reset();
        send(&mut b.s, b.now, 0x1D, &[0]);
        for _ in 0..15 {
            b.modem_to(b.now + 0.2);
            b.now += 0.2;
            send(&mut b.s, b.now, 0x01, &[]);
        }
        b.inq.clear();
        assert!(!b.s.keyed() && b.h.feed(b.now) == 1);
        b.h.reset();
        b.run(4.0, &|_| 0);
        let (on, off) = (b.on, b.off);
        b.run(5.0, &|_| 0);
        assert!(b.h.placed() && b.on > on + 160 && b.off == off);
    }

    #[test]
    fn alone_the_inbound_is_placed_by_time_and_tag() {
        for ppm in [-20.0, 3.6] {
            let mut b = Alone::new(ppm, 3);
            b.read_s = 0.004;
            b.run(3.0, &|_| 0);
            let mut n = 0;
            let mut k = b.k_min + 6;
            while n < 300 {
                // an MS's timing: up to 1.5 ms off (its distance, its own clock)
                let dt = (b.rnd() - 0.3) * 0.0025;
                b.ms(k, dt);
                n += 1;
                k += [1, 2, 3][n % 3];
                while b.h.air(k).unwrap() - b.now > 0.12 {
                    b.run(0.005, &|_| 0);
                }
            }
            b.run(0.5, &|_| 0);
            assert_eq!(b.rx.len(), n);
            let bad: Vec<_> = b.rx.iter().filter(|x| x.0 != x.1).take(5).collect();
            assert!(bad.is_empty(), "{bad:?}");
            let st = b.h.stats();
            assert_eq!((st.rx_same, st.rx_other), (n as u32, 0), "{} {}", st.rx_delay_min, st.rx_delay_max);
        }
    }
}

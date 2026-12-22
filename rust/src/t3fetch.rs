// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A stock MMDVM modem's slot clock from its own GET_STATUS replies, no receiver (docs/spec/fw/tier3-hat.md 3.7).
//!
//! A reply gives each timeslot queue's free space, so how many of the bursts written the modem has taken. A burst
//! still queued in one reply and gone in the next was taken between the first poll's send and the second reply's
//! arrival, however late the host or the serial line ran: those are bounds, not estimates. The modem takes each slot's
//! burst a fixed time before it airs, so the bounds of a second of slots, moved onto one slot, overlap in a millisecond
//! or two: the slot clock. One poll is out at a time, so a reply is never read against another poll.
//!
//! No I/O, no allocation. Used by t3hat.rs.

use crate::t3hat::{absf, maxf, minf, round, SLOT_S};
use core::ffi::c_int;

const OBS: usize = 32; // the bounds the clock is read from: a second with both timeslots written
const LOCK: usize = 12; // enough of them to place on
const WIDE_S: f64 = 0.036; // bounds further apart than this say too little (a USB adapter's 16 ms timer makes 32)
const LOCK_S: f64 = 0.005; // the overlap's width to place on
const LOCK_SLOW_S: f64 = 0.02; // and with every bound in, where replies come late (that adapter)
const LATE_S: f64 = 0.001; // the modem takes a burst at most about this long after the overlap's start
pub const TOL_S: f64 = 0.002; // a slot taken this far outside its bounds isn't on the clock
const SER: usize = 16; // write times kept, per timeslot
const REPLY_S: f64 = 0.08; // a poll with no reply by then is given up
const QUIET_S: f64 = 0.02; // after one is, the next reply may be its own: dropped, and no poll for this long after
const POLL_S: f64 = 0.0025; // between polls while a fetch is due
const POLL_SLOW_S: f64 = 0.1; // and otherwise
const NEAR_BEFORE_S: f64 = 0.006; // a fetch is due from this long before it
const NEAR_AFTER_S: f64 = 0.008; // to this long after
const OFF_S: f64 = 15.0; // and roughly from this long
const PPM_S: f64 = 60.0; // the clock's error is told over at least this long

/// Bursts of one timeslot taken between two replies: serials after .0 up to .1, between the times lo and hi.
#[derive(Clone, Copy, Default)]
pub struct Taken {
    pub from: u32,
    pub to: u32,
    pub lo: f64,
    pub hi: f64,
}

pub struct Fetch {
    // per timeslot: bursts written, those known taken, those a DMR_ABORT emptied (up to that serial: not counted)
    wrote: [u32; 2],
    gone: [u32; 2],
    flushed: [u32; 2],
    t_wrote: [[f64; SER]; 2],
    empty: [c_int; 2], // the free space of an empty queue: the most seen
    // polls
    out: Option<(f64, [u32; 2])>, // the one out: its send time, the bursts written by then
    last_poll: f64,
    doubt: bool, // a poll was given up: whose the next reply is isn't known
    quiet: f64,  // no poll before this
    seen: f64, // the send time of the last poll answered
    // the bounds: slot, lo, hi
    obs: [(i64, f64, f64); OBS],
    n: usize,
    i: usize,
    ref_m: i64,
    ref_t: f64, // when the modem takes slot ref_m
    width: f64, // the overlap's
    start: Option<(i64, f64)>,
}

impl Fetch {
    pub const fn new() -> Fetch {
        Fetch {
            wrote: [0; 2],
            gone: [0; 2],
            flushed: [0; 2],
            t_wrote: [[f64::NEG_INFINITY; SER]; 2],
            empty: [0; 2],
            out: None,
            last_poll: f64::NEG_INFINITY,
            doubt: false,
            quiet: f64::NEG_INFINITY,
            seen: f64::NEG_INFINITY,
            obs: [(0, 0.0, 0.0); OBS],
            n: 0,
            i: 0,
            ref_m: 0,
            ref_t: 0.0,
            width: f64::INFINITY,
            start: None,
        }
    }

    /// Another owner had the modem: nothing it holds is ours.
    pub fn reset(&mut self) {
        let empty = self.empty;
        *self = Fetch::new();
        self.empty = empty;
    }

    /// The clock forgotten (a new key-up); the queues' counts hold.
    pub fn unlock(&mut self) {
        self.n = 0;
        self.i = 0;
        self.width = f64::INFINITY;
        self.start = None;
    }

    /// Whether to send GET_STATUS now; true counts it sent. near: a fetch is due about now, or the clock isn't known.
    pub fn poll(&mut self, now: f64) -> bool {
        if let Some((t, _)) = self.out {
            if now - t < REPLY_S {
                return false;
            }
            self.out = None;
            self.doubt = true;
        }
        if now < self.quiet {
            return false;
        }
        let near = !self.locked() || {
            let x = (now - self.ref_t) / SLOT_S;
            let off = now - (self.ref_t + round(x) as f64 * SLOT_S);
            off > -NEAR_BEFORE_S && off < NEAR_AFTER_S
        };
        if now - self.last_poll < if near { POLL_S } else { POLL_SLOW_S } {
            return false;
        }
        self.out = Some((now, self.wrote));
        self.last_poll = now;
        true
    }

    /// A burst written to timeslot ts (0, 1) at now; its serial.
    pub fn wrote(&mut self, ts: usize, now: f64) -> u32 {
        self.wrote[ts] += 1;
        self.t_wrote[ts][self.wrote[ts] as usize % SER] = now;
        self.wrote[ts]
    }

    /// A DMR_ABORT goes before ts's next write: what's queued is dropped, not aired.
    pub fn abort(&mut self, ts: usize) {
        self.flushed[ts] = self.wrote[ts];
    }

    /// Bursts of ts written and not known taken.
    pub fn queued(&self, ts: usize) -> u32 {
        self.wrote[ts] - self.gone[ts]
    }

    pub fn depth(&self, ts: usize, space: c_int) -> u32 {
        (self.empty[ts] - space).max(0) as u32
    }

    /// A GET_STATUS reply read at now: what each timeslot's queue gave up since the reply before.
    pub fn reply(&mut self, now: f64, space: [c_int; 2]) -> [Taken; 2] {
        let mut r = [Taken::default(); 2];
        for ts in 0..2 {
            self.empty[ts] = self.empty[ts].max(space[ts]);
        }
        let Some((sent, wrote)) = self.out.take() else { return r };
        if self.doubt {
            self.doubt = false;
            self.quiet = now + QUIET_S;
            return r;
        }
        for ts in 0..2 {
            let gone = wrote[ts].saturating_sub(self.depth(ts, space[ts]));
            if gone <= self.gone[ts] {
                continue;
            }
            // the newest taken wasn't before the last reply's poll was sent, nor before it was written
            let from = self.gone[ts].max(self.flushed[ts].min(gone));
            let first = (from + 1).min(gone).max(gone.saturating_sub(SER as u32 - 1));
            let t = self.t_wrote[ts][first as usize % SER];
            r[ts] = Taken { from, to: gone, lo: maxf(self.seen, t), hi: now };
            self.gone[ts] = gone;
        }
        self.seen = sent;
        r
    }

    pub fn locked(&self) -> bool {
        self.n >= LOCK && self.width < LOCK_S || self.n == OBS && self.width < LOCK_SLOW_S
    }

    /// When the modem takes slot m.
    pub fn at(&self, m: i64) -> f64 {
        self.ref_t + (m - self.ref_m) as f64 * SLOT_S
    }

    /// The slot of timeslot ts nearest t.
    pub fn nearest(&self, ts: usize, t: f64) -> i64 {
        let x = self.ref_m + round((t - self.ref_t) / SLOT_S);
        if x.rem_euclid(2) == ts as i64 {
            x
        } else if t > self.at(x) {
            x + 1
        } else {
            x - 1
        }
    }

    /// One burst of ts taken between lo and hi: onto the clock. False: it doesn't fit there. first: the slot number
    /// the clock starts at when it has none.
    pub fn observe(&mut self, ts: usize, lo: f64, hi: f64, first: i64) -> bool {
        if hi - lo > WIDE_S {
            // too little to go on, but one of its slots is in there while the clock holds
            if !self.locked() {
                return true;
            }
            let m = self.nearest(ts, lo - TOL_S);
            let m = if self.at(m) < lo - TOL_S { m + 2 } else { m };
            return self.at(m) <= hi + TOL_S;
        }
        let mid = (lo + hi) / 2.0;
        let m = if self.n == 0 {
            self.ref_m = first + i64::from(first.rem_euclid(2) != ts as i64);
            self.ref_t = mid;
            self.ref_m
        } else {
            let m = self.nearest(ts, mid);
            // before it's known well, half its own width more
            let tol = TOL_S + if self.locked() { 0.0 } else { WIDE_S / 2.0 };
            let t = self.at(m);
            if t < lo - tol || t > hi + tol {
                return false;
            }
            m
        };
        self.obs[self.i] = (m, lo, hi);
        self.i = (self.i + 1) % OBS;
        self.n = (self.n + 1).min(OBS);
        let newest = self.obs[..self.n].iter().fold(m, |a, o| a.max(o.0));
        let (mut l, mut h) = (f64::NEG_INFINITY, f64::INFINITY);
        for o in &self.obs[..self.n] {
            let d = (newest - o.0) as f64 * SLOT_S;
            l = maxf(l, o.1 + d);
            h = minf(h, o.2 + d);
        }
        self.ref_m = newest;
        // a poll gets to the modem at once, its reply may come late: near the start when they're far apart
        self.ref_t = l + minf((h - l) / 2.0, LATE_S);
        self.width = absf(h - l);
        if self.start.is_none() && self.n == OBS {
            self.start = Some((self.ref_m, self.ref_t));
        }
        true
    }

    /// The modem's slot clock against the host's (+: its slots shorter), once a minute of it has gone by.
    pub fn ppm(&self) -> Option<f64> {
        let (m, t) = self.start?;
        let (n, s) = ((self.ref_m - m) as f64 * SLOT_S, self.ref_t - t);
        if s < PPM_S {
            return None;
        }
        Some((n / s - 1.0) * 1e6)
    }

    /// The same as soon as it can be told, with how far off the bounds leave it (both ppm).
    pub fn clock_off(&self) -> Option<(f64, f64)> {
        let (m, t) = self.start?;
        let s = self.ref_t - t;
        if s < OFF_S || !self.locked() {
            return None;
        }
        Some((((self.ref_m - m) as f64 * SLOT_S / s - 1.0) * 1e6, 2.0 * maxf(self.width, LATE_S) / s * 1e6))
    }

    pub fn slot(&self) -> (i64, f64) {
        (self.ref_m, self.ref_t)
    }
    pub fn width(&self) -> f64 {
        self.width
    }
}

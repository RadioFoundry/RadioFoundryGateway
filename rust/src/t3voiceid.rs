// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The voice CW ID (docs/spec/fw/tier3.md section 3.25): each carrier's station identification as Morse in AMBE+2
//! frames, in a DMR group call on one of its free payload slots. No grant goes out, so no MS follows it, and the TSCC
//! never stops. This file has when each carrier identifies (a child module of t3site: it works on the site's own
//! state) and the Morse; t3unit.rs makes the bursts.
//!
//! A carrier owes an ID once it has sent since its last one. An ID must not run into a call, so it goes in the first
//! free slot from `every` less the longest call before it is due: whatever call starts in that time ends before then.
//! The TSCC's sleep ends a transmission and settles what is owed: an ID whose last went `cwid_sleep_s` ago goes first,
//! and a newer last ID covers the end. A sleeping TSCC's carrier keyed for the other carriers (an SDR's) owes again.

use super::*;

/// EV_VOICE_ID's op
pub const VID_START: u8 = 1; // key the ID on ch: src, dst
pub const VID_END: u8 = 2; // its time is up: the channel is the site's again
pub const VID_CUT: u8 = 3; // stop it now: an emergency waits, or it was turned off

pub const VID_TEXT: usize = 12; // the longest text
pub const VID_TG: u32 = 9_999_999;
pub const VID_SLEEP_S: u32 = 300; // cwid_sleep_s's default

/// The bursts around the Morse: idles while a carrier keys up, voice LC headers, and the terminator.
pub const VID_IDLES: usize = 4;
pub const VID_HEADERS: usize = 2;
/// Silent bursts before the Morse: a superframe, for a receiver's vocoder to open.
pub const VID_LEAD: usize = 6;

/// Slots after the last burst before the channel is free again: what the radio layer still holds.
const TAIL_K: i64 = 12;
/// The first ID after a start, and another try after one that was cut or didn't all go out.
const START_K: i64 = 5 * SECOND_K;
const RETRY_K: i64 = 10 * SECOND_K;
/// None this soon after the TSCC woke: the MS that woke it is answered first.
const WAKE_K: i64 = 10 * SECOND_K;
const SECOND_K: i64 = 33; // 30 ms slots, a little under a second

/// A character's Morse, first element first ('.' and '-'); None: not one an ID may have.
fn morse(c: u8) -> Option<&'static [u8]> {
    const LETTERS: [&[u8]; 26] = [
        b".-", b"-...", b"-.-.", b"-..", b".", b"..-.", b"--.", b"....", b"..", b".---", b"-.-", b".-..", b"--",
        b"-.", b"---", b".--.", b"--.-", b".-.", b"...", b"-", b"..-", b"...-", b".--", b"-..-", b"-.--", b"--..",
    ];
    const DIGITS: [&[u8]; 10] = [
        b"-----", b".----", b"..---", b"...--", b"....-", b".....", b"-....", b"--...", b"---..", b"----.",
    ];
    match c {
        b'A'..=b'Z' => Some(LETTERS[usize::from(c - b'A')]),
        b'0'..=b'9' => Some(DIGITS[usize::from(c - b'0')]),
        b'/' => Some(b"-..-."),
        b'-' => Some(b"-....-"),
        _ => None,
    }
}

/// The text in a NUL-ended field.
pub fn vid_text(field: &[u8]) -> &[u8] {
    &field[..field.iter().position(|&c| c == 0).unwrap_or(field.len())]
}

/// Whether text can be an ID: 1 to VID_TEXT upper-case letters, digits, '/' and '-'.
pub fn vid_text_ok(text: &[u8]) -> bool {
    (1..=VID_TEXT).contains(&text.len()) && text.iter().all(|&c| morse(c).is_some())
}

/// The text's elements in time: f(units, key down) for each mark and the space after it (a dit 1 unit, a dah 3, 1
/// between a character's elements, 3 between characters).
fn elements(text: &[u8], mut f: impl FnMut(usize, bool)) {
    for (i, m) in text.iter().filter_map(|&c| morse(c)).enumerate() {
        if i > 0 {
            f(3, false);
        }
        for (j, &e) in m.iter().enumerate() {
            if j > 0 {
                f(1, false);
            }
            f(if e == b'-' { 3 } else { 1 }, true);
        }
    }
}

/// The key in unit n of the text. A unit is one voice burst, 60 ms: 20 words a minute.
pub fn vid_key(text: &[u8], n: usize) -> bool {
    let (mut at, mut down) = (0, false);
    elements(text, |units, key| {
        down |= key && (at..at + units).contains(&n);
        at += units;
    });
    down
}

/// The ID's voice bursts: the lead, the Morse and silence to the end of the superframe (at least one burst).
pub fn vid_voice(text: &[u8]) -> usize {
    let mut units = 0;
    elements(text, |n, _| units += n);
    (VID_LEAD + units + 1).div_ceil(6) * 6
}

/// All its bursts, one in each of the channel's slots.
pub fn vid_bursts(text: &[u8]) -> usize {
    VID_IDLES + VID_HEADERS + vid_voice(text) + 1
}

#[derive(Clone, Copy, Default)]
struct CarrierId {
    known: bool,    // due_k holds
    sent: bool,     // the carrier has sent since its last ID
    on: bool,       // the ID is on the air, on channel ch until end_k
    late: bool,     // said it is late
    pre: bool,      // it goes before the TSCC hibernates, which waits for it
    tried: bool,    // and went, or was cut: once until the TSCC hears an MS or sleeps
    retry: bool,    // the last was cut or not all sent: it goes again
    none_yet: bool, // no ID since the start: last_k is the start, and no ID covers a sleep
    covered: bool,  // the transmission's end, no debt: the TSCC's bursts after the ID before the sleep, and after
                    // the sleep the calls' clears still going
    ch: u8,
    start_k: i64,
    end_k: i64,
    last_k: i64,  // the last ID's start
    prev_k: i64,  // and the one before, with prev_none: the last again if it wasn't all sent (vid_again)
    prev_none: bool,
    due_k: i64,   // the first free slot from here takes the ID
    keyed_k: i64, // the last slot the radio layer sent (vid_sent)
}

#[derive(Clone, Copy, Default)]
pub(super) struct VidState {
    car: [CarrierId; CARRIERS],
}

impl Site {
    fn vid_on(&self) -> bool {
        self.cfg.voice_id[0] != 0
    }

    /// Slots from one ID's start to when the next takes a free slot: cwid_every_s less cwid_early_s.
    fn vid_wait_k(&self) -> i64 {
        i64::from(self.cfg.voice_id_every_s.saturating_sub(self.cfg.voice_id_early_s)) * 1000 / 30
    }

    fn emergency_waits(&self) -> bool {
        self.pend.iter().any(|p| p.used && p.state == P_QUEUED && p.svc & SO_EMERGENCY != 0)
            || self.net.iter().any(|n| n.used && n.emergency)
    }

    /// Whether channel ch is kept from calls: it carries an ID, or its carrier's is due and takes it next.
    pub(super) fn vid_holds(&self, ch: usize) -> bool {
        let v = &self.vid.car[ch / 2];
        if v.on {
            return usize::from(v.ch) == ch;
        }
        self.vid_on()
            && v.known
            && v.sent
            && self.k >= v.due_k
            && self.vid_keyed(ch / 2)
            && !self.about_to_hibernate()
            && !self.vid.car.iter().any(|v| v.on)
            && !self.emergency_waits()
    }

    fn vid_stop(&mut self, c: usize, op: u8) {
        let k = self.k;
        let wait = self.vid_wait_k();
        let v = &mut self.vid.car[c];
        let next = if op == VID_END { v.start_k + wait } else { k + RETRY_K };
        v.on = false;
        v.due_k = next;
        if op == VID_END {
            (v.prev_k, v.prev_none) = (v.last_k, v.none_yet);
            (v.sent, v.late, v.last_k, v.none_yet) = (false, false, v.start_k, false);
            v.covered = v.pre;
        }
        v.retry = op != VID_END;
        v.tried |= v.pre;
        v.pre = false; // cut: the sleep goes on without it, and the ID at its time
        let ch = v.ch;
        self.ev(Event { r#type: EV_VOICE_ID, ch, op, ..Default::default() });
    }

    /// The radio layer didn't send all of carrier c's last ID (its transmitter wasn't up): again soon.
    pub fn vid_again(&mut self, ch: usize) {
        if let Some(v) = self.vid.car.get_mut(ch / 2) {
            (v.sent, v.retry, v.covered) = (true, true, false);
            (v.last_k, v.none_yet) = (v.prev_k, v.prev_none); // not an ID
            v.due_k = self.k + RETRY_K;
        }
    }

    /// The radio layer sent a slot of carrier c: with no call on it too, for a transmitter that stays keyed.
    pub fn vid_sent(&mut self, c: usize) {
        let k = self.k;
        if let Some(v) = self.vid.car.get_mut(c) {
            v.sent |= !v.on && !v.covered;
            v.keyed_k = k;
        }
    }

    /// Whether carrier c is up for an ID: a sleeping TSCC's carrier only while the radio layer keeps it keyed. Keyed
    /// from cold for the ID alone, a front end that places its slots anew would lose its start.
    fn vid_keyed(&self, c: usize) -> bool {
        c != self.tscc_carrier || !self.tscc_asleep() || self.k - self.vid.car[c].keyed_k <= 2
    }

    /// Per slot: which carrier's ID starts, ends or is cut.
    pub(super) fn vid_tick(&mut self) {
        let k = self.k;
        let every_k = i64::from(self.cfg.voice_id_every_s) * 1000 / 30;
        let mut freed = false;
        for c in 0..CARRIERS {
            let there = c < usize::from(self.cfg.ncarriers) && self.cfg.carriers[c].enabled != 0;
            let uses = |u: &[u8]| (2 * c..2 * c + 2).any(|i| u.contains(&self.chans[i].r#use));
            let (calls, live) = (uses(&[USE_CALL, USE_HANG, USE_CLEAR]), uses(&[USE_CALL, USE_HANG]));
            let asleep = self.tscc_asleep();
            let tscc = c == self.tscc_carrier && !asleep; // asleep, the TSCC sends nothing
            let v = self.vid.car[c];
            if v.on {
                let op = if !self.vid_on() || !there || self.emergency_waits() {
                    VID_CUT
                } else if k >= v.end_k || k < v.start_k {
                    VID_END // or the slot clock stepped back
                } else {
                    continue;
                };
                self.vid_stop(c, op);
                freed = true;
                continue;
            }
            if !self.vid_on() || !there {
                self.vid.car[c] = CarrierId::default();
                continue;
            }
            let v = &mut self.vid.car[c];
            v.covered &= !live && !(asleep && !calls); // a new call, or the last clear over
            v.sent |= (calls || tscc) && !v.covered;
            if !v.known || v.due_k - k > every_k || k < v.last_k {
                // the start, or the slot clock stepped back
                let (sent, due_k) = (v.sent, k + START_K);
                *v = CarrierId { known: true, sent, none_yet: true, last_k: k, due_k, ..Default::default() };
            }
        }
        // one at a time, the one due first
        // not while the TSCC's notices go: it would sleep in the middle (an owed one went before them)
        let waits = self.emergency_waits() || self.about_to_hibernate();
        if self.vid_on() && !self.vid.car.iter().any(|v| v.on) && !waits {
            let first = (0..CARRIERS)
                .filter(|&c| self.vid.car[c].known && self.vid.car[c].sent && k >= self.vid.car[c].due_k)
                .filter(|&c| self.vid_keyed(c))
                .filter_map(|c| self.vid_slot(c).map(|ch| (self.vid.car[c].due_k, c, ch)))
                .min();
            if let Some((_, c, ch)) = first {
                let slots = 2 * vid_bursts(vid_text(&self.cfg.voice_id)) as i64 + TAIL_K;
                let v = &mut self.vid.car[c];
                (v.on, v.ch, v.start_k, v.end_k) = (true, ch as u8, k, k + slots);
                let (src, dst) = (self.cfg.voice_id_src, self.cfg.voice_id_tg);
                self.ev(Event { r#type: EV_VOICE_ID, ch: ch as u8, op: VID_START, src, dst, ..Default::default() });
                freed = true; // the calls it kept off the carrier's other slot
            }
        }
        let on = self.vid.car.iter().any(|v| v.on); // another carrier's, a few seconds: not late yet
        for c in 0..CARRIERS {
            let v = &mut self.vid.car[c];
            if v.known && v.sent && !on && !v.late && k - v.last_k > every_k {
                v.late = true;
                self.log(format_args!("voice ID late on carrier {}: no free slot", c + 1));
            }
        }
        if freed {
            self.serve_queue();
            self.pd_serve();
        }
    }

    /// The TSCC would hibernate now: true while it waits for an ID first. Each carrier that owes one and last
    /// identified cwid_sleep_s ago (or never) sends it now, one at a time.
    pub(super) fn vid_before_sleep(&mut self) -> bool {
        if !self.vid_on() {
            return false;
        }
        let (k, sleep_k) = (self.k, i64::from(self.cfg.voice_id_sleep_s) * 1000 / 30);
        let mut wait = false;
        for v in self.vid.car.iter_mut() {
            if v.on || v.pre {
                wait = true;
            } else if v.known && v.sent && !v.covered && !v.tried && (v.none_yet || k - v.last_k >= sleep_k) {
                (v.pre, v.due_k) = (true, v.due_k.min(k));
                wait = true;
            }
        }
        wait
    }

    /// The TSCC hibernates: the transmission ended, with an ID just before or a newer one than cwid_sleep_s. Nothing
    /// is owed but an ID to send again (vid_again), and what a carrier still keyed sends from here.
    pub(super) fn vid_asleep(&mut self) {
        for v in self.vid.car.iter_mut() {
            v.sent &= v.retry;
            (v.pre, v.tried, v.covered) = (false, false, !v.retry);
        }
    }

    /// The TSCC heard an MS: it stays awake for more, which an ID before its sleep no longer covers. Woken (woke),
    /// no ID for a while: the MS that woke it goes first.
    pub(super) fn vid_heard(&mut self, woke: bool) {
        let k = self.k;
        for v in self.vid.car.iter_mut() {
            (v.tried, v.covered) = (false, false);
            if woke && v.known {
                v.due_k = v.due_k.max(k + WAKE_K);
            }
        }
    }

    /// A free payload slot of carrier c: the one beside a slot in use when there is one, the carrier up already.
    fn vid_slot(&self, c: usize) -> Option<usize> {
        (2 * c..2 * c + 2)
            .filter(|&i| self.chans[i].r#use == USE_IDLE)
            .min_by_key(|&i| (self.chans[i ^ 1].r#use == USE_IDLE, i))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keying() {
        let units = |t: &[u8]| {
            let mut n = 0;
            elements(t, |u, _| n += u);
            n
        };
        assert_eq!(units(b"PARIS"), 43, "50 less the word space");
        let keyed: std::string::String =
            (0..units(b"AN/")).map(|n| if vid_key(b"AN/", n) { '=' } else { '.' }).collect();
        assert_eq!(keyed, "=.===...===.=...===.=.=.===.=");
        assert!(!vid_key(b"AN/", 29));
        for t in [&b"E"[..], b"W1AW", b"000000000000"] {
            assert_eq!(vid_voice(t) % 6, 0, "whole superframes");
            assert!(vid_voice(t) > VID_LEAD + units(t), "silence last");
        }
        assert!(vid_text_ok(b"VE3/W1AW-1") && !vid_text_ok(b"") && !vid_text_ok(b"w1aw") && !vid_text_ok(b"W1 AW"));
        assert!(!vid_text_ok(b"0000000000000"));
    }
}

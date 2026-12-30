// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Emergency pre-emption (docs/spec/fw/tier3.md section 3.9): ETSI TS 102 361-4 6.4.14.3.1, "Emergency
//! Pre-emption MS De-key". When an emergency call waits in the queue and no payload channel is free or coming free,
//! the TS may clear a non-emergency call. If a party is transmitting, the TS first sends it the Reverse Channel
//! "cease transmission" command (RC info 0100b, table 6.32) on the alternate slot of its carrier (361-1 5.1.5);
//! the MS finishes its superframe, sends a terminator and stops (6.4.15). When the inbound stops, P_CLEAR goes out
//! on the payload channel and the freed channel goes to the emergency call (the queue serves emergencies first).
//! A talker that doesn't cease in DEKEY_MS (an MS without the RC, 6.4.14.0) gets P_CLEAR over it, but the channel
//! stays out of use, still sending P_CLEAR, until its inbound stops: the emergency call is connected there only
//! "following the cessation of inbound PDUs". Meanwhile another call may be pre-empted for it.
//! A child module of t3site: it works on the site's own state.

use super::*;
use crate::t3rc::RC_CEASE;

/// ChOut.rc: an RC PDU is to be sent (the low 4 bits are the RC info).
pub const RC_SEND: u8 = 0x10;
/// The longest wait for a talker told to cease before the channel is cleared over it.
pub(super) const DEKEY_MS: i64 = 3000;
/// 361-1 5.1.5.1: repeated RC messages no sooner than 360 ms apart.
const RC_EVERY_MS: i64 = 360;
/// A held channel's inbound is quiet after this long without voice (the radio layer reports a talker once a
/// superframe, 360 ms).
const HELD_QUIET_MS: i64 = 1000;
/// The longest a channel is held for a talker that won't stop.
const HELD_MAX_MS: i64 = 60_000;

impl Site {
    /// Whether a request with these service options may pre-empt (and so isn't refused for a full queue).
    pub(super) fn preempts(&self, svc: u8) -> bool {
        self.cfg.preempt != 0 && svc & SO_EMERGENCY != 0
    }

    /// An emergency request for a talkgroup whose call is open: the call becomes an emergency call and its grants
    /// carry the Emergency flag. Its call timer stays the one it started with: an MS fixes its timer at its grant,
    /// and one already in the call takes the emergency grant as the same call (6.6.2.3.2.4), so the parties' timers
    /// and the site's end together; a late entrant gets the time left (6.6.2.4.2).
    pub(super) fn emergency_upgrade(&mut self, ch: usize) {
        let c = &mut self.chans[ch];
        if c.flags & F_EMERGENCY == 0 {
            c.flags |= F_EMERGENCY;
            c.preempt = false;
            // a late entrant on a plain Late_Entry grant now fixes T_EMERG_TIMER from its grant: the call ends no
            // later, so it never outlasts that MS's timer (its P_MAINT would end the call for all)
            if self.cfg.emergency_call_ms > 0 {
                c.call_end_ms = c.call_end_ms.min(self.now + i64::from(self.cfg.emergency_call_ms));
            }
        }
    }

    /// The call to clear for an emergency: not an emergency itself, not already going. A call in hang time
    /// first (nobody to de-key), then one whose talker can hear the RC on a payload slot (not the TSCC's), then
    /// the oldest.
    /// skip_tscc: the call on the TSCC's own slot isn't one: what waits may not take that slot (net_channel).
    fn victim(&self, skip_tscc: bool) -> Option<usize> {
        let tscc = self.tscc_carrier * 2;
        (0..CHANNELS)
            .filter(|&i| {
                let c = &self.chans[i];
                Self::live(c) && !c.preempt && c.flags & F_EMERGENCY == 0 && !(skip_tscc && i == tscc)
            })
            .min_by_key(|&i| {
                let c = &self.chans[i];
                let rf_talker = c.talking && !c.talking_net;
                (rf_talker, rf_talker && i ^ 1 == tscc, c.since_ms)
            })
    }

    /// Whether a waiting emergency has no channel it may take: Some(true) when only BrandMeister ones (no TSCC slot
    /// for them without composite_bm: pre-empting the call there frees nothing they may use), Some(false) when
    /// another; None when each has one.
    fn emergency_blocked(&self) -> Option<bool> {
        let free = self.free_channel().is_none();
        let open = self.pend.iter().any(|p| p.used && p.state == P_QUEUED && p.svc & SO_EMERGENCY != 0)
            || self.net.iter().any(|n| n.used && n.emergency && !(n.bm && self.cfg.composite_bm == 0));
        if open && free {
            return Some(false);
        }
        let bm = self.net.iter().any(|n| n.used && n.emergency && n.bm && self.cfg.composite_bm == 0);
        (bm && self.net_channel(true).is_none()).then_some(true)
    }

    /// Per slot, before the TSCC's block: starts pre-emptions the queued emergencies need and drives those under
    /// way. True when this slot's TSCC block gives way to an RC burst (the talker is on the TSCC carrier's other
    /// slot, so the TSCC's outbound is its alternate slot): the slot then carries an idle burst with the RC.
    pub(super) fn preempt_tick(&mut self, out: &mut SlotOut) -> bool {
        if self.cfg.preempt == 0 || self.withdrawn {
            return false;
        }
        let waiting = self.pend.iter().filter(|p| p.used && p.state == P_QUEUED && p.svc & SO_EMERGENCY != 0).count()
            + self.net.iter().filter(|n| n.used && n.emergency).count();
        let going = (0..CHANNELS).filter(|&i| self.clearing_soon(i) || (self.chans[i].preempt && Self::live(&self.chans[i]))).count();
        if waiting == 0 {
            for c in self.chans.iter_mut().filter(|c| c.preempt && Self::live(c)) {
                c.preempt = false; // nothing waits any more: the call goes on
            }
        } else if let Some(skip_tscc) = if waiting > going { self.emergency_blocked() } else { None } {
            if let Some(ch) = self.victim(skip_tscc) {
                let now = self.now;
                let c = &mut self.chans[ch];
                c.preempt = true;
                c.preempt_until_ms = now + DEKEY_MS;
                c.rc_next_ms = now;
                let (src, dst) = (c.src, c.dst);
                self.log(format_args!("pre-empting {} -> {} on channel {}: an emergency waits", src, dst, ch));
            }
        }
        let now = self.now;
        let mut rc_on_tscc = false;
        for ch in 0..CHANNELS {
            let c = self.chans[ch];
            if !c.preempt || !Self::live(&c) {
                continue;
            }
            if !c.talking || c.talking_net || now >= c.preempt_until_ms || c.kind == KIND_DUPLEX {
                // nobody on RF to de-key, the talker stopped, or it didn't in time (or a duplex call, whose
                // parties don't listen on the other slot): P_CLEAR now
                let keyed = c.talking && !c.talking_net;
                self.clear(ch, CLOSE_PREEMPT);
                if keyed {
                    let c = &mut self.chans[ch];
                    c.held = true;
                    c.preempt_until_ms = now + HELD_MAX_MS;
                    self.log(format_args!("channel {} held: its talker didn't cease", ch));
                }
                continue;
            }
            rc_on_tscc |= self.send_rc(ch, out);
        }
        rc_on_tscc
    }

    /// A held channel (cleared over a talker that didn't cease) still hears that talker: P_CLEAR goes on.
    pub(super) fn still_keyed(&self, ch: usize) -> bool {
        let c = &self.chans[ch];
        c.held && self.now - c.last_voice_ms < HELD_QUIET_MS && self.now < c.preempt_until_ms
    }

    /// Inbound voice on a held channel: the talker is still there, or (terminator, lost) gone.
    pub(super) fn held_voice(&mut self, ch: usize, what: u8) {
        let now = self.now;
        let c = &mut self.chans[ch];
        c.last_voice_ms = if matches!(what, VOICE_HEADER | VOICE_FRAME) { now } else { i64::MIN / 2 };
    }

    /// The RC cease command for channel ch's talker, on its carrier's other slot when that slot is this one and
    /// the last went RC_EVERY_MS ago or more. True when that slot is the TSCC's (its block gives way).
    pub(super) fn send_rc(&mut self, ch: usize, out: &mut SlotOut) -> bool {
        let (now, lcn, tscc) = (self.now, (self.k & 1) as usize, self.tscc_carrier * 2);
        let alt = ch ^ 1;
        if alt & 1 != lcn || now < self.chans[ch].rc_next_ms {
            return false;
        }
        out.ch[alt].rc = RC_SEND | RC_CEASE;
        self.chans[ch].rc_next_ms = now + RC_EVERY_MS;
        alt == tscc && !self.tscc_payload() // a composite TSCC's call: its payload path
    }
}

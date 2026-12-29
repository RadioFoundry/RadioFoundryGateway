// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Telephone interconnect calls (docs/spec/fw/tier3.md 3.23): voice calls between an MS and the PSTN gateway
//! (PSTNI, 361-4 table A.8), which the site's application bridges to a telephone line (a SIP server in rdofradio).
//! A child module of t3site: it works on the site's own state.
//!
//! An MS dials (6.6.2.1.2, figures 6.44, 6.47-6.50): C_RAND Service_Kind 0000b to PSTNI, Proxy Flag 0 for 1 to 20
//! digits or 1 for 21 to 44; the C_AHOY from PSTNI (table 6.41) asks for the digits, which the MS uploads in a UDT
//! (C_UDTHU, UDT_Format BCD, target PSTNI, table 6.35). The site passes them on (EV_PHONE PH_DIAL) and waits for the
//! line: C_WACKD meanwhile, C_ACKD(MS_Alerting) once it rings (local ringing, figure 6.49), the PV_GRANT (target
//! PSTNI, source the MS, table 7.9) once it answers (6.6.2.1.5), or a C_NACKD.
//!
//! A call from the line (6.6.1.4.1.2): the application names the MS; the site runs the availability check from
//! PSTNI (C_AHOY, OACSU or FOACSU as set) and grants the MS a PV_GRANT from PSTNI (target the MS).
//!
//! The call runs on one payload channel, half duplex: the line's voice plays on the outbound whenever the MS isn't
//! transmitting (the radio layer's rule: RF beats the network). No hang time ends it: either party hangs up (the MS's
//! P_MAINT DISCON, the line's end), or the line call timer (T_MS-LINE_TIMER) runs out.

use super::*;
use crate::t3udt::Blocks;

/// EV_PHONE: a phone call's news for the application: op PH_*, ref the call, ch its channel (PH_CONNECT, PH_END),
/// src and dst, reason (the air reason) and why (WHY_*; CLOSE_* for PH_END), text the digits (PH_DIAL).
pub const EV_PHONE: u8 = 23;
/// An MS dialed: src the MS, text the digits (NUL terminated).
pub const PH_DIAL: u8 = 1;
/// The call is on payload channel ch: src and dst as granted (src PSTNI for a call from the line).
pub const PH_CONNECT: u8 = 2;
/// A call from the line: the called MS alerts (FOACSU).
pub const PH_ALERTING: u8 = 3;
/// The call won't go on: reason the air reason, why WHY_*.
pub const PH_FAILED: u8 = 4;
/// The call's channel closed: why CLOSE_*.
pub const PH_END: u8 = 5;
/// The MS gave up before the call was answered (Cancel, 6.6.1.2.1).
pub const PH_CANCEL: u8 = 6;

// The line's news (rdof_t3_phone_progress)
pub const LINE_RINGING: u8 = 1;
pub const LINE_ANSWERED: u8 = 2;
pub const LINE_REJECTED: u8 = 3;

/// Digits a dial string holds at most (Proxy Flag 1: 21 to 44, 6.6.2.1.2).
pub const DIGITS_MAX: usize = 44;

/// The phone part of the site's state (all zero: no line).
#[derive(Clone, Copy, Default)]
pub(super) struct PhoneState {
    pub(super) line_calls: u8, // calls the line can carry at once (the application says; 0: it's down)
    pub(super) calls: u32,
    pub(super) refused: u32,
}

/// Digits as BCD (table 7.46) in the fewest UDT blocks, filled with DigitNULL, and the Pad_Nibble (table B.3). None:
/// a character other than a digit, * or #, or more than 44.
pub fn bcd_blocks(digits: &[u8]) -> Option<(Blocks, u8)> {
    if digits.is_empty() || digits.len() > DIGITS_MAX {
        return None;
    }
    let n = if digits.len() <= 20 { 1 } else { 2 };
    let mut flat = [0xFFu8; 22];
    for (i, &c) in digits.iter().enumerate() {
        let v = match c {
            b'0'..=b'9' => c - b'0',
            b'*' => 10,
            b'#' => 11,
            _ => return None,
        };
        let o = &mut flat[i / 2];
        *o = if i % 2 == 0 { v << 4 | (*o & 0x0F) } else { (*o & 0xF0) | v };
    }
    let len = crate::t3udt::user_len(n);
    let b = Blocks::of(&flat[..len], n)?;
    Some((b, (2 * len - digits.len()) as u8))
}

/// The digits of a BCD upload (octets with pad nibbles pad) into out: how many. It stops at the first DigitNULL; a
/// reserved code makes it no digit string (None).
pub fn bcd_digits(data: &[u8], pad: u8, out: &mut [u8; DIGITS_MAX]) -> Option<usize> {
    let total = (2 * data.len()).saturating_sub(usize::from(pad)).min(DIGITS_MAX);
    let mut n = 0;
    for i in 0..total {
        let v = if i % 2 == 0 { data[i / 2] >> 4 } else { data[i / 2] & 0x0F };
        out[n] = match v {
            0..=9 => b'0' + v,
            10 => b'*',
            11 => b'#',
            15 => break,
            _ => return None,
        };
        n += 1;
    }
    Some(n)
}

impl Site {
    /// A phone event, its channel (ch, for PH_CONNECT and PH_END) in it: with the ring full it's lost whole, never
    /// another event's channel changed.
    fn phone_ev(&mut self, op: u8, r#ref: u32, src: u32, dst: u32, reason: u8, why: u8, ch: usize) {
        self.ev(Event { r#type: EV_PHONE, op, r#ref, src, dst, reason, why, ch: ch as u8, ..Default::default() });
    }

    /// The application's line: how many calls it can carry at once now (0: down: not registered, or its vocoder
    /// not answering).
    pub fn phone_ready(&mut self, calls: u8) {
        if self.phone.line_calls != calls {
            match calls {
                0 => self.log(format_args!("phone: the line is down")),
                1 => self.log(format_args!("phone: the line is up")),
                n => self.log(format_args!("phone: the line is up, {n} calls at once")),
            }
        }
        self.phone.line_calls = calls;
    }

    /// The phone call channel ch carries (its ref), 0 none.
    pub fn phone_on(&self, ch: c_int) -> u32 {
        let c = usize::try_from(ch).ok().and_then(|ch| self.chans.get(ch));
        c.filter(|c| Self::live(c)).map_or(0, |c| c.phone)
    }

    /// Phone calls in hand: set up or on a channel.
    fn phone_calls(&self) -> usize {
        self.pend.iter().filter(|p| p.used && p.phone != 0).count()
            + self.chans.iter().filter(|c| Self::live(c) && c.phone != 0).count()
    }

    /// C_RAND Service_Kind 0000b to PSTNI (6.6.2.1.2): the multi-part setup, the digits asked for first.
    pub(super) fn phone_rand(&mut self, r: &Rand) {
        let ms = r.source;
        if let Some(i) = self.pend.iter().position(|p| p.used && p.caller_local && p.caller == ms && p.phone != 0) {
            // a repeat while the call is set up: its upload asked for again, or its progress said again
            let state = self.pend[i].state;
            match state {
                P_DIAL if self.sd_again(sdata::SD_DIAL, ms) => {}
                P_ALERTING => self.ack(R_MS_ALERTING, ms, PSTNI),
                P_QUEUED => self.ack(R_QUEUED, ms, PSTNI),
                _ => self.ack(R_WAIT, ms, PSTNI),
            }
            return;
        }
        if let Some(ch) = self.private_channel(ms, PSTNI) {
            self.log(format_args!("phone: {ms} asks again: granted back to its call"));
            self.regrant(ch, ms); // its call is on a channel already
            return;
        }
        if self.cfg.phone == 0 {
            self.log(format_args!("phone: {ms} dialed: no phone gateway at this site"));
            self.phone.refused += 1;
            self.refuse(R_NOT_SUPPORTED, ms, PSTNI);
            return;
        }
        let Some(prio) = self.admit(r) else { return };
        if self.phone.line_calls == 0 {
            self.log(format_args!("phone: {ms} dialed: the line is down"));
            self.phone.refused += 1;
            self.refuse(crate::t3udt::R_TRANSIENT_SYS_REFUSED, ms, PSTNI);
            return;
        }
        if self.ms_busy(ms) {
            self.refuse(R_CALLED_PARTY_BUSY, ms, PSTNI);
            return;
        }
        if self.phone_calls() >= usize::from(self.phone.line_calls) {
            // every call the line carries is in use: refused before the digits are uploaded
            self.log(format_args!("phone: {ms} dialed: the line is in use"));
            self.phone.refused += 1;
            self.refuse(R_SYSBUSY, ms, PSTNI);
            return;
        }
        let Some(i) = self.free_pend() else {
            self.refuse(R_SYSBUSY, ms, PSTNI);
            return;
        };
        // Proxy Flag: one appended UDT for 1 to 20 digits, two for 21 to 44 (table 6.40)
        if !self.sd_dial_new(ms, r.service_options, if r.proxy { 2 } else { 1 }) {
            self.refuse(R_SYSBUSY, ms, PSTNI);
            return;
        }
        let r#ref = self.new_stream();
        self.pend[i] = Pend {
            used: true,
            kind: KIND_PRIVATE,
            state: P_DIAL,
            svc: r.service_options & !SO_SUPED,
            prio,
            caller_local: true,
            caller: ms,
            called: PSTNI,
            phone: r#ref,
            since_ms: self.now,
            deadline_ms: self.now + 3 * self.cfg.tnp_ms as i64,
            next_ack_ms: self.now + WACK_EVERY_MS,
            ..Default::default()
        };
        self.log(format_args!("phone: {ms} dials: asking for the digits"));
    }

    /// The digits came (SD_DIAL): on to the line.
    pub(super) fn phone_dialed(&mut self, ms: u32, digits: &[u8]) {
        let Some(i) = self.pend.iter().position(|p| p.used && p.state == P_DIAL && p.caller == ms) else { return };
        let p = self.pend[i];
        if digits.is_empty() {
            self.pend[i].used = false;
            self.refuse(R_NOREG_MSAWAY, ms, PSTNI);
            return;
        }
        let q = &mut self.pend[i];
        q.state = P_PHONE;
        q.deadline_ms = self.now + self.cfg.ring_ms as i64;
        q.next_ack_ms = self.now + WACK_EVERY_MS;
        self.ack(R_WAIT, ms, PSTNI);
        let mut e = Event { r#type: EV_PHONE, op: PH_DIAL, r#ref: p.phone, src: ms, dst: PSTNI, ..Default::default() };
        let n = digits.len().min(e.text.len() - 1);
        e.text[..n].copy_from_slice(&digits[..n]);
        self.ev(e);
        let d = core::str::from_utf8(&digits[..n]).unwrap_or("?");
        self.log(format_args!("phone: {ms} dials {d}"));
        self.activity(ACT_SETUP, SETUP_REQUEST, ms, PSTNI, 0);
    }

    /// The digits didn't come (the upload failed, or the MS refused it).
    pub(super) fn phone_dial_failed(&mut self, ms: u32, reason: u8) {
        if let Some(i) = self.pend.iter().position(|p| p.used && p.state == P_DIAL && p.caller == ms) {
            self.pend[i].used = false;
            self.log(format_args!("phone: {ms}: no digits ({reason:#04x})"));
            let reason = if reason_type(reason) == 1 { crate::t3udt::R_UDT_CRC } else { reason };
            self.refuse(reason, ms, PSTNI);
        }
    }

    /// A call from the line: its caller's number to MS ms ahead of the call (table 6.33: a UDT download from
    /// PSTNI, BCD, Supplementary_Flag 1, no answer asked), so the MS can show who calls. False: not digits, * or #
    /// (a name, "anonymous"), no line, or no transaction free; the call goes on without it.
    pub fn phone_cli(&mut self, ms: u32, digits: &[u8]) -> bool {
        if self.cfg.phone == 0 || digits.is_empty() {
            return false;
        }
        let Some((b, pad)) = bcd_blocks(digits) else { return false };
        self.sd_notice(ms, PSTNI, &b, crate::t3udt::FMT_BCD, pad)
    }

    /// A call from the line to MS ms: its ref for what follows (EV_PHONE events, phone_end).
    pub fn phone_call(&mut self, ms: u32) -> u32 {
        let r#ref = self.new_stream();
        let why = if self.cfg.phone == 0 {
            Some((R_NOT_SUPPORTED, WHY_NOT_SUPPORTED))
        } else if self.reg_index(ms).is_none() || self.stunned(ms) {
            Some((R_NOREG_MSAWAY, WHY_NOT_FOUND))
        } else if self.ms_busy(ms) || self.chans.iter().any(|c| Self::live(c) && c.src == ms) {
            // talking in a call, or in its hang (a group call's caller included): on its payload channel, not
            // hearing the TSCC's C_AHOY
            Some((R_CALLED_PARTY_BUSY, WHY_BUSY))
        } else {
            None
        };
        let (reason, why) = match (why, self.free_pend()) {
            (Some(w), _) => w,
            (None, None) => (R_SYSBUSY, WHY_CONGESTION),
            (None, Some(i)) => {
                self.pend[i] = Pend {
                    used: true,
                    kind: KIND_PRIVATE,
                    state: P_AHOY,
                    ahoy_left: self.cfg.ahoy_tries,
                    called_local: true,
                    caller: PSTNI,
                    called: ms,
                    phone: r#ref,
                    since_ms: self.now,
                    deadline_ms: self.now + self.cfg.tp_ms as i64,
                    next_ahoy_ms: self.now,
                    ..Default::default()
                };
                self.log(format_args!("phone: a call from the line for {ms}"));
                self.activity(ACT_SETUP, SETUP_REQUEST, PSTNI, ms, 0);
                self.ahoy_tick(i);
                return r#ref;
            }
        };
        self.log(format_args!("phone: a call from the line for {ms}: refused ({reason:#04x})"));
        self.phone_ev(PH_FAILED, r#ref, PSTNI, ms, reason, why, 0);
        r#ref
    }

    /// The line's news about an MS's call ref (LINE_*; why WHY_* for LINE_REJECTED).
    pub fn phone_progress(&mut self, r#ref: u32, op: u8, why: u8) {
        let Some(i) = self.pend.iter().position(|p| p.used && p.phone == r#ref && p.caller_local) else { return };
        let p = self.pend[i];
        match op {
            LINE_RINGING if p.state == P_PHONE => {
                let q = &mut self.pend[i];
                q.state = P_ALERTING;
                q.next_ack_ms = self.now + WACK_EVERY_MS;
                self.ack(R_MS_ALERTING, p.caller, PSTNI); // local ringing (figure 6.49)
                self.log(format_args!("phone: {}'s call: ringing", p.caller));
            }
            LINE_ANSWERED if matches!(p.state, P_PHONE | P_ALERTING) => {
                self.pend[i].state = P_AHOY; // answered: what fails later is the call's
                self.private_ready(i);
            }
            LINE_REJECTED => {
                self.pend[i].used = false;
                if p.state == P_DIAL {
                    self.sd_drop(sdata::SD_DIAL, p.caller);
                }
                let reason = Self::reason_of_why(why);
                self.log(format_args!("phone: {}'s call: the line refused it ({reason:#04x})", p.caller));
                self.refuse(reason, p.caller, PSTNI);
            }
            _ => {}
        }
    }

    /// The line hung up on call ref: a setup dropped (the called MS told if it had answered), a call cleared.
    pub fn phone_end(&mut self, r#ref: u32) {
        if let Some(i) = self.pend.iter().position(|p| p.used && p.phone == r#ref) {
            let p = self.pend[i];
            self.pend[i].used = false;
            if p.caller_local {
                if p.state == P_DIAL {
                    self.sd_drop(sdata::SD_DIAL, p.caller);
                }
                self.refuse(R_RECIPIENT_REFUSED, p.caller, PSTNI);
            } else if p.answered {
                // 6.6.1.2.2: the PSTN went on hook before the call matured
                let a = Ahoy { service_kind: SK_CANCEL, target: p.called, source: PSTNI, ..Default::default() };
                self.push(DT_CSBK, a.encode(), false, None);
            }
            if p.state == P_QUEUED {
                self.queue_act(QUEUE_DROP, p.caller, p.called, false, 0);
            }
            return;
        }
        if let Some(ch) = (0..CHANNELS).find(|&c| Self::live(&self.chans[c]) && self.chans[c].phone == r#ref) {
            self.clear(ch, CLOSE_CMD);
        }
    }

    /// A phone call setup that ends here (t3site fail): the application told.
    pub(super) fn phone_failed(&mut self, p: &Pend, reason: u8, why: u8) {
        self.phone_ev(PH_FAILED, p.phone, p.caller, p.called, reason, why, 0);
    }

    /// The MS cancelled its call before it was answered (t3site cancel).
    pub(super) fn phone_cancelled(&mut self, p: &Pend) {
        if p.state == P_DIAL {
            self.sd_drop(sdata::SD_DIAL, p.caller);
        }
        self.log(format_args!("phone: {} cancelled its call", p.caller));
        self.phone_ev(PH_CANCEL, p.phone, p.caller, p.called, R_MESSAGE_ACCEPTED, WHY_OK, 0);
    }

    /// A phone call answered with no payload channel idle: the network call on one (not the TSCC's slot) is cleared
    /// for it, as RF beats the network; a local call isn't. One already clearing will do.
    pub(super) fn phone_preempt(&mut self) {
        let tscc = self.tscc_carrier * 2;
        if (0..CHANNELS).any(|i| i != tscc && self.chans[i].r#use == USE_CLEAR) {
            return;
        }
        let victim = (0..CHANNELS).find(|&i| {
            let c = &self.chans[i];
            i != tscc
                && Self::live(c)
                && c.net_last
                && !(c.talking && !c.talking_net)
                && c.phone == 0
                && c.flags & (F_EMERGENCY | F_DATA) == 0
        });
        let Some(ch) = victim else { return };
        let (src, dst) = (self.chans[ch].src, self.chans[ch].dst);
        self.log(format_args!("phone: the network call {src} -> {dst} on ch {ch} cleared for a phone call"));
        self.clear(ch, CLOSE_PREEMPT);
    }

    /// A phone call granted on ch: the channel knows its call; no hang time (its outbound is the line's voice from
    /// answer to clear, so nothing goes between its bursts: no Late_Entry grant, check or P_PROTECT), the line call
    /// timer.
    pub(super) fn phone_open(&mut self, p: &Pend, ch: usize) {
        self.phone.calls += 1;
        let line = self.cfg.line_ms;
        let c = &mut self.chans[ch];
        c.phone = p.phone;
        c.r#use = USE_CALL;
        c.park_until_ms = 0;
        if line != 0 {
            c.call_end_ms = self.now + line as i64;
        }
        let (src, dst) = (c.src, c.dst);
        self.phone_ev(PH_CONNECT, p.phone, src, dst, 0, 0, ch);
    }

    /// A phone call's channel closes.
    pub(super) fn phone_close(&mut self, ch: usize) {
        let c = self.chans[ch];
        if c.phone != 0 {
            self.phone_ev(PH_END, c.phone, c.src, c.dst, 0, c.close_why, ch);
        }
    }
}

// ── C API (rdof/t3.h) ──────────────────────────────────────────────────────────

#[no_mangle]
pub unsafe extern "C" fn rdof_t3_phone_ready(s: *mut Site, calls: u8) {
    (*s).phone_ready(calls);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3_phone_cli(s: *mut Site, ms: u32, digits: *const u8, n: usize, now_ms: i64) -> bool {
    (*s).now = now_ms;
    (*s).phone_cli(ms, core::slice::from_raw_parts(digits, n))
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3_phone_call(s: *mut Site, ms: u32, now_ms: i64) -> u32 {
    (*s).now = now_ms;
    (*s).phone_call(ms)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3_phone_progress(s: *mut Site, r#ref: u32, op: u8, why: u8, now_ms: i64) {
    (*s).now = now_ms;
    (*s).phone_progress(r#ref, op, why);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3_phone_end(s: *mut Site, r#ref: u32, now_ms: i64) {
    (*s).now = now_ms;
    (*s).phone_end(r#ref);
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3_phone_on(s: *const Site, ch: c_int) -> u32 {
    (*s).phone_on(ch)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// With the event ring full, a phone call's PH_END is lost whole: the last event queued keeps its own channel.
    #[test]
    fn a_full_ring_keeps_its_events() {
        let mut c = crate::t3site::cfg_default();
        c.phone = 1;
        let mut s = crate::t3site::new_site(&c);
        while s.ev_len < EVENTS {
            s.ev(Event { r#type: EV_LOG, ch: 1, ..Default::default() });
        }
        s.chans[3].phone = 77;
        let lost = s.counters.events_lost;
        s.phone_close(3);
        let last = s.events[(s.ev_head + s.ev_len - 1) % EVENTS];
        assert_eq!((last.r#type, last.ch, s.counters.events_lost), (EV_LOG, 1, lost + 1));
    }

    #[test]
    fn bcd_both_ways() {
        let (b, pad) = bcd_blocks(b"5550123").unwrap();
        assert_eq!((b.n, pad), (1, 13), "table B.3: 7 digits, UAB 0, 13 pad nibbles");
        assert_eq!(&b.b[0][..5], &[0x55, 0x50, 0x12, 0x3F, 0xFF]);
        assert!(b.crc_ok());
        let mut d = [0u8; crate::t3udt::MAX_DATA];
        let n = b.data(&mut d);
        let mut out = [0u8; DIGITS_MAX];
        let k = bcd_digits(&d[..n], pad, &mut out).unwrap();
        assert_eq!(&out[..k], b"5550123");
        let (b, pad) = bcd_blocks(b"*#0123456789012345678901").unwrap();
        assert_eq!((b.n, pad), (2, 20), "24 digits: UAB 1, 20 pad nibbles");
        let n = b.data(&mut d);
        let k = bcd_digits(&d[..n], pad, &mut out).unwrap();
        assert_eq!(&out[..k], b"*#0123456789012345678901");
        assert!(bcd_blocks(b"12a").is_none());
        assert!(bcd_blocks(&[b'1'; 45]).is_none());
        assert_eq!(bcd_digits(&[0x1C], 0, &mut out), None, "a reserved code");
    }
}

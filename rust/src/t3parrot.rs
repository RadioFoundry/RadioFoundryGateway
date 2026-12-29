// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The site's own parrot (tier3.md 3.24): a private voice call to its ID is answered here, not on a network. The
//! MS's transmission is kept (parrot.rs, which regenerates its voice) and sent back to it as a private call from the
//! parrot's ID, through the site's network call path, as a call from the network would come.

use super::*;
use crate::parrot::{rdof_parrot_heard, rdof_parrot_init, rdof_parrot_poll, RdofParrot};

const SYNC_AUDIO: u8 = 0x20;
const HOLD_MS: i64 = 10_000; // an accepted caller that hasn't keyed yet keeps the parrot this long

pub struct SiteParrot {
    pub id: u32,     // 0: none
    caller: u32,     // the MS whose call the parrot took; 0 none
    accepted: [(u32, u32); 4], // voice calls it accepted lately (MS, request stream), newest first: taken late
    hold_ms: i64,    // until when an accepted caller with no channel yet keeps it
    ch: c_int,       // the payload channel of the call to it; -1 none
    muted: u64,      // channels whose call to it isn't the one it takes (a talkback in the hang time): kept off
    asks: [(u32, u32, u8, u8, u8); 2], // setups to answer at the next tick: (caller, request stream, svc, op, why)
    p: RdofParrot,
}

/// Whether the parrot has a call (taking one, or keeping or playing one back).
unsafe fn busy(u: *const Unit) -> bool {
    let s = &(*u).parrot;
    s.caller != 0 || s.p.state != 0
}

/// The parrot's ID (a `parrot` app's beside the site); 0 none. After rdof_t3unit_init.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_parrot(u: *mut Unit, id: u32) {
    let s = addr_of_mut!((*u).parrot);
    rdof_parrot_init(addr_of_mut!((*s).p), id);
    (*s).p.send = Some(send);
    (*s).p.ctx = u.cast();
    (*s).id = id;
    (*s).caller = 0;
    (*s).muted = 0;
    t3::rdof_t3_local_id((*u).site, id);
    (*s).ch = -1;
    if id != 0 {
        log(u, |o| (o.bytes(b"tier3: parrot: private calls to "), o.int(i64::from(id), 0), o.bytes(b" come back")).2);
    }
}

unsafe extern "C" fn send(ctx: *mut c_void, b: *const RdofNetBurst) {
    let u: *mut Unit = ctx.cast();
    net_burst_in(u, &*b, 0, false, true);
}

/// A setup the controller sent (EV_NET_SETUP): true when it's the parrot's, kept off the networks: a voice call to
/// its ID, accepted at the next tick, or refused busy while it has another MS's call (one at a time: one recording).
/// Packet data and ambient listening to it go where they would without it (radios send IP data to 9999999, the IP
/// gateway's any-gateway ID, ipgw.md).
pub unsafe fn setup(u: *mut Unit, e: &Event) -> bool {
    if (*u).parrot.id == 0 || e.dst != (*u).parrot.id || e.flags & (t3::SETUP_F_DATA | t3::SETUP_F_ALS) != 0 {
        return false;
    }
    if e.op == t3::SETUP_CANCEL {
        let s = &mut (*u).parrot;
        let taken = s.accepted.contains(&(e.src, e.r#ref)) || s.asks.iter().any(|a| a.1 == e.r#ref);
        if taken && s.caller == e.src && s.ch < 0 {
            s.caller = 0; // its caller gave up before keying
        }
        s.asks.iter_mut().filter(|a| a.1 == e.r#ref).for_each(|a| a.1 = 0);
        s.accepted.iter_mut().filter(|a| a.1 == e.r#ref).for_each(|a| *a = (0, 0)); // nor is its grant coming
    }
    if e.op == t3::SETUP_REQUEST {
        let take = !busy(u) || (*u).parrot.caller == e.src;
        let now = (*u).now_ms;
        let s = &mut (*u).parrot;
        if take {
            s.caller = e.src;
            // newest first: a request accepted again (a retry) moves to the front
            let at = s.accepted.iter().position(|a| *a == (e.src, e.stream)).unwrap_or(s.accepted.len() - 1);
            s.accepted[..=at].rotate_right(1);
            s.accepted[0] = (e.src, e.stream);
            s.hold_ms = now + HOLD_MS;
        }
        let (op, why) = if take { (t3::SETUP_ACCEPT, t3::WHY_OK) } else { (t3::SETUP_REJECT, t3::WHY_BUSY) };
        let i = s.asks.iter().position(|a| a.1 == 0).unwrap_or(0);
        s.asks[i] = (e.src, e.stream, e.svc, op, why);
    }
    true
}

/// A frame of a call on payload channel ch: true when it's the parrot's (kept, not sent up).
pub unsafe fn uplink(u: *mut Unit, ch: c_int, f: &RdofFrame) -> bool {
    let s = addr_of_mut!((*u).parrot);
    match (*s).claim(ch, f) {
        Claim::Up => false,
        Claim::Off => true,
        Claim::Keep => {
            let control = match f.dt {
                crate::ffi::RDOF_DT_VOICE_SYNC => SYNC_AUDIO,
                crate::ffi::RDOF_DT_VOICE => (f.n & 0x0F) as u8,
                dt => crate::mmdvm::RDOF_SYNC_DATA | (dt & 0x0F) as u8,
            };
            rdof_parrot_heard(addr_of_mut!((*s).p), 1, control, &f.burst, wall_s(u));
            true
        }
    }
}

/// Channel ch opened (EV_CH_OPEN, its flags) for a call from src to dst: the parrot takes its voice call at its grant,
/// so its close frees the parrot though the MS never keyed. A grant after the hold ran out (a long queue) is taken
/// while it's free. Packet data to its ID isn't its (the networks carry it).
pub unsafe fn opened(u: *mut Unit, ch: c_int, src: u32, dst: u32, flags: u8) {
    let free = !busy(u);
    let s = &mut (*u).parrot;
    let voice = flags & (t3::F_GROUP | t3::F_DATA) == 0;
    let late = s.accepted.iter().rposition(|a| a.0 == src); // its oldest accepted request
    if s.id != 0 && voice && dst == s.id && src != 0 && (src == s.caller || free && late.is_some()) {
        (s.caller, s.ch) = (src, ch);
        if let Some(i) = late {
            s.accepted[i] = (0, 0);
        }
        if (0..64).contains(&ch) {
            s.muted &= !(1u64 << ch);
        }
    }
}

/// Channel ch closed: the call to the parrot on it is over.
pub unsafe fn closed(u: *mut Unit, ch: c_int) {
    (*u).parrot.closed(ch);
}

#[derive(Debug, PartialEq, Eq)]
enum Claim {
    Up,   // not the parrot's: to the networks
    Off,  // to its ID, not the call it takes (a talkback in the hang time): to no network
    Keep, // the call it takes: recorded
}

impl SiteParrot {
    fn claim(&mut self, ch: c_int, f: &RdofFrame) -> Claim {
        if self.id == 0 {
            return Claim::Up;
        }
        if f.has_addr && self.ch == ch && (f.group || f.dst != self.id) {
            self.ch = -1; // a new call on its channel: the parrot's is over
            self.caller = 0;
        }
        if f.has_addr && !f.group && f.dst == self.id && f.src == self.caller && self.caller != 0 && self.ch < 0 {
            self.ch = ch;
        }
        let bit = if (0..64).contains(&ch) { 1u64 << ch } else { 0 };
        if f.has_addr {
            self.muted &= !bit;
            if !f.group && f.dst == self.id && self.ch != ch {
                self.muted |= bit;
            }
        }
        if self.muted & bit != 0 {
            Claim::Off
        } else if self.ch == ch {
            Claim::Keep
        } else {
            Claim::Up
        }
    }

    fn closed(&mut self, ch: c_int) {
        if self.ch == ch {
            self.ch = -1;
            self.caller = 0;
        }
        if (0..64).contains(&ch) {
            self.muted &= !(1u64 << ch);
        }
    }
}

pub unsafe fn tick(u: *mut Unit) {
    if (*u).parrot.id == 0 {
        return;
    }
    let s = &mut (*u).parrot;
    if s.caller != 0 && s.ch < 0 && (*u).now_ms >= s.hold_ms {
        s.caller = 0; // accepted, never keyed
    }
    for i in 0..2 {
        let (src, stream, svc, op, why) = (*u).parrot.asks[i];
        if stream == 0 {
            continue;
        }
        (*u).parrot.asks[i].1 = 0;
        let m = Setup {
            op,
            reason: why,
            flags: 0,
            svc,
            src,
            dst: (*u).parrot.id,
            stream: rnd(u) | 1,
            r#ref: stream,
        };
        t3::rdof_t3_net_setup((*u).site, &m, (*u).now_ms);
        drain(u);
    }
    rdof_parrot_poll(addr_of_mut!((*u).parrot.p), wall_s(u));
}

#[cfg(test)]
mod tests {
    use super::*;

    fn unit() -> *mut Unit {
        use std::alloc::{alloc_zeroed, Layout};
        unsafe { alloc_zeroed(Layout::new::<Unit>()).cast() }
    }

    fn frame(src: u32, dst: u32, group: bool, has_addr: bool) -> RdofFrame {
        let mut f: RdofFrame = unsafe { core::mem::zeroed() };
        (f.src, f.dst, f.group, f.has_addr, f.dt) = (src, dst, group, has_addr, crate::ffi::RDOF_DT_VOICE);
        f
    }

    /// A call to its ID it didn't take (a talkback in the hang time): kept off the networks, its frames after the
    /// header too, until the channel's next call or its close; its caller's call is kept.
    #[test]
    fn its_calls_never_go_up() {
        let mut s: SiteParrot = unsafe { core::mem::zeroed() };
        (s.id, s.ch, s.caller) = (9990999, -1, 1001);
        assert_eq!(s.claim(3, &frame(1002, 9990999, false, true)), Claim::Off, "another MS's call to it");
        assert_eq!(s.claim(3, &frame(0, 0, false, false)), Claim::Off, "and its next frames");
        assert_eq!(s.claim(3, &frame(1002, 91, true, true)), Claim::Up, "a new call on the channel goes up");
        assert_eq!(s.claim(3, &frame(1002, 9990999, false, true)), Claim::Off);
        s.closed(3);
        assert_eq!(s.claim(3, &frame(0, 0, false, false)), Claim::Up, "the channel closed");
        assert_eq!(s.claim(5, &frame(1001, 9990999, false, true)), Claim::Keep, "its caller's is kept");
        assert_eq!((s.ch, s.claim(5, &frame(0, 0, false, false))), (5, Claim::Keep));
        assert_eq!(s.claim(5, &frame(1001, 91, true, true)), Claim::Up, "its channel's next call goes up");
        assert_eq!(s.caller, 0);
    }

    /// Its channel taken at the grant: closed without a word from the MS, it's free at once; a grant after the hold
    /// ran out is taken while it's free.
    #[test]
    fn its_grant_holds_it() {
        unsafe {
            let u = unit();
            let s = addr_of_mut!((*u).parrot);
            ((*s).id, (*s).ch) = (9990999, -1);
            let e = Event { op: t3::SETUP_REQUEST, src: 1001, dst: 9990999, stream: 7, ..Default::default() };
            assert!(setup(u, &e) && (*s).caller == 1001);
            opened(u, 4, 9990999, 1001, 0); // another call's (its playback's): not this
            opened(u, 4, 1001, 9990999, t3::F_DATA); // packet data to its ID: the networks'
            assert_eq!((*s).ch, -1);
            opened(u, 4, 1001, 9990999, 0);
            assert_eq!(((*s).ch, (*s).caller), (4, 1001));
            closed(u, 4);
            assert_eq!(((*s).ch, (*s).caller), (-1, 0), "closed, the MS never keyed: free");
            opened(u, 2, 1003, 9990999, t3::F_DATA);
            opened(u, 2, 1003, 9990999, 0);
            assert_eq!(((*s).ch, (*s).caller), (-1, 0), "data, a call it never accepted: not taken");
            // 1004 accepted, its hold over; 1005 accepted after, its hold over too: 1004's late grant still taken
            assert!(setup(u, &Event { src: 1004, stream: 10, ..e }) && (*s).caller == 1004);
            (*s).caller = 0;
            assert!(setup(u, &Event { src: 1005, stream: 11, ..e }) && (*s).caller == 1005);
            (*s).caller = 0;
            opened(u, 6, 1004, 9990999, 0);
            assert_eq!(((*s).ch, (*s).caller), (6, 1004), "a late grant, one it accepted: taken");
            assert!(setup(u, &Event { src: 1002, stream: 8, ..e }));
            assert!((*s).asks.iter().any(|a| a.0 == 1002 && a.3 == t3::SETUP_REJECT), "busy");
            closed(u, 6);
            // most recent first: 1006 accepted again moves to the front, kept through 3 more accepts
            for (src, stream) in [(1006, 20), (1007, 21), (1008, 22), (1009, 23), (1006, 24), (1010, 25), (1011, 26)] {
                assert!(setup(u, &Event { src, stream, ..e }) && (*s).caller == src);
                (*s).caller = 0;
            }
            assert_eq!((*s).accepted, [(1011, 26), (1010, 25), (1006, 24), (1009, 23)]);
            // a cancel of another request from 1010: its accepted one stays
            assert!(setup(u, &Event { op: t3::SETUP_CANCEL, src: 1010, r#ref: 99, ..e }));
            assert_eq!((*s).accepted[1], (1010, 25));
            // a cancel after its hold ran out: its grant isn't taken
            assert!(setup(u, &Event { op: t3::SETUP_CANCEL, src: 1009, r#ref: 23, ..e }));
            opened(u, 2, 1009, 9990999, 0);
            assert_eq!(((*s).ch, (*s).caller), (-1, 0), "cancelled: not taken");
            std::alloc::dealloc(u.cast(), std::alloc::Layout::new::<Unit>());
        }
    }

    /// Its caller cancelling before keying frees it for the next.
    #[test]
    fn a_cancel_frees_it() {
        unsafe {
            let u = unit();
            let s = addr_of_mut!((*u).parrot);
            ((*s).id, (*s).ch) = (9990999, -1);
            let e = Event { op: t3::SETUP_REQUEST, src: 1001, dst: 9990999, stream: 7, ..Default::default() };
            assert!(setup(u, &e) && (*s).caller == 1001);
            assert!(setup(u, &Event { src: 1002, stream: 8, ..e }) && (*s).asks[1].3 == t3::SETUP_REJECT, "busy");
            assert!(setup(u, &Event { op: t3::SETUP_CANCEL, r#ref: 7, ..e }));
            assert!((*s).caller == 0 && (*s).asks[0].1 == 0, "its caller gave up");
            assert!(setup(u, &Event { src: 1002, stream: 9, ..e }) && (*s).caller == 1002, "the next taken");
            std::alloc::dealloc(u.cast(), std::alloc::Layout::new::<Unit>());
        }
    }
}

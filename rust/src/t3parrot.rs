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
    hold_ms: i64,    // until when an accepted caller with no channel yet keeps it
    ch: c_int,       // the payload channel of the call to it; -1 none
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
    if e.op == t3::SETUP_REQUEST {
        let take = !busy(u) || (*u).parrot.caller == e.src;
        let now = (*u).now_ms;
        let s = &mut (*u).parrot;
        if take {
            s.caller = e.src;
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
    if (*s).id == 0 {
        return false;
    }
    if f.has_addr && (*s).ch == ch && (f.group || f.dst != (*s).id) {
        (*s).ch = -1; // a new call on its channel: the parrot's is over
        (*s).caller = 0;
    }
    if f.has_addr && !f.group && f.dst == (*s).id && f.src == (*s).caller && (*s).caller != 0 && (*s).ch < 0 {
        (*s).ch = ch;
    }
    if (*s).ch != ch {
        return false;
    }
    let control = match f.dt {
        crate::ffi::RDOF_DT_VOICE_SYNC => SYNC_AUDIO,
        crate::ffi::RDOF_DT_VOICE => (f.n & 0x0F) as u8,
        dt => crate::mmdvm::RDOF_SYNC_DATA | (dt & 0x0F) as u8,
    };
    rdof_parrot_heard(addr_of_mut!((*s).p), 1, control, &f.burst, wall_s(u));
    true
}

/// Channel ch closed: the call to the parrot on it is over.
pub unsafe fn closed(u: *mut Unit, ch: c_int) {
    if (*u).parrot.ch == ch {
        (*u).parrot.ch = -1;
        (*u).parrot.caller = 0;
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

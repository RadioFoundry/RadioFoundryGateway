// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The site's own parrot (tier3.md 3.24): a private voice call to its ID is answered here, not on a network. The
//! MS's transmission is kept (parrot.rs, which regenerates its voice) and sent back to it as a private call from the
//! parrot's ID, through the site's network call path, as a call from the network would come.

use super::*;
use crate::parrot::{rdof_parrot_heard, rdof_parrot_init, rdof_parrot_poll, RdofParrot};

const SYNC_AUDIO: u8 = 0x20;

pub struct SiteParrot {
    pub id: u32, // 0: none
    ch: c_int,   // the payload channel of the call to it; -1 none
    asks: [(u32, u32, u8, u32); 2], // setups to answer at the next tick: (caller, request stream, svc, op)
    p: RdofParrot,
}

/// The parrot's ID (a `parrot` app's beside the site); 0 none. After rdof_t3unit_init.
#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_parrot(u: *mut Unit, id: u32) {
    let s = addr_of_mut!((*u).parrot);
    rdof_parrot_init(addr_of_mut!((*s).p), id);
    (*s).p.send = Some(send);
    (*s).p.ctx = u.cast();
    (*s).id = id;
    (*s).ch = -1;
    if id != 0 {
        log(u, |o| (o.bytes(b"tier3: parrot: private calls to "), o.int(i64::from(id), 0), o.bytes(b" come back")).2);
    }
}

unsafe extern "C" fn send(ctx: *mut c_void, b: *const RdofNetBurst) {
    let u: *mut Unit = ctx.cast();
    net_burst_in(u, &*b, 0, false);
}

/// A setup the controller sent (EV_NET_SETUP): true when it's the parrot's, kept off the networks. A voice call is
/// accepted at the next tick; packet data and ambient listening are refused.
pub unsafe fn setup(u: *mut Unit, e: &Event) -> bool {
    let s = &mut (*u).parrot;
    if s.id == 0 || e.dst != s.id {
        return false;
    }
    if e.op == t3::SETUP_REQUEST {
        let op = if e.flags & (t3::SETUP_F_DATA | t3::SETUP_F_ALS) != 0 { t3::SETUP_REJECT } else { t3::SETUP_ACCEPT };
        let i = s.asks.iter().position(|a| a.1 == 0).unwrap_or(0);
        s.asks[i] = (e.src, e.stream, e.svc, u32::from(op));
    }
    true
}

/// A frame of a call on payload channel ch: true when it's the parrot's (kept, not sent up).
pub unsafe fn uplink(u: *mut Unit, ch: c_int, f: &RdofFrame) -> bool {
    let s = addr_of_mut!((*u).parrot);
    if (*s).id == 0 {
        return false;
    }
    if f.has_addr && !f.group && f.dst == (*s).id {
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
    }
}

pub unsafe fn tick(u: *mut Unit) {
    if (*u).parrot.id == 0 {
        return;
    }
    for i in 0..2 {
        let (src, stream, svc, op) = (*u).parrot.asks[i];
        if stream == 0 {
            continue;
        }
        (*u).parrot.asks[i].1 = 0;
        let m = Setup {
            op: op as u8,
            reason: if op == u32::from(t3::SETUP_ACCEPT) { t3::WHY_OK } else { t3::WHY_NOT_SUPPORTED },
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

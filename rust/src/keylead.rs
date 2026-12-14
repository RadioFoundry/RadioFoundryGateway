// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A voice key-up's lead (rdof/keylead.h; docs/spec/bench-api.md 14.3): how long the SDR modem's carrier is up before
//! a bench_tx voice call's first header, and what it carries: an unmodulated carrier, or idle bursts in the job's
//! framing (BS: on both slots every 30 ms with the CACH, as an outbound sends; MS, TS1, TS2: one in the call's slot
//! every 60 ms, keyed on its own as a radio keys each burst).
//!
//! Times are in symbols (4800 a second). A burst's symbol 0 peaks at its start; a segment is keyed from half a symbol
//! before its first symbol (the CACH's, with one in front) to half a symbol after its last, plus the ramps
//! (rdof/sdr/mod.h). The lead as sent runs from the lead's keyed start to the header's; the header follows the
//! lead's last segment with no gap. lead_ms 0: the header is the key-up's first burst, as without a lead.
//! Rust only: no C twin.

use core::ffi::{c_char, c_int, c_uint, c_void, CStr};

use crate::ffi::{snprintf, RDOF_BURST_BYTES};
use crate::jsonp::{rdof_jget, rdof_jnode, JDoc, JNode, RDOF_JNULL, RDOF_JNUM, RDOF_JSTR};
use crate::layer2::{rdof_data_burst, rdof_family_voice_sync, RDOF_DATA_XOR};
use crate::text::c_bytes;

extern "C" {
    fn round(x: f64) -> f64;
}

pub const RDOF_LEAD_NONE: c_int = 0;
pub const RDOF_LEAD_CARRIER: c_int = 1;
pub const RDOF_LEAD_IDLE: c_int = 2;

const FAMILY_BS: c_int = 0;
const DT_IDLE: c_int = 9;
const RAMP_UP: c_uint = 1;
const RAMP_DOWN: c_uint = 2;
const RAMPS: c_uint = 3;
const LEAD_MS_MAX: f64 = 2000.0;
const SLOT: c_int = 144; // symbols in 30 ms
const BURST: c_int = 132;
const CACH: c_int = 12;
const SYNC_CENTER: f64 = 65.5; // the sync's center from symbol 0: symbols 54-77

/// The idle message's info field (ETSI TS 102 361-1 annex D.2, table D.2), as duplex.c's.
const IDLE_INFO: [u8; 12] = [0xFF, 0x83, 0xDF, 0x17, 0x32, 0x09, 0x4E, 0xD1, 0xE7, 0xCD, 0x8A, 0x91];

/// rdof_keylead_t
#[repr(C)]
#[derive(Clone, Copy)]
pub struct RdofKeylead {
    pub kind: c_int,
    pub family: c_int,
    pub cc: c_int,
    pub symbols: c_int,
    pub nseg: c_int,
    pub hdr_k: c_int,
}

/// rdof_keylead_seg_t
#[repr(C)]
#[derive(Clone, Copy)]
pub struct RdofKeyleadSeg {
    pub at: c_int,
    pub count: c_int,
    pub burst: bool,
    pub cach_k: c_int,
    pub flags: c_uint,
}

unsafe fn member<'a>(d: *const c_void, obj: c_int, key: &CStr) -> Option<&'a JNode> {
    let doc = &*(d as *const JDoc);
    let n = rdof_jnode(doc, rdof_jget(doc, obj, key.as_ptr()));
    if n.is_null() || (*n).type_ == RDOF_JNULL {
        None
    } else {
        Some(&*n)
    }
}

unsafe fn say(why: *mut c_char, cap: usize, msg: &CStr) {
    if !why.is_null() && cap > 0 {
        snprintf(why, cap, c"%s".as_ptr(), msg.as_ptr());
    }
}

fn plan(kind: c_int, family: c_int, cc: c_int, lead_ms: f64) -> RdofKeylead {
    let mut l = RdofKeylead { kind, family, cc, symbols: 0, nseg: 0, hdr_k: -1 };
    if kind == RDOF_LEAD_CARRIER {
        l.symbols = unsafe { round(lead_ms * 4.8) } as c_int;
        l.nseg = (l.symbols + SLOT - 1) / SLOT;
    } else if family == FAMILY_BS {
        l.nseg = unsafe { round(lead_ms / 30.0) } as c_int;
        l.symbols = l.nseg * SLOT;
        if l.nseg > 0 {
            l.hdr_k = (l.nseg + 3) / 4 * 4; // the header on TS1, a short LC cycle's first slot
        }
    } else {
        l.nseg = unsafe { round(lead_ms / 60.0) } as c_int;
        l.symbols = l.nseg * 2 * SLOT;
    }
    l
}

/// A voice job's lead and lead_ms into l for the job's family and color code. Neither there: kind RDOF_LEAD_NONE.
/// false with why: a bad request.
#[no_mangle]
pub unsafe extern "C" fn rdof_keylead_parse(
    d: *const c_void,
    obj: c_int,
    family: c_int,
    cc: c_int,
    l: *mut RdofKeylead,
    why: *mut c_char,
    cap: usize,
) -> bool {
    *l = RdofKeylead { kind: RDOF_LEAD_NONE, family, cc, symbols: 0, nseg: 0, hdr_k: -1 };
    let kind = member(d, obj, c"lead");
    let ms = member(d, obj, c"lead_ms");
    if kind.is_none() && ms.is_none() {
        return true;
    }
    let k = match kind {
        None => RDOF_LEAD_CARRIER,
        Some(n) if n.type_ == RDOF_JSTR && c_bytes(n.str_) == b"carrier" => RDOF_LEAD_CARRIER,
        Some(n) if n.type_ == RDOF_JSTR && c_bytes(n.str_) == b"idle" => RDOF_LEAD_IDLE,
        Some(_) => {
            say(why, cap, c"lead: carrier or idle");
            return false;
        }
    };
    let Some(ms) = ms else {
        say(why, cap, c"lead needs lead_ms, the time before the first header (0-2000)");
        return false;
    };
    if ms.type_ != RDOF_JNUM || !(ms.num >= 0.0 && ms.num <= LEAD_MS_MAX) {
        say(why, cap, c"lead_ms: 0-2000, the time before the first header");
        return false;
    }
    if !(0..4).contains(&family) {
        say(why, cap, c"lead: the job's family is unknown");
        return false;
    }
    *l = plan(k, family, cc, ms.num);
    true
}

/// The lead as sent (ms): lead_ms rounded to a symbol (carrier), a slot (BS idle) or two (idle in one slot).
#[no_mangle]
pub extern "C" fn rdof_keylead_ms(l: &RdofKeylead) -> f64 {
    f64::from(l.symbols) / 4.8
}

/// "carrier", "idle" or "none".
#[no_mangle]
pub extern "C" fn rdof_keylead_name(l: &RdofKeylead) -> *const c_char {
    let s: &CStr = match l.kind {
        RDOF_LEAD_CARRIER => c"carrier",
        RDOF_LEAD_IDLE => c"idle",
        _ => c"none",
    };
    s.as_ptr()
}

/// Segment i (0 .. nseg-1) of the lead: false past the last.
#[no_mangle]
pub extern "C" fn rdof_keylead_seg(l: &RdofKeylead, i: c_int, out: &mut RdofKeyleadSeg) -> bool {
    if i < 0 || i >= l.nseg {
        return false;
    }
    let first = if i == 0 { RAMP_UP } else { 0 };
    *out = if l.kind == RDOF_LEAD_CARRIER {
        let at = -l.symbols + i * SLOT;
        RdofKeyleadSeg { at, count: (l.symbols - i * SLOT).min(SLOT), burst: false, cach_k: -1, flags: first }
    } else if l.family == FAMILY_BS {
        let at = -(l.nseg - i) * SLOT;
        RdofKeyleadSeg { at, count: BURST, burst: true, cach_k: l.hdr_k - l.nseg + i, flags: first }
    } else {
        RdofKeyleadSeg { at: -(l.nseg - i) * 2 * SLOT, count: BURST, burst: true, cach_k: -1, flags: RAMPS }
    };
    true
}

/// The header after the lead: its ramp flags (rdof/sdr/mod.h's), and in *cach_k its CACH's slot count (-1 none).
#[no_mangle]
pub extern "C" fn rdof_keylead_header(l: &RdofKeylead, cach_k: &mut c_int) -> c_uint {
    let joined = l.nseg > 0 && (l.kind == RDOF_LEAD_CARRIER || l.family == FAMILY_BS);
    *cach_k = if joined && l.kind == RDOF_LEAD_IDLE { l.hdr_k } else { -1 };
    if joined {
        RAMP_DOWN
    } else {
        RAMPS
    }
}

/// The modeled time (s) from the key-up (its ramp's start, ramp symbols long) to the first header's sync center.
#[no_mangle]
pub extern "C" fn rdof_keylead_key_to_sync_s(l: &RdofKeylead, ramp: f64) -> f64 {
    let mut cach_k = -1;
    rdof_keylead_header(l, &mut cach_k);
    let front = if l.nseg > 0 && l.kind == RDOF_LEAD_IDLE && l.family == FAMILY_BS { CACH } else { 0 };
    (ramp + 0.5 + f64::from(front) + f64::from(l.symbols) + SYNC_CENTER) / 4800.0
}

/// The lead's idle burst: the idle message with the job's color code and its family's data sync.
#[no_mangle]
pub extern "C" fn rdof_keylead_idle(l: &RdofKeylead, out: &mut [u8; RDOF_BURST_BYTES]) {
    let sync = rdof_family_voice_sync(l.family as u32) ^ RDOF_DATA_XOR;
    rdof_data_burst(&IDLE_INFO, DT_IDLE, l.cc, sync, out);
}

// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The bench's `p25` signal mode, transmit only (rdof/sigp25.h; docs/spec/bench-api.md 14.6): one P25 trunked site
//! channel a job (or a carrier of a `carriers` job, sigmulti.rs: a whole site from one SDR). `chan` picks it:
//!
//! - `cc`: a Phase 1 control channel (p25cc.rs, C4FM): the site's broadcasts, the channel identifiers for the job's
//!   FDMA and TDMA channels, a grant for each of the job's `calls` at its `start_s` and updates while it lasts, the
//!   client's `tsbks`.
//! - `fdma`: a Phase 1 voice channel (p25fdma.rs, C4FM): the `calls` on its frequency with `phase` 1, keyed only
//!   while one runs.
//! - `tdma`: a Phase 2 voice channel (p25tdma.rs, H-DQPSK, always keyed): the `calls` on its frequency with `phase`
//!   2 on their `slot`s, MAC_IDLE otherwise, the client's `mac` PDUs; `records` "sf" a record a superframe.
//!
//! A call's voice starts 0.25 s after its grant. Rust only: no C twin.

use core::ffi::{c_char, c_int, c_uint, c_void, CStr};
use core::sync::atomic::{AtomicU32, Ordering};

use crate::ffi::{rint, snprintf};
use crate::jsonp::{rdof_jat, rdof_jget, rdof_jnode, JDoc, RDOF_JARR, RDOF_JBOOL, RDOF_JNUM, RDOF_JSTR};
use crate::p25cc::{Cc, CcCfg, Grant, Iden, Raw, OSP};
use crate::p25fdma::{Du, Fdma, FdmaCfg, LDU};
use crate::p25mod::{Kind, Mod, Syms};
use crate::p25tdma::{Inject, Tdma, TdmaCfg, Voice, BURST, MAX_INJECT, MAX_VOICE};
use crate::sigiq::RdofSigSrc;

extern "C" {
    fn calloc(n: usize, size: usize) -> *mut c_void;
    fn free(p: *mut c_void);
    fn sqrt(x: f64) -> f64;
}

/// Seconds from a call's grant to its voice.
const VOICE_LAG_S: f64 = 0.25;
const MAX_CALLS: usize = 16;
/// TDMA and FDMA channel identifiers.
const IDEN_TDMA: u8 = 1;
const IDEN_FDMA: u8 = 2;

const RECS: usize = 8;
const REC_CAP: usize = 1024;

/// Records from the transmitter's thread to the server's: one writer, one reader.
struct Recs {
    buf: [[u8; REC_CAP]; RECS],
    len: [u32; RECS],
    w: AtomicU32,
    r: AtomicU32,
    dropped: AtomicU32,
}

enum Chan {
    Cc { cc: Cc },
    Fdma { f: Fdma, on: bool },
    Tdma { t: Tdma, lead: bool, sf: bool, recs: *mut Recs },
}

/// The dibit source: the channel's framer, up to the job's length.
struct Src {
    chan: Chan,
    sent: u64,
    limit: u64,
}

impl Syms for Src {
    fn fill(&mut self, out: &mut [u8; 900], on: &mut bool) -> usize {
        if self.sent >= self.limit {
            return 0;
        }
        let n = match &mut self.chan {
            Chan::Cc { cc } => {
                let mut o = [0u8; OSP];
                cc.next(&mut o);
                out[..OSP].copy_from_slice(&o);
                *on = true;
                OSP
            }
            Chan::Fdma { f, on: keyed } => {
                let mut o = [0u8; LDU];
                let (du, n) = f.next(&mut o);
                out[..n].copy_from_slice(&o[..n]);
                *keyed = du != Du::Idle;
                *on = *keyed;
                n
            }
            Chan::Tdma { t, lead, sf, recs } => {
                *on = true;
                if !*lead {
                    *lead = true;
                    let mut o = [0u8; 10];
                    t.lead_isch(&mut o);
                    out[..10].copy_from_slice(&o);
                    10
                } else {
                    let mut o = [0u8; BURST];
                    t.next(&mut o);
                    out[..BURST].copy_from_slice(&o);
                    if *sf && t.t % 12 == 0 {
                        unsafe { sf_record(t, &mut **recs) };
                    }
                    BURST
                }
            }
        };
        self.sent += n as u64;
        n
    }
}

/// The superframe just sent as a record: {"sf": {"n", "t", "slots": [{"s", "isch", "duid", "mac", "vf", "scr",
/// "inj"}, ...]}}.
unsafe fn sf_record(t: &Tdma, r: &mut Recs) {
    let w = r.w.load(Ordering::Relaxed);
    if w.wrapping_sub(r.r.load(Ordering::Acquire)) as usize >= RECS {
        r.dropped.fetch_add(1, Ordering::Relaxed);
        return;
    }
    let k = w as usize % RECS;
    let b = r.buf[k].as_mut_ptr() as *mut c_char;
    let n = t.t / 12 - 1;
    let mut at = snprintf(
        b,
        REC_CAP,
        c"{\"sf\":{\"n\":%llu,\"t\":%.3f,\"slots\":[".as_ptr(),
        n as core::ffi::c_ulonglong,
        (10.0 + (n * 12 * BURST as u64) as f64) / 6000.0,
    )
    .max(0) as usize;
    for (s, i) in t.info.iter().enumerate() {
        if at >= REC_CAP {
            break;
        }
        at += snprintf(
            b.add(at),
            REC_CAP - at,
            c"%s{\"s\":%d,\"isch\":\"%s\",\"duid\":%d,\"mac\":%d,\"vf\":%d,\"scr\":%s,\"inj\":%s}".as_ptr(),
            if s == 0 { c"".as_ptr() } else { c",".as_ptr() },
            s as c_int,
            if i.isch_i { c"i".as_ptr() } else { c"s".as_ptr() },
            i.duid as c_int,
            i.mac as c_int,
            i.vf as c_int,
            if i.scrambled { c"true".as_ptr() } else { c"false".as_ptr() },
            if i.injected { c"true".as_ptr() } else { c"false".as_ptr() },
        )
        .max(0) as usize;
    }
    if at + 4 > REC_CAP {
        r.dropped.fetch_add(1, Ordering::Relaxed);
        return;
    }
    at += snprintf(b.add(at), REC_CAP - at, c"]}}".as_ptr()).max(0) as usize;
    r.len[k] = at as u32;
    r.w.store(w.wrapping_add(1), Ordering::Release);
}

struct P25Tx {
    m: Mod,
    src: Src,
    kind: &'static CStr,
    nac: u16,
    ncalls: usize,
    seed: u64,
    scramble: bool,
    recs: Recs,
    /// the calls' own frames (calloc'd: [u16; 4] each on tdma, [u16; 8] on fdma; null: none) and how many
    amb: *mut c_void,
    namb: usize,
}

/// A P25Tx tx_new gave up on (its fields not all written): the frame table and itself.
unsafe fn free_tx(t: *mut P25Tx) {
    free((*t).amb.cast());
    free(t.cast());
}

/// Hex frames of `size` bytes each (a call's `ambe_hex`: 9, `imbe_hex`: 11): how many, None when malformed.
fn hex_frames(h: &[u8], size: usize) -> Option<usize> {
    let h: &[u8] = h.strip_prefix(b"0x").unwrap_or(h);
    (!h.is_empty() && h.len() % (2 * size) == 0 && h.iter().all(u8::is_ascii_hexdigit)).then_some(h.len() / (2 * size))
}

/// The frames' bits, first bit high, cut into fields of the given widths.
fn fields<const N: usize>(b: &[u8], widths: [usize; N]) -> [u16; N] {
    let mut at = 0;
    widths.map(|w| {
        let v = (at..at + w).fold(0u16, |v, i| v << 1 | (b[i / 8] >> (7 - i % 8) & 1) as u16);
        at += w;
        v
    })
}

/// The calls on this carrier with frames of `size` bytes under `key`: their table, filled in call order; each
/// call's [a0, a0 + n) through `put`. null with nothing to hold (or no memory: *nomem).
unsafe fn own_frames(
    d: &JDoc, ca: c_int, calls: &[CallReq], mine: impl Fn(&CallReq) -> bool, key: &CStr, size: usize, elem: usize,
    nomem: &mut bool, mut put: impl FnMut(*mut c_void, usize, &[u8]),
) -> (*mut c_void, usize, [(u32, u32); MAX_CALLS]) {
    let hex_of = |i: usize| text(d, rdof_jat(d, ca, i as c_int), key);
    let total: usize =
        (0..calls.len()).filter(|&i| mine(&calls[i])).filter_map(|i| hex_of(i).and_then(|h| hex_frames(h, size))).sum();
    let mut at = [(0u32, 0u32); MAX_CALLS];
    if total == 0 {
        return (core::ptr::null_mut(), 0, at);
    }
    let mem = calloc(total, elem);
    if mem.is_null() {
        *nomem = true;
        return (mem, 0, at);
    }
    let mut filled = 0;
    for i in (0..calls.len()).filter(|&i| mine(&calls[i])) {
        let a0 = filled;
        if let Some(h) = hex_of(i) {
            let h: &[u8] = h.strip_prefix(b"0x").unwrap_or(h);
            let mut fr = [0u8; 16];
            for k in 0..h.len() / (2 * size) {
                hex(&h[2 * size * k..2 * size * (k + 1)], &mut fr[..size]);
                put(mem, filled, &fr[..size]);
                filled += 1;
            }
        }
        at[i] = (a0 as u32, (filled - a0) as u32);
    }
    (mem, total, at)
}

unsafe fn node<'a>(d: &'a JDoc, obj: c_int, key: &CStr) -> Option<&'a crate::jsonp::JNode> {
    let n = rdof_jnode(d, rdof_jget(d, obj, key.as_ptr()));
    if n.is_null() {
        None
    } else {
        Some(&*n)
    }
}

unsafe fn num(d: &JDoc, obj: c_int, key: &CStr, dflt: f64) -> f64 {
    match node(d, obj, key) {
        Some(n) if n.type_ == RDOF_JNUM => n.num,
        _ => dflt,
    }
}

unsafe fn flag(d: &JDoc, obj: c_int, key: &CStr, dflt: bool) -> bool {
    match node(d, obj, key) {
        Some(n) if n.type_ == RDOF_JBOOL => n.b,
        Some(n) if n.type_ == RDOF_JNUM => n.num != 0.0,
        _ => dflt,
    }
}

unsafe fn text<'a>(d: &'a JDoc, obj: c_int, key: &CStr) -> Option<&'a [u8]> {
    match node(d, obj, key) {
        Some(n) if n.type_ == RDOF_JSTR && !n.str_.is_null() => Some(CStr::from_ptr(n.str_).to_bytes()),
        _ => None,
    }
}

/// The array under key: its node and length (0: none).
unsafe fn arr(d: &JDoc, obj: c_int, key: &CStr) -> (c_int, usize) {
    let i = rdof_jget(d, obj, key.as_ptr());
    let n = rdof_jnode(d, i);
    if n.is_null() || (*n).type_ != RDOF_JARR {
        (i, 0)
    } else {
        (i, (*n).count.max(0) as usize)
    }
}

/// Hex text into exactly out.len() octets.
fn hex(s: &[u8], out: &mut [u8]) -> bool {
    let v = |c: u8| match c {
        b'0'..=b'9' => Some(c - b'0'),
        b'a'..=b'f' => Some(c - b'a' + 10),
        b'A'..=b'F' => Some(c - b'A' + 10),
        _ => None,
    };
    let s: &[u8] = s.strip_prefix(b"0x").unwrap_or(s);
    if s.len() != 2 * out.len() {
        return false;
    }
    for (i, o) in out.iter_mut().enumerate() {
        match (v(s[2 * i]), v(s[2 * i + 1])) {
            (Some(a), Some(b)) => *o = (a << 4) | b,
            _ => return false,
        }
    }
    true
}

unsafe fn say(error: *mut c_char, ecap: usize, msg: &CStr, x: f64) {
    if ecap > 0 {
        snprintf(error, ecap, msg.as_ptr(), x);
    }
}

#[derive(Clone, Copy, Default)]
struct CallReq {
    hz: u64,
    tg: u16,
    src: u32,
    slot: u8,
    start_s: f64,
    s: f64,
    phase: u8,
}

fn mhz_hz(f: f64) -> u64 {
    unsafe { rint(f * 1e6) as u64 }
}

/// A transmitter for the job (rdof_sig_mode_t.tx_new): NULL with the reason in error.
#[no_mangle]
pub unsafe extern "C" fn rdof_sigp25_tx_new(
    dp: *const c_void,
    job: c_int,
    fs: f64,
    seconds: *mut f64,
    error: *mut c_char,
    ecap: usize,
) -> *mut c_void {
    let d = &*(dp as *const JDoc);
    let chan = match text(d, job, c"chan") {
        None | Some(b"cc") => 0,
        Some(b"fdma") => 1,
        Some(b"tdma") => 2,
        _ => {
            say(error, ecap, c"p25: chan \"cc\", \"fdma\" or \"tdma\"", 0.0);
            return core::ptr::null_mut();
        }
    };
    let freq = num(d, job, c"freq", f64::NAN);
    let nac = num(d, job, c"nac", 0x293 as f64);
    let wacn = num(d, job, c"wacn", 0xbee00 as f64);
    let sysid = num(d, job, c"sysid", 0x2a1 as f64);
    if !freq.is_finite() || !(0.0..=4095.0).contains(&nac) || !(0.0..=1048575.0).contains(&wacn)
        || !(1.0..=4095.0).contains(&sysid)
    {
        say(error, ecap, c"p25: freq (MHz), nac 0-4095, wacn 0-1048575, sysid 1-4095", 0.0);
        return core::ptr::null_mut();
    }
    if !(fs >= 24000.0) {
        say(error, ecap, c"p25: the transmitter's rate (%.0f S/s) is under 24 kS/s", fs);
        return core::ptr::null_mut();
    }
    let own = mhz_hz(freq);
    // the calls
    let (ca, nc) = arr(d, job, c"calls");
    if nc > MAX_CALLS {
        say(error, ecap, c"p25: calls: %.0f at most", MAX_CALLS as f64);
        return core::ptr::null_mut();
    }
    let mut calls = [CallReq::default(); MAX_CALLS];
    let mut end_s: f64 = 0.0;
    for (i, c) in calls[..nc].iter_mut().enumerate() {
        let o = rdof_jat(d, ca, i as c_int);
        let f = num(d, o, c"freq", f64::NAN);
        let tg = num(d, o, c"tg", f64::NAN);
        let src = num(d, o, c"src", 1.0);
        let slot = num(d, o, c"slot", 0.0);
        let start_s = num(d, o, c"start_s", 0.0);
        let s = num(d, o, c"s", 3.0);
        let phase = num(d, o, c"phase", 2.0);
        if !f.is_finite() || !(1.0..=65535.0).contains(&tg) || !(1.0..=16777215.0).contains(&src)
            || !(slot == 0.0 || slot == 1.0) || !(0.0..=3600.0).contains(&start_s) || !(s > 0.0 && s <= 600.0)
            || !(phase == 1.0 || phase == 2.0)
        {
            say(error, ecap, c"p25: calls[%.0f]: freq (MHz), tg 1-65535, src 1-16777215, slot 0 or 1, start_s, \
                  s 0-600, phase 1 or 2", i as f64);
            return core::ptr::null_mut();
        }
        if let Some(h) = text(d, o, c"ambe_hex") {
            if phase != 2.0 || hex_frames(h, 9).is_none() {
                say(error, ecap, c"p25: calls[%.0f]: ambe_hex is a Phase 2 call's DMR AMBE frames, 9 bytes each (hex)",
                    i as f64);
                return core::ptr::null_mut();
            }
        }
        if let Some(h) = text(d, o, c"imbe_hex") {
            if phase != 1.0 || hex_frames(h, 11).is_none() {
                say(error, ecap, c"p25: calls[%.0f]: imbe_hex is a Phase 1 call's IMBE frames, u0-u7 in 11 bytes each \
                      (hex)", i as f64);
                return core::ptr::null_mut();
            }
        }
        *c = CallReq {
            hz: mhz_hz(f),
            tg: tg as u16,
            src: src as u32,
            slot: slot as u8,
            start_s,
            s,
            phase: phase as u8,
        };
        end_s = end_s.max(start_s + VOICE_LAG_S + s + 0.5);
    }
    let secs = num(d, job, c"seconds", if nc > 0 { end_s + 0.5 } else { 10.0 });
    if !(secs > 0.0 && secs <= 3600.0) {
        say(error, ecap, c"p25: seconds 0-3600", 0.0);
        return core::ptr::null_mut();
    }
    let kind = if chan == 2 { Kind::Hdqpsk } else { Kind::C4fm };
    let limit = (secs * kind.baud()) as u64;
    let voice = if node(d, job, c"voice_u").is_some() {
        Voice::Given
    } else {
        match text(d, job, c"voice") {
            None | Some(b"silence") => Voice::Silence,
            Some(b"pattern") => Voice::Pattern,
            _ => {
                say(error, ecap, c"p25: voice \"silence\" or \"pattern\" (or voice_u, the frames)", 0.0);
                return core::ptr::null_mut();
            }
        }
    };
    let (va, nv) = arr(d, job, c"voice_u");
    let width = if chan == 2 { 4 } else { 8 };
    let mut given4 = [[0u16; 4]; MAX_VOICE];
    let mut given8 = [[0u16; 8]; MAX_VOICE];
    if voice == Voice::Given {
        if nv == 0 || nv > MAX_VOICE {
            say(error, ecap, c"p25: voice_u: 1-16 frames, each its vectors (4 half rate, 8 full rate)", 0.0);
            return core::ptr::null_mut();
        }
        for i in 0..nv {
            let fr = rdof_jat(d, va, i as c_int);
            let fnode = rdof_jnode(d, fr);
            if fnode.is_null() || (*fnode).type_ != RDOF_JARR || (*fnode).count as usize != width {
                say(error, ecap, c"p25: voice_u: each frame %.0f numbers", width as f64);
                return core::ptr::null_mut();
            }
            for k in 0..width {
                let x = rdof_jnode(d, rdof_jat(d, fr, k as c_int));
                let v = if x.is_null() || (*x).type_ != RDOF_JNUM { -1.0 } else { (*x).num };
                if !(0.0..=16383.0).contains(&v) {
                    say(error, ecap, c"p25: voice_u: numbers 0-16383", 0.0);
                    return core::ptr::null_mut();
                }
                if width == 4 {
                    given4[i][k] = v as u16;
                } else {
                    given8[i][k] = v as u16;
                }
            }
        }
    }
    let seed = num(d, job, c"seed", -1.0);
    let scramble = flag(d, job, c"scramble", true);
    if seed != -1.0 && !(0.0..=17592186044415.0).contains(&seed) {
        say(error, ecap, c"p25: seed 0 to 2^44 - 1", 0.0);
        return core::ptr::null_mut();
    }
    let t = calloc(1, core::mem::size_of::<P25Tx>()) as *mut P25Tx;
    if t.is_null() {
        say(error, ecap, c"no memory for p25", 0.0);
        return core::ptr::null_mut();
    }
    let recs = core::ptr::addr_of_mut!((*t).recs);
    let mut used = 0;
    let chan_state = match chan {
        0 => {
            let spacing = num(d, job, c"spacing_khz", 12.5) * 1e3;
            let lowest = calls[..nc].iter().map(|c| c.hz).fold(own, u64::min);
            let base = num(d, job, c"base_mhz", -1.0);
            let base_hz = if base >= 0.0 { mhz_hz(base) } else { lowest };
            let off = num(d, job, c"tx_offset_mhz", 0.0) * 1e6;
            if !(spacing >= 125.0 && spacing <= 127875.0 && rint(spacing / 125.0) * 125.0 == spacing)
                || base_hz % 5 != 0
            {
                say(error, ecap, c"p25: spacing_khz a multiple of 0.125, base_mhz of 5 Hz", 0.0);
                free_tx(t);
                return core::ptr::null_mut();
            }
            let mk = |id, tdma| Iden {
                id,
                tdma,
                base_hz,
                spacing_hz: spacing as u32,
                tx_offset_hz: rint(off) as i64,
            };
            let idens = [mk(IDEN_TDMA, true), mk(IDEN_FDMA, false)];
            let Some(cch) = idens[1].channel(own, 0) else {
                say(error, ecap, c"p25: the control channel's freq isn't on the grid (base_mhz, spacing_khz)", 0.0);
                free_tx(t);
                return core::ptr::null_mut();
            };
            let mut cc = Cc::new(CcCfg {
                nac: nac as u16,
                wacn: wacn as u32,
                sysid: sysid as u16,
                rfss: num(d, job, c"rfss", 1.0) as u8,
                site: num(d, job, c"site", 1.0) as u8,
                lra: num(d, job, c"lra", 0.0) as u8,
                ssc: num(d, job, c"ssc", 0x70 as f64) as u8,
                chan: cch,
                idens,
                nidens: 2,
            });
            let osp_s = OSP as f64 / 4800.0;
            for (i, c) in calls[..nc].iter().enumerate() {
                let iden = &idens[if c.phase == 2 { 0 } else { 1 }];
                let Some(ch) = iden.channel(c.hz, c.slot) else {
                    say(error, ecap, c"p25: calls[%.0f]: its freq isn't on the grid (base_mhz, spacing_khz)", i as f64);
                    free_tx(t);
                    return core::ptr::null_mut();
                };
                cc.grants[i] = Grant {
                    chan: ch,
                    tg: c.tg,
                    src: c.src,
                    from: (c.start_s / osp_s) as u64,
                    to: ((c.start_s + VOICE_LAG_S + c.s + 0.5) / osp_s) as u64 + 1,
                };
            }
            cc.ngrants = nc;
            used = nc;
            let (ta, nt) = arr(d, job, c"tsbks");
            if nt > cc.raw.len() {
                say(error, ecap, c"p25: tsbks: %.0f at most", cc.raw.len() as f64);
                free_tx(t);
                return core::ptr::null_mut();
            }
            for i in 0..nt {
                let o = rdof_jat(d, ta, i as c_int);
                let mut ten = [0u8; 10];
                if !text(d, o, c"hex").is_some_and(|h| hex(h, &mut ten)) {
                    say(error, ecap, c"p25: tsbks[%.0f]: hex, the TSBK's first 10 octets (the CRC is added)", i as f64);
                    free_tx(t);
                    return core::ptr::null_mut();
                }
                cc.raw[i] = Raw {
                    at: (num(d, o, c"at_s", 0.0).max(0.0) / osp_s) as u64,
                    count: num(d, o, c"count", 1.0).clamp(1.0, 1e6) as u32,
                    ten,
                };
            }
            cc.nraw = nt;
            Chan::Cc { cc }
        }
        1 => {
            let mut f = Fdma::new(FdmaCfg { nac: nac as u16, voice, given: given8, ngiven: nv });
            // the calls' own frames: u0-u3 12 bits, u4-u6 11, u7 7 (88 bits)
            let mut nomem = false;
            let (mem, total, at) = own_frames(d, ca, &calls[..nc], |c| c.phase == 1 && c.hz == own, c"imbe_hex", 11,
                core::mem::size_of::<[u16; 8]>(), &mut nomem, |m, k, b| {
                    *(m as *mut [u16; 8]).add(k) = fields(b, [12, 12, 12, 12, 11, 11, 11, 7]);
                });
            if nomem {
                say(error, ecap, c"no memory for the calls' IMBE frames", 0.0);
                free_tx(t);
                return core::ptr::null_mut();
            }
            (*t).amb = mem;
            (*t).namb = total;
            if total > 0 {
                f.amb = core::slice::from_raw_parts(mem as *const [u16; 8], total);
            }
            let mut order: [usize; MAX_CALLS] = core::array::from_fn(|i| i);
            // in start order (an insertion sort: no alloc)
            for i in 1..nc {
                let mut k = i;
                while k > 0 && calls[order[k]].start_s < calls[order[k - 1]].start_s {
                    order.swap(k, k - 1);
                    k -= 1;
                }
            }
            for &i in order[..nc].iter() {
                let c = &calls[i];
                if c.phase != 1 || c.hz != own {
                    continue;
                }
                let start = ((c.start_s + VOICE_LAG_S) * 4800.0) as u64;
                let nldu = (c.s / 0.18 + 0.999) as u32;
                if !f.add_call_amb(c.tg, c.src, start, nldu, at[i].0, at[i].1) {
                    say(error, ecap, c"p25: calls[%.0f] overlaps another on its channel", i as f64);
                    free_tx(t);
                    return core::ptr::null_mut();
                }
                used += 1;
            }
            Chan::Fdma { f, on: false }
        }
        _ => {
            let mut td = Tdma::new(TdmaCfg {
                nac: nac as u16,
                wacn: wacn as u32,
                sysid: sysid as u16,
                scramble,
                seed: if seed >= 0.0 { Some(seed as u64) } else { None },
                voice,
                given: given4,
                ngiven: nv,
            });
            // the calls' own frames: DMR channel frames to their 49 parameter bits, then u0..u3 (12, 12, 11, 14 bits)
            let mut nomem = false;
            let (mem, total, at) = own_frames(d, ca, &calls[..nc], |c| c.phase == 2 && c.hz == own, c"ambe_hex", 9,
                core::mem::size_of::<[u16; 4]>(), &mut nomem, |m, k, b| {
                    let mut p = [0u8; 49];
                    crate::ambe::rdof_ambe_decode_frame(b.try_into().unwrap(), Some(&mut p));
                    let f = |a: usize, n: usize| p[a..a + n].iter().fold(0u16, |v, &x| v << 1 | x as u16);
                    *(m as *mut [u16; 4]).add(k) = [f(0, 12), f(12, 12), f(24, 11), f(35, 14)];
                });
            if nomem {
                say(error, ecap, c"no memory for the calls' AMBE frames", 0.0);
                free_tx(t);
                return core::ptr::null_mut();
            }
            (*t).amb = mem;
            (*t).namb = total;
            if total > 0 {
                td.amb = core::slice::from_raw_parts(mem as *const [u16; 4], total);
            }
            for (i, c) in calls[..nc].iter().enumerate() {
                if c.phase != 2 || c.hz != own {
                    continue;
                }
                let start = ((c.start_s + VOICE_LAG_S) / 0.03) as u64;
                let nvb = (c.s / 0.072 + 0.999) as u64;
                if !td.add_call_amb(c.slot, c.tg, c.src, start, nvb, at[i].0, at[i].1) {
                    say(error, ecap, c"p25: calls[%.0f] overlaps another on its slot", i as f64);
                    free_tx(t);
                    return core::ptr::null_mut();
                }
                used += 1;
            }
            let (ma, nm) = arr(d, job, c"mac");
            if nm > MAX_INJECT {
                say(error, ecap, c"p25: mac: %.0f at most", MAX_INJECT as f64);
                free_tx(t);
                return core::ptr::null_mut();
            }
            for i in 0..nm {
                let o = rdof_jat(d, ma, i as c_int);
                let mut pdu = [0u8; 21];
                let slot = num(d, o, c"slot", 0.0);
                if !text(d, o, c"hex").is_some_and(|h| hex(h, &mut pdu)) || !(slot == 0.0 || slot == 1.0) {
                    say(error, ecap, c"p25: mac[%.0f]: hex (21 octets, the CRC is added), slot 0 or 1", i as f64);
                    free_tx(t);
                    return core::ptr::null_mut();
                }
                td.inj[i] = Inject {
                    at: (num(d, o, c"at_s", 0.0).max(0.0) / 0.03) as u64,
                    lch: slot as u8,
                    sacch: flag(d, o, c"sacch", false),
                    scrambled: flag(d, o, c"scrambled", scramble),
                    pdu,
                };
            }
            td.ninj = nm;
            let sf = match text(d, job, c"records") {
                None | Some(b"none") => false,
                Some(b"sf") => true,
                _ => {
                    say(error, ecap, c"p25: records \"sf\" (a record a superframe) or \"none\"", 0.0);
                    free_tx(t);
                    return core::ptr::null_mut();
                }
            };
            Chan::Tdma { t: td, lead: false, sf, recs }
        }
    };
    let seed_v = if seed >= 0.0 {
        seed as u64
    } else {
        crate::p25code::scramble_seed(wacn as u32, sysid as u16, nac as u16)
    };
    let kind_name: &'static CStr = match chan {
        0 => c"cc",
        1 => c"fdma",
        _ => c"tdma",
    };
    core::ptr::addr_of_mut!((*t).m).write(Mod::new(kind, fs));
    core::ptr::addr_of_mut!((*t).src).write(Src { chan: chan_state, sent: 0, limit });
    core::ptr::addr_of_mut!((*t).kind).write(kind_name);
    (*t).nac = nac as u16;
    (*t).ncalls = used;
    (*t).seed = seed_v;
    (*t).scramble = scramble;
    *seconds = secs + 0.01;
    t.cast()
}

#[no_mangle]
pub unsafe extern "C" fn rdof_sigp25_tx_free(tx: *mut c_void) {
    let t = tx as *mut P25Tx;
    if !t.is_null() {
        let amb = (*t).amb;
        core::ptr::drop_in_place(t);
        free(amb.cast());
        free(t.cast());
    }
}

unsafe extern "C" fn render(ctx: *mut c_void, out: *mut f32, n: c_int) -> c_int {
    let t = &mut *(ctx as *mut P25Tx);
    let n = n.max(0) as usize;
    let out = core::slice::from_raw_parts_mut(out, 2 * n);
    t.m.render(&mut t.src, out, n) as c_int
}

unsafe extern "C" fn done(ctx: *mut c_void) -> bool {
    (*(ctx as *const P25Tx)).m.finished
}

#[no_mangle]
pub unsafe extern "C" fn rdof_sigp25_tx_src(tx: *mut c_void) -> RdofSigSrc {
    RdofSigSrc {
        freq: None,
        iq: Some(render),
        done: Some(done),
        peak_hz: 0.0,
        rate: 0.0,
        span_lo_hz: -6250.0,
        span_hi_hz: 6250.0,
        bw_hz: 0.0,
        ctx: tx,
    }
}

/// The next superframe record (records "sf"): its length, 0 none.
#[no_mangle]
pub unsafe extern "C" fn rdof_sigp25_tx_record(tx: *mut c_void, out: *mut c_char, cap: usize) -> usize {
    let r = &(*(tx as *const P25Tx)).recs;
    let rd = r.r.load(Ordering::Relaxed);
    if rd == r.w.load(Ordering::Acquire) {
        return 0;
    }
    let k = rd as usize % RECS;
    let n = r.len[k] as usize;
    if n + 1 > cap {
        return 0;
    }
    core::ptr::copy_nonoverlapping(r.buf[k].as_ptr(), out as *mut u8, n);
    *out.add(n) = 0;
    r.r.store(rd.wrapping_add(1), Ordering::Release);
    n
}

/// The job's summary members: the channel and what went out.
#[no_mangle]
pub unsafe extern "C" fn rdof_sigp25_tx_report(tx: *mut c_void, out: *mut c_char, cap: usize) -> usize {
    let t = &*(tx as *const P25Tx);
    let mut at = snprintf(
        out,
        cap,
        c",\"chan\":\"%s\",\"nac\":%d,\"baud\":%.0f,\"symbols\":%llu,\"calls\":%d,\"peak\":%.3f".as_ptr(),
        t.kind.as_ptr(),
        t.nac as c_int,
        t.m.kind.baud(),
        t.m.symbols as core::ffi::c_ulonglong,
        t.ncalls as c_int,
        sqrt(t.m.peak as f64),
    );
    if at < 0 || at as usize >= cap {
        return 0;
    }
    let rest = cap - at as usize;
    let p = out.add(at as usize);
    let m = match &t.src.chan {
        Chan::Cc { cc } => snprintf(
            p,
            rest,
            c",\"osps\":%llu,\"tsbks\":{\"broadcast\":%llu,\"grants\":%llu,\"updates\":%llu,\"client\":%llu}".as_ptr(),
            cc.n as core::ffi::c_ulonglong,
            cc.counts[0] as core::ffi::c_ulonglong,
            cc.counts[1] as core::ffi::c_ulonglong,
            cc.counts[2] as core::ffi::c_ulonglong,
            cc.counts[3] as core::ffi::c_ulonglong,
        ),
        Chan::Fdma { f, .. } => snprintf(
            p,
            rest,
            c",\"hdu\":%llu,\"ldu1\":%llu,\"ldu2\":%llu,\"tdulc\":%llu,\"voice_frames\":%llu,\"imbe_frames\":%llu"
                .as_ptr(),
            f.counts[0] as core::ffi::c_ulonglong,
            f.counts[1] as core::ffi::c_ulonglong,
            f.counts[2] as core::ffi::c_ulonglong,
            f.counts[3] as core::ffi::c_ulonglong,
            f.frames as core::ffi::c_ulonglong,
            t.namb as core::ffi::c_ulonglong,
        ),
        Chan::Tdma { t: td, .. } => snprintf(
            p,
            rest,
            c",\"slots\":%llu,\"voice_frames\":[%llu,%llu],\"scramble\":%s,\"seed\":\"0x%011llx\",\
              \"records_dropped\":%u,\"ambe_frames\":%llu"
                .as_ptr(),
            td.t as core::ffi::c_ulonglong,
            td.frames[0] as core::ffi::c_ulonglong,
            td.frames[1] as core::ffi::c_ulonglong,
            if t.scramble { c"true".as_ptr() } else { c"false".as_ptr() },
            t.seed as core::ffi::c_ulonglong,
            t.recs.dropped.load(Ordering::Relaxed) as core::ffi::c_uint,
            t.namb as core::ffi::c_ulonglong,
        ),
    };
    if m < 0 || m as usize >= rest {
        return 0;
    }
    at += m;
    if let Chan::Fdma { f, .. } = &t.src.chan {
        // each call on air: [tg, src, the carrier's voice frame count at its first frame, its frames], while room lasts
        let mut first = true;
        for c in f.calls[..f.ncalls].iter().filter(|c| c.on_air) {
            let fmt = if first { c",\"call_frames\":[[%u,%u,%llu,%u]" } else { c",[%u,%u,%llu,%u]" };
            let room = cap - at as usize;
            let k = snprintf(
                out.add(at as usize),
                room,
                fmt.as_ptr(),
                c.tg as c_uint,
                c.src as c_uint,
                c.frame0 as core::ffi::c_ulonglong,
                c.frames as c_uint,
            );
            if k < 0 || k as usize + 2 >= room {
                *out.add(at as usize) = 0;
                break;
            }
            at += k;
            first = false;
        }
        if !first {
            *out.add(at as usize) = b']' as c_char;
            *out.add(at as usize + 1) = 0;
            at += 1;
        }
    }
    at as usize
}

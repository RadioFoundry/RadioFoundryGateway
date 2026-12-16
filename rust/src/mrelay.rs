// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A P25, NXDN, D-STAR or YSF repeater with no network, on an MMDVM modem in that mode (rdof/mrelay.h): each frame
//! the modem hears goes back to it to send, as heard. The modem's own firmware demodulates and modulates; the input's
//! NAC or RAN, its status symbols and any bit errors pass through; nothing is decoded but the P25 NID's NAC and DUID
//! and the D-STAR header. On one frequency, a parrot: the call is held in the caller's store and played back after it
//! ends. Rust only: no C twin.
//!
//! The modem hands a P25, NXDN or YSF frame up as {tag, frame (sync first) [, RSSI hi, lo]} and takes one to send as
//! {tag, frame}, the tag skipped. YSF has no end command: its terminator is a frame like the others. A P25 transmission's first frame comes as a header (P25_HDR) at its own length; every frame
//! after it as an LDU (P25_LDU) of 216 bytes, a terminator too, which is cut here to its own length. D-STAR has no tag:
//! a header's 41 bytes or a voice frame's 12 [, RSSI hi, lo], and an EOT with no payload.

use core::ffi::{c_char, c_int};
use core::fmt::Write;

use crate::bits::{slice, slice_mut};

const P25_HDR: u8 = 0x30;
const P25_LDU: u8 = 0x31;
const P25_LOST: u8 = 0x32;
const NXDN_DATA: u8 = 0x40;
const NXDN_LOST: u8 = 0x41;
const DSTAR_HEADER: u8 = 0x10;
const DSTAR_DATA: u8 = 0x11;
const DSTAR_LOST: u8 = 0x12;
const DSTAR_EOT: u8 = 0x13;
const YSF_DATA: u8 = 0x20;
const YSF_LOST: u8 = 0x21;
const MODE_DSTAR: c_int = 1;
const MODE_YSF: c_int = 3;
const MODE_P25: c_int = 4;
const MODE_NXDN: c_int = 5;

const P25_LDU_BYTES: usize = 216;
const NXDN_BYTES: usize = 48;
const YSF_BYTES: usize = 120;
/// sync 6 bytes, then the NAC (12 bits) and DUID (4 bits)
const P25_NID_END: usize = 8;
pub const DSTAR_HEADER_BYTES: usize = 41;
pub const DSTAR_FRAME_BYTES: usize = 12;
/// rdof/mrelay.h's RDOF_MRELAY_PARROT_DELAY_S and RDOF_MRELAY_LEAD_S
pub const PARROT_DELAY_S: f64 = 1.0;
pub const LEAD_S: f64 = 0.2;
/// A frame's air time in the parrot's playback: D-STAR's voice frame, YSF's, NXDN's, a P25 LDU.
fn frame_s(mode: c_int) -> f64 {
    match mode {
        MODE_DSTAR => 0.02,
        MODE_YSF => 0.1,
        MODE_NXDN => 0.08,
        _ => 0.18,
    }
}

/// A frame's air time from its length (n bytes with the modem's tag byte): YSF and P25 at 9600 bit/s, NXDN at 4800;
/// D-STAR a voice frame's (its header counts as one: the voice frames start at once).
fn frame_air(mode: c_int, n: usize) -> f64 {
    let bits = (n.saturating_sub(1) * 8) as f64;
    match mode {
        MODE_YSF | MODE_P25 => bits / 9600.0,
        MODE_NXDN => bits / 4800.0,
        _ => frame_s(mode),
    }
}

pub const DUID_HDU: c_int = 0x0;
pub const DUID_TDU: c_int = 0x3;
pub const DUID_LDU1: c_int = 0x5;
pub const DUID_TSDU: c_int = 0x7;
pub const DUID_LDU2: c_int = 0xA;
pub const DUID_PDU: c_int = 0xC;
pub const DUID_TDULC: c_int = 0xF;

/// rdof_mrelay_t
#[repr(C)]
pub struct RdofMrelay {
    pub mode: c_int,
    pub in_call: bool,
    pub frames: i64,
    pub lost: i64,
    pub calls: i64,
    pub store: *mut u8,
    pub cap: usize,
    pub used: usize,
    pub play: usize,
    pub play_k: i64,
    pub play_t0: f64,
    pub pending: bool,
    pub playing: bool,
    pub played: i64,
    pub dropped: i64,
    pub repeat: i32,
    pub play_air: f64,
    pub last_air: f64,
    pub play_end: f64,
}

/// rdof_mrelay_heard_t
#[repr(C)]
#[derive(Default, Debug, PartialEq)]
pub struct RdofMrelayHeard {
    pub duid: c_int,
    pub nac: c_int,
    pub rssi: c_int,
    pub lost: bool,
    pub start: bool,
    pub end: bool,
    pub send: bool,
}

/// rdof_dstar_header_t
#[repr(C)]
#[derive(Default, Debug)]
pub struct RdofDstarHeader {
    pub flags: [u8; 3],
    pub rpt2: [c_char; 9],
    pub rpt1: [c_char; 9],
    pub ur: [c_char; 9],
    pub my: [c_char; 9],
    pub sfx: [c_char; 5],
    pub crc: u16,
    pub crc_ok: bool,
}

fn none() -> RdofMrelayHeard {
    RdofMrelayHeard { duid: -1, nac: -1, rssi: -1, ..Default::default() }
}

#[no_mangle]
pub extern "C" fn rdof_mrelay_init(r: &mut RdofMrelay, mode: c_int) {
    *r = RdofMrelay {
        mode,
        in_call: false,
        frames: 0,
        lost: 0,
        calls: 0,
        store: core::ptr::null_mut(),
        cap: 0,
        used: 0,
        play: 0,
        play_k: 0,
        play_t0: 0.0,
        pending: false,
        playing: false,
        played: 0,
        dropped: 0,
        repeat: 0,
        play_air: 0.0,
        last_air: 0.0,
        play_end: 0.0,
    };
}

#[no_mangle]
pub extern "C" fn rdof_mrelay_init_parrot(r: &mut RdofMrelay, mode: c_int, store: *mut u8, cap: usize) {
    rdof_mrelay_init(r, mode);
    r.store = store;
    r.cap = if store.is_null() { 0 } else { cap };
}

/// A P25 frame's length by its DUID (a PDU's header block only); None: as heard.
fn p25_len(duid: c_int) -> Option<usize> {
    match duid {
        DUID_HDU => Some(99),
        DUID_TDU => Some(18),
        DUID_LDU1 | DUID_LDU2 => Some(P25_LDU_BYTES),
        DUID_TSDU | DUID_PDU => Some(45),
        DUID_TDULC => Some(54),
        _ => None,
    }
}

fn rssi_at(p: &[u8], at: usize) -> c_int {
    match p.get(at..at + 2) {
        Some(&[hi, lo]) => c_int::from(u16::from_be_bytes([hi, lo])),
        _ => -1,
    }
}

/// D-STAR's header CRC: CRC-CCITT, bits in LSB first (polynomial 0x8408 reflected), 0xFFFF in, inverted out.
pub fn dstar_crc(p: &[u8]) -> u16 {
    let mut crc: u16 = 0xFFFF;
    for &b in p {
        crc ^= u16::from(b);
        for _ in 0..8 {
            crc = if crc & 1 != 0 { (crc >> 1) ^ 0x8408 } else { crc >> 1 };
        }
    }
    !crc
}

/// A callsign field's bytes as printable ASCII, '?' for anything else and for '"' and '\\', NUL terminated.
fn callsign<const N: usize>(p: &[u8]) -> [c_char; N] {
    let mut out = [0 as c_char; N];
    for (o, &b) in out.iter_mut().zip(p.iter().take(N - 1)) {
        *o = if (0x20..0x7F).contains(&b) && b != b'"' && b != b'\\' { b as c_char } else { b'?' as c_char };
    }
    out
}

/// A D-STAR header's fields: flags 3 bytes, RPT2 8, RPT1 8, UR 8, MY 8, the suffix 4, the CRC 2 (low byte first).
pub fn dstar_header(p: &[u8]) -> Option<RdofDstarHeader> {
    if p.len() < DSTAR_HEADER_BYTES {
        return None;
    }
    let crc = u16::from_le_bytes([p[39], p[40]]);
    Some(RdofDstarHeader {
        flags: [p[0], p[1], p[2]],
        rpt2: callsign(&p[3..11]),
        rpt1: callsign(&p[11..19]),
        ur: callsign(&p[19..27]),
        my: callsign(&p[27..35]),
        sfx: callsign(&p[35..39]),
        crc,
        crc_ok: dstar_crc(&p[..39]) == crc,
    })
}

impl RdofMrelay {
    fn lost(&mut self, h: &mut RdofMrelayHeard) {
        h.lost = true;
        h.end = self.in_call;
        self.in_call = false;
        self.lost += 1;
    }

    fn parrot(&self) -> bool {
        !self.store.is_null() && self.cap > 0
    }

    /// The call's first frame: a parrot starts a new call in its store.
    fn begin(&mut self, h: &mut RdofMrelayHeard) {
        if !self.in_call {
            h.start = true;
            self.in_call = true;
            self.calls += 1;
            if self.parrot() {
                self.used = 0;
                self.pending = false;
            }
        }
    }

    /// A frame into the parrot's store as {command, length, bytes}.
    fn hold(&mut self, cmd: u8, p: &[u8]) {
        let need = 2 + p.len();
        if self.used + need > self.cap || p.len() > 255 {
            self.dropped += 1;
            return;
        }
        // SAFETY: store holds cap bytes (rdof_mrelay_init_parrot's contract)
        let store = unsafe { slice_mut(self.store, self.cap) };
        store[self.used] = cmd;
        store[self.used + 1] = p.len() as u8;
        store[self.used + 2..self.used + need].copy_from_slice(p);
        self.used += need;
    }

    /// A D-STAR frame: relayed (out[..n]), or held (a parrot: n 0, nothing sent).
    fn dstar(&mut self, cmd: u8, p: &[u8], out: &mut [u8]) -> Option<(u8, usize, RdofMrelayHeard)> {
        let mut h = none();
        let parrot = self.parrot();
        if parrot && self.playing {
            // its own playback (a duplex modem hears it), or another station meanwhile: not held
            if cmd == DSTAR_HEADER || cmd == DSTAR_DATA {
                h.rssi = rssi_at(p, if cmd == DSTAR_HEADER { DSTAR_HEADER_BYTES } else { DSTAR_FRAME_BYTES });
                self.frames += 1;
            }
            return Some((cmd, 0, h));
        }
        let n = match cmd {
            DSTAR_LOST => {
                let was = self.in_call;
                self.lost(&mut h);
                self.pending |= parrot && was && self.used > 0;
                if was && !parrot {
                    h.send = true; // the transmission ends with the input
                    return Some((DSTAR_EOT, 0, h));
                }
                return Some((cmd, 0, h));
            }
            DSTAR_EOT => {
                h.end = self.in_call;
                self.in_call = false;
                self.pending |= parrot && h.end && self.used > 0;
                h.send = h.end && !parrot;
                return Some((cmd, 0, h));
            }
            DSTAR_HEADER if p.len() >= DSTAR_HEADER_BYTES => {
                h.rssi = rssi_at(p, DSTAR_HEADER_BYTES);
                // a header mid-call starts a new one (a radio that never sent its EOT)
                if self.in_call {
                    self.in_call = false;
                }
                DSTAR_HEADER_BYTES
            }
            DSTAR_DATA if p.len() >= DSTAR_FRAME_BYTES => {
                h.rssi = rssi_at(p, DSTAR_FRAME_BYTES);
                DSTAR_FRAME_BYTES
            }
            _ => return None,
        };
        self.frames += 1;
        self.begin(&mut h);
        if parrot {
            self.hold(cmd, &p[..n]);
            return Some((cmd, 0, h));
        }
        if n > out.len() {
            return None;
        }
        out[..n].copy_from_slice(&p[..n]);
        h.send = true;
        Some((cmd, n, h))
    }

    /// rdof_mrelay_heard on slices: the frame to send back (out[..n] when h.send) and what was heard; None: not this
    /// mode's frame.
    pub fn heard(&mut self, cmd: u8, p: &[u8], out: &mut [u8]) -> Option<(u8, usize, RdofMrelayHeard)> {
        if self.mode == MODE_DSTAR {
            return self.dstar(cmd, p, out);
        }
        let mut h = none();
        let parrot = self.parrot();
        let n = match (self.mode, cmd) {
            (MODE_P25, P25_LOST) | (MODE_NXDN, NXDN_LOST) | (MODE_YSF, YSF_LOST) => {
                if parrot && self.playing {
                    return Some((cmd, 0, h));
                }
                let was = self.in_call;
                self.lost(&mut h);
                self.pending |= parrot && was && self.used > 0;
                return Some((cmd, 0, h));
            }
            (MODE_P25, P25_HDR | P25_LDU) if p.len() > P25_NID_END => {
                h.nac = (c_int::from(p[1 + 6]) << 4) | c_int::from(p[1 + 7] >> 4);
                h.duid = c_int::from(p[1 + 7] & 0x0F);
                let mut n = p.len() - 1;
                if cmd == P25_LDU {
                    h.rssi = rssi_at(p, 1 + P25_LDU_BYTES);
                    n = n.min(P25_LDU_BYTES);
                }
                p25_len(h.duid).map_or(n, |want| n.min(want))
            }
            (MODE_NXDN, NXDN_DATA) if p.len() > NXDN_BYTES => {
                h.rssi = rssi_at(p, 1 + NXDN_BYTES);
                NXDN_BYTES
            }
            (MODE_YSF, YSF_DATA) if p.len() > YSF_BYTES => {
                h.rssi = rssi_at(p, 1 + YSF_BYTES);
                YSF_BYTES
            }
            _ => return None,
        };
        if 1 + n > out.len() {
            return None;
        }
        self.frames += 1;
        if parrot && self.playing {
            // its own playback (a duplex modem hears it), or another station meanwhile: not held
            return Some((cmd, 0, h));
        }
        out[0] = 0; // the tag: the modem skips it
        out[1..=n].copy_from_slice(&p[1..=n]);
        self.begin(&mut h);
        if parrot {
            self.hold(cmd, &out[..=n]);
        } else {
            h.send = true;
        }
        if h.duid == DUID_TDU || h.duid == DUID_TDULC {
            h.end = true;
            self.in_call = false;
            self.pending |= parrot && self.used > 0;
        }
        Some((cmd, if parrot { 0 } else { 1 + n }, h))
    }

    /// rdof_mrelay_next on slices: the parrot's next frame due at now, or None.
    pub fn next(&mut self, now: f64, out: &mut [u8]) -> Option<(u8, usize, RdofMrelayHeard)> {
        if !self.parrot() {
            return None;
        }
        if self.pending && !self.playing {
            if self.play_t0 == 0.0 {
                self.play_t0 = now + PARROT_DELAY_S;
            }
            if now < self.play_t0 {
                return None;
            }
            self.playing = true;
            self.pending = false;
            self.play = 0;
            self.play_k = 0;
            self.play_air = 0.0;
            self.last_air = 0.0;
        }
        if !self.playing {
            return None;
        }
        let mut h = none();
        if self.play >= self.used && self.repeat > 0 && self.used > 0 {
            // a loaded sequence's next time through, in the same key-up
            self.repeat -= 1;
            self.play = 0;
        }
        if self.play >= self.used {
            self.play_end = self.play_t0 + self.play_air + self.last_air;
            self.play_air = 0.0;
            self.last_air = 0.0;
            // the call played back: the transmission ends (D-STAR with its EOT; the others with their own last frame)
            self.playing = false;
            self.used = 0;
            self.play_t0 = 0.0;
            h.end = true;
            h.send = self.mode == MODE_DSTAR;
            return Some((if h.send { DSTAR_EOT } else { 0 }, 0, h));
        }
        // the first frame at the start, each one as the one before it starts on the air, LEAD_S ahead of that (the
        // air time of the frames before it, from their lengths)
        let due = if self.play_k == 0 { self.play_t0 } else { self.play_t0 + self.play_air - LEAD_S };
        if now < due {
            return None;
        }
        // SAFETY: store holds cap bytes; play < used <= cap
        let store = unsafe { slice(self.store, self.cap) };
        let cmd = store[self.play];
        let n = usize::from(store[self.play + 1]);
        if n > out.len() {
            return None;
        }
        out[..n].copy_from_slice(&store[self.play + 2..self.play + 2 + n]);
        self.play += 2 + n;
        self.play_air += self.last_air;
        self.last_air = frame_air(self.mode, n);
        h.start = self.play_k == 0;
        h.send = true;
        self.play_k += 1;
        self.played += 1;
        Some((cmd, n, h))
    }
}

const YSF_SYNC: [u8; 5] = [0xD4, 0x71, 0xC9, 0x63, 0x4D];
const P25_SYNC: [u8; 6] = [0x55, 0x75, 0xF5, 0xFF, 0x77, 0xFF];

/// Whole frames of mode's air back to back, sync included (rdof_mrelay_check): each one's modem command and bytes to
/// each, in order; the count, or Err with why written to w.
fn air_frames(mode: c_int, b: &[u8], w: &mut impl Write, mut each: impl FnMut(u8, &[u8])) -> Result<usize, ()> {
    let mut at = 0;
    let mut k = 0;
    if b.is_empty() {
        let _ = write!(w, "no frames");
        return Err(());
    }
    while at < b.len() {
        let rest = &b[at..];
        let (cmd, n) = match mode {
            MODE_YSF => {
                if rest.len() < YSF_BYTES || rest[..5] != YSF_SYNC {
                    let _ = write!(w, "frame {k} at byte {at}: YSF frames are {YSF_BYTES} bytes from the sync ");
                    let _ = write!(w, "d471c9634d");
                    return Err(());
                }
                (YSF_DATA, YSF_BYTES)
            }
            MODE_NXDN => {
                if rest.len() < NXDN_BYTES || rest[0] != 0xCD || rest[1] != 0xF5 || rest[2] >> 4 != 0x9 {
                    let _ = write!(w, "frame {k} at byte {at}: NXDN frames are {NXDN_BYTES} bytes from the sync cdf59");
                    return Err(());
                }
                (NXDN_DATA, NXDN_BYTES)
            }
            MODE_P25 => {
                if rest.len() < P25_NID_END || rest[..6] != P25_SYNC {
                    let _ = write!(w, "frame {k} at byte {at}: a P25 frame starts with the sync ");
                    let _ = write!(w, "5575f5ff77ff and its NID");
                    return Err(());
                }
                let duid = c_int::from(rest[7] & 0x0F);
                let n = match p25_len(duid) {
                    Some(n) if duid != DUID_PDU => n,
                    _ => {
                        let _ = write!(w, "frame {k} at byte {at}: DUID {duid:#x}: ");
                        let _ = write!(w, "an HDU, LDU1, LDU2, TDU, TDULC or TSDU");
                        return Err(());
                    }
                };
                if rest.len() < n {
                    let _ = write!(w, "frame {k} at byte {at}: DUID {duid:#x} is {n} bytes, {} left", rest.len());
                    return Err(());
                }
                (if duid == DUID_HDU { P25_HDR } else { P25_LDU }, n)
            }
            _ => {
                let _ = write!(w, "the modem sends YSF, P25 or NXDN frames");
                return Err(());
            }
        };
        each(cmd, &rest[..n]);
        at += n;
        k += 1;
    }
    Ok(k)
}

/// Text into a C buffer, NUL terminated, cut when full.
struct Why<'a> {
    b: &'a mut [u8],
    n: usize,
}

impl Write for Why<'_> {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &c in s.as_bytes() {
            if self.n + 1 < self.b.len() {
                self.b[self.n] = c;
                self.n += 1;
            }
        }
        if self.n < self.b.len() {
            self.b[self.n] = 0;
        }
        Ok(())
    }
}

/// The air time of b's frames once through (rdof_mrelay_check's seconds).
fn air_seconds(mode: c_int, b: &[u8]) -> f64 {
    let mut s = 0.0;
    let _ = air_frames(mode, b, &mut Why { b: &mut [], n: 0 }, |_, f| s += frame_air(mode, f.len() + 1));
    s
}

/// rdof_mrelay_check
#[no_mangle]
pub unsafe extern "C" fn rdof_mrelay_check(
    mode: c_int,
    b: *const u8,
    n: usize,
    seconds: &mut f64,
    why: *mut c_char,
    cap: usize,
) -> c_int {
    let b = slice(b, n);
    let mut w = Why { b: slice_mut(why as *mut u8, cap), n: 0 };
    let _ = w.write_str("");
    *seconds = 0.0;
    match air_frames(mode, b, &mut w, |_, _| {}) {
        Ok(k) => {
            *seconds = air_seconds(mode, b);
            k as c_int
        }
        Err(()) => -1,
    }
}

impl RdofMrelay {
    /// rdof_mrelay_load on a slice: the frames into the parrot's store, played from now, repeat more times after.
    pub fn load(&mut self, b: &[u8], repeat: i32, now: f64) -> c_int {
        if !self.parrot() {
            return -1;
        }
        self.used = 0;
        let mut fits = true;
        let mut tmp = [0u8; 1 + P25_LDU_BYTES];
        let mode = self.mode;
        let mut sink = Why { b: &mut [], n: 0 };
        let mut frames = 0usize;
        let r = air_frames(mode, b, &mut sink, |cmd, f| {
            tmp[0] = 0; // the tag: the modem skips it
            tmp[1..=f.len()].copy_from_slice(f);
            let before = self.dropped;
            self.hold(cmd, &tmp[..=f.len()]);
            fits &= self.dropped == before;
            frames += 1;
        });
        if r.is_err() || !fits {
            self.used = 0;
            return -1;
        }
        self.repeat = repeat.max(0);
        self.in_call = false;
        self.playing = false;
        self.pending = true;
        self.play_t0 = if now > 0.0 { now } else { f64::MIN_POSITIVE };
        self.play_end = 0.0;
        frames as c_int
    }
}

/// rdof_mrelay_load
#[no_mangle]
pub unsafe extern "C" fn rdof_mrelay_load(
    r: &mut RdofMrelay,
    b: *const u8,
    n: usize,
    repeat: c_int,
    now: f64,
) -> c_int {
    r.load(slice(b, n), repeat, now)
}

#[no_mangle]
pub unsafe extern "C" fn rdof_mrelay_heard(
    r: &mut RdofMrelay,
    cmd: u8,
    p: *const u8,
    len: usize,
    out_cmd: &mut u8,
    out: *mut u8,
    cap: usize,
    out_len: &mut usize,
    h: &mut RdofMrelayHeard,
) -> bool {
    *out_len = 0;
    *h = none();
    match r.heard(cmd, slice(p, len), slice_mut(out, cap)) {
        Some((c, n, heard)) => {
            *out_cmd = c;
            *out_len = n;
            *h = heard;
            true
        }
        None => false,
    }
}

#[no_mangle]
pub unsafe extern "C" fn rdof_mrelay_next(
    r: &mut RdofMrelay,
    now: f64,
    out_cmd: &mut u8,
    out: *mut u8,
    cap: usize,
    out_len: &mut usize,
    h: &mut RdofMrelayHeard,
) -> bool {
    *out_len = 0;
    *h = none();
    match r.next(now, slice_mut(out, cap)) {
        Some((c, n, next)) => {
            *out_cmd = c;
            *out_len = n;
            *h = next;
            true
        }
        None => false,
    }
}

#[no_mangle]
pub unsafe extern "C" fn rdof_dstar_header(p: *const u8, len: usize, h: &mut RdofDstarHeader) -> bool {
    match dstar_header(slice(p, len)) {
        Some(d) => {
            *h = d;
            true
        }
        None => false,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn blank() -> RdofMrelay {
        RdofMrelay {
            mode: 0,
            in_call: false,
            frames: 0,
            lost: 0,
            calls: 0,
            store: core::ptr::null_mut(),
            cap: 0,
            used: 0,
            play: 0,
            play_k: 0,
            play_t0: 0.0,
            pending: false,
            playing: false,
            played: 0,
            dropped: 0,
            repeat: 0,
            play_air: 0.0,
            last_air: 0.0,
            play_end: 0.0,
        }
    }

    fn relay(mode: c_int) -> RdofMrelay {
        let mut r = blank();
        rdof_mrelay_init(&mut r, mode);
        r
    }

    /// A D-STAR header with its CRC: flags, RPT2, RPT1, UR, MY, suffix.
    fn dheader(my: &[u8; 8], ur: &[u8; 8]) -> std::vec::Vec<u8> {
        let mut v = std::vec![0x00u8, 0x00, 0x00];
        v.extend_from_slice(b"DIRECT  ");
        v.extend_from_slice(b"DIRECT  ");
        v.extend_from_slice(ur);
        v.extend_from_slice(my);
        v.extend_from_slice(b"DM32");
        let crc = dstar_crc(&v);
        v.extend_from_slice(&crc.to_le_bytes());
        v
    }

    fn dframe(k: u8, rssi: Option<u16>) -> std::vec::Vec<u8> {
        let mut v: std::vec::Vec<u8> = (0..12).map(|i| k.wrapping_mul(13).wrapping_add(i)).collect();
        if let Some(r) = rssi {
            v.extend_from_slice(&r.to_be_bytes());
        }
        v
    }

    fn cstr(c: &[c_char]) -> std::string::String {
        c.iter().take_while(|&&b| b != 0).map(|&b| b as u8 as char).collect()
    }

    #[test]
    fn dstar_crc_is_x25() {
        // CRC-16/X-25's check value
        assert_eq!(dstar_crc(b"123456789"), 0x906E);
    }

    #[test]
    fn dstar_header_fields_and_crc() {
        let mut v = dheader(b"N0CALL  ", b"CQCQCQ  ");
        let h = dstar_header(&v).unwrap();
        assert!(h.crc_ok);
        assert_eq!(cstr(&h.my), "N0CALL  ");
        assert_eq!(cstr(&h.ur), "CQCQCQ  ");
        assert_eq!(cstr(&h.rpt1), "DIRECT  ");
        assert_eq!(cstr(&h.sfx), "DM32");
        v[30] = b'"';
        let h = dstar_header(&v).unwrap();
        assert!(!h.crc_ok);
        assert_eq!(cstr(&h.my), "N0C?LL  ");
        assert!(dstar_header(&v[..40]).is_none());
    }

    #[test]
    fn dstar_relayed_as_heard() {
        let mut r = relay(MODE_DSTAR);
        let mut out = [0u8; 256];
        let mut hdr = dheader(b"N0CALL  ", b"CQCQCQ  ");
        hdr.extend_from_slice(&[0x01, 0x20]);
        let (c, n, h) = r.heard(DSTAR_HEADER, &hdr, &mut out).unwrap();
        assert_eq!((c, n, h.start, h.send, h.rssi), (DSTAR_HEADER, 41, true, true, 0x120));
        assert_eq!(&out[..41], &hdr[..41]);
        let f = dframe(1, Some(9));
        let (c, n, h) = r.heard(DSTAR_DATA, &f, &mut out).unwrap();
        assert_eq!((c, n, h.start, h.rssi), (DSTAR_DATA, 12, false, 9));
        assert_eq!(&out[..12], &f[..12]);
        let (c, n, h) = r.heard(DSTAR_EOT, &[], &mut out).unwrap();
        assert_eq!((c, n, h.end, h.send), (DSTAR_EOT, 0, true, true));
        // a late entry (no header) keys too; a loss sends the EOT that ends it
        let (_, _, h) = r.heard(DSTAR_DATA, &dframe(2, None), &mut out).unwrap();
        assert!(h.start);
        let (c, n, h) = r.heard(DSTAR_LOST, &[], &mut out).unwrap();
        assert_eq!((c, n, h.lost, h.end, h.send), (DSTAR_EOT, 0, true, true, true));
        let (_, _, h) = r.heard(DSTAR_LOST, &[], &mut out).unwrap();
        assert!(!h.send && !h.end);
        assert!(r.heard(DSTAR_DATA, &dframe(3, None)[..11], &mut out).is_none());
        assert!(r.heard(P25_LDU, &p25(1, 5, 216, None), &mut out).is_none());
        assert_eq!((r.frames, r.calls, r.lost), (3, 2, 2));
    }

    #[test]
    fn dstar_parrot_plays_the_call_back() {
        let mut store = [0u8; 400];
        let mut r = blank();
        rdof_mrelay_init_parrot(&mut r, MODE_DSTAR, store.as_mut_ptr(), store.len());
        let mut out = [0u8; 256];
        let hdr = dheader(b"N0CALL  ", b"CQCQCQ  ");
        let (_, n, h) = r.heard(DSTAR_HEADER, &hdr, &mut out).unwrap();
        assert!(h.start && !h.send && n == 0);
        let frames: std::vec::Vec<_> = (0..20).map(|k| dframe(k, Some(5))).collect();
        for f in &frames {
            let (_, _, h) = r.heard(DSTAR_DATA, f, &mut out).unwrap();
            assert!(!h.send);
        }
        assert!(r.next(10.0, &mut out).is_none(), "nothing before the call ends");
        let (_, _, h) = r.heard(DSTAR_EOT, &[], &mut out).unwrap();
        assert!(h.end && !h.send);
        assert!(r.next(10.0, &mut out).is_none(), "the playback starts PARROT_DELAY_S after");
        assert!(r.next(10.5, &mut out).is_none());
        let (c, n, h) = r.next(11.0, &mut out).unwrap();
        assert_eq!((c, n, h.start, h.send), (DSTAR_HEADER, 41, true, true));
        assert_eq!(&out[..41], &hdr[..]);
        // LEAD_S ahead: 11 voice frames due at once (0.2 s / 20 ms, and the first), then one each 20 ms
        let mut k = 0;
        while let Some((c, n, h)) = r.next(11.0, &mut out) {
            assert_eq!((c, n, h.start), (DSTAR_DATA, 12, false));
            assert_eq!(&out[..12], &frames[k][..12]);
            k += 1;
        }
        assert_eq!(k, 11);
        assert!(r.next(11.019, &mut out).is_none());
        assert!(r.next(11.0201, &mut out).is_some());
        let mut t = 11.02;
        let mut end = None;
        while end.is_none() {
            t += 0.02;
            while let Some((c, _, h)) = r.next(t, &mut out) {
                if c == DSTAR_EOT {
                    end = Some(h);
                    break;
                }
                k += 1;
            }
        }
        assert_eq!(k + 1, 20);
        let h = end.unwrap();
        assert!(h.end && h.send);
        assert!(r.next(t + 5.0, &mut out).is_none());
        assert_eq!((r.played, r.calls, r.dropped), (21, 1, 0));
        // a second call, longer than the store: the rest is dropped, what fits plays
        r.heard(DSTAR_HEADER, &hdr, &mut out).unwrap();
        for k in 0..40 {
            r.heard(DSTAR_DATA, &dframe(k, None), &mut out).unwrap();
        }
        r.heard(DSTAR_LOST, &[], &mut out).unwrap();
        assert_eq!(r.dropped, 40 - (400 - 43) / 14);
        let mut n = 0;
        let mut t = 100.0;
        loop {
            t += 0.02;
            match r.next(t, &mut out) {
                Some((DSTAR_EOT, ..)) => break,
                Some(_) => n += 1,
                None => assert!(t < 110.0),
            }
        }
        assert_eq!(n, 1 + (400 - 43) / 14);
    }

    /// A P25 frame as the modem hands it up: tag, sync, NID (nac, duid), then filler to len bytes, then RSSI.
    fn p25(nac: u16, duid: u8, frame_len: usize, rssi: Option<u16>) -> std::vec::Vec<u8> {
        let mut v = std::vec![0x01u8, 0x55, 0x75, 0xF5, 0xFF, 0x77, 0xFF, (nac >> 4) as u8, ((nac as u8) << 4) | duid];
        while v.len() < 1 + frame_len {
            v.push(v.len() as u8);
        }
        if let Some(r) = rssi {
            v.extend_from_slice(&r.to_be_bytes());
        }
        v
    }

    #[test]
    fn p25_call_relayed_as_heard() {
        let mut r = relay(MODE_P25);
        let mut out = [0u8; 256];
        let hdu = p25(0x293, 0x0, 99, None);
        let (c, n, h) = r.heard(P25_HDR, &hdu, &mut out).unwrap();
        assert_eq!((c, n), (P25_HDR, 100));
        assert_eq!(out[0], 0);
        assert_eq!(&out[1..100], &hdu[1..100]);
        assert_eq!((h.nac, h.duid, h.start, h.end, h.rssi), (0x293, 0, true, false, -1));
        let ldu = p25(0x293, 0x5, 216, Some(0x1234));
        let (c, n, h) = r.heard(P25_LDU, &ldu, &mut out).unwrap();
        assert_eq!((c, n), (P25_LDU, 217));
        assert_eq!(&out[1..217], &ldu[1..217]);
        assert_eq!((h.duid, h.rssi, h.start), (0x5, 0x1234, false));
        // a terminator in an LDU's length: cut to its own 18 bytes, and the call ends
        let tdu = p25(0x293, 0x3, 216, Some(7));
        let (_, n, h) = r.heard(P25_LDU, &tdu, &mut out).unwrap();
        assert_eq!(n, 19);
        assert!(h.end && !r.in_call);
        assert_eq!((r.frames, r.calls), (3, 1));
    }

    #[test]
    fn p25_loss_ends_a_call_once() {
        let mut r = relay(MODE_P25);
        let mut out = [0u8; 256];
        r.heard(P25_LDU, &p25(1, 0xA, 216, None), &mut out).unwrap();
        let (_, n, h) = r.heard(P25_LOST, &[], &mut out).unwrap();
        assert_eq!(n, 0);
        assert!(h.lost && h.end);
        let (_, _, h) = r.heard(P25_LOST, &[], &mut out).unwrap();
        assert!(h.lost && !h.end);
        assert_eq!(r.lost, 2);
    }

    #[test]
    fn nxdn_frames_and_wrong_mode() {
        let mut r = relay(MODE_NXDN);
        let mut out = [0u8; 256];
        let mut f = std::vec![0x00u8];
        f.extend((0..48).map(|i| i as u8 ^ 0x5A));
        f.extend_from_slice(&[0x00, 0x42]);
        let (c, n, h) = r.heard(NXDN_DATA, &f, &mut out).unwrap();
        assert_eq!((c, n, h.rssi, h.duid, h.start), (NXDN_DATA, 49, 0x42, -1, true));
        assert_eq!(&out[1..49], &f[1..49]);
        assert!(r.heard(P25_LDU, &p25(1, 5, 216, None), &mut out).is_none());
        assert!(r.heard(NXDN_DATA, &f[..30], &mut out).is_none());
        assert!(relay(MODE_P25).heard(NXDN_DATA, &f, &mut out).is_none());
    }

    /// A YSF frame as the modem hands it up: tag, sync, then filler, then RSSI.
    fn ysf(k: u8, rssi: Option<u16>) -> std::vec::Vec<u8> {
        let mut v = std::vec![0x01u8, 0xD4, 0x71, 0xC9, 0x63, 0x4D];
        while v.len() < 1 + YSF_BYTES {
            v.push((v.len() as u8).wrapping_add(k));
        }
        if let Some(r) = rssi {
            v.extend_from_slice(&r.to_be_bytes());
        }
        v
    }

    #[test]
    fn ysf_relayed_as_heard() {
        let mut r = relay(MODE_YSF);
        let mut out = [0u8; 256];
        let f = ysf(1, Some(0x99));
        let (c, n, h) = r.heard(YSF_DATA, &f, &mut out).unwrap();
        assert_eq!((c, n, h.rssi, h.start, h.send), (YSF_DATA, 121, 0x99, true, true));
        assert_eq!(out[0], 0);
        assert_eq!(&out[1..121], &f[1..121]);
        let (_, _, h) = r.heard(YSF_DATA, &ysf(2, None), &mut out).unwrap();
        assert!(!h.start && h.rssi == -1);
        let (_, n, h) = r.heard(YSF_LOST, &[], &mut out).unwrap();
        assert!(n == 0 && h.lost && h.end && !h.send);
        assert!(r.heard(YSF_DATA, &f[..100], &mut out).is_none());
        assert!(r.heard(NXDN_DATA, &f, &mut out).is_none());
        assert_eq!((r.frames, r.calls, r.lost), (2, 1, 1));
    }

    #[test]
    fn ysf_parrot_plays_the_call_back() {
        let mut store = [0u8; 4096];
        let mut r = blank();
        rdof_mrelay_init_parrot(&mut r, MODE_YSF, store.as_mut_ptr(), store.len());
        let mut out = [0u8; 256];
        let frames: std::vec::Vec<_> = (0..10).map(|k| ysf(k, Some(3))).collect();
        for f in &frames {
            let (_, n, h) = r.heard(YSF_DATA, f, &mut out).unwrap();
            assert!(n == 0 && !h.send);
        }
        assert!(r.next(5.0, &mut out).is_none(), "nothing before the call ends");
        let (_, _, h) = r.heard(YSF_LOST, &[], &mut out).unwrap();
        assert!(h.end && !h.send);
        assert!(r.next(5.0, &mut out).is_none());
        // at 6.0: the first frame, and the next LEAD_S ahead (due 5.8, 5.9, 6.0)
        let mut k = 0;
        while let Some((c, n, h)) = r.next(6.0, &mut out) {
            assert_eq!((c, n, h.start, h.send), (YSF_DATA, 121, k == 0, true));
            assert_eq!(out[0], 0);
            assert_eq!(&out[1..121], &frames[k][1..121]);
            k += 1;
        }
        assert_eq!(k, 4);
        assert!(r.next(6.099, &mut out).is_none());
        let mut t = 6.1;
        let end = loop {
            match r.next(t, &mut out) {
                Some((_, _, h)) if h.end => break h,
                Some(_) => k += 1,
                None => t += 0.1,
            }
        };
        assert_eq!(k, 10);
        assert!(!end.send, "no end command: the call's own last frame ended it");
        // its own playback heard meanwhile isn't held
        assert_eq!((r.played, r.calls, r.dropped), (10, 1, 0));
    }

    fn ysf_frame(k: u8) -> std::vec::Vec<u8> {
        let mut f = std::vec![k; YSF_BYTES];
        f[..5].copy_from_slice(&YSF_SYNC);
        f
    }

    fn p25_frame(duid: u8, n: usize) -> std::vec::Vec<u8> {
        let mut f = std::vec![0x11; n];
        f[..6].copy_from_slice(&P25_SYNC);
        f[6] = 0x29;
        f[7] = 0x30 | duid;
        f
    }

    #[test]
    fn check_counts_frames_and_air() {
        let mut b = ysf_frame(1);
        b.extend(ysf_frame(2));
        let mut s = 0.0;
        let mut why = [0 as c_char; 120];
        assert_eq!(unsafe { rdof_mrelay_check(MODE_YSF, b.as_ptr(), b.len(), &mut s, why.as_mut_ptr(), 120) }, 2);
        assert!((s - 0.2).abs() < 1e-9);
        // one byte short: refused, naming where
        assert_eq!(unsafe { rdof_mrelay_check(MODE_YSF, b.as_ptr(), b.len() - 1, &mut s, why.as_mut_ptr(), 120) }, -1);
        assert!(cstr(&why).contains("frame 1 at byte 120"), "{}", cstr(&why));
        // P25: an HDU, an LDU1, a TDU by their DUIDs
        let mut p = p25_frame(0x0, 99);
        p.extend(p25_frame(0x5, 216));
        p.extend(p25_frame(0x3, 18));
        assert_eq!(unsafe { rdof_mrelay_check(MODE_P25, p.as_ptr(), p.len(), &mut s, why.as_mut_ptr(), 120) }, 3);
        assert!((s - (99.0 + 216.0 + 18.0) * 8.0 / 9600.0).abs() < 1e-9);
        let pdu = p25_frame(0xC, 45);
        assert_eq!(unsafe { rdof_mrelay_check(MODE_P25, pdu.as_ptr(), 45, &mut s, why.as_mut_ptr(), 120) }, -1);
        // NXDN: 48 bytes from cdf59, 80 ms
        let mut n = std::vec![0u8; 48];
        n[..3].copy_from_slice(&[0xCD, 0xF5, 0x9A]);
        assert_eq!(unsafe { rdof_mrelay_check(MODE_NXDN, n.as_ptr(), 48, &mut s, why.as_mut_ptr(), 120) }, 1);
        assert!((s - 0.08).abs() < 1e-9);
        assert_eq!(unsafe { rdof_mrelay_check(MODE_DSTAR, n.as_ptr(), 48, &mut s, why.as_mut_ptr(), 120) }, -1);
    }

    #[test]
    fn load_plays_repeats_in_one_key_up() {
        let mut store = [0u8; 4096];
        let mut r = blank();
        rdof_mrelay_init_parrot(&mut r, MODE_P25, store.as_mut_ptr(), store.len());
        let mut p = p25_frame(0x0, 99);
        p.extend(p25_frame(0x5, 216));
        p.extend(p25_frame(0x3, 18));
        assert_eq!(r.load(&p, 1, 10.0), 3);
        let mut out = [0u8; 256];
        let mut sent = std::vec::Vec::new();
        let mut ends = 0;
        let mut t = 10.0;
        while t < 13.0 {
            while let Some((cmd, n, h)) = r.next(t, &mut out) {
                if h.end {
                    ends += 1;
                    assert!(!h.send);
                    continue;
                }
                assert!(h.send && h.start == sent.is_empty());
                assert_eq!(out[0], 0);
                sent.push((t, cmd, n));
            }
            t += 0.01;
        }
        // twice through, one end: HDU with P25_HDR, the rest P25_LDU, each frame with its tag
        assert_eq!(ends, 1);
        let cmds: std::vec::Vec<(u8, usize)> = sent.iter().map(|x| (x.1, x.2)).collect();
        let once = [(P25_HDR, 100), (P25_LDU, 217), (P25_LDU, 19)];
        assert_eq!(cmds, [once, once].concat());
        // each handed over LEAD_S before the one before it starts (none before the start): the fourth after the HDU
        // and LDU1's air
        let air = |n: f64| n * 8.0 / 9600.0;
        assert!((sent[2].0 - (10.0 + air(99.0) - LEAD_S).max(10.0)).abs() < 0.011, "{:?}", sent);
        assert!((sent[3].0 - (10.0 + air(99.0 + 216.0) - LEAD_S)).abs() < 0.011, "{:?}", sent);
        assert!((r.play_end - (10.0 + 2.0 * air(99.0 + 216.0 + 18.0))).abs() < 1e-9, "{}", r.play_end);
        // more than the store holds: refused
        let mut big = std::vec::Vec::new();
        for k in 0..40 {
            big.extend(ysf_frame(k));
        }
        rdof_mrelay_init_parrot(&mut r, MODE_YSF, store.as_mut_ptr(), store.len());
        assert_eq!(r.load(&big, 0, 1.0), -1);
        assert_eq!(r.load(&big[..120 * 30], 0, 1.0), 30);
    }
}

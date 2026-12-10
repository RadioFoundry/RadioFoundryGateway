// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A P25 Phase 1 FDMA voice channel's outbound stream (the bench's `p25` mode, `chan` "fdma"; docs/spec/bench-api.md
//! 14.6), from BAAA-A sections 5 and 8 and annex 10: each call is a header (HDU), LDU1 and LDU2 in turn (nine IMBE
//! frames each, with the link control or the encryption sync, and low speed data), and a terminator with link
//! control (TDULC). Between calls the channel is off. Pure integer code: a data unit at a time, as dibits.

use crate::p25code::*;
use crate::p25tdma::Voice;

/// Dibits: a microslot, the header, an LDU, the terminator with link control.
pub const MICRO: usize = 36;
pub const HDU: usize = 396;
pub const LDU: usize = 864;
pub const TDULC: usize = 216;
pub const MAX_CALLS: usize = 16;
pub const MAX_VOICE: usize = 16;

pub const DUID_HDU: u8 = 0x0;
pub const DUID_TDU: u8 = 0x3;
pub const DUID_LDU1: u8 = 0x5;
pub const DUID_LDU2: u8 = 0xa;
pub const DUID_TDULC: u8 = 0xf;

/// What a data unit was.
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Du {
    /// a microslot with the channel off
    Idle,
    Hdu,
    Ldu1,
    Ldu2,
    Tdulc,
}

#[derive(Clone, Copy, Default)]
pub struct FdmaCall {
    pub tg: u16,
    pub src: u32,
    /// the first dibit it may start at (from key-up), and its LDUs (even: whole superframes)
    pub start: u64,
    pub nldu: u32,
    /// once on air: the carrier's voice frame count at its first frame, and its frames sent
    pub on_air: bool,
    pub frame0: u64,
    pub frames: u32,
    /// its own frames (the client's IMBE), [a0, a0 + na) of Fdma::amb, in order and looped; na 0: the job's voice
    pub a0: u32,
    pub na: u32,
}

impl FdmaCall {
    fn len(&self) -> u64 {
        (HDU + self.nldu as usize * LDU + TDULC) as u64
    }
}

pub struct FdmaCfg {
    pub nac: u16,
    /// Silence: zero vectors (the standard has no silence frame); Pattern: frame k has u0 = k mod 4096
    pub voice: Voice,
    pub given: [[u16; 8]; MAX_VOICE],
    pub ngiven: usize,
}

pub struct Fdma {
    pub cfg: FdmaCfg,
    pub calls: [FdmaCall; MAX_CALLS],
    pub ncalls: usize,
    /// dibits from key-up; the call on air (its index and its data unit's), the next call's
    pub t: u64,
    cur: Option<(usize, u32)>,
    next_call: usize,
    /// voice frames sent, the given frames' index, the status symbols' microslot count
    pub frames: u64,
    gi: usize,
    /// the calls' own frames (u0..u7)
    pub amb: &'static [[u16; 8]],
    micro: u64,
    /// data units sent: HDU, LDU1, LDU2, TDULC
    pub counts: [u64; 4],
}

/// The 72 bits of a group voice channel user LC (AABF-D 7.3.1): LCF 0, MFID 0, service options, the group, the
/// source.
pub fn lc_group(tg: u16, src: u32) -> [u8; 9] {
    [0, 0, 0, 0, (tg >> 8) as u8, tg as u8, (src >> 16) as u8, (src >> 8) as u8, src as u8]
}

/// 72 bits as 12 hexbits.
fn hex12(o: &[u8; 9]) -> [u8; 12] {
    let mut bits = [0u8; 72];
    octets_to_bits(o, &mut bits);
    let mut h = [0u8; 12];
    bits_to_hex(&bits, &mut h);
    h
}

/// Appends hexbits each with its (10,6,3) shortened Hamming parity: 5 dibits a hexbit.
fn put_hamm(bits: &mut [u8], at: &mut usize, h: &[u8]) {
    for &x in h {
        put_bits(bits, at, hamming10(x) as u64, 10);
    }
}

/// Bits to dibits appended at `at` (dibits).
fn put_dibits(out: &mut [u8], at: &mut usize, bits: &[u8]) {
    for b in bits.chunks_exact(2) {
        out[*at] = (b[0] << 1) | b[1];
        *at += 1;
    }
}

fn put_word(out: &mut [u8], at: &mut usize, v: u64, n: usize) {
    for k in (0..n / 2).rev() {
        out[*at] = ((v >> (2 * k)) & 3) as u8;
        *at += 1;
    }
}

impl Fdma {
    pub fn new(cfg: FdmaCfg) -> Self {
        Fdma {
            cfg,
            calls: [FdmaCall::default(); MAX_CALLS],
            ncalls: 0,
            t: 0,
            cur: None,
            next_call: 0,
            frames: 0,
            gi: 0,
            amb: &[],
            micro: 0,
            counts: [0; 4],
        }
    }

    /// Adds a call from dibit `start` with `nldu` LDUs (made even, at least 2). false: it overlaps another (one may
    /// start a microslot late), or no room. Calls come in start order.
    pub fn add_call(&mut self, tg: u16, src: u32, start: u64, nldu: u32) -> bool {
        self.add_call_amb(tg, src, start, nldu, 0, 0)
    }

    /// add_call with the call's own frames: amb[a0..a0 + na].
    pub fn add_call_amb(&mut self, tg: u16, src: u32, start: u64, nldu: u32, a0: u32, na: u32) -> bool {
        if self.ncalls == MAX_CALLS {
            return false;
        }
        let c = FdmaCall { tg, src, start, nldu: (nldu.max(2) + 1) & !1, a0, na, ..Default::default() };
        if let Some(p) = self.calls[..self.ncalls].last() {
            if c.start < p.start + p.len() + MICRO as u64 {
                return false;
            }
        }
        self.calls[self.ncalls] = c;
        self.ncalls += 1;
        true
    }

    fn voice(&mut self) -> [u16; 8] {
        let k = self.frames;
        self.frames += 1;
        if let Some((i, _)) = self.cur {
            let c = &self.calls[i];
            if c.na > 0 {
                if let Some(u) = self.amb.get(c.a0 as usize + ((k - c.frame0) % c.na as u64) as usize) {
                    return *u;
                }
            }
        }
        match self.cfg.voice {
            Voice::Silence => [0; 8],
            Voice::Pattern => [(k % 4096) as u16, 0, 0, 0, 0, 0, 0, 0],
            Voice::Given => {
                let u = self.cfg.given[self.gi % self.cfg.ngiven.max(1)];
                self.gi += 1;
                u
            }
        }
    }

    fn head(&self, data: &mut [u8], at: &mut usize, duid: u8) {
        put_word(data, at, FS, 48);
        put_word(data, at, nid(self.cfg.nac, duid), 64);
    }

    fn hdu(&self, c: &FdmaCall, data: &mut [u8]) -> usize {
        let mut at = 0;
        self.head(data, &mut at, DUID_HDU);
        // MI 72, MFID 8, ALGID 8 ($80: clear), KID 16, TGID 16
        let o: [u8; 15] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0, 0, (c.tg >> 8) as u8, c.tg as u8];
        let mut bits = [0u8; 120];
        octets_to_bits(&o, &mut bits);
        let mut h = [0u8; 20];
        bits_to_hex(&bits, &mut h);
        let mut cw = [0u8; 36];
        rs_encode_r(&h, 16, &mut cw);
        for &x in cw.iter() {
            put_word(data, &mut at, golay18(x) as u64, 18);
        }
        at + 5 // nulls
    }

    fn ldu(&mut self, c: &FdmaCall, two: bool, data: &mut [u8]) -> usize {
        let mut at = 0;
        self.head(data, &mut at, if two { DUID_LDU2 } else { DUID_LDU1 });
        // the 24 hexbits: the LC (RS 24,12,13) or the encryption sync (RS 24,16,9: MI 0, ALGID $80, KID 0)
        let mut cw = [0u8; 24];
        if two {
            let o: [u8; 12] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0, 0];
            let mut bits = [0u8; 96];
            octets_to_bits(&o, &mut bits);
            let mut h = [0u8; 16];
            bits_to_hex(&bits, &mut h);
            rs_encode_r(&h, 8, &mut cw);
        } else {
            rs_encode_r(&hex12(&lc_group(c.tg, c.src)), 12, &mut cw);
        }
        let mut v = [0u8; 72];
        for f in 0..9 {
            let u = self.voice();
            imbe_dibits(u, &mut v);
            data[at..at + 72].copy_from_slice(&v);
            at += 72;
            if (1..=6).contains(&f) {
                let mut bits = [0u8; 40];
                let mut b = 0;
                put_hamm(&mut bits, &mut b, &cw[4 * (f - 1)..4 * f]);
                put_dibits(data, &mut at, &bits);
            } else if f == 7 {
                // low speed data: two octets (zeros), each with its cyclic parity
                for _ in 0..2 {
                    put_word(data, &mut at, lsd16(0) as u64, 16);
                }
            }
        }
        at
    }

    fn tdulc(&self, c: &FdmaCall, data: &mut [u8]) -> usize {
        let mut at = 0;
        self.head(data, &mut at, DUID_TDULC);
        let mut cw = [0u8; 24];
        rs_encode_r(&hex12(&lc_group(c.tg, c.src)), 12, &mut cw);
        for p in cw.chunks_exact(2) {
            put_word(data, &mut at, golay24(((p[0] as u16) << 6) | p[1] as u16) as u64, 24);
        }
        at + 10 // nulls
    }

    /// The next data unit (or a microslot off): its dibits in `out` (status symbols in), how many, and what it was.
    pub fn next(&mut self, out: &mut [u8; LDU]) -> (Du, usize) {
        if self.cur.is_none() && self.next_call < self.ncalls && self.calls[self.next_call].start <= self.t {
            self.cur = Some((self.next_call, 0));
            self.next_call += 1;
        }
        let Some((ci, k)) = self.cur else {
            out[..MICRO].fill(0);
            self.t += MICRO as u64;
            return (Du::Idle, MICRO);
        };
        let c = self.calls[ci];
        let mut data = [0u8; 840];
        let (du, n) = if k == 0 {
            let cc = &mut self.calls[ci];
            cc.on_air = true;
            cc.frame0 = self.frames;
            (Du::Hdu, self.hdu(&c, &mut data))
        } else if k <= c.nldu {
            let two = k % 2 == 0;
            self.calls[ci].frames += 9;
            (if two { Du::Ldu2 } else { Du::Ldu1 }, self.ldu(&c, two, &mut data))
        } else {
            (Du::Tdulc, self.tdulc(&c, &mut data))
        };
        self.cur = if du == Du::Tdulc { None } else { Some((ci, k + 1)) };
        self.counts[match du {
            Du::Hdu => 0,
            Du::Ldu1 => 1,
            Du::Ldu2 => 2,
            _ => 3,
        }] += 1;
        // the inbound channel is busy (%01) at each inbound slot's start, unknown (%10) otherwise
        let micro = &mut self.micro;
        let mut ss = || {
            let v = if *micro % 5 == 0 { 0b01 } else { 0b10 };
            *micro += 1;
            v
        };
        let mut pos = 0;
        let m = with_status(&data[..n], &mut pos, &mut ss, out);
        debug_assert_eq!(m % MICRO, 0);
        self.t += m as u64;
        (du, m)
    }
}

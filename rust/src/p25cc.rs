// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A P25 Phase 1 FDMA control channel's outbound stream (the bench's `p25` mode, `chan` "cc"; docs/spec/bench-api.md
//! 14.6), from BAAA-A, AABB-B and AABC-D: back-to-back triple-TSBK OSPs (frame sync, NID with DUID $7, three trellis
//! coded TSBKs, a status symbol every 35 dibits: 360 dibits, 75 ms). It broadcasts the site (NET_STS_BCST,
//! RFSS_STS_BCST), the channel identifiers (IDEN_UP_TDMA for a 2-slot TDMA band, IDEN_UP_VU for an FDMA one), grants
//! each call (GRP_V_CH_GRANT) and updates them while they last (GRP_V_CH_GRANT_UPDT); the client's own TSBKs go out
//! first when due. Pure integer code: an OSP at a time, as dibits.

use crate::p25code::*;

/// Dibits an OSP (75 ms at 4800 symbols a second).
pub const OSP: usize = 360;
pub const MAX_GRANTS: usize = 16;
pub const MAX_TSBKS: usize = 32;

/// Opcodes (AABC-D).
pub const GRP_V_CH_GRANT: u8 = 0x00;
pub const GRP_V_CH_GRANT_UPDT: u8 = 0x02;
pub const IDEN_UP_TDMA: u8 = 0x33;
pub const IDEN_UP_VU: u8 = 0x34;
pub const RFSS_STS_BCST: u8 = 0x3a;
pub const NET_STS_BCST: u8 = 0x3b;

/// A channel identifier: a band of channels (AABC-D 2.3.9).
#[derive(Clone, Copy, Default)]
pub struct Iden {
    pub id: u8,
    pub tdma: bool,
    pub base_hz: u64,
    pub spacing_hz: u32,
    /// the SU's transmit offset, Hz (0: the same frequency)
    pub tx_offset_hz: i64,
}

impl Iden {
    /// The channel field for a frequency (and a TDMA slot): None when it isn't on the band's grid.
    pub fn channel(&self, hz: u64, slot: u8) -> Option<u16> {
        if hz < self.base_hz || (hz - self.base_hz) % self.spacing_hz as u64 != 0 {
            return None;
        }
        let n = (hz - self.base_hz) / self.spacing_hz as u64;
        let num = if self.tdma { 2 * n + (slot as u64 & 1) } else { n };
        if num > 0xfff {
            return None;
        }
        Some(((self.id as u16) << 12) | num as u16)
    }

    fn tsbk(&self) -> [u8; 10] {
        let mut o = [0u8; 10];
        o[0] = if self.tdma { IDEN_UP_TDMA } else { IDEN_UP_VU };
        // channel type %0011 (TDMA, 12.5 kHz, 2 slots, half rate); BW VU %0101 (12.5 kHz)
        o[2] = (self.id << 4) | if self.tdma { 0b0011 } else { 0b0101 };
        let steps = self.tx_offset_hz.unsigned_abs() / self.spacing_hz as u64;
        let off: u32 = if self.tx_offset_hz == 0 { 0 } else { ((self.tx_offset_hz > 0) as u32) << 13 | steps as u32 & 0x1fff };
        let sp = self.spacing_hz / 125;
        let v = (off << 10) | (sp & 0x3ff);
        o[3] = (v >> 16) as u8;
        o[4] = (v >> 8) as u8;
        o[5] = v as u8;
        let b = (self.base_hz / 5) as u32;
        o[6..10].copy_from_slice(&b.to_be_bytes());
        o
    }
}

/// A call the channel grants: from OSP `from` to OSP `to` (exclusive).
#[derive(Clone, Copy, Default)]
pub struct Grant {
    pub chan: u16,
    pub tg: u16,
    pub src: u32,
    pub from: u64,
    pub to: u64,
}

/// A TSBK the client gave: its first 10 octets (the CRC is added), from OSP `at`, `count` times (one an OSP).
#[derive(Clone, Copy, Default)]
pub struct Raw {
    pub at: u64,
    pub count: u32,
    pub ten: [u8; 10],
}

pub struct CcCfg {
    pub nac: u16,
    pub wacn: u32,
    pub sysid: u16,
    pub rfss: u8,
    pub site: u8,
    pub lra: u8,
    pub ssc: u8,
    /// this control channel's own channel field
    pub chan: u16,
    pub idens: [Iden; 2],
    pub nidens: usize,
}

pub struct Cc {
    pub cfg: CcCfg,
    pub grants: [Grant; MAX_GRANTS],
    pub ngrants: usize,
    pub raw: [Raw; MAX_TSBKS],
    pub nraw: usize,
    /// OSPs sent, the broadcast rotation's place, grants sent per call, the status symbols' microslot count
    pub n: u64,
    rot: usize,
    sent: [u8; MAX_GRANTS],
    ss_pos: u32,
    micro: u64,
    upd: usize,
    /// TSBKs sent: broadcast, grants, updates, the client's
    pub counts: [u64; 4],
}

impl Cc {
    pub fn new(cfg: CcCfg) -> Self {
        Cc {
            cfg,
            grants: [Grant::default(); MAX_GRANTS],
            ngrants: 0,
            raw: [Raw::default(); MAX_TSBKS],
            nraw: 0,
            n: 0,
            rot: 0,
            sent: [0; MAX_GRANTS],
            ss_pos: 0,
            micro: 0,
            upd: 0,
            counts: [0; 4],
        }
    }

    fn net_sts(&self) -> [u8; 10] {
        let c = &self.cfg;
        let mut o = [0u8; 10];
        o[0] = NET_STS_BCST;
        o[2] = c.lra;
        let v: u32 = (c.wacn & 0xfffff) << 12 | c.sysid as u32 & 0xfff;
        o[3..7].copy_from_slice(&v.to_be_bytes());
        o[7] = (c.chan >> 8) as u8;
        o[8] = c.chan as u8;
        o[9] = c.ssc;
        o
    }

    fn rfss_sts(&self) -> [u8; 10] {
        let c = &self.cfg;
        let mut o = [0u8; 10];
        o[0] = RFSS_STS_BCST;
        o[2] = c.lra;
        o[3] = (1 << 4) | ((c.sysid >> 8) & 0xf) as u8; // A: the site is connected to the RFSS controller
        o[4] = c.sysid as u8;
        o[5] = c.rfss;
        o[6] = c.site;
        o[7] = (c.chan >> 8) as u8;
        o[8] = c.chan as u8;
        o[9] = c.ssc;
        o
    }

    fn grant(g: &Grant) -> [u8; 10] {
        let mut o = [0u8; 10];
        o[0] = GRP_V_CH_GRANT;
        o[3] = (g.chan >> 8) as u8;
        o[4] = g.chan as u8;
        o[5] = (g.tg >> 8) as u8;
        o[6] = g.tg as u8;
        o[7] = (g.src >> 16) as u8;
        o[8] = (g.src >> 8) as u8;
        o[9] = g.src as u8;
        o
    }

    fn update(a: &Grant, b: &Grant) -> [u8; 10] {
        let mut o = [0u8; 10];
        o[0] = GRP_V_CH_GRANT_UPDT;
        o[2] = (a.chan >> 8) as u8;
        o[3] = a.chan as u8;
        o[4] = (a.tg >> 8) as u8;
        o[5] = a.tg as u8;
        o[6] = (b.chan >> 8) as u8;
        o[7] = b.chan as u8;
        o[8] = (b.tg >> 8) as u8;
        o[9] = b.tg as u8;
        o
    }

    /// The next of the broadcasts.
    fn broadcast(&mut self) -> [u8; 10] {
        let k = 2 + self.cfg.nidens;
        let i = self.rot % k;
        self.rot += 1;
        match i {
            0 => self.net_sts(),
            1 => self.rfss_sts(),
            _ => self.cfg.idens[i - 2].tsbk(),
        }
    }

    /// The three TSBKs of OSP n: the client's, new grants (each three times), an update, broadcasts.
    fn pick(&mut self, out: &mut [[u8; 10]; 3]) {
        let n = self.n;
        let mut k = 0;
        for r in self.raw[..self.nraw].iter_mut() {
            if k < 3 && r.count > 0 && r.at <= n {
                out[k] = r.ten;
                r.count -= 1;
                r.at = n + 1;
                k += 1;
                self.counts[3] += 1;
            }
        }
        for i in 0..self.ngrants {
            let g = self.grants[i];
            if k < 3 && g.from <= n && n < g.to && self.sent[i] < 3 {
                out[k] = Self::grant(&g);
                self.sent[i] += 1;
                k += 1;
                self.counts[1] += 1;
            }
        }
        if k < 3 {
            // the active calls already granted, two an update, in turn
            let mut act = [Grant::default(); MAX_GRANTS];
            let mut na = 0;
            for i in 0..self.ngrants {
                let g = self.grants[i];
                if g.from <= n && n < g.to && self.sent[i] >= 3 {
                    act[na] = g;
                    na += 1;
                }
            }
            if na > 0 {
                let a = act[self.upd % na];
                let b = act[(self.upd + 1) % na];
                self.upd += 2;
                out[k] = Self::update(&a, &b);
                k += 1;
                self.counts[2] += 1;
            }
        }
        while k < 3 {
            out[k] = self.broadcast();
            k += 1;
            self.counts[0] += 1;
        }
    }

    /// The next OSP: 360 dibits.
    pub fn next(&mut self, out: &mut [u8; OSP]) -> [[u8; 10]; 3] {
        let mut t = [[0u8; 10]; 3];
        self.pick(&mut t);
        t[2][0] |= 0x80; // LB: the last of the packet
        let mut data = [0u8; 350];
        let mut at = 0;
        for k in 0..24 {
            data[at] = ((FS >> (46 - 2 * k)) & 3) as u8;
            at += 1;
        }
        let nid = nid(self.cfg.nac, 7);
        for k in 0..32 {
            data[at] = ((nid >> (62 - 2 * k)) & 3) as u8;
            at += 1;
        }
        for x in t.iter() {
            let mut d = [0u8; 98];
            trellis12(&tsbk_crc(x), &mut d);
            data[at..at + 98].copy_from_slice(&d);
            at += 98;
        }
        // a status symbol after every 35 dibits: %11 at an inbound slot's start (every 5 microslots), %10 otherwise
        let micro = &mut self.micro;
        let mut ss = || {
            let v = if *micro % 5 == 0 { 0b11 } else { 0b10 };
            *micro += 1;
            v
        };
        let n = with_status(&data, &mut self.ss_pos, &mut ss, out);
        debug_assert_eq!(n, OSP);
        self.n += 1;
        t
    }
}

// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A P25 Phase 2 TDMA outbound voice channel's bursts (the bench's `p25` mode, `chan` "tdma"; docs/spec/bench-api.md
//! 14.6), from BBAC and BBAC-1: two logical channels (LCH 0 and 1) in 30 ms slots, 12 a superframe (360 ms), 4
//! superframes an ultraframe. Each slot is a 180-symbol burst: the ISCH's halves at its ends, the DUID, and a voice
//! (4V, 2V) or signaling payload: a MAC PDU, on the FACCH with a sync (S-OEMI), on the SACCH without (I-OEMI). A call on an LCH runs: two MAC_PTTs on the FACCH, voice in
//! 4V 4V 4V 4V 2V cycles (18 frames, one superframe), two MAC_END_PTTs; MAC_ACTIVE (a Group VCU) on the SACCH
//! meanwhile; MAC_IDLE otherwise. Pure integer code (no C, no allocator): a burst at a time, as dibits.

use crate::p25code::*;

/// Symbols a burst.
pub const BURST: usize = 180;
/// The LCH each of a superframe's slots belongs to, and the SACCH slots (BBAC figure 5-3).
pub const LCH_OF: [u8; 12] = [0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 1, 0];
pub const fn is_sacch(s: usize) -> bool {
    s >= 10
}

/// MAC PDU opcodes (BBAC table 8-6).
pub const MAC_PTT: u8 = 1;
pub const MAC_END_PTT: u8 = 2;
pub const MAC_IDLE: u8 = 3;
pub const MAC_ACTIVE: u8 = 4;
pub const MAC_HANGTIME: u8 = 6;

pub const MAX_CALLS: usize = 16;
pub const MAX_INJECT: usize = 16;
pub const MAX_VOICE: usize = 16;

#[derive(Clone, Copy, Default)]
pub struct Call {
    pub lch: u8,
    pub tg: u16,
    pub src: u32,
    /// the non-SACCH burst index (of this LCH) of the first MAC_PTT, and how many voice bursts follow the two
    pub j0: u64,
    pub nv: u64,
    /// its own frames (the client's AMBE), [a0, a0 + na) of Tdma::amb, in order and looped; na 0: the job's voice
    pub a0: u32,
    pub na: u32,
}

impl Call {
    /// Where non-SACCH burst j of this LCH is in the call: 0, 1 the MAC_PTTs; 2.. voice; then the two MAC_END_PTTs.
    fn phase(&self, j: u64) -> Option<u64> {
        if j >= self.j0 && j < self.j0 + self.nv + 4 {
            Some(j - self.j0)
        } else {
            None
        }
    }
}

/// A MAC PDU the client asked for: its 21 octets (the CRC is added), on the LCH's next FACCH or SACCH burst that
/// carries no voice, at or after slot `at`.
#[derive(Clone, Copy)]
pub struct Inject {
    pub at: u64,
    pub lch: u8,
    pub sacch: bool,
    pub scrambled: bool,
    pub pdu: [u8; 21],
}

/// A voice burst's frames: what the next 20 ms frame is.
#[derive(Clone, Copy, PartialEq)]
pub enum Voice {
    Silence,
    /// frame k: b0 = k mod 120 (a pitch sweep), the rest 0
    Pattern,
    /// the client's prioritized vectors (u0..u3), cycled
    Given,
}

pub struct TdmaCfg {
    pub nac: u16,
    pub wacn: u32,
    pub sysid: u16,
    pub scramble: bool,
    pub seed: Option<u64>,
    pub voice: Voice,
    pub given: [[u16; 4]; MAX_VOICE],
    pub ngiven: usize,
}

/// What went out in a slot, for a superframe record.
#[derive(Clone, Copy, Default)]
pub struct SlotInfo {
    pub isch_i: bool,
    pub duid: u8,
    /// the MAC opcode (0: a voice burst)
    pub mac: u8,
    /// voice frames in it
    pub vf: u8,
    pub scrambled: bool,
    pub injected: bool,
}

pub struct Tdma {
    pub cfg: TdmaCfg,
    pub calls: [Call; MAX_CALLS],
    pub ncalls: usize,
    pub inj: [Inject; MAX_INJECT],
    pub ninj: usize,
    inj_used: [bool; MAX_INJECT],
    seq: [u8; 540],
    /// the next slot (from key-up)
    pub t: u64,
    /// voice frames sent on each LCH, and the given frames' index
    pub frames: [u64; 2],
    gi: [usize; 2],
    /// the calls' own frames (u0..u3), and each LCH's call (its j0) and frames into it so far
    pub amb: &'static [[u16; 4]],
    cj0: [u64; 2],
    cf: [u64; 2],
    /// the superframe so far
    pub info: [SlotInfo; 12],
}

/// The ISCH that precedes slot s of superframe sf (40 bits).
fn isch(sf: u64, s: usize) -> (bool, u64) {
    match s {
        0 | 1 | 4 | 5 | 8 | 9 => (true, i_isch(LCH_OF[s], (s / 4) as u8, false, (sf % 4) as u8)),
        _ => (false, S_ISCH),
    }
}

/// Burst positions of the payload: 11-46, 48-131, 133-168 (156 symbols).
fn payload_pos(k: usize) -> usize {
    if k < 36 {
        11 + k
    } else if k < 120 {
        48 + (k - 36)
    } else {
        133 + (k - 120)
    }
}

/// The S-OEMI's 21-symbol sync at 79-99 (BBAC table E-8), not scrambled.
pub const S_OEMI_SYNC: [u8; 21] = [1, 1, 1, 3, 1, 1, 1, 3, 1, 3, 3, 1, 3, 1, 1, 3, 3, 3, 3, 3, 3];

/// Burst positions of the S-OEMI's 135 symbols (BBAC table E-8): its info's 78 at 11-46, 48-78, 100-110, the RS
/// parity's 57 at 111-131, 133-168.
pub fn s_oemi_pos(k: usize) -> usize {
    match k {
        0..=35 => 11 + k,
        36..=66 => 48 + (k - 36),
        67..=77 => 100 + (k - 67),
        78..=98 => 111 + (k - 78),
        _ => 133 + (k - 99),
    }
}

/// Slot of a LCH's non-SACCH burst j.
pub fn slot_of(lch: u8, j: u64) -> u64 {
    (j / 5) * 12 + 2 * (j % 5) + lch as u64
}

/// The first non-SACCH burst of the LCH at or after slot t.
pub fn burst_at_or_after(lch: u8, t: u64) -> u64 {
    let mut j = (t / 12) * 5;
    while slot_of(lch, j) < t {
        j += 1;
    }
    j
}

impl Tdma {
    pub fn new(cfg: TdmaCfg) -> Self {
        let seed = cfg.seed.unwrap_or_else(|| scramble_seed(cfg.wacn, cfg.sysid, cfg.nac));
        let mut seq = [0u8; 540];
        scramble_seq(seed, &mut seq);
        Tdma {
            cfg,
            calls: [Call::default(); MAX_CALLS],
            ncalls: 0,
            inj: [Inject { at: 0, lch: 0, sacch: false, scrambled: true, pdu: [0; 21] }; MAX_INJECT],
            ninj: 0,
            inj_used: [false; MAX_INJECT],
            seq,
            t: 0,
            frames: [0; 2],
            gi: [0; 2],
            amb: &[],
            cj0: [u64::MAX; 2],
            cf: [0; 2],
            info: [SlotInfo::default(); 12],
        }
    }

    /// Adds a call: lch, tg, src, from slot `start` (its first MAC_PTT on the LCH's next FACCH) with `nv` voice
    /// bursts. false: it overlaps another on the LCH, or no room.
    pub fn add_call(&mut self, lch: u8, tg: u16, src: u32, start: u64, nv: u64) -> bool {
        self.add_call_amb(lch, tg, src, start, nv, 0, 0)
    }

    /// add_call with the call's own frames: amb[a0..a0 + na].
    pub fn add_call_amb(&mut self, lch: u8, tg: u16, src: u32, start: u64, nv: u64, a0: u32, na: u32) -> bool {
        if self.ncalls == MAX_CALLS {
            return false;
        }
        let c = Call { lch, tg, src, j0: burst_at_or_after(lch, start), nv: nv.max(1), a0, na };
        for o in self.calls[..self.ncalls].iter() {
            if o.lch == lch && c.j0 < o.j0 + o.nv + 4 && o.j0 < c.j0 + c.nv + 4 {
                return false;
            }
        }
        self.calls[self.ncalls] = c;
        self.ncalls += 1;
        true
    }

    /// The call and its phase at non-SACCH burst j of an LCH.
    fn call_at(&self, lch: u8, j: u64) -> Option<(Call, u64)> {
        self.calls[..self.ncalls].iter().filter(|c| c.lch == lch).find_map(|c| c.phase(j).map(|p| (*c, p)))
    }

    /// The offset field (BBAC table 8-7) for a PDU in slot t on an LCH: non-SACCH bursts after it to the first 4V of
    /// a cycle, less one; 7 when none is within five.
    fn offset(&self, lch: u8, t: u64) -> u8 {
        let mut j = burst_at_or_after(lch, t + 1);
        for k in 0..5u8 {
            if let Some((c, p)) = self.call_at(lch, j) {
                if p >= 2 && p < 2 + c.nv && (p - 2) % 5 == 0 {
                    return k;
                }
            }
            j += 1;
        }
        7
    }

    /// The next voice frame on an LCH as its 36 dibits.
    fn frame(&mut self, c: &Call, out: &mut [u8; 36]) {
        let l = c.lch as usize;
        let k = self.frames[l];
        self.frames[l] += 1;
        if self.cj0[l] != c.j0 {
            self.cj0[l] = c.j0;
            self.cf[l] = 0;
        }
        let kc = self.cf[l];
        self.cf[l] += 1;
        let own = (c.na > 0).then(|| self.amb.get(c.a0 as usize + (kc % c.na as u64) as usize)).flatten();
        let u = match (own, self.cfg.voice) {
            (Some(u), _) => *u,
            (None, Voice::Silence) => halfrate_silence(),
            (None, Voice::Pattern) => halfrate_u([(k % 120) as u16, 0, 0, 0, 0, 0, 0, 0, 0]),
            (None, Voice::Given) => {
                let i = self.gi[l] % self.cfg.ngiven.max(1);
                self.gi[l] = i + 1;
                self.cfg.given[i]
            }
        };
        halfrate_dibits(u, out);
    }

    /// The ESS of a clear call (ALGID $80, KID 0, MI 0): its 16 info hexbits and 28 parity hexbits.
    fn ess() -> [u8; 44] {
        let mut bits = [0u8; 96];
        let mut at = 0;
        put_bits(&mut bits, &mut at, 0x80, 8);
        let mut info = [0u8; 16];
        bits_to_hex(&bits, &mut info);
        let mut cw = [0u8; 44];
        rs_encode(&info, 0, &mut cw);
        cw
    }

    /// A MAC PDU's 21 octets (before the CRC).
    fn mac_pdu(&self, op: u8, off: u8, call: Option<&Call>) -> [u8; 21] {
        let mut o = [0u8; 21];
        o[0] = (op << 5) | ((off & 7) << 2);
        match op {
            MAC_PTT => {
                let c = call.unwrap();
                o[10] = 0x80; // ALGID: clear; MI and KID 0
                o[13] = (c.src >> 16) as u8;
                o[14] = (c.src >> 8) as u8;
                o[15] = c.src as u8;
                o[16] = (c.tg >> 8) as u8;
                o[17] = c.tg as u8;
            }
            MAC_END_PTT => {
                let c = call.unwrap();
                o[1] = ((self.cfg.nac >> 8) & 0xf) as u8; // the color code
                o[2] = self.cfg.nac as u8;
                o[13] = 0xff; // a group call's: the source isn't given
                o[14] = 0xff;
                o[15] = 0xff;
                o[16] = (c.tg >> 8) as u8;
                o[17] = c.tg as u8;
            }
            MAC_ACTIVE | MAC_HANGTIME if call.is_some() => {
                let c = call.unwrap();
                // Group Voice Channel User, abbreviated: B1 B2 = 00, MCO 1; service options, group, source
                o[1] = 0x01;
                o[2] = 0;
                o[3] = (c.tg >> 8) as u8;
                o[4] = c.tg as u8;
                o[5] = (c.src >> 16) as u8;
                o[6] = (c.src >> 8) as u8;
                o[7] = c.src as u8;
            }
            _ => {} // MAC_IDLE: the Null message (zeros)
        }
        o
    }

    /// The I-OEMI payload (156 symbols) for a PDU's 21 octets: the CRC-12, then RS (52,30).
    fn oemi(pdu: &[u8; 21], out: &mut [u8; 156]) {
        let mut bits = [0u8; 312];
        octets_to_bits(pdu, &mut bits[..168]);
        let crc = crc12(&bits[..168]);
        let mut at = 168;
        put_bits(&mut bits, &mut at, crc as u64, 12);
        let mut info = [0u8; 30];
        bits_to_hex(&bits[..180], &mut info);
        let mut cw = [0u8; 52];
        rs_encode(&info, 6, &mut cw);
        hex_to_bits(&cw, &mut bits);
        bits_to_dibits(&bits, out);
    }

    /// The S-OEMI payload (135 symbols) for a PDU's first 18 octets: the CRC-12 (156 bits), then RS (45,26) (BBAC
    /// 5.6.1.2: the mother code shortened by 9, its 9 last parity hexbits punctured).
    fn s_oemi(pdu: &[u8; 21], out: &mut [u8; 135]) {
        let mut bits = [0u8; 270];
        octets_to_bits(&pdu[..18], &mut bits[..144]);
        let crc = crc12(&bits[..144]);
        let mut at = 144;
        put_bits(&mut bits, &mut at, crc as u64, 12);
        let mut info = [0u8; 26];
        bits_to_hex(&bits[..156], &mut info);
        let mut cw = [0u8; 45];
        rs_encode(&info, 9, &mut cw);
        hex_to_bits(&cw, &mut bits);
        bits_to_dibits(&bits, out);
    }

    /// The next slot's burst: 180 dibits. The ISCH's half at its end belongs to the next slot.
    pub fn next(&mut self, out: &mut [u8; BURST]) -> SlotInfo {
        let t = self.t;
        self.t += 1;
        let sf = t / 12;
        let s = (t % 12) as usize;
        let lch = LCH_OF[s];
        if s == 0 {
            self.info = [SlotInfo::default(); 12];
        }
        let mut info = SlotInfo::default();
        let mut pay = [0u8; 156];
        let mut voice_frames = 0u8;
        let duid;
        let mut scr;
        // what this slot carries
        let j = if is_sacch(s) { None } else { Some(burst_at_or_after(lch, t)) };
        let cur = j.and_then(|j| self.call_at(lch, j));
        let in_call = if is_sacch(s) {
            // the SACCH: the call whose burst before it is in its PTT or voice
            let jb = burst_at_or_after(lch, t).saturating_sub(1);
            self.call_at(lch, jb).filter(|(c, p)| *p < 2 + c.nv).map(|(c, _)| c)
        } else {
            None
        };
        let voice = matches!(cur, Some((c, p)) if p >= 2 && p < 2 + c.nv);
        // an injected PDU, on a burst with no voice
        let mut inj: Option<usize> = None;
        if !voice {
            for i in 0..self.ninj {
                let x = &self.inj[i];
                if !self.inj_used[i] && x.lch == lch && x.sacch == is_sacch(s) && x.at <= t {
                    inj = Some(i);
                    break;
                }
            }
        }
        if voice {
            let (c, p) = cur.unwrap();
            let v = (p - 2) % 5;
            let mut f = [0u8; 36];
            let ess = Self::ess();
            let mut ebits = [0u8; 264];
            hex_to_bits(&ess, &mut ebits);
            if v < 4 {
                duid = DUID_4V;
                for base in [11usize, 48, 96, 133] {
                    self.frame(&c, &mut f);
                    out[base..base + 36].copy_from_slice(&f);
                }
                // ESS-B: the info's 24 bits v (ALGID and KID, then the MI's thirds)
                let mut d = [0u8; 12];
                bits_to_dibits(&ebits[24 * v as usize..24 * v as usize + 24], &mut d);
                out[84..96].copy_from_slice(&d);
                voice_frames = 4;
            } else {
                duid = DUID_2V;
                for base in [11usize, 48] {
                    self.frame(&c, &mut f);
                    out[base..base + 36].copy_from_slice(&f);
                }
                // ESS-A: the 168 parity bits
                let mut d = [0u8; 84];
                bits_to_dibits(&ebits[96..264], &mut d);
                out[84..132].copy_from_slice(&d[..48]);
                out[133..169].copy_from_slice(&d[48..]);
                voice_frames = 2;
            }
            scr = self.cfg.scramble;
        } else {
            let (pdu, op, scrambled) = if let Some(i) = inj {
                self.inj_used[i] = true;
                info.injected = true;
                let x = self.inj[i];
                (x.pdu, x.pdu[0] >> 5, x.scrambled)
            } else if is_sacch(s) {
                match in_call {
                    Some(c) => (self.mac_pdu(MAC_ACTIVE, self.offset(lch, t), Some(&c)), MAC_ACTIVE, true),
                    None => (self.mac_pdu(MAC_IDLE, 7, None), MAC_IDLE, true),
                }
            } else {
                match cur {
                    Some((c, p)) if p < 2 => (self.mac_pdu(MAC_PTT, self.offset(lch, t), Some(&c)), MAC_PTT, true),
                    Some((c, _)) => (self.mac_pdu(MAC_END_PTT, 7, Some(&c)), MAC_END_PTT, false),
                    None => (self.mac_pdu(MAC_IDLE, 7, None), MAC_IDLE, true),
                }
            };
            if is_sacch(s) {
                Self::oemi(&pdu, &mut pay);
                for (k, &d) in pay.iter().enumerate() {
                    out[payload_pos(k)] = d;
                }
            } else {
                let mut so = [0u8; 135];
                Self::s_oemi(&pdu, &mut so);
                for (k, &d) in so.iter().enumerate() {
                    out[s_oemi_pos(k)] = d;
                }
            }
            scr = self.cfg.scramble && scrambled;
            duid = match (is_sacch(s), scr) {
                (true, true) => DUID_SACCH_S,
                (true, false) => DUID_SACCH_U,
                (false, true) => DUID_FACCH_S,
                (false, false) => DUID_FACCH_U,
            };
            info.mac = op;
        }
        if !self.cfg.scramble && voice {
            scr = false;
        }
        // scrambling: the superframe's bit 360 s + 2 p for symbol p, on everything but the ISCH, DUID and an S-OEMI's
        // sync (BBAC 7.2.5)
        let sync = !voice && !is_sacch(s);
        if scr {
            for p in 10..170 {
                if p == 10 || p == 47 || p == 132 || p == 169 || (sync && (79..100).contains(&p)) {
                    continue;
                }
                let k = 360 * s + 2 * p;
                let b = |k: usize| (self.seq[k / 8] >> (7 - k % 8)) & 1;
                out[p] ^= (b(k) << 1) | b(k + 1);
            }
        }
        if sync {
            out[79..100].copy_from_slice(&S_OEMI_SYNC);
        }
        // DUID
        let dc = duid8(duid);
        out[10] = (dc >> 6) & 3;
        out[47] = (dc >> 4) & 3;
        out[132] = (dc >> 2) & 3;
        out[169] = dc & 3;
        // the ISCHs: this slot's second half, the next slot's first
        let (ii, w) = isch(sf, s);
        for k in 0..10 {
            out[k] = ((w >> (18 - 2 * k)) & 3) as u8;
        }
        let tn = t + 1;
        let (_, wn) = isch(tn / 12, (tn % 12) as usize);
        for k in 0..10 {
            out[170 + k] = ((wn >> (38 - 2 * k)) & 3) as u8;
        }
        info.isch_i = ii;
        info.duid = duid;
        info.vf = voice_frames;
        info.scrambled = scr;
        self.info[s] = info;
        info
    }

    /// The burst that precedes key-up's first: only its ISCH half matters (slot 0's ISCH starts in it).
    pub fn lead_isch(&self, out: &mut [u8; 10]) {
        let (_, w) = isch(0, 0);
        for (k, o) in out.iter_mut().enumerate() {
            *o = ((w >> (38 - 2 * k)) & 3) as u8;
        }
    }
}

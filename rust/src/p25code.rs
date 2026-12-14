// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! P25 channel coding, written from the public TIA-102 documents (docs/spec/bench-api.md 14.6, the `p25` mode): the
//! codes, checks and scrambler a Phase 1 control or voice channel and a Phase 2 TDMA voice channel need to transmit.
//! Pure integer code, no C: `cargo test --no-default-features --features p25` runs its tests (p25tests.rs).
//!
//! Sources: BAAA-A (FDMA CAI: NID, trellis, interleaver, CRC-CCITT, frame sync, status symbols), BBAC and BBAC-1
//! (TDMA MAC: Reed-Solomon over GF(64), DUID, ISCH, scrambling, CRC-12, the burst maps of annex E), BABA-1 (the
//! half-rate voice frame's FEC and bit order; not the codec).
//!
//! Bits are MSB first everywhere: a dibit is (first bit << 1) | second bit, and the 4-level symbol it stands for is
//! +3 (01), +1 (00), -1 (10), -3 (11).

/// The 4-level symbol for a dibit (BAAA-A table 9-1).
pub const SYM: [i8; 4] = [1, 3, -1, -3];

/// The dibit for a 4-level symbol.
pub fn dibit_of(sym: i8) -> u8 {
    match sym {
        3 => 1,
        1 => 0,
        -1 => 2,
        _ => 3,
    }
}

/// Appends `n` bits of `v` (MSB first) to a bit vector.
pub fn put_bits(out: &mut [u8], at: &mut usize, v: u64, n: usize) {
    for i in (0..n).rev() {
        out[*at] = ((v >> i) & 1) as u8;
        *at += 1;
    }
}

/// Bits (one a byte) to dibits.
pub fn bits_to_dibits(bits: &[u8], out: &mut [u8]) {
    for (o, b) in out.iter_mut().zip(bits.chunks_exact(2)) {
        *o = (b[0] << 1) | b[1];
    }
}

/// Octets to bits, MSB first.
pub fn octets_to_bits(o: &[u8], out: &mut [u8]) {
    for (i, &x) in o.iter().enumerate() {
        for k in 0..8 {
            out[8 * i + k] = (x >> (7 - k)) & 1;
        }
    }
}

// ── GF(64) and the Reed-Solomon codes (BBAC annex A) ──

/// GF(64) from x^6 + x + 1: exp and log tables.
pub struct Gf64 {
    exp: [u8; 126],
    log: [u8; 64],
}

pub const GF64: Gf64 = {
    let mut exp = [0u8; 126];
    let mut log = [0u8; 64];
    let mut x: u8 = 1;
    let mut i = 0;
    while i < 63 {
        exp[i] = x;
        exp[i + 63] = x;
        log[x as usize] = i as u8;
        x <<= 1;
        if x & 0x40 != 0 {
            x ^= 0x43;
        }
        i += 1;
    }
    Gf64 { exp, log }
};

impl Gf64 {
    pub fn mul(&self, a: u8, b: u8) -> u8 {
        if a == 0 || b == 0 {
            0
        } else {
            self.exp[self.log[a as usize] as usize + self.log[b as usize] as usize]
        }
    }
    pub fn alpha(&self, i: usize) -> u8 {
        self.exp[i % 63]
    }
}

/// The mother code's generator, (63,35): prod (x - a^i), i = 1..28; RS_G[k] is the coefficient of x^k.
pub const RS_G: [u8; 29] = {
    let gf = GF64;
    let mut h = [0u8; 29];
    h[0] = 1;
    let mut j = 1;
    while j <= 28 {
        let mut nh = [0u8; 29];
        let mut k = 0;
        while k < j {
            nh[k + 1] ^= h[k]; // x h
            if h[k] != 0 {
                nh[k] ^= gf.exp[gf.log[h[k] as usize] as usize + j]; // a^j h
            }
            k += 1;
        }
        h = nh;
        j += 1;
    }
    h
};

/// The 28 parity hexbits of the mother code for 35 info hexbits (info[0] the highest degree), highest degree first.
pub fn rs63_parity(info: &[u8; 35]) -> [u8; 28] {
    let gf = GF64;
    let mut r = [0u8; 28]; // r[0] is x^27
    for &d in info.iter() {
        let f = d ^ r[0];
        for k in 0..27 {
            r[k] = r[k + 1] ^ gf.mul(f, RS_G[27 - k]);
        }
        r[27] = gf.mul(f, RS_G[0]);
    }
    r
}

/// A derived code (BBAC annex A): k info hexbits, shortened by 35 - k leading zeros, the last `punct` parity hexbits
/// left out. Writes the codeword (info then parity) into out: k + 28 - punct hexbits.
pub fn rs_encode(info: &[u8], punct: usize, out: &mut [u8]) -> usize {
    let k = info.len();
    let mut m = [0u8; 35];
    m[35 - k..].copy_from_slice(info);
    let p = rs63_parity(&m);
    out[..k].copy_from_slice(info);
    let np = 28 - punct;
    out[k..k + np].copy_from_slice(&p[..np]);
    k + np
}

/// Bits (one a byte, MSB first) to hexbits.
pub fn bits_to_hex(bits: &[u8], out: &mut [u8]) {
    for (o, b) in out.iter_mut().zip(bits.chunks_exact(6)) {
        *o = b.iter().fold(0, |a, &x| (a << 1) | x);
    }
}

/// Hexbits to bits.
pub fn hex_to_bits(h: &[u8], out: &mut [u8]) {
    for (i, &x) in h.iter().enumerate() {
        for k in 0..6 {
            out[6 * i + k] = (x >> (5 - k)) & 1;
        }
    }
}

// ── CRCs ──

/// The MAC PDU's CRC-12 (BBAC 7.x): x^12+x^11+x^7+x^4+x^2+x+1 over the bits, the remainder inverted.
pub fn crc12(bits: &[u8]) -> u16 {
    let mut r: u16 = 0;
    for &b in bits {
        let fb = ((r >> 11) & 1) as u8 ^ b;
        r = (r << 1) & 0xfff;
        if fb != 0 {
            r ^= 0x897;
        }
    }
    r ^ 0xfff
}

/// CRC-CCITT as BAAA-A 6.2 defines it (the header block's and a TSBK's): x^16+x^12+x^5+1, inverted.
pub fn crc16_ccitt(octets: &[u8]) -> u16 {
    let mut r: u16 = 0;
    for &o in octets {
        for k in (0..8).rev() {
            let fb = ((r >> 15) as u8 ^ (o >> k)) & 1;
            r <<= 1;
            if fb != 0 {
                r ^= 0x1021;
            }
        }
    }
    r ^ 0xffff
}

// ── Phase 1: NID, trellis, interleaver, sync, status symbols (BAAA-A 7 and 8) ──

/// The frame sync, 48 bits (24 dibits).
pub const FS: u64 = 0x5575_f5ff_77ff;

/// The NID's (63,16,23) BCH parity and the parity bit, 48 bits a row, a row an info bit (NAC A11 first, then the DUID
/// S3..S0): BAAA-A 8.5.2.
const NID_ROWS: [u64; 16] = [
    0o6331141367235452,
    0o5265521614723276,
    0o4603711461164164,
    0o2301744630472072,
    0o7271623073000466,
    0o5605650752635660,
    0o2702724365316730,
    0o1341352172547354,
    0o0560565075263566,
    0o6141333751704220,
    0o3060555764742110,
    0o1430266772361044,
    0o0614133375170422,
    0o6037114611641642,
    0o5326507063515373,
    0o4662302756473127,
];

/// The 64-bit NID for a NAC and a DUID.
pub fn nid(nac: u16, duid: u8) -> u64 {
    let info = ((nac as u64 & 0xfff) << 4) | (duid as u64 & 0xf);
    let mut p = 0u64;
    for (i, row) in NID_ROWS.iter().enumerate() {
        if (info >> (15 - i)) & 1 != 0 {
            p ^= row;
        }
    }
    (info << 48) | p
}

/// The rate 1/2 trellis's constellation points, [state][input] (BAAA-A table 7-2).
const TRELLIS12: [[u8; 4]; 4] = [[0, 15, 12, 3], [4, 11, 8, 7], [13, 2, 1, 14], [9, 6, 5, 10]];
/// A constellation point's dibit pair, as symbols (table 7-3).
const POINT: [[i8; 2]; 16] = [
    [1, -1],
    [-1, -1],
    [3, -3],
    [-3, -3],
    [-3, -1],
    [3, -1],
    [-1, -3],
    [1, -3],
    [-3, 3],
    [3, 3],
    [-1, 1],
    [1, 1],
    [1, 3],
    [-1, 3],
    [3, 1],
    [-3, 1],
];

/// The interleaver: out[o] = in[INTERLEAVE[o]] (table 7-4).
pub const INTERLEAVE: [u8; 98] = {
    let mut t = [0u8; 98];
    let mut o = 0;
    let mut g = 0;
    while g < 4 {
        let mut i = 2 * g;
        while i < 98 {
            t[o] = i as u8;
            t[o + 1] = i as u8 + 1;
            o += 2;
            i += 8;
        }
        g += 1;
    }
    t
};

/// A 12-octet block (a TSBK, a PDU's header) through the rate 1/2 trellis and the interleaver: 98 dibits.
pub fn trellis12(block: &[u8; 12], out: &mut [u8; 98]) {
    let mut coded = [0u8; 98];
    let mut state = 0usize;
    for i in 0..49 {
        let input = if i < 48 { ((block[i / 4] >> (6 - 2 * (i % 4))) & 3) as usize } else { 0 };
        let p = POINT[TRELLIS12[state][input] as usize];
        coded[2 * i] = dibit_of(p[0]);
        coded[2 * i + 1] = dibit_of(p[1]);
        state = input;
    }
    for o in 0..98 {
        out[o] = coded[INTERLEAVE[o] as usize];
    }
}

/// A TSBK's 12 octets from its first 10 (LB, P, opcode, MFID, arguments): the CRC appended.
pub fn tsbk_crc(ten: &[u8; 10]) -> [u8; 12] {
    let mut b = [0u8; 12];
    b[..10].copy_from_slice(ten);
    let c = crc16_ccitt(ten);
    b[10] = (c >> 8) as u8;
    b[11] = c as u8;
    b
}

/// Dibits with the status symbols inserted: after each 35 data dibits, counted from the frame sync's first, the
/// next status symbol from `ss`. `pos` counts dibits since the last status symbol (carried across calls).
pub fn with_status(data: &[u8], pos: &mut u32, ss: &mut dyn FnMut() -> u8, out: &mut [u8]) -> usize {
    let mut n = 0;
    for &d in data {
        out[n] = d;
        n += 1;
        *pos += 1;
        if *pos == 35 {
            out[n] = ss() & 3;
            n += 1;
            *pos = 0;
        }
    }
    n
}

// ── Phase 2: DUID, ISCH, scrambling (BBAC 5 and 7) ──

/// The DUID's (8,4,4) code: the 4 info bits and 4 parity bits.
pub fn duid8(info: u8) -> u8 {
    const ROWS: [u8; 4] = [0b1000_1101, 0b0100_1011, 0b0010_1110, 0b0001_0111];
    let mut c = 0;
    for (i, r) in ROWS.iter().enumerate() {
        if (info >> (3 - i)) & 1 != 0 {
            c ^= r;
        }
    }
    c
}

/// DUID values (BBAC table 5-3).
pub const DUID_4V: u8 = 0b0000;
pub const DUID_2V: u8 = 0b0110;
pub const DUID_SACCH_S: u8 = 0b0011;
pub const DUID_FACCH_S: u8 = 0b1001;
pub const DUID_SACCH_U: u8 = 0b1100;
pub const DUID_FACCH_U: u8 = 0b1111;

/// The VCH S-ISCH's sync, 40 bits (BBAC-1 table 5-1).
pub const S_ISCH: u64 = 0x57_5d57_f7ff;

/// The I-ISCH's (40,9,16) generator, a row an info bit (bit 8 first), and the coset word (BBAC 5.5).
const ISCH_G: [u64; 9] = [
    0b1000100000010110110011100011011011010111,
    0b0010000000011101111111010100111101100100,
    0b0001000000001111010010110001011101011000,
    0b0000110000000000110111101101000110001110,
    0b0000001000001000000001111111011111111111,
    0b0000100100000100100011011001101101110010,
    0b0000000010011101101000111010000101110001,
    0b0000000001011000110010111010101001001110,
    0b0000000000110100001111011000010110010111,
];
const ISCH_C0: u64 = 0b0001100001000010001010011101010001100001;

/// The I-ISCH's 40 bits: channel number (0, 1), ISCH location (0-2), FR, ultraframe count (0-3).
pub fn i_isch(chan: u8, loc: u8, fr: bool, uf: u8) -> u64 {
    let info: u16 = ((chan as u16 & 3) << 5) | ((loc as u16 & 3) << 3) | ((fr as u16) << 2) | (uf as u16 & 3);
    let mut c = 0u64;
    for (i, r) in ISCH_G.iter().enumerate() {
        if (info >> (8 - i)) & 1 != 0 {
            c ^= r;
        }
    }
    c ^ ISCH_C0
}

/// The scrambling seed (BBAC 7.2.5): WACN, system ID and NAC; 0 becomes all ones.
pub fn scramble_seed(wacn: u32, sysid: u16, nac: u16) -> u64 {
    let s = ((wacn as u64 & 0xfffff) << 24) | ((sysid as u64 & 0xfff) << 12) | (nac as u64 & 0xfff);
    if s == 0 {
        (1 << 44) - 1
    } else {
        s
    }
}

/// The outbound scrambling sequence, a superframe's 4320 bits from the seed (G(x) = x^44 + x^40 + x^35 + x^29 + x^24
/// + x^10 + 1, as BBAC figure 7-3's matrix runs it), packed MSB first: bit k is out[k / 8] >> (7 - k % 8).
pub fn scramble_seq(seed: u64, out: &mut [u8; 540]) {
    const MASK: u64 = (1 << 44) - 1;
    const TAPS: u64 = (1 << 3) | (1 << 8) | (1 << 14) | (1 << 19) | (1 << 33) | (1 << 43);
    let mut s = seed & MASK;
    for byte in out.iter_mut() {
        let mut v = 0u8;
        for _ in 0..8 {
            v = (v << 1) | ((s >> 43) & 1) as u8;
            s = ((s << 1) & MASK) | ((s & TAPS).count_ones() & 1) as u64;
        }
        *byte = v;
    }
}

// ── the half-rate voice frame (BABA-1 5) ──

/// The [23,12] Golay code's parity, 11 bits: g(x) = x^11 + x^10 + x^6 + x^5 + x^4 + x^2 + 1, systematic.
pub fn golay23_parity(u: u16) -> u16 {
    let mut r = (u as u32 & 0xfff) << 11;
    for i in (11..23).rev() {
        if (r >> i) & 1 != 0 {
            r ^= 0xc75 << (i - 11);
        }
    }
    r as u16
}

/// The [23,12] codeword: info then parity.
pub fn golay23(u: u16) -> u32 {
    ((u as u32 & 0xfff) << 11) | golay23_parity(u) as u32
}

/// The [24,12] codeword: the [23,12] one and an even-parity bit.
pub fn golay24(u: u16) -> u32 {
    let c = golay23(u);
    (c << 1) | (c.count_ones() & 1)
}

/// A half-rate frame's 49 bits (b0..b8 prioritized: u0 12, u1 12, u2 11, u3 14 bits) as its 36 dibits.
pub fn halfrate_dibits(u: [u16; 4], out: &mut [u8; 36]) {
    let c0 = golay24(u[0]);
    // the modulation vector m1 from u0 (BABA-1 5.3)
    let mut pr: u32 = 16 * (u[0] as u32 & 0xfff);
    let mut m1: u32 = 0;
    for _ in 0..23 {
        pr = (173 * pr + 13849) & 0xffff;
        m1 = (m1 << 1) | (pr >> 15);
    }
    let c1 = golay23(u[1]) ^ m1;
    let c2 = u[2] as u32 & 0x7ff;
    let c3 = u[3] as u32 & 0x3fff;
    let c = [c0, c1, c2, c3];
    let bit = |v: usize, n: u32| ((c[v] >> n) & 1) as u8;
    // annex H: the 36 symbols' two bits, (vector, bit)
    for (s, o) in out.iter_mut().enumerate() {
        let (a, b) = HALFRATE_MAP[s];
        *o = (bit(a.0 as usize, a.1 as u32) << 1) | bit(b.0 as usize, b.1 as u32);
    }
}

/// BABA-1 annex H: symbol k's bit 1 and bit 0 as (code vector, bit).
const HALFRATE_MAP: [((u8, u8), (u8, u8)); 36] = [
    ((0, 23), (0, 5)),
    ((1, 10), (2, 3)),
    ((0, 22), (0, 4)),
    ((1, 9), (2, 2)),
    ((0, 21), (0, 3)),
    ((1, 8), (2, 1)),
    ((0, 20), (0, 2)),
    ((1, 7), (2, 0)),
    ((0, 19), (0, 1)),
    ((1, 6), (3, 13)),
    ((0, 18), (0, 0)),
    ((1, 5), (3, 12)),
    ((0, 17), (1, 22)),
    ((1, 4), (3, 11)),
    ((0, 16), (1, 21)),
    ((1, 3), (3, 10)),
    ((0, 15), (1, 20)),
    ((1, 2), (3, 9)),
    ((0, 14), (1, 19)),
    ((1, 1), (3, 8)),
    ((0, 13), (1, 18)),
    ((1, 0), (3, 7)),
    ((0, 12), (1, 17)),
    ((2, 10), (3, 6)),
    ((0, 11), (1, 16)),
    ((2, 9), (3, 5)),
    ((0, 10), (1, 15)),
    ((2, 8), (3, 4)),
    ((0, 9), (1, 14)),
    ((2, 7), (3, 3)),
    ((0, 8), (1, 13)),
    ((2, 6), (3, 2)),
    ((0, 7), (1, 12)),
    ((2, 5), (3, 1)),
    ((0, 6), (1, 11)),
    ((2, 4), (3, 0)),
];

/// A half-rate frame's quantizer values b0..b8 (BABA-1 table 2) prioritized into u0..u3 (tables 5-8).
pub fn halfrate_u(b: [u16; 9]) -> [u16; 4] {
    let bit = |i: usize, n: u32| (b[i] >> n) & 1;
    let u0 = ((b[0] >> 3) & 0xf) << 8 | ((b[1] >> 1) & 0xf) << 4 | ((b[2] >> 1) & 0xf);
    let u1 = ((b[3] >> 1) & 0xff) << 4 | ((b[4] >> 3) & 0xf);
    let u2 = ((b[5] >> 1) & 0xf) << 7 | ((b[6] >> 1) & 7) << 4 | ((b[7] >> 1) & 7) << 1 | bit(8, 2);
    let u3 = bit(1, 0) << 13
        | bit(2, 0) << 12
        | (b[0] & 7) << 9
        | bit(3, 0) << 8
        | (b[4] & 7) << 5
        | bit(5, 0) << 4
        | bit(6, 0) << 3
        | bit(7, 0) << 2
        | (b[8] & 3);
    [u0, u1, u2, u3]
}

/// The silence frame: b0 = 124 (BABA-1 table 4), the rest 0.
pub fn halfrate_silence() -> [u16; 4] {
    halfrate_u([124, 0, 0, 0, 0, 0, 0, 0, 0])
}

// ── Phase 1 voice codes (BAAA-A 5.6-5.9) ──

/// A shortened Reed-Solomon code with r parity hexbits, from the same field and generator family (roots a^1..a^r):
/// the (36,20,17) header, (24,12,13) link control and (24,16,9) encryption sync codes. Writes info then parity.
pub fn rs_encode_r(info: &[u8], r: usize, out: &mut [u8]) {
    let gf = GF64;
    let mut g = [0u8; 29];
    g[0] = 1;
    for j in 1..=r {
        let mut ng = [0u8; 29];
        for k in 0..j {
            ng[k + 1] ^= g[k];
            ng[k] ^= gf.mul(g[k], gf.alpha(j));
        }
        g = ng;
    }
    let mut p = [0u8; 28];
    for &d in info {
        let f = d ^ p[0];
        for k in 0..r - 1 {
            p[k] = p[k + 1] ^ gf.mul(f, g[r - 1 - k]);
        }
        p[r - 1] = gf.mul(f, g[0]);
    }
    out[..info.len()].copy_from_slice(info);
    out[info.len()..info.len() + r].copy_from_slice(&p[..r]);
}

/// The (18,6,8) shortened Golay codeword of a hexbit: the (24,12,8) one less its six leading zeros.
pub fn golay18(h: u8) -> u32 {
    golay24(h as u16 & 0x3f) & 0x3ffff
}

/// The (10,6,3) shortened Hamming codeword of a hexbit (table 5-4).
pub fn hamming10(h: u8) -> u16 {
    const P: [u8; 6] = [0b1110, 0b1101, 0b1011, 0b0111, 0b0011, 0b1100];
    let mut p = 0;
    for (i, r) in P.iter().enumerate() {
        if (h >> (5 - i)) & 1 != 0 {
            p ^= r;
        }
    }
    ((h as u16 & 0x3f) << 4) | p as u16
}

/// The (15,11,3) Hamming codeword (table 5-4).
pub fn hamming15(u: u16) -> u16 {
    const P: [u8; 11] = [0xf, 0xe, 0xd, 0xc, 0xb, 0xa, 0x9, 0x7, 0x6, 0x5, 0x3];
    let mut p = 0;
    for (i, r) in P.iter().enumerate() {
        if (u >> (10 - i)) & 1 != 0 {
            p ^= r;
        }
    }
    ((u & 0x7ff) << 4) | p as u16
}

/// The low speed data's (16,8,5) shortened cyclic codeword of an octet: g(x) = x^8 + x^5 + x^4 + x^3 + 1.
pub fn lsd16(o: u8) -> u16 {
    let mut r = (o as u32) << 8;
    for i in (8..16).rev() {
        if (r >> i) & 1 != 0 {
            r ^= 0x139 << (i - 8);
        }
    }
    ((o as u16) << 8) | r as u16
}

/// An IMBE (full-rate) voice frame's 88 bits, u0..u7 (12, 12, 12, 12, 11, 11, 11, 7 bits), as its 72 dibits (BAAA-A
/// 5.3: Golay, Hamming, the PN coset, the interleave of table 5-1).
pub fn imbe_dibits(u: [u16; 8], out: &mut [u8; 72]) {
    let mut c = [0u32; 8];
    c[0] = golay23(u[0]);
    for i in 1..4 {
        c[i] = golay23(u[i]);
    }
    for i in 4..7 {
        c[i] = hamming15(u[i]) as u32;
    }
    c[7] = u[7] as u32 & 0x7f;
    let mut p: u32 = 16 * (u[0] as u32 & 0xfff);
    let mut pn = |n: u32| {
        let mut m = 0u32;
        for _ in 0..n {
            p = (173 * p + 13849) & 0xffff;
            m = (m << 1) | (p >> 15);
        }
        m
    };
    for i in 1..4 {
        c[i] ^= pn(23);
    }
    for i in 4..7 {
        c[i] ^= pn(15);
    }
    for (s, o) in out.iter_mut().enumerate() {
        let (a, b) = IMBE_MAP[s];
        let bit = |x: (u8, u8)| ((c[x.0 as usize] >> x.1) & 1) as u8;
        *o = (bit(a) << 1) | bit(b);
    }
}

/// BAAA-A table 5-1: symbol k's bit 1 and bit 0 as (code word, bit).
const IMBE_MAP: [((u8, u8), (u8, u8)); 72] = [
    ((0, 22), (1, 21)), ((2, 20), (3, 19)), ((4, 10), (5, 1)), ((1, 20), (0, 21)), ((3, 18), (2, 19)),
    ((5, 0), (4, 9)), ((0, 20), (1, 19)), ((2, 18), (3, 17)), ((4, 8), (6, 14)), ((1, 18), (0, 19)),
    ((3, 16), (2, 17)), ((6, 13), (4, 7)), ((0, 18), (1, 17)), ((2, 16), (3, 15)), ((4, 6), (6, 12)),
    ((1, 16), (0, 17)), ((3, 14), (2, 15)), ((6, 11), (4, 5)), ((0, 16), (1, 15)), ((2, 14), (3, 13)),
    ((4, 4), (6, 10)), ((1, 14), (0, 15)), ((3, 12), (2, 13)), ((6, 9), (4, 3)), ((0, 14), (1, 13)),
    ((2, 12), (3, 11)), ((4, 2), (6, 8)), ((1, 12), (0, 13)), ((3, 10), (2, 11)), ((6, 7), (4, 1)),
    ((0, 12), (1, 11)), ((2, 10), (3, 9)), ((4, 0), (6, 6)), ((1, 10), (0, 11)), ((3, 8), (2, 9)),
    ((6, 5), (5, 14)), ((0, 10), (1, 9)), ((2, 8), (3, 7)), ((5, 13), (6, 4)), ((1, 8), (0, 9)),
    ((3, 6), (2, 7)), ((6, 3), (5, 12)), ((0, 8), (1, 7)), ((2, 6), (3, 5)), ((5, 11), (6, 2)),
    ((1, 6), (0, 7)), ((3, 4), (2, 5)), ((6, 1), (5, 10)), ((0, 6), (1, 5)), ((2, 4), (3, 3)),
    ((5, 9), (6, 0)), ((1, 4), (0, 5)), ((3, 2), (2, 3)), ((7, 6), (5, 8)), ((0, 4), (1, 3)),
    ((2, 2), (3, 1)), ((5, 7), (7, 5)), ((1, 2), (0, 3)), ((3, 0), (2, 1)), ((7, 4), (5, 6)),
    ((0, 2), (1, 1)), ((2, 0), (4, 14)), ((5, 5), (7, 3)), ((1, 0), (0, 1)), ((4, 13), (3, 22)),
    ((7, 2), (5, 4)), ((0, 0), (2, 22)), ((3, 21), (4, 12)), ((5, 3), (7, 1)), ((2, 21), (1, 22)),
    ((4, 11), (3, 20)), ((7, 0), (5, 2)),
];

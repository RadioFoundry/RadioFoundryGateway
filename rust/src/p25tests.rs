// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The P25 coding's tests against the TIA-102 documents' own tables (p25code.rs).

use crate::p25code::*;

/// BBAC table A-2: the mother code's generator matrix, the parity of its first and last rows.
#[test]
fn rs_generator_matches_table_a2() {
    let row0 = [
        11, 12, 19, 62, 13, 63, 40, 50, 13, 12, 10, 7, 60, 37, 19, 57, 40, 52, 8, 14, 18, 57, 63, 16, 41, 49, 26, 6,
    ];
    let row34 =
        [22, 45, 53, 10, 41, 55, 35, 10, 22, 29, 23, 13, 61, 45, 34, 55, 40, 37, 46, 49, 34, 41, 9, 43, 7, 20, 11, 28];
    let mut m = [0u8; 35];
    m[0] = 1;
    assert_eq!(rs63_parity(&m), row0);
    m[0] = 0;
    m[34] = 1;
    assert_eq!(rs63_parity(&m), row34);
}

/// A codeword of the mother code is zero at a^1..a^28.
#[test]
fn rs_codeword_roots() {
    let gf = GF64;
    let mut m = [0u8; 35];
    for (i, x) in m.iter_mut().enumerate() {
        *x = ((i * 37 + 5) % 64) as u8;
    }
    let p = rs63_parity(&m);
    let mut c = [0u8; 63];
    c[..35].copy_from_slice(&m);
    c[35..].copy_from_slice(&p);
    for j in 1..=28 {
        let a = gf.alpha(j);
        let mut v = 0u8;
        for &x in c.iter() {
            v = gf.mul(v, a) ^ x;
        }
        assert_eq!(v, 0, "root a^{j}");
    }
    // the derived codes' lengths
    let mut out = [0u8; 63];
    assert_eq!(rs_encode(&m[..30], 6, &mut out), 52); // I-OEMI
    assert_eq!(rs_encode(&m[..16], 0, &mut out), 44); // ESS
    assert_eq!(rs_encode(&m[..26], 9, &mut out), 45); // S-OEMI
}

/// BAAA-A table 8-4: the NID's parity bit for each DUID.
#[test]
fn nid_parity_bit() {
    for (duid, p) in [(0x0, 0), (0x3, 0), (0x5, 1), (0xa, 1), (0xc, 0), (0xf, 0)] {
        for nac in [0x000, 0x293, 0xfff] {
            assert_eq!(nid(nac, duid) & 1, p, "duid {duid:x} nac {nac:x}");
        }
    }
    assert_eq!(nid(0x293, 7) >> 48, 0x2937);
}

/// The NID's 63 bits are a BCH codeword: divisible by g(x) (octal 6331 1413 6723 5453).
#[test]
fn nid_is_bch_codeword() {
    let g: u64 = 0o6331141367235453;
    for nac in [0x001, 0x293, 0xabc] {
        let mut c = nid(nac, 7) >> 1;
        for i in (47..63).rev() {
            if (c >> i) & 1 != 0 {
                c ^= g << (i - 47);
            }
        }
        assert_eq!(c, 0);
    }
}

/// The Golay code's first generator rows (BABA-1 5.2: G24,12's rows 1 and 2).
#[test]
fn golay_rows() {
    assert_eq!(golay24(0x800) & 0xfff, 0b1100_0111_0101);
    assert_eq!(golay24(0x400) & 0xfff, 0b0110_0011_1011);
}

#[test]
fn crcs() {
    // CRC-CCITT, init 0, the remainder inverted: XMODEM's check value 0x31c3, inverted
    assert_eq!(crc16_ccitt(b"123456789"), !0x31c3u16);
    // CRC-12: the message with its (uninverted) remainder divides evenly
    let bits = [1u8, 0, 1, 1, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 1, 1, 0, 1];
    let r = crc12(&bits) ^ 0xfff;
    let mut all = [0u8; 30];
    all[..18].copy_from_slice(&bits);
    for k in 0..12 {
        all[18 + k] = ((r >> (11 - k)) & 1) as u8;
    }
    assert_eq!(crc12(&all), 0xfff);
}

#[test]
fn interleave_is_permutation() {
    let mut seen = [false; 98];
    for &i in INTERLEAVE.iter() {
        assert!(!seen[i as usize]);
        seen[i as usize] = true;
    }
    // BAAA-A table 7-4's corners
    assert_eq!(INTERLEAVE[2], 8);
    assert_eq!(INTERLEAVE[25], 97);
    assert_eq!(INTERLEAVE[26], 2);
    assert_eq!(INTERLEAVE[73], 93);
    assert_eq!(INTERLEAVE[97], 95);
}

/// Every DUID codeword is at distance 4 or more from every other.
#[test]
fn duid_distance() {
    for a in 0..16u8 {
        for b in 0..a {
            assert!((duid8(a) ^ duid8(b)).count_ones() >= 4);
        }
    }
}

/// The I-ISCH words are at distance 16 or more from each other.
#[test]
fn isch_distance() {
    let mut w = [0u64; 128]; // the reserved bits 0
    for (i, x) in w.iter_mut().enumerate() {
        let i = i as u16;
        *x = i_isch(((i >> 5) & 3) as u8, ((i >> 3) & 3) as u8, (i >> 2) & 1 != 0, (i & 3) as u8);
    }
    for a in 0..128 {
        for b in 0..a {
            assert!((w[a] ^ w[b]).count_ones() >= 16);
        }
    }
}

/// The scrambler: the all-ones seed's first bits are its own top bits; the period is long.
#[test]
fn scrambler() {
    let mut s = [0u8; 540];
    scramble_seq(scramble_seed(0, 0, 0), &mut s);
    assert_eq!(s[0], 0xff);
    assert_eq!(&s[..5], &[0xff, 0xff, 0xff, 0xff, 0xff]);
    let mut t = [0u8; 540];
    scramble_seq(scramble_seed(0xbee00, 0x123, 0x293), &mut t);
    assert_ne!(s, t);
    assert_eq!(t[0], (0xbee00u32 >> 12) as u8);
}

/// The half-rate frame's map uses every code bit once.
#[test]
fn halfrate_map() {
    let mut d = [0u8; 36];
    // a frame with one bit set in each vector lands one 1 bit
    for (v, n) in [(0usize, 12u32), (1, 12), (2, 11), (3, 14)] {
        for k in 0..n {
            let mut u = [0u16; 4];
            u[v] = 1 << k;
            if v == 0 {
                continue; // u0 also sets c1's modulation
            }
            halfrate_dibits(u, &mut d);
            let mut z = [0u8; 36];
            halfrate_dibits([0; 4], &mut z);
            let diff: u32 = d.iter().zip(z.iter()).map(|(a, b)| (a ^ b).count_ones()).sum();
            let expect = match v {
                1 => golay23(1 << k).count_ones(),
                _ => 1,
            };
            assert_eq!(diff, expect, "vector {v} bit {k}");
        }
    }
    let u = halfrate_silence();
    assert_eq!(u[0] >> 8, 124 >> 3);
    assert_eq!((u[3] >> 9) & 7, 124 & 7);
}

// ── the TDMA framer (p25tdma.rs) ──

use crate::p25tdma::*;

fn cfg(scramble: bool) -> TdmaCfg {
    TdmaCfg {
        nac: 0x293,
        wacn: 0xbee00,
        sysid: 0x2a1,
        scramble,
        seed: None,
        voice: Voice::Silence,
        given: [[0; 4]; MAX_VOICE],
        ngiven: 0,
    }
}

/// A signaling burst's PDU back out: descrambled, RS parity checked, the CRC checked; its octets (21 from a SACCH's
/// I-OEMI, the first 18 from a FACCH's S-OEMI, whose sync is checked in the clear at 79-99 as BBAC table E-8 has it).
fn read_pdu(tx: &Tdma, b: &[u8; BURST], slot: usize, scrambled: bool) -> [u8; 21] {
    let seed = scramble_seed(tx.cfg.wacn, tx.cfg.sysid, tx.cfg.nac);
    let mut seq = [0u8; 540];
    scramble_seq(seed, &mut seq);
    let facch = !is_sacch(slot);
    let pos: Vec<usize> = if facch {
        assert_eq!(&b[79..100], &[1, 1, 1, 3, 1, 1, 1, 3, 1, 3, 3, 1, 3, 1, 1, 3, 3, 3, 3, 3, 3], "S-OEMI sync");
        (11..47).chain(48..79).chain(100..132).chain(133..169).collect()
    } else {
        (11..47).chain(48..132).chain(133..169).collect()
    };
    let (n, k, punct, nbits) = if facch { (45, 26, 9, 156) } else { (52, 30, 6, 180) };
    let mut bits = [0u8; 312];
    for (i, &p) in pos.iter().enumerate() {
        let mut d = b[p];
        if scrambled {
            let o = 360 * slot + 2 * p;
            let s = |o: usize| (seq[o / 8] >> (7 - o % 8)) & 1;
            d ^= (s(o) << 1) | s(o + 1);
        }
        bits[2 * i] = d >> 1;
        bits[2 * i + 1] = d & 1;
    }
    assert_eq!(pos.len(), 3 * n);
    let mut hex = [0u8; 52];
    bits_to_hex(&bits[..6 * n], &mut hex[..n]);
    let mut cw = [0u8; 52];
    rs_encode(&hex[..k], punct, &mut cw[..n]);
    assert_eq!(cw[..n], hex[..n], "RS parity");
    let crc = bits[nbits - 12..nbits].iter().fold(0u16, |a, &x| (a << 1) | x as u16);
    assert_eq!(crc12(&bits[..nbits - 12]), crc, "CRC-12");
    let mut o = [0u8; 21];
    for (i, x) in o.iter_mut().enumerate().take((nbits - 12) / 8) {
        *x = bits[8 * i..8 * i + 8].iter().fold(0, |a, &v| (a << 1) | v);
    }
    o
}

fn duid_of(b: &[u8; BURST]) -> u8 {
    let c = (b[10] << 6) | (b[47] << 4) | (b[132] << 2) | b[169];
    (0..16u8).find(|&i| duid8(i) == c).expect("a DUID codeword")
}

/// A call on LCH 0: idle, two MAC_PTTs, voice 4V 4V 4V 4V 2V, two MAC_END_PTTs (unscrambled), idle; LCH 1 idle;
/// the ISCHs in their places; the SACCH MAC_ACTIVE with the call's group and source.
#[test]
fn tdma_call_sequence() {
    let mut tx = Tdma::new(cfg(true));
    assert!(tx.add_call(0, 0x1234, 0x00abcd, 12, 10));
    assert!(!tx.add_call(0, 1, 1, 20, 1), "overlap refused");
    let mut b = [0u8; BURST];
    let mut lch0 = Vec::new();
    let mut prev_tail = [0u8; 10];
    tx.lead_isch(&mut prev_tail);
    for t in 0..12 * 6 {
        let info = tx.next(&mut b);
        let s = t % 12;
        // the ISCH: the previous burst's tail and this one's head
        let mut w = 0u64;
        for &d in prev_tail.iter().chain(b[..10].iter()) {
            w = (w << 2) | d as u64;
        }
        prev_tail.copy_from_slice(&b[170..]);
        if [0, 1, 4, 5, 8, 9].contains(&s) {
            assert_eq!(w, i_isch(LCH_OF[s], (s / 4) as u8, false, ((t / 12) % 4) as u8), "I-ISCH slot {t}");
        } else {
            assert_eq!(w, S_ISCH, "S-ISCH slot {t}");
        }
        let duid = duid_of(&b);
        assert_eq!(duid, info.duid);
        if LCH_OF[s] == 0 && !is_sacch(s) {
            lch0.push(duid);
        }
        if duid == DUID_FACCH_S || duid == DUID_SACCH_S || duid == DUID_FACCH_U || duid == DUID_SACCH_U {
            let pdu = read_pdu(&tx, &b, s, duid == DUID_FACCH_S || duid == DUID_SACCH_S);
            assert_eq!(pdu[0] >> 5, info.mac);
            if info.mac == MAC_PTT {
                assert_eq!(&pdu[13..18], &[0x00, 0xab, 0xcd, 0x12, 0x34]);
            }
            if info.mac == MAC_ACTIVE {
                assert_eq!(&pdu[1..8], &[0x01, 0, 0x12, 0x34, 0x00, 0xab, 0xcd]);
            }
            if info.mac == MAC_END_PTT {
                assert_eq!(duid, DUID_FACCH_U);
            }
        }
    }
    // slot 12 is superframe 1's first: LCH 0's bursts 5.. are the call
    let (f, v4, v2, fu) = (DUID_FACCH_S, DUID_4V, DUID_2V, DUID_FACCH_U);
    let expect = [f, f, f, f, f, f, f, v4, v4, v4, v4, v2, v4, v4, v4, v4, v2, fu, fu, f];
    assert_eq!(&lch0[..20], &expect);
}

/// The MAC_PTTs' offsets point at the first 4V (BBAC figure 8-68).
#[test]
fn tdma_ptt_offsets() {
    let mut tx = Tdma::new(cfg(false));
    tx.add_call(1, 7, 9, 0, 5);
    let mut b = [0u8; BURST];
    let mut offs = Vec::new();
    for t in 0..12 {
        let info = tx.next(&mut b);
        if info.mac == MAC_PTT {
            let pdu = read_pdu(&tx, &b, t, false);
            offs.push((pdu[0] >> 2) & 7);
        }
    }
    assert_eq!(offs, [1, 0]);
}

// ── the control channel (p25cc.rs) ──

use crate::p25cc::*;

/// A TSBK back from its 98 dibits: deinterleaved and trellis decoded (no errors: the one input that fits), its CRC
/// checked.
fn read_tsbk(d: &[u8]) -> [u8; 12] {
    const T: [[u8; 4]; 4] = [[0, 15, 12, 3], [4, 11, 8, 7], [13, 2, 1, 14], [9, 6, 5, 10]];
    const P: [[i8; 2]; 16] = [
        [1, -1], [-1, -1], [3, -3], [-3, -3], [-3, -1], [3, -1], [-1, -3], [1, -3],
        [-3, 3], [3, 3], [-1, 1], [1, 1], [1, 3], [-1, 3], [3, 1], [-3, 1],
    ];
    let mut c = [0u8; 98];
    for o in 0..98 {
        c[INTERLEAVE[o] as usize] = d[o];
    }
    let mut state = 0usize;
    let mut out = [0u8; 12];
    for i in 0..49 {
        let pair = [SYM[c[2 * i] as usize], SYM[c[2 * i + 1] as usize]];
        let input = (0..4).find(|&x| P[T[state][x] as usize] == pair).expect("a trellis path");
        if i < 48 {
            out[i / 4] |= (input as u8) << (6 - 2 * (i % 4));
        } else {
            assert_eq!(input, 0, "flush");
        }
        state = input;
    }
    let mut ten = [0u8; 10];
    ten.copy_from_slice(&out[..10]);
    assert_eq!(tsbk_crc(&ten), out, "TSBK CRC");
    out
}

fn cc() -> Cc {
    let tdma = Iden { id: 1, tdma: true, base_hz: 461_000_000, spacing_hz: 6250, tx_offset_hz: 0 };
    let vu = Iden { id: 2, tdma: false, base_hz: 461_000_000, spacing_hz: 6250, tx_offset_hz: 0 };
    Cc::new(CcCfg {
        nac: 0x293,
        wacn: 0xbee00,
        sysid: 0x2a1,
        rfss: 1,
        site: 2,
        lra: 3,
        ssc: 0x70,
        chan: vu.channel(461_137_500, 0).unwrap(),
        idens: [tdma, vu],
        nidens: 2,
    })
}

/// An OSP: frame sync, the NID ($7), status symbols every 35 dibits, three TSBKs with the last LB; a grant three times
/// at its call's start, then updates; the broadcasts' fields.
#[test]
fn cc_osp() {
    let mut c = cc();
    let ch = c.cfg.idens[0].channel(461_187_500, 1).unwrap();
    assert_eq!(ch, 0x1000 | (2 * 30 + 1));
    c.grants[0] = Grant { chan: ch, tg: 0x1234, src: 0xabcd, from: 2, to: 6 };
    c.ngrants = 1;
    let mut o = [0u8; OSP];
    let mut seen = Vec::new();
    for _ in 0..8 {
        c.next(&mut o);
        // drop the status symbols
        let mut d = Vec::new();
        for (i, &x) in o.iter().enumerate() {
            if i % 36 != 35 {
                d.push(x);
            }
        }
        assert_eq!(o[35], 0b11);
        assert_eq!(d.len(), 350);
        let fs = d[..24].iter().fold(0u64, |a, &x| (a << 2) | x as u64);
        assert_eq!(fs, FS);
        let n = d[24..56].iter().fold(0u64, |a, &x| (a << 2) | x as u64);
        assert_eq!(n, nid(0x293, 7));
        for k in 0..3 {
            let t = read_tsbk(&d[56 + 98 * k..56 + 98 * (k + 1)]);
            assert_eq!(t[0] >> 7, (k == 2) as u8, "LB");
            seen.push(t);
        }
    }
    let ops: Vec<u8> = seen.iter().map(|t| t[0] & 0x3f).collect();
    let grants = ops.iter().filter(|&&x| x == GRP_V_CH_GRANT).count();
    assert_eq!(grants, 3);
    assert!(ops.contains(&GRP_V_CH_GRANT_UPDT));
    let net = seen.iter().find(|t| t[0] & 0x3f == NET_STS_BCST).unwrap();
    assert_eq!(&net[2..10], &[3, 0xbe, 0xe0, 0x02, 0xa1, (c.cfg.chan >> 8) as u8, c.cfg.chan as u8, 0x70]);
    let iden = seen.iter().find(|t| t[0] & 0x3f == IDEN_UP_TDMA).unwrap();
    assert_eq!(iden[2], 0x13);
    assert_eq!(&iden[3..6], &[0, 0, 50]); // no offset, 6.25 kHz
    assert_eq!(u32::from_be_bytes([iden[6], iden[7], iden[8], iden[9]]), 461_000_000 / 5);
    let g = seen.iter().find(|t| t[0] & 0x3f == GRP_V_CH_GRANT).unwrap();
    assert_eq!(&g[3..10], &[(ch >> 8) as u8, ch as u8, 0x12, 0x34, 0, 0xab, 0xcd]);
}

// ── Phase 1 voice ──

fn oct(s: &str) -> Vec<u8> {
    s.split_whitespace().map(|x| u8::from_str_radix(x, 8).unwrap()).collect()
}

#[test]
fn fdma_codes_match_baaa() {
    // the first row of each generator matrix's parity part (BAAA-A 5.9)
    let cases: [(usize, usize, &str); 3] = [
        (12, 12, "62 44 03 25 14 16 27 03 53 04 36 47"),
        (16, 8, "51 45 67 15 64 67 52 12"),
        (20, 16, "74 37 34 06 02 07 44 64 26 14 26 44 54 13 77 05"),
    ];
    for (k, r, row) in cases {
        let mut info = vec![0u8; k];
        info[0] = 1;
        let mut cw = vec![0u8; k + r];
        rs_encode_r(&info, r, &mut cw);
        assert_eq!(&cw[k..], &oct(row)[..], "RS({},{})", k + r, k);
    }
    // the last row of the LC code too
    let mut info = [0u8; 12];
    info[11] = 1;
    let mut cw = [0u8; 24];
    rs_encode_r(&info, 12, &mut cw);
    assert_eq!(&cw[12..], &oct("71 05 55 03 71 34 60 11 74 02 41 50")[..]);
    assert_eq!(lsd16(0x41), 0x411e);
    assert_eq!(golay18(0o40), 0o403315);
    assert_eq!(hamming10(0b100000), 0b1000001110);
    assert_eq!(hamming15(1), 0b000_0000_0001_0011);
}

fn data_of(o: &[u8]) -> Vec<u8> {
    o.iter().enumerate().filter(|(i, _)| i % 36 != 35).map(|(_, &x)| x).collect()
}

#[test]
fn fdma_call_layout() {
    use crate::p25fdma::*;
    use crate::p25tdma::Voice;
    let mut f = Fdma::new(FdmaCfg { nac: 0x293, voice: Voice::Pattern, given: [[0; 8]; 16], ngiven: 0 });
    assert!(f.add_call(0x1234, 0xc0_0030, 72, 2));
    assert!(!f.add_call(1, 1, 72 + 396, 2));
    let mut o = [0u8; LDU];
    let mut seq = Vec::new();
    let mut ldu1 = Vec::new();
    let mut hdu = Vec::new();
    let mut tdulc = Vec::new();
    loop {
        let (du, n) = f.next(&mut o);
        seq.push((du, n));
        match du {
            Du::Ldu1 => ldu1 = o[..n].to_vec(),
            Du::Hdu => hdu = o[..n].to_vec(),
            Du::Tdulc => {
                tdulc.extend_from_slice(&o[..n]);
                break;
            }
            _ => {}
        }
    }
    assert_eq!(
        seq,
        vec![(Du::Idle, 36), (Du::Idle, 36), (Du::Hdu, HDU), (Du::Ldu1, LDU), (Du::Ldu2, LDU), (Du::Tdulc, TDULC)]
    );
    // annex 10.3: symbol positions (status symbols counted)
    let ss: Vec<u8> = (0..24).map(|k| ldu1[35 + 36 * k]).collect();
    assert!(ss.iter().all(|&x| x == 0b01 || x == 0b10) && ss.iter().filter(|&&x| x == 0b01).count() >= 4);
    let d = data_of(&ldu1);
    assert_eq!(d[..24].iter().fold(0u64, |a, &x| (a << 2) | x as u64), FS);
    assert_eq!(d[24..56].iter().fold(0u64, |a, &x| (a << 2) | x as u64), nid(0x293, 5));
    assert_eq!(ldu1[394], 0b11, "LC_information(23..22): the source's top bits");
    assert_eq!(ldu1[410], 0b11, "LC_information(5..4)");
    assert_eq!(ldu1[400], 0, "LC_information(17..16)");
    // the nine IMBE frames start at 57 (+ the first's), 226, 320, 415, 510, 604, 699, 789 (annex 10.3)
    let starts = [57usize, 0, 226, 320, 415, 510, 604, 699, 789];
    for (k, &s) in starts.iter().enumerate() {
        if s == 0 {
            continue;
        }
        let mut v = [0u8; 72];
        imbe_dibits([k as u16, 0, 0, 0, 0, 0, 0, 0], &mut v);
        let got: Vec<u8> = (s..).filter(|i| i % 36 != 35).take(72).map(|i| ldu1[i]).collect();
        assert_eq!(&got[..], &v[..], "IMBE {}", k + 1);
    }
    // LSD at 773: the octet 0, then its parity 0
    assert_eq!(&ldu1[773..789], &[0u8; 16][..]);
    // RS_parity_11 at 489: the LC codeword's hexbit 12
    let mut bits = [0u8; 72];
    octets_to_bits(&lc_group(0x1234, 0xc0_0030), &mut bits);
    let mut h = [0u8; 12];
    bits_to_hex(&bits, &mut h);
    let mut cw = [0u8; 24];
    rs_encode_r(&h, 12, &mut cw);
    assert_eq!(ldu1[489], cw[12] >> 4);
    // annex 10.2 and 10.6: the HDU's nulls at 390-394, the TDULC's at 205-214
    assert_eq!(&hdu[390..395], &[0u8; 5][..]);
    assert_eq!(hdu[168], 0, "MFID(7..6)");
    let t = data_of(&tdulc);
    assert_eq!(t[24..56].iter().fold(0u64, |a, &x| (a << 2) | x as u64), nid(0x293, 15));
    assert_eq!(tdulc[131], cw[12] >> 4, "RS_parity_11(5..4)");
    assert!(tdulc[205..215].iter().all(|&x| x == 0));
    // TGID in the header's last two hexbits' Golay words: hexbits 18, 19 at data 56 + 9*18
    let w = |i: usize| t_word(&data_of(&hdu)[56 + 9 * i..56 + 9 * (i + 1)]);
    assert_eq!(((w(18) >> 12) << 6) | (w(19) >> 12), 0x1234 & 0xfff);
}

/// A Phase 1 call's own frames go out in order in its LDUs, looped (here 4 frames over a superframe's 18).
#[test]
fn fdma_call_own_frames() {
    use crate::p25fdma::*;
    use crate::p25tdma::Voice;
    static AMB: [[u16; 8]; 4] = [
        [1, 2, 3, 4, 5, 6, 7, 8],
        [0xfff, 0, 0xabc, 0x123, 0x7ff, 0, 0x555, 0x7f],
        [9; 8],
        [0x800, 1, 0, 0, 0, 0, 0, 1],
    ];
    let mut f = Fdma::new(FdmaCfg { nac: 0x293, voice: Voice::Pattern, given: [[0; 8]; 16], ngiven: 0 });
    f.amb = &AMB;
    assert!(f.add_call_amb(7, 9, 72, 2, 0, 4));
    let mut o = [0u8; LDU];
    let (mut got, mut want) = (Vec::new(), Vec::new());
    // the nine frames' starts in an LDU (annex 10.3); the second's isn't checked (fdma_call_layout doesn't either)
    let starts = [57usize, 0, 226, 320, 415, 510, 604, 699, 789];
    let mut k = 0;
    loop {
        let (du, n) = f.next(&mut o);
        if du == Du::Ldu1 || du == Du::Ldu2 {
            for &s in starts.iter() {
                if s != 0 {
                    got.push((s..).filter(|i| i % 36 != 35).take(72).map(|i| o[i]).collect::<Vec<u8>>());
                    let mut v = [0u8; 72];
                    imbe_dibits(AMB[k % 4], &mut v);
                    want.push(v.to_vec());
                }
                k += 1;
            }
        }
        if du == Du::Tdulc || n == 0 {
            break;
        }
    }
    assert_eq!(k, 18);
    assert_eq!(got, want);
}

fn t_word(d: &[u8]) -> u32 {
    d.iter().fold(0u32, |a, &x| (a << 2) | x as u32)
}

// ── modulators ──

struct Seq {
    d: Vec<u8>,
    at: usize,
}

impl crate::p25mod::Syms for Seq {
    fn fill(&mut self, out: &mut [u8; 900], on: &mut bool) -> usize {
        let n = (self.d.len() - self.at).min(100);
        out[..n].copy_from_slice(&self.d[self.at..self.at + n]);
        self.at += n;
        *on = true;
        n
    }
}

fn lcg(n: usize) -> Vec<u8> {
    let mut x = 12345u32;
    (0..n)
        .map(|_| {
            x = x.wrapping_mul(1103515245).wrapping_add(12345);
            ((x >> 16) & 3) as u8
        })
        .collect()
}

#[test]
fn trig() {
    use crate::p25mod::cos_sin;
    for i in -40..40 {
        let x = i as f64 * 0.37;
        let (c, s) = cos_sin(x);
        assert!((c - x.cos()).abs() < 1e-13 && (s - x.sin()).abs() < 1e-13, "{x}");
    }
}

#[test]
fn c4fm_symbol_centers() {
    use crate::p25mod::*;
    // 48 kS/s: 10 samples a symbol; the deviation at each symbol's center is its level * 600 Hz (Nyquist)
    let d = lcg(400);
    let mut src = Seq { d: d.clone(), at: 0 };
    let mut m = Mod::new(Kind::C4fm, 48000.0);
    let mut out = vec![0f32; 2];
    let mut worst = 0f32;
    let mut iq = Vec::new();
    let mut devs = Vec::new();
    for _ in 0..3000 {
        m.render(&mut src, &mut out, 1);
        iq.push((out[0], out[1]));
        // the center symbol is the one shifted in SPAN symbols ago; mu 0 at its center
        devs.push(m.dev);
    }
    // the shaping filter undoes a receiver's integrate-and-dump: the deviation averaged over a symbol period about
    // its center (time t = k / 10 symbols has symbol t - 1 - SPAN there) is its level * 600 Hz
    for k in (200..2900).step_by(10) {
        let avg = (devs[k - 4..k + 5].iter().sum::<f32>() + 0.5 * (devs[k - 5] + devs[k + 5])) / 10.0;
        let sym = k / 10 - 1 - SPAN;
        let want = [600.0f32, 1800.0, -600.0, -1800.0][d[sym] as usize];
        worst = worst.max((avg - want).abs());
    }
    assert!(worst < 30.0, "worst {worst} Hz");
    // constant envelope while on
    assert!(iq[200..2900].iter().all(|&(i, q)| ((i * i + q * q).sqrt() - 1.0).abs() < 1e-3));
}

#[test]
fn hdqpsk_phase_steps() {
    use crate::p25mod::*;
    let d = lcg(600);
    let mut src = Seq { d: d.clone(), at: 0 };
    let mut m = Mod::new(Kind::Hdqpsk, 48000.0);
    let mut out = vec![0f32; 2 * 4800];
    let n = m.render(&mut src, &mut out, 4800);
    assert_eq!(n, 4800);
    // 8 samples a symbol; sample 8k sits on a symbol center (sample 0 is the first shift's)
    let mut bad = 0;
    for k in 30..580 {
        let a = (out[16 * k] as f64, out[16 * k + 1] as f64);
        let b = (out[16 * (k + 1)] as f64, out[16 * (k + 1) + 1] as f64);
        let dphi = (b.1 * a.0 - b.0 * a.1).atan2(b.0 * a.0 + b.1 * a.1);
        // from time k to k + 1 symbol k - SPAN comes to the center
        let sym = k - SPAN;
        let want = [3.0, 1.0, -1.0, -3.0][[1, 0, 2, 3].iter().position(|&x| x == d[sym]).unwrap()] as f64;
        let want = want * core::f64::consts::FRAC_PI_4;
        if (dphi - want).abs() > 0.2 {
            bad += 1;
        }
    }
    assert!(bad == 0, "{bad} steps off");
    assert!(m.peak.sqrt() <= 1.0, "peak {}", m.peak.sqrt());
    assert!(m.peak.sqrt() > 0.75, "peak {}", m.peak.sqrt());
}


/// A call's own frames go out in order on its LCH, looped; a later call with none falls back to the job's voice.
#[test]
fn tdma_call_own_frames() {
    static AMB: [[u16; 4]; 3] = [[0x123, 0x456, 0x78, 0x1abc], [0xfed, 0xcba, 0x321, 0x2f0f], [1, 2, 3, 4]];
    let mut tx = Tdma::new(cfg(false));
    tx.amb = &AMB;
    assert!(tx.add_call_amb(0, 1, 2, 0, 3, 0, 3));
    assert!(tx.add_call(0, 1, 2, 120, 2));
    let mut b = [0u8; BURST];
    let (mut got, mut later) = (Vec::new(), Vec::new());
    for t in 0..12 * 30 {
        tx.next(&mut b);
        let s = t % 12;
        if LCH_OF[s] != 0 || is_sacch(s) {
            continue;
        }
        let bases: &[usize] = match duid_of(&b) {
            DUID_4V => &[11, 48, 96, 133],
            DUID_2V => &[11, 48],
            _ => &[],
        };
        for &p in bases {
            let f: [u8; 36] = b[p..p + 36].try_into().unwrap();
            if t < 120 { got.push(f) } else { later.push(f) }
        }
    }
    let want: Vec<[u8; 36]> = (0..got.len())
        .map(|k| {
            let mut d = [0u8; 36];
            halfrate_dibits(AMB[k % 3], &mut d);
            d
        })
        .collect();
    assert!(got.len() >= 10, "{} frames", got.len());
    assert_eq!(got, want);
    let mut sil = [0u8; 36];
    halfrate_dibits(halfrate_silence(), &mut sil);
    assert!(!later.is_empty() && later.iter().all(|f| *f == sil));
}

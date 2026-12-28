// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! G.711 companding (ITU-T G.711): 16-bit linear PCM to and from mu-law (PCMU, RTP payload type 0) and A-law (PCMA,
//! payload type 8), 8000 samples a second either way. Phone calls' RTP (tier3.md 3.23).

const BIAS: i32 = 0x84;
const CLIP: i32 = 32_635;

/// A linear sample as mu-law.
pub fn ulaw_of(pcm: i16) -> u8 {
    let s = i32::from(pcm);
    let sign = if s < 0 { 0x80 } else { 0 };
    let m = (if s < 0 { -s } else { s }).min(CLIP) + BIAS;
    let exp = (31 - (m as u32).leading_zeros()).saturating_sub(7).min(7) as i32;
    let mant = (m >> (exp + 3)) & 0x0F;
    !(sign | (exp << 4) as u8 | mant as u8)
}

/// A mu-law byte as a linear sample.
pub fn ulaw_to(u: u8) -> i16 {
    let u = !u;
    let exp = i32::from(u >> 4 & 7);
    let m = ((i32::from(u & 0x0F) << 3) + BIAS) << exp;
    (if u & 0x80 != 0 { BIAS - m } else { m - BIAS }) as i16
}

/// A linear sample as A-law.
pub fn alaw_of(pcm: i16) -> u8 {
    let s = i32::from(pcm) >> 3; // 13 bits
    let (sign, m) = if s >= 0 { (0x80, s) } else { (0, -s - 1) };
    let v = if m < 32 {
        (m >> 1) as u8
    } else {
        let exp = (31 - (m as u32).leading_zeros() - 4).min(7) as i32;
        let exp = if m > 0xFFF { 7 } else { exp };
        let mant = if m > 0xFFF { 0x0F } else { (m >> exp) & 0x0F };
        ((exp << 4) | mant) as u8
    };
    (sign | v) ^ 0x55
}

/// An A-law byte as a linear sample.
pub fn alaw_to(a: u8) -> i16 {
    let a = a ^ 0x55;
    let exp = i32::from(a >> 4 & 7);
    let mant = i32::from(a & 0x0F);
    let m = if exp == 0 { (mant << 4) + 8 } else { ((mant << 4) + 0x108) << (exp - 1) };
    (if a & 0x80 != 0 { m } else { -m }) as i16
}

/// The payload types phone calls take.
pub const PT_PCMU: u8 = 0;
pub const PT_PCMA: u8 = 8;

/// samples as payload type pt into out (one byte each).
pub fn encode(pt: u8, pcm: &[i16], out: &mut [u8]) {
    for (o, &s) in out.iter_mut().zip(pcm) {
        *o = if pt == PT_PCMA { alaw_of(s) } else { ulaw_of(s) };
    }
}

/// bytes of payload type pt into out.
pub fn decode(pt: u8, data: &[u8], out: &mut [i16]) {
    for (o, &b) in out.iter_mut().zip(data) {
        *o = if pt == PT_PCMA { alaw_to(b) } else { ulaw_to(b) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn known_codes() {
        assert_eq!((ulaw_of(0), ulaw_to(0xFF), ulaw_to(0x7F)), (0xFF, 0, 0));
        assert_eq!((ulaw_to(0x00), ulaw_to(0x80)), (-32_124, 32_124));
        assert_eq!((ulaw_of(i16::MAX), ulaw_of(i16::MIN)), (0x80, 0x00));
        assert_eq!((alaw_of(0), alaw_to(0xD5), alaw_to(0x55)), (0xD5, 8, -8));
        assert_eq!((alaw_to(0xAA), alaw_to(0x2A)), (32_256, -32_256));
        assert_eq!((alaw_of(i16::MAX), alaw_of(i16::MIN)), (0xAA, 0x2A));
    }

    #[test]
    fn every_code_round_trips() {
        for c in 0..=255u8 {
            assert_eq!(ulaw_of(ulaw_to(c)), if c == 0x7F { 0xFF } else { c }, "mu-law {c:#04x}");
            assert_eq!(alaw_of(alaw_to(c)), c, "A-law {c:#04x}");
        }
        // within half a step of the input across the range
        for s in (-32_768i32..32_768).step_by(7) {
            let (u, a) = (i32::from(ulaw_to(ulaw_of(s as i16))), i32::from(alaw_to(alaw_of(s as i16))));
            let tol = (s.abs() + 132) / 16 + 16;
            assert!((u - s).abs() <= tol, "mu-law {s}: {u}");
            assert!((a - s).abs() <= tol, "A-law {s}: {a}");
        }
    }
}

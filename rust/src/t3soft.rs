// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A request a modem misheard, repaired (docs/spec/fw/tier3-hat.md 3.8; C header rdof/t3hat.h).
//!
//! A radio off the modem's frequency has the first symbols of a lone burst read one level too high, or too low, until
//! the modem's receiver settles. The block code corrects bits as if each were as likely wrong as any other, and gives
//! up. This decodes the same BPTC(196,96) again with each bit weighed by its place in the burst and by the level it
//! was read as: first as if levels were read too high, then too low. Rows and columns take turns (max-log, each
//! code's 16 states), and the CRC decides. How likely each error is was measured on one hotspot board and two radios.
//!
//! Only C_RAND, C_ACKU and BS_Dwn_Act come out: a radio's request, its answer and its wake of a sleeping TSCC, all a
//! site on a modem alone waits for in a CSBK. A block that isn't one of them was not repaired, whatever its CRC says.
//!
//! No I/O, no allocation, no C, integers only.

use crate::t3pdu::{OP_ACKU, OP_RAND};
use crate::t3site::OP_BS_DWN_ACT;

const BITS: usize = 196;
const DIBITS: usize = 132;
const EARLY: usize = 110; // the bits of the burst that settling reaches
const ROUNDS: usize = 8;
const NONE: i32 = -(1 << 28); // no such word: far below any sum, far from overflow
/// The parity a word's bit j adds (361-1 B.3.2, B.3.3): Hamming (15,11), and (13,9).
const H15: [usize; 15] = [9, 13, 15, 14, 7, 10, 5, 11, 12, 6, 3, 8, 4, 2, 1];
const H13: [usize; 13] = [15, 14, 7, 10, 5, 11, 12, 6, 3, 8, 4, 2, 1];

const fn ln(x: f64) -> f64 {
    let (mut m, mut e) = (x, 0i32);
    while m < 0.75 {
        m *= 2.0;
        e -= 1;
    }
    while m > 1.5 {
        m /= 2.0;
        e += 1;
    }
    let t = (m - 1.0) / (m + 1.0);
    let (mut p, mut s, mut n) = (t, 0.0, 1);
    while n < 40 {
        s += p / n as f64;
        p *= t * t;
        n += 2;
    }
    2.0 * s + e as f64 * core::f64::consts::LN_2
}

/// Half the log likelihood ratio, in 1/256, of each dibit's sign and size bit when it was read as level 0..3 (-3, -1,
/// +1, +3) and levels are more often read too high: at the burst's start 36% of them, and 5% too low; later 1% each.
/// Measured on one board. Turned over for a radio off to the other side.
const WEIGHT: [[[i16; 2]; 4]; DIBITS] = {
    let mut w = [[[0i16; 2]; 4]; DIBITS];
    let mut d = 0;
    while d < DIBITS {
        let p = 2 * d;
        let f = if p < EARLY { 1.0 - 0.7 * p as f64 / EARLY as f64 } else { 0.0 };
        let (high, low) = (0.35 * f + 0.01, 0.04 * f + 0.01);
        let mut y = 0;
        while y < 4 {
            let mut q = [0.001f64; 4]; // more than one level off
            q[y] = 1.0 - high - low;
            if y > 0 {
                q[y - 1] = high;
            }
            if y < 3 {
                q[y + 1] = low;
            }
            w[d][y][0] = (128.0 * ln((q[2] + q[3]) / (q[0] + q[1]))) as i16;
            w[d][y][1] = (128.0 * ln((q[1] + q[2]) / (q[0] + q[3]))) as i16;
            y += 1;
        }
        d += 1;
    }
    w
};

/// What a word's other bits say of each: the best word with it 0 against the best with it 1. D data bits, then the 4
/// parity bits, which the state after the data bits gives.
fn word<const N: usize, const D: usize>(h: &[usize; N], x: &[i32; N]) -> [i32; N] {
    let mut back = [[0i32; 16]; 16]; // back[j][s]: the best rest of a word, from state s before bit j
    for (s, b) in back[D].iter_mut().enumerate() {
        *b = (D..N).map(|j| if s & h[j] != 0 { -x[j] } else { x[j] }).sum();
    }
    for j in (1..D).rev() {
        for s in 0..16 {
            back[j][s] = (back[j + 1][s] + x[j]).max(back[j + 1][s ^ h[j]] - x[j]);
        }
    }
    let mut front = [NONE; 16];
    front[0] = 0;
    let mut out = [0; N];
    for j in 0..D {
        let (mut zero, mut one, mut next) = (NONE, NONE, [0; 16]);
        for s in 0..16 {
            let (f, t) = (front[s], s ^ h[j]);
            zero = zero.max(f + back[j + 1][s]);
            one = one.max(f + back[j + 1][t]);
            next[s] = (f + x[j]).max(front[t] - x[j]);
        }
        out[j] = (zero - one) / 2;
        front = next;
    }
    for j in D..N {
        let mut best = [NONE; 2];
        for s in 0..16 {
            let b = &mut best[usize::from(s & h[j] != 0)];
            *b = (*b).max(front[s] + back[D][s]);
        }
        out[j] = (best[0] - best[1]) / 2 - x[j];
    }
    out
}

fn parity(h: &[usize], bit: impl Fn(usize) -> bool) -> usize {
    (0..h.len()).filter(|&j| bit(j)).fold(0, |s, j| s ^ h[j])
}

fn crc16(b: &[u8]) -> u16 {
    !b.iter().fold(0u16, |c, &x| {
        (0..8).fold(c ^ u16::from(x) << 8, |c, _| if c & 0x8000 != 0 { c << 1 ^ 0x1021 } else { c << 1 })
    })
}

/// The block's 12 octets once every row and column is a codeword, whatever its CRC. low: levels read too low.
fn block(burst: &[u8; 33], low: bool) -> Option<[u8; 12]> {
    let mut heard = [0i32; 2 * DIBITS];
    for d in 0..DIBITS {
        // sign, size: 01 +3, 00 +1, 10 -1, 11 -3
        let y = [2usize, 3, 1, 0][usize::from(burst[d / 4] >> (6 - 2 * (d % 4)) & 3)];
        let [sign, size] = WEIGHT[d][if low { 3 - y } else { y }];
        heard[2 * d] = i32::from(if low { -sign } else { sign });
        heard[2 * d + 1] = i32::from(size);
    }
    let mut x = [0i32; BITS];
    for (k, x) in x.iter_mut().enumerate() {
        let i = k * 181 % BITS;
        *x = heard[if i < 98 { i } else { i + 68 }];
    }
    let less = |e: i32| e * 179 >> 8; // 0.7: the two codes repeat each other's evidence
    let (mut row, mut col) = ([0i32; BITS], [0i32; BITS]);
    for _ in 0..ROUNDS {
        for c in 0..15 {
            let at = |j: usize| 1 + j * 15 + c;
            let e = word::<13, 9>(&H13, &core::array::from_fn(|j| x[at(j)] + less(row[at(j)])));
            (0..13).for_each(|j| col[at(j)] = e[j]);
        }
        for r in 0..13 {
            let at = |j: usize| 1 + r * 15 + j;
            let e = word::<15, 11>(&H15, &core::array::from_fn(|j| x[at(j)] + less(col[at(j)])));
            (0..15).for_each(|j| row[at(j)] = e[j]);
        }
        let one = |i: usize| x[i] + less(row[i]) + less(col[i]) < 0;
        if (0..9).all(|r| parity(&H15, |j| one(1 + r * 15 + j)) == 0)
            && (0..15).all(|c| parity(&H13, |j| one(1 + j * 15 + c)) == 0)
        {
            let mut b = [0u8; 12];
            for k in 0..96 {
                let i = if k < 8 { 4 + k } else { 16 + (k - 8) / 11 * 15 + (k - 8) % 11 };
                b[k / 8] |= u8::from(one(i)) << (7 - k % 8);
            }
            return Some(b);
        }
    }
    None
}

/// The request or answer in a CSBK burst that the usual decoder gave up on, or None. The caller has checked the sync,
/// the data type and the color code.
pub fn repair(burst: &[u8; 33]) -> Option<[u8; 10]> {
    [false, true].iter().find_map(|&low| {
        let b = block(burst, low)?;
        let good = crc16(&b[..10]) ^ 0xA5A5 == u16::from_be_bytes([b[10], b[11]]);
        // LB 1, PF 0, FID 0
        let known = [OP_RAND, OP_ACKU, OP_BS_DWN_ACT].iter().any(|&op| b[0] == 0x80 | op) && b[1] == 0;
        (good && known).then(|| core::array::from_fn(|i| b[i]))
    })
}

#[no_mangle]
pub extern "C" fn rdof_t3hat_repair(burst: &[u8; 33], pdu: &mut [u8; 10]) -> bool {
    repair(burst).map(|p| *pdu = p).is_some()
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The best word with bit j 0, less the best with it 1, over every codeword.
    fn all<const N: usize>(h: &[usize; N], x: &[i32; N], j: usize) -> i32 {
        let mut best = [i32::MIN; 2];
        for w in 0..1usize << N {
            let one = |i: usize| w >> i & 1 != 0;
            if parity(h, one) == 0 {
                let b = &mut best[usize::from(one(j))];
                *b = (*b).max((0..N).map(|i| if one(i) { -x[i] } else { x[i] }).sum());
            }
        }
        (best[0] - best[1]) / 2 - x[j]
    }

    #[test]
    fn a_word_as_the_best_of_every_codeword() {
        let mut r = 1u32;
        let mut x = || {
            r = r.wrapping_mul(1664525).wrapping_add(1013904223);
            (r >> 8) as i32 % 900 - 450
        };
        for _ in 0..20 {
            let (a, b): ([i32; 15], [i32; 13]) = (core::array::from_fn(|_| x()), core::array::from_fn(|_| x()));
            let (wa, wb) = (word::<15, 11>(&H15, &a), word::<13, 9>(&H13, &b));
            assert!((0..15).all(|j| wa[j] == all(&H15, &a, j)));
            assert!((0..13).all(|j| wb[j] == all(&H13, &b, j)));
        }
    }

    #[test]
    fn noise_is_no_request() {
        let mut r = 88172645463325252u64;
        for _ in 0..3000 {
            let b = core::array::from_fn(|_| {
                r ^= r << 13;
                r ^= r >> 7;
                r ^= r << 17;
                (r >> 20) as u8
            });
            assert!(repair(&b).is_none());
        }
    }
}

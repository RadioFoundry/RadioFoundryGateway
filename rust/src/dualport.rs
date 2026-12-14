// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! Two receive ports on the FPGA channelizer's design (rdof/sdr/dualport.h): the block stopped, both ports' plain
//! samples in its place, its work done by the float channelizer on port 1. Each channel's offset and correction from
//! the block's NCO step, the channelizer's outputs as the block's frames, and the samples read held for the loop's
//! turns, both ports in step. Rust only: no C twin.

use core::ffi::{c_int, c_long, c_longlong};

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct RdofCf {
    pub re: f32,
    pub im: f32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct RdofIq16 {
    pub i: i16,
    pub q: i16,
}

#[repr(C)]
pub struct RdofDualportFifo {
    pub p1: *mut RdofCf,
    pub p2: *mut RdofCf,
    pub cap: c_long,
    pub r: c_long,
    pub n: c_long,
    pub dropped: c_longlong,
}

/// An output step of the block's as a float: a 12-bit ADC read at 1/2048 a step, 3 fraction bits
/// (RDOF_CHZFX_OUT_SCALE's inverse).
const OUT_STEPS: f32 = 2048.0 * 8.0;

/// The offset in Hz that NCO step inc stands for at rate: a turn is 2^32, signed.
pub fn inc_hz(rate: f64, inc: u32) -> f64 {
    inc as i32 as f64 * rate / 4294967296.0
}

/// Channel c's offset for the channelizer (base[c]: where its bins are) and its correction (corr[c]: the NCO's share
/// on top), so that it mixes as the block does with step inc[c]. A channel whose step went more than limit_hz from
/// its base (or a base not set: NaN) moves its bins there. Returns the channels that moved, a bit each.
pub fn steer(rate: f64, inc: &[u32], base: &mut [f64], corr: &mut [f64], limit_hz: f64) -> u32 {
    let mut moved = 0u32;
    for c in 0..inc.len() {
        let t = inc_hz(rate, inc[c]);
        let d = t - base[c];
        if !(d <= limit_hz && d >= -limit_hz) {
            base[c] = t;
            moved |= 1 << c;
        }
        corr[c] = t - base[c];
    }
    moved
}

fn sat(v: f32) -> (i16, bool) {
    let r = if v >= 0.0 { v + 0.5 } else { v - 0.5 };
    if r >= 32767.0 {
        (32767, r >= 32768.0)
    } else if r <= -32768.0 {
        (-32768, r < -32768.5)
    } else {
        (r as i16, false)
    }
}

/// m outputs of each of the channels (channel c's at y[c * stride..]) as m output instants, the block's units, to out.
/// Returns the samples clipped.
pub fn frames(y: &[RdofCf], stride: usize, channels: usize, m: usize, out: &mut [RdofIq16]) -> c_long {
    let mut clipped = 0;
    for k in 0..m {
        for c in 0..channels {
            let s = y[c * stride + k];
            let (i, ci) = sat(s.re * OUT_STEPS);
            let (q, cq) = sat(s.im * OUT_STEPS);
            clipped += ci as c_long + cq as c_long;
            out[k * channels + c] = RdofIq16 { i, q };
        }
    }
    clipped
}

impl RdofDualportFifo {
    fn ports(&mut self) -> (&mut [RdofCf], &mut [RdofCf]) {
        let cap = self.cap as usize;
        // SAFETY: the caller's two rings of cap samples each (dualport.h)
        unsafe {
            (core::slice::from_raw_parts_mut(self.p1, cap), core::slice::from_raw_parts_mut(self.p2, cap))
        }
    }

    pub fn put(&mut self, x1: &[RdofCf], x2: &[RdofCf]) {
        let cap = self.cap as usize;
        if cap == 0 {
            return;
        }
        let n = x1.len().min(x2.len());
        let skip = n.saturating_sub(cap); /* more than it holds: the newest cap */
        self.dropped += skip as c_longlong;
        let over = (self.n as usize + n - skip).saturating_sub(cap);
        if over > 0 {
            self.r = ((self.r as usize + over) % cap) as c_long;
            self.n -= over as c_long;
            self.dropped += over as c_longlong;
        }
        let mut w = (self.r as usize + self.n as usize) % cap;
        let (p1, p2) = self.ports();
        for i in skip..n {
            p1[w] = x1[i];
            p2[w] = x2[i];
            w = if w + 1 == cap { 0 } else { w + 1 };
        }
        self.n += (n - skip) as c_long;
    }

    pub fn take(&mut self, x1: &mut [RdofCf], x2: &mut [RdofCf]) -> usize {
        let cap = self.cap as usize;
        let n = x1.len().min(x2.len());
        let got = n.min(self.n as usize);
        let mut r = self.r as usize;
        let (p1, p2) = self.ports();
        for i in 0..got {
            x1[i] = p1[r];
            x2[i] = p2[r];
            r = if r + 1 == cap { 0 } else { r + 1 };
        }
        for i in got..n {
            x1[i] = RdofCf::default();
            x2[i] = RdofCf::default();
        }
        if cap > 0 {
            self.r = r as c_long;
        }
        self.n -= got as c_long;
        got
    }
}

/// # Safety
/// inc, base and corr hold channels each.
#[no_mangle]
pub unsafe extern "C" fn rdof_dualport_steer(rate: f64, inc: *const u32, base: *mut f64, corr: *mut f64,
                                             channels: c_int, limit_hz: f64) -> u32 {
    if channels <= 0 || channels > 32 || inc.is_null() || base.is_null() || corr.is_null() {
        return 0;
    }
    let n = channels as usize;
    steer(rate, core::slice::from_raw_parts(inc, n), core::slice::from_raw_parts_mut(base, n),
          core::slice::from_raw_parts_mut(corr, n), limit_hz)
}

/// # Safety
/// y holds (channels - 1) * stride + m outputs; out m * channels.
#[no_mangle]
pub unsafe extern "C" fn rdof_dualport_frames(y: *const RdofCf, stride: c_int, channels: c_int, m: c_int,
                                              out: *mut RdofIq16) -> c_long {
    if y.is_null() || out.is_null() || channels <= 0 || m <= 0 || stride < m {
        return 0;
    }
    let (s, c, m) = (stride as usize, channels as usize, m as usize);
    frames(core::slice::from_raw_parts(y, (c - 1) * s + m), s, c, m, core::slice::from_raw_parts_mut(out, m * c))
}

/// # Safety
/// f a ring as dualport.h says; x1 and x2 hold n each.
#[no_mangle]
pub unsafe extern "C" fn rdof_dualport_put(f: *mut RdofDualportFifo, x1: *const RdofCf, x2: *const RdofCf, n: c_int) {
    if f.is_null() || x1.is_null() || x2.is_null() || n <= 0 {
        return;
    }
    let n = n as usize;
    (*f).put(core::slice::from_raw_parts(x1, n), core::slice::from_raw_parts(x2, n));
}

/// # Safety
/// f a ring as dualport.h says; x1 and x2 hold n each.
#[no_mangle]
pub unsafe extern "C" fn rdof_dualport_take(f: *mut RdofDualportFifo, x1: *mut RdofCf, x2: *mut RdofCf,
                                            n: c_int) -> c_int {
    if f.is_null() || x1.is_null() || x2.is_null() || n <= 0 {
        return 0;
    }
    let n = n as usize;
    (*f).take(core::slice::from_raw_parts_mut(x1, n), core::slice::from_raw_parts_mut(x2, n)) as c_int
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cf(v: f32) -> RdofCf {
        RdofCf { re: v, im: -v }
    }

    #[test]
    fn inc_round_trip() {
        let rate = 768000.0f64;
        for hz in [0.0f64, 12500.0, -12500.0, 300000.0, -383999.0, 1.25] {
            let t = hz / rate;
            let inc = (((t - t.floor()) * 4294967296.0).round() as u64 & 0xFFFF_FFFF) as u32;
            assert!((inc_hz(rate, inc) - hz).abs() < 0.001, "{hz}");
        }
    }

    #[test]
    fn steer_moves_only_far() {
        let rate = 768000.0;
        let inc = |hz: f64| (hz / rate * 4294967296.0).round() as i64 as u32;
        let mut base = [f64::NAN, 10000.0, -50000.0];
        let mut corr = [0.0; 3];
        let m = steer(rate, &[inc(1000.0), inc(10300.0), inc(-90000.0)], &mut base, &mut corr, 2500.0);
        assert_eq!(m, 0b101);
        assert!((base[0] - 1000.0).abs() < 0.01 && corr[0].abs() < 0.01);
        assert_eq!(base[1], 10000.0);
        assert!((corr[1] - 300.0).abs() < 0.01);
        assert!((base[2] + 90000.0).abs() < 0.01 && corr[2].abs() < 0.01);
    }

    #[test]
    fn frames_scale_and_clip() {
        let y = [cf(0.5), cf(1.0 / 16384.0), cf(3.0), cf(-0.25)];
        let mut out = [RdofIq16::default(); 4];
        let clipped = frames(&y, 2, 2, 2, &mut out);
        assert_eq!(out[0], RdofIq16 { i: 8192, q: -8192 });
        assert_eq!(out[1], RdofIq16 { i: 32767, q: -32768 }); /* channel 1's first: 3.0 */
        assert_eq!(out[2], RdofIq16 { i: 1, q: -1 });
        assert_eq!(out[3], RdofIq16 { i: -4096, q: 4096 });
        assert_eq!(clipped, 2);
    }

    #[test]
    fn fifo_in_order_and_drops_oldest() {
        let mut a = [RdofCf::default(); 5];
        let mut b = [RdofCf::default(); 5];
        let mut f = RdofDualportFifo { p1: a.as_mut_ptr(), p2: b.as_mut_ptr(), cap: 5, r: 0, n: 0, dropped: 0 };
        let x: [RdofCf; 4] = core::array::from_fn(|i| cf(i as f32));
        let y: [RdofCf; 4] = core::array::from_fn(|i| cf(10.0 + i as f32));
        f.put(&x, &y);
        let mut o1 = [RdofCf::default(); 3];
        let mut o2 = [RdofCf::default(); 3];
        assert_eq!(f.take(&mut o1, &mut o2), 3);
        assert_eq!((o1[2], o2[0]), (cf(2.0), cf(10.0)));
        f.put(&x, &y); /* 1 + 4 */
        f.put(&x[..2], &y[..2]); /* 2 over */
        assert_eq!((f.n, f.dropped), (5, 2));
        let mut p1 = [RdofCf::default(); 7];
        let mut p2 = [RdofCf::default(); 7];
        assert_eq!(f.take(&mut p1, &mut p2), 5);
        assert_eq!(&p1[..5], &[cf(1.0), cf(2.0), cf(3.0), cf(0.0), cf(1.0)]);
        assert_eq!(p2[4], cf(11.0));
        assert_eq!((p1[5], p2[6]), (RdofCf::default(), RdofCf::default()));
        let big: [RdofCf; 8] = core::array::from_fn(|i| cf(i as f32));
        f.put(&big, &big);
        assert_eq!((f.n, f.dropped), (5, 5));
        assert_eq!(f.take(&mut p1[..1], &mut p2[..1]), 1);
        assert_eq!(p1[0], cf(3.0));
    }
}

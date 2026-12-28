// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The rate to run an SDR at when it only takes a few (rdof/sdr/devrate.h): its rates as the receiver's, a multiple
//! of 48 kS/s, straight or through a rational resampler, the best first. Rust only: no C twin.

use core::ffi::c_int;

const STEP: i64 = 48000;
/// RDOF_DEVRATE_MIN
const MIN_RX: i64 = 96000;
/// The resampler's most phases (rdof_resamp_init's limit)
const MAX_RATIO: i64 = 1000;
/// A rate given to within this is that rate (rdofradio's own tolerance: an AD9361 reports 1295999 for 1296000)
const NEAR: f64 = 2.0;
/// Past any device's rate; keeps a driver's "no limit" from running the loops away
const MAX_DEV: f64 = 1e9;

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct RdofDevrateRange {
    pub min: f64,
    pub max: f64,
    pub step: f64,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct RdofDevrate {
    pub dev: f64,
    pub rx: f64,
}

fn gcd(mut a: i64, mut b: i64) -> i64 {
    while b != 0 {
        (a, b) = (b, a % b);
    }
    a
}

/// The nearest whole number (x >= 0)
fn whole(x: f64) -> i64 {
    (x + 0.5) as i64
}

fn near(a: f64, b: f64) -> bool {
    a - b <= NEAR && b - a <= NEAR
}

fn in_range(r: &RdofDevrateRange, rate: f64) -> bool {
    if rate < r.min - NEAR || rate > r.max + NEAR {
        return false;
    }
    if r.step <= 0.0 || near(rate, r.max) {
        return true;
    }
    let k = whole(if rate > r.min { (rate - r.min) / r.step } else { 0.0 });
    near(r.min + k as f64 * r.step, rate)
}

pub fn takes(ranges: &[RdofDevrateRange], rate: f64) -> bool {
    ranges.iter().any(|r| in_range(r, rate))
}

/// a before b in the list: up to most the widest receiver first, then no resampler, then the slowest device rate; past
/// most the slowest device rate first, then the widest receiver
fn before(a: &RdofDevrate, b: &RdofDevrate, most: f64) -> bool {
    let (oa, ob) = (a.dev > most + NEAR, b.dev > most + NEAR);
    if oa != ob {
        return ob;
    }
    if oa && a.dev != b.dev {
        return a.dev < b.dev;
    }
    if a.rx != b.rx {
        return a.rx > b.rx;
    }
    let (ra, rb) = (a.dev != a.rx, b.dev != b.rx);
    if ra != rb {
        return rb;
    }
    a.dev < b.dev
}

struct List<'a> {
    out: &'a mut [RdofDevrate],
    n: usize,
    most: f64,
}

impl List<'_> {
    fn add(&mut self, c: RdofDevrate) {
        if self.out[..self.n].contains(&c) {
            return;
        }
        let at = self.out[..self.n].iter().position(|o| before(&c, o, self.most)).unwrap_or(self.n);
        if at >= self.out.len() {
            return;
        }
        if self.n < self.out.len() {
            self.n += 1;
        }
        self.out[at..self.n].rotate_right(1);
        self.out[at] = c;
    }

    /// The receive rates one device rate gives
    fn device(&mut self, dev: f64) {
        let d = whole(dev);
        if d < MIN_RX {
            return;
        }
        if d % STEP == 0 {
            /* its own: a narrower receiver out of it would only throw channels away */
            self.add(RdofDevrate { dev: d as f64, rx: d as f64 });
            return;
        }
        let mut rx = d / STEP * STEP;
        while rx >= MIN_RX {
            let g = gcd(d, rx);
            if d / g <= MAX_RATIO {
                self.add(RdofDevrate { dev: d as f64, rx: rx as f64 });
            }
            rx -= STEP;
        }
    }
}

pub fn list(ranges: &[RdofDevrateRange], most: f64, out: &mut [RdofDevrate]) -> usize {
    let mut l = List { out, n: 0, most };
    for r in ranges {
        if !(r.min >= 0.0 && r.max >= r.min && r.min < MAX_DEV) || l.out.is_empty() {
            continue;
        }
        let max = if r.max > MAX_DEV { MAX_DEV } else { r.max };
        l.device(r.min);
        if max <= r.min {
            continue;
        }
        l.device(max);
        /* the multiples of 48000 in it, up to most: those past it add nothing the ends don't */
        let top = if max < most { max } else { most };
        let mut m = whole(r.min / STEP as f64) * STEP;
        while m as f64 <= top {
            if m >= MIN_RX && in_range(r, m as f64) {
                l.device(m as f64);
            }
            m += STEP;
        }
    }
    l.n
}

/// The Kaiser window of the resampler (beta 7.857, 80 dB): its transition is this over the taps a phase, in input
/// rates: (80 - 7.95) / 14.36
const KAISER: f64 = 5.0174;
/// Half a channel: what a channel at the window's edge takes past it
const HALF_CHANNEL: f64 = 6250.0;

/// The transition from the channel's far edge (0.4 rx + half a channel) to where what aliases onto it starts
/// (rx less that): 0.2 rx - 2 halves. The transmit side's input is rx, not dev: the same taps give it more.
pub fn taps(dev: f64, rx: f64) -> i32 {
    let room = 0.2 * rx - 2.0 * HALF_CHANNEL;
    if !(room > 0.0) || !(dev > 0.0) {
        return 128;
    }
    let k = KAISER * dev / room;
    if k >= 128.0 {
        return 128;
    }
    let k = (k as i32 / 8 + 1) * 8;
    if k < 32 { 32 } else { k }
}

/// # Safety
/// r holds n ranges.
#[no_mangle]
pub unsafe extern "C" fn rdof_devrate_takes(r: *const RdofDevrateRange, n: c_int, rate: f64) -> bool {
    !r.is_null() && n > 0 && takes(core::slice::from_raw_parts(r, n as usize), rate)
}

/// # Safety
/// r holds n ranges, out cap.
#[no_mangle]
pub unsafe extern "C" fn rdof_devrate_list(r: *const RdofDevrateRange, n: c_int, most: f64, out: *mut RdofDevrate,
                                           cap: c_int) -> c_int {
    if r.is_null() || out.is_null() || n <= 0 || cap <= 0 {
        return 0;
    }
    list(core::slice::from_raw_parts(r, n as usize), most, core::slice::from_raw_parts_mut(out, cap as usize)) as c_int
}

#[no_mangle]
pub extern "C" fn rdof_devrate_taps(dev: f64, rx: f64) -> c_int {
    taps(dev, rx)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn one(rate: f64) -> RdofDevrateRange {
        RdofDevrateRange { min: rate, max: rate, step: 0.0 }
    }

    fn get(ranges: &[RdofDevrateRange], most: f64) -> Vec<(f64, f64)> {
        let mut out = [RdofDevrate::default(); 256];
        let n = list(ranges, most, &mut out);
        out[..n].iter().map(|c| (c.dev, c.rx)).collect()
    }

    #[test]
    fn six_rates_of_a_384_mhz_clock() {
        let r: Vec<_> = [25e3, 50e3, 75e3, 150e3, 300e3, 600e3].map(one).to_vec();
        let l = get(&r, 3.2e6);
        assert_eq!(l[0], (600e3, 576e3));
        /* then narrower ones, out of the slowest device rate that gives them */
        assert_eq!(l[1], (600e3, 528e3));
        let at = |rx: f64| *l.iter().find(|c| c.1 == rx).unwrap();
        assert_eq!(at(288e3), (300e3, 288e3));
        assert_eq!(at(144e3), (150e3, 144e3));
        assert_eq!(at(96e3), (150e3, 96e3));
        assert!(l.iter().all(|c| c.1 >= 96e3 && c.1 <= c.0 && c.1 % 48e3 == 0.0));
        assert!(!takes(&r, 2.4e6) && takes(&r, 600e3) && !takes(&r, 576e3));
    }

    #[test]
    fn a_multiple_is_never_resampled() {
        assert_eq!(get(&[one(576e3)], 3.2e6), [(576e3, 576e3)]);
        assert_eq!(get(&[one(2.4e6)], 3.2e6), [(2.4e6, 2.4e6)]);
        /* the device's own 1.92 before 2.0 brought down to it */
        let l = get(&[one(2e6), one(1.92e6)], 3.2e6);
        let at = |c| l.iter().position(|x| *x == c).unwrap();
        assert!(at((1.92e6, 1.92e6)) < at((2e6, 1.92e6)));
    }

    #[test]
    fn too_slow_or_too_odd() {
        assert!(get(&[one(25e3), one(50e3), one(75e3)], 3.2e6).is_empty());
        assert_eq!(get(&[one(96e3)], 3.2e6), [(96e3, 96e3)]);
        assert!(get(&[one(1000003.0)], 3.2e6).is_empty()); /* a prime: no small ratio */
        assert!(get(&[], 3.2e6).is_empty());
        assert!(get(&[one(f64::NAN), one(-5.0)], 3.2e6).is_empty());
    }

    #[test]
    fn past_the_most_the_slowest() {
        let l = get(&[one(10e6), one(6e6)], 3.2e6);
        assert_eq!(l[0], (6e6, 6e6));
        assert_eq!(l[1], (10e6, 9.984e6));
        /* one under it comes first */
        assert_eq!(get(&[one(10e6), one(2.5e6)], 3.2e6)[0], (2.5e6, 2.496e6));
    }

    #[test]
    fn ranges() {
        let l = get(&[RdofDevrateRange { min: 225e3, max: 1.1e6, step: 0.0 }], 3.2e6);
        assert_eq!(l[0], (1.056e6, 1.056e6));
        assert!(l.contains(&(240e3, 240e3)));
        /* a step that skips the multiples: its ends alone */
        let r = [RdofDevrateRange { min: 1e6, max: 2e6, step: 1e6 }];
        assert!(takes(&r, 1e6) && takes(&r, 2e6) && !takes(&r, 1.5e6));
        assert_eq!(get(&r, 3.2e6)[0], (2e6, 1.968e6));
        /* no upper limit given */
        assert_eq!(get(&[RdofDevrateRange { min: 0.0, max: f64::INFINITY, step: 0.0 }], 3.2e6)[0], (3.168e6, 3.168e6));
        assert!(takes(&[RdofDevrateRange { min: 0.0, max: f64::INFINITY, step: 0.0 }], 2.4e6));
        assert!(takes(&[one(1295999.0)], 1296000.0));
    }

    #[test]
    fn a_full_list_keeps_the_best() {
        let mut out = [RdofDevrate::default(); 2];
        assert_eq!(list(&[one(300e3), one(600e3)], 3.2e6, &mut out), 2);
        assert_eq!((out[0].rx, out[1].rx), (576e3, 528e3));
        assert_eq!(list(&[one(600e3), one(300e3)], 3.2e6, &mut out), 2);
        assert_eq!((out[0].rx, out[1].rx), (576e3, 528e3));
    }

    #[test]
    fn taps_by_the_room() {
        assert_eq!(taps(600e3, 576e3), 32);
        assert_eq!(taps(300e3, 288e3), 40);
        assert_eq!(taps(150e3, 144e3), 48);
        assert_eq!(taps(2.5e6, 2.4e6), 32);
        assert_eq!(taps(0.0, 0.0), 128);
    }
}

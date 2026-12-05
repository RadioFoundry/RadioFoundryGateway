// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The bench's measure op (rdof/sdr/meas.h, bench-api.md 14.12): a plan of raw captures, each measured where it was
//! made, only the results out. The platform makes the captures (its receiver held for the whole plan) and hands each
//! one here; this parses the plan, says what to capture next, and writes the records.
//!
//! Levels are dBFS: 0 is a full-scale complex tone. With a calibration point for the frequency, `dbm` beside them:
//! dBFS - gain + C(f). Two features: `meas` (the runner, power, fm, cal) and `meas_full` (acp, spurs, harmonics, sweep,
//! ramp), so a build short of room leaves the second out; `rdof_meas_analyses` says which are in.
// The spectrum's helpers are meas_full's: the basic build leaves them unused (and unlinked).
#![cfg_attr(not(feature = "meas_full"), allow(dead_code, unused_assignments))]

use core::ffi::{c_char, c_int, c_long, c_void, CStr};
use core::mem::size_of;

use crate::ffi::snprintf;
use crate::jsonp::{rdof_jat, rdof_jget, rdof_jnode, rdof_jparse, JDoc, JNode, RDOF_JARR, RDOF_JBOOL, RDOF_JNUM, RDOF_JOBJ, RDOF_JSTR};

extern "C" {
    fn calloc(n: usize, size: usize) -> *mut c_void;
    fn free(p: *mut c_void);
    fn sin(x: f64) -> f64;
    fn cos(x: f64) -> f64;
    fn atan2(y: f64, x: f64) -> f64;
    fn log10(x: f64) -> f64;
}

/// The platform's FFT: n complex points, interleaved, forward and unnormalized, in place. 0 when done.
pub type RdofMeasFft = Option<unsafe extern "C" fn(ctx: *mut c_void, n: c_int, iq: *mut f32) -> c_int>;

/// rdof_meas_cap_t: the capture to make next
#[repr(C)]
pub struct RdofMeasCap {
    pub center_hz: f64,
    pub rate: f64,
    pub gain_db: f64,
    pub rx_port: c_int,
    pub n: c_long,      // samples, the settling ones included
    pub settle: c_long, // the first ones, left out
    pub step: c_int,
    pub pass: c_int,
    pub sub: c_int, // 0 the step's own; a harmonic's or a sweep hop's from 1
    pub channel: c_int, // 1: from the channel at center_hz on rx_port (48 kS/s), not a raw capture
}

/// rdof_meas_got_t: the capture made
#[repr(C)]
pub struct RdofMeasGot {
    pub t0: f64, // UTC of its first sample
    pub fs: f64,
    pub center_hz: f64,
    pub gain_db: f64, // as the chip has it; NAN: not known (the one asked is used)
    pub rx_port: c_int,
    pub full_scale: f64,
}

const A_POWER: u32 = 1;
const A_FM: u32 = 2;
const A_CAL: u32 = 4;
const A_ACP: u32 = 8;
const A_SPURS: u32 = 16;
const A_HARM: u32 = 32;
const A_SWEEP: u32 = 64;
const A_RAMP: u32 = 128;
const NAMES: [(&str, u32); 8] = [
    ("power", A_POWER),
    ("fm", A_FM),
    ("cal", A_CAL),
    ("acp", A_ACP),
    ("spurs", A_SPURS),
    ("harmonics", A_HARM),
    ("sweep", A_SWEEP),
    ("ramp", A_RAMP),
];
#[cfg(feature = "meas_full")]
const BUILT: u32 = 255;
#[cfg(not(feature = "meas_full"))]
const BUILT: u32 = A_POWER | A_FM | A_CAL;

const MAX_STEPS: usize = 256;
const MAX_OFFS: usize = 8;
const MAX_HARM: usize = 8;
const MAX_CAL: usize = 256;
const MAX_SEGS: usize = 512;
const SEGS_OUT: usize = 64;
const MAX_NFFT: usize = 8192;
const REC_CAP: usize = 262144;
const MOST_SAMPLES: f64 = 16_777_216.0; // a capture's (64 MB of samples)
const NODES: usize = 16384;
const CH_RATE: f64 = 48000.0; // a channel step's samples

#[derive(Clone, Copy)]
struct Step {
    freq: f64,
    center: f64, // NAN: 10 % of the rate above freq
    rate: f64,
    gain: f64,
    port: i32,
    chan: bool, // "source": "channel": a channel's 48 kS/s, the receiver left running
    secs: f64,
    settle: f64,
    an: u32,
    // power, and the keyed parts every analysis uses
    bw: f64,
    thr_dbfs: f64, // NAN: halfway between the floor and the peak
    edge_s: f64,
    min_s: f64,
    gap_s: f64,
    rbw: f64,
    avg: usize,
    // acp
    noffs: usize,
    off: [f64; MAX_OFFS],
    obw: [f64; MAX_OFFS],
    // spurs
    spur_dbc: f64,
    spur_excl: f64,
    spur_max: usize,
    // fm
    fm_bw: f64,
    // ramp
    ramp_tol_hz: f64,
    // cal
    cal_ref_dbm: f64,
    cal_store: bool,
    // harmonics
    nh: usize,
    hk: [f64; MAX_HARM],
    h_bw: f64,
    h_gain: f64,
    h_secs: f64,
    h_delta: f64, // NAN: one gain
    h_tol: f64,
    // sweep
    sw_start: f64,
    sw_stop: f64,
    sw_asked: [f64; 2], // start_hz, stop_hz as asked, before the board's tuning range
    sw_grid: f64,       // the first hop's lower edge (its center less 0.4 of the rate)
    sw_n: usize,
    sw_peaks: usize,
    sw_inband: f64,
    sw_dbc: f64,
    sw_in_db: f64,
    sw_guard: f64,
}

#[derive(Clone, Copy)]
struct Cal {
    n: usize,
    f: [f64; MAX_CAL],
    c: [f64; MAX_CAL],
    dirty: bool,
}

impl Cal {
    const fn new() -> Cal {
        Cal { n: 0, f: [0.0; MAX_CAL], c: [0.0; MAX_CAL], dirty: false }
    }
    /// C(f), dB, between the points; NAN outside them (past 1 % of f)
    fn at(&self, hz: f64) -> f64 {
        let n = self.n;
        if n == 0 || hz < self.f[0] * 0.99 || hz > self.f[n - 1] * 1.01 {
            return f64::NAN;
        }
        if hz <= self.f[0] {
            return self.c[0];
        }
        for i in 1..n {
            if hz <= self.f[i] {
                let a = (hz - self.f[i - 1]) / (self.f[i] - self.f[i - 1]);
                return self.c[i - 1] + a * (self.c[i] - self.c[i - 1]);
            }
        }
        self.c[n - 1]
    }
    /// a point, in order; one within 1 kHz is replaced
    fn put(&mut self, hz: f64, c: f64) -> bool {
        for i in 0..self.n {
            if (self.f[i] - hz).abs() < 1000.0 {
                self.c[i] = c;
                return true;
            }
        }
        if self.n == MAX_CAL {
            return false;
        }
        let mut i = self.n;
        while i > 0 && self.f[i - 1] > hz {
            self.f[i] = self.f[i - 1];
            self.c[i] = self.c[i - 1];
            i -= 1;
        }
        self.f[i] = hz;
        self.c[i] = c;
        self.n += 1;
        true
    }
}

/// C(f) per receive port: a point [hz, dB] is port 1's, [hz, dB, 2] port 2's
#[derive(Clone, Copy)]
struct Cals {
    p: [Cal; 2],
}

impl Cals {
    const fn new() -> Cals {
        Cals { p: [Cal::new(), Cal::new()] }
    }
    fn of(&mut self, port: i32) -> &mut Cal {
        &mut self.p[(port == 2) as usize]
    }
    fn at(&self, port: i32, hz: f64) -> f64 {
        self.p[(port == 2) as usize].at(hz)
    }
    /// a point from a JSON [hz, dB] or [hz, dB, port]; false: not one
    unsafe fn put_node(&mut self, r: &Rd, d: &JDoc, p: c_int) -> bool {
        let (f, c) = (r.node(rdof_jat(d, p, 0)), r.node(rdof_jat(d, p, 1)));
        let port = match r.node(rdof_jat(d, p, 2)) {
            None => 1,
            Some(x) if x.type_ == RDOF_JNUM && (x.num == 1.0 || x.num == 2.0) => x.num as i32,
            Some(_) => return false,
        };
        match (f, c) {
            (Some(f), Some(c)) if f.type_ == RDOF_JNUM && c.type_ == RDOF_JNUM => {
                self.of(port).put(f.num, c.num);
                true
            }
            _ => false,
        }
    }
}

static mut BOARD_CAL: Cals = Cals::new();

fn board_cal() -> &'static mut Cals {
    // SAFETY: the platform calls the measure functions from one thread at a time
    unsafe { &mut *core::ptr::addr_of_mut!(BOARD_CAL) }
}

/// calloc'd memory, freed with it
struct Buf<T> {
    p: *mut T,
    n: usize,
}

impl<T> Buf<T> {
    fn new(n: usize) -> Option<Buf<T>> {
        // SAFETY: calloc's zeros are a valid T for the plain types used here (numbers, null pointers)
        let p = unsafe { calloc(n.max(1), size_of::<T>()) } as *mut T;
        if p.is_null() {
            None
        } else {
            Some(Buf { p, n })
        }
    }
    fn s(&self) -> &[T] {
        unsafe { core::slice::from_raw_parts(self.p, self.n) }
    }
    fn m(&mut self) -> &mut [T] {
        unsafe { core::slice::from_raw_parts_mut(self.p, self.n) }
    }
}

impl<T> Drop for Buf<T> {
    fn drop(&mut self) {
        unsafe { free(self.p.cast()) }
    }
}

/// JSON text into a buffer; what doesn't fit is cut (over says so)
struct Out<'a> {
    b: &'a mut [u8],
    n: usize,
    over: bool,
}

impl<'a> Out<'a> {
    fn new(b: &'a mut [u8]) -> Out<'a> {
        Out { b, n: 0, over: false }
    }
    fn s(&mut self, t: &str) {
        for &c in t.as_bytes() {
            if self.n + 1 < self.b.len() {
                self.b[self.n] = c;
                self.n += 1;
            } else {
                self.over = true;
            }
        }
    }
    fn f(&mut self, v: f64, prec: i32) {
        if !v.is_finite() {
            self.s("null");
            return;
        }
        let mut t = [0u8; 48];
        let k = unsafe { snprintf(t.as_mut_ptr().cast(), t.len(), c"%.*f".as_ptr(), prec as c_int, v) };
        let k = (k.max(0) as usize).min(t.len() - 1);
        self.s(unsafe { core::str::from_utf8_unchecked(&t[..k]) });
    }
    fn i(&mut self, v: i64) {
        self.f(v as f64, 0);
    }
    fn kf(&mut self, key: &str, v: f64, prec: i32) {
        self.s(",\"");
        self.s(key);
        self.s("\":");
        self.f(v, prec);
    }
    fn b(&mut self, v: bool) {
        self.s(if v { "true" } else { "false" });
    }
}

fn db(p: f64) -> f64 {
    if p > 0.0 {
        10.0 * unsafe { log10(p) }
    } else {
        f64::NAN
    }
}

fn lin(d: f64) -> f64 {
    let mut p = 1.0;
    let mut x = d / 10.0;
    // 10^x without pow: whole decades, then the rest by its series (x in [0, 1))
    while x >= 1.0 {
        p *= 10.0;
        x -= 1.0;
    }
    while x < 0.0 {
        p /= 10.0;
        x += 1.0;
    }
    let y = x * core::f64::consts::LN_10;
    let (mut t, mut s) = (1.0, 1.0);
    for k in 1..24 {
        t *= y / k as f64;
        s += t;
    }
    p * s
}

/// dBFS to dBm with C(f); NAN without a point there
fn dbm(dbfs: f64, gain: f64, c: f64) -> f64 {
    dbfs - gain + c
}

fn median(v: &mut [f64]) -> f64 {
    let n = v.len();
    if n == 0 {
        return f64::NAN;
    }
    for i in 1..n {
        let x = v[i];
        let mut j = i;
        while j > 0 && v[j - 1] > x {
            v[j] = v[j - 1];
            j -= 1;
        }
        v[j] = x;
    }
    if n % 2 == 1 {
        v[n / 2]
    } else {
        0.5 * (v[n / 2 - 1] + v[n / 2])
    }
}

/// The q-quantile of values in dB, by a 0.1 dB histogram from -200 to +20
fn quantile_db(v: &[f32], q: f64) -> f64 {
    const LO: f64 = -200.0;
    const N: usize = 2200;
    let mut h = [0u32; N];
    let mut total = 0u32;
    for &x in v {
        let d = db(x as f64); // none (true silence): the lowest
        let k = if d.is_finite() { ((d - LO) * 10.0) as i64 } else { 0 };
        h[k.clamp(0, N as i64 - 1) as usize] += 1;
        total += 1;
    }
    if total == 0 {
        return f64::NAN;
    }
    let want = (q * total as f64) as u32;
    let mut acc = 0u32;
    for (k, &c) in h.iter().enumerate() {
        acc += c;
        if acc > want {
            return LO + (k as f64 + 0.5) / 10.0;
        }
    }
    LO + N as f64 / 10.0
}

/// The plan's numbers: a key from the first of objs that has it
struct Rd<'a> {
    d: &'a JDoc,
}

impl Rd<'_> {
    unsafe fn node(&self, i: c_int) -> Option<&JNode> {
        let n = rdof_jnode(self.d, i);
        if n.is_null() {
            None
        } else {
            Some(&*n)
        }
    }
    unsafe fn get(&self, objs: &[c_int], k: &CStr) -> Option<&JNode> {
        for &o in objs {
            if o < 0 {
                continue;
            }
            if let Some(n) = self.node(rdof_jget(self.d, o, k.as_ptr())) {
                return Some(n);
            }
        }
        None
    }
    unsafe fn num(&self, objs: &[c_int], k: &CStr, dflt: f64) -> f64 {
        match self.get(objs, k) {
            Some(n) if n.type_ == RDOF_JNUM => n.num,
            _ => dflt,
        }
    }
    unsafe fn flag(&self, objs: &[c_int], k: &CStr) -> bool {
        matches!(self.get(objs, k), Some(n) if n.type_ == RDOF_JBOOL && n.b)
    }
    unsafe fn str_is(&self, i: c_int, s: &str) -> bool {
        match self.node(i) {
            Some(n) if n.type_ == RDOF_JSTR && !n.str_.is_null() => CStr::from_ptr(n.str_).to_bytes() == s.as_bytes(),
            _ => false,
        }
    }
}

pub struct Meas {
    steps: Buf<Step>,
    n: usize,
    repeat: u32,
    keep_iq: bool,
    cal: Cals,
    fft: RdofMeasFft,
    fft_ctx: *mut c_void,
    // where it is
    i: usize,
    pass: u32,
    sub: usize,
    done: bool,
    sc: u64,
    rec: Buf<u8>,
    rn: usize,
    // a step's own capture, for its harmonics
    f_in_db: f64, // the fundamental's power less the gain, plus C
    f_c: f64,
    h_first: f64,
    // a sweep's
    sw_in: f64,
    sw_out: f64,
    sw_excess: f64,
    sw_t0: f64,
    sw_t1: f64,
    sw_cal: bool,
    tune_lim: [f64; 2], // the board's LO range (NAN: not known)
    cand: Buf<[f64; 5]>, // hz, input-referred power (lin), dbfs, gain, image
    ncand: usize,
    // scratch
    fb: Buf<f32>,
    win: Buf<f32>,
    win_n: usize,
    win_s2: f64,
    psd: Buf<f64>,
}

/// A sweep's hops: with a fundamental, the grid moved so it sits 0.2 of the rate above a hop's center (clear of the
/// DC guard, inside the hop, wherever the plan starts); the first hop's center at lo_min or above. What the grid
/// leaves out below goes from the span.
fn sweep_grid(s: &mut Step, lo_min: f64) {
    let (hop, half) = (0.8 * s.rate, 0.4 * s.rate);
    s.sw_grid = s.sw_start;
    if s.freq > 0.0 {
        let g = s.freq - 0.2 * s.rate - half;
        s.sw_grid = g - hop * unsafe { crate::ffi::ceil((g - s.sw_start) / hop) };
    }
    if lo_min.is_finite() {
        while s.sw_grid + half < lo_min {
            s.sw_grid += hop;
        }
    }
    if s.sw_start < s.sw_grid {
        s.sw_start = s.sw_grid;
    }
}

fn nhops(s: &Step) -> usize {
    let use_hz = 0.8 * s.rate;
    let k = (s.sw_stop - s.sw_grid) / use_hz;
    let mut n = k as usize;
    if (n as f64) < k {
        n += 1;
    }
    n.max(1)
}

fn subs(s: &Step) -> usize {
    if s.an & A_SWEEP != 0 {
        nhops(s)
    } else if s.an & A_HARM != 0 {
        1 + s.nh * if s.h_delta.is_finite() { 2 } else { 1 }
    } else {
        1
    }
}

unsafe fn fail_msg(err: *mut c_char, cap: usize, msg: &str, x: f64) -> *mut Meas {
    if !err.is_null() && cap > 0 {
        let b = core::slice::from_raw_parts_mut(err.cast::<u8>(), cap);
        let mut o = Out::new(b);
        o.s(msg);
        if x.is_finite() {
            o.f(x, 0);
        }
        let n = o.n;
        b[n] = 0;
    }
    core::ptr::null_mut()
}

/// The plan's step i (step, the plan's defaults, then the analysis object a, then its own defaults)
unsafe fn parse_step(r: &Rd, so: c_int, def: c_int, st: &mut Step, err: *mut c_char, cap: usize) -> bool {
    let o = [so, def];
    st.freq = r.num(&o, c"freq_hz", f64::NAN);
    st.rate = r.num(&o, c"rate", 960000.0);
    st.center = r.num(&o, c"center_hz", f64::NAN);
    st.gain = r.num(&o, c"gain_db", f64::NAN);
    st.port = r.num(&o, c"rx_port", 1.0) as i32;
    st.secs = r.num(&o, c"seconds", 1.0);
    st.settle = r.num(&o, c"settle_s", 0.03);
    let src = rdof_jget(r.d, so, c"source".as_ptr());
    let src = if src < 0 { rdof_jget(r.d, def, c"source".as_ptr()) } else { src };
    st.chan = src >= 0 && r.str_is(src, "channel");
    if src >= 0 && !st.chan && !r.str_is(src, "raw") {
        fail_msg(err, cap, "source: \"raw\" or \"channel\"", f64::NAN);
        return false;
    }
    if st.chan {
        // the channel's own rate and center, at its port's gain
        if rdof_jget(r.d, so, c"rate".as_ptr()) >= 0 || rdof_jget(r.d, so, c"center_hz".as_ptr()) >= 0
            || st.gain.is_finite()
        {
            fail_msg(err, cap, "a channel step takes no rate, center_hz or gain_db: the channel's own", f64::NAN);
            return false;
        }
        st.rate = CH_RATE;
        st.center = f64::NAN;
    }
    if !st.chan && !(st.rate >= 520834.0 && st.rate <= 61.44e6) {
        fail_msg(err, cap, "rate: 520834 to 61440000 S/s", f64::NAN);
        return false;
    }
    if st.port != 1 && st.port != 2 {
        fail_msg(err, cap, "rx_port: 1 or 2", f64::NAN);
        return false;
    }
    if st.port == 2 && !st.chan && !st.gain.is_finite() {
        fail_msg(err, cap, "rx_port 2 needs a gain_db", f64::NAN);
        return false;
    }
    if !(st.settle >= 0.0 && st.settle < 1.0) {
        fail_msg(err, cap, "settle_s: 0 to 1", f64::NAN);
        return false;
    }
    let an = rdof_jget(r.d, so, c"analyses".as_ptr());
    let an = if an < 0 { rdof_jget(r.d, def, c"analyses".as_ptr()) } else { an };
    let list = r.node(an);
    let count = match list {
        Some(n) if n.type_ == RDOF_JARR => n.count,
        None => 0,
        _ => {
            fail_msg(err, cap, "analyses: a list", f64::NAN);
            return false;
        }
    };
    // each analysis: "name", or {"type": "name", its fields}; the fields may also be in the step or the defaults
    let mut objs: [c_int; 8] = [-1; 8];
    st.an = 0;
    for k in 0..count {
        let a = rdof_jat(r.d, an, k);
        let (name_at, obj) = match r.node(a) {
            Some(n) if n.type_ == RDOF_JOBJ => (rdof_jget(r.d, a, c"type".as_ptr()), a),
            _ => (a, -1),
        };
        let mut bit = 0;
        for (i, &(nm, b)) in NAMES.iter().enumerate() {
            if r.str_is(name_at, nm) {
                bit = b;
                objs[i] = obj;
            }
        }
        if bit == 0 {
            fail_msg(err, cap, "analyses: power, fm, cal, acp, spurs, harmonics, sweep or ramp", f64::NAN);
            return false;
        }
        if bit & BUILT == 0 {
            fail_msg(err, cap, "unsupported: this build measures power, fm and cal alone (RDOF_MEAS basic)", f64::NAN);
            return false;
        }
        st.an |= bit;
    }
    if st.chan && st.an & !(A_POWER | A_FM | A_CAL | A_RAMP) != 0 {
        fail_msg(err, cap, "a channel step takes power, fm, cal and ramp (the others need a raw capture)", f64::NAN);
        return false;
    }
    let at = |b: u32| -> [c_int; 3] {
        let i = NAMES.iter().position(|&(_, x)| x == b).unwrap_or(0);
        [objs[i], so, def]
    };
    if st.an & A_SWEEP != 0 {
        if st.an != A_SWEEP {
            fail_msg(err, cap, "sweep is a step of its own", f64::NAN);
            return false;
        }
        let o = at(A_SWEEP);
        st.rate = r.num(&o, c"rate", 30.72e6);
        st.sw_start = r.num(&o, c"start_hz", 70e6);
        st.sw_stop = r.num(&o, c"stop_hz", 3000e6);
        st.sw_asked = [st.sw_start, st.sw_stop];
        sweep_grid(st, f64::NAN);
        st.sw_n = r.num(&o, c"samples", 65536.0) as usize;
        st.sw_peaks = r.num(&o, c"peaks", 3.0).clamp(0.0, 8.0) as usize;
        st.sw_inband = r.num(&o, c"inband_hz", 5e6);
        st.sw_dbc = r.num(&o, c"threshold_dbc", -60.0);
        st.sw_in_db = r.num(&o, c"threshold_db", -100.0);
        st.sw_guard = r.num(&o, c"dc_guard_hz", 100e3);
        st.settle = r.num(&[objs[6], so], c"settle_s", 0.001);
        st.secs = st.sw_n as f64 / st.rate;
        if !(st.rate >= 520834.0 && st.rate <= 61.44e6) || !(st.sw_start >= 30e6 && st.sw_stop <= 6000e6)
            || st.sw_stop <= st.sw_start || !(st.sw_n >= 4096 && st.sw_n <= 4_194_304)
        {
            fail_msg(err, cap, "sweep: start_hz < stop_hz within 30-6000 MHz, samples 4096-4194304, rate 520834-61440000", f64::NAN);
            return false;
        }
        if nhops(st) > 1024 {
            fail_msg(err, cap, "sweep: over 1024 hops (a higher rate, or a narrower span)", f64::NAN);
            return false;
        }
        return true;
    }
    if !(st.freq > 0.0) {
        fail_msg(err, cap, "each step needs freq_hz", f64::NAN);
        return false;
    }
    if !(st.secs > 0.0 && st.secs <= 10.0) || st.secs * st.rate > MOST_SAMPLES {
        fail_msg(err, cap, "seconds: up to 10, and 16777216 samples a capture", f64::NAN);
        return false;
    }
    let o = at(A_POWER);
    st.bw = r.num(&o, c"bw_hz", 12500.0);
    st.thr_dbfs = r.num(&o, c"threshold_dbfs", f64::NAN);
    st.edge_s = r.num(&o, c"edge_s", 0.005);
    st.min_s = r.num(&o, c"min_s", 0.002);
    st.gap_s = r.num(&o, c"gap_s", 0.001);
    st.rbw = r.num(&[so, def], c"rbw_hz", 250.0);
    st.avg = r.num(&[so, def], c"averages", 64.0).clamp(1.0, 4096.0) as usize;
    if !(st.bw >= 1000.0 && st.bw <= 0.4 * st.rate) {
        fail_msg(err, cap, "bw_hz: 1000 Hz to 40 % of the rate", f64::NAN);
        return false;
    }
    let o = at(A_ACP);
    let offs = rdof_jget(r.d, o[0], c"offsets".as_ptr());
    st.noffs = 0;
    if let Some(l) = r.node(offs).filter(|n| n.type_ == RDOF_JARR) {
        for k in 0..(l.count as usize).min(MAX_OFFS) {
            let e = rdof_jat(r.d, offs, k as c_int);
            st.off[k] = r.num(&[e], c"hz", f64::NAN);
            st.obw[k] = r.num(&[e], c"bw_hz", st.bw);
            if !st.off[k].is_finite() {
                if let Some(v) = r.node(e).filter(|n| n.type_ == RDOF_JNUM) {
                    st.off[k] = v.num;
                }
            }
            st.noffs = k + 1;
        }
    } else {
        let d = [-25000.0, -12500.0, 12500.0, 25000.0];
        st.off[..4].copy_from_slice(&d);
        st.obw[..4].copy_from_slice(&[st.bw; 4]);
        st.noffs = 4;
    }
    let o = at(A_SPURS);
    st.spur_dbc = r.num(&o, c"threshold_dbc", -70.0);
    st.spur_excl = r.num(&o, c"exclude_hz", 12500.0);
    st.spur_max = r.num(&o, c"max", 20.0).clamp(0.0, 64.0) as usize;
    let o = at(A_FM);
    st.fm_bw = r.num(&[o[0]], c"bw_hz", 16000.0);
    let o = at(A_RAMP);
    st.ramp_tol_hz = r.num(&[o[0]], c"tol_hz", 100.0);
    let o = at(A_CAL);
    st.cal_ref_dbm = r.num(&o, c"ref_dbm", f64::NAN);
    st.cal_store = r.flag(&[o[0]], c"store");
    if st.an & A_CAL != 0 && !st.cal_ref_dbm.is_finite() {
        fail_msg(err, cap, "cal needs ref_dbm: the level at the radio's port", f64::NAN);
        return false;
    }
    let o = at(A_HARM);
    let hl = rdof_jget(r.d, o[0], c"n".as_ptr());
    st.nh = 0;
    if let Some(l) = r.node(hl).filter(|n| n.type_ == RDOF_JARR) {
        for k in 0..(l.count as usize).min(MAX_HARM) {
            if let Some(v) = r.node(rdof_jat(r.d, hl, k as c_int)).filter(|n| n.type_ == RDOF_JNUM) {
                st.hk[st.nh] = v.num;
                st.nh += 1;
            }
        }
    } else {
        st.hk[..5].copy_from_slice(&[0.5, 2.0, 3.0, 4.0, 5.0]);
        st.nh = 5;
    }
    st.h_bw = r.num(&[o[0]], c"bw_hz", 25000.0);
    st.h_gain = r.num(&[o[0]], c"gain_db", st.gain);
    st.h_secs = r.num(&[o[0]], c"seconds", 0.2);
    st.h_delta = r.num(&[o[0]], c"two_gain_db", f64::NAN);
    st.h_tol = r.num(&[o[0]], c"tol_db", 1.0);
    if st.an & A_HARM != 0 && (st.port == 2 && !st.h_gain.is_finite() || !(st.h_secs > 0.0 && st.h_secs * st.rate <= MOST_SAMPLES)) {
        fail_msg(err, cap, "harmonics: a gain_db on rx_port 2, seconds within a capture", f64::NAN);
        return false;
    }
    true
}

/// A plan (the measure request's text, as the client sent it) for the platform's captures. NULL with why.
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_new(
    text: *const c_char,
    len: usize,
    fft: RdofMeasFft,
    fft_ctx: *mut c_void,
    err: *mut c_char,
    cap: usize,
) -> *mut Meas {
    let Some(mut nodes) = Buf::<JNode>::new(NODES) else { return fail_msg(err, cap, "no memory", f64::NAN) };
    let Some(mut sb) = Buf::<u8>::new(len + 64) else { return fail_msg(err, cap, "no memory", f64::NAN) };
    let mut d = JDoc {
        nodes: nodes.m().as_mut_ptr(),
        max: NODES as c_int,
        n: 0,
        buf: sb.m().as_mut_ptr().cast(),
        cap: len + 64,
        used: 0,
        error: [0; 64],
    };
    let root = rdof_jparse(&mut d, text, len);
    if root < 0 {
        return fail_msg(err, cap, "the plan isn't JSON this can read", f64::NAN);
    }
    let r = Rd { d: &d };
    let plan = rdof_jget(&d, root, c"plan".as_ptr());
    if !matches!(r.node(plan), Some(n) if n.type_ == RDOF_JOBJ) {
        return fail_msg(err, cap, "plan: an object with steps", f64::NAN);
    }
    let def = rdof_jget(&d, plan, c"defaults".as_ptr());
    let sl = rdof_jget(&d, plan, c"steps".as_ptr());
    let n = match r.node(sl) {
        Some(x) if x.type_ == RDOF_JARR && x.count > 0 => x.count as usize,
        _ => return fail_msg(err, cap, "plan.steps: a list of steps", f64::NAN),
    };
    if n > MAX_STEPS {
        return fail_msg(err, cap, "plan.steps: at most ", MAX_STEPS as f64);
    }
    let (Some(mut steps), Some(rec), Some(fb), Some(win), Some(psd), Some(cand)) = (
        Buf::<Step>::new(n),
        Buf::<u8>::new(REC_CAP),
        Buf::<f32>::new(2 * MAX_NFFT),
        Buf::<f32>::new(MAX_NFFT),
        Buf::<f64>::new(MAX_NFFT),
        Buf::<[f64; 5]>::new(512),
    ) else {
        return fail_msg(err, cap, "no memory", f64::NAN);
    };
    for k in 0..n {
        let so = rdof_jat(&d, sl, k as c_int);
        let st = &mut steps.m()[k];
        if !parse_step(&r, so, def, st, err, cap) {
            return core::ptr::null_mut();
        }
    }
    let mut cal = *board_cal();
    let cl = rdof_jget(&d, plan, c"cal".as_ptr());
    if let Some(l) = r.node(cl).filter(|x| x.type_ == RDOF_JARR) {
        cal = Cals::new();
        for k in 0..l.count {
            if !cal.put_node(&r, &d, rdof_jat(&d, cl, k)) {
                return fail_msg(err, cap, "plan.cal: [[hz, dB], ...] (port 2's [hz, dB, 2])", f64::NAN);
            }
        }
    }
    let repeat = r.num(&[plan], c"repeat", 1.0);
    if !(0.0..=1e6).contains(&repeat) {
        return fail_msg(err, cap, "plan.repeat: 0 (until closed) or more", f64::NAN);
    }
    let m = Meas {
        steps,
        n,
        repeat: repeat as u32,
        keep_iq: r.flag(&[plan], c"keep_iq"),
        cal,
        fft,
        fft_ctx,
        i: 0,
        pass: 0,
        sub: 0,
        done: false,
        sc: 0,
        rec,
        rn: 0,
        f_in_db: f64::NAN,
        f_c: f64::NAN,
        h_first: f64::NAN,
        sw_in: 0.0,
        sw_out: 0.0,
        sw_excess: 0.0,
        sw_t0: f64::NAN,
        sw_t1: f64::NAN,
        sw_cal: true,
        tune_lim: [f64::NAN; 2],
        cand,
        ncand: 0,
        fb,
        win,
        win_n: 0,
        win_s2: 0.0,
        psd,
    };
    let p = calloc(1, size_of::<Meas>()) as *mut Meas;
    if p.is_null() {
        return fail_msg(err, cap, "no memory", f64::NAN);
    }
    p.write(m);
    p
}

#[no_mangle]
pub unsafe extern "C" fn rdof_meas_free(m: *mut Meas) {
    if !m.is_null() {
        core::ptr::drop_in_place(m);
        free(m.cast());
    }
}

/// Its captures' I/Q go to the client too
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_keep_iq(m: *const Meas) -> bool {
    (*m).keep_iq
}

/// The board's LO range: a sweep's hops stay in it (its span cut to what they see), and its record says so
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_range(m: *mut Meas, lo_hz: f64, hi_hz: f64) {
    let m = &mut *m;
    m.tune_lim = [lo_hz, hi_hz];
    for st in m.steps.m()[..m.n].iter_mut() {
        if st.an & A_SWEEP == 0 {
            continue;
        }
        let half = 0.4 * st.rate;
        if lo_hz.is_finite() && st.sw_start < lo_hz - half {
            st.sw_start = lo_hz - half;
        }
        if hi_hz.is_finite() && st.sw_stop > hi_hz + half {
            st.sw_stop = hi_hz + half;
        }
        sweep_grid(st, lo_hz);
        if st.sw_stop <= st.sw_start {
            st.sw_stop = st.sw_start + 0.8 * st.rate;
        }
    }
}

/// The capture to make next into *c: 1, or 0 when the plan is done
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_next(m: *mut Meas, c: *mut RdofMeasCap) -> c_int {
    let m = &mut *m;
    if m.done {
        return 0;
    }
    let s = &m.steps.s()[m.i];
    let off = 0.1 * s.rate;
    let (center, gain, secs) = if s.an & A_SWEEP != 0 {
        (s.sw_grid + 0.4 * s.rate + 0.8 * s.rate * m.sub as f64, s.gain, s.sw_n as f64 / s.rate)
    } else if s.chan {
        (s.freq, f64::NAN, s.secs)
    } else if m.sub == 0 {
        (if s.center.is_finite() { s.center } else { s.freq + off }, s.gain, s.secs)
    } else {
        let per = if s.h_delta.is_finite() { 2 } else { 1 };
        let k = s.hk[(m.sub - 1) / per];
        let g = if (m.sub - 1) % per == 1 { s.h_gain - s.h_delta } else { s.h_gain };
        (k * s.freq + off, g, s.h_secs)
    };
    let settle = (s.settle * s.rate) as c_long;
    *c = RdofMeasCap {
        center_hz: center,
        rate: s.rate,
        gain_db: gain,
        rx_port: s.port,
        n: (secs * s.rate) as c_long + settle,
        settle,
        step: m.i as c_int,
        pass: m.pass as c_int,
        sub: m.sub as c_int,
        channel: s.chan as c_int,
    };
    1
}

fn advance(m: &mut Meas) {
    let s = m.steps.s()[m.i];
    m.sub += 1;
    if m.sub < subs(&s) {
        return;
    }
    m.sub = 0;
    m.i += 1;
    if m.i == m.n {
        m.i = 0;
        m.pass += 1;
        if m.repeat > 0 && m.pass >= m.repeat {
            m.done = true;
        }
    }
}

/// The capture the platform couldn't make: the step's record says why, and the plan goes on. Lines into out.
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_fail(m: *mut Meas, why: *const c_char, out: *mut c_char, cap: usize) -> usize {
    let m = &mut *m;
    let b = core::slice::from_raw_parts_mut(out.cast::<u8>(), cap);
    let mut o = Out::new(b);
    o.s("{\"record\":{\"step\":");
    o.i(m.i as i64);
    o.s(",\"pass\":");
    o.i(m.pass as i64);
    o.s(",\"sub\":");
    o.i(m.sub as i64);
    o.s(",\"error\":\"");
    let w = if why.is_null() { &b""[..] } else { CStr::from_ptr(why).to_bytes() };
    for &c in w.iter().take(200) {
        if c != b'"' && c != b'\\' && c >= 0x20 {
            o.s(core::str::from_utf8_unchecked(&[c]));
        }
    }
    o.s("\"}}\n");
    // the rest of a step with several captures goes too
    let s = m.steps.s()[m.i];
    m.sub = subs(&s) - 1;
    m.rn = 0;
    advance(m);
    o.n
}

/// The keyed parts of a capture: its envelope's runs over a threshold
struct Keyed {
    floor: f64,
    peak: f64,
    thr: f64,
    segs: Buf<[usize; 2]>, // channel outputs, untrimmed
    nseg: usize,
}

/// The channel: x (I, Q interleaved, full scale fsc) mixed from off_hz to 0 and filtered to bw, at about 48 kS/s
struct Chan {
    y: Buf<[f32; 2]>,
    n: usize,
    fe: f64,
    d1: usize,
    d2: usize,
}

const TAPS: usize = 129;

impl Chan {
    /// input sample of output k
    fn at(&self, k: usize) -> usize {
        (k * self.d2 + TAPS / 2) * self.d1 + (self.d1 - 1) / 2
    }
}

unsafe fn chan(x: &[i16], fsc: f64, fs: f64, off_hz: f64, bw: f64) -> Option<Chan> {
    let n = x.len() / 2;
    let d1 = ((fs / 200e3) as usize).max(1);
    let f1 = fs / d1 as f64;
    let d2 = ((f1 / (48e3f64).max(3.0 * bw)) as usize).max(1);
    let n1 = n / d1;
    let mut s1 = Buf::<[f32; 2]>::new(n1)?;
    let step = -2.0 * core::f64::consts::PI * off_hz / fs;
    let k = 1.0 / (fsc * d1 as f64);
    let (rr, rq) = (cos(step), sin(step));
    let mut j = 0usize;
    let v = s1.m();
    while j < n1 {
        // a block from its exact phase, the rotation by recurrence within it
        let ph = (step * (j * d1) as f64) % (2.0 * core::f64::consts::PI);
        let (mut pr, mut pq) = (cos(ph), sin(ph));
        let end = (j + 4096 / d1 + 1).min(n1);
        while j < end {
            let (mut ai, mut aq) = (0.0f64, 0.0f64);
            for t in 0..d1 {
                let i = j * d1 + t;
                let (xi, xq) = (x[2 * i] as f64, x[2 * i + 1] as f64);
                ai += xi * pr - xq * pq;
                aq += xi * pq + xq * pr;
                let npr = pr * rr - pq * rq;
                pq = pr * rq + pq * rr;
                pr = npr;
            }
            v[j] = [(ai * k) as f32, (aq * k) as f32];
            j += 1;
        }
    }
    let mut h = [0f32; TAPS];
    let fc = 0.5 * bw / f1;
    let mut sum = 0.0;
    for (i, t) in h.iter_mut().enumerate() {
        let u = i as f64 - (TAPS / 2) as f64;
        let s = if u == 0.0 { 2.0 * fc } else { sin(2.0 * core::f64::consts::PI * fc * u) / (core::f64::consts::PI * u) };
        let a = 2.0 * core::f64::consts::PI * i as f64 / (TAPS - 1) as f64;
        let w = 0.42 - 0.5 * cos(a) + 0.08 * cos(2.0 * a);
        *t = (s * w) as f32;
        sum += s * w;
    }
    for t in h.iter_mut() {
        *t /= sum as f32;
    }
    let no = if n1 >= TAPS { (n1 - TAPS) / d2 + 1 } else { 0 };
    let mut y = Buf::<[f32; 2]>::new(no)?;
    let s = s1.s();
    for (o, yo) in y.m().iter_mut().enumerate() {
        let b = &s[o * d2..o * d2 + TAPS];
        let (mut ai, mut aq) = (0f32, 0f32);
        for t in 0..TAPS {
            ai += h[t] * b[t][0];
            aq += h[t] * b[t][1];
        }
        *yo = [ai, aq];
    }
    Some(Chan { y, n: no, fe: f1 / d2 as f64, d1, d2 })
}

fn pw(v: [f32; 2]) -> f64 {
    (v[0] as f64) * (v[0] as f64) + (v[1] as f64) * (v[1] as f64)
}

/// 0.1 ms blocks' power, their runs over the threshold (gaps under gap_s closed, runs under min_s dropped)
unsafe fn keyed(c: &Chan, s: &Step) -> Option<Keyed> {
    let b = ((c.fe * 1e-4) as usize).max(1);
    let nb = c.n / b;
    let mut e = Buf::<f32>::new(nb)?;
    for (k, v) in e.m().iter_mut().enumerate() {
        let mut a = 0.0;
        for t in 0..b {
            a += pw(c.y.s()[k * b + t]);
        }
        *v = (a / b as f64) as f32;
    }
    let floor = quantile_db(e.s(), 0.1);
    let peak = quantile_db(e.s(), 0.99);
    let thr = if s.thr_dbfs.is_finite() {
        s.thr_dbfs
    } else if peak - floor >= 10.0 {
        0.5 * (floor + peak)
    } else {
        f64::NAN
    };
    let mut kd = Keyed { floor, peak, thr, segs: Buf::new(MAX_SEGS)?, nseg: 0 };
    if !thr.is_finite() {
        return Some(kd);
    }
    let t = lin(thr) as f32;
    let gap = (s.gap_s * 1e4) as usize;
    let minb = (s.min_s * 1e4) as usize;
    let mut k = 0;
    let segs = kd.segs.m();
    while k < nb {
        if e.s()[k] < t {
            k += 1;
            continue;
        }
        let a = k;
        let mut z = k;
        loop {
            while z < nb && e.s()[z] >= t {
                z += 1;
            }
            let mut q = z;
            while q < nb && q < z + gap && e.s()[q] < t {
                q += 1;
            }
            if q < nb && q < z + gap {
                z = q;
                continue;
            }
            break;
        }
        if z - a >= minb.max(1) && kd.nseg < MAX_SEGS {
            segs[kd.nseg] = [a * b, z * b];
            kd.nseg += 1;
        }
        k = z;
    }
    Some(kd)
}

/// a segment less edge_s at each end, channel outputs; None when nothing's left
fn trimmed(c: &Chan, g: [usize; 2], edge_s: f64) -> Option<[usize; 2]> {
    let e = (edge_s * c.fe) as usize;
    if g[1] > g[0] + 2 * e + 1 {
        Some([g[0] + e, g[1] - e])
    } else {
        None
    }
}

fn mean_pw(c: &Chan, a: usize, z: usize) -> f64 {
    let mut s = 0.0;
    for k in a..z {
        s += pw(c.y.s()[k]);
    }
    if z > a {
        s / (z - a) as f64
    } else {
        f64::NAN
    }
}

impl Meas {
    /// The Blackman-Harris window for n points
    unsafe fn window(&mut self, n: usize) {
        if self.win_n == n {
            return;
        }
        let mut s2 = 0.0;
        for (i, w) in self.win.m()[..n].iter_mut().enumerate() {
            let a = 2.0 * core::f64::consts::PI * i as f64 / n as f64;
            let v = 0.35875 - 0.48829 * cos(a) + 0.14128 * cos(2.0 * a) - 0.01168 * cos(3.0 * a);
            *w = v as f32;
            s2 += v * v;
        }
        self.win_n = n;
        self.win_s2 = s2;
    }

    /// The power spectrum of x over the sample ranges given: up to avg whole n-point blocks, spread over them,
    /// averaged into self.psd[..n] (bin k at k / n of the rate, the upper half negative), scaled so the bins sum to
    /// the power. The blocks taken; 0: none fit.
    unsafe fn spectrum(&mut self, x: &[i16], fsc: f64, ranges: &[[usize; 2]], n: usize, avg: usize) -> usize {
        let Some(fft) = self.fft else { return 0 };
        self.window(n);
        let mut total = 0;
        for r in ranges {
            total += (r[1] - r[0]) / n;
        }
        if total == 0 {
            return 0;
        }
        let every = total.div_ceil(avg.max(1));
        let psd = &mut self.psd.m()[..n];
        psd.fill(0.0);
        let k = (1.0 / fsc) as f32;
        let mut b = 0;
        let mut used = 0;
        for r in ranges {
            let mut a = r[0];
            while a + n <= r[1] {
                if b % every == 0 {
                    let fb = &mut self.fb.m()[..2 * n];
                    let w = &self.win.s()[..n];
                    for i in 0..n {
                        fb[2 * i] = x[2 * (a + i)] as f32 * k * w[i];
                        fb[2 * i + 1] = x[2 * (a + i) + 1] as f32 * k * w[i];
                    }
                    if fft(self.fft_ctx, n as c_int, fb.as_mut_ptr()) != 0 {
                        return 0;
                    }
                    for i in 0..n {
                        psd[i] += (fb[2 * i] as f64) * (fb[2 * i] as f64) + (fb[2 * i + 1] as f64) * (fb[2 * i + 1] as f64);
                    }
                    used += 1;
                }
                b += 1;
                a += n;
            }
        }
        let norm = 1.0 / (used as f64 * n as f64 * self.win_s2);
        for p in psd.iter_mut() {
            *p *= norm;
        }
        used
    }
}

/// bin k's frequency from the center
fn bin_hz(k: usize, n: usize, fs: f64) -> f64 {
    let k = if k < n / 2 { k as f64 } else { k as f64 - n as f64 };
    k * fs / n as f64
}

/// The power in [lo, hi] Hz from the center
fn band(psd: &[f64], fs: f64, lo: f64, hi: f64) -> f64 {
    let n = psd.len();
    let mut s = 0.0;
    for (k, &p) in psd.iter().enumerate() {
        let f = bin_hz(k, n, fs);
        if f >= lo && f <= hi {
            s += p;
        }
    }
    s
}

/// The median bin within use_hz of the center, DC's guard_hz left out
fn floor_bin(psd: &[f64], fs: f64, use_hz: f64, guard_hz: f64) -> f64 {
    const LO: f64 = -250.0;
    const N: usize = 2600;
    let mut h = [0u32; N];
    let mut total = 0u32;
    let n = psd.len();
    for (k, &p) in psd.iter().enumerate() {
        let f = bin_hz(k, n, fs).abs();
        if f > use_hz || f < guard_hz || p <= 0.0 {
            continue;
        }
        let i = ((db(p) - LO) * 10.0) as i64;
        h[i.clamp(0, N as i64 - 1) as usize] += 1;
        total += 1;
    }
    let mut acc = 0;
    for (i, &c) in h.iter().enumerate() {
        acc += c;
        if acc > total / 2 {
            return lin(LO + (i as f64 + 0.5) / 10.0);
        }
    }
    f64::NAN
}

fn nfft_for(fs: f64, rbw: f64) -> usize {
    let mut n = 256;
    while n < MAX_NFFT && fs / (n as f64) > rbw {
        n *= 2;
    }
    n
}

/// The local peaks of psd (the most k of them, strongest first): (bin, power of the bin and its 4 either side)
fn peaks(psd: &[f64], keep: &dyn Fn(usize) -> bool, min_p: f64, out: &mut [(usize, f64)]) -> usize {
    let n = psd.len();
    let mut got = 0;
    for k in 0..n {
        let p = psd[k];
        if p <= 0.0 || !keep(k) {
            continue;
        }
        let mut top = true;
        for d in 1..=3usize {
            if psd[(k + d) % n] > p || psd[(k + n - d) % n] >= p {
                top = false;
                break;
            }
        }
        if !top {
            continue;
        }
        let mut s = 0.0;
        for d in 0..9usize {
            s += psd[(k + n + d - 4) % n];
        }
        if s < min_p {
            continue;
        }
        // in, strongest first
        let mut i = got.min(out.len());
        if i == out.len() && (i == 0 || out[i - 1].1 >= s) {
            continue;
        }
        if i == out.len() {
            i -= 1;
        } else {
            got += 1;
        }
        while i > 0 && out[i - 1].1 < s {
            out[i] = out[i - 1];
            i -= 1;
        }
        out[i] = (k, s);
    }
    got
}

impl Meas {
    /// The record being written, from where it stands (its buffer lives as long as self; one writer at a time)
    unsafe fn rec(&mut self) -> Out<'static> {
        let mut o = Out::new(core::slice::from_raw_parts_mut(self.rec.p, REC_CAP));
        o.n = self.rn;
        o
    }

    /// One capture's analyses; lines (a hop, a step's record when its last capture is in) into out
    unsafe fn feed(&mut self, x: &[i16], g: &RdofMeasGot, gain_asked: f64, settle: usize, out: &mut Out) {
        let s = self.steps.s()[self.i];
        let fs = g.fs;
        let fsc = if g.full_scale > 0.0 { g.full_scale } else { 2048.0 };
        let gain = if g.gain_db.is_finite() { g.gain_db } else { gain_asked };
        let n = x.len() / 2;
        let y = &x[2 * settle.min(n)..];
        let ny = y.len() / 2;
        let t0 = g.t0 + settle as f64 / fs;
        let sc0 = self.sc + settle as u64;
        self.sc += n as u64;
        let (mut clip, mut peak) = (0usize, 0i32);
        for &v in y {
            let a = (v as i32).abs();
            peak = peak.max(a);
            clip += (a >= fsc as i32 - 1) as usize;
        }
        let clip_pct = if ny > 0 { 100.0 * clip as f64 / (2 * ny) as f64 } else { 0.0 };
        let peak_dbfs = if peak > 0 { 20.0 * log10(peak as f64 / fsc) } else { f64::NAN };
        #[cfg(feature = "meas_full")]
        if s.an & A_SWEEP != 0 {
            self.hop(&s, y, fsc, fs, g, gain, t0, clip_pct, out);
            return;
        }
        #[cfg(feature = "meas_full")]
        if self.sub > 0 {
            self.harmonic(&s, y, fsc, fs, g, gain, clip_pct, out);
            return;
        }
        // the step's own capture: its record's head and analyses
        let cdb = self.cal.at(s.port, s.freq);
        let mut o = self.rec();
        o.n = 0;
        o.s("{\"record\":{\"step\":");
        o.i(self.i as i64);
        o.s(",\"pass\":");
        o.i(self.pass as i64);
        o.kf("freq_hz", s.freq, 0);
        o.kf("center_hz", g.center_hz, 0);
        o.kf("fs", fs, 1);
        o.s(if s.chan { ",\"source\":\"channel\"" } else { ",\"source\":\"raw\"" });
        o.s(",\"rx_port\":");
        o.i(g.rx_port as i64);
        o.kf("gain_db", gain, 1);
        o.kf("t0", t0, 6);
        o.s(",\"sc0\":");
        o.i(sc0 as i64);
        o.s(",\"samples\":");
        o.i(ny as i64);
        o.kf("settle_s", settle as f64 / fs, 4);
        o.kf("clip_pct", clip_pct, 3);
        o.kf("peak_dbfs", peak_dbfs, 2);
        o.kf("cal_db", cdb, 2);
        self.rn = o.n;
        let off = s.freq - g.center_hz;
        let Some(c) = chan(y, fsc, fs, off, s.bw) else {
            let mut o = self.rec();
            o.s(",\"error\":\"no memory\"}}\n");
            self.rn = o.n;
            self.flush(out);
            return;
        };
        let kd = keyed(&c, &s);
        let mut ranges: [[usize; 2]; 64] = [[0; 2]; 64];
        let mut nr = 0;
        let mut seg_p = 0.0;
        let mut seg_n = 0usize;
        {
            let mut o = self.rec();
            o.kf("channel_dbfs", db(mean_pw(&c, 0, c.n)), 2);
            if let Some(k) = &kd {
                o.kf("floor_dbfs", k.floor, 2);
                o.kf("top_dbfs", k.peak, 2);
                o.kf("threshold_dbfs", k.thr, 2);
                for g2 in &k.segs.s()[..k.nseg] {
                    if let Some(t) = trimmed(&c, *g2, s.edge_s) {
                        seg_p += mean_pw(&c, t[0], t[1]) * (t[1] - t[0]) as f64;
                        seg_n += t[1] - t[0];
                        if nr < ranges.len() {
                            ranges[nr] = [c.at(t[0]).min(ny), c.at(t[1]).min(ny)]; // the capture's samples, the same instants
                            nr += 1;
                        }
                    }
                }
                o.s(",\"keyed\":");
                o.b(k.nseg > 0);
            }
            self.rn = o.n;
        }
        let keyed_dbfs = if seg_n > 0 { db(seg_p / seg_n as f64) } else { f64::NAN };
        if nr == 0 {
            ranges[0] = [0, ny];
            nr = 1;
        }
        if s.an & A_POWER != 0 {
            let mut o = self.rec();
            o.s(",\"power\":{\"bw_hz\":");
            o.f(s.bw, 0);
            o.kf("mean_dbfs", keyed_dbfs, 2);
            o.kf("dbm", dbm(keyed_dbfs, gain, cdb), 2);
            o.s(",\"segments\":[");
            if let Some(k) = &kd {
                let mut first = true;
                for g2 in k.segs.s()[..k.nseg].iter().take(SEGS_OUT) {
                    if !first {
                        o.s(",");
                    }
                    first = false;
                    let (a, z) = (c.at(g2[0]) as f64 / fs, c.at(g2[1]) as f64 / fs);
                    o.s("{\"t0\":");
                    o.f(a, 5);
                    o.kf("t1", z, 5);
                    o.kf("utc0", t0 + a, 6);
                    o.kf("utc1", t0 + z, 6);
                    match trimmed(&c, *g2, s.edge_s) {
                        Some(t) => {
                            let p = db(mean_pw(&c, t[0], t[1]));
                            o.kf("mean_dbfs", p, 2);
                            o.kf("dbm", dbm(p, gain, cdb), 2);
                        }
                        None => o.s(",\"mean_dbfs\":null"),
                    }
                    o.s("}");
                }
                o.s("],\"segments_total\":");
                o.i(k.nseg as i64);
            } else {
                o.s("]");
            }
            o.s("}");
            self.rn = o.n;
        }
        if s.an & A_CAL != 0 {
            let p = if keyed_dbfs.is_finite() { keyed_dbfs } else { db(mean_pw(&c, 0, c.n)) };
            let cc = s.cal_ref_dbm - (p - gain);
            let mut stored = false;
            if s.cal_store && cc.is_finite() {
                stored = self.cal.of(s.port).put(s.freq, cc) && board_cal().of(s.port).put(s.freq, cc);
                board_cal().of(s.port).dirty |= stored;
            }
            let mut o = self.rec();
            o.s(",\"cal\":{\"ref_dbm\":");
            o.f(s.cal_ref_dbm, 2);
            o.kf("dbfs", p, 2);
            o.kf("c_db", cc, 2);
            o.s(",\"stored\":");
            o.b(stored);
            o.s("}");
            self.rn = o.n;
        }
        if s.an & (A_FM | A_RAMP) != 0 {
            let fc = if (s.fm_bw - s.bw).abs() < 1.0 { None } else { chan(y, fsc, fs, off, s.fm_bw) };
            let cf = fc.as_ref().unwrap_or(&c);
            if s.an & A_FM != 0 {
                self.fm(&c, cf, kd.as_ref(), &s, gain, cdb);
            }
            #[cfg(feature = "meas_full")]
            if s.an & A_RAMP != 0 {
                self.ramp(&c, cf, kd.as_ref(), &s, fs);
            }
        }
        drop(c);
        #[cfg(feature = "meas_full")]
        if s.an & (A_ACP | A_SPURS | A_HARM) != 0 {
            self.spectral(&s, y, fsc, fs, g, gain, cdb, &ranges[..nr]);
        }
        if self.sub + 1 >= subs(&s) {
            let mut o = self.rec();
            o.s("}}\n");
            self.rn = o.n;
            self.flush(out);
        }
    }

    unsafe fn flush(&mut self, out: &mut Out) {
        let t = core::str::from_utf8_unchecked(&self.rec.s()[..self.rn]);
        if self.rn + 1 >= REC_CAP {
            out.s("{\"record\":{\"step\":");
            out.i(self.i as i64);
            out.s(",\"error\":\"its record is too long\"}}\n");
        } else {
            out.s(t);
        }
        self.rn = 0;
    }

    /// CFO, deviation and power over the keyed parts (fm's channel cf), the ramps' parts too
    unsafe fn fm(&mut self, c: &Chan, cf: &Chan, kd: Option<&Keyed>, s: &Step, gain: f64, cdb: f64) {
        let (mut n, mut sum, mut sum2, mut pos, mut neg, mut p) = (0usize, 0.0, 0.0, f64::NAN, f64::NAN, 0.0);
        let (mut cmin, mut cmax) = (f64::INFINITY, f64::NEG_INFINITY);
        let k2 = 0.5 * cf.fe / core::f64::consts::PI;
        let y = cf.y.s();
        if let Some(k) = kd {
            // two passes: the mean, then the deviation from it
            for pass in 0..2 {
                let mean = if n > 0 { sum / n as f64 } else { 0.0 };
                for g in &k.segs.s()[..k.nseg] {
                    let Some(t) = trimmed(c, *g, s.edge_s) else { continue };
                    // the same instants in fm's channel
                    let a = (c.at(t[0]) / (cf.d1 * cf.d2)).max(1);
                    let z = (c.at(t[1]) / (cf.d1 * cf.d2)).min(cf.n);
                    let blk = ((cf.fe * 0.01) as usize).max(1);
                    let (mut bs, mut bn) = (0.0, 0);
                    let mut sm = 0.0; // the deviation, smoothed over 4 outputs
                    for i in a..z {
                        let (u, v) = (y[i], y[i - 1]);
                        let re = u[0] as f64 * v[0] as f64 + u[1] as f64 * v[1] as f64;
                        let im = u[1] as f64 * v[0] as f64 - u[0] as f64 * v[1] as f64;
                        let f = atan2(im, re) * k2;
                        if pass == 0 {
                            sum += f;
                            n += 1;
                            p += pw(u);
                            bs += f;
                            bn += 1;
                            if bn == blk {
                                cmin = cmin.min(bs / bn as f64);
                                cmax = cmax.max(bs / bn as f64);
                                bs = 0.0;
                                bn = 0;
                            }
                        } else {
                            let d = f - mean;
                            sum2 += d * d;
                            sm += 0.25 * (d - sm);
                            pos = if pos.is_finite() { pos.max(sm) } else { sm };
                            neg = if neg.is_finite() { neg.min(sm) } else { sm };
                        }
                    }
                }
            }
        }
        let mut o = self.rec();
        o.s(",\"fm\":{\"bw_hz\":");
        o.f(s.fm_bw, 0);
        let ok = n > 0;
        o.kf("cfo_hz", if ok { sum / n as f64 } else { f64::NAN }, 1);
        o.kf("cfo_min_hz", if ok && cmin.is_finite() { cmin } else { f64::NAN }, 1);
        o.kf("cfo_max_hz", if ok && cmax.is_finite() { cmax } else { f64::NAN }, 1);
        o.kf("dev_pos_hz", pos, 1);
        o.kf("dev_neg_hz", neg, 1);
        o.kf("dev_rms_hz", if ok { libsqrt(sum2 / n as f64) } else { f64::NAN }, 1);
        let pd = if ok { db(p / n as f64) } else { f64::NAN };
        o.kf("power_dbfs", pd, 2);
        o.kf("dbm", dbm(pd, gain, cdb), 2);
        o.kf("seconds", n as f64 / cf.fe, 4);
        o.s("}");
        self.rn = o.n;
    }
}

fn libsqrt(x: f64) -> f64 {
    if !(x > 0.0) {
        return if x == 0.0 { 0.0 } else { f64::NAN };
    }
    let mut r = if x > 1.0 { x / 2.0 } else { 1.0 };
    for _ in 0..60 {
        r = 0.5 * (r + x / r);
    }
    r
}

#[cfg(feature = "meas_full")]
impl Meas {
    /// ACP, spurs and the fundamental for the harmonics: from the spectrum of the keyed parts
    #[allow(clippy::too_many_arguments)]
    unsafe fn spectral(&mut self, s: &Step, y: &[i16], fsc: f64, fs: f64, g: &RdofMeasGot, gain: f64, cdb: f64, ranges: &[[usize; 2]]) {
        let n = nfft_for(fs, s.rbw);
        let used = self.spectrum(y, fsc, ranges, n, s.avg);
        let fo = s.freq - g.center_hz;
        let rbw = fs / n as f64;
        if used == 0 {
            let mut o = self.rec();
            o.s(",\"spectrum\":{\"error\":\"too few samples, or no FFT\"}");
            self.rn = o.n;
            self.f_in_db = f64::NAN;
            return;
        }
        let psd = core::slice::from_raw_parts(self.psd.p, n);
        let main = band(psd, fs, fo - 0.5 * s.bw, fo + 0.5 * s.bw);
        let fl = floor_bin(psd, fs, 0.45 * fs, 3.0 * rbw);
        let mut o = Out::new(core::slice::from_raw_parts_mut(self.rec.p, REC_CAP));
        o.n = self.rn;
        o.s(",\"spectrum\":{\"rbw_hz\":");
        o.f(rbw, 1);
        o.s(",\"averages\":");
        o.i(used as i64);
        o.kf("main_dbfs", db(main), 2);
        o.kf("floor_dbfs_hz", db(fl / rbw), 2);
        o.s("}");
        if s.an & A_ACP != 0 {
            o.s(",\"acp\":{\"bw_hz\":");
            o.f(s.bw, 0);
            o.kf("main_dbfs", db(main), 2);
            o.kf("main_dbm", dbm(db(main), gain, cdb), 2);
            o.s(",\"channels\":[");
            for k in 0..s.noffs {
                if k > 0 {
                    o.s(",");
                }
                let (f, bw) = (fo + s.off[k], s.obw[k]);
                o.s("{\"offset_hz\":");
                o.f(s.off[k], 0);
                o.kf("bw_hz", bw, 0);
                if (f.abs() + 0.5 * bw) > 0.45 * fs {
                    o.s(",\"dbc\":null,\"error\":\"outside the capture\"}");
                    continue;
                }
                let p = band(psd, fs, f - 0.5 * bw, f + 0.5 * bw);
                o.kf("dbc", db(p / main), 2);
                o.kf("floor_dbc", db(fl * bw / rbw / main), 2);
                o.s("}");
            }
            o.s("]}");
        }
        if s.an & A_SPURS != 0 {
            let mut pk = [(0usize, 0.0f64); 64];
            let img = 2.0 * 0.0 - fo; // the carrier's image about the LO, from the center
            let keep = |k: usize| {
                let f = bin_hz(k, n, fs);
                f.abs() <= 0.45 * fs && (f - fo).abs() > s.spur_excl
            };
            let thr = main * lin(s.spur_dbc);
            let got = peaks(psd, &keep, thr.max(4.0 * 9.0 * fl), &mut pk[..s.spur_max.max(1)]);
            o.s(",\"spurs\":{\"threshold_dbc\":");
            o.f(s.spur_dbc, 1);
            o.kf("exclude_hz", s.spur_excl, 0);
            o.kf("carrier_dbfs", db(main), 2);
            o.kf("floor_dbc_hz", db(fl / rbw / main), 2);
            o.s(",\"peaks\":[");
            for (i, &(k, p)) in pk[..got.min(s.spur_max)].iter().enumerate() {
                if i > 0 {
                    o.s(",");
                }
                let f = bin_hz(k, n, fs);
                o.s("{\"hz\":");
                o.f(g.center_hz + f, 0);
                o.kf("offset_hz", f - fo, 0);
                o.kf("dbc", db(p / main), 2);
                if f.abs() < 3.0 * rbw {
                    o.s(",\"lo\":true");
                }
                if (f - img).abs() < 3.0 * rbw {
                    o.s(",\"image\":true");
                }
                o.s("}");
            }
            o.s("]}");
        }
        self.rn = o.n;
        if s.an & A_HARM != 0 {
            let p = band(psd, fs, fo - 0.5 * s.h_bw, fo + 0.5 * s.h_bw);
            self.f_in_db = db(p) - gain + if cdb.is_finite() { cdb } else { 0.0 };
            self.f_c = cdb;
            let mut o = self.rec();
            o.s(",\"harmonics\":{\"fundamental_dbfs\":");
            o.f(db(p), 2);
            o.kf("bw_hz", s.h_bw, 0);
            o.s(",\"n\":[");
            self.rn = o.n;
        }
    }

    /// A harmonic's capture (sub 1 on): its entry in the step's record
    #[allow(clippy::too_many_arguments)]
    unsafe fn harmonic(&mut self, s: &Step, y: &[i16], fsc: f64, fs: f64, g: &RdofMeasGot, gain: f64, clip_pct: f64, out: &mut Out) {
        let per = if s.h_delta.is_finite() { 2 } else { 1 };
        let hi = (self.sub - 1) / per;
        let second = (self.sub - 1) % per == 1;
        let k = s.hk[hi];
        let fh = k * s.freq;
        let bw = s.h_bw * k.max(1.0);
        let n = nfft_for(fs, s.rbw);
        let ny = y.len() / 2;
        let used = self.spectrum(y, fsc, &[[0, ny]], n, s.avg);
        let fo = fh - g.center_hz;
        let (p, fl) = if used > 0 {
            let psd = core::slice::from_raw_parts(self.psd.p, n);
            let rbw = fs / n as f64;
            (band(psd, fs, fo - 0.5 * bw, fo + 0.5 * bw), floor_bin(psd, fs, 0.45 * fs, 3.0 * rbw) * bw / rbw)
        } else {
            (f64::NAN, f64::NAN)
        };
        let ch = self.cal.at(s.port, fh);
        let both = ch.is_finite() && self.f_c.is_finite();
        let in_db = db(p) - gain + if both { ch } else { 0.0 };
        let f_in = if both || !self.f_c.is_finite() { self.f_in_db } else { self.f_in_db - self.f_c };
        let mut o = self.rec();
        if !second {
            if hi > 0 {
                o.s(",");
            }
            o.s("{\"n\":");
            o.f(k, 2);
            o.kf("freq_hz", fh, 0);
            o.kf("gain_db", gain, 1);
            o.kf("dbfs", db(p), 2);
            o.kf("dbc", in_db - f_in, 2);
            o.kf("floor_dbc", db(fl) - gain + if both { ch } else { 0.0 } - f_in, 2);
            o.s(",\"below_floor\":");
            o.b(!(p > 2.0 * fl));
            o.s(",\"cal\":");
            o.b(both);
            o.kf("clip_pct", clip_pct, 3);
            self.h_first = db(p) - gain;
        } else {
            let d = (db(p) - gain) - self.h_first;
            o.kf("gain2_db", gain, 1);
            o.kf("dbfs2", db(p), 2);
            o.kf("delta_db", d, 2);
            o.s(",\"tracks\":");
            o.b(d.abs() <= s.h_tol);
        }
        if second || per == 1 {
            o.s("}");
        }
        if self.sub + 1 >= subs(s) {
            o.s("]}}}\n");
        }
        self.rn = o.n;
        if self.sub + 1 >= subs(s) {
            self.flush(out);
        }
    }

    /// A sweep hop: its line out, the sweep's sums; the record after the last
    #[allow(clippy::too_many_arguments)]
    unsafe fn hop(&mut self, s: &Step, y: &[i16], fsc: f64, fs: f64, g: &RdofMeasGot, gain: f64, t0: f64, clip_pct: f64, out: &mut Out) {
        if self.sub == 0 {
            self.sw_in = 0.0;
            self.sw_out = 0.0;
            self.sw_excess = 0.0;
            self.ncand = 0;
            self.sw_t0 = t0;
            self.sw_cal = true;
        }
        let ny = y.len() / 2;
        self.sw_t1 = t0 + ny as f64 / fs;
        let n = if fs > 4e6 { 1024 } else { 512 };
        let used = self.spectrum(y, fsc, &[[0, ny]], n, 256);
        let c = g.center_hz;
        let ch = self.cal.at(s.port, c);
        self.sw_cal &= ch.is_finite();
        let to_in = lin(-gain + if ch.is_finite() { ch } else { 0.0 });
        let fund = if s.freq > 0.0 { s.freq } else { f64::NAN };
        out.s("{\"hop\":{\"step\":");
        out.i(self.i as i64);
        out.s(",\"pass\":");
        out.i(self.pass as i64);
        out.s(",\"i\":");
        out.i(self.sub as i64);
        out.kf("center_hz", c, 0);
        out.kf("gain_db", gain, 1);
        out.kf("t0", t0, 6);
        out.kf("clip_pct", clip_pct, 3);
        if used == 0 {
            out.s(",\"error\":\"too few samples, or no FFT\"}}\n");
            return;
        }
        let psd = core::slice::from_raw_parts(self.psd.p, n);
        let half = 0.4 * fs;
        let (lo, hi) = (s.sw_start - c, s.sw_stop - c);
        let inb = |k: usize| {
            let f = bin_hz(k, n, fs);
            f.abs() <= half && f.abs() >= s.sw_guard && f >= lo && f <= hi
        };
        let fl = floor_bin(psd, fs, half, s.sw_guard);
        let mut tot = 0.0;
        for (k, &p) in psd.iter().enumerate() {
            if !inb(k) {
                continue;
            }
            tot += p;
            let f = c + bin_hz(k, n, fs);
            if fund.is_finite() && (f - fund).abs() <= s.sw_inband {
                self.sw_in += p * to_in;
            } else {
                self.sw_out += p * to_in;
                if p > 4.0 * fl {
                    self.sw_excess += (p - fl) * to_in;
                }
            }
        }
        let mut pk = [(0usize, 0.0f64); 8];
        let got = peaks(psd, &inb, 4.0 * 9.0 * fl, &mut pk);
        out.kf("dbfs", db(tot), 2);
        out.kf("dbm", dbm(db(tot), gain, ch), 2);
        out.kf("floor_dbfs", db(fl), 2);
        out.s(",\"peaks\":[");
        for (i, &(k, p)) in pk[..got].iter().enumerate() {
            let f = bin_hz(k, n, fs);
            // the image of a peak 30 dB stronger, about the LO
            let image = pk[..got].iter().any(|&(k2, p2)| (bin_hz(k2, n, fs) + f).abs() < 3.0 * fs / n as f64 && p2 > 1e3 * p);
            if i < s.sw_peaks {
                if i > 0 {
                    out.s(",");
                }
                out.s("[");
                out.f(c + f, 0);
                out.s(",");
                out.f(db(p), 2);
                out.s("]");
            }
            // the sweep's candidates: the strongest 512 kept
            let e = [c + f, p * to_in, db(p), gain, image as u8 as f64];
            if self.ncand < 512 {
                self.cand.m()[self.ncand] = e;
                self.ncand += 1;
            } else {
                let cm = self.cand.m();
                let (mut w, mut wp) = (0, f64::INFINITY);
                for (j, q) in cm.iter().enumerate() {
                    if q[1] < wp {
                        w = j;
                        wp = q[1];
                    }
                }
                if e[1] > wp {
                    cm[w] = e;
                }
            }
        }
        out.s("]}}\n");
        if self.sub + 1 < subs(s) {
            return;
        }
        // the record: the sums, and the peaks over the threshold (dBc against the fundamental when it was seen)
        let cand = &mut self.cand.m()[..self.ncand];
        let mut fp = 0.0;
        if fund.is_finite() {
            for q in cand.iter() {
                if (q[0] - fund).abs() <= s.sw_inband && q[1] > fp {
                    fp = q[1];
                }
            }
        }
        for i in 1..cand.len() {
            let e = cand[i];
            let mut j = i;
            while j > 0 && cand[j - 1][1] < e[1] {
                cand[j] = cand[j - 1];
                j -= 1;
            }
            cand[j] = e;
        }
        let u = if self.sw_cal { "dbm" } else { "in_db" };
        out.s("{\"record\":{\"step\":");
        out.i(self.i as i64);
        out.s(",\"pass\":");
        out.i(self.pass as i64);
        out.s(",\"sweep\":{\"start_hz\":");
        out.f(s.sw_start, 0);
        out.kf("stop_hz", s.sw_stop, 0);
        if s.sw_asked[0] != s.sw_start || s.sw_asked[1] != s.sw_stop {
            out.kf("asked_start_hz", s.sw_asked[0], 0);
            out.kf("asked_stop_hz", s.sw_asked[1], 0);
        }
        // what no hop sees: below the LO's lowest (less the hop's half span), above its highest, the DC guard
        out.kf("lo_min_hz", self.tune_lim[0], 0);
        out.kf("lo_max_hz", self.tune_lim[1], 0);
        out.kf("dc_guard_hz", s.sw_guard, 0);
        out.kf("fs", fs, 1);
        out.s(",\"hops\":");
        out.i(subs(s) as i64);
        out.kf("t0", self.sw_t0, 6);
        out.kf("t1", self.sw_t1, 6);
        out.kf("fundamental_hz", fund, 0);
        out.kf("inband_hz", s.sw_inband, 0);
        out.s(",\"unit\":\"");
        out.s(u);
        out.s("\"");
        out.kf("in_band", db(self.sw_in), 2);
        out.kf("out_band", db(self.sw_out), 2);
        out.kf("out_excess", db(self.sw_excess), 2);
        let dbc = |x: f64| if fp > 0.0 { db(x / fp) } else { f64::NAN };
        out.kf("in_band_dbc", dbc(self.sw_in), 2);
        out.kf("out_band_dbc", dbc(self.sw_out), 2);
        out.kf("out_excess_dbc", dbc(self.sw_excess), 2);
        out.kf("fundamental", db(fp), 2);
        out.s(",\"peaks\":[");
        let mut k = 0;
        for q in cand.iter() {
            if fund.is_finite() && (q[0] - fund).abs() <= s.sw_inband {
                continue;
            }
            let over = if fp > 0.0 { db(q[1] / fp) >= s.sw_dbc } else { db(q[1]) >= s.sw_in_db };
            if !over || k == 64 {
                continue;
            }
            if k > 0 {
                out.s(",");
            }
            out.s("{\"hz\":");
            out.f(q[0], 0);
            out.kf("dbfs", q[2], 2);
            out.kf("gain_db", q[3], 1);
            out.kf(u, db(q[1]), 2);
            out.kf("dbc", if fp > 0.0 { db(q[1] / fp) } else { f64::NAN }, 2);
            if q[4] != 0.0 {
                out.s(",\"image\":true");
            }
            out.s("}");
            k += 1;
        }
        out.s("]}}}\n");
    }

    /// Each keyed part's rise and fall (10-90 % of its flat-top power), overshoot, power before and after, and the
    /// carrier's settling over its first 50 ms
    unsafe fn ramp(&mut self, c: &Chan, cf: &Chan, kd: Option<&Keyed>, s: &Step, fs: f64) {
        let fe = c.fe;
        let y = c.y.s();
        // the envelope, 0.1 ms moving average
        let w = ((fe * 1e-4) as usize).max(1);
        let Some(mut e) = Buf::<f32>::new(c.n) else { return };
        {
            let em = e.m();
            let mut acc = 0.0;
            for k in 0..c.n {
                acc += pw(y[k]);
                if k >= w {
                    acc -= pw(y[k - w]);
                }
                em[k] = (acc / w.min(k + 1) as f64) as f32;
            }
        }
        let e = e.s();
        let ms = |a: usize, b: usize| (b as f64 - a as f64) / fe * 1e3;
        let mean_e = |a: usize, b: usize| {
            let (a, b) = (a.min(c.n), b.min(c.n));
            if b > a {
                e[a..b].iter().map(|&v| v as f64).sum::<f64>() / (b - a) as f64
            } else {
                f64::NAN
            }
        };
        let mut med: [[f64; 32]; 4] = [[0.0; 32]; 4];
        let mut nm = [0usize; 4];
        let mut o = Out::new(core::slice::from_raw_parts_mut(self.rec.p, REC_CAP));
        o.n = self.rn;
        o.s(",\"ramp\":{\"bursts\":[");
        let k2 = 0.5 * cf.fe / core::f64::consts::PI;
        let mut first = true;
        if let Some(kd) = kd {
            for g in kd.segs.s()[..kd.nseg].iter().take(32) {
                let Some(t) = trimmed(c, *g, s.edge_s) else { continue };
                let flat = mean_e(t[0], t[1]);
                if !(flat > 0.0) {
                    continue;
                }
                let lim = (0.01 * fe) as usize;
                let (ws, we) = (g[0].saturating_sub(lim), (g[1] + lim).min(c.n));
                let mut k90 = g[0];
                while k90 < we && (e[k90] as f64) < 0.9 * flat {
                    k90 += 1;
                }
                let mut k10 = k90;
                while k10 > ws && (e[k10] as f64) >= 0.1 * flat {
                    k10 -= 1;
                }
                let rise_ok = k10 > ws;
                let mut f90 = g[1].min(c.n - 1);
                while f90 > ws && (e[f90] as f64) < 0.9 * flat {
                    f90 -= 1;
                }
                let mut f10 = f90;
                while f10 + 1 < we && (e[f10] as f64) >= 0.1 * flat {
                    f10 += 1;
                }
                let fall_ok = f10 + 1 < we;
                let top = e[k10..(k90 + (0.005 * fe) as usize).min(c.n)].iter().fold(0f32, |a, &v| a.max(v)) as f64;
                // settled within 1 dB and staying so for 2 ms
                let (lo1, hi1) = (flat / 1.2589, flat * 1.2589);
                let hold = (0.002 * fe) as usize;
                let mut settle = f64::NAN;
                let mut run = 0;
                for k in k90..t[1] {
                    if (e[k] as f64) >= lo1 && (e[k] as f64) <= hi1 {
                        run += 1;
                        if run >= hold {
                            settle = ms(k10, k + 1 - run);
                            break;
                        }
                    } else {
                        run = 0;
                    }
                }
                let m1 = (0.001 * fe) as usize;
                let m6 = (0.006 * fe) as usize;
                let pre = if rise_ok && k10 > m6 { db(mean_e(k10 - m6, k10 - m1)) } else { f64::NAN };
                let post = if fall_ok { db(mean_e(f10 + m1, f10 + m6)) } else { f64::NAN };
                let rise = if rise_ok { ms(k10, k90) } else { f64::NAN };
                let fall = if fall_ok { ms(f90, f10) } else { f64::NAN };
                if !first {
                    o.s(",");
                }
                first = false;
                o.s("{\"t0\":");
                o.f(c.at(g[0]) as f64 / fs, 5);
                o.kf("rise_ms", rise, 3);
                o.kf("fall_ms", fall, 3);
                o.kf("overshoot_db", db(top / flat), 2);
                o.kf("flat_dbfs", db(flat), 2);
                o.kf("settle_1db_ms", settle, 3);
                o.kf("pre_dbfs", pre, 2);
                o.kf("post_dbfs", post, 2);
                // the carrier: its 5 ms bins over the first 50 ms from the 90 % point, from the mean of the second half
                let at = |k: usize| (c.at(k) / (cf.d1 * cf.d2)).min(cf.n.saturating_sub(1));
                let (a, z) = (at(k90).max(1), at(t[1]));
                let disc = |i: usize| {
                    let (u, v) = (cf.y.s()[i], cf.y.s()[i - 1]);
                    let re = u[0] as f64 * v[0] as f64 + u[1] as f64 * v[1] as f64;
                    let im = u[1] as f64 * v[0] as f64 - u[0] as f64 * v[1] as f64;
                    atan2(im, re) * k2
                };
                if z > a + 10 {
                    let mid = (a + z) / 2;
                    let fin = (mid..z).map(disc).sum::<f64>() / (z - mid) as f64;
                    let b5 = ((0.005 * cf.fe) as usize).max(1);
                    o.kf("cfo_hz", fin, 1);
                    o.s(",\"cfo_5ms_hz\":[");
                    for j in 0..10 {
                        let (p, q) = (a + j * b5, (a + (j + 1) * b5).min(z));
                        if q <= p {
                            break;
                        }
                        if j > 0 {
                            o.s(",");
                        }
                        o.f((p..q).map(disc).sum::<f64>() / (q - p) as f64 - fin, 1);
                    }
                    o.s("]");
                    // 1 ms bins: the first after which each stays within tol_hz, to 50 ms
                    let b1 = ((0.001 * cf.fe) as usize).max(1);
                    let nb = ((z - a) / b1).min(50);
                    let mut last_out: i64 = -1;
                    for j in 0..nb {
                        let (p, q) = (a + j * b1, a + (j + 1) * b1);
                        let v = (p..q).map(disc).sum::<f64>() / (q - p) as f64 - fin;
                        if v.abs() > s.ramp_tol_hz {
                            last_out = j as i64;
                        }
                    }
                    o.kf("freq_settle_ms", if nb > 0 { (last_out + 1) as f64 } else { f64::NAN }, 0);
                }
                o.s("}");
                for (j, v) in [rise, fall, db(top / flat), db(flat)].iter().enumerate() {
                    if v.is_finite() && nm[j] < 32 {
                        med[j][nm[j]] = *v;
                        nm[j] += 1;
                    }
                }
            }
        }
        o.s("]");
        o.kf("rise_ms", median(&mut med[0][..nm[0]]), 3);
        o.kf("fall_ms", median(&mut med[1][..nm[1]]), 3);
        o.kf("overshoot_db", median(&mut med[2][..nm[2]]), 2);
        o.kf("flat_dbfs", median(&mut med[3][..nm[3]]), 2);
        o.kf("tol_hz", s.ramp_tol_hz, 0);
        o.s("}");
        self.rn = o.n;
    }
}

/// One capture in (n samples, I and Q interleaved, from the cap's settling ones on): its lines into out (none while
/// a step with several captures goes on). The cap's settle samples are left out of the analysis.
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_feed(
    m: *mut Meas,
    iq: *const i16,
    n: c_long,
    c: *const RdofMeasCap,
    g: *const RdofMeasGot,
    out: *mut c_char,
    cap: usize,
) -> usize {
    let m = &mut *m;
    let x = core::slice::from_raw_parts(iq, 2 * n.max(0) as usize);
    let b = core::slice::from_raw_parts_mut(out.cast::<u8>(), cap);
    let mut o = Out::new(b);
    m.feed(x, &*g, (*c).gain_db, (*c).settle.max(0) as usize, &mut o);
    advance(m);
    o.n
}

/// The analyses this build has, as a JSON list
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_analyses(out: *mut c_char, cap: usize) -> usize {
    let b = core::slice::from_raw_parts_mut(out.cast::<u8>(), cap);
    let mut o = Out::new(b);
    o.s("[");
    let mut first = true;
    for &(nm, bit) in NAMES.iter() {
        if bit & BUILT != 0 {
            if !first {
                o.s(",");
            }
            first = false;
            o.s("\"");
            o.s(nm);
            o.s("\"");
        }
    }
    o.s("]");
    let k = o.n;
    b[k] = 0;
    k
}

/// The board's C(f) from its file's text ([[hz, dB], ...]): the points, -1 not such a list
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_cal_load(text: *const c_char, len: usize) -> c_int {
    let Some(mut nodes) = Buf::<JNode>::new(2 * MAX_CAL + 8) else { return -1 };
    let Some(mut sb) = Buf::<u8>::new(len + 64) else { return -1 };
    let mut d = JDoc {
        nodes: nodes.m().as_mut_ptr(),
        max: (2 * MAX_CAL + 8) as c_int * 2,
        n: 0,
        buf: sb.m().as_mut_ptr().cast(),
        cap: len + 64,
        used: 0,
        error: [0; 64],
    };
    d.max = (2 * MAX_CAL + 8) as c_int; // the nodes allocated
    let root = rdof_jparse(&mut d, text, len);
    let r = Rd { d: &d };
    let Some(l) = r.node(root).filter(|x| x.type_ == RDOF_JARR) else { return -1 };
    let mut c = Cals::new();
    for k in 0..l.count {
        if !c.put_node(&r, &d, rdof_jat(&d, root, k)) {
            return -1;
        }
    }
    *board_cal() = c;
    (c.p[0].n + c.p[1].n) as c_int
}

/// The board's C(f) as its file's text; changed: points stored since the last call (cleared)
#[no_mangle]
pub unsafe extern "C" fn rdof_meas_cal_text(out: *mut c_char, cap: usize, changed: *mut bool) -> usize {
    let cs = board_cal();
    if !changed.is_null() {
        *changed = cs.p[0].dirty || cs.p[1].dirty;
    }
    cs.p[0].dirty = false;
    cs.p[1].dirty = false;
    let b = core::slice::from_raw_parts_mut(out.cast::<u8>(), cap);
    let mut o = Out::new(b);
    o.s("[");
    let mut first = true;
    for (k, c) in cs.p.iter().enumerate() {
        for i in 0..c.n {
            if !first {
                o.s(",");
            }
            first = false;
            o.s("[");
            o.f(c.f[i], 0);
            o.s(",");
            o.f(c.c[i], 3);
            o.s(if k == 1 { ",2]" } else { "]" });
        }
    }
    o.s("]");
    let (k, over) = (o.n, o.over);
    b[k] = 0;
    if over {
        0
    } else {
        k
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::vec::Vec;

    unsafe extern "C" fn dft(_ctx: *mut c_void, n: c_int, iq: *mut f32) -> c_int {
        // radix 2, in place
        let n = n as usize;
        let a = core::slice::from_raw_parts_mut(iq, 2 * n);
        let mut j = 0;
        for i in 1..n {
            let mut bit = n >> 1;
            while j & bit != 0 {
                j ^= bit;
                bit >>= 1;
            }
            j |= bit;
            if i < j {
                a.swap(2 * i, 2 * j);
                a.swap(2 * i + 1, 2 * j + 1);
            }
        }
        let mut len = 2;
        while len <= n {
            let ang = -2.0 * std::f64::consts::PI / len as f64;
            for s in (0..n).step_by(len) {
                for k in 0..len / 2 {
                    let (wr, wi) = ((ang * k as f64).cos() as f32, (ang * k as f64).sin() as f32);
                    let (u, v) = (s + k, s + k + len / 2);
                    let (xr, xi) = (a[2 * v] * wr - a[2 * v + 1] * wi, a[2 * v] * wi + a[2 * v + 1] * wr);
                    a[2 * v] = a[2 * u] - xr;
                    a[2 * v + 1] = a[2 * u + 1] - xi;
                    a[2 * u] += xr;
                    a[2 * u + 1] += xi;
                }
            }
            len <<= 1;
        }
        0
    }

    /// A carrier at off_hz from the center, keyed over [on, off) s, amplitude amp of full scale, plus a tone
    fn signal(fs: f64, secs: f64, off_hz: f64, amp: f64, on: f64, off: f64, tone: (f64, f64)) -> Vec<i16> {
        let n = (fs * secs) as usize;
        let mut v = Vec::with_capacity(2 * n);
        let mut r: u32 = 12345;
        for i in 0..n {
            let t = i as f64 / fs;
            let a = if t >= on && t < off { amp } else { 0.0 };
            let ph = 2.0 * std::f64::consts::PI * off_hz * t;
            let pt = 2.0 * std::f64::consts::PI * tone.0 * t;
            r ^= r << 13;
            r ^= r >> 17;
            r ^= r << 5;
            let nz = ((r & 7) as f64 - 3.5) * 0.5;
            let i_ = 2048.0 * (a * ph.cos() + tone.1 * pt.cos()) + nz;
            let q_ = 2048.0 * (a * ph.sin() + tone.1 * pt.sin()) - nz;
            v.push(i_.round() as i16);
            v.push(q_.round() as i16);
        }
        v
    }

    fn run(plan: &str, x: &[i16], center: f64, fs: f64) -> String {
        unsafe {
            let mut err = [0 as c_char; 160];
            let m = rdof_meas_new(plan.as_ptr().cast(), plan.len(), Some(dft), core::ptr::null_mut(), err.as_mut_ptr(), 160);
            assert!(!m.is_null(), "{:?}", CStr::from_ptr(err.as_ptr()));
            let mut c = RdofMeasCap { center_hz: 0.0, rate: 0.0, gain_db: 0.0, rx_port: 0, n: 0, settle: 0, step: 0, pass: 0, sub: 0, channel: 0 };
            assert_eq!(rdof_meas_next(m, &mut c), 1);
            let g = RdofMeasGot { t0: 100.0, fs, center_hz: center, gain_db: 10.0, rx_port: 2, full_scale: 2048.0 };
            let mut out = vec![0u8; REC_CAP];
            let k = rdof_meas_feed(m, x.as_ptr(), (x.len() / 2) as c_long, &c, &g, out.as_mut_ptr().cast(), out.len());
            assert_eq!(rdof_meas_next(m, &mut c), 0);
            rdof_meas_free(m);
            String::from_utf8(out[..k].to_vec()).unwrap()
        }
    }

    fn field(s: &str, key: &str) -> f64 {
        let at = s.find(&format!("\"{}\":", key)).unwrap_or_else(|| panic!("{} in {}", key, s));
        let t = &s[at + key.len() + 3..];
        let e = t.find(|c: char| c == ',' || c == '}' || c == ']').unwrap();
        t[..e].parse().unwrap_or(f64::NAN)
    }

    #[test]
    fn power_segments_and_fm() {
        let fs = 960000.0;
        // -10 dBFS carrier 96 kHz below the center, keyed 0.2-0.7 s
        let x = signal(fs, 1.0, -96000.0, 0.316228, 0.2, 0.7, (0.0, 0.0));
        let plan = r#"{"op":"measure","plan":{"cal":[[400000000,40],[500000000,42]],"steps":[{"freq_hz":450000000,"settle_s":0,"gain_db":10,"analyses":["power","fm","cal"],"ref_dbm":-20}]}}"#;
        let r = run(plan, &x, 450096000.0, fs);
        assert!(r.starts_with("{\"record\":"), "{}", r);
        let mean = field(&r, "mean_dbfs");
        assert!((mean + 10.0).abs() < 0.3, "{}", r);
        assert_eq!(field(&r, "segments_total"), 1.0);
        let t0 = field(&r, "t0");
        assert!((t0 - 100.0).abs() < 1e-6);
        let seg = &r[r.find("\"segments\":[").unwrap()..];
        assert!((field(seg, "t0") - 0.2).abs() < 0.003, "{}", seg);
        assert!((field(seg, "t1") - 0.7).abs() < 0.003, "{}", seg);
        // C(450 MHz) = 41: dBm = -10 - 10 + 41
        assert!((field(&r, "dbm") - 21.0).abs() < 0.3, "{}", r);
        assert!(field(&r, "cfo_hz").abs() < 5.0, "{}", r);
        assert!((field(&r, "c_db") - (-20.0 - (-10.0 - 10.0))).abs() < 0.3, "{}", r);
    }

    #[cfg(feature = "meas_full")]
    #[test]
    fn acp_and_spurs() {
        let fs = 960000.0;
        // the carrier at -10 dBFS and a tone 40 dB down, 25 kHz above it
        let x = signal(fs, 0.5, -96000.0, 0.316228, 0.0, 1.0, (-71000.0, 0.00316228));
        let plan = r#"{"op":"measure","plan":{"steps":[{"freq_hz":450000000,"settle_s":0,"gain_db":10,"analyses":["acp","spurs"]}]}}"#;
        let r = run(plan, &x, 450096000.0, fs);
        let ch = &r[r.find("\"channels\":[").unwrap()..];
        // offsets -25k, -12.5k, +12.5k, +25k: the tone in the last
        let last = &ch[ch.rfind("{\"offset_hz\":25000").unwrap()..];
        assert!((field(last, "dbc") + 40.0).abs() < 0.5, "{}", r);
        let near = &ch[ch.find("{\"offset_hz\":12500").unwrap()..];
        assert!(field(near, "dbc") < -55.0, "{}", r);
        let sp = &r[r.find("\"spurs\":").unwrap()..];
        let pk = &sp[sp.find("\"peaks\":[").unwrap()..];
        assert!((field(pk, "offset_hz") - 25000.0).abs() < 300.0, "{}", sp);
        assert!((field(pk, "dbc") + 40.0).abs() < 0.5, "{}", sp);
        // the noise: uniform in steps of 0.5 count to +-1.75 and the rounding's, I and Q: 2.79 counts^2 over the rate
        let want = 10.0 * (2.79f64 / (2048.0 * 2048.0) / fs).log10();
        let fl = field(&r[r.find("\"spectrum\":").unwrap()..], "floor_dbfs_hz");
        assert!((fl - want).abs() < 1.0, "{} {}", fl, want);
    }

    #[cfg(feature = "meas_full")]
    #[test]
    fn ramp_times() {
        let fs = 960000.0;
        // a 2 ms linear power ramp up at 0.3 s, flat to 0.6 s, 1 ms down
        let n = (fs * 1.0) as usize;
        let mut x = Vec::with_capacity(2 * n);
        for i in 0..n {
            let t = i as f64 / fs;
            let p = if t < 0.3 { 0.0 } else if t < 0.302 { (t - 0.3) / 0.002 } else if t < 0.6 { 1.0 } else if t < 0.601 { 1.0 - (t - 0.6) / 0.001 } else { 0.0 };
            let a = 0.3 * p.sqrt();
            let ph = 2.0 * std::f64::consts::PI * -96000.0 * t;
            x.push((2048.0 * a * ph.cos()).round() as i16);
            x.push((2048.0 * a * ph.sin()).round() as i16);
        }
        let plan = r#"{"op":"measure","plan":{"steps":[{"freq_hz":450000000,"settle_s":0,"gain_db":0,"analyses":["ramp"]}]}}"#;
        let r = run(plan, &x, 450096000.0, fs);
        let b = &r[r.find("\"bursts\":[").unwrap()..];
        // 10-90 % of a linear 2 ms ramp: 1.6 ms (the filter widens it a little)
        assert!((field(b, "rise_ms") - 1.6).abs() < 0.25, "{}", r);
        assert!((field(b, "fall_ms") - 0.8).abs() < 0.25, "{}", r);
        assert!(field(b, "overshoot_db") < 0.5, "{}", r);
    }

    #[cfg(feature = "meas_full")]
    /// A plan run on made-up captures: tones (absolute Hz, amplitude of full scale at `ref_gain`, whether it follows
    /// the gain: false for one the receiver makes itself); all the lines out
    fn run_tones(plan: &str, tones: &dyn Fn(f64) -> Vec<(f64, f64, bool)>, ref_gain: f64) -> String {
        unsafe {
            let mut err = [0 as c_char; 160];
            let m = rdof_meas_new(plan.as_ptr().cast(), plan.len(), Some(dft), core::ptr::null_mut(), err.as_mut_ptr(), 160);
            assert!(!m.is_null(), "{:?}", CStr::from_ptr(err.as_ptr()));
            let mut c = RdofMeasCap { center_hz: 0.0, rate: 0.0, gain_db: 0.0, rx_port: 0, n: 0, settle: 0, step: 0, pass: 0, sub: 0, channel: 0 };
            let mut all = String::new();
            let mut out = vec![0u8; REC_CAP];
            let mut t = 0.0;
            while rdof_meas_next(m, &mut c) == 1 {
                let fs = c.rate;
                let k = 10f64.powf((c.gain_db - ref_gain) / 20.0);
                let ts: Vec<(f64, f64)> =
                    tones(c.center_hz).iter().map(|&(f, a, g)| (f - c.center_hz, if g { a * k } else { a })).collect();
                let mut x = Vec::with_capacity(2 * c.n as usize);
                let mut r: u32 = 99;
                for i in 0..c.n as usize {
                    let tt = i as f64 / fs;
                    let (mut re, mut im) = (0.0, 0.0);
                    for &(f, a) in &ts {
                        if f.abs() < 0.5 * fs {
                            let ph = 2.0 * std::f64::consts::PI * f * tt;
                            re += a * ph.cos();
                            im += a * ph.sin();
                        }
                    }
                    r ^= r << 13;
                    r ^= r >> 17;
                    r ^= r << 5;
                    let nz = ((r & 7) as f64 - 3.5) * 0.5;
                    x.push((2048.0 * re + nz).round() as i16);
                    x.push((2048.0 * im - nz).round() as i16);
                }
                let g = RdofMeasGot { t0: t, fs, center_hz: c.center_hz, gain_db: c.gain_db, rx_port: 1, full_scale: 2048.0 };
                t += c.n as f64 / fs + 0.3;
                let k = rdof_meas_feed(m, x.as_ptr(), c.n, &c, &g, out.as_mut_ptr().cast(), out.len());
                all.push_str(std::str::from_utf8(&out[..k]).unwrap());
            }
            rdof_meas_free(m);
            all
        }
    }

    #[cfg(feature = "meas_full")]
    #[test]
    fn harmonics_two_gains() {
        // the fundamental at -10 dBFS (gain 10), its second 30 dB down; its third made in the receiver (no tracking)
        let plan = r#"{"plan":{"steps":[{"freq_hz":450000000,"gain_db":10,"seconds":0.1,"analyses":
            [{"type":"harmonics","n":[2,3],"gain_db":10,"two_gain_db":10,"seconds":0.05}]}]}}"#;
        let r = run_tones(plan, &|_| vec![(450e6, 0.316228, true), (900e6, 0.01, true), (1350e6, 0.01, false)], 10.0);
        assert_eq!(r.matches("{\"record\"").count(), 1, "{}", r);
        let h = &r[r.find("\"harmonics\":").unwrap()..];
        let n2 = &h[h.find("{\"n\":2.00").unwrap()..];
        assert!((field(n2, "dbc") + 30.0).abs() < 0.3, "{}", h);
        assert!(field(n2, "delta_db").abs() < 0.3 && n2.contains("\"tracks\":true"), "{}", h);
        let n3 = &h[h.find("{\"n\":3.00").unwrap()..];
        assert!((field(n3, "delta_db") - 10.0).abs() < 0.3 && n3.contains("\"tracks\":false"), "{}", h);
        assert!(r.ends_with("]}}}\n"), "{}", r);
    }

    #[cfg(feature = "meas_full")]
    #[test]
    fn sweep_finds_a_spur() {
        // 400-460 MHz in hops of 24.576 MHz: the carrier at 450, a spur 40 dB down at 410
        let plan = r#"{"plan":{"steps":[{"freq_hz":450000000,"gain_db":0,"analyses":
            [{"type":"sweep","start_hz":400000000,"stop_hz":460000000,"samples":8192,"threshold_dbc":-60}]}]}}"#;
        let r = run_tones(plan, &|_| vec![(450.1e6, 0.316228, true), (410.3e6, 0.00316228, true)], 0.0);
        // the grid moved down so the carrier sits 0.2 of the rate above a hop's center: one hop more
        assert_eq!(r.matches("{\"hop\"").count(), 4, "{}", r);
        assert!(r.contains("\"center_hz\":443856000"), "{}", r);
        let rec = &r[r.find("{\"record\"").unwrap()..];
        assert!((field(rec, "start_hz") - 400e6).abs() < 1.0 && (field(rec, "fundamental") + 10.0).abs() < 0.5, "{}", rec);
        let pk = &rec[rec.find("\"peaks\":[").unwrap()..];
        assert!((field(pk, "hz") - 410.3e6).abs() < 40e3, "{}", rec);
        assert!((field(pk, "dbc") + 40.0).abs() < 1.0, "{}", rec);
        assert!((field(rec, "out_excess_dbc") + 40.0).abs() < 1.5, "{}", rec);
        assert!(rec.contains("\"unit\":\"in_db\""), "{}", rec);
    }

    #[test]
    fn cal_table() {
        let mut c = Cal::new();
        c.put(500e6, 42.0);
        c.put(400e6, 40.0);
        assert!((c.at(450e6) - 41.0).abs() < 1e-9);
        assert!(c.at(1000e6).is_nan());
        assert!((lin(-30.0) - 1e-3).abs() < 1e-12);
        assert!((lin(13.0) - 19.952623149688797).abs() < 1e-9);
    }

    #[test]
    fn cal_per_port() {
        unsafe {
            // far below any other test's frequencies: the board's table is shared
            let t = "[[1000,30],[2000,32],[1000,40,2]]";
            assert_eq!(rdof_meas_cal_load(t.as_ptr().cast(), t.len()), 3);
            let b = board_cal();
            assert!((b.at(1, 1500.0) - 31.0).abs() < 1e-9);
            assert!((b.at(2, 1000.0) - 40.0).abs() < 1e-9);
            assert!(b.at(2, 2000.0).is_nan());
            let mut out = [0 as c_char; 200];
            let mut changed = true;
            let k = rdof_meas_cal_text(out.as_mut_ptr(), 200, &mut changed);
            let s = core::str::from_utf8(core::slice::from_raw_parts(out.as_ptr().cast::<u8>(), k)).unwrap();
            assert_eq!(s, "[[1000,30.000],[2000,32.000],[1000,40.000,2]]");
            assert!(!changed);
            for bad in ["[[1000,30,3]]", "[[1000,30,\"2\"]]"] {
                assert_eq!(rdof_meas_cal_load(bad.as_ptr().cast(), bad.len()), -1, "{}", bad);
            }
            assert_eq!(rdof_meas_cal_load("[]".as_ptr().cast(), 2), 0);
        }
    }

    #[test]
    fn bad_plans() {
        unsafe {
            let mut err = [0 as c_char; 160];
            for p in [
                r#"{"plan":{"steps":[]}}"#,
                r#"{"plan":{"steps":[{"analyses":["power"]}]}}"#,
                r#"{"plan":{"steps":[{"freq_hz":4e8,"rx_port":2,"analyses":["power"]}]}}"#,
                r#"{"plan":{"steps":[{"freq_hz":4e8,"analyses":["bogus"]}]}}"#,
            ] {
                let m = rdof_meas_new(p.as_ptr().cast(), p.len(), Some(dft), core::ptr::null_mut(), err.as_mut_ptr(), 160);
                assert!(m.is_null(), "{}", p);
            }
        }
    }
}

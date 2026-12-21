// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! P25's two outbound modulations, dibits to complex baseband at any rate: C4FM (BAAA-A 9: 4800 symbols a second,
//! +-600 and +-1800 Hz, a raised cosine Nyquist filter flat to 1920 Hz and zero from 2880 Hz times the shaping
//! filter (pi f / 4800) / sin(pi f / 4800), then FM) for the control channel and Phase 1 voice; H-DQPSK (BBAB 4.2:
//! 6000 symbols a second, pi/4 DQPSK whose held phasor goes through H(f) = (1 + cos(pi f / 7200)) / 2) for Phase 2.
//!
//! The pulse is worked out once from its spectrum into a table of 64 phases a symbol, 16 symbols long, and read
//! with linear interpolation at each sample's place between symbols. No libm: its own sine and cosine.

/// Pulse phases a symbol, and symbols each side of the center.
pub const PH: usize = 64;
pub const SPAN: usize = 8;
const TAPS: usize = 2 * SPAN;
const PI: f64 = core::f64::consts::PI;

/// cos and sin, to about 1e-15 (Taylor after reducing to +-pi/4).
pub fn cos_sin(x: f64) -> (f64, f64) {
    let q = (x / (PI / 2.0) + if x < 0.0 { -0.5 } else { 0.5 }) as i64;
    let r = x - q as f64 * (PI / 2.0);
    let r2 = r * r;
    let mut c = 1.0;
    let mut s = 1.0;
    let mut tc = 1.0;
    let mut ts = 1.0;
    for k in 1..12 {
        tc *= -r2 / ((2 * k - 1) * (2 * k)) as f64;
        ts *= -r2 / ((2 * k) * (2 * k + 1)) as f64;
        c += tc;
        s += ts;
    }
    let s = s * r;
    match q.rem_euclid(4) {
        0 => (c, s),
        1 => (-s, c),
        2 => (-c, -s),
        _ => (s, -c),
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Kind {
    C4fm,
    Hdqpsk,
}

impl Kind {
    pub fn baud(self) -> f64 {
        match self {
            Kind::C4fm => 4800.0,
            Kind::Hdqpsk => 6000.0,
        }
    }

    /// The pulse's spectrum at f Hz (the symbols as impulses), and where it ends.
    fn spectrum(self, f: f64) -> f64 {
        let f = if f < 0.0 { -f } else { f };
        match self {
            Kind::C4fm => {
                let h = if f <= 1920.0 {
                    1.0
                } else if f < 2880.0 {
                    0.5 + 0.5 * cos_sin(PI * (f - 1920.0) / 960.0).0
                } else {
                    0.0
                };
                let x = PI * f / 4800.0;
                if x == 0.0 {
                    h
                } else {
                    h * x / cos_sin(x).1
                }
            }
            Kind::Hdqpsk => {
                // the phasor held a symbol (sinc), through H(f)
                let h = if f < 7200.0 { 0.5 + 0.5 * cos_sin(PI * f / 7200.0).0 } else { 0.0 };
                let x = PI * f / 6000.0;
                if x == 0.0 {
                    h
                } else {
                    h * cos_sin(x).1 / x
                }
            }
        }
    }

    fn fmax(self) -> f64 {
        match self {
            Kind::C4fm => 2880.0,
            Kind::Hdqpsk => 7200.0,
        }
    }
}

/// The pulse, tabled: g[p][j] at (SPAN - 1 - j) + p / PH symbols from its center; the sum over whole symbols is 1.
pub struct Pulse {
    pub g: [[f32; TAPS]; PH + 1],
}

impl Pulse {
    pub fn new(kind: Kind) -> Pulse {
        let baud = kind.baud();
        let n = 600;
        let df = kind.fmax() / n as f64;
        let mut spec = [0f64; 600];
        for (i, s) in spec.iter_mut().enumerate() {
            *s = kind.spectrum((i as f64 + 0.5) * df);
        }
        let at = |tau: f64| -> f64 {
            // g(tau) = 2 * integral over 0..fmax of G(f) cos(2 pi f tau / baud), midpoint rule; the cosines by rotation
            let th = 2.0 * PI * df * tau / baud;
            let (rc, rs) = cos_sin(th);
            let (mut c, mut s) = cos_sin(0.5 * th);
            let mut acc = 0.0;
            for &g in spec.iter() {
                acc += g * c;
                (c, s) = (c * rc - s * rs, c * rs + s * rc);
            }
            2.0 * acc * df
        };
        let mut g = [[0f32; TAPS]; PH + 1];
        let mut raw = [[0f64; TAPS]; PH + 1];
        for (p, row) in raw.iter_mut().enumerate() {
            for (j, v) in row.iter_mut().enumerate() {
                *v = at((SPAN as f64 - 1.0 - j as f64) + p as f64 / PH as f64);
            }
        }
        let dc: f64 = raw[0].iter().sum();
        for p in 0..=PH {
            for j in 0..TAPS {
                g[p][j] = (raw[p][j] / dc) as f32;
            }
        }
        Pulse { g }
    }
}

/// Where the dibits come from: a chunk at a time (an OSP, a burst, a data unit), and whether the carrier is on for
/// it. 0: the end.
pub trait Syms {
    fn fill(&mut self, out: &mut [u8; 900], on: &mut bool) -> usize;
}

/// The symbol values: +3 01, +1 00, -1 10, -3 11.
const LEVEL: [f32; 4] = [1.0, 3.0, -1.0, -3.0];

pub struct Mod {
    pub kind: Kind,
    pulse: Pulse,
    /// symbols a sample, and the place between the center symbol and the next (0..1)
    step: f64,
    mu: f64,
    /// the window: real values (C4FM) or phasors (H-DQPSK), and the on flags; [SPAN - 1] the center
    re: [f32; TAPS],
    im: [f32; TAPS],
    on: [bool; TAPS],
    /// the chunk being read
    chunk: [u8; 900],
    clen: usize,
    cat: usize,
    con: bool,
    /// the source ended, symbols since (the window's tail)
    ended: bool,
    tail: usize,
    pub finished: bool,
    /// the H-DQPSK phase (a multiple of pi/4) and the FM phase, radians
    quarter: i32,
    phase: f64,
    rad_per_hz: f64,
    /// the sine table for FM and the phasors: 4096 a turn
    sin: [f32; 4097],
    pub scale: f32,
    pub symbols: u64,
    pub peak: f32,
    /// the last sample's deviation (Hz, C4FM)
    pub dev: f32,
}

const NSIN: usize = 4096;

impl Mod {
    pub fn new(kind: Kind, fs: f64) -> Mod {
        let mut sin = [0f32; NSIN + 1];
        for (i, v) in sin.iter_mut().enumerate() {
            *v = cos_sin(2.0 * PI * i as f64 / NSIN as f64).1 as f32;
        }
        Mod {
            kind,
            pulse: Pulse::new(kind),
            step: kind.baud() / fs,
            mu: 0.0,
            re: [0.0; TAPS],
            im: [0.0; TAPS],
            on: [false; TAPS],
            chunk: [0; 900],
            clen: 0,
            cat: 0,
            con: false,
            ended: false,
            tail: 0,
            finished: false,
            quarter: 0,
            phase: 0.0,
            rad_per_hz: 2.0 * PI / fs,
            sin,
            // H-DQPSK's peaks: about 0.97 of the unit circle with random symbols, some room kept
            scale: if kind == Kind::Hdqpsk { 0.95 } else { 1.0 },
            symbols: 0,
            peak: 0.0,
            dev: 0.0,
        }
    }

    fn sincos(&self, turns: f64) -> (f32, f32) {
        let x = (turns - floor(turns)) * NSIN as f64;
        let i = x as usize;
        let f = (x - i as f64) as f32;
        let s = self.sin[i] + f * (self.sin[i + 1] - self.sin[i]);
        let j = (i + NSIN / 4) % NSIN;
        let c = self.sin[j] + f * (self.sin[j + 1] - self.sin[j]);
        (c, s)
    }

    /// The next symbol into the window (a zero, off, past the source's end).
    fn shift(&mut self, src: &mut dyn Syms) {
        let (mut d, mut on) = (0u8, false);
        if !self.ended {
            if self.cat == self.clen {
                self.clen = src.fill(&mut self.chunk, &mut self.con);
                self.cat = 0;
            }
            if self.clen == 0 {
                self.ended = true;
            } else {
                d = self.chunk[self.cat] & 3;
                on = self.con;
                self.cat += 1;
                self.symbols += 1;
            }
        }
        if self.ended {
            self.tail += 1;
            if self.tail > SPAN + 1 {
                self.finished = true;
            }
        }
        self.re.copy_within(1.., 0);
        self.im.copy_within(1.., 0);
        self.on.copy_within(1.., 0);
        let (re, im) = match self.kind {
            Kind::C4fm => (if on { LEVEL[d as usize] } else { 0.0 }, 0.0),
            Kind::Hdqpsk => {
                self.quarter = (self.quarter + LEVEL[d as usize] as i32).rem_euclid(8);
                if on {
                    self.sincos(self.quarter as f64 / 8.0)
                } else {
                    (0.0, 0.0)
                }
            }
        };
        self.re[TAPS - 1] = re;
        self.im[TAPS - 1] = im;
        self.on[TAPS - 1] = on;
    }

    /// n samples, I and Q interleaved: how many (fewer: the end).
    pub fn render(&mut self, src: &mut dyn Syms, out: &mut [f32], n: usize) -> usize {
        for k in 0..n {
            while self.mu >= 1.0 {
                self.mu -= 1.0;
                self.shift(src);
            }
            if self.finished {
                return k;
            }
            let x = self.mu * PH as f64;
            let p = (x as usize).min(PH - 1);
            let f = (x - p as f64) as f32;
            let (g0, g1) = (&self.pulse.g[p], &self.pulse.g[p + 1]);
            let (mut yr, mut yi) = (0f32, 0f32);
            for j in 0..TAPS {
                let w = g0[j] + f * (g1[j] - g0[j]);
                yr += w * self.re[j];
                yi += w * self.im[j];
            }
            let (i, q) = match self.kind {
                Kind::C4fm => {
                    // 600 Hz a symbol level; the envelope from the on flags about the center
                    self.dev = 600.0 * yr;
                    self.phase += self.rad_per_hz * 600.0 * yr as f64;
                    if self.phase > PI {
                        self.phase -= 2.0 * PI;
                    } else if self.phase < -PI {
                        self.phase += 2.0 * PI;
                    }
                    let a = self.on[SPAN - 1] as u8 as f32;
                    let b = self.on[SPAN] as u8 as f32;
                    let env = a + self.mu as f32 * (b - a);
                    let (c, s) = self.sincos(self.phase / (2.0 * PI));
                    (c * env, s * env)
                }
                Kind::Hdqpsk => (yr * self.scale, yi * self.scale),
            };
            let m = i * i + q * q;
            if m > self.peak {
                self.peak = m;
            }
            out[2 * k] = i;
            out[2 * k + 1] = q;
            self.mu += self.step;
        }
        n
    }
}

fn floor(x: f64) -> f64 {
    let i = x as i64 as f64;
    if i > x {
        i - 1.0
    } else {
        i
    }
}

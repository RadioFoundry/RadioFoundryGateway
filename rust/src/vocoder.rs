// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The network vocoder's client (docs/spec/fw/tier3.md 3.23.7): phone calls' AMBE+2 frames to and from PCM by a
//! vocoder elsewhere, never here. Vocoder is the interface (frames in, PCM out and back); Ambe3000 is its one
//! transport: a network vocoder server that speaks DVSI's AMBE-3000 packet protocol over UDP, one packet a datagram,
//! as the AMBE-3000R manual has the packets (start byte 0x61, length, type, fields, the parity field).
//!
//! Channel frames are DMR's: rate index 33 (3600 bps: 2450 voice, 1150 FEC), the 72-bit air frame of a 20 ms frame
//! as the voice burst carries it (FEC, interleave and scrambling in place), passed straight through. Speech is 160
//! samples a frame, 8000 a second, signed 16-bit big-endian.

pub const PORT: u16 = 2460;
/// DVSI's rate index for DMR's AMBE+2 with its FEC.
pub const RATE_DMR: u8 = 33;
pub const FRAME_BYTES: usize = 9;
pub const FRAME_BITS: u8 = 72;
pub const SAMPLES: usize = 160;

/// What a vocoder's answer gave.
#[derive(Clone, Copy, PartialEq, Debug)]
#[allow(clippy::large_enum_variant)] // one at a time, on the stack: no box
pub enum Out {
    None,
    /// A frame decoded.
    Pcm([i16; SAMPLES]),
    /// A frame encoded.
    Bits([u8; FRAME_BYTES]),
}

/// A vocoder: frames in, PCM out and back. Requests go out through send; answers come back through rx, in the order
/// asked, each direction's on its own.
pub trait Vocoder {
    /// It answers: frames sent now are coded.
    fn up(&self) -> bool;
    /// Its own traffic: probes, its configuration, noticing it's gone.
    fn tick(&mut self, now: i64, send: &mut dyn FnMut(&[u8]));
    /// A new call: both directions from a clean state.
    fn reset(&mut self, now: i64, send: &mut dyn FnMut(&[u8]));
    /// False: not sent (the vocoder isn't up), so no answer comes for it.
    fn encode(&mut self, pcm: &[i16; SAMPLES], now: i64, send: &mut dyn FnMut(&[u8])) -> bool;
    fn decode(&mut self, bits: &[u8; FRAME_BYTES], now: i64, send: &mut dyn FnMut(&[u8]));
    /// An answer; send for what it asks next (the configuration after a probe's answer).
    fn rx(&mut self, d: &[u8], now: i64, send: &mut dyn FnMut(&[u8])) -> Out;
}

// ── the AMBE-3000 packet protocol ─────────────────────────────────────────────

pub const START: u8 = 0x61;
pub const TYPE_CONTROL: u8 = 0x00;
pub const TYPE_CHANNEL: u8 = 0x01;
pub const TYPE_SPEECH: u8 = 0x02;
// fields
pub const F_SPEECHD: u8 = 0x00;
pub const F_CHAND: u8 = 0x01;
pub const F_RATET: u8 = 0x09;
pub const F_INIT: u8 = 0x0B;
pub const F_PARITY: u8 = 0x2F;
pub const F_PRODID: u8 = 0x30;
pub const F_VERSTRING: u8 = 0x31;
pub const F_READY: u8 = 0x39;
pub const INIT_BOTH: u8 = 0x03; // the encoder (bit 0) and the decoder (bit 1)

/// A packet of type ty with fields, the parity field appended: into out, its length.
pub fn packet(ty: u8, fields: &[&[u8]], out: &mut [u8]) -> usize {
    let n: usize = fields.iter().map(|f| f.len()).sum::<usize>() + 2;
    out[0] = START;
    out[1..3].copy_from_slice(&(n as u16).to_be_bytes());
    out[3] = ty;
    let mut k = 4;
    for f in fields {
        out[k..k + f.len()].copy_from_slice(f);
        k += f.len();
    }
    out[k] = F_PARITY;
    out[k + 1] = out[1..=k].iter().fold(0, |a, &b| a ^ b);
    k + 2
}

/// A packet's type and fields (the parity field checked and taken off when it's there). None: not a whole packet, or
/// its parity wrong.
pub fn parse(d: &[u8]) -> Option<(u8, &[u8])> {
    if d.len() < 4 || d[0] != START {
        return None;
    }
    let n = usize::from(u16::from_be_bytes([d[1], d[2]]));
    let d = d.get(..4 + n)?;
    let body = &d[4..];
    if body.len() >= 2 && body[body.len() - 2] == F_PARITY {
        let x = d[1..d.len() - 1].iter().fold(0, |a, &b| a ^ b);
        if x != d[d.len() - 1] {
            return None;
        }
        return Some((d[3], &body[..body.len() - 2]));
    }
    Some((d[3], body))
}

const S_DOWN: u8 = 0; // probing (PRODID)
const S_CONFIG: u8 = 1; // the rate and init sent
const S_UP: u8 = 2;

const PROBE_MS: i64 = 2000;
const IDLE_PROBE_MS: i64 = 10_000;
const ANSWER_MS: i64 = 3000; // a request unanswered this long: the vocoder is gone

/// The AMBE-3000 packet protocol's client, over UDP (the caller's socket, connected to host:port).
pub struct Ambe3000 {
    state: u8,
    next_ms: i64,
    owed: u32,     // requests unanswered
    owed_ms: i64,  // since when
    checking: bool, // up, an answer not come in ANSWER_MS: a probe asks whether it's still there
    last_rx_ms: i64,
    pub prodid: [u8; 16],
    pub errors: u32, // answers it couldn't take: bad parity, a field refused
    pub lost: u32,   // times it went down
}

impl Default for Ambe3000 {
    fn default() -> Self {
        Self::new()
    }
}

impl Ambe3000 {
    pub fn new() -> Self {
        Ambe3000 {
            state: S_DOWN,
            next_ms: 0,
            owed: 0,
            owed_ms: 0,
            checking: false,
            last_rx_ms: 0,
            prodid: [0; 16],
            errors: 0,
            lost: 0,
        }
    }

    fn ask(&mut self, now: i64, d: &[u8], send: &mut dyn FnMut(&[u8])) {
        if self.owed == 0 {
            self.owed_ms = now;
        }
        self.owed += 1;
        send(d);
    }

    fn probe(&mut self, now: i64, send: &mut dyn FnMut(&[u8])) {
        let mut b = [0u8; 8];
        let n = packet(TYPE_CONTROL, &[&[F_PRODID]], &mut b);
        self.ask(now, &b[..n], send);
    }

    fn configure(&mut self, now: i64, send: &mut dyn FnMut(&[u8])) {
        let mut b = [0u8; 12];
        let n = packet(TYPE_CONTROL, &[&[F_RATET, RATE_DMR], &[F_INIT, INIT_BOTH]], &mut b);
        self.ask(now, &b[..n], send);
        self.state = S_CONFIG;
    }

    /// A control packet's answer: each field's status 0, PRODID's text kept.
    fn control(&mut self, f: &[u8], now: i64, send: &mut dyn FnMut(&[u8])) {
        let mut i = 0;
        let mut ok = true;
        let mut prodid = false;
        while i < f.len() {
            match f[i] {
                F_PRODID | F_VERSTRING => {
                    let s = &f[i + 1..];
                    let e = s.iter().position(|&c| c == 0).unwrap_or(s.len());
                    if f[i] == F_PRODID {
                        let k = e.min(self.prodid.len() - 1);
                        self.prodid = [0; 16];
                        self.prodid[..k].copy_from_slice(&s[..k]);
                        prodid = true;
                    }
                    i += 2 + e;
                }
                F_READY => i += 1,
                _ => {
                    ok &= f.get(i + 1) == Some(&0);
                    i += 2;
                }
            }
        }
        if !ok {
            self.errors += 1;
            self.state = S_DOWN;
            self.next_ms = now + PROBE_MS;
        } else if self.state == S_DOWN && prodid {
            self.configure(now, send);
        } else if self.state == S_CONFIG && !prodid {
            self.state = S_UP;
            self.next_ms = now + IDLE_PROBE_MS;
        }
    }
}

impl Vocoder for Ambe3000 {
    fn up(&self) -> bool {
        self.state == S_UP
    }

    fn tick(&mut self, now: i64, send: &mut dyn FnMut(&[u8])) {
        if self.owed > 0 && now - self.owed_ms > ANSWER_MS {
            self.owed = 0;
            if self.state == S_UP && !self.checking {
                // an answer lost on UDP leaves one owed for good: a probe tells that from a vocoder gone
                self.checking = true;
                self.probe(now, send);
                return;
            }
            if self.state == S_UP {
                self.lost += 1;
            }
            self.state = S_DOWN;
            self.checking = false;
            self.next_ms = now;
        }
        if self.owed == 0 && now >= self.next_ms {
            match self.state {
                S_UP if now - self.last_rx_ms < IDLE_PROBE_MS => self.next_ms = self.last_rx_ms + IDLE_PROBE_MS,
                S_CONFIG => self.state = S_DOWN,
                _ => {
                    self.probe(now, send);
                    self.next_ms = now + if self.state == S_UP { IDLE_PROBE_MS } else { PROBE_MS };
                }
            }
        }
    }

    fn reset(&mut self, now: i64, send: &mut dyn FnMut(&[u8])) {
        if self.state == S_UP {
            // the rate again too: a server may have forgotten a client gone quiet
            let mut b = [0u8; 12];
            let n = packet(TYPE_CONTROL, &[&[F_RATET, RATE_DMR], &[F_INIT, INIT_BOTH]], &mut b);
            self.ask(now, &b[..n], send);
        }
    }

    fn encode(&mut self, pcm: &[i16; SAMPLES], now: i64, send: &mut dyn FnMut(&[u8])) -> bool {
        if self.state != S_UP {
            return false;
        }
        let mut s = [0u8; 2 + 2 * SAMPLES];
        s[0] = F_SPEECHD;
        s[1] = SAMPLES as u8;
        for (i, v) in pcm.iter().enumerate() {
            s[2 + 2 * i..4 + 2 * i].copy_from_slice(&v.to_be_bytes());
        }
        let mut b = [0u8; 8 + 2 + 2 * SAMPLES];
        let n = packet(TYPE_SPEECH, &[&s], &mut b);
        self.ask(now, &b[..n], send);
        true
    }

    fn decode(&mut self, bits: &[u8; FRAME_BYTES], now: i64, send: &mut dyn FnMut(&[u8])) {
        if self.state != S_UP {
            return;
        }
        let mut c = [0u8; 2 + FRAME_BYTES];
        c[0] = F_CHAND;
        c[1] = FRAME_BITS;
        c[2..].copy_from_slice(bits);
        let mut b = [0u8; 8 + 2 + FRAME_BYTES];
        let n = packet(TYPE_CHANNEL, &[&c], &mut b);
        self.ask(now, &b[..n], send);
    }

    fn rx(&mut self, d: &[u8], now: i64, send: &mut dyn FnMut(&[u8])) -> Out {
        let Some((ty, f)) = parse(d) else {
            self.errors += 1;
            return Out::None;
        };
        self.owed = self.owed.saturating_sub(1);
        self.owed_ms = now;
        self.last_rx_ms = now;
        self.checking = false;
        match ty {
            TYPE_CONTROL => {
                self.control(f, now, send);
                Out::None
            }
            TYPE_SPEECH if f.len() >= 2 + 2 * SAMPLES && f[0] == F_SPEECHD && usize::from(f[1]) == SAMPLES => {
                Out::Pcm(core::array::from_fn(|i| i16::from_be_bytes([f[2 + 2 * i], f[3 + 2 * i]])))
            }
            TYPE_CHANNEL if f.len() >= 2 + FRAME_BYTES && f[0] == F_CHAND && f[1] == FRAME_BITS => {
                Out::Bits(core::array::from_fn(|i| f[2 + i]))
            }
            _ => {
                self.errors += 1;
                Out::None
            }
        }
    }
}

#[cfg(test)]
pub mod tests {
    use super::*;
    use std::vec::Vec;

    /// A fake vocoder: answers as the packet protocol has it. Speech becomes the frame given; a frame becomes the
    /// PCM given. None: it says nothing.
    pub fn fake(req: &[u8], bits: [u8; FRAME_BYTES], pcm: i16) -> Option<Vec<u8>> {
        let (ty, f) = parse(req)?;
        let mut b = [0u8; 400];
        let n = match ty {
            TYPE_CONTROL if f == [F_PRODID] => packet(TYPE_CONTROL, &[&[F_PRODID], b"AMBE3000R\0"], &mut b),
            TYPE_CONTROL => {
                let mut st = Vec::new();
                for p in f.chunks(2) {
                    st.extend_from_slice(&[p[0], 0]);
                }
                packet(TYPE_CONTROL, &[&st], &mut b)
            }
            TYPE_SPEECH => {
                let mut c = std::vec![F_CHAND, FRAME_BITS];
                c.extend_from_slice(&bits);
                packet(TYPE_CHANNEL, &[&c], &mut b)
            }
            TYPE_CHANNEL => {
                let mut s = std::vec![F_SPEECHD, SAMPLES as u8];
                for _ in 0..SAMPLES {
                    s.extend_from_slice(&pcm.to_be_bytes());
                }
                packet(TYPE_SPEECH, &[&s], &mut b)
            }
            _ => return None,
        };
        Some(b[..n].to_vec())
    }

    fn sent(v: &mut Vec<Vec<u8>>) -> impl FnMut(&[u8]) + '_ {
        |d| v.push(d.to_vec())
    }

    #[test]
    fn packets_as_the_manual_has_them() {
        let mut b = [0u8; 16];
        let n = packet(TYPE_CONTROL, &[&[F_PRODID]], &mut b);
        assert_eq!(&b[..n], &[0x61, 0x00, 0x03, 0x00, 0x30, 0x2F, 0x03 ^ 0x30 ^ 0x2F]);
        let n = packet(TYPE_CONTROL, &[&[F_RATET, 33], &[F_INIT, 3]], &mut b);
        assert_eq!(&b[..n - 1], &[0x61, 0x00, 0x06, 0x00, 0x09, 33, 0x0B, 0x03, 0x2F]);
        assert_eq!(parse(&b[..n]), Some((TYPE_CONTROL, &[0x09, 33, 0x0B, 0x03][..])));
        b[5] ^= 1;
        assert_eq!(parse(&b[..n]), None, "parity");
        // without the parity field (a server that turned it off) still taken
        assert_eq!(parse(&[0x61, 0x00, 0x02, 0x00, 0x09, 0x00]), Some((0, &[0x09, 0x00][..])));
        assert_eq!(parse(&[0x61, 0x00, 0x09, 0x00, 0x09]), None, "cut short");
    }

    #[test]
    fn against_a_fake_vocoder() {
        let bits = [0xA5, 1, 2, 3, 4, 5, 6, 7, 0x80];
        let mut v = Ambe3000::new();
        let mut out = Vec::new();
        v.tick(0, &mut sent(&mut out));
        assert_eq!(out.len(), 1, "a probe");
        // the probe's answer: then the rate and init; their answer: up
        let mut t = 10;
        for _ in 0..2 {
            let req = out.remove(0);
            let ans = fake(&req, bits, 0).unwrap();
            assert_eq!(v.rx(&ans, t, &mut sent(&mut out)), Out::None);
            t += 10;
        }
        assert!(out.is_empty() && v.up());
        assert_eq!(z(&v.prodid), b"AMBE3000R");
        let pcm = [1000i16; SAMPLES];
        v.encode(&pcm, t, &mut sent(&mut out));
        let req = out.remove(0);
        assert_eq!(req.len(), 4 + 2 + 320 + 2);
        assert_eq!(&req[..6], &[0x61, 0x01, 0x44, 0x02, 0x00, 0xA0]);
        assert_eq!(&req[6..8], &[0x03, 0xE8], "big-endian samples");
        assert_eq!(req[326], 0x2F);
        assert_eq!(req[327], req[1..327].iter().fold(0, |a, &b| a ^ b));
        assert_eq!(v.rx(&fake(&req, bits, 0).unwrap(), t, &mut sent(&mut out)), Out::Bits(bits));
        v.decode(&bits, t, &mut sent(&mut out));
        let req = out.remove(0);
        assert_eq!(&req[..6], &[0x61, 0x00, 0x0D, 0x01, 0x01, 0x48]);
        assert_eq!(&req[6..15], &bits);
        assert_eq!(req[15], 0x2F);
        assert_eq!(req[16], req[1..16].iter().fold(0, |a, &b| a ^ b), "parity: LENGTH through 0x2F");
        assert_eq!(req.len(), 17);
        assert_eq!(v.rx(&fake(&req, bits, -7).unwrap(), t, &mut sent(&mut out)), Out::Pcm([-7; SAMPLES]));
        // a new call: the rate and init again
        v.reset(t, &mut sent(&mut out));
        let x = 0x06 ^ 0x09 ^ 0x21 ^ 0x0B ^ 0x03 ^ 0x2F;
        assert_eq!(out.remove(0), [0x61, 0x00, 0x06, 0x00, 0x09, 0x21, 0x0B, 0x03, 0x2F, x]);
        v.rx(&[0x61, 0x00, 0x04, 0x00, F_RATET, 0x00, F_INIT, 0x00], t, &mut sent(&mut out));
        assert!(v.up());
        // one answer lost (UDP), then nothing more to code: a probe, answered, and it stays up
        assert!(v.encode(&pcm, t, &mut sent(&mut out)));
        out.clear();
        v.tick(t + 3500, &mut sent(&mut out));
        assert!(v.up() && v.lost == 0, "one answer missing isn't a vocoder gone");
        let probe = out.remove(0);
        assert_eq!(parse(&probe).map(|p| p.1.to_vec()), Some(std::vec![F_PRODID]));
        v.rx(&fake(&probe, bits, 0).unwrap(), t + 3510, &mut sent(&mut out));
        v.tick(t + 7500, &mut sent(&mut out));
        assert!(v.up() && v.lost == 0);
        // it stops answering, the probe too: down, then probing again
        let t = t + 7600;
        out.clear();
        assert!(v.encode(&pcm, t, &mut sent(&mut out)));
        out.clear();
        v.tick(t + 3500, &mut sent(&mut out));
        assert!(v.up(), "a probe first");
        out.clear();
        v.tick(t + 7000, &mut sent(&mut out));
        assert!(!v.up());
        assert_eq!(v.lost, 1);
        assert_eq!(parse(&out[0]).map(|p| p.1.to_vec()), Some(std::vec![F_PRODID]));
        out.clear();
        assert!(!v.encode(&pcm, t + 7100, &mut sent(&mut out)));
        assert!(out.is_empty(), "nothing coded while it's down");
    }

    #[test]
    fn refused_settings_keep_it_down() {
        let mut v = Ambe3000::new();
        let mut out = Vec::new();
        v.tick(0, &mut sent(&mut out));
        let ans = fake(&out.remove(0), [0; 9], 0).unwrap();
        v.rx(&ans, 1, &mut sent(&mut out));
        let req = out.remove(0);
        assert_eq!(parse(&req).unwrap().1, &[F_RATET, RATE_DMR, F_INIT, INIT_BOTH]);
        v.rx(&[0x61, 0x00, 0x04, 0x00, F_RATET, 0x01, F_INIT, 0x00], 2, &mut sent(&mut out));
        assert!(!v.up());
        assert_eq!(v.errors, 1);
    }

    fn z(s: &[u8]) -> &[u8] {
        &s[..s.iter().position(|&c| c == 0).unwrap_or(s.len())]
    }
}

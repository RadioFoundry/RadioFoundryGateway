// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A phone call's line (docs/spec/fw/tier3.md 3.23): the SIP user agent, the call's RTP and the network vocoder,
//! between the controller's phone calls (EV_PHONE, rdof_t3_phone_*) and their payload channels' voice. Up to
//! `max_calls` calls at once, each in its own slot k: the SIP UA's call k, its RTP port, its vocoder session (a socket
//! of its own) and its buffers. A child module of t3unit: its sockets are the application's (rdof_t3unit_io_t udp,
//! rdof_t3unit_phone_rx).
//!
//! The two directions run apart, each all the time: the MS's voice (io_uplink) through the vocoder to RTP, and the
//! line's RTP through the vocoder to the channel's outbound (rdof_t3rf_net). Half duplex comes from the radio layer
//! alone (an MS heard on the channel takes its outbound), so a duplex call is the grant and the channel's slots, not
//! a change here.

use super::*;
use crate::ffi::{RDOF_DT_VOICE, RDOF_DT_VOICE_LC_HEADER, RDOF_DT_VOICE_SYNC};
use crate::g711;
use crate::layer2::rdof_voice_burst;
use crate::sip::{self, Addr, Ev, Media, Ua, W};
use crate::vocoder::{Ambe3000, Out as VOut, Vocoder, FRAME_BYTES, SAMPLES};

// the application's sockets (rdof_t3unit_io_t udp, rdof_t3unit_phone_rx, RDOF_T3PHONE_SOCK_*): SIP, then each
// call's RTP, RTCP and vocoder
pub const SOCK_SIP: c_int = 0;
pub const CALLS: usize = sip::CALLS;
pub const SOCKS: c_int = 1 + 3 * CALLS as c_int;

const fn sock_rtp(k: usize) -> c_int {
    1 + 3 * k as c_int
}

const fn sock_rtcp(k: usize) -> c_int {
    2 + 3 * k as c_int
}

const fn sock_voc(k: usize) -> c_int {
    3 + 3 * k as c_int
}

/// rdof_t3phone_cfg_t: the line's settings (the tier3 app's "phone", rdof_t3cfg_phone). Text NUL-padded; the
/// addresses (IPv4, host order) the application's, resolved.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct PhoneCfg {
    pub on: bool,
    pub codec: u8,    // the RTP payload type offered first: 0 PCMU, 8 PCMA
    pub vox_dbfs: i8, // with vox: the line's level that keys the channel
    pub calls: u8,    // calls at once, 1 to CALLS
    pub port: u16,         // the SIP server's
    pub sip_port: u16,     // ours
    pub rtp_port: u16,     // ours: the first call's (RTCP the next), each call after it two more
    pub vocoder_port: u16, // the vocoder's
    pub register_s: u32,
    pub ms: u32, // a call from the line names no MS: this one; 0, the caller dials one (DTMF, then #)
    pub server_ip: u32,
    pub vocoder_ip: u32,
    pub local_ip: u32,
    pub server: [u8; 64],
    pub domain: [u8; 64],
    pub user: [u8; 32],
    pub auth_user: [u8; 32],
    pub password: [u8; 64],
    pub vocoder: [u8; 64],
    pub vox: bool, // the line keys the channel only while it talks (vox_dbfs); off: the call's outbound runs throughout
}

impl Default for PhoneCfg {
    fn default() -> Self {
        PhoneCfg {
            on: false,
            codec: 0,
            vox_dbfs: -50,
            calls: 1,
            port: 5060,
            sip_port: 5060,
            rtp_port: 40000,
            vocoder_port: crate::vocoder::PORT,
            register_s: 300,
            ms: 0,
            server_ip: 0,
            vocoder_ip: 0,
            local_ip: 0,
            server: [0; 64],
            domain: [0; 64],
            user: [0; 32],
            auth_user: [0; 32],
            password: [0; 64],
            vocoder: [0; 64],
            vox: false,
        }
    }
}

const PCM: usize = 4000; // half a second each way
const PREBUFFER: usize = 3 * SAMPLES; // a burst's worth before RTP carries the MS's voice
const VOX_HANG_MS: i64 = 800;
const OVERDIAL_MS: i64 = 20_000; // a caller with no MS named dials one within this
const DIGIT_GAP_MS: i64 = 4000; // or this long after the last digit
const RTCP_EVERY_MS: i64 = 5000;
const FRAMES: usize = 12;
const LOUD: usize = 64;
const LOUD_AGE_MS: i64 = 1000; // a frame's answer not come in this long: lost

#[derive(Clone, Copy)]
struct Pcm {
    b: [i16; PCM],
    r: usize,
    n: usize,
}

impl Pcm {
    const fn new() -> Self {
        Pcm { b: [0; PCM], r: 0, n: 0 }
    }

    fn push(&mut self, s: &[i16]) {
        for &v in s {
            if self.n == PCM {
                self.r = (self.r + 1) % PCM; // full: the oldest goes
                self.n -= 1;
            }
            self.b[(self.r + self.n) % PCM] = v;
            self.n += 1;
        }
    }

    fn pop(&mut self, out: &mut [i16; SAMPLES]) -> bool {
        if self.n < SAMPLES {
            return false;
        }
        for o in out.iter_mut() {
            *o = self.b[self.r];
            self.r = (self.r + 1) % PCM;
        }
        self.n -= SAMPLES;
        true
    }
}

#[derive(Clone, Copy, Default)]
struct Call {
    on: bool,
    r: u32, // the controller's ref
    ms: u32,
    ch: c_int, // its payload channel, -1 until granted
    outbound: bool,
    answered: bool, // SIP's: 200 sent or taken
    overdial: bool, // a call from the line waiting for the MS's number
    digits: [u8; 9], // an MS's ID has 8 at most: a 9th makes it no ID (overdial_digit)
    nd: usize,
    digit_ms: i64,
    deadline_ms: i64,
    media: Media,
    dtmf_ts: u32,
    dtmf_seen: bool,
    cli: [u8; 32], // a call from the line: its caller's number (the From user part), NUL-padded
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct LineCounts {
    pub calls_out: u32,
    pub calls_in: u32,
    pub refused: u32,
    pub rtp_in: u32,
    pub rtp_out: u32,
    pub frames_up: u32,   // the MS's, decoded
    pub frames_down: u32, // the line's, coded and sent on the channel
    pub dropped: u32,     // the line's frames the channel didn't take (the MS talking)
}

/// A call's audio both ways, counted for the line at its end: where a one-way call loses its audio.
#[derive(Clone, Copy, Default)]
struct PerCall {
    rtp_in: u32,     // RTP packets from the far end
    rtp_from: Addr,  // the first one's source (the SDP's address unless NAT is in the way)
    line_frames: u32, // 20 ms frames of the line's audio
    loud: u32,       // of them, over vox_dbfs (with its hang)
    coded: u32,      // coded by the vocoder
    down: u32,       // sent on the channel
    held: u32,       // not: the MS had the channel
    up: u32,         // the MS's frames decoded
    rtp_out: u32,    // RTP packets to the far end
}

/// A call's slot: the SIP UA's call k, with its own RTP, vocoder session and buffers.
struct Leg {
    call: Call,
    voc: Ambe3000,
    up: Pcm,
    down: Pcm,
    up_started: bool,
    bits: [[u8; FRAME_BYTES]; FRAMES],
    nbits: usize,
    loud: [(bool, i64); LOUD], // each frame sent to be coded: whether the line was talking, when (in order)
    loud_r: usize,
    loud_n: usize,
    pc: PerCall, // this call's audio, for its end's log line
    vox_until: i64,
    talk: bool, // a talkspurt on the channel's outbound
    burst_n: c_int,
    rtp_seq: u16,
    rtp_ts: u32,
    ssrc: u32,
    rtp_next: i64,
    marker: bool,
    rtcp_next: i64,
}

impl Leg {
    fn new() -> Self {
        Leg {
            call: Call { ch: -1, ..Default::default() },
            voc: Ambe3000::new(),
            up: Pcm::new(),
            down: Pcm::new(),
            up_started: false,
            bits: [[0; FRAME_BYTES]; FRAMES],
            nbits: 0,
            loud: [(false, 0); LOUD],
            loud_r: 0,
            loud_n: 0,
            pc: PerCall::default(),
            vox_until: 0,
            talk: false,
            burst_n: 0,
            rtp_seq: 0,
            rtp_ts: 0,
            ssrc: 0,
            rtp_next: 0,
            marker: false,
            rtcp_next: 0,
        }
    }
}

pub struct Line {
    pub on: bool,
    cfg: PhoneCfg,
    ua: Ua,
    ready: bool,
    vox_thr: i64, // the mean square that's talking; 0: no VOX, every frame goes out
    public: Addr, // the address the SIP server sees, last logged
    legs: [Leg; CALLS],
    pub n: LineCounts,
}

impl Line {
    pub fn new() -> Self {
        Line {
            on: false,
            cfg: PhoneCfg::default(),
            ua: Ua::new(sip::Account::default(), 1),
            ready: false,
            vox_thr: 0,
            public: Addr::default(),
            legs: core::array::from_fn(|_| Leg::new()),
            n: LineCounts::default(),
        }
    }
}

impl Default for Line {
    fn default() -> Self {
        Self::new()
    }
}

unsafe fn line(u: *mut Unit) -> *mut Line {
    addr_of_mut!((*u).phone)
}

unsafe fn leg(u: *mut Unit, k: usize) -> *mut Leg {
    addr_of_mut!((*u).phone.legs[k])
}

/// The calls the line takes at once.
unsafe fn calls(u: *mut Unit) -> usize {
    usize::from((*line(u)).cfg.calls.clamp(1, CALLS as u8))
}

unsafe fn udp(u: *mut Unit, sock: c_int, a: Addr, d: &[u8]) {
    if let Some(f) = (*u).io.udp {
        f((*u).io.ctx, sock, a.ip, a.port, d.as_ptr(), d.len());
    }
}

unsafe fn voc_addr(u: *mut Unit) -> Addr {
    let l = line(u);
    Addr { ip: (*l).cfg.vocoder_ip, port: (*l).cfg.vocoder_port }
}

fn say(o: &mut Out, s: &[u8]) {
    o.bytes(b"tier3: phone: ");
    o.bytes(s);
}

/// The mean square of a frame that's -dbfs below full scale.
fn vox_threshold(dbfs: i8) -> i64 {
    let mut v = 32768.0f64 * 32768.0;
    for _ in 0..(-i32::from(dbfs)).clamp(0, 120) {
        v *= 0.794_328_234_724_281_5; // 10^-0.1
    }
    v as i64
}

/// The MS ID a dial string names (1 to 16776415, 361-4 table A.8's MS range). None: anything else.
/// A digit the caller dialed for the MS: kept while there's room. One past an ID's 8 fills the last place, and the
/// ones after it change nothing: the number stays too long, so # hangs up rather than ringing its first 8.
fn overdial_digit(digits: &mut [u8; 9], nd: &mut usize, d: u8) {
    if *nd < digits.len() {
        digits[*nd] = b'0' + d;
        *nd += 1;
    }
}

fn ms_of(s: &[u8]) -> Option<u32> {
    if s.is_empty() || s.len() > 8 || !s.iter().all(u8::is_ascii_digit) {
        return None;
    }
    let v = s.iter().fold(0u32, |a, &c| a * 10 + u32::from(c - b'0'));
    (1..=0xFF_FCDF).contains(&v).then_some(v)
}

/// The three AMBE+2 frames of a voice burst (its 216 voice bits, the middle 48 left out).
fn frames_of(b: &[u8; 33]) -> [[u8; FRAME_BYTES]; 3] {
    let bit = |v: usize| {
        let k = if v < 108 { v } else { v + 48 };
        b[k / 8] >> (7 - k % 8) & 1
    };
    core::array::from_fn(|f| core::array::from_fn(|i| (0..8).fold(0u8, |a, j| a << 1 | bit(72 * f + 8 * i + j))))
}

/// A voice burst of three frames (the radio layer fills in its middle).
fn burst_of(f: &[[u8; FRAME_BYTES]; 3]) -> [u8; 33] {
    let v: [u8; 216] = core::array::from_fn(|k| f[k / 72][k % 72 / 8] >> (7 - k % 8) & 1);
    let mut out = [0u8; 33];
    rdof_voice_burst(&v, &[0; 48], &mut out);
    out
}

/// A SIP refusal's reason as the controller's (WHY_*).
fn why_of_code(code: u16) -> u8 {
    match code {
        486 | 600 => t3::WHY_BUSY,
        404 | 410 | 484 | 604 => t3::WHY_NOT_FOUND,
        408 | 480 | 487 => t3::WHY_NO_ANSWER,
        488 | 415 | 501 => t3::WHY_NOT_SUPPORTED,
        500..=599 => t3::WHY_CONGESTION,
        _ => t3::WHY_REFUSED,
    }
}

/// The controller's refusal (WHY_*) as SIP's.
fn code_of_why(why: u8) -> u16 {
    match why {
        t3::WHY_BUSY => 486,
        t3::WHY_REFUSED => 603,
        t3::WHY_NOT_SUPPORTED | t3::WHY_CONGESTION => 503,
        _ => 480,
    }
}

/// Starts the line: false when it's off or its addresses unknown.
pub unsafe fn start(u: *mut Unit, c: &PhoneCfg) -> bool {
    let l = line(u);
    if !c.on || c.server_ip == 0 || c.vocoder_ip == 0 {
        return false;
    }
    let mut a = sip::Account {
        server: Addr { ip: c.server_ip, port: c.port },
        local: Addr { ip: c.local_ip, port: c.sip_port },
        rtp_port: c.rtp_port,
        expires_s: c.register_s,
        pt: c.codec,
        ..Default::default()
    };
    a.domain = if c.domain[0] != 0 { c.domain } else { c.server };
    let domain = a.domain;
    a.user = c.user;
    a.auth_user = c.auth_user;
    a.password = c.password;
    a.calls = c.calls.clamp(1, CALLS as u8);
    let seed = rnd(u);
    ptr::write(l, Line::new());
    // not ready until it registers again: the site refuses a dial up front meanwhile
    t3::rdof_t3_phone_ready((*u).site, 0);
    (*l).ua = Ua::new(a, seed);
    (*l).cfg = *c;
    (*l).cfg.calls = a.calls;
    (*l).vox_thr = if c.vox { vox_threshold(c.vox_dbfs) } else { 0 };
    for k in 0..CALLS {
        (*leg(u, k)).ssrc = rnd(u);
    }
    (*l).on = true;
    log(u, |o| {
        say(o, b"line ");
        o.bytes(sip::z(&c.user));
        o.bytes(b"@");
        o.bytes(sip::z(&domain));
        o.bytes(b", vocoder ");
        o.bytes(sip::z(&c.vocoder));
        if a.calls > 1 {
            o.bytes(b", ");
            o.int(i64::from(a.calls), 0);
            o.bytes(b" calls at once");
        }
    });
    true
}

/// No call in hand.
pub unsafe fn idle(u: *mut Unit) -> bool {
    (0..CALLS).all(|k| !(*leg(u, k)).call.on)
}

/// The line stopped (the application closed its sockets): its calls end at the site too, and the site refuses
/// phone calls up front until it starts again.
pub unsafe fn stop(u: *mut Unit) {
    let l = line(u);
    if !(*l).on {
        return;
    }
    for k in 0..CALLS {
        drop_call(u, k);
    }
    (*l).on = false;
    (*l).ready = false;
    t3::rdof_t3_phone_ready((*u).site, 0);
}

/// Leg k's call, if any, ended here and at the site: a leg taken for a new call while it still holds one (a UA
/// event lost) would otherwise leave the old call's channel open until its call timer.
unsafe fn drop_call(u: *mut Unit, k: usize) {
    let c = (*leg(u, k)).call;
    if c.on {
        end_call(u, k);
        if c.r != 0 {
            t3::rdof_t3_phone_end((*u).site, c.r, (*u).now_ms);
        }
    }
}

/// Whether the line can take calls now: registered and the vocoder answering (the first call's session: the server
/// is the same for every call's).
unsafe fn ready_check(u: *mut Unit) {
    let l = line(u);
    let r = (*l).ua.registered() && (*leg(u, 0)).voc.up();
    if r != (*l).ready {
        (*l).ready = r;
        t3::rdof_t3_phone_ready((*u).site, if r { calls(u) as u8 } else { 0 });
        let (reg, voc) = ((*l).ua.registered(), (*leg(u, 0)).voc.up());
        if !r {
            // the controller says the line is down; this says why
            log(u, |o| say(o, if !reg { b"not registered" } else if !voc { b"no vocoder" } else { b"" }));
        }
    }
}

unsafe fn sip_out(u: *mut Unit) -> impl FnMut(Addr, &[u8]) {
    move |a, d| udp(u, SOCK_SIP, a, d)
}

unsafe fn voc_out(u: *mut Unit, k: usize) -> impl FnMut(&[u8]) {
    let a = voc_addr(u);
    move |d| udp(u, sock_voc(k), a, d)
}

/// Call k's end here: RTCP BYE, the channel's talkspurt ended, the buffers emptied.
unsafe fn end_call(u: *mut Unit, k: usize) {
    let l = leg(u, k);
    let c = (*l).call;
    if c.on && c.media.addr.ip != 0 {
        let (p, m) = ((*l).pc, c.media.addr);
        log(u, |o| {
            say(o, b"call audio: line to MS ");
            o.int(i64::from(c.ms), 0);
            o.bytes(b": ");
            o.int(i64::from(p.rtp_in), 0);
            o.bytes(b" RTP in from ");
            ip_port(o, p.rtp_from);
            o.bytes(b" (SDP ");
            ip_port(o, m);
            o.bytes(b"), ");
            o.int(i64::from(p.line_frames), 0);
            o.bytes(b" frames, ");
            o.int(i64::from(p.loud), 0);
            o.bytes(b" over the VOX, ");
            o.int(i64::from(p.coded), 0);
            o.bytes(b" coded, ");
            o.int(i64::from(p.down), 0);
            o.bytes(b" sent, ");
            o.int(i64::from(p.held), 0);
            o.bytes(b" held; MS to line: ");
            o.int(i64::from(p.up), 0);
            o.bytes(b" decoded, ");
            o.int(i64::from(p.rtp_out), 0);
            o.bytes(b" RTP out");
        });
    }
    if c.on && c.media.addr.ip != 0 {
        let mut b = [0u8; 8];
        b[0] = 0x81; // V 2, one SSRC
        b[1] = 203; // BYE (RFC 3550 6.6)
        b[2..4].copy_from_slice(&1u16.to_be_bytes());
        b[4..8].copy_from_slice(&(*l).ssrc.to_be_bytes());
        udp(u, sock_rtcp(k), Addr { ip: c.media.addr.ip, port: c.media.addr.port.wrapping_add(1) }, &b);
    }
    if (*l).talk && c.ch >= 0 {
        rdof_t3rf_net_end(rf(u), c.ch);
    }
    (*l).talk = false;
    (*l).call = Call { ch: -1, ..Default::default() };
    (*l).up = Pcm::new();
    (*l).down = Pcm::new();
    (*l).up_started = false;
    (*l).nbits = 0;
    (*l).loud_n = 0;
}

/// The call in hand for the controller's ref r.
unsafe fn leg_of_ref(u: *mut Unit, r: u32) -> Option<usize> {
    (0..CALLS).find(|&k| (*leg(u, k)).call.on && (*leg(u, k)).call.r == r)
}


fn ip_port(o: &mut Out, a: Addr) {
    for (i, sh) in [24, 16, 8, 0].into_iter().enumerate() {
        if i > 0 {
            o.bytes(b".");
        }
        o.int(i64::from((a.ip >> sh) & 0xFF), 0);
    }
    o.bytes(b":");
    o.int(i64::from(a.port), 0);
}

/// Call k's RTP starts (answered either way): its vocoder session from a clean state.
unsafe fn media_on(u: *mut Unit, k: usize, m: Media) {
    let l = leg(u, k);
    (*l).call.media = m;
    (*l).rtp_next = (*u).now_ms;
    (*l).rtcp_next = (*u).now_ms + RTCP_EVERY_MS;
    (*l).marker = true;
    (*l).voc.reset((*u).now_ms, &mut voc_out(u, k));
    (*l).loud_n = 0;
    (*l).pc = PerCall::default();
}

/// The controller's news of a phone call (EV_PHONE).
pub unsafe fn event(u: *mut Unit, e: &Event) {
    let l = line(u);
    if !(*l).on {
        return;
    }
    let now = (*u).now_ms;
    if e.op == t3::PH_DIAL {
        let digits = cstr(&e.text);
        let mut id = W::new();
        id.digits(e.src);
        let k = if (*l).ready { (*l).ua.invite(digits, id.bytes(), &mut sip_out(u)) } else { None };
        let Some(k) = k else {
            // down, or every call it takes in hand
            (*l).n.refused += 1;
            let why = if (*l).ready { t3::WHY_BUSY } else { t3::WHY_CONGESTION };
            t3::rdof_t3_phone_progress((*u).site, e.r#ref, t3::LINE_REJECTED, why, now);
            return;
        };
        drop_call(u, k); // the UA's slot free and ours not: the old call's gone
        (*leg(u, k)).call = Call { on: true, r: e.r#ref, ms: e.src, ch: -1, outbound: true, ..Default::default() };
        (*l).n.calls_out += 1;
        log(u, |o| {
            say(o, b"INVITE to ");
            o.bytes(digits);
        });
        return;
    }
    let Some(k) = leg_of_ref(u, e.r#ref) else { return };
    let g = leg(u, k);
    match e.op {
        t3::PH_ALERTING => (*l).ua.ring(k, &mut sip_out(u)),
        t3::PH_CONNECT => {
            (*g).call.ch = c_int::from(e.ch);
            // the outbound the line's from answer to clear (a quiet line as silence); the MS's voice only goes up
            rdof_t3rf_gw(rf(u), (*g).call.ch, true);
            if !(*g).call.answered {
                // a call from the line: answered now the MS is on its channel
                match (*l).ua.answer(k, &mut sip_out(u)) {
                    Some(m) => {
                        (*g).call.answered = true;
                        media_on(u, k, m);
                    }
                    None => {
                        end_call(u, k);
                        t3::rdof_t3_phone_end((*u).site, e.r#ref, now);
                        return;
                    }
                }
            }
            log(u, |o| {
                say(o, b"call ");
                o.int(i64::from(e.src), 0);
                o.bytes(b" -> ");
                o.int(i64::from(e.dst), 0);
                o.bytes(b" on ch ");
                o.int(i64::from(e.ch), 0);
            });
        }
        t3::PH_FAILED | t3::PH_CANCEL | t3::PH_END => {
            if e.op == t3::PH_FAILED && !(*g).call.outbound && !(*g).call.answered {
                (*l).ua.reject(k, code_of_why(e.why), &mut sip_out(u));
            } else {
                (*l).ua.hangup(k, &mut sip_out(u));
            }
            log(u, |o| {
                say(o, if e.op == t3::PH_END { b"call ended" } else { b"call not made (" });
                if e.op != t3::PH_END {
                    o.bytes(b"reason 0x");
                    hex(o, u32::from(e.reason), 2);
                    o.bytes(b")");
                }
            });
            end_call(u, k);
        }
        _ => {}
    }
}

/// Call k, from the line: the MS it's for, or the caller asked for one.
unsafe fn incoming(u: *mut Unit, k: usize, to: &[u8], uri: &[u8], from: &[u8]) {
    let l = line(u);
    let now = (*u).now_ms;
    let own = sip::z(&(*l).cfg.user);
    let ms = [sip::z(to), sip::z(uri)].into_iter().filter(|s| *s != own).find_map(ms_of);
    let ms = ms.or(((*l).cfg.ms != 0).then_some((*l).cfg.ms));
    (*l).n.calls_in += 1;
    if !(*l).ready {
        (*l).ua.reject(k, 503, &mut sip_out(u));
        return;
    }
    drop_call(u, k); // the UA's slot free and ours not: the old call's gone
    let g = leg(u, k);
    (*g).call = Call { on: true, ch: -1, ..Default::default() };
    let mut cli = [0u8; 32];
    let n = from.len().min(31);
    cli[..n].copy_from_slice(&from[..n]);
    (*g).call.cli = cli;
    match ms {
        Some(ms) => {
            (*g).call.ms = ms;
            cli_to(u, k, ms);
            (*g).call.r = t3::rdof_t3_phone_call((*u).site, ms, now);
            (*l).ua.ring(k, &mut sip_out(u));
            log(u, |o| {
                say(o, b"INVITE from ");
                o.bytes(sip::z(from));
                o.bytes(b" for MS ");
                o.int(i64::from(ms), 0);
            });
        }
        None => {
            // no MS named: answered, the caller dials one (RFC 4733 events), then #
            match (*l).ua.answer(k, &mut sip_out(u)) {
                Some(m) => {
                    (*g).call.answered = true;
                    (*g).call.overdial = true;
                    (*g).call.deadline_ms = now + OVERDIAL_MS;
                    media_on(u, k, m);
                    log(u, |o| {
                        say(o, b"INVITE from ");
                        o.bytes(sip::z(from));
                        o.bytes(b": no MS named, waiting for the caller to dial one");
                    });
                }
                None => end_call(u, k),
            }
        }
    }
}

/// Call k's caller's number to the MS ahead of the line's call (table 6.33), when it's digits.
unsafe fn cli_to(u: *mut Unit, k: usize, ms: u32) {
    let cli = sip::z(&(*leg(u, k)).call.cli);
    t3::rdof_t3_phone_cli((*u).site, ms, cli.as_ptr(), cli.len(), (*u).now_ms);
}

/// Call k's caller dialed the MS's number.
unsafe fn overdialed(u: *mut Unit, k: usize) {
    let g = leg(u, k);
    let c = (*g).call;
    (*g).call.overdial = false;
    match ms_of(&c.digits[..c.nd]) {
        Some(ms) => {
            (*g).call.ms = ms;
            cli_to(u, k, ms);
            (*g).call.r = t3::rdof_t3_phone_call((*u).site, ms, (*u).now_ms);
            log(u, |o| {
                say(o, b"the caller dialed ");
                o.int(i64::from(ms), 0);
            });
        }
        None => {
            (*line(u)).ua.hangup(k, &mut sip_out(u));
            end_call(u, k);
        }
    }
}

unsafe fn sip_events(u: *mut Unit) {
    let l = line(u);
    let now = (*u).now_ms;
    while let Some(ev) = (*l).ua.next_ev() {
        match ev {
            Ev::Registered(r) => log(u, |o| say(o, if r { b"registered" } else { b"registration lost" })),
            Ev::Incoming { c, to, uri, from } => incoming(u, c, &to, &uri, &from),
            Ev::Ringing(k) if (*leg(u, k)).call.on => {
                t3::rdof_t3_phone_progress((*u).site, (*leg(u, k)).call.r, t3::LINE_RINGING, 0, now);
            }
            Ev::Answered(k, m) if (*leg(u, k)).call.on => {
                (*leg(u, k)).call.answered = true;
                media_on(u, k, m);
                log(u, |o| say(o, b"answered"));
                t3::rdof_t3_phone_progress((*u).site, (*leg(u, k)).call.r, t3::LINE_ANSWERED, 0, now);
            }
            Ev::Refused(code) => log(u, |o| {
                say(o, b"the server refused the registration: ");
                o.int(i64::from(code), 0);
                if code == 403 {
                    o.bytes(b" (the password, or the account's allowed addresses)");
                }
            }),
            Ev::Failed(k, code) if (*leg(u, k)).call.on => {
                let r = (*leg(u, k)).call.r;
                log(u, |o| {
                    say(o, b"the line refused the call: ");
                    o.int(i64::from(code), 0);
                });
                end_call(u, k);
                t3::rdof_t3_phone_progress((*u).site, r, t3::LINE_REJECTED, why_of_code(code), now);
            }
            Ev::Media(k, m) if (*leg(u, k)).call.on => {
                (*leg(u, k)).call.media = m;
                log(u, |o| {
                    say(o, b"the far end's audio moved to ");
                    ip_port(o, m.addr);
                });
            }
            Ev::Ended(k) if (*leg(u, k)).call.on => {
                let r = (*leg(u, k)).call.r;
                log(u, |o| say(o, b"the line hung up"));
                end_call(u, k);
                if r != 0 {
                    t3::rdof_t3_phone_end((*u).site, r, now);
                }
            }
            _ => {}
        }
    }
    let p = (*l).ua.public().unwrap_or_default();
    if p != (*l).public {
        (*l).public = p;
        log(u, |o| {
            if p.ip == 0 {
                say(o, b"no NAT between the site and the server");
            } else {
                say(o, b"behind NAT: the server sees ");
                ip_port(o, p);
                o.bytes(b"; that address goes in the Contact and the SDP");
            }
        });
    }
    ready_check(u);
}

// ── audio ──

/// An MS's voice on a call's channel (io_uplink): to that call's vocoder session.
pub unsafe fn uplink(u: *mut Unit, ch: c_int, f: &RdofFrame) {
    if !(*line(u)).on || (f.dt != RDOF_DT_VOICE_SYNC && f.dt != RDOF_DT_VOICE) {
        return;
    }
    let Some(k) = (0..CALLS).find(|&k| (*leg(u, k)).call.on && (*leg(u, k)).call.ch == ch) else { return };
    let l = leg(u, k);
    if !(*l).call.answered {
        return;
    }
    for fr in frames_of(&f.burst) {
        (*l).voc.decode(&fr, (*u).now_ms, &mut voc_out(u, k));
    }
}

/// The line's coded frames onto the channel: an LC header first in each talkspurt (from PSTNI to the MS).
unsafe fn feed(u: *mut Unit, k: usize) {
    let l = leg(u, k);
    let c = (*l).call;
    while (*l).nbits >= 3 {
        let f3: [[u8; FRAME_BYTES]; 3] = core::array::from_fn(|i| (*l).bits[i]);
        (*l).bits.copy_within(3.., 0);
        (*l).nbits -= 3;
        if c.ch < 0 {
            continue;
        }
        rdof_t3rf_gw(rf(u), c.ch, true); // whichever came first, the channel's open or the call's connect
        if !(*l).talk {
            let mut h: RdofFrame = core::mem::zeroed();
            h.dt = RDOF_DT_VOICE_LC_HEADER;
            h.has_addr = true;
            h.src = crate::t3pdu::PSTNI;
            h.dst = c.ms;
            h.new_stream = true;
            if !rdof_t3rf_net(rf(u), c.ch, &h) {
                (*line(u)).n.dropped += 3;
                (*l).pc.held += 3;
                continue; // the MS is talking: the line waits its turn
            }
            (*l).talk = true;
            (*l).burst_n = 0;
        }
        let mut b: RdofFrame = core::mem::zeroed();
        b.dt = if (*l).burst_n == 0 { RDOF_DT_VOICE_SYNC } else { RDOF_DT_VOICE };
        b.n = (*l).burst_n;
        b.burst = burst_of(&f3);
        b.has_addr = true;
        b.src = crate::t3pdu::PSTNI;
        b.dst = c.ms;
        if rdof_t3rf_net(rf(u), c.ch, &b) {
            (*line(u)).n.frames_down += 3;
            (*l).pc.down += 3;
            (*l).burst_n = ((*l).burst_n + 1) % 6;
        } else {
            (*line(u)).n.dropped += 3;
            (*l).pc.held += 3;
            (*l).talk = false; // the MS took the channel: a new talkspurt after it
        }
    }
}

/// A frame of the line's audio: VOX'd and coded.
unsafe fn line_frame(u: *mut Unit, k: usize, pcm: &[i16; SAMPLES]) {
    let l = leg(u, k);
    let now = (*u).now_ms;
    let ms: i64 = pcm.iter().map(|&s| i64::from(s) * i64::from(s)).sum::<i64>() / SAMPLES as i64;
    if ms >= (*line(u)).vox_thr {
        (*l).vox_until = now + VOX_HANG_MS;
    }
    (*l).pc.line_frames += 1;
    if now < (*l).vox_until {
        (*l).pc.loud += 1;
    }
    loud_age(l, now);
    if (*l).loud_n == LOUD {
        return; // the vocoder's behind: this frame dropped
    }
    if (*l).voc.encode(pcm, now, &mut voc_out(u, k)) {
        let i = ((*l).loud_r + (*l).loud_n) % LOUD;
        (*l).loud[i] = (now < (*l).vox_until, now);
        (*l).loud_n += 1;
    }
}

/// Frames sent to be coded LOUD_AGE_MS ago or more: their answers were lost (UDP), and those to come are later ones'.
unsafe fn loud_age(l: *mut Leg, now: i64) {
    while (*l).loud_n > 0 && now - (*l).loud[(*l).loud_r].1 >= LOUD_AGE_MS {
        (*l).loud_r = ((*l).loud_r + 1) % LOUD;
        (*l).loud_n -= 1;
    }
}

/// A frame coded: onto the channel while the line talks; its talkspurt ended when it stops.
unsafe fn line_bits(u: *mut Unit, k: usize, bits: &[u8; FRAME_BYTES]) {
    let l = leg(u, k);
    loud_age(l, (*u).now_ms);
    if (*l).loud_n == 0 {
        return;
    }
    (*l).pc.coded += 1;
    let loud = (*l).loud[(*l).loud_r].0;
    (*l).loud_r = ((*l).loud_r + 1) % LOUD;
    (*l).loud_n -= 1;
    if loud {
        if (*l).nbits < FRAMES {
            (*l).bits[(*l).nbits] = *bits;
            (*l).nbits += 1;
        }
        feed(u, k);
    } else if (*l).talk {
        (*l).nbits = 0;
        (*l).talk = false;
        rdof_t3rf_net_end(rf(u), (*l).call.ch);
    }
}

/// An RTP packet from the line (RFC 3550 5.1): G.711 to the vocoder, telephone events (RFC 4733) for the overdial.
unsafe fn rtp_in(u: *mut Unit, k: usize, from: Addr, d: &[u8]) {
    let l = leg(u, k);
    let c = (*l).call;
    if !c.on || c.media.addr.ip == 0 || d.len() < 12 || d[0] >> 6 != 2 {
        return;
    }
    if from.ip != c.media.addr.ip && from.ip != (*line(u)).ua.acct.server.ip {
        return; // not the far end's (its SDP's address, or the server's relaying it)
    }
    let mut off = 12 + 4 * usize::from(d[0] & 0x0F);
    if d[0] & 0x10 != 0 && d.len() >= off + 4 {
        off += 4 + 4 * usize::from(u16::from_be_bytes([d[off + 2], d[off + 3]]));
    }
    let mut end = d.len();
    if d[0] & 0x20 != 0 {
        end = end.saturating_sub(usize::from(d[end - 1]));
    }
    if off >= end {
        return;
    }
    let (pt, p) = (d[1] & 0x7F, &d[off..end]);
    let ts = u32::from_be_bytes([d[4], d[5], d[6], d[7]]);
    (*line(u)).n.rtp_in += 1;
    if (*l).pc.rtp_in == 0 {
        (*l).pc.rtp_from = from;
    }
    (*l).pc.rtp_in += 1;
    if pt == c.media.pt && c.ch >= 0 && !c.overdial {
        let mut s = [0i16; 1024];
        let n = p.len().min(s.len());
        g711::decode(pt, &p[..n], &mut s[..n]);
        (*l).down.push(&s[..n]);
        let mut f = [0i16; SAMPLES];
        while (*l).down.pop(&mut f) {
            line_frame(u, k, &f);
        }
    } else if pt == c.media.dtmf_pt && c.media.dtmf_pt != 0 && p.len() >= 4 {
        if c.dtmf_seen && ts == c.dtmf_ts {
            return; // the same event again (its updates, its end's repeats)
        }
        (*l).call.dtmf_ts = ts;
        (*l).call.dtmf_seen = true;
        if !c.overdial {
            return;
        }
        match p[0] {
            0..=9 => {
                overdial_digit(&mut (*l).call.digits, &mut (*l).call.nd, p[0]);
                (*l).call.digit_ms = (*u).now_ms;
            }
            10 => (*l).call.nd = 0, // *: start again
            11 => overdialed(u, k),    // #
            _ => {}
        }
    }
}

/// RTP to the line every 20 ms: the MS's voice once a burst of it is in hand, else silence.
unsafe fn rtp_out(u: *mut Unit, k: usize) {
    let l = leg(u, k);
    let c = (*l).call;
    let now = (*u).now_ms;
    if !c.on || c.media.addr.ip == 0 {
        return;
    }
    if now - (*l).rtp_next > 200 {
        (*l).rtp_next = now; // stalled: no catching up
    }
    while now >= (*l).rtp_next {
        (*l).rtp_next += 20;
        if !(*l).up_started && (*l).up.n >= PREBUFFER {
            (*l).up_started = true;
        }
        let mut pcm = [0i16; SAMPLES];
        if (*l).up_started && !(*l).up.pop(&mut pcm) {
            (*l).up_started = false;
        }
        let mut b = [0u8; 12 + SAMPLES];
        b[0] = 0x80;
        b[1] = c.media.pt | if (*l).marker { 0x80 } else { 0 };
        b[2..4].copy_from_slice(&(*l).rtp_seq.to_be_bytes());
        b[4..8].copy_from_slice(&(*l).rtp_ts.to_be_bytes());
        b[8..12].copy_from_slice(&(*l).ssrc.to_be_bytes());
        g711::encode(c.media.pt, &pcm, &mut b[12..]);
        udp(u, sock_rtp(k), c.media.addr, &b);
        (*l).marker = false;
        (*l).rtp_seq = (*l).rtp_seq.wrapping_add(1);
        (*l).rtp_ts = (*l).rtp_ts.wrapping_add(SAMPLES as u32);
        (*line(u)).n.rtp_out += 1;
        (*l).pc.rtp_out += 1;
    }
    if now >= (*l).rtcp_next {
        // a sender report (RFC 3550 6.4.1)
        (*l).rtcp_next = now + RTCP_EVERY_MS;
        let ntp_s = (now / 1000 + 2_208_988_800) as u32;
        let ntp_f = (((now % 1000) << 32) / 1000) as u32;
        let mut b = [0u8; 28];
        b[0] = 0x80;
        b[1] = 200;
        b[2..4].copy_from_slice(&6u16.to_be_bytes());
        b[4..8].copy_from_slice(&(*l).ssrc.to_be_bytes());
        b[8..12].copy_from_slice(&ntp_s.to_be_bytes());
        b[12..16].copy_from_slice(&ntp_f.to_be_bytes());
        b[16..20].copy_from_slice(&(*l).rtp_ts.to_be_bytes());
        b[20..24].copy_from_slice(&(*line(u)).n.rtp_out.to_be_bytes());
        b[24..28].copy_from_slice(&((*line(u)).n.rtp_out.wrapping_mul(SAMPLES as u32)).to_be_bytes());
        udp(u, sock_rtcp(k), Addr { ip: c.media.addr.ip, port: c.media.addr.port.wrapping_add(1) }, &b);
    }
}

/// A datagram on one of the line's sockets.
pub unsafe fn rx(u: *mut Unit, sock: c_int, from: Addr, d: &[u8]) {
    let l = line(u);
    if !(*l).on || !(0..SOCKS).contains(&sock) {
        return;
    }
    let now = (*u).now_ms;
    if sock == SOCK_SIP {
        let n = (*l).ua.strangers;
        (*l).ua.rx(d, from, now, &mut sip_out(u));
        if (*l).ua.strangers != n && n % 100 == 0 {
            log(u, |o| {
                say(o, b"SIP from ");
                ip_port(o, from);
                o.bytes(b", not the server: dropped (");
                o.int(i64::from(n + 1), 0);
                o.bytes(b" so far)");
            });
        }
        sip_events(u);
        drain(u);
        return;
    }
    let k = (sock as usize - 1) / 3;
    if sock == sock_rtp(k) {
        rtp_in(u, k, from, d);
    } else if sock == sock_voc(k) && from == voc_addr(u) {
        // only the vocoder's: another host's coded bits would go on the air, its control answer take the line down
        let g = leg(u, k);
        match (*g).voc.rx(d, now, &mut voc_out(u, k)) {
            VOut::Pcm(p) => {
                (*g).up.push(&p);
                (*l).n.frames_up += 1;
                (*g).pc.up += 1;
            }
            VOut::Bits(b) => line_bits(u, k, &b),
            VOut::None => {}
        }
        ready_check(u);
    } // RTCP: not read
    drain(u);
}

/// Timers: SIP's, the vocoder sessions', RTP's pace, the overdial's.
pub unsafe fn tick(u: *mut Unit) {
    let l = line(u);
    if !(*l).on {
        return;
    }
    let now = (*u).now_ms;
    (*l).ua.tick(now, &mut sip_out(u));
    sip_events(u);
    for k in 0..calls(u) {
        // its channel no longer the call's (its PH_END lost with the site's event queue full): ended here too, so
        // neither its voice nor the line's goes on the next call there
        let c = (*leg(u, k)).call;
        if c.on && c.ch >= 0 && t3::rdof_t3_phone_on((*u).site, c.ch) != c.r {
            (*l).ua.hangup(k, &mut sip_out(u));
            log(u, |o| say(o, b"call ended (its channel cleared)"));
            end_call(u, k);
        }
    }
    for k in 0..calls(u) {
        let g = leg(u, k);
        let was = (*g).voc.up();
        (*g).voc.tick(now, &mut voc_out(u, k));
        if k == 0 && was && !(*g).voc.up() {
            log(u, |o| say(o, b"the vocoder stopped answering"));
        }
    }
    ready_check(u);
    for k in 0..calls(u) {
        let g = leg(u, k);
        let c = (*g).call;
        if c.on && c.overdial && (now >= c.deadline_ms || (c.nd > 0 && now - c.digit_ms >= DIGIT_GAP_MS)) {
            overdialed(u, k);
        }
        rtp_out(u, k);
        if (*l).vox_thr > 0 && (*g).talk && now >= (*g).vox_until && (*g).loud_n == 0 && (*g).call.ch >= 0 {
            (*g).talk = false; // the line went quiet with nothing coming back from the vocoder
            rdof_t3rf_net_end(rf(u), (*g).call.ch);
        }
    }
    drain(u);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bursts_both_ways() {
        let f: [[u8; 9]; 3] = core::array::from_fn(|i| core::array::from_fn(|j| (17 * i + 5 * j) as u8 ^ 0xA5));
        let b = burst_of(&f);
        assert_eq!(frames_of(&b), f);
    }

    #[test]
    fn dial_strings_and_codes() {
        assert_eq!(ms_of(b"1001"), Some(1001));
        assert_eq!(ms_of(b"16776415"), Some(0xFF_FCDF));
        assert_eq!((ms_of(b"16776416"), ms_of(b"0"), ms_of(b"12a"), ms_of(b"")), (None, None, None, None));
        // dialed by events: 9 digits or more aren't an ID, never their first 8
        for (dialed, want) in [(&b"1001"[..], Some(1001)), (b"12345678", Some(12_345_678)), (b"123456789", None)] {
            for more in [&b""[..], b"0123"] {
                let (mut d, mut n) = ([0u8; 9], 0);
                for &c in dialed.iter().chain(if dialed.len() > 8 { more } else { b"" }) {
                    overdial_digit(&mut d, &mut n, c - b'0');
                }
                assert_eq!(ms_of(&d[..n]), want, "{}", core::str::from_utf8(dialed).unwrap());
            }
        }
        let whys = (why_of_code(486), why_of_code(404), why_of_code(503));
        assert_eq!(whys, (t3::WHY_BUSY, t3::WHY_NOT_FOUND, t3::WHY_CONGESTION));
        assert_eq!((code_of_why(t3::WHY_BUSY), code_of_why(t3::WHY_NOT_FOUND)), (486, 480));
        assert!(vox_threshold(-50) > 0 && vox_threshold(-50) < vox_threshold(-40));
        assert_eq!(vox_threshold(0), 1 << 30);
    }
}

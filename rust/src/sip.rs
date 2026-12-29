// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! A minimal SIP user agent (RFC 3261) for a trunked site's phone calls (docs/spec/fw/tier3.md 3.23): one account on
//! one server over UDP, one call at a time. It registers (REGISTER, digest authentication, RFC 2617 / RFC 8760's
//! MD5), places calls (INVITE, ACK, CANCEL, BYE) and takes them (100, 180, 200 or a refusal, BYE, CANCEL), with an
//! SDP offer or answer (RFC 4566, RFC 3264) of G.711 mu-law and A-law and RFC 4733 telephone events. Every request
//! goes to the server (an outbound proxy: no DNS SRV, no Route sets); responses go back where the request came
//! from (RFC 3581 rport style). Sans-IO: datagrams in through rx, out through a callback; events through next_ev.

// ── MD5 (RFC 1321) ────────────────────────────────────────────────────────────

const S: [u32; 64] = [
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15,
    21,
];

const K: [u32; 64] = [
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8,
    0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
    0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87,
    0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039,
    0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
    0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
    0xeb86d391,
];

struct Md5 {
    h: [u32; 4],
    block: [u8; 64],
    n: usize,
    len: u64,
}

impl Md5 {
    fn new() -> Self {
        Md5 { h: [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476], block: [0; 64], n: 0, len: 0 }
    }

    fn round(&mut self) {
        let b = &self.block;
        let m: [u32; 16] = core::array::from_fn(|i| {
            u32::from_le_bytes([b[4 * i], b[4 * i + 1], b[4 * i + 2], b[4 * i + 3]])
        });
        let [mut a, mut b, mut c, mut d] = self.h;
        for i in 0..64 {
            let (f, g) = match i / 16 {
                0 => ((b & c) | (!b & d), i),
                1 => ((d & b) | (!d & c), (5 * i + 1) % 16),
                2 => (b ^ c ^ d, (3 * i + 5) % 16),
                _ => (c ^ (b | !d), (7 * i) % 16),
            };
            let t = d;
            d = c;
            c = b;
            b = b.wrapping_add(a.wrapping_add(f).wrapping_add(K[i]).wrapping_add(m[g]).rotate_left(S[i]));
            a = t;
        }
        for (h, v) in self.h.iter_mut().zip([a, b, c, d]) {
            *h = h.wrapping_add(v);
        }
    }

    fn put(&mut self, d: &[u8]) {
        for &x in d {
            self.block[self.n] = x;
            self.n += 1;
            if self.n == 64 {
                self.round();
                self.n = 0;
            }
        }
        self.len += d.len() as u64;
    }

    fn done(mut self) -> [u8; 16] {
        let bits = self.len.wrapping_mul(8);
        self.put(&[0x80]);
        while self.n != 56 {
            self.put(&[0]);
        }
        self.put(&bits.to_le_bytes());
        let mut o = [0u8; 16];
        for (i, h) in self.h.iter().enumerate() {
            o[4 * i..4 * i + 4].copy_from_slice(&h.to_le_bytes());
        }
        o
    }
}

/// MD5 of the parts one after another, as lowercase hex.
pub fn md5_hex(parts: &[&[u8]]) -> [u8; 32] {
    let mut m = Md5::new();
    parts.iter().for_each(|p| m.put(p));
    let d = m.done();
    let mut o = [0u8; 32];
    for (i, b) in d.iter().enumerate() {
        o[2 * i] = HEX[usize::from(b >> 4)];
        o[2 * i + 1] = HEX[usize::from(b & 15)];
    }
    o
}

const HEX: &[u8; 16] = b"0123456789abcdef";

/// The digest response (RFC 2617 3.2.2.1): with qop auth, nc and cnonce in it; without, the RFC 2069 form.
pub fn digest(
    user: &[u8],
    realm: &[u8],
    pass: &[u8],
    method: &[u8],
    uri: &[u8],
    nonce: &[u8],
    qop: Option<(&[u8], &[u8])>,
) -> [u8; 32] {
    let ha1 = md5_hex(&[user, b":", realm, b":", pass]);
    let ha2 = md5_hex(&[method, b":", uri]);
    match qop {
        Some((nc, cnonce)) => md5_hex(&[&ha1, b":", nonce, b":", nc, b":", cnonce, b":auth:", &ha2]),
        None => md5_hex(&[&ha1, b":", nonce, b":", &ha2]),
    }
}

// ── messages ──────────────────────────────────────────────────────────────────

/// The largest message sent or taken (RFC 3261 18.1.1: UDP stays under the path's MTU).
pub const MSG_MAX: usize = 1500;
/// An INVITE taken: its Vias, Record-Routes, From, Call-ID and CSeq, as its responses carry them (the INVITE itself
/// can be longer than a message we send: a long SDP, headers of its own).
const HEAD_MAX: usize = 1024;

/// An IPv4 address (host order) and port.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Addr {
    pub ip: u32,
    pub port: u16,
}

/// A parsed message; text borrowed from the datagram.
pub struct Msg<'a> {
    pub method: &'a [u8], // empty: a response
    pub uri: &'a [u8],
    pub code: u16,
    head: &'a [u8],
    pub body: &'a [u8],
}

fn trim(mut s: &[u8]) -> &[u8] {
    while let [b' ' | b'\t', r @ ..] = s {
        s = r;
    }
    while let [r @ .., b' ' | b'\t' | b'\r'] = s {
        s = r;
    }
    s
}

fn find(s: &[u8], pat: &[u8]) -> Option<usize> {
    s.windows(pat.len()).position(|w| w == pat)
}

fn num(s: &[u8]) -> Option<u32> {
    let s = trim(s);
    if s.is_empty() || s.len() > 9 || !s.iter().all(u8::is_ascii_digit) {
        return None;
    }
    Some(s.iter().fold(0, |v, &c| v * 10 + u32::from(c - b'0')))
}

/// Compact header forms (RFC 3261 7.3.3).
fn long_name(n: &[u8]) -> &[u8] {
    match n {
        b"v" | b"V" => b"via",
        b"f" | b"F" => b"from",
        b"t" | b"T" => b"to",
        b"i" | b"I" => b"call-id",
        b"m" | b"M" => b"contact",
        b"l" | b"L" => b"content-length",
        b"c" | b"C" => b"content-type",
        _ => n,
    }
}

impl<'a> Msg<'a> {
    pub fn parse(d: &'a [u8]) -> Option<Msg<'a>> {
        let end = find(d, b"\r\n\r\n").map(|i| (i, i + 4)).or_else(|| find(d, b"\n\n").map(|i| (i, i + 2)))?;
        let (head, mut body) = (&d[..end.0], &d[end.1..]);
        let line_end = head.iter().position(|&c| c == b'\n').unwrap_or(head.len());
        let first = trim(&head[..line_end]);
        let mut parts = first.splitn(3, |&c| c == b' ');
        let (a, b, c) = (parts.next()?, parts.next()?, parts.next().unwrap_or(b""));
        let mut m = if a == b"SIP/2.0" {
            Msg { method: b"", uri: b"", code: num(b).filter(|&v| (100..700).contains(&v))? as u16, head, body }
        } else if c == b"SIP/2.0" && !a.is_empty() {
            Msg { method: a, uri: b, code: 0, head, body }
        } else {
            return None;
        };
        if let Some(l) = m.header(b"content-length").and_then(num) {
            body = &body[..(l as usize).min(body.len())];
        }
        m.body = body;
        Some(m)
    }

    /// Each value of header name (case ignored, compact forms too), one a line.
    pub fn headers<'s>(&'s self, name: &'s [u8]) -> impl Iterator<Item = &'a [u8]> + 's {
        let head = self.head;
        head.split(|&c| c == b'\n').skip(1).filter_map(move |l| {
            let i = l.iter().position(|&c| c == b':')?;
            long_name(trim(&l[..i])).eq_ignore_ascii_case(name).then(|| trim(&l[i + 1..]))
        })
    }

    pub fn header(&self, name: &[u8]) -> Option<&'a [u8]> {
        self.headers(name).next()
    }

    /// CSeq: its number and method.
    pub fn cseq(&self) -> Option<(u32, &'a [u8])> {
        let v = self.header(b"cseq")?;
        let i = v.iter().position(|&c| c == b' ')?;
        Some((num(&v[..i])?, trim(&v[i + 1..])))
    }

    pub fn call_id(&self) -> &'a [u8] {
        self.header(b"call-id").unwrap_or(b"")
    }
}

/// A request in a dialog: its To carries a tag.
fn to_tagged(m: &Msg) -> bool {
    param(m.header(b"to").unwrap_or(b""), b"tag").is_some()
}

/// The challenge among a response's h headers that we can answer: Digest, MD5 (no algorithm, or MD5). A server
/// offering SHA-256 too lists that one first (RFC 8760), so the first header alone isn't enough.
fn md5_challenge<'a>(m: &Msg<'a>, h: &[u8]) -> Option<&'a [u8]> {
    let md5 = |c: &[u8]| param(c, b"algorithm").is_none_or(|a| a.eq_ignore_ascii_case(b"MD5"));
    m.headers(h).find(|c| c.len() > 7 && c[..7].eq_ignore_ascii_case(b"digest ") && md5(c))
}

/// A header parameter's value (";tag=x", "realm=\"x\""), quotes taken off.
pub fn param<'a>(v: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let mut i = 0;
    while i < v.len() {
        let in_angle = v[..i].iter().filter(|&&c| c == b'<').count() > v[..i].iter().filter(|&&c| c == b'>').count();
        let at = i == 0 || matches!(v[i - 1], b';' | b',' | b' ');
        if at && !in_angle && v.len() - i > name.len() && v[i..i + name.len()].eq_ignore_ascii_case(name) {
            let r = trim(&v[i + name.len()..]);
            if let [b'=', r @ ..] = r {
                let r = trim(r);
                if let [b'"', q @ ..] = r {
                    return Some(&q[..q.iter().position(|&c| c == b'"').unwrap_or(q.len())]);
                }
                return Some(&r[..r.iter().position(|&c| matches!(c, b';' | b',' | b' ')).unwrap_or(r.len())]);
            }
        }
        i += 1;
    }
    None
}

/// The URI of a name-addr ("Name" <sip:x@y>;tag=1) or addr-spec (sip:x@y;tag=1).
pub fn uri_of(v: &[u8]) -> &[u8] {
    match (v.iter().position(|&c| c == b'<'), v.iter().position(|&c| c == b'>')) {
        (Some(a), Some(b)) if b > a => &v[a + 1..b],
        _ => &v[..v.iter().position(|&c| c == b';').unwrap_or(v.len())],
    }
}

/// A sip: URI's user part (empty: none).
pub fn user_of(uri: &[u8]) -> &[u8] {
    let u = uri.strip_prefix(b"sip:").or_else(|| uri.strip_prefix(b"sips:")).or_else(|| uri.strip_prefix(b"tel:"));
    let Some(u) = u else { return b"" };
    let at = u.iter().position(|&c| c == b'@');
    let u = match at {
        Some(i) => &u[..i],
        None if uri.starts_with(b"tel:") => u,
        None => return b"",
    };
    &u[..u.iter().position(|&c| matches!(c, b';' | b':')).unwrap_or(u.len())]
}

/// A NUL-padded array's text.
pub fn z(s: &[u8]) -> &[u8] {
    &s[..s.iter().position(|&c| c == 0).unwrap_or(s.len())]
}

/// A dialog's header values (To, From, Contact, request-URIs) as kept: one longer isn't cut, which would drop its tag
/// at the end; the call is refused instead.
const HDR: usize = 256;

/// Whether s fits dst whole, with its NUL.
fn fits(dst: &[u8], s: &[u8]) -> bool {
    s.len() < dst.len()
}

fn set(dst: &mut [u8], s: &[u8]) {
    dst.fill(0);
    let n = s.len().min(dst.len() - 1);
    dst[..n].copy_from_slice(&s[..n]);
}

/// Text into a message buffer; what doesn't fit is dropped and marks it over.
pub struct W {
    pub b: [u8; MSG_MAX],
    pub n: usize,
    over: bool,
}

impl W {
    pub fn new() -> Self {
        W { b: [0; MSG_MAX], n: 0, over: false }
    }

    pub fn s(&mut self, x: &[u8]) -> &mut Self {
        if self.n + x.len() > MSG_MAX {
            self.over = true;
        } else {
            self.b[self.n..self.n + x.len()].copy_from_slice(x);
            self.n += x.len();
        }
        self
    }

    pub fn ip(&mut self, ip: u32) -> &mut Self {
        for (i, b) in ip.to_be_bytes().iter().enumerate() {
            if i > 0 {
                self.s(b".");
            }
            self.digits(u32::from(*b));
        }
        self
    }

    /// A URI's user part (RFC 3261 25.1): what it can't hold as it is, such as a dialed '#', escaped (%23).
    pub fn user(&mut self, x: &[u8]) -> &mut Self {
        for &c in x {
            if c.is_ascii_alphanumeric() || b"-_.!~*'()&=+$,;?/".contains(&c) {
                self.s(&[c]);
            } else {
                self.s(&[b'%', b"0123456789ABCDEF"[usize::from(c >> 4)], b"0123456789ABCDEF"[usize::from(c & 15)]]);
            }
        }
        self
    }

    pub fn hex(&mut self, v: u32) -> &mut Self {
        let d: [u8; 8] = core::array::from_fn(|i| HEX[(v >> (28 - 4 * i) & 15) as usize]);
        self.s(&d)
    }

    pub fn ok(&self) -> bool {
        !self.over
    }

    pub fn bytes(&self) -> &[u8] {
        &self.b[..self.n]
    }
}

impl Default for W {
    fn default() -> Self {
        Self::new()
    }
}

impl W {
    pub fn digits(&mut self, v: u32) -> &mut Self {
        let mut d = [0u8; 10];
        let mut k = d.len();
        let mut v = v;
        loop {
            k -= 1;
            d[k] = b'0' + (v % 10) as u8;
            v /= 10;
            if v == 0 {
                break;
            }
        }
        self.s(&d[k..])
    }
}

// ── SDP (RFC 4566, offer/answer RFC 3264) ─────────────────────────────────────

/// What a call's audio is: where to send it, the G.711 payload type, telephone-event's (0: none).
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Media {
    pub addr: Addr,
    pub pt: u8,
    pub dtmf_pt: u8,
}

fn parse_ip(s: &[u8]) -> Option<u32> {
    let mut v = 0u32;
    let mut n = 0;
    for p in s.split(|&c| c == b'.') {
        let x = num(p).filter(|&x| x < 256)?;
        v = v << 8 | x;
        n += 1;
    }
    (n == 4).then_some(v)
}

/// The audio a session description offers or answers: its address and port, the first of G.711's payload types it
/// lists (an answer takes the offer's order, RFC 3264 6.1), telephone-event's. None: no G.711 or no audio.
pub fn sdp_media(body: &[u8]) -> Option<Media> {
    let (mut ip, mut port, mut pts, mut dtmf) = (None, 0u16, [255u8; 16], 0u8);
    let mut audio = false;
    for l in body.split(|&c| c == b'\n') {
        let l = trim(l);
        if let Some(c) = l.strip_prefix(b"c=IN IP4 ") {
            if ip.is_none() || audio {
                ip = parse_ip(trim(&c[..c.iter().position(|&x| x == b'/').unwrap_or(c.len())]));
            }
        } else if let Some(m) = l.strip_prefix(b"m=") {
            audio = m.starts_with(b"audio ");
            if audio {
                let mut f = m.split(|&c| c == b' ').skip(1);
                port = num(f.next()?).filter(|&p| p > 0 && p < 65536)? as u16;
                f.next(); // RTP/AVP
                for (i, p) in f.filter_map(num).take(16).enumerate() {
                    pts[i] = p.min(255) as u8;
                }
            }
        } else if let Some(a) = l.strip_prefix(b"a=rtpmap:") {
            if audio && find(a, b"telephone-event/8000").is_some() {
                dtmf = num(&a[..a.iter().position(|&c| c == b' ')?])?.min(127) as u8;
            }
        }
    }
    let pt = *pts.iter().find(|&&p| p == 0 || p == 8)?;
    Some(Media { addr: Addr { ip: ip?, port }, pt, dtmf_pt: dtmf })
}

/// A session description: an offer (both G.711 types, ours first, and telephone-event 101), or an answer (pt and
/// the offer's telephone-event type when it had one).
pub fn sdp(w: &mut W, ip: u32, port: u16, session: u32, pt: u8, other_pt: Option<u8>, dtmf_pt: u8) {
    w.s(b"v=0\r\no=- ").digits(session);
    w.s(b" ").digits(session);
    w.s(b" IN IP4 ").ip(ip).s(b"\r\ns=-\r\nc=IN IP4 ").ip(ip).s(b"\r\nt=0 0\r\nm=audio ").digits(u32::from(port));
    w.s(b" RTP/AVP ").digits(u32::from(pt));
    if let Some(o) = other_pt {
        w.s(b" ").digits(u32::from(o));
    }
    if dtmf_pt != 0 {
        w.s(b" ").digits(u32::from(dtmf_pt));
    }
    for p in [Some(pt), other_pt].into_iter().flatten() {
        w.s(b"\r\na=rtpmap:").digits(u32::from(p));
        w.s(if p == 8 { b" PCMA/8000" } else { b" PCMU/8000" });
    }
    if dtmf_pt != 0 {
        w.s(b"\r\na=rtpmap:").digits(u32::from(dtmf_pt));
        w.s(b" telephone-event/8000\r\na=fmtp:").digits(u32::from(dtmf_pt));
        w.s(b" 0-15");
    }
    w.s(b"\r\na=ptime:20\r\na=sendrecv\r\n");
}

// ── the user agent ────────────────────────────────────────────────────────────

/// The account: what rdof_t3phone_cfg_t gives (NUL-padded text).
#[derive(Clone, Copy)]
pub struct Account {
    pub server: Addr,
    pub local: Addr, // ours as the server sees it (Via, Contact, SDP)
    pub rtp_port: u16, // the first call's (RTCP the next); each call after it two more
    pub expires_s: u32,
    pub pt: u8,    // the G.711 type preferred
    pub calls: u8, // calls in hand at once, 1 to CALLS: past them a new one is refused (486), placing one fails
    pub domain: [u8; 64],
    pub user: [u8; 32],
    pub auth_user: [u8; 32],
    pub password: [u8; 64],
}

impl Default for Account {
    fn default() -> Self {
        Account {
            server: Addr::default(),
            local: Addr::default(),
            rtp_port: 0,
            expires_s: 300,
            pt: 0,
            calls: 1,
            domain: [0; 64],
            user: [0; 32],
            auth_user: [0; 32],
            password: [0; 64],
        }
    }
}

/// What happened, for the application.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Ev {
    /// Registered (true), or not any more.
    Registered(bool),
    /// A call came, in slot c: the To, request-URI and From (the caller) user parts (NUL-padded). Answer with ring,
    /// answer or reject.
    Incoming { c: usize, to: [u8; 32], uri: [u8; 32], from: [u8; 32] },
    /// Call c's far end rings (180, 183).
    Ringing(usize),
    /// Call c is up: its audio.
    Answered(usize, Media),
    /// Call c, placed, won't go on: the final response's code (408: no answer from the server).
    Failed(usize, u16),
    /// The server refused the registration: its final response's code (403: the credentials, or the account's
    /// address rules). The next REGISTER waits 1 minute, doubling to 32 minutes, so a refused account doesn't trip
    /// the server's ban on repeated failures.
    Refused(u16),
    /// Call c's far end moved its audio (a re-INVITE): send it there (address 0: on hold, none either way).
    Media(usize, Media),
    /// Call c's far end hung up (BYE, or CANCEL before the answer), or its dialog failed.
    Ended(usize),
}

const T1: i64 = 500;
const T2: i64 = 4000;
const TX_FOR: i64 = 64 * T1; // RFC 3261 timer B / F

#[derive(Clone, Copy)]
struct Tx {
    on: bool,
    buf: [u8; MSG_MAX],
    len: usize,
    to: Addr,
    next: i64,
    gap: i64,
    until: i64,
    cap: i64, // T2 for non-INVITE and 2xx; INVITE keeps doubling
}

impl Default for Tx {
    fn default() -> Self {
        Tx { on: false, buf: [0; MSG_MAX], len: 0, to: Addr::default(), next: 0, gap: 0, until: 0, cap: T2 }
    }
}

// call states
const C_IDLE: u8 = 0;
const C_CALLING: u8 = 1; // INVITE sent
const C_RINGING: u8 = 2; // a provisional response came
const C_INCOMING: u8 = 3; // an INVITE taken, not answered
const C_ANSWERING: u8 = 4; // 200 sent, waiting for the ACK
const C_UP: u8 = 5;
const C_CANCELLING: u8 = 6; // CANCEL sent
const C_BYE: u8 = 7; // BYE sent
const C_REFUSED: u8 = 8; // an INVITE taken, refused: the response sent until its ACK

#[derive(Clone, Copy)]
struct Call {
    state: u8,
    call_id: [u8; 128],
    local: [u8; HDR],  // our From (UAC) or To (UAS) header value, tag included
    remote: [u8; HDR], // theirs
    target: [u8; HDR], // the request-URI for in-dialog requests: their Contact
    branch: u32,       // our INVITE's (CANCEL takes it)
    cseq: u32,         // our last request's
    inv_cseq: u32,
    head: [u8; HEAD_MAX], // the INVITE taken (UAS): the headers its responses copy (Via, Record-Route, ...)
    head_len: usize,
    invite_from: Addr,
    uri: [u8; HDR], // the request-URI we sent the INVITE to (UAC)
    offer: Media,   // theirs (UAS)
    auth_tries: u8,
    answered: bool,
    bye_after: bool, // a 200 that comes after our CANCEL: ACK then BYE
    rang: bool,      // Ev::Ringing given
    caller: [u8; 16], // our caller's own number (an MS's ID), NUL-padded: the From display name and the PAI (UAC)
    media: Media,       // the call's audio as agreed: their address, the codec, the events' type
    sess: u32,          // our SDP's session (o=): a re-INVITE's answer, unchanged, keeps it
    reinvite_ok: bool,  // our 200 to a re-INVITE goes out until its ACK
}

impl Default for Call {
    fn default() -> Self {
        Call {
            state: C_IDLE,
            call_id: [0; 128],
            local: [0; HDR],
            remote: [0; HDR],
            target: [0; HDR],
            branch: 0,
            cseq: 0,
            inv_cseq: 0,
            head: [0; HEAD_MAX],
            head_len: 0,
            invite_from: Addr::default(),
            uri: [0; HDR],
            offer: Media::default(),
            auth_tries: 0,
            answered: false,
            bye_after: false,
            rang: false,
            caller: [0; 16],
            media: Media::default(),
            sess: 0,
            reinvite_ok: false,
        }
    }
}

const EVS: usize = 8;

/// Calls in hand at most (Account::calls says how many the account takes).
pub const CALLS: usize = 4;

pub struct Ua {
    pub acct: Account,
    rng: u32,
    now: i64,
    // registration
    registered: bool,
    reg_on: bool,
    reg_next: i64,
    reg_call_id: [u8; 32],
    reg_tag: u32,
    reg_cseq: u32,
    reg_tries: u8,
    reg_refused: u8, // refusals in a row: each doubles the wait before the next REGISTER
    reg_tx: Tx,
    // the address the server sees (its Via received= and rport=, RFC 3581) when it isn't ours: behind NAT
    public: Addr,
    // the calls, each with its transaction
    calls: [Call; CALLS],
    txs: [Tx; CALLS],
    evs: [Option<Ev>; EVS],
    nev: usize,
    session: u32,
    pub strangers: u32, // messages from an address not the server's: dropped
}

/// Where a message goes: (address, bytes).
pub type Send<'a> = &'a mut dyn FnMut(Addr, &[u8]);

impl Ua {
    pub fn new(acct: Account, seed: u32) -> Self {
        let mut u = Ua {
            acct,
            rng: seed | 1,
            now: 0,
            registered: false,
            reg_on: true,
            reg_next: 0,
            reg_call_id: [0; 32],
            reg_tag: 0,
            reg_cseq: 0,
            reg_tries: 0,
            reg_refused: 0,
            reg_tx: Tx::default(),
            public: Addr::default(),
            calls: [Call::default(); CALLS],
            txs: [Tx::default(); CALLS],
            evs: [None; EVS],
            nev: 0,
            session: 0,
            strangers: 0,
        };
        let (a, b) = (u.rand(), u.rand());
        let mut w = W::new();
        w.hex(a).hex(b);
        set(&mut u.reg_call_id, w.bytes());
        u.reg_tag = u.rand();
        u.session = u.rand() & 0x3FFF_FFFF;
        u
    }

    fn rand(&mut self) -> u32 {
        // xorshift32
        let mut x = self.rng;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        self.rng = x;
        x
    }

    pub fn registered(&self) -> bool {
        self.registered
    }

    /// No call in hand.
    pub fn idle(&self) -> bool {
        self.calls.iter().all(|c| c.state == C_IDLE)
    }

    pub fn next_ev(&mut self) -> Option<Ev> {
        if self.nev == 0 {
            return None;
        }
        let e = self.evs[0];
        self.evs.copy_within(1.., 0);
        self.nev -= 1;
        e
    }

    fn ev(&mut self, e: Ev) {
        if self.nev < EVS {
            self.evs[self.nev] = Some(e);
            self.nev += 1;
        }
    }

    fn start_tx(tx: &mut Tx, w: &W, to: Addr, now: i64, invite: bool, out: Send) {
        out(to, w.bytes());
        tx.on = true;
        tx.buf[..w.n].copy_from_slice(w.bytes());
        tx.len = w.n;
        tx.to = to;
        tx.gap = T1;
        tx.next = now + T1;
        tx.until = now + TX_FOR;
        tx.cap = if invite { i64::MAX } else { T2 };
    }

    /// Retransmits; true when tx timed out.
    fn retx(tx: &mut Tx, now: i64, out: Send) -> bool {
        if !tx.on {
            return false;
        }
        if now >= tx.until {
            tx.on = false;
            return true;
        }
        if now >= tx.next {
            out(tx.to, &tx.buf[..tx.len]);
            tx.gap = (tx.gap * 2).min(tx.cap);
            tx.next = now + tx.gap;
        }
        false
    }

    fn via(&mut self, w: &mut W, branch: u32) {
        w.s(b"Via: SIP/2.0/UDP ").ip(self.acct.local.ip).s(b":").digits(u32::from(self.acct.local.port));
        w.s(b";branch=z9hG4bK").hex(branch).s(b";rport\r\n");
    }

    fn contact(&self, w: &mut W) {
        let a = self.own();
        w.s(b"Contact: <sip:").s(z(&self.acct.user)).s(b"@").ip(a.ip).s(b":");
        w.digits(u32::from(a.port));
        w.s(b">\r\n");
    }

    /// The address to give the far end: behind NAT the one the server sees, else our own.
    fn own(&self) -> Addr {
        if self.public.ip != 0 { self.public } else { self.acct.local }
    }

    /// Behind NAT: the address the server sees (from its responses' Via), or None.
    pub fn public(&self) -> Option<Addr> {
        (self.public.ip != 0).then_some(self.public)
    }

    /// A REGISTER response's Via received= and rport=: the address the server sees. Another than ours means NAT,
    /// and the Contact and SDP carry it (the RTP port taken as kept by the NAT), so a server that sends to what
    /// they say (no symmetric RTP) reaches us.
    fn learn_public(&mut self, m: &Msg) {
        let Some(v) = m.header(b"via") else { return };
        let Some(ip) = param(v, b"received").and_then(parse_ip) else { return };
        let port = param(v, b"rport").and_then(num).map_or(self.acct.local.port, |p| p as u16);
        let a = Addr { ip, port };
        self.public = if ip == self.acct.local.ip && port == self.acct.local.port { Addr::default() } else { a };
    }

    fn aor(&self, w: &mut W) {
        w.s(b"<sip:").s(z(&self.acct.user)).s(b"@").s(z(&self.acct.domain)).s(b">");
    }

    fn tail(w: &mut W, ctype: bool, body: &[u8]) {
        w.s(b"Max-Forwards: 70\r\nUser-Agent: RadioFoundry Gateway\r\n");
        if ctype {
            w.s(b"Content-Type: application/sdp\r\n");
        }
        w.s(b"Content-Length: ").digits(body.len() as u32);
        w.s(b"\r\n\r\n").s(body);
    }

    /// An Authorization (401) or Proxy-Authorization (407) header for a challenge.
    fn auth(&mut self, w: &mut W, chal: &[u8], proxy: bool, method: &[u8], uri: &[u8]) -> bool {
        let (Some(realm), Some(nonce)) = (param(chal, b"realm"), param(chal, b"nonce")) else { return false };
        if param(chal, b"algorithm").is_some_and(|a| !a.eq_ignore_ascii_case(b"MD5")) {
            return false;
        }
        let qop = param(chal, b"qop").is_some_and(|q| q.split(|&c| c == b',').any(|x| trim(x) == b"auth"));
        let mut cn = W::new();
        let r = self.rand();
        cn.hex(r);
        let user = if self.acct.auth_user[0] != 0 { z(&self.acct.auth_user) } else { z(&self.acct.user) };
        let pass = z(&self.acct.password);
        let resp = digest(user, realm, pass, method, uri, nonce, qop.then_some((&b"00000001"[..], cn.bytes())));
        w.s(if proxy { b"Proxy-Authorization" } else { b"Authorization" });
        w.s(b": Digest username=\"").s(user).s(b"\", realm=\"").s(realm).s(b"\", nonce=\"").s(nonce);
        w.s(b"\", uri=\"").s(uri).s(b"\", response=\"").s(&resp).s(b"\", algorithm=MD5");
        if qop {
            w.s(b", qop=auth, nc=00000001, cnonce=\"").s(cn.bytes()).s(b"\"");
        }
        if let Some(o) = param(chal, b"opaque") {
            w.s(b", opaque=\"").s(o).s(b"\"");
        }
        w.s(b"\r\n");
        true
    }

    // ── registration ──

    fn register(&mut self, chal: Option<(&[u8], bool)>, out: Send) -> bool {
        self.reg_cseq += 1;
        let mut w = W::new();
        let mut ruri = W::new();
        ruri.s(b"sip:").s(z(&self.acct.domain));
        w.s(b"REGISTER ").s(ruri.bytes()).s(b" SIP/2.0\r\n");
        let br = self.rand();
        self.via(&mut w, br);
        w.s(b"From: ");
        self.aor(&mut w);
        w.s(b";tag=").hex(self.reg_tag).s(b"\r\nTo: ");
        self.aor(&mut w);
        w.s(b"\r\nCall-ID: ").s(z(&self.reg_call_id)).s(b"\r\nCSeq: ").digits(self.reg_cseq);
        w.s(b" REGISTER\r\n");
        self.contact(&mut w);
        w.s(b"Expires: ").digits(self.acct.expires_s);
        w.s(b"\r\n");
        if let Some((c, proxy)) = chal {
            if !self.auth(&mut w, c, proxy, b"REGISTER", ruri.bytes()) {
                return false;
            }
        }
        Self::tail(&mut w, false, b"");
        let (now, to) = (self.now, self.acct.server);
        Self::start_tx(&mut self.reg_tx, &w, to, now, false, out);
        true
    }

    fn reg_state(&mut self, up: bool, retry_ms: i64) {
        self.reg_next = self.now + retry_ms;
        if self.registered != up {
            self.registered = up;
            self.ev(Ev::Registered(up));
        }
    }

    fn reg_response(&mut self, m: &Msg, out: Send) {
        if m.cseq().map(|c| c.0) != Some(self.reg_cseq) {
            return; // an earlier REGISTER's: its answer is in hand already
        }
        self.learn_public(m);
        if m.code < 200 {
            // provisional: the request is in hand, sent again every T2 until the final answer (17.1.2.2)
            if self.reg_tx.on {
                self.reg_tx.gap = T2;
                self.reg_tx.next = self.now + T2;
            }
            return;
        }
        self.reg_tx.on = false;
        let unregister = self.acct.expires_s == 0;
        match m.code {
            200..=299 => {
                self.reg_tries = 0;
                self.reg_refused = 0;
                let exp = m
                    .headers(b"contact")
                    .find_map(|c| param(c, b"expires").and_then(num))
                    .or_else(|| m.header(b"expires").and_then(num))
                    .unwrap_or(self.acct.expires_s)
                    .clamp(30, 86_400);
                self.reg_state(!unregister, i64::from(exp) * 500);
            }
            401 | 407 if self.reg_tries < 2 => {
                self.reg_tries += 1;
                let h: &[u8] = if m.code == 401 { b"www-authenticate" } else { b"proxy-authenticate" };
                let Some(c) = md5_challenge(m, h) else { return self.reg_state(false, 60_000) };
                let mut cb = [0u8; 512];
                let n = c.len().min(cb.len());
                cb[..n].copy_from_slice(&c[..n]);
                if !self.register(Some((&cb[..n], m.code == 407)), out) {
                    self.reg_state(false, 60_000);
                }
            }
            _ => {
                self.reg_tries = 0;
                let wait = 60_000i64 << self.reg_refused.min(5);
                self.reg_refused = self.reg_refused.saturating_add(1);
                self.ev(Ev::Refused(m.code));
                self.reg_state(false, wait);
            }
        }
    }

    /// Stops registering (expires 0 sent once).
    pub fn unregister(&mut self, out: Send) {
        if self.registered {
            self.acct.expires_s = 0;
            self.register(None, out);
        }
        self.reg_on = false;
        self.registered = false;
    }

    // ── calls ──

    fn new_tag(&mut self) -> u32 {
        self.rand()
    }

    /// The call with this Call-ID.
    fn find(&self, call_id: &[u8]) -> Option<usize> {
        (0..CALLS).find(|&c| self.calls[c].state != C_IDLE && z(&self.calls[c].call_id) == call_id)
    }

    /// A slot for a new call, while fewer than the account's calls are in hand.
    fn free_slot(&self) -> Option<usize> {
        let busy = self.calls.iter().filter(|c| c.state != C_IDLE).count();
        if busy >= usize::from(self.acct.calls.clamp(1, CALLS as u8)) {
            return None;
        }
        self.calls.iter().position(|c| c.state == C_IDLE)
    }

    /// Call c's RTP port: the account's, then every second one (RTCP the next).
    fn rtp_port(&self, c: usize) -> u16 {
        self.acct.rtp_port.wrapping_add(2 * c as u16)
    }

    /// Calls number (digits) at the server's domain for caller (an MS's ID as digits; empty: the account alone): it
    /// goes in the From's display name and a P-Asserted-Identity, which a server that trusts us shows as the caller
    /// (RFC 3325). The call's slot, or None: as many calls in hand as the account takes.
    pub fn invite(&mut self, number: &[u8], caller: &[u8], out: Send) -> Option<usize> {
        let k = self.free_slot()?;
        let mut c = Call::default();
        let mut w = W::new();
        let (a, b) = (self.rand(), self.rand());
        w.hex(a).hex(b).s(b"@").ip(self.acct.local.ip);
        set(&mut c.call_id, w.bytes());
        set(&mut c.caller, &caller[..caller.len().min(15)]);
        let mut w = W::new();
        if !caller.is_empty() {
            w.s(b"\"").s(z(&c.caller)).s(b"\" ");
        }
        self.aor(&mut w);
        let t = self.new_tag();
        w.s(b";tag=").hex(t);
        set(&mut c.local, w.bytes());
        let mut w = W::new();
        w.s(b"sip:").user(number).s(b"@").s(z(&self.acct.domain));
        set(&mut c.uri, w.bytes());
        set(&mut c.target, w.bytes());
        let mut r = W::new();
        r.s(b"<").s(w.bytes()).s(b">");
        set(&mut c.remote, r.bytes());
        c.state = C_CALLING;
        self.calls[k] = c;
        self.send_invite(k, None, out);
        Some(k)
    }

    fn send_invite(&mut self, c: usize, chal: Option<(&[u8], bool)>, out: Send) -> bool {
        self.calls[c].cseq += 1;
        self.calls[c].inv_cseq = self.calls[c].cseq;
        self.calls[c].branch = self.rand();
        let mut body = W::new();
        let other = if self.acct.pt == 8 { 0 } else { 8 };
        self.session += 1;
        self.calls[c].sess = self.session;
        sdp(&mut body, self.own().ip, self.rtp_port(c), self.session, self.acct.pt, Some(other), 101);
        let mut w = W::new();
        let uri = self.calls[c].uri;
        w.s(b"INVITE ").s(z(&uri)).s(b" SIP/2.0\r\n");
        let br = self.calls[c].branch;
        self.via(&mut w, br);
        w.s(b"From: ").s(z(&self.calls[c].local)).s(b"\r\nTo: ").s(z(&self.calls[c].remote));
        w.s(b"\r\nCall-ID: ").s(z(&self.calls[c].call_id)).s(b"\r\nCSeq: ").digits(self.calls[c].cseq);
        w.s(b" INVITE\r\n");
        self.contact(&mut w);
        let caller = self.calls[c].caller;
        if caller[0] != 0 {
            w.s(b"P-Asserted-Identity: \"").s(z(&caller)).s(b"\" <sip:").s(z(&caller)).s(b"@");
            w.s(z(&self.acct.domain)).s(b">\r\n");
        }
        w.s(b"Allow: INVITE, ACK, CANCEL, BYE, OPTIONS\r\n");
        if let Some((c, proxy)) = chal {
            if !self.auth(&mut w, c, proxy, b"INVITE", z(&uri)) {
                return false;
            }
        }
        Self::tail(&mut w, true, body.bytes());
        let (now, to) = (self.now, self.acct.server);
        Self::start_tx(&mut self.txs[c], &w, to, now, true, out);
        true
    }

    /// ACK: for a 2xx a new transaction (branch new), else the INVITE's (RFC 3261 17.1.1.3); to's tag as given.
    fn ack(&mut self, c: usize, to_hdr: &[u8], two_xx: bool, out: Send) {
        let mut w = W::new();
        let target = if two_xx { self.calls[c].target } else { self.calls[c].uri };
        w.s(b"ACK ").s(z(&target)).s(b" SIP/2.0\r\n");
        let br = if two_xx { self.rand() } else { self.calls[c].branch };
        self.via(&mut w, br);
        w.s(b"From: ").s(z(&self.calls[c].local)).s(b"\r\nTo: ").s(to_hdr);
        w.s(b"\r\nCall-ID: ").s(z(&self.calls[c].call_id)).s(b"\r\nCSeq: ").digits(self.calls[c].inv_cseq);
        w.s(b" ACK\r\n");
        Self::tail(&mut w, false, b"");
        out(self.acct.server, w.bytes());
    }

    fn bye(&mut self, c: usize, out: Send) {
        self.calls[c].cseq += 1;
        let mut w = W::new();
        w.s(b"BYE ").s(z(&self.calls[c].target)).s(b" SIP/2.0\r\n");
        let br = self.rand();
        self.via(&mut w, br);
        w.s(b"From: ").s(z(&self.calls[c].local)).s(b"\r\nTo: ").s(z(&self.calls[c].remote));
        w.s(b"\r\nCall-ID: ").s(z(&self.calls[c].call_id)).s(b"\r\nCSeq: ").digits(self.calls[c].cseq);
        w.s(b" BYE\r\n");
        Self::tail(&mut w, false, b"");
        let (now, to) = (self.now, self.acct.server);
        Self::start_tx(&mut self.txs[c], &w, to, now, false, out);
        self.calls[c].state = C_BYE;
    }

    fn cancel(&mut self, c: usize, out: Send) {
        let mut w = W::new();
        w.s(b"CANCEL ").s(z(&self.calls[c].uri)).s(b" SIP/2.0\r\n");
        let br = self.calls[c].branch;
        self.via(&mut w, br);
        w.s(b"From: ").s(z(&self.calls[c].local)).s(b"\r\nTo: ").s(z(&self.calls[c].remote));
        w.s(b"\r\nCall-ID: ").s(z(&self.calls[c].call_id)).s(b"\r\nCSeq: ").digits(self.calls[c].inv_cseq);
        w.s(b" CANCEL\r\n");
        Self::tail(&mut w, false, b"");
        // the INVITE's retransmissions stop; its final response (487) still comes and is ACKed
        let now = self.now;
        let to = self.acct.server;
        let mut tx = Tx::default();
        Self::start_tx(&mut tx, &w, to, now, false, out);
        self.txs[c] = tx;
        self.calls[c].state = C_CANCELLING;
    }

    /// Hangs up call c whatever it's at: CANCEL before an answer, BYE after, a refusal for one not answered.
    pub fn hangup(&mut self, c: usize, out: Send) {
        if c >= CALLS {
            return;
        }
        match self.calls[c].state {
            C_CALLING | C_RINGING => self.cancel(c, out),
            C_INCOMING => self.reject(c, 480, out),
            C_ANSWERING | C_UP => self.bye(c, out),
            _ => {}
        }
    }

    fn call_response(&mut self, m: &Msg, out: Send) {
        let Some((n, method)) = m.cseq() else { return };
        let Some(c) = self.find(m.call_id()) else { return };
        if method == b"INVITE" && n == self.calls[c].inv_cseq {
            let to = m.header(b"to").unwrap_or(b"");
            let mut toh = [0u8; 160];
            set(&mut toh, to);
            if m.code < 200 {
                // any provisional ends the INVITE's retransmissions; 180 or 183 (not 100) is the far end ringing
                if self.calls[c].state == C_CALLING {
                    self.txs[c].on = false;
                    self.calls[c].state = C_RINGING;
                }
                if self.calls[c].state == C_RINGING && m.code > 100 && !self.calls[c].rang {
                    self.calls[c].rang = true;
                    self.ev(Ev::Ringing(c));
                }
                return;
            }
            if m.code < 300 {
                // 2xx: the dialog (a retransmission: ACK it again)
                let ct = uri_of(m.header(b"contact").unwrap_or(b""));
                if !self.calls[c].answered && !(fits(&self.calls[c].remote, to) && fits(&self.calls[c].target, ct)) {
                    // a dialog we can't keep whole: ACKed as it came, then given up (a BYE would lack its tags)
                    self.ack(c, to, true, out);
                    self.txs[c].on = false;
                    self.calls[c] = Call::default();
                    return self.ev(Ev::Failed(c, 500));
                }
                if !self.calls[c].answered {
                    self.calls[c].answered = true;
                    set(&mut self.calls[c].remote, to);
                    if let Some(ct) = m.header(b"contact") {
                        set(&mut self.calls[c].target, uri_of(ct));
                    }
                }
                let remote = self.calls[c].remote;
                self.ack(c, z(&remote), true, out);
                if self.calls[c].state == C_CANCELLING || self.calls[c].bye_after {
                    self.calls[c].bye_after = false;
                    self.bye(c, out);
                    return;
                }
                if matches!(self.calls[c].state, C_CALLING | C_RINGING) {
                    self.txs[c].on = false;
                    self.calls[c].state = C_UP;
                    match sdp_media(m.body) {
                        Some(md) => {
                            self.calls[c].media = md;
                            self.ev(Ev::Answered(c, md))
                        }
                        None => {
                            self.ev(Ev::Failed(c, 488));
                            self.bye(c, out);
                        }
                    }
                }
                return;
            }
            // a final refusal: ACKed on the INVITE's transaction
            self.ack(c, z(&toh), false, out);
            if (m.code == 401 || m.code == 407) && self.calls[c].auth_tries < 2 && self.calls[c].state != C_CANCELLING {
                self.calls[c].auth_tries += 1;
                let h: &[u8] = if m.code == 401 { b"www-authenticate" } else { b"proxy-authenticate" };
                let mut cb = [0u8; 512];
                let ch = md5_challenge(m, h).unwrap_or(b"");
                let k = ch.len().min(cb.len());
                cb[..k].copy_from_slice(&ch[..k]);
                if self.send_invite(c, Some((&cb[..k], m.code == 407)), out) {
                    self.calls[c].state = C_CALLING;
                    return;
                }
            }
            let was = self.calls[c].state;
            self.txs[c].on = false;
            self.calls[c] = Call::default();
            if was != C_CANCELLING {
                self.ev(Ev::Failed(c, m.code));
            }
            return;
        }
        if method == b"BYE" && self.calls[c].state == C_BYE && m.code >= 200 {
            self.txs[c].on = false;
            self.calls[c] = Call::default();
        } else if method == b"CANCEL" && m.code >= 200 {
            // the INVITE's 487 (or a 200 too late) ends it: waited on no more than timer B, so one lost can't hold
            // the slot for good; nothing sent again meanwhile
            self.txs[c].next = i64::MAX;
            self.txs[c].until = self.now + TX_FOR;
            if m.code >= 300 {
                self.calls[c].bye_after = true; // too late to cancel: the 200 comes
            }
        }
    }

    // ── as the called party ──

    /// A response to the INVITE taken (UAS), with our tag on To; body an answer's SDP.
    fn respond(&mut self, c: usize, code: u16, reason: &[u8], body: Option<&[u8]>, out: Send) -> W {
        let mut w = W::new();
        w.s(b"SIP/2.0 ").digits(u32::from(code));
        w.s(b" ").s(reason).s(b"\r\n");
        w.s(&self.calls[c].head[..self.calls[c].head_len]);
        w.s(b"To: ").s(z(&self.calls[c].local)).s(b"\r\n");
        if (180..300).contains(&code) {
            self.contact(&mut w);
        }
        Self::tail(&mut w, body.is_some(), body.unwrap_or(b""));
        if w.ok() {
            out(self.calls[c].invite_from, w.bytes());
        }
        w
    }

    /// A response to a request other than the INVITE (BYE, CANCEL, OPTIONS, ACK-less ones), copied from it.
    fn reply(&mut self, m: &Msg, from: Addr, code: u16, reason: &[u8], out: Send) {
        let mut w = W::new();
        w.s(b"SIP/2.0 ").digits(u32::from(code));
        w.s(b" ").s(reason).s(b"\r\n");
        for v in m.headers(b"via") {
            w.s(b"Via: ").s(v).s(b"\r\n");
        }
        let to = m.header(b"to").unwrap_or(b"");
        w.s(b"From: ").s(m.header(b"from").unwrap_or(b"")).s(b"\r\nTo: ").s(to);
        if param(to, b"tag").is_none() {
            let t = self.rand();
            w.s(b";tag=").hex(t);
        }
        w.s(b"\r\nCall-ID: ").s(m.call_id()).s(b"\r\nCSeq: ").s(m.header(b"cseq").unwrap_or(b"")).s(b"\r\n");
        if m.method == b"OPTIONS" {
            w.s(b"Allow: INVITE, ACK, CANCEL, BYE, OPTIONS\r\n");
        }
        Self::tail(&mut w, false, b"");
        if w.ok() {
            out(from, w.bytes()); // a part cut off would make it another message
        }
    }

    fn incoming(&mut self, m: &Msg, from: Addr, out: Send) {
        if let Some(c) = self.find(m.call_id()) {
            // a retransmission: the last response again
            if self.calls[c].state == C_INCOMING {
                self.respond(c, if self.calls[c].answered { 180 } else { 100 }, b"Ringing", None, out);
            }
            return;
        }
        let Some(k) = self.free_slot() else { return self.reply(m, from, 486, b"Busy Here", out) };
        let c = k;
        let mut call = Call::default();
        let mut h = W::new();
        for v in m.headers(b"via") {
            h.s(b"Via: ").s(v).s(b"\r\n");
        }
        // a record-routing proxy's: the caller's ACK and BYE come back through it, so from the server (12.1.1)
        for v in m.headers(b"record-route") {
            h.s(b"Record-Route: ").s(v).s(b"\r\n");
        }
        h.s(b"From: ").s(m.header(b"from").unwrap_or(b"")).s(b"\r\nCall-ID: ").s(m.call_id());
        h.s(b"\r\nCSeq: ").s(m.header(b"cseq").unwrap_or(b"")).s(b"\r\n");
        if !h.ok() || h.n > HEAD_MAX {
            return; // headers no response could carry: unanswered, the server gives up
        }
        call.head[..h.n].copy_from_slice(h.bytes());
        call.head_len = h.n;
        call.invite_from = from;
        let mut w = W::new();
        let t = self.new_tag();
        w.s(m.header(b"to").unwrap_or(b"")).s(b";tag=").hex(t);
        let (fr, ct) = (m.header(b"from").unwrap_or(b""), uri_of(m.header(b"contact").unwrap_or(b"")));
        if !(fits(&call.call_id, m.call_id()) && fits(&call.local, w.bytes()) && fits(&call.remote, fr))
            || !fits(&call.target, ct)
        {
            return self.reply(m, from, 500, b"Server Internal Error", out); // a dialog we can't keep whole
        }
        set(&mut call.call_id, m.call_id());
        set(&mut call.local, w.bytes());
        set(&mut call.remote, m.header(b"from").unwrap_or(b""));
        set(&mut call.target, uri_of(m.header(b"contact").unwrap_or(b"")));
        call.cseq = 0;
        call.state = C_INCOMING;
        self.calls[c] = call;
        let Some(md) = sdp_media(m.body) else {
            return self.refuse(c, 488, b"Not Acceptable Here", out);
        };
        self.calls[c].offer = md;
        self.respond(c, 100, b"Trying", None, out);
        let (mut to, mut uri, mut from) = ([0u8; 32], [0u8; 32], [0u8; 32]);
        set(&mut to, user_of(uri_of(m.header(b"to").unwrap_or(b""))));
        set(&mut uri, user_of(m.uri));
        set(&mut from, user_of(uri_of(m.header(b"from").unwrap_or(b""))));
        self.ev(Ev::Incoming { c, to, uri, from });
    }

    /// Call c, taken, rings (180).
    pub fn ring(&mut self, c: usize, out: Send) {
        if c < CALLS && self.calls[c].state == C_INCOMING && !self.calls[c].answered {
            self.calls[c].answered = true; // 180 sent: its retransmission
            self.respond(c, 180, b"Ringing", None, out);
        }
    }

    /// Answers call c, taken (200 with our SDP answer): its audio.
    pub fn answer(&mut self, c: usize, out: Send) -> Option<Media> {
        if c >= CALLS || self.calls[c].state != C_INCOMING {
            return None;
        }
        let md = self.calls[c].offer;
        let mut body = W::new();
        self.session += 1;
        sdp(&mut body, self.own().ip, self.rtp_port(c), self.session, md.pt, None, md.dtmf_pt);
        (self.calls[c].media, self.calls[c].sess) = (md, self.session);
        let w = self.respond(c, 200, b"OK", Some(body.bytes()), out);
        if !w.ok() {
            return None;
        }
        let (now, to) = (self.now, self.calls[c].invite_from);
        Self::start_tx(&mut self.txs[c], &w, to, now, false, &mut |_, _| {});
        self.calls[c].state = C_ANSWERING;
        self.calls[c].cseq = 0;
        Some(md)
    }

    /// Refuses call c, taken (486 Busy Here, 480 Temporarily Unavailable, 404, 603 Decline...).
    pub fn reject(&mut self, c: usize, code: u16, out: Send) {
        if c < CALLS && self.calls[c].state == C_INCOMING {
            let reason: &[u8] = match code {
                486 => b"Busy Here",
                404 => b"Not Found",
                603 => b"Decline",
                503 => b"Service Unavailable",
                _ => b"Temporarily Unavailable",
            };
            self.refuse(c, code, reason, out);
        }
    }

    /// A final refusal of the INVITE taken in slot c (RFC 3261 17.2.1): sent again from T1, doubling to T2, until
    /// its ACK or 32 s (timer H), and to the INVITE again meanwhile, so one lost on UDP isn't the caller's last word.
    /// The slot is taken till then.
    fn refuse(&mut self, c: usize, code: u16, reason: &[u8], out: Send) {
        let w = self.respond(c, code, reason, None, out);
        if !w.ok() {
            self.calls[c] = Call::default();
            return;
        }
        let (now, to) = (self.now, self.calls[c].invite_from);
        Self::start_tx(&mut self.txs[c], &w, to, now, false, &mut |_, _| {});
        self.calls[c].state = C_REFUSED;
    }

    fn request(&mut self, m: &Msg, from: Addr, out: Send) {
        let found = self.find(m.call_id());
        let ours = found.is_some();
        let c = found.unwrap_or(0);
        match m.method {
            b"INVITE" if !ours || self.calls[c].state == C_INCOMING => self.incoming(m, from, out),
            // the INVITE again after its refusal: the refusal again
            b"INVITE" if ours && self.calls[c].state == C_REFUSED => {
                let t = &self.txs[c];
                out(t.to, &t.buf[..t.len]);
            }
            // the first INVITE again while its 200 goes out: that 200 goes on its own timer
            b"INVITE" if ours && self.calls[c].state == C_ANSWERING && !to_tagged(m) => {}
            b"INVITE" if ours && self.calls[c].state == C_UP && to_tagged(m) => self.reinvite(c, m, from, out),
            b"INVITE" => self.reply(m, from, 491, b"Request Pending", out), // a re-INVITE while one is in hand
            b"ACK" => {
                if ours && self.calls[c].state == C_ANSWERING {
                    self.txs[c].on = false;
                    self.calls[c].state = C_UP;
                } else if ours && self.calls[c].state == C_REFUSED {
                    self.txs[c].on = false;
                    self.calls[c] = Call::default();
                } else if ours && self.calls[c].reinvite_ok {
                    self.txs[c].on = false;
                    self.calls[c].reinvite_ok = false;
                }
            }
            b"BYE" if ours => {
                self.reply(m, from, 200, b"OK", out);
                self.txs[c].on = false;
                self.calls[c] = Call::default();
                self.ev(Ev::Ended(c));
            }
            b"CANCEL" if ours && self.calls[c].state == C_INCOMING => {
                self.reply(m, from, 200, b"OK", out);
                self.refuse(c, 487, b"Request Terminated", out);
                self.ev(Ev::Ended(c));
            }
            b"OPTIONS" => self.reply(m, from, 200, b"OK", out),
            b"BYE" | b"CANCEL" => self.reply(m, from, 481, b"Call/Transaction Does Not Exist", out),
            _ => self.reply(m, from, 501, b"Not Implemented", out),
        }
    }

    /// A re-INVITE in call c's dialog (a session refresh, hold, the far end's audio moved): 200 with our SDP as it
    /// stands (the answer to its offer, or our offer when it has none: the ACK's answer is ours already), sent until
    /// the ACK. A new address for its audio goes to the application.
    fn reinvite(&mut self, c: usize, m: &Msg, from: Addr, out: Send) {
        if self.calls[c].reinvite_ok {
            return; // a retransmission: our 200 goes on its own timer
        }
        if let Some(md) = sdp_media(m.body) {
            if md.addr != self.calls[c].media.addr {
                self.calls[c].media.addr = md.addr;
                self.ev(Ev::Media(c, self.calls[c].media));
            }
        }
        let md = self.calls[c].media;
        let mut body = W::new();
        sdp(&mut body, self.own().ip, self.rtp_port(c), self.calls[c].sess, md.pt, None, md.dtmf_pt);
        let mut w = W::new();
        w.s(b"SIP/2.0 200 OK\r\n");
        for v in m.headers(b"via") {
            w.s(b"Via: ").s(v).s(b"\r\n");
        }
        w.s(b"From: ").s(m.header(b"from").unwrap_or(b"")).s(b"\r\nTo: ").s(m.header(b"to").unwrap_or(b""));
        w.s(b"\r\nCall-ID: ").s(m.call_id()).s(b"\r\nCSeq: ").s(m.header(b"cseq").unwrap_or(b"")).s(b"\r\n");
        self.contact(&mut w);
        Self::tail(&mut w, true, body.bytes());
        if w.ok() {
            let now = self.now;
            Self::start_tx(&mut self.txs[c], &w, from, now, false, out);
            self.calls[c].reinvite_ok = true;
        }
    }

    /// A datagram from the network.
    pub fn rx(&mut self, d: &[u8], from: Addr, now: i64, out: Send) {
        self.now = now;
        if from.ip != self.acct.server.ip {
            // the UA talks to its server alone: anyone else could ring the site's radios, or end a call
            self.strangers += 1;
            return;
        }
        let Some(m) = Msg::parse(d) else { return };
        if !m.method.is_empty() {
            return self.request(&m, from, out);
        }
        match m.cseq() {
            Some((_, b"REGISTER")) if m.call_id() == z(&self.reg_call_id) => self.reg_response(&m, out),
            Some(_) => self.call_response(&m, out),
            None => {}
        }
    }

    /// Timers: retransmissions, timeouts, the registration's renewal.
    pub fn tick(&mut self, now: i64, out: Send) {
        self.now = now;
        if Self::retx(&mut self.reg_tx, now, out) {
            self.reg_state(false, 30_000);
        }
        if self.reg_on && !self.reg_tx.on && now >= self.reg_next && self.acct.server.ip != 0 {
            self.reg_tries = 0;
            self.register(None, out);
        }
        for c in 0..CALLS {
            if Self::retx(&mut self.txs[c], now, out) {
                let s = self.calls[c].state;
                self.calls[c] = Call::default();
                match s {
                    C_CALLING | C_RINGING => self.ev(Ev::Failed(c, 408)),
                    C_ANSWERING | C_UP => self.ev(Ev::Ended(c)), // no ACK (RFC 3261 13.3.1.4): the dialog ends
                    _ => {}
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::vec::Vec;

    #[test]
    fn md5_and_digest() {
        assert_eq!(&md5_hex(&[b""]), b"d41d8cd98f00b204e9800998ecf8427e");
        assert_eq!(&md5_hex(&[b"abc"]), b"900150983cd24fb0d6963f7d28e17f72");
        let long = [b'a'; 1000];
        assert_eq!(&md5_hex(&[&long[..]]), b"cabe45dcc9ae5b66ba86600cca6b8ba8");
        // RFC 2617 3.5
        let r = digest(
            b"Mufasa",
            b"testrealm@host.com",
            b"Circle Of Life",
            b"GET",
            b"/dir/index.html",
            b"dcd98b7102dd2f0e8b11d0f600bfb0c093",
            Some((b"00000001", b"0a4f113b")),
        );
        assert_eq!(&r, b"6629fae49393a05397450978507c4ef1");
    }

    #[test]
    fn parse_messages() {
        let d = b"INVITE sip:1001@sip.example.com SIP/2.0\r\nv: SIP/2.0/UDP 192.0.2.1:5060;branch=z9hG4bK1\r\n\
Via: SIP/2.0/UDP 192.0.2.2;branch=z9hG4bK2\r\nf: \"Caller\" <sip:5550100@sip.example.com>;tag=abc\r\n\
To: <sip:1001@sip.example.com>\r\nCall-ID: x1@host\r\nCSeq: 7 INVITE\r\nl: 5\r\n\r\nhelloEXTRA";
        let m = Msg::parse(d).unwrap();
        assert_eq!((m.method, m.uri, m.code), (&b"INVITE"[..], &b"sip:1001@sip.example.com"[..], 0));
        assert_eq!(m.headers(b"via").count(), 2);
        assert_eq!(m.cseq(), Some((7, &b"INVITE"[..])));
        assert_eq!(m.body, b"hello");
        let f = m.header(b"from").unwrap();
        assert_eq!(param(f, b"tag"), Some(&b"abc"[..]));
        assert_eq!(user_of(uri_of(f)), b"5550100");
        assert_eq!(user_of(m.uri), b"1001");
        let r = Msg::parse(b"SIP/2.0 401 Unauthorized\r\nWWW-Authenticate: Digest realm=\"sip.example.com\", \
nonce=\"n1\", qop=\"auth,auth-int\", algorithm=MD5\r\nCSeq: 1 REGISTER\r\n\r\n")
        .unwrap();
        assert_eq!(r.code, 401);
        let c = r.header(b"www-authenticate").unwrap();
        assert_eq!((param(c, b"realm"), param(c, b"nonce")), (Some(&b"sip.example.com"[..]), Some(&b"n1"[..])));
        assert_eq!(param(c, b"qop"), Some(&b"auth,auth-int"[..]));
        assert!(Msg::parse(b"HELLO\r\n\r\n").is_none());
        assert!(Msg::parse(b"SIP/2.0 99 x\r\n\r\n").is_none());
    }

    #[test]
    fn sdp_both_ways() {
        let mut w = W::new();
        sdp(&mut w, 0xC000_0201, 40000, 5, 0, Some(8), 101);
        let m = sdp_media(w.bytes()).unwrap();
        assert_eq!(m, Media { addr: Addr { ip: 0xC000_0201, port: 40000 }, pt: 0, dtmf_pt: 101 });
        let offer = b"v=0\r\no=- 1 1 IN IP4 192.0.2.9\r\ns=-\r\nc=IN IP4 192.0.2.9\r\nt=0 0\r\n\
m=audio 30000 RTP/AVP 8 0 96\r\na=rtpmap:96 telephone-event/8000\r\n";
        let want = Media { addr: Addr { ip: 0xC000_0209, port: 30000 }, pt: 8, dtmf_pt: 96 };
        assert_eq!(sdp_media(offer).unwrap(), want);
        assert!(sdp_media(b"v=0\r\nc=IN IP4 192.0.2.9\r\nm=audio 1 RTP/AVP 18\r\n").is_none());
    }

    fn acct() -> Account {
        let (server, local) = (Addr { ip: 0xC000_0201, port: 5060 }, Addr { ip: 0xC000_0264, port: 5062 });
        let mut a = Account { server, local, rtp_port: 40000, ..Default::default() };
        set(&mut a.domain, b"sip.example.com");
        set(&mut a.user, b"site1");
        set(&mut a.password, b"secret");
        a
    }

    /// The UA's output: what it sent, as text.
    fn run(f: impl FnOnce(Send)) -> Vec<Vec<u8>> {
        let mut v = Vec::new();
        f(&mut |_, d: &[u8]| v.push(d.to_vec()));
        v
    }

    /// A response to request req: code and extra headers, the request's Via, From, To (a tag added), Call-ID, CSeq.
    fn resp(req: &[u8], code: &str, extra: &str, body: &str) -> Vec<u8> {
        let m = Msg::parse(req).unwrap();
        let mut s = std::format!("SIP/2.0 {code}\r\n");
        for v in m.headers(b"via") {
            s += &std::format!("Via: {}\r\n", std::str::from_utf8(v).unwrap());
        }
        let to = std::str::from_utf8(m.header(b"to").unwrap()).unwrap();
        let tag = if to.contains("tag=") { "" } else { ";tag=srv1" };
        s += &std::format!(
            "From: {}\r\nTo: {to}{tag}\r\nCall-ID: {}\r\nCSeq: {}\r\n{extra}Content-Length: {}\r\n\r\n{body}",
            std::str::from_utf8(m.header(b"from").unwrap()).unwrap(),
            std::str::from_utf8(m.call_id()).unwrap(),
            std::str::from_utf8(m.header(b"cseq").unwrap()).unwrap(),
            body.len()
        );
        s.into_bytes()
    }

    const SRV: Addr = Addr { ip: 0xC000_0201, port: 5060 };

    #[test]
    fn registers_with_digest() {
        let mut ua = Ua::new(acct(), 7);
        let out = run(|o| ua.tick(1000, o));
        assert_eq!(out.len(), 1);
        let m = Msg::parse(&out[0]).unwrap();
        assert_eq!((m.method, m.uri), (&b"REGISTER"[..], &b"sip:sip.example.com"[..]));
        // SHA-256 offered first (RFC 8760), MD5 after it: the MD5 one answered
        let chal = "WWW-Authenticate: Digest realm=\"sip.example.com\", nonce=\"sha\", qop=\"auth\", \
algorithm=SHA-256\r\nWWW-Authenticate: Digest realm=\"sip.example.com\", nonce=\"abc\", qop=\"auth\"\r\n";
        // a proxy's 100 first: no REGISTER more but at T2, the same one
        run(|o| ua.rx(&resp(&out[0], "100 Trying", "", ""), SRV, 1050, o));
        assert!(run(|o| ua.tick(1060, o)).is_empty() && run(|o| ua.tick(1100, o)).is_empty());
        let r = resp(&out[0], "401 Unauthorized", chal, "");
        let out2 = run(|o| ua.rx(&r, SRV, 1100, o));
        assert_eq!(out2.len(), 1);
        let m2 = Msg::parse(&out2[0]).unwrap();
        let a = m2.header(b"authorization").unwrap();
        let (cn, resp_) = (param(a, b"cnonce").unwrap(), param(a, b"response").unwrap());
        let (ruri, qop) = (b"sip:sip.example.com", Some((&b"00000001"[..], cn)));
        let want = digest(b"site1", b"sip.example.com", b"secret", b"REGISTER", ruri, b"abc", qop);
        assert_eq!(resp_, want);
        assert_eq!(m2.cseq().unwrap().0, m.cseq().unwrap().0 + 1);
        assert!(run(|o| ua.rx(&r, SRV, 1150, o)).is_empty(), "the first REGISTER's 401 again: taken already");
        let ok = resp(&out2[0], "200 OK", "Expires: 120\r\n", "");
        run(|o| ua.rx(&ok, SRV, 1200, o));
        assert_eq!(ua.next_ev(), Some(Ev::Registered(true)));
        // renewal at half the time
        assert!(run(|o| ua.tick(1200 + 59_000, o)).is_empty());
        assert_eq!(run(|o| ua.tick(1200 + 60_000, o)).len(), 1);
    }

    /// Behind NAT: the REGISTER response's Via says where the server saw us (received=, rport=); the next Contact
    /// and an INVITE's SDP carry that address, so a server without symmetric RTP sends its audio there.
    #[test]
    fn learns_its_public_address() {
        let mut ua = Ua::new(acct(), 7);
        let out = run(|o| ua.tick(1000, o));
        let r = std::string::String::from_utf8(resp(&out[0], "200 OK", "Expires: 120\r\n", "")).unwrap();
        let r = r.replacen(";rport", ";received=203.0.113.5;rport=1037", 1);
        run(|o| ua.rx(r.as_bytes(), SRV, 1100, o));
        assert_eq!(ua.next_ev(), Some(Ev::Registered(true)));
        assert_eq!(ua.public(), Some(Addr { ip: 0xCB00_7105, port: 1037 }));
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550123", b"", o)));
        let m = Msg::parse(&out[0]).unwrap();
        assert_eq!(m.header(b"contact").unwrap(), b"<sip:site1@203.0.113.5:1037>");
        let body = std::str::from_utf8(m.body).unwrap();
        assert!(body.contains("c=IN IP4 203.0.113.5\r\n"), "{body}");
        // the server sees our own address: no NAT
        let mut ua = Ua::new(acct(), 7);
        let out = run(|o| ua.tick(1000, o));
        let r = std::string::String::from_utf8(resp(&out[0], "200 OK", "", "")).unwrap();
        let own = std::format!(";received={};rport={}", ip_str(acct().local.ip), acct().local.port);
        run(|o| ua.rx(r.replacen(";rport", &own, 1).as_bytes(), SRV, 1100, o));
        assert_eq!(ua.public(), None);
    }

    fn ip_str(ip: u32) -> std::string::String {
        std::format!("{}.{}.{}.{}", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255)
    }

    /// A refused registration (403 after the digest) is reported, and each refusal doubles the wait to the next try.
    #[test]
    fn refused_registration_backs_off() {
        let mut ua = Ua::new(acct(), 7);
        let mut t = 1000;
        let mut gaps = std::vec::Vec::new();
        let mut last = t;
        for _ in 0..4 {
            let out = loop {
                let o = run(|o| ua.tick(t, o));
                if !o.is_empty() {
                    break o;
                }
                t += 1000;
            };
            gaps.push(t - last);
            let chal = "WWW-Authenticate: Digest realm=\"sip.example.com\", nonce=\"abc\"\r\n";
            let out2 = run(|o| ua.rx(&resp(&out[0], "401 Unauthorized", chal, ""), SRV, t, o));
            run(|o| ua.rx(&resp(&out2[0], "403 Forbidden", "", ""), SRV, t, o));
            assert_eq!(ua.next_ev(), Some(Ev::Refused(403)));
            assert_eq!(ua.next_ev(), None, "still not registered: no Registered event");
            last = t;
        }
        assert_eq!(&gaps[1..], &[60_000, 120_000, 240_000]);
    }

    #[test]
    fn retransmits_then_gives_up() {
        let mut ua = Ua::new(acct(), 9);
        let mut sent = 0;
        let mut t = 0;
        while t < 40_000 {
            sent += run(|o| ua.tick(t, o)).len();
            t += 100;
        }
        assert!(sent >= 7, "retransmissions: {sent}");
        assert!(!ua.registered());
    }

    /// A call for an MS carries its ID as the From's display name and a P-Asserted-Identity, the challenged INVITE
    /// again too; with no caller, neither.
    #[test]
    fn a_call_names_its_caller() {
        let mut ua = Ua::new(acct(), 3);
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550123", b"3100001", o)));
        let pai = b"\"3100001\" <sip:3100001@sip.example.com>";
        for inv in [out[0].clone(), {
            let chal = "Proxy-Authenticate: Digest realm=\"sip.example.com\", nonce=\"z\"\r\n";
            run(|o| ua.rx(&resp(&out[0], "407 Proxy Authentication Required", chal, ""), SRV, 10, o))[1].clone()
        }] {
            let m = Msg::parse(&inv).unwrap();
            assert!(m.header(b"from").unwrap().starts_with(b"\"3100001\" <sip:site1@sip.example.com>;tag="));
            assert_eq!(m.header(b"p-asserted-identity").unwrap(), &pai[..]);
        }
        let mut ua = Ua::new(acct(), 3);
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550123", b"", o)));
        let m = Msg::parse(&out[0]).unwrap();
        assert!(m.header(b"from").unwrap().starts_with(b"<sip:site1@"));
        assert!(m.header(b"p-asserted-identity").is_none());
    }

    #[test]
    fn places_a_call() {
        let mut ua = Ua::new(acct(), 3);
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550123", b"", o)));
        let inv = &out[0];
        let m = Msg::parse(inv).unwrap();
        assert_eq!(m.uri, b"sip:5550123@sip.example.com");
        assert_eq!(sdp_media(m.body).unwrap().addr, Addr { ip: 0xC000_0264, port: 40000 });
        // a feature code: '#' escaped in the URI and the To, '*' as it is
        let mut u2 = Ua::new(acct(), 4);
        let o2 = run(|o| assert_eq!(Some(0), u2.invite(b"*98#", b"", o)));
        let m2 = Msg::parse(&o2[0]).unwrap();
        assert_eq!(m2.uri, b"sip:*98%23@sip.example.com");
        assert_eq!(m2.header(b"to").unwrap(), b"<sip:*98%23@sip.example.com>");
        // a proxy's challenge: ACKed, the INVITE again with credentials
        let chal = "Proxy-Authenticate: Digest realm=\"sip.example.com\", nonce=\"z\"\r\n";
        let out = run(|o| ua.rx(&resp(inv, "407 Proxy Authentication Required", chal, ""), SRV, 10, o));
        assert_eq!(out.len(), 2);
        assert_eq!(Msg::parse(&out[0]).unwrap().method, b"ACK");
        let inv2 = out[1].clone();
        let m2 = Msg::parse(&inv2).unwrap();
        assert!(m2.header(b"proxy-authorization").is_some());
        // 100 stops the retransmissions; 180 (once) is the far end ringing
        run(|o| ua.rx(&resp(&inv2, "100 Trying", "", ""), SRV, 15, o));
        assert_eq!(ua.next_ev(), None);
        assert!(run(|o| ua.tick(3000, o)).iter().all(|d| Msg::parse(d).unwrap().method != b"INVITE"));
        run(|o| ua.rx(&resp(&inv2, "180 Ringing", "", ""), SRV, 20, o));
        run(|o| ua.rx(&resp(&inv2, "180 Ringing", "", ""), SRV, 25, o));
        assert_eq!(ua.next_ev(), Some(Ev::Ringing(0)));
        assert_eq!(ua.next_ev(), None);
        let body = "v=0\r\nc=IN IP4 192.0.2.50\r\nm=audio 20000 RTP/AVP 0 101\r\na=rtpmap:101 telephone-event/8000\r\n";
        let ok = resp(&inv2, "200 OK", "Contact: <sip:far@192.0.2.50:5070>\r\nContent-Type: application/sdp\r\n", body);
        let out = run(|o| ua.rx(&ok, SRV, 30, o));
        let ack = Msg::parse(&out[0]).unwrap();
        assert_eq!((ack.method, ack.uri), (&b"ACK"[..], &b"sip:far@192.0.2.50:5070"[..]));
        assert_eq!(param(ack.header(b"to").unwrap(), b"tag"), Some(&b"srv1"[..]));
        let md = Media { addr: Addr { ip: 0xC000_0232, port: 20000 }, pt: 0, dtmf_pt: 101 };
        assert_eq!(ua.next_ev(), Some(Ev::Answered(0, md)));
        // the far end hangs up
        let bye = std::format!(
            "BYE sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1;branch=z9hG4bKb\r\nFrom: {}\r\n\
To: {}\r\nCall-ID: {}\r\nCSeq: 1 BYE\r\n\r\n",
            std::str::from_utf8(ack.header(b"to").unwrap()).unwrap(),
            std::str::from_utf8(ack.header(b"from").unwrap()).unwrap(),
            std::str::from_utf8(ack.call_id()).unwrap()
        );
        let out = run(|o| ua.rx(bye.as_bytes(), SRV, 40, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().code, 200);
        assert_eq!(ua.next_ev(), Some(Ev::Ended(0)));
        assert!(ua.idle());
    }

    #[test]
    fn busy_and_cancel() {
        let mut ua = Ua::new(acct(), 5);
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550199", b"", o)));
        let inv = out[0].clone();
        let out = run(|o| ua.rx(&resp(&inv, "486 Busy Here", "", ""), SRV, 10, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().method, b"ACK");
        assert_eq!(ua.next_ev(), Some(Ev::Failed(0, 486)));
        assert!(ua.idle());
        // cancelled while it rings: CANCEL, the 487 ACKed, no event
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550199", b"", o)));
        let inv = out[0].clone();
        run(|o| ua.rx(&resp(&inv, "180 Ringing", "", ""), SRV, 10, o));
        assert_eq!(ua.next_ev(), Some(Ev::Ringing(0)));
        let out = run(|o| ua.hangup(0, o));
        let c = Msg::parse(&out[0]).unwrap();
        assert_eq!(c.method, b"CANCEL");
        let im = Msg::parse(&inv).unwrap();
        assert_eq!(c.header(b"via"), im.header(b"via"), "CANCEL takes the INVITE's branch");
        run(|o| ua.rx(&resp(&out[0], "200 OK", "", ""), SRV, 20, o));
        let out = run(|o| ua.rx(&resp(&inv, "487 Request Terminated", "", ""), SRV, 30, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().method, b"ACK");
        assert_eq!(ua.next_ev(), None);
        assert!(ua.idle());
        // the same with the 487 lost: nothing sent again, and the slot free once timer B runs out
        let out = run(|o| assert_eq!(Some(0), ua.invite(b"5550199", b"", o)));
        let inv = out[0].clone();
        run(|o| ua.rx(&resp(&inv, "180 Ringing", "", ""), SRV, 100, o));
        assert_eq!(ua.next_ev(), Some(Ev::Ringing(0)));
        let out = run(|o| ua.hangup(0, o));
        run(|o| ua.rx(&resp(&out[0], "200 OK", "", ""), SRV, 110, o));
        let again = run(|o| ua.tick(110 + TX_FOR - 10, o));
        assert!(again.iter().all(|d| Msg::parse(d).unwrap().method == b"REGISTER"), "nothing of the call's sent again");
        assert!(!ua.idle());
        run(|o| ua.tick(110 + TX_FOR, o));
        assert!(ua.idle(), "the slot free");
        assert_eq!(ua.next_ev(), None);
    }

    fn invite_in(call_id: &str) -> std::string::String {
        invite_with(call_id, "")
    }

    /// An INVITE whose SDP has more lines.
    fn invite_with(call_id: &str, more: &str) -> std::string::String {
        let body = std::format!(
            "v=0\r\nc=IN IP4 192.0.2.60\r\nm=audio 22000 RTP/AVP 8 101\r\n{more}a=rtpmap:101 telephone-event/8000\r\n"
        );
        std::format!(
            "INVITE sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1:5060;branch=z9hG4bKi1\r\n\
From: <sip:5550100@sip.example.com>;tag=caller\r\nTo: <sip:1001@sip.example.com>\r\nCall-ID: {call_id}\r\n\
CSeq: 20 INVITE\r\nContact: <sip:5550100@192.0.2.1>\r\nContent-Type: application/sdp\r\n\
Content-Length: {}\r\n\r\n{body}",
            body.len()
        )
    }

    /// An INVITE longer than a message we send, its headers too (ones of its own, a long SDP): answered all the same,
    /// its Record-Routes echoed (RFC 3261 12.1.1).
    #[test]
    fn takes_a_long_invite() {
        let mut ua = Ua::new(acct(), 12);
        let pad: std::string::String =
            (0..20).map(|i| std::format!("a=x-pad{i}:0123456789012345678901234\r\n")).collect();
        let rr: std::string::String = (0..24)
            .map(|i| std::format!("X-Trace-{i:02}: hop {i} edge-proxy.region.sip.example.com 0123456789abcdef\r\n"))
            .chain((0..2).map(|i| std::format!("Record-Route: <sip:proxy{i}.sip.example.com;lr>\r\n")))
            .collect();
        let inv = invite_with("long1", &pad).replacen("Contact: ", &(rr + "Contact: "), 1);
        assert!(inv.find("\r\n\r\n").unwrap() > MSG_MAX, "the headers alone over a message: {}", inv.len());
        let out = run(|o| ua.rx(inv.as_bytes(), SRV, 0, o));
        assert_eq!((out.len(), Msg::parse(&out[0]).unwrap().code), (1, 100));
        let rrs = |d: &[u8]| Msg::parse(d).unwrap().headers(b"record-route").map(<[u8]>::to_vec).collect::<Vec<_>>();
        let want = std::vec![b"<sip:proxy0.sip.example.com;lr>".to_vec(), b"<sip:proxy1.sip.example.com;lr>".to_vec()];
        let out = run(|o| ua.ring(0, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().header(b"call-id").unwrap(), b"long1");
        assert_eq!(rrs(&out[0]), want, "the 180's, in order");
        let mut md = None;
        let out = run(|o| md = ua.answer(0, o));
        assert!(md.is_some() && Msg::parse(&out[0]).unwrap().code == 200);
        assert_eq!(rrs(&out[0]), want, "the 200's");
    }

    /// A long To keeps the tag we add at its end; a From too long to keep whole refuses the call, never cut.
    #[test]
    fn long_dialog_headers() {
        let mut ua = Ua::new(acct(), 13);
        let to = "\"Front Desk Line, Main Building\" <sip:+15551234567@pbx.example.com;user=phone;transport=udp;\
x-routing=a1b2c3;x-context=0123456789abcdef0123456789abcdef;x-site=north-campus-01>";
        assert!(to.len() > 160, "longer than the old buffer: {}", to.len());
        let inv = invite_in("lh1").replace("To: <sip:1001@sip.example.com>", &std::format!("To: {to}"));
        run(|o| ua.rx(inv.as_bytes(), SRV, 0, o));
        let mut md = None;
        let out = run(|o| md = ua.answer(0, o));
        let t = Msg::parse(&out[0]).unwrap().header(b"to").unwrap().to_vec();
        assert!(t.starts_with(to.as_bytes()) && param(&t, b"tag").is_some_and(|g| g.len() == 8), "{}", t.len());
        let mut ua = Ua::new(acct(), 14);
        let long = std::format!("From: \"{}\" <sip:5550100@sip.example.com>;tag=caller", "x".repeat(300));
        let inv = invite_in("lh2").replace("From: <sip:5550100@sip.example.com>;tag=caller", &long);
        let out = run(|o| ua.rx(inv.as_bytes(), SRV, 0, o));
        assert_eq!((Msg::parse(&out[0]).unwrap().code, ua.next_ev()), (500, None));
    }

    /// A refusal goes again until its ACK (RFC 3261 17.2.1), and to the INVITE again: never taken as a new call.
    #[test]
    fn refusals_go_until_their_ack() {
        let mut ua = Ua::new(acct(), 15);
        run(|o| ua.rx(invite_in("rf1").as_bytes(), SRV, 0, o));
        assert!(matches!(ua.next_ev(), Some(Ev::Incoming { c: 0, .. })));
        let code = |v: Vec<Vec<u8>>| {
            v.iter().map(|d| Msg::parse(d).unwrap().code).filter(|&c| c != 0).collect::<Vec<_>>()
        };
        assert_eq!(code(run(|o| ua.reject(0, 486, o))), [486]);
        assert_eq!(code(run(|o| ua.tick(600, o))), [486], "again at T1");
        assert_eq!(code(run(|o| ua.rx(invite_in("rf1").as_bytes(), SRV, 700, o))), [486], "to the INVITE again");
        assert_eq!(ua.next_ev(), None, "not a new call");
        let ack = "ACK sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1:5060;branch=z9hG4bKi1\r\n\
From: <sip:5550100@sip.example.com>;tag=caller\r\nTo: <sip:1001@sip.example.com>\r\nCall-ID: rf1\r\n\
CSeq: 20 ACK\r\n\r\n";
        run(|o| ua.rx(ack.as_bytes(), SRV, 800, o));
        assert!(code(run(|o| ua.tick(5000, o))).is_empty() && ua.idle(), "the ACK ends it");
    }

    #[test]
    fn takes_a_call() {
        let mut ua = Ua::new(acct(), 11);
        let out = run(|o| ua.rx(invite_in("in1").as_bytes(), SRV, 0, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().code, 100);
        let mut to = [0u8; 32];
        set(&mut to, b"1001");
        let mut uri = [0u8; 32];
        set(&mut uri, b"site1");
        let mut from = [0u8; 32];
        set(&mut from, b"5550100");
        assert_eq!(ua.next_ev(), Some(Ev::Incoming { c: 0, to, uri, from }));
        // a second call is busy
        let out = run(|o| ua.rx(invite_in("in2").as_bytes(), SRV, 1, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().code, 486);
        let out = run(|o| ua.ring(0, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().code, 180);
        let mut md = None;
        let out = run(|o| md = ua.answer(0, o));
        assert_eq!(md, Some(Media { addr: Addr { ip: 0xC000_023C, port: 22000 }, pt: 8, dtmf_pt: 101 }));
        let ok = Msg::parse(&out[0]).unwrap();
        assert_eq!(ok.code, 200);
        assert_eq!(sdp_media(ok.body).unwrap().pt, 8, "the answer takes the offer's codec");
        // retransmitted until the ACK; the INVITE again meanwhile gets nothing more (its 200 goes on its timer)
        assert!(run(|o| ua.rx(invite_in("in1").as_bytes(), SRV, 550, o)).is_empty());
        let again = run(|o| ua.tick(600, o));
        assert_eq!(again.iter().filter(|d| Msg::parse(d).unwrap().code == 200).count(), 1);
        let ack = std::format!(
            "ACK sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1;branch=z9hG4bKa\r\nFrom: \
<sip:5550100@sip.example.com>;tag=caller\r\nTo: {}\r\nCall-ID: in1\r\nCSeq: 20 ACK\r\n\r\n",
            std::str::from_utf8(ok.header(b"to").unwrap()).unwrap()
        );
        run(|o| ua.rx(ack.as_bytes(), SRV, 700, o));
        assert!(run(|o| ua.tick(5000, o)).iter().all(|d| Msg::parse(d).unwrap().code != 200));
        // a re-INVITE (hold, a session refresh, the audio moved): 200 with our SDP as it was, until its ACK
        let to = std::str::from_utf8(ok.header(b"to").unwrap()).unwrap();
        let body = "v=0\r\nc=IN IP4 192.0.2.61\r\nm=audio 22002 RTP/AVP 8 101\r\n";
        let re = std::format!(
            "INVITE sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1:5060;branch=z9hG4bKr1\r\nFrom: \
<sip:5550100@sip.example.com>;tag=caller\r\nTo: {to}\r\nCall-ID: in1\r\nCSeq: 21 INVITE\r\n\
Content-Length: {}\r\n\r\n{body}",
            body.len()
        );
        let out = run(|o| ua.rx(re.as_bytes(), SRV, 6000, o));
        let r = Msg::parse(&out[0]).unwrap();
        assert_eq!((r.code, r.cseq().unwrap().0), (200, 21));
        let line = |b: &[u8]| b.split(|&c| c == b'\n').find(|l| l.starts_with(b"o=")).map(<[u8]>::to_vec);
        assert_eq!(line(r.body), line(ok.body), "the same session, unchanged");
        let moved = Media { addr: Addr { ip: 0xC000_023D, port: 22002 }, pt: 8, dtmf_pt: 101 };
        assert_eq!(ua.next_ev(), Some(Ev::Media(0, moved)));
        assert!(run(|o| ua.rx(re.as_bytes(), SRV, 6100, o)).is_empty(), "its retransmission");
        let oks = |v: Vec<Vec<u8>>| v.iter().filter(|d| Msg::parse(d).unwrap().code == 200).count();
        assert_eq!(oks(run(|o| ua.tick(6600, o))), 1, "200 again until the ACK");
        let ack2 = ack.replace("CSeq: 20 ACK", "CSeq: 21 ACK");
        run(|o| ua.rx(ack2.as_bytes(), SRV, 6700, o));
        assert_eq!(oks(run(|o| ua.tick(9000, o))), 0, "the ACK ends it");
        // we hang up: BYE to their Contact
        let out = run(|o| ua.hangup(0, o));
        let b = Msg::parse(&out[0]).unwrap();
        assert_eq!((b.method, b.uri), (&b"BYE"[..], &b"sip:5550100@192.0.2.1"[..]));
        assert_eq!(param(b.header(b"to").unwrap(), b"tag"), Some(&b"caller"[..]));
        run(|o| ua.rx(&resp(&out[0], "200 OK", "", ""), SRV, 800, o));
        assert!(ua.idle());
    }

    /// An INVITE or a BYE from anywhere but the server: dropped, no answer, no call rung or ended.
    #[test]
    fn talks_to_its_server_alone() {
        let mut ua = Ua::new(acct(), 11);
        let stranger = Addr { ip: 0xC633_6407, port: 5060 };
        assert!(run(|o| ua.rx(invite_in("x1").as_bytes(), stranger, 0, o)).is_empty());
        assert_eq!((ua.next_ev(), ua.strangers), (None, 1));
        run(|o| ua.rx(invite_in("in1").as_bytes(), SRV, 1, o));
        assert!(matches!(ua.next_ev(), Some(Ev::Incoming { c: 0, .. })));
        let bye = "BYE sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 198.51.100.7;branch=z9hG4bKb\r\n\
From: <sip:5550100@sip.example.com>;tag=caller\r\nTo: <sip:1001@sip.example.com>\r\nCall-ID: in1\r\n\
CSeq: 21 BYE\r\n\r\n";
        assert!(run(|o| ua.rx(bye.as_bytes(), stranger, 2, o)).is_empty());
        assert_eq!((ua.next_ev(), ua.strangers, ua.idle()), (None, 2, false), "the call still up");
    }

    /// An account taking two calls: two in, each in its slot with its own RTP port, the third busy; placing one
    /// with both in hand fails; a BYE ends its own call alone.
    #[test]
    fn two_calls_at_once() {
        let mut ua = Ua::new(Account { calls: 2, ..acct() }, 11);
        run(|o| ua.rx(invite_in("in1").as_bytes(), SRV, 0, o));
        run(|o| ua.rx(invite_in("in2").as_bytes(), SRV, 1, o));
        assert!(matches!(ua.next_ev(), Some(Ev::Incoming { c: 0, .. })));
        assert!(matches!(ua.next_ev(), Some(Ev::Incoming { c: 1, .. })));
        let out = run(|o| ua.rx(invite_in("in3").as_bytes(), SRV, 2, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().code, 486);
        assert_eq!(run(|o| assert_eq!(None, ua.invite(b"5550123", b"", o))).len(), 0);
        let mut ports = [0u16; 2];
        for c in [1, 0] {
            let out = run(|o| assert!(ua.answer(c, o).is_some()));
            let ok = Msg::parse(&out[0]).unwrap();
            assert_eq!(ok.call_id(), if c == 0 { &b"in1"[..] } else { &b"in2"[..] });
            ports[c] = sdp_media(ok.body).unwrap().addr.port;
        }
        assert_eq!(ports, [40000, 40002], "every second port");
        let bye = "BYE sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1;branch=z9hG4bKb\r\n\
From: <sip:5550100@sip.example.com>;tag=caller\r\nTo: <sip:1001@sip.example.com>\r\nCall-ID: in2\r\n\
CSeq: 21 BYE\r\n\r\n";
        let out = run(|o| ua.rx(bye.as_bytes(), SRV, 100, o));
        assert_eq!(Msg::parse(&out[0]).unwrap().code, 200);
        assert_eq!(ua.next_ev(), Some(Ev::Ended(1)));
        assert!(!ua.idle(), "call 0 goes on");
        // a slot free: a call placed takes it
        assert_eq!(run(|o| assert_eq!(Some(1), ua.invite(b"5550123", b"", o))).len(), 1);
    }

    #[test]
    fn cancelled_by_the_caller() {
        let mut ua = Ua::new(acct(), 13);
        run(|o| ua.rx(invite_in("in3").as_bytes(), SRV, 0, o));
        ua.next_ev();
        let cancel = "CANCEL sip:site1@192.0.2.100:5062 SIP/2.0\r\nVia: SIP/2.0/UDP 192.0.2.1:5060;branch=z9hG4bKi1\r\n\
From: <sip:5550100@sip.example.com>;tag=caller\r\nTo: <sip:1001@sip.example.com>\r\nCall-ID: in3\r\n\
CSeq: 20 CANCEL\r\n\r\n";
        let out = run(|o| ua.rx(cancel.as_bytes(), SRV, 10, o));
        let codes: Vec<u16> = out.iter().map(|d| Msg::parse(d).unwrap().code).collect();
        assert_eq!(codes, [200, 487]);
        assert_eq!(ua.next_ev(), Some(Ev::Ended(0)));
        assert!(!ua.idle(), "the 487 goes until its ACK");
        run(|o| ua.rx(cancel.replace("CANCEL", "ACK").as_bytes(), SRV, 20, o));
        assert!(ua.idle());
    }
}

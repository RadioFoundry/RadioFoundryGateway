// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! What the site does with radios, for the web page (GET /api/trunk; tier3.md 9.5): the registered MSs and the
//! recent activity (C_RANDs heard and answered, registrations, grants, the queue, refusals, calls ended) as one JSON
//! document. A child of the unit (t3unit.rs). The activity is a ring of WATCH entries filled from the controller's
//! events as the unit drains them: 32 bytes each, no text until a page asks.

use super::*;
use crate::t3pdu::{
    reason_type, ADRNULL, OP_ACKD, OP_AHOY, OP_BTV_GRANT, OP_MOVE, OP_PV_GRANT, OP_TV_GRANT, SK_REG, SO_REG,
};

/// Activity entries kept (the newest; the page gets them all).
pub const WATCH: usize = 128;
/// Radios in the document at most, the most recently heard first; regs counts them all.
pub const WEB_RADIOS: usize = 100;
/// An entry's own kind for a call that ended (EV_CH_CLOSE); the others are the events' ACT_* kinds.
const W_END: u8 = 0xFF;
/// A phone call's news (EV_PHONE, tier3.md 3.23).
const W_PHONE: u8 = 0xFE;

#[derive(Clone, Copy, Default)]
pub struct Entry {
    t_ms: i64,
    src: u32,
    dst: u32,
    r#ref: u32,
    seq: u32,
    kind: u8,
    op: u8,
    reason: u8,
    svc: u8,
    why: u8,
    flags: u8,
    ch: u8,
}

#[derive(Clone, Copy)]
pub struct Watch {
    e: [Entry; WATCH],
    head: usize, // the oldest
    len: usize,
    seq: u32, // the newest entry's number; 0 none yet
}

impl Watch {
    /// The event, when it's one the page shows.
    pub fn add(&mut self, now_ms: i64, e: &Event) {
        let kind = match (e.r#type, e.kind) {
            (t3::EV_CH_CLOSE, _) => W_END,
            (t3::EV_PHONE, _) => W_PHONE,
            (
                t3::EV_ACTIVITY,
                k @ (t3::ACT_REG | t3::ACT_GRANT | t3::ACT_QUEUE | t3::ACT_REFUSE | t3::ACT_HEARD | t3::ACT_ANSWER),
            ) => k,
            _ => return,
        };
        self.seq = self.seq.wrapping_add(1).max(1);
        let w = Entry {
            t_ms: now_ms,
            src: e.src,
            dst: e.dst,
            r#ref: e.r#ref,
            seq: self.seq,
            kind,
            op: e.op,
            reason: e.reason,
            svc: e.svc,
            why: e.why,
            flags: e.flags,
            ch: e.ch,

        };
        if self.len == WATCH {
            self.head = (self.head + 1) % WATCH;
            self.len -= 1;
        }
        self.e[(self.head + self.len) % WATCH] = w;
        self.len += 1;
    }

    /// The i-th newest (0: the newest).
    fn newest(&self, i: usize) -> &Entry {
        &self.e[(self.head + self.len - 1 - i) % WATCH]
    }
}

/// A C_RAND's Service_Kind by name (361-4 table 7.26); "" not one the page names.
fn service(sk: u8, so: u8) -> &'static [u8] {
    match sk {
        0 => b"private_voice",
        1 => b"group_voice",
        2 => b"private_data",
        3 => b"group_data",
        4 => b"private_udt",
        5 => b"group_udt",
        6 => b"udt_poll",
        7 => b"status",
        8 => b"divert",
        9 => b"call_answer",
        10 => b"duplex",
        13 => b"supplementary",
        14 if so & SO_REG == 0 => b"deregistration",
        14 => b"registration",
        15 => b"cancel",
        _ => b"",
    }
}

fn pdu_name(op: u8, reason: u8) -> &'static [u8] {
    match op {
        OP_ACKD => [&b"C_NACKD"[..], b"C_ACKD", b"C_QACKD", b"C_WACKD"][usize::from(reason_type(reason))],
        OP_AHOY => b"C_AHOY",
        OP_PV_GRANT | OP_TV_GRANT | OP_BTV_GRANT => b"grant",
        OP_MOVE => b"C_MOVE",
        _ => b"",
    }
}

fn close_why(why: u8) -> &'static [u8] {
    match why {
        t3::CLOSE_HANG => b"hang",
        t3::CLOSE_TIMER => b"timer",
        t3::CLOSE_DISCON => b"disconnect",
        t3::CLOSE_CMD => b"command",
        t3::CLOSE_WITHDRAW => b"withdrawn",
        t3::CLOSE_PREEMPT => b"preempted",
        t3::CLOSE_INTR => b"interrupted",
        _ => b"",
    }
}

fn bool_(o: &mut Out, key: &[u8], v: bool) {
    o.bytes(key);
    o.bytes(if v { b"true" } else { b"false" });
}

fn int(o: &mut Out, key: &[u8], v: i64) {
    o.bytes(key);
    o.int(v, 0);
}

fn str_(o: &mut Out, key: &[u8], v: &[u8]) {
    o.bytes(key);
    o.byte(b'"');
    o.bytes(v);
    o.byte(b'"');
}

/// A payload channel as carrier and slot, both from 1.
fn chan(o: &mut Out, ch: u8) {
    int(o, b",\"carrier\":", i64::from(ch / 2) + 1);
    int(o, b",\"slot\":", i64::from(ch % 2) + 1);
}

fn entry_json(o: &mut Out, w: &Entry) {
    const REG: [&[u8]; 9] =
        [b"?", b"register", b"deregister", b"expire", b"deny", b"refuse", b"auth_ok", b"auth_fail", b"auth_none"];
    const QUEUE: [&[u8]; 4] = [b"?", b"queued", b"dequeued", b"dropped"];
    int(o, b"{\"seq\":", i64::from(w.seq));
    int(o, b",\"t\":", w.t_ms);
    let group = w.flags & t3::F_GROUP != 0;
    match w.kind {
        t3::ACT_HEARD => {
            str_(o, b",\"what\":", b"heard");
            int(o, b",\"id\":", i64::from(w.src));
            let s = service(w.svc, w.why);
            if s.is_empty() {
                int(o, b",\"kind\":", i64::from(w.svc));
            } else {
                str_(o, b",\"service\":", s);
            }
            if w.svc == SK_REG && w.why & SO_REG != 0 {
                // what it registers to (TRGT_ADR_CNTS, table 6.9): a talkgroup, none (ADRNULL), a list to come
                match w.flags >> 2 {
                    1 if w.dst != ADRNULL => int(o, b",\"tg\":", i64::from(w.dst)),
                    1 => bool_(o, b",\"no_tg\":", true),
                    2 => bool_(o, b",\"tg_list\":", true),
                    _ => {}
                }
            } else if w.svc != SK_REG {
                int(o, b",\"to\":", i64::from(w.dst));
            }
            let a: &[u8] = match w.op {
                t3::HEARD_ANSWERED => b"sent",
                t3::HEARD_OWN_SLOT => b"own_slot",
                _ => b"none",
            };
            str_(o, b",\"answer\":", a);
            if w.reason == t3::HEARD_OTHER_SYSTEM {
                str_(o, b",\"note\":", b"other_system");
            }
        }
        t3::ACT_ANSWER => {
            str_(o, b",\"what\":", b"answer");
            int(o, b",\"id\":", i64::from(w.src));
            let p = pdu_name(w.op, w.reason);
            if p.is_empty() {
                int(o, b",\"opcode\":", i64::from(w.op));
            } else {
                str_(o, b",\"pdu\":", p);
            }
            if w.op == OP_ACKD {
                int(o, b",\"reason\":", i64::from(w.reason));
            }
            int(o, b",\"after_ms\":", i64::from(w.r#ref) * 30);
        }
        t3::ACT_REG => {
            str_(o, b",\"what\":", REG[if usize::from(w.op) < REG.len() { usize::from(w.op) } else { 0 }]);
            int(o, b",\"id\":", i64::from(w.src));
            if w.dst != 0 {
                int(o, b",\"tg\":", i64::from(w.dst));
            }
            if w.reason != 0 {
                int(o, b",\"reason\":", i64::from(w.reason));
            }
        }
        t3::ACT_GRANT => {
            str_(o, b",\"what\":", b"grant");
            int(o, b",\"id\":", i64::from(w.src));
            int(o, b",\"to\":", i64::from(w.dst));
            bool_(o, b",\"group\":", group);
            chan(o, w.ch);
            if w.flags & t3::F_LATE != 0 {
                bool_(o, b",\"late\":", true);
            }
            if w.flags & t3::F_NET != 0 {
                bool_(o, b",\"net\":", true);
            }
        }
        t3::ACT_QUEUE => {
            str_(o, b",\"what\":", QUEUE[usize::from(w.op.min(3))]);
            int(o, b",\"id\":", i64::from(w.src));
            int(o, b",\"to\":", i64::from(w.dst));
            bool_(o, b",\"group\":", group);
            if w.op == t3::QUEUE_DROP {
                int(o, b",\"reason\":", i64::from(w.reason));
            }
        }
        W_PHONE => {
            const OP: [&[u8]; 7] = [b"?", b"dial", b"connect", b"alerting", b"failed", b"end", b"cancel"];
            str_(o, b",\"what\":", b"phone");
            str_(o, b",\"op\":", OP[usize::from(w.op).min(OP.len() - 1)]);
            int(o, b",\"id\":", i64::from(w.src));
            int(o, b",\"to\":", i64::from(w.dst));
            if w.op == t3::PH_CONNECT || w.op == t3::PH_END {
                chan(o, w.ch);
            }
            if w.op == t3::PH_FAILED {
                int(o, b",\"reason\":", i64::from(w.reason));
            }
            if w.op == t3::PH_END {
                let why = close_why(w.why);
                if !why.is_empty() {
                    str_(o, b",\"why\":", why);
                }
            }
        }
        t3::ACT_REFUSE => {
            str_(o, b",\"what\":", b"refuse");
            int(o, b",\"id\":", i64::from(w.src));
            int(o, b",\"reason\":", i64::from(w.reason));
        }
        _ => {
            str_(o, b",\"what\":", b"end");
            int(o, b",\"id\":", i64::from(w.src));
            int(o, b",\"to\":", i64::from(w.dst));
            bool_(o, b",\"group\":", group);
            chan(o, w.ch);
            let why = close_why(w.why);
            if !why.is_empty() {
                str_(o, b",\"why\":", why);
            }
        }
    }
    o.byte(b'}');
}

fn radio_json(o: &mut Out, v: &t3::RadioView) {
    const HOW: [&[u8]; 4] = [b"?", b"register", b"call", b"loaded"];
    const STATE: [&[u8]; 5] = [b"idle", b"talking", b"call", b"group", b"setup"];
    let r = &v.rec;
    int(o, b"{\"id\":", i64::from(r.id));
    o.bytes(b",\"tgs\":[");
    for (j, &tg) in r.tgs().iter().enumerate() {
        if j > 0 {
            o.byte(b',');
        }
        o.int(i64::from(tg), 0);
    }
    o.byte(b']');
    if r.sub_tg != 0 {
        int(o, b",\"sub\":", i64::from(r.sub_tg));
    }
    str_(o, b",\"how\":", HOW[usize::from(r.how.min(3))]);
    int(o, b",\"registered\":", v.reg_ms);
    int(o, b",\"heard\":", r.at_ms);
    int(o, b",\"expires\":", r.exp_ms);
    if v.demanded {
        bool_(o, b",\"demanded\":", true);
    }
    if r.ps_rq != 0 {
        int(o, b",\"power_save\":", i64::from(r.ps_rq));
    }
    str_(o, b",\"state\":", STATE[usize::from(v.role.min(4))]);
    if v.ch >= 0 {
        chan(o, v.ch as u8);
        int(o, b",\"peer\":", i64::from(v.peer));
        bool_(o, b",\"group\":", v.group);
    }
    o.byte(b'}');
}

/// Appends piece to out at *n when it fits with room left for the document's end; false when it doesn't.
fn append(out: &mut [u8], n: &mut usize, piece: &[u8], keep: usize) -> bool {
    if *n + piece.len() + keep > out.len() {
        return false;
    }
    out[*n..*n + piece.len()].copy_from_slice(piece);
    *n += piece.len();
    true
}

/// One piece of the document, written with f into a buffer of its own; None when it overflowed.
fn piece(buf: &mut [u8], f: impl FnOnce(&mut Out)) -> Option<usize> {
    let mut o = Out::new(buf);
    f(&mut o);
    (o.n <= o.buf.len()).then_some(o.n)
}

/// The document (interfaces-http.md, GET /api/trunk), NUL terminated; its length, 0 when cap can't hold its frame.
pub unsafe fn web_json(u: *const Unit, out: &mut [u8]) -> usize {
    const KEEP: usize = 128; // after the radios: the activity's head and the document's end
    let site = &*(*u).site;
    let st = site.status();
    let c = &(*u).cfg;
    let mut n = 0;
    let mut b = [0u8; 512];
    let Some(k) = piece(&mut b, |o| {
        int(o, b"{\"now\":", (*u).now_ms);
        int(o, b",\"regs\":", i64::from(st.regs));
        int(o, b",\"rand\":", i64::from(st.rand));
        int(o, b",\"collisions\":", i64::from(st.collisions));
        int(o, b",\"grants\":", i64::from(st.grants));
        int(o, b",\"refused\":", i64::from(st.refused));
        int(o, b",\"queue\":", i64::from(st.queue));
        o.bytes(b",\"carriers\":[");
        for (i, k) in c.carriers.iter().take(usize::from(c.ncarriers).min(CARRIERS)).enumerate() {
            o.bytes(if i > 0 { b",{" } else { b"{" });
            int(o, b"\"chan\":", i64::from(k.chan));
            int(o, b",\"out\":", i64::from(k.tx_hz));
            int(o, b",\"in\":", i64::from(k.rx_hz));
            bool_(o, b",\"tscc\":", k.tscc != 0);
            bool_(o, b",\"enabled\":", k.enabled != 0);
            o.byte(b'}');
        }
        o.bytes(b"],\"radios\":[");
    }) else {
        return 0;
    };
    if !append(out, &mut n, &b[..k], KEEP) {
        return 0;
    }
    // the most recently heard, newest first: a sorted list of (heard, slot) kept to WEB_RADIOS
    let mut top = [(0i64, 0u16); WEB_RADIOS];
    let mut nt = 0;
    for i in 0..t3::REGS {
        let Some(at) = site.reg_heard(i) else { continue };
        if nt == WEB_RADIOS && at <= top[nt - 1].0 {
            continue;
        }
        let mut j = nt.min(WEB_RADIOS - 1);
        while j > 0 && top[j - 1].0 < at {
            top[j] = top[j - 1];
            j -= 1;
        }
        top[j] = (at, i as u16);
        nt = (nt + 1).min(WEB_RADIOS);
    }
    let mut shown = 0i64;
    for &(_, i) in &top[..nt] {
        let Some(v) = site.radio_view(usize::from(i)) else { continue };
        let Some(k) = piece(&mut b, |o| {
            if shown > 0 {
                o.byte(b',');
            }
            radio_json(o, &v);
        }) else {
            continue;
        };
        if !append(out, &mut n, &b[..k], KEEP) {
            break;
        }
        shown += 1;
    }
    let w = &(*u).watch;
    let Some(k) = piece(&mut b, |o| {
        int(o, b"],\"radios_left_out\":", i64::from(st.regs).saturating_sub(shown));
        int(o, b",\"seq\":", i64::from(w.seq));
        o.bytes(b",\"activity\":[");
    }) else {
        return 0;
    };
    if !append(out, &mut n, &b[..k], 3) {
        return 0;
    }
    let mut listed = 0;
    for i in 0..w.len {
        let Some(k) = piece(&mut b, |o| {
            if listed > 0 {
                o.byte(b',');
            }
            entry_json(o, w.newest(i));
        }) else {
            continue;
        };
        if !append(out, &mut n, &b[..k], 3) {
            break;
        }
        listed += 1;
    }
    if !append(out, &mut n, b"]}\0", 0) {
        return 0;
    }
    n - 1
}

#[no_mangle]
pub unsafe extern "C" fn rdof_t3unit_web_json(u: *const Unit, out: *mut c_char, cap: usize) -> usize {
    if u.is_null() || out.is_null() || cap == 0 {
        return 0;
    }
    let o = core::slice::from_raw_parts_mut(out.cast::<u8>(), cap);
    let n = web_json(u, o);
    if n == 0 {
        o[0] = 0;
    }
    n
}

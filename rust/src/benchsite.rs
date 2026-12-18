// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The bench's test site (rdof/benchsite.h, docs/spec/bench-api.md 14.13): a site op's request made into the settings
//! the gateway restarts with, from its own settings with their frequencies, apps and networks left out. Rust only.
//!
//! The request and the settings are untrusted text: every field is checked, and the settings parse decides the rest.

use core::ffi::{c_char, c_int, CStr};

use crate::bits::{slice, slice_mut};
use crate::ffi::snprintf;
use crate::jsonp::{
    rdof_jat, rdof_jget, rdof_jnode, rdof_jparse, rdof_jsonc_strip, JDoc, JNode, RDOF_JARR, RDOF_JBOOL, RDOF_JNUM,
    RDOF_JOBJ, RDOF_JSTR,
};
use crate::text::Out;

const CARRIERS: usize = 4; // RDOF_T3_CARRIERS
const AIR_MS: i64 = 64; // RDOF_T3SIM_MS
const SECONDS: f64 = 1800.0;
const SECONDS_MAX: f64 = 14400.0;
const AMBE_FRAMES: usize = 4096; // what rdofradio_t3.c's act_ambe holds

/// rdof_benchsite_t
#[repr(C)]
pub struct RdofBenchsite {
    pub seconds: f64,
    pub air_ms: c_int,
    pub air_id: u32,
    pub air_tg: u32,
    pub ncar: c_int,
    pub out_mhz: [f64; CARRIERS],
}

/// A parsed document in its share of the caller's work area.
struct Doc {
    d: JDoc,
    root: c_int,
}

impl Doc {
    fn node(&self, i: c_int) -> Option<&JNode> {
        unsafe { rdof_jnode(&self.d, i).as_ref() }
    }
    fn get(&self, obj: c_int, key: &CStr) -> c_int {
        unsafe { rdof_jget(&self.d, obj, key.as_ptr()) }
    }
    fn at(&self, node: c_int, i: c_int) -> c_int {
        unsafe { rdof_jat(&self.d, node, i) }
    }
    fn key(&self, i: c_int) -> &[u8] {
        match self.node(i) {
            Some(n) if !n.key.is_null() => unsafe { CStr::from_ptr(n.key) }.to_bytes(),
            _ => b"",
        }
    }
    fn str(&self, i: c_int) -> Option<&[u8]> {
        self.node(i).filter(|n| n.type_ == RDOF_JSTR).map(|n| unsafe { CStr::from_ptr(n.str_) }.to_bytes())
    }
    fn num(&self, i: c_int) -> Option<f64> {
        self.node(i).filter(|n| n.type_ == RDOF_JNUM).map(|n| n.num)
    }
    fn kind(&self, i: c_int) -> Option<u32> {
        self.node(i).map(|n| n.type_)
    }
    fn count(&self, i: c_int) -> c_int {
        self.node(i).map_or(0, |n| n.count)
    }
}

/// Carve a document out of work (its nodes, then its strings) and parse text into it.
unsafe fn parse(work: &mut &mut [u8], text: &[u8], nodes: usize) -> Result<Doc, [u8; 64]> {
    let w = core::mem::take(work);
    let pad = w.as_ptr().align_offset(core::mem::align_of::<JNode>());
    let nbytes = nodes * core::mem::size_of::<JNode>();
    let sbytes = text.len() + 64;
    if pad + nbytes + sbytes > w.len() {
        let mut e = [0u8; 64];
        e[..12].copy_from_slice(b"no room\0\0\0\0\0");
        return Err(e);
    }
    let (_, w) = w.split_at_mut(pad);
    let (nb, w) = w.split_at_mut(nbytes);
    let (sb, rest) = w.split_at_mut(sbytes);
    *work = rest;
    let mut d = JDoc {
        nodes: nb.as_mut_ptr().cast(),
        max: nodes as c_int,
        n: 0,
        buf: sb.as_mut_ptr().cast(),
        cap: sbytes,
        used: 0,
        error: [0; 64],
    };
    let root = rdof_jparse(&mut d, text.as_ptr().cast(), text.len());
    if root < 0 {
        let mut e = [0u8; 64];
        d.error.iter().zip(e.iter_mut()).for_each(|(&s, t)| *t = s as u8);
        return Err(e);
    }
    Ok(Doc { d, root })
}

fn cstr(b: &[u8]) -> &[u8] {
    &b[..b.iter().position(|&c| c == 0).unwrap_or(b.len())]
}

/// A JSON string's text.
fn put_str(o: &mut Out, s: &[u8]) {
    o.byte(b'"');
    for &c in s {
        match c {
            b'"' | b'\\' => {
                o.byte(b'\\');
                o.byte(c);
            }
            b'\n' => o.bytes(b"\\n"),
            0..=31 => {
                const HEX: &[u8; 16] = b"0123456789abcdef";
                o.bytes(b"\\u00");
                o.byte(HEX[(c >> 4) as usize]);
                o.byte(HEX[(c & 15) as usize]);
            }
            _ => o.byte(c),
        }
    }
    o.byte(b'"');
}

/// A number as %.10g writes it (every settings number is an integer, MHz to the Hz, or a few digits of seconds).
fn put_num(o: &mut Out, v: f64) {
    let mut b = [0u8; 40];
    let n = unsafe { snprintf(b.as_mut_ptr().cast(), b.len(), c"%.10g".as_ptr(), v) };
    o.bytes(&b[..(n.max(0) as usize).min(b.len() - 1)]);
}

/// Node i of d as JSON, whole.
fn put_node(o: &mut Out, d: &Doc, i: c_int) {
    let Some(n) = d.node(i) else {
        o.bytes(b"null");
        return;
    };
    match n.type_ {
        RDOF_JBOOL => o.bytes(if n.b { b"true" } else { b"false" }),
        RDOF_JNUM => put_num(o, n.num),
        RDOF_JSTR => put_str(o, d.str(i).unwrap_or(b"")),
        RDOF_JARR | RDOF_JOBJ => {
            let obj = n.type_ == RDOF_JOBJ;
            o.byte(if obj { b'{' } else { b'[' });
            for k in 0..n.count {
                let c = d.at(i, k);
                if k > 0 {
                    o.byte(b',');
                }
                if obj {
                    put_str(o, d.key(c));
                    o.byte(b':');
                }
                put_node(o, d, c);
            }
            o.byte(if obj { b'}' } else { b']' });
        }
        _ => o.bytes(b"null"),
    }
}

/// The reason, into err.
fn fail(err: &mut [u8], pieces: &[&[u8]], num: Option<f64>) -> usize {
    let mut o = Out::new(err);
    pieces.iter().for_each(|p| o.bytes(p));
    if let Some(v) = num {
        put_num(&mut o, v);
    }
    let n = o.n.min(o.buf.len().saturating_sub(1));
    if !o.buf.is_empty() {
        o.buf[n] = 0;
    }
    0
}

/// An integer field of obj in [lo, hi], or dflt when absent; None when it's there and not one.
fn int_of(d: &Doc, obj: c_int, key: &CStr, dflt: i64, lo: i64, hi: i64) -> Option<i64> {
    let i = d.get(obj, key);
    if i < 0 {
        return Some(dflt);
    }
    d.num(i).filter(|&v| v >= lo as f64 && v <= hi as f64 && v == (v as i64) as f64).map(|v| v as i64)
}

const SKIP_BASE: [&[u8]; 6] = [b"version", b"frequencies", b"apps", b"networks", b"devices", b"defaults"];

#[no_mangle]
pub unsafe extern "C" fn rdof_benchsite_config(
    base: *const c_char,
    blen: usize,
    req: *const c_char,
    rlen: usize,
    work: *mut u8,
    wcap: usize,
    out: *mut c_char,
    cap: usize,
    s: &mut RdofBenchsite,
    err: *mut c_char,
    ecap: usize,
) -> usize {
    let err = slice_mut(err.cast(), ecap);
    let mut w = slice_mut(work, wcap);
    // the settings without their comments, in the work area's front
    if blen + 1 > w.len() {
        return fail(err, &[b"the settings are too long"], None);
    }
    let (bt, rest) = w.split_at_mut(blen + 1);
    w = rest;
    let bn = rdof_jsonc_strip(base, blen, bt.as_mut_ptr().cast());
    let b = match parse(&mut w, &bt[..bn], 2048) {
        Ok(d) => d,
        Err(e) => return fail(err, &[b"the settings: ", cstr(&e)], None),
    };
    let r = match parse(&mut w, slice(req.cast(), rlen), 512) {
        Ok(d) => d,
        Err(e) => return fail(err, &[b"the request: ", cstr(&e)], None),
    };
    if b.kind(b.root) != Some(RDOF_JOBJ) || r.kind(r.root) != Some(RDOF_JOBJ) {
        return fail(err, &[b"the settings and the request are JSON objects"], None);
    }
    match r.str(r.get(r.root, c"kind")) {
        None if r.get(r.root, c"kind") < 0 => {}
        Some(b"t3") => {}
        Some(b"p25") => {
            return fail(err, &[b"kind p25: a P25 site is the tx op's p25 mode with carriers (section 14.6)"], None)
        }
        _ => return fail(err, &[b"kind: t3, a DMR Tier III site"], None),
    }
    // the fields the gateway's own start takes
    let sec = r.get(r.root, c"seconds");
    s.seconds = if sec < 0 { SECONDS } else { r.num(sec).unwrap_or(-1.0) };
    if !(10.0..=SECONDS_MAX).contains(&s.seconds) {
        return fail(err, &[b"seconds: 10 to 14400"], None);
    }
    let Some(air_ms) = int_of(&r, r.root, c"air_ms", 0, 0, AIR_MS) else {
        return fail(err, &[b"air_ms: 0 to 64"], None);
    };
    let Some(air_id) = int_of(&r, r.root, c"air_id", 1000001, 1, 0xFFFFEF - AIR_MS) else {
        return fail(err, &[b"air_id: an MS ID"], None);
    };
    let Some(air_tg) = int_of(&r, r.root, c"air_tg", 1, 1, 0xFFFFEF) else {
        return fail(err, &[b"air_tg: a talkgroup"], None);
    };
    let bcc = b.num(b.get(b.get(b.root, c"defaults"), c"cc")).filter(|v| (0.0..=15.0).contains(v)).unwrap_or(1.0);
    let Some(cc) = int_of(&r, r.root, c"cc", bcc as i64, 0, 15) else {
        return fail(err, &[b"cc: 0 to 15"], None);
    };
    (s.air_ms, s.air_id, s.air_tg) = (air_ms as c_int, air_id as u32, air_tg as u32);
    let ca = r.get(r.root, c"carriers");
    let ncar = r.count(ca) as usize;
    if r.kind(ca) != Some(RDOF_JARR) || ncar == 0 || ncar > CARRIERS {
        return fail(err, &[b"carriers: 1 to 4 ({\"out\": MHz, \"in\": MHz, \"chan\": N, \"tscc\": true})"], None);
    }
    let mut any_tscc = false;
    for k in 0..ncar {
        let c = r.at(ca, k as c_int);
        let ok = r.kind(c) == Some(RDOF_JOBJ)
            && [c"out", c"in"].iter().all(|f| r.num(r.get(c, f)).is_some_and(|v| v > 1.0 && v < 6000.0));
        if !ok {
            return fail(err, &[b"carrier ", &[b'1' + k as u8], b": out and in in MHz"], None);
        }
        if int_of(&r, c, c"chan", 1, 1, 4095).is_none() {
            return fail(err, &[b"carrier ", &[b'1' + k as u8], b": chan 1 to 4095"], None);
        }
        let t = r.get(c, c"tscc");
        any_tscc |= t >= 0 && r.node(t).is_some_and(|n| n.type_ == RDOF_JBOOL && n.b);
        s.out_mhz[k] = r.num(r.get(c, c"out")).unwrap_or(0.0);
    }
    s.ncar = ncar as c_int;
    let am = r.get(r.root, c"air_ambe_hex");
    if am >= 0 && !r.str(am).is_some_and(|h| ambe_ok(h)) {
        return fail(err, &[b"air_ambe_hex: AMBE+2 frames, 9 octets each in hex, 4096 at most"], None);
    }
    let t3 = r.get(r.root, c"tier3");
    if t3 >= 0 && r.kind(t3) != Some(RDOF_JOBJ) {
        return fail(err, &[b"tier3: the tier3 app's settings, an object"], None);
    }
    for k in 0..r.count(t3) {
        let key = r.key(r.at(t3, k));
        if key == b"carriers" || key == b"type" || key == b"name" {
            return fail(err, &[b"tier3: the site op sets ", key], None);
        }
    }
    // the settings' SDR, the first one, sends every carrier
    let devs = b.get(b.root, c"devices");
    let sdr = (0..b.count(devs)).map(|k| b.at(devs, k)).find(|&d| b.str(b.get(d, c"kind")) == Some(b"sdr"));

    let mut o = Out::new(slice_mut(out.cast(), cap));
    o.bytes(b"{\"version\":3");
    for k in 0..b.count(b.root) {
        let c = b.at(b.root, k);
        let key = b.key(c);
        if SKIP_BASE.contains(&key) {
            continue;
        }
        o.byte(b',');
        put_str(&mut o, key);
        o.byte(b':');
        put_node(&mut o, &b, c);
    }
    o.bytes(b",\"defaults\":{\"cc\":");
    o.int(cc, 0);
    o.bytes(b"},\"devices\":[{");
    let mut first = true;
    if let Some(d) = sdr {
        for k in 0..b.count(d) {
            let c = b.at(d, k);
            let key = b.key(c);
            if key == b"tx" || key == b"transmits" {
                continue;
            }
            if !first {
                o.byte(b',');
            }
            first = false;
            put_str(&mut o, key);
            o.byte(b':');
            put_node(&mut o, &b, c);
        }
    } else {
        o.bytes(b"\"name\":\"sdr\",\"kind\":\"sdr\",\"driver\":\"iio\",\"match\":{\"uri\":\"local:\"}");
        first = false;
    }
    if !first {
        o.byte(b',');
    }
    o.bytes(b"\"tx\":{\"carriers\":");
    o.int(ncar as i64, 0);
    o.bytes(b"},\"transmits\":[");
    for k in 0..ncar {
        o.bytes(if k > 0 { b",\"S" } else { b"\"S" });
        o.int(k as i64 + 1, 0);
        o.bytes(b"-OUT\"");
    }
    o.bytes(b"]}],\"frequencies\":[");
    for k in 0..ncar {
        let c = r.at(ca, k as c_int);
        for (f, name, rx) in [(c"out", b"-OUT", false), (c"in", b"-IN\0", true)] {
            if k > 0 || rx {
                o.byte(b',');
            }
            o.bytes(b"{\"name\":\"S");
            o.int(k as i64 + 1, 0);
            o.bytes(cstr(name));
            o.bytes(b"\",\"freq\":");
            put_num(&mut o, r.num(r.get(c, f)).unwrap_or(0.0));
            if rx {
                o.bytes(b",\"tx\":false");
            }
            o.byte(b'}');
        }
    }
    o.bytes(b"],\"apps\":[{\"name\":\"BENCH-SITE\",\"type\":\"tier3\",\"carriers\":[");
    for k in 0..ncar {
        let c = r.at(ca, k as c_int);
        let t = r.get(c, c"tscc");
        let tscc = if t >= 0 { r.node(t).is_some_and(|n| n.type_ == RDOF_JBOOL && n.b) } else { !any_tscc && k == 0 };
        o.bytes(if k > 0 { b",{\"out\":\"S" } else { b"{\"out\":\"S" });
        o.int(k as i64 + 1, 0);
        o.bytes(b"-OUT\",\"in\":\"S");
        o.int(k as i64 + 1, 0);
        o.bytes(b"-IN\",\"chan\":");
        o.int(int_of(&r, c, c"chan", k as i64 + 1, 1, 4095).unwrap_or(1), 0);
        if tscc {
            o.bytes(b",\"tscc\":true");
        }
        o.byte(b'}');
    }
    o.byte(b']');
    let has = |key: &CStr| t3 >= 0 && r.get(t3, key) >= 0;
    if !has(c"system") {
        o.bytes(b",\"system\":{\"model\":\"small\",\"net\":5,\"site\":1,\"par\":\"ab\"}");
    }
    if !has(c"registration") {
        o.bytes(b",\"registration\":\"open\"");
    }
    for k in 0..r.count(t3) {
        let c = r.at(t3, k);
        o.byte(b',');
        put_str(&mut o, r.key(c));
        o.byte(b':');
        put_node(&mut o, &r, c);
    }
    o.bytes(b"}]");
    // the network only when asked: the settings' MQTT network, as they have it
    let net = r.get(r.root, c"network");
    if net >= 0 && r.node(net).is_some_and(|n| n.type_ == RDOF_JBOOL && n.b) {
        let nets = b.get(b.root, c"networks");
        if b.count(nets) == 0 {
            return fail(err, &[b"network: the settings have no network"], None);
        }
        o.bytes(b",\"networks\":");
        put_node(&mut o, &b, nets);
    }
    o.byte(b'}');
    if o.n >= o.buf.len() {
        return fail(err, &[b"the site's settings are longer than "], Some(cap as f64));
    }
    let n = o.n;
    o.buf[n] = 0;
    n
}

fn hex(c: u8) -> Option<u8> {
    match c {
        b'0'..=b'9' => Some(c - b'0'),
        b'a'..=b'f' => Some(c - b'a' + 10),
        b'A'..=b'F' => Some(c - b'A' + 10),
        _ => None,
    }
}

fn ambe_ok(h: &[u8]) -> bool {
    !h.is_empty() && h.len() % 18 == 0 && h.len() / 18 <= AMBE_FRAMES && h.iter().all(|&c| hex(c).is_some())
}

/// The request's air_ambe_hex (the air MSs' voice, AMBE+2 frames of 9 octets) into out: the octets, 0 with none or
/// a bad one (rdof_benchsite_config refuses those).
#[no_mangle]
pub unsafe extern "C" fn rdof_benchsite_ambe(
    req: *const c_char,
    rlen: usize,
    work: *mut u8,
    wcap: usize,
    out: *mut u8,
    cap: usize,
) -> usize {
    let mut w = slice_mut(work, wcap);
    let Ok(r) = parse(&mut w, slice(req.cast(), rlen), 512) else {
        return 0;
    };
    let Some(h) = r.str(r.get(r.root, c"air_ambe_hex")).filter(|h| ambe_ok(h) && h.len() / 2 <= cap) else {
        return 0;
    };
    let out = slice_mut(out, cap);
    for (i, p) in h.chunks(2).enumerate() {
        out[i] = hex(p[0]).unwrap_or(0) << 4 | hex(p[1]).unwrap_or(0);
    }
    h.len() / 2
}

#[cfg(test)]
mod tests {
    use super::*;

    fn run(base: &str, req: &str) -> Result<(String, RdofBenchsite), String> {
        let mut work = vec![0u8; 1 << 20];
        let mut out = vec![0u8; 1 << 14];
        let mut err = [0u8; 200];
        let mut s = RdofBenchsite { seconds: 0.0, air_ms: 0, air_id: 0, air_tg: 0, ncar: 0, out_mhz: [0.0; 4] };
        let n = unsafe {
            rdof_benchsite_config(
                base.as_ptr().cast(),
                base.len(),
                req.as_ptr().cast(),
                req.len(),
                work.as_mut_ptr(),
                work.len(),
                out.as_mut_ptr().cast(),
                out.len(),
                &mut s,
                err.as_mut_ptr().cast(),
                err.len(),
            )
        };
        if n == 0 {
            Err(String::from_utf8_lossy(cstr(&err)).into_owned())
        } else {
            Ok((String::from_utf8(out[..n].to_vec()).unwrap(), s))
        }
    }

    const BASE: &str = r#"{
  "version": 3, "name": "mon", "id": 9990116, "callsign": "N0CALL",
  "defaults": {"cc": 2, "ts": 1},
  // the bench's own
  "ntp": {"servers": "a b", "poll_s": 16},
  "devices": [{"name": "pluto", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}}],
  "frequencies": [{"name": "A", "freq": 438.25}],
}"#;

    #[test]
    fn one_carrier() {
        let (t, s) = run(BASE, r#"{"op":"site","action":"start","carriers":[{"out":438.25,"in":433.25}],
            "air_ms":2,"tier3":{"services":{"composite_tscc":true},"timers":{"hang_s":3}}}"#)
        .unwrap();
        assert_eq!(
            t,
            concat!(
                r#"{"version":3,"name":"mon","id":9990116,"callsign":"N0CALL","ntp":{"servers":"a b","poll_s":16},"#,
                r#""defaults":{"cc":2},"devices":[{"name":"pluto","kind":"sdr","driver":"iio","match":{"uri":"#,
                r#""local:"},"tx":{"carriers":1},"transmits":["S1-OUT"]}],"frequencies":[{"name":"S1-OUT","#,
                r#""freq":438.25},{"name":"S1-IN","freq":433.25,"tx":false}],"apps":[{"name":"BENCH-SITE","#,
                r#""type":"tier3","carriers":[{"out":"S1-OUT","in":"S1-IN","chan":1,"tscc":true}],"system":"#,
                r#"{"model":"small","net":5,"site":1,"par":"ab"},"registration":"open","services":"#,
                r#"{"composite_tscc":true},"timers":{"hang_s":3}}]}"#
            )
        );
        assert_eq!((s.seconds, s.air_ms, s.air_id, s.air_tg, s.ncar), (1800.0, 2, 1000001, 1, 1));
        assert_eq!(s.out_mhz[0], 438.25);
    }

    #[test]
    fn two_carriers() {
        let (t, s) = run(BASE, r#"{"carriers":[{"out":438.25,"in":433.25,"chan":1},{"out":438.5,"in":433.5,"chan":2}],
            "tier3":{"system":{"model":"small","net":5,"site":2,"par":"ab"}},"seconds":600,"air_tg":9}"#)
        .unwrap();
        assert!(t.contains(r#""tx":{"carriers":2},"transmits":["S1-OUT","S2-OUT"]"#), "{t}");
        assert!(t.contains(concat!(
            r#"{"out":"S1-OUT","in":"S1-IN","chan":1,"tscc":true},"#,
            r#"{"out":"S2-OUT","in":"S2-IN","chan":2}"#
        )));
        assert!(t.contains(r#""system":{"model":"small","net":5,"site":2,"par":"ab"}"#) && !t.contains("\"site\":1"));
        assert_eq!((s.seconds, s.ncar, s.air_tg, s.out_mhz[1]), (600.0, 2, 9, 438.5));
    }

    #[test]
    fn refusals() {
        let bad = |req: &str| run(BASE, req).err().expect("refused");
        assert!(bad(r#"{"carriers":[]}"#).starts_with("carriers: 1 to 4"));
        assert!(bad(r#"{"carriers":[{"out":438.25}]}"#).starts_with("carrier 1: out and in"));
        assert!(bad(r#"{"kind":"p25","carriers":[{"out":438.25,"in":433.25}]}"#).contains("tx op's p25 mode"));
        assert!(bad(r#"{"carriers":[{"out":438.25,"in":433.25}],"seconds":5}"#).starts_with("seconds"));
        assert!(bad(r#"{"carriers":[{"out":438.25,"in":433.25}],"tier3":{"carriers":[]}}"#).contains("sets carriers"));
        assert!(bad(r#"{"carriers":[{"out":438.25,"in":433.25}],"network":true}"#).contains("no network"));
        assert!(bad(r#"{"carriers":[{"out":438.25,"in":433.25}],"air_ms":65}"#).starts_with("air_ms"));
        assert!(bad("{nope").starts_with("the request: "));
    }

    #[test]
    fn ambe() {
        let one = "00112233445566778899aabbccddeeff0011";
        let req = format!(r#"{{"carriers":[{{"out":438.25,"in":433.25}}],"air_ambe_hex":"{one}{one}"}}"#);
        assert!(run(BASE, &req).is_ok());
        let mut work = vec![0u8; 1 << 18];
        let mut out = [0u8; 64];
        let n = unsafe {
            rdof_benchsite_ambe(req.as_ptr().cast(), req.len(), work.as_mut_ptr(), work.len(), out.as_mut_ptr(), 64)
        };
        assert_eq!((n, out[0], out[1], out[17], out[18]), (36, 0x00, 0x11, 0x11, 0x00));
        let bad = r#"{"carriers":[{"out":438.25,"in":433.25}],"air_ambe_hex":"0011"}"#;
        assert!(run(BASE, bad).err().expect("refused").starts_with("air_ambe_hex"));
    }

    #[test]
    fn no_sdr_in_the_settings() {
        let (t, _) = run(r#"{"version":3,"name":"x"}"#, r#"{"carriers":[{"out":438.25,"in":433.25}]}"#).unwrap();
        assert!(t.contains(r#""devices":[{"name":"sdr","kind":"sdr","driver":"iio","match":{"uri":"local:"},"tx""#));
        assert!(t.contains(r#""defaults":{"cc":1}"#), "{t}");
    }
}

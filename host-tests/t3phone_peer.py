#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""The far side of a trunked site's phone calls for e2e_t3_phone.sh (docs/spec/fw/tier3.md 3.23), on this host:

- a SIP server (RFC 3261) that challenges the site's REGISTER and INVITE (RFC 2617 digest, password "secret") and
  answers each call the site places after ringing (the first "out", the next "out2", ...);
- the far phone: a 1 kHz tone by RTP (G.711) into each call, the site's RTP counted, and two calls to the site, one to
  MS 1000002 by number, one to the site's own number that dials MS 1000001 by RFC 4733 events (then #);
- a network vocoder speaking DVSI's AMBE-3000 packets over UDP: speech becomes a fixed frame, a frame becomes
  PCM of 1000s; its sessions (client addresses) counted.

INBOUND_AT or OVERDIAL_AT past SECONDS: that call isn't made.

  python3 t3phone_peer.py BASE_PORT SITE_SIP_PORT SECONDS INBOUND_AT OVERDIAL_AT

BASE_PORT: SIP; +1 RTP; +3 the vocoder. Prints what happened, one line each.
"""
import hashlib
import math
import os
import random
import select
import socket
import struct
import sys
import time

BASE, SITE_SIP = int(sys.argv[1]), int(sys.argv[2])
SECS, IN_AT, OD_AT = float(sys.argv[3]), float(sys.argv[4]), float(sys.argv[5])
LOSE_EVERY = int(os.environ.get("RDOF_PEER_LOSE_EVERY", "0"))  # every this many encode answers lost: 0 none
HOST = "127.0.0.1"
REALM, PASSWORD = "sip.example.com", "secret"
FRAME = bytes([0x5A, 0xC3, 0x0F, 0x96, 0x3C, 0xA5, 0x69, 0x0F, 0xF0])

sip = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sip.bind((HOST, BASE))
rtp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rtp.bind((HOST, BASE + 1))
voc = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
voc.bind((HOST, BASE + 3))
t0 = time.monotonic()


def say(s):
    print("%6.2f %s" % (now(), s), flush=True)


def now():
    return time.monotonic() - t0


# ── G.711 ──

def ulaw(s):
    sign = 0x80 if s < 0 else 0
    m = min(abs(s), 32635) + 0x84
    e = max(0, min(7, m.bit_length() - 8))
    return ~(sign | e << 4 | (m >> (e + 3)) & 15) & 0xFF


def alaw(s):
    s >>= 3
    sign, m = (0x80, s) if s >= 0 else (0, -s - 1)
    if m < 32:
        v = m >> 1
    elif m > 0xFFF:
        v = 0x7F
    else:
        e = m.bit_length() - 5
        v = e << 4 | (m >> e) & 15
    return (sign | v) ^ 0x55


def tone(n0, law):
    return bytes(law(int(8000 * math.sin(2 * math.pi * 1000 * (n0 + i) / 8000))) for i in range(160))


# ── SIP ──

def parse(d):
    head, _, body = d.decode("latin-1").partition("\r\n\r\n")
    lines = head.split("\r\n")
    hdrs = []
    for l in lines[1:]:
        k, _, v = l.partition(":")
        hdrs.append((k.strip().lower(), v.strip()))
    return lines[0], hdrs, body


def hdr(hdrs, name):
    return next((v for k, v in hdrs if k == name), "")


def param(v, name):
    for p in v.replace(",", ";").split(";"):
        k, _, x = p.strip().partition("=")
        if k.strip().lower().split()[-1:] == [name]:
            return x.strip().strip('"')
    return ""


def response(hdrs, code, extra="", body=""):
    out = ["SIP/2.0 " + code]
    out += ["Via: " + v for k, v in hdrs if k == "via"]
    to = hdr(hdrs, "to")
    if "tag=" not in to and not code.startswith("100"):
        to += ";tag=srv"
    out += ["From: " + hdr(hdrs, "from"), "To: " + to, "Call-ID: " + hdr(hdrs, "call-id"),
            "CSeq: " + hdr(hdrs, "cseq")]
    if extra:
        out.append(extra)
    if body:
        out.append("Content-Type: application/sdp")
    out.append("Content-Length: %d" % len(body))
    return ("\r\n".join(out) + "\r\n\r\n" + body).encode()


def digest_ok(method, auth):
    user, nonce, uri = param(auth, "username"), param(auth, "nonce"), param(auth, "uri")
    ha1 = hashlib.md5(("%s:%s:%s" % (user, REALM, PASSWORD)).encode()).hexdigest()
    ha2 = hashlib.md5(("%s:%s" % (method, uri)).encode()).hexdigest()
    if param(auth, "qop") == "auth":
        s = "%s:%s:%s:%s:auth:%s" % (ha1, nonce, param(auth, "nc"), param(auth, "cnonce"), ha2)
    else:
        s = "%s:%s:%s" % (ha1, nonce, ha2)
    return param(auth, "response") == hashlib.md5(s.encode()).hexdigest() and user == "site1"


def sdp(pt):
    name = "PCMA" if pt == 8 else "PCMU"
    return ("v=0\r\no=- 1 1 IN IP4 %s\r\ns=-\r\nc=IN IP4 %s\r\nt=0 0\r\nm=audio %d RTP/AVP %d 101\r\n"
            "a=rtpmap:%d %s/8000\r\na=rtpmap:101 telephone-event/8000\r\n" % (HOST, HOST, BASE + 1, pt, pt, name))


def sdp_port(body):
    for l in body.split("\r\n"):
        if l.startswith("m=audio "):
            return int(l.split()[1])
    return 0


# the calls: "out" the site's to 5550123, "in" ours to 1000002, "od" ours to the site's number (dialed by events)
calls = {}
pending_out = []  # (answer at, headers, source, name): the site's calls ringing here


def call(name):
    return calls.setdefault(name, {"rtp_to": None, "pt": 0, "sent": 0, "got": 0, "voice": 0, "until": 0.0,
                                   "dtmf": "", "dtmf_at": 0.0, "up": False, "cid": "", "to": ""})


def invite_to_site(name, to_user):
    c = call(name)
    c["cid"] = name + "1@peer"
    body = sdp(8)
    m = ("INVITE sip:site1@%s:%d SIP/2.0\r\nVia: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s\r\n"
         "From: <sip:5550100@sip.example.com>;tag=far\r\nTo: <sip:%s@sip.example.com>\r\nCall-ID: %s\r\n"
         "CSeq: 1 INVITE\r\nContact: <sip:5550100@%s:%d>\r\nContent-Type: application/sdp\r\n"
         "Content-Length: %d\r\n\r\n%s" % (HOST, SITE_SIP, HOST, BASE, name, to_user, c["cid"], HOST, BASE,
                                           len(body), body))
    sip.sendto(m.encode(), (HOST, SITE_SIP))
    say("%s: INVITE to %s" % (name, to_user))


def in_dialog(name, method, cseq):
    c = calls[name]
    m = ("%s sip:site1@%s:%d SIP/2.0\r\nVia: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s%d\r\n"
         "From: <sip:5550100@sip.example.com>;tag=far\r\nTo: %s\r\nCall-ID: %s\r\nCSeq: %d %s\r\n"
         "Content-Length: 0\r\n\r\n" % (method, HOST, SITE_SIP, HOST, BASE, method, cseq, c["to"], c["cid"], cseq,
                                         method))
    sip.sendto(m.encode(), (HOST, SITE_SIP))


def on_sip(d, src):
    first, hdrs, body = parse(d)
    method = first.split()[0]
    if first.startswith("SIP/2.0"):
        code = int(first.split()[1])
        cid = hdr(hdrs, "call-id")
        name = next((n for n, c in calls.items() if c["cid"] == cid), None)
        if not name:
            return
        if "BYE" in hdr(hdrs, "cseq"):
            say("%s: BYE answered %d" % (name, code))
            return
        if "INVITE" not in hdr(hdrs, "cseq"):
            return
        c = calls[name]
        if code == 180:
            say("%s: ringing" % name)
        elif code == 200 and not c["up"]:
            c["up"] = True
            c["to"] = hdr(hdrs, "to")
            c["rtp_to"] = (HOST, sdp_port(body))
            c["pt"] = 8
            c["until"] = now() + 4
            if name == "od":
                c["dtmf"], c["dtmf_at"] = "1000001#", now() + 0.3
            in_dialog(name, "ACK", 1)
            say("%s: answered, the site's RTP on %d" % (name, c["rtp_to"][1]))
        elif code >= 300:
            say("%s: refused %d" % (name, code))
        return
    if method == "REGISTER":
        auth = hdr(hdrs, "authorization")
        if not auth:
            chal = 'WWW-Authenticate: Digest realm="%s", nonce="r%d", qop="auth"' % (REALM, random.randrange(1 << 30))
            sip.sendto(response(hdrs, "401 Unauthorized", chal), src)
        elif digest_ok("REGISTER", auth):
            sip.sendto(response(hdrs, "200 OK", "Expires: 300"), src)
            say("register: ok")
        else:
            sip.sendto(response(hdrs, "403 Forbidden"), src)
            say("register: bad digest")
    elif method == "INVITE":
        auth = hdr(hdrs, "proxy-authorization")
        if not auth:
            chal = 'Proxy-Authenticate: Digest realm="%s", nonce="i%d"' % (REALM, random.randrange(1 << 30))
            sip.sendto(response(hdrs, "407 Proxy Authentication Required", chal), src)
            return
        if not digest_ok("INVITE", auth):
            sip.sendto(response(hdrs, "403 Forbidden"), src)
            say("invite: bad digest")
            return
        user = first.split()[1].split(":")[1].split("@")[0]
        cid = hdr(hdrs, "call-id")
        if any(c["cid"] == cid for c in calls.values()):
            return  # a retransmission
        n = sum(1 for k in calls if k.startswith("out"))
        name = "out" if n == 0 else "out%d" % (n + 1)
        pai = hdr(hdrs, "p-asserted-identity")
        say("invite: auth ok, to %s%s" % (user, ", caller " + pai if pai else ""))
        c = call(name)
        c["cid"] = cid
        c["rtp_to"] = (HOST, sdp_port(body))
        sip.sendto(response(hdrs, "100 Trying"), src)
        sip.sendto(response(hdrs, "180 Ringing"), src)
        pending_out.append((now() + 1.0, hdrs, src, name))
    elif method == "ACK":
        cid = hdr(hdrs, "call-id")
        name = next((n for n, c in calls.items() if n.startswith("out") and c["cid"] == cid), None)
        c = calls.get(name)
        if c and not c["up"] and not any(p[3] == name for p in pending_out):
            c["up"] = True
            c["until"] = now() + 30  # until the site hangs up
            say("%s: ACK" % name)
    elif method == "BYE":
        sip.sendto(response(hdrs, "200 OK"), src)
        name = next((n for n, c in calls.items() if c["cid"] == hdr(hdrs, "call-id")), "?")
        if name in calls:
            calls[name]["until"] = 0
        say("%s: BYE from the site" % name)
    elif method == "CANCEL":
        sip.sendto(response(hdrs, "200 OK"), src)
        say("CANCEL from the site")


# ── the vocoder: DVSI's AMBE-3000 packets ──

counts = {"probe": 0, "config": 0, "encode": 0, "decode": 0, "bad": 0}
sessions = set()


def packet(ty, fields):
    n = len(fields) + 2
    p = bytes([0x61, n >> 8, n & 255, ty]) + fields + b"\x2f"
    x = 0
    for b in p[1:]:
        x ^= b
    return p + bytes([x])


def on_vocoder(d, src):
    if len(d) < 6 or d[0] != 0x61:
        counts["bad"] += 1
        return
    n = d[1] << 8 | d[2]
    x = 0
    for b in d[1:4 + n - 1]:
        x ^= b
    if len(d) != 4 + n or d[4 + n - 2] != 0x2F or x != d[4 + n - 1]:
        counts["bad"] += 1
        return
    ty, f = d[3], d[4:4 + n - 2]
    sessions.add(src)
    if ty == 0 and f == b"\x30":
        counts["probe"] += 1
        voc.sendto(packet(0, b"\x30AMBE3000R\x00"), src)
    elif ty == 0 and f == b"\x09\x21\x0b\x03":
        counts["config"] += 1
        voc.sendto(packet(0, b"\x09\x00\x0b\x00"), src)
    elif ty == 2 and f[:2] == b"\x00\xa0" and len(f) == 322:
        counts["encode"] += 1
        if not (LOSE_EVERY and counts["encode"] % LOSE_EVERY == 0):  # answers lost on UDP
            voc.sendto(packet(1, b"\x01\x48" + FRAME), src)
    elif ty == 1 and f[:2] == b"\x01\x48" and len(f) == 11:
        counts["decode"] += 1
        voc.sendto(packet(2, b"\x00\xa0" + struct.pack(">160h", *([1000] * 160))), src)
    else:
        counts["bad"] += 1
        say("vocoder: bad packet " + d[:12].hex())


# ── RTP ──

seq, ts, ssrc = 0, 0, random.randrange(1 << 32)
next_rtp = 0.0


def rtp_send(c, pt, payload, marker=False):
    global seq
    hdr_ = struct.pack(">BBHII", 0x80, pt | (0x80 if marker else 0), seq & 0xFFFF, ts, ssrc)
    rtp.sendto(hdr_ + payload, c["rtp_to"])
    seq += 1


def on_rtp(d, src):
    for c in calls.values():
        if c["rtp_to"] and c["rtp_to"][1] == src[1] and c["up"] and c["until"] > 0:
            c["got"] += 1
            silent = 0xD5 if (d[1] & 0x7F) == 8 else 0xFF
            if any(b != silent for b in d[12:]):
                c["voice"] += 1


done_in = done_od = False
while now() < SECS:
    t = now()
    if not done_in and t >= IN_AT:
        done_in = True
        invite_to_site("in", "1000002")
    if not done_od and t >= OD_AT:
        done_od = True
        invite_to_site("od", "site1")
    for p in [p for p in pending_out if t >= p[0]]:
        _, hdrs, src, name = p
        user = hdr(hdrs, "to").split(":")[1].split("@")[0]
        contact = "Contact: <sip:%s@%s:%d>" % (user, HOST, BASE)
        sip.sendto(response(hdrs, "200 OK", contact, sdp(0)), src)
        pending_out.remove(p)
        say("%s: answered" % name)
    if t >= next_rtp:
        next_rtp = t + 0.02
        ts += 160
        for name, c in calls.items():
            if not c["up"] or c["until"] <= 0:
                continue
            if c["dtmf"]:
                if t >= c["dtmf_at"]:
                    # RFC 4733: an event's packets share its timestamp; three of them, the last with E set
                    ev = "0123456789*#".index(c["dtmf"][0])
                    for k in range(3):
                        rtp_send(c, 101, struct.pack(">BBH", ev, 0x8A if k == 2 else 0x0A, 400 + 400 * k))
                    c["dtmf"], c["dtmf_at"] = c["dtmf"][1:], t + 0.12
                    c["until"] = t + 5
                    if not c["dtmf"]:
                        say("%s: dialed by events" % name)
                continue
            if t < c["until"]:
                rtp_send(c, c["pt"], tone(ts, alaw if c["pt"] == 8 else ulaw), c["sent"] == 0)
                c["sent"] += 1
            elif not name.startswith("out"):
                c["until"] = 0
                in_dialog(name, "BYE", 2)
                say("%s: BYE to the site" % name)
    r, _, _ = select.select([sip, rtp, voc], [], [], 0.005)
    for s in r:
        d, src = s.recvfrom(4096)
        (on_sip if s is sip else on_rtp if s is rtp else on_vocoder)(d, src)

for name, c in sorted(calls.items()):
    say("%s: rtp to the site %d, from it %d, voice %d" % (name, c["sent"], c["got"], c["voice"]))
say("vocoder: sessions %d" % len(sessions))
say("vocoder: probe %(probe)d, config %(config)d, encode %(encode)d, decode %(decode)d, bad %(bad)d" % counts)

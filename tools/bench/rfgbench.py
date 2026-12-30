#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""
The bench's line protocol client (docs/spec/bench-api.md section 14): the bench daemon's client, against a gateway
(a board, or rdofradio on an SDR) over TCP. Same subcommands, options, output and exit codes, so a tool written for
the daemon's client only changes the command it runs.

    rfgbench.py find [--json] [--no-scan]                   every gateway on this host's networks: name, address, frequencies
    rfgbench.py [--bench HOST[:PORT]|NAME] info [--json]
    rfgbench.py ... status [--json]
    rfgbench.py ... session --label L [--expect S] [--max S]     prints {"session": ID}; held until stdin closes
    rfgbench.py ... claim --session ID MHz... [--caps rx,dmr] [--wait-max S] [--rx-port N]
    rfgbench.py ... release --session ID [MHz...] [--hold ID] [--tune] [--rx-port N]
    rfgbench.py ... tune --session ID [--center MHz|auto] [--gain dB|auto] [--taps MHz...] [--ports 1|2] [--rx-port N]   the session's own window
    rfgbench.py ... hold --session ID [--expect S] [--max S] [--wait-max S]
    rfgbench.py ... run [--session ID] [--modem] [--expect S] [--kind K] -- [python] bench_tx.py ARGS...
    rfgbench.py ... capture [--session ID] --freq MHz --seconds S --out FILE [--pre S] [--gain dB] [--offset-khz K]
                                [--rx-port N] [--raw [--rate R]]
    rfgbench.py ... dmr-bursts --freq MHz [--seconds S] [--bursts N] [--until-end] [--cc CC] [--envelope] [--out FILE]
                                [--rx-port N] [--raw [--rate R] [--gain dB]]
    rfgbench.py ... listen --freq MHz [--seconds S]
    rfgbench.py ... measure --plan FILE.json [--out FILE] [--repeat N] [--iq-dir DIR] [--on-capture CMD] [--hops]
    rfgbench.py ... loopcal --freqs MHz [MHz...] --power-dbm P --gain dB [--seconds S] [--tx-port N] [--rx-port N]
                                [--out FILE]      a TX port cabled to an RX port: each frequency's loop gain
    rfgbench.py ... capture-trigger --freq MHz --out FILE [--bw Hz] [--pre S] [--post S] [--timeout S] ...
    rfgbench.py ... track --freq MHz [--mode fm|4fsk] [--interval-ms MS] [--timeout S] [--max-s S] [--out FILE]
    rfgbench.py ... tx fm --freq MHz [SEGMENT...] [--pcm FILE] [--ctcss HZ | --dcs 023N] [--dev HZ] [--sub-dev HZ] ...
    rfgbench.py ... rx fm --freq MHz --seconds S [--audio FILE.wav] [--disc FILE.wav] [--records FILE] [--dtmf] [--tones] [--aprs] ...
    rfgbench.py ... tx am --freq MHz [SEGMENT...] [--pcm FILE] [--depth 0-1] [--offset HZ] ...
    rfgbench.py ... tx fsk4 --freq MHz --dibits FILE|--hex HEX [--shape c4fm|rrc|rc|nrz|gauss|nxdn] [--rolloff A] ...
    rfgbench.py ... tx fsk4 --freq MHz --carrier MHz:FILE[:start_s=S:level=L...] --carrier ...   several at once
    rfgbench.py ... tx iq --freq MHz --rate S/s --iq FILE.cs16|- [--carriers MHz...] [--ahead S] [--seconds S]
    rfgbench.py ... tx noise --freq MHz --noise-bw HZ --seconds S --power-dbm DBM [--noise-offset HZ]
    rfgbench.py ... rx am --freq MHz --seconds S [--audio FILE.wav] [--env FILE.wav] [--records FILE] [--bw HZ] ...

A tx fm or tx am SEGMENT is KIND:ARG:ARG..., with key=value arguments and @LEVEL anywhere (level 0-1 of the
deviation, or of the depth):
tone:1000:2 (Hz, seconds; 1000+1500 for two tones), sweep:300-3000:5[:log], dtmf:123#[:0.1] (seconds a digit),
silence:0.5, noise:1, afsk:TEXT or afsk:hex=C0FF (Bell 202, 1200 baud; baud=300:hz=1600+1800 for others), pcm (where
the --pcm audio goes; without it the PCM is the program). --program JSON gives the segments as bench-api.md's list.
AM's depth is the modulation at level 1 (0.3 by default: the receiver sensitivity test's 1 kHz at 30%); its peak is
the transmitter's full power, the carrier 20 log10(1 + depth) dB under it. ACARS-like MSK is
afsk:hex=...:baud=2400:hz=1200+2400.

Any tx (and run's bench_tx.py jobs) takes noise on an SDR that sends complex baseband (info's features.noise):
--noise-bw HZ with --cn-db DB (the carrier over the noise in that band) or --noise-dbm DBM (the noise's level there),
--noise-offset HZ (its center from --freq), --noise-seed N. --power-dbm stays the carrier's level. tx noise sends the
noise alone, --power-dbm its level in --noise-bw (bench-api.md 14.6).

run's bench_tx.py voice takes a lead before each call's first header on an SDR modem (info's features.lead): --lead-ms
MS (0-2000) of --lead carrier (unmodulated, the default) or --lead idle (idle bursts in the call's --family framing: bs
on both slots every 30 ms with the CACH, ms/ts1/ts2 one every 60 ms). Its lead record gives the lead as sent and the
key-up's time to the first header's sync (bench-api.md 14.3). An MMDVM modem refuses it: it keys up on its own.

The gateway: --bench, else $RDOF_BENCH_LINE (HOST or HOST:PORT; port 7373 by default; or a gateway's name, which
DNS-SD finds wherever DHCP put it). find lists them: the ones DNS-SD lists (_rfgbench._tcp) and, for a board too old
to list itself, any address on this host's networks (a /22 at most) that takes a connection on 7373. Any number of clients may use
one gateway at once: sessions, claims and the modem queue keep them apart, and the receive ops share the receiver.

A frequency past where the gateway can receive now (its window) or transmit (a W12's transmitter is tied to the
receiver's center; a Pluto's isn't) gets a warning on stderr first, with the session and tune commands that move the
receiver there. So does a transmit frequency the gateway's settings don't allow (bench.tx's freqs_hz or bands_hz).

--tx-port N on any tx command and on run (a bench_tx job): the transmit port it keys on, where the gateway has two
(info's tx_ports, a two-transmitter SDR); the other port sends nothing meanwhile.

--rx-port N on any receive command (claim, release, tune, capture, capture-trigger, dmr-bursts, listen, track, rx,
run): the receive port it hears on (info's ports; 1, the receiver's own, by default). Port 2 shares port 1's center
and rate: its tune sets its taps and gain only. Two clients can work port 1 and port 2 at once; while port 2 is in use,
a port-1 tune that moves the center is refused busy. A raw capture (--raw) takes port 2 on a front end that has one
(info's rx_ports) at a fixed --gain.

A transmit fault (bench-api.md 14.6, "tx_fault"): a key whose stream the gateway padded with zeros (it fell behind),
whose device ran dry or that fell behind for good ends with exit 74 and a note on stderr; so does a tx or run when
status shows the transmitter sent zeros in the last 5 s before it (a stream stuck on zeros, nothing keyed). With
--continue-on-bench-error (anywhere before run's --) it's a warning and the exit is the job's own. A gateway that
keeps no such counts (a W12, SoapySDR) says nothing either way.

Exit codes: 0; 1 an error; 3 nothing heard; 69 the gateway can't be reached or can't do it; 74 a transmit fault;
75 busy or timed out; 77 refused.
"""
from __future__ import annotations

import argparse
import json
import os
import select
import shlex
import signal
import socket
import sys
import threading
import time
import wave
from typing import Callable, Iterator, Optional, Tuple

PORT = 7373
EX_NO_SIGNAL, EX_UNAVAILABLE, EX_TX_FAULT, EX_TEMPFAIL, EX_NOPERM = 3, 69, 74, 75, 77
TX_FAULT_RECENT_S = 5.0       # status's transmitter sent zeros this recently, nothing keyed: stuck
EXIT = {"timeout": EX_TEMPFAIL, "busy": EX_TEMPFAIL, "deadlock": EX_TEMPFAIL, "refused": EX_NOPERM,
        "no_signal": EX_NO_SIGNAL, "unavailable": EX_UNAVAILABLE, "unsupported": EX_UNAVAILABLE}
NOTE = "rfoundry-bench:"      # the daemon client's prefix, which the HIL tools look for


class Gone(Exception):
    pass


def address(given: Optional[str]) -> Tuple[str, int]:
    spec = given or os.environ.get("RDOF_BENCH_LINE")
    if not spec:
        raise Gone("no gateway: give --bench HOST[:PORT] or set RDOF_BENCH_LINE")
    host, _, port = spec.rpartition(":") if spec.count(":") == 1 else (spec, "", "")
    host = host or spec
    try:                                     # the address, once: a .local name costs seconds a lookup on macOS
        host = socket.getaddrinfo(host, None, socket.AF_INET)[0][4][0]
    except OSError:                          # not a host name: a gateway's own name, from DNS-SD (rfgbench find)
        hit = resolve_name(host)
        if not hit:
            raise Gone(f"no host or gateway named {host!r} (rfgbench find lists the gateways)")
        host, _, found = hit.rpartition(":")
        port = port or found
    return host, int(port) if port else PORT


class Conn:
    """One request: a JSON line out, JSON lines (and binary payloads) back. Closing it cancels the request."""

    def __init__(self, where: Tuple[str, int]) -> None:
        try:
            self.s = socket.create_connection(where, timeout=10)
        except OSError as e:
            raise Gone(f"the gateway at {where[0]}:{where[1]} doesn't answer ({e})")
        self.s.settimeout(None)
        # a board that restarts or drops off the network mid-request ends it (else the read waits for ever)
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        for opt, v in (("TCP_KEEPIDLE", 10), ("TCP_KEEPALIVE", 10), ("TCP_KEEPINTVL", 5), ("TCP_KEEPCNT", 3)):
            if hasattr(socket, opt):
                try:
                    self.s.setsockopt(socket.IPPROTO_TCP, getattr(socket, opt), v)
                except OSError:
                    pass
        self.f = self.s.makefile("rb")

    def send(self, req: dict) -> None:
        self.s.sendall((json.dumps(req) + "\n").encode())

    def lines(self) -> Iterator[Tuple[dict, Optional[bytes]]]:
        """(line, payload): payload is the bytes a line with "bytes" announces, else None."""
        for raw in self.f:
            d = json.loads(raw)
            data = None
            if "bytes" in d:
                data = self.f.read(d["bytes"])
                if len(data) < d["bytes"]:
                    return
            yield d, data

    def end(self) -> None:
        """From another thread: the reads see the end of the stream."""
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def close(self) -> None:
        for x in (self.f, self.s):
            try:
                x.close()
            except OSError:
                pass


def describe_wait(d: dict) -> str:
    who = [f"{b.get('label') or b.get('session')} ({b.get('kind', '')}, {b.get('since_s', 0):.0f} s in, "
           f"~{b.get('remaining_s', 0):.0f} s left)" for b in d.get("blockers", [])]
    ahead = d.get("ahead", 0)
    return (f"{NOTE} waiting for the {d.get('kind')}: about {d.get('eta_s', 0):.0f} s (at most "
            f"{d.get('worst_s', 0):.0f} s), {'%d queued ahead; ' % ahead if ahead else ''}"
            f"held by {', '.join(who) or 'requests ahead'}")


def request(where, req: dict) -> dict:
    c = Conn(where)
    try:
        c.send(req)
        for d, _ in c.lines():
            return d
        return {"error": "no reply", "code": "internal"}
    finally:
        c.close()


END_WAIT_S = 30.0   # after {"op":"end"}: an older gateway ignores it, so the client closes after this long quiet
CAPTURE_SOFT_END = True  # capture and measure take {"op":"end"} too: a SIGINT keeps what came (tools key on this)


def stream(where, req: dict, on_line: Callable[[dict, Optional[bytes]], Optional[int]],
           hold: Optional[dict] = None, soft_end: bool = False) -> int:
    """Send req; waits and notes to stderr, every other line to on_line (which may return an exit code). hold: gets
    the connection as hold["conn"], for a deadline to end it. soft_end (run, listen, dmr-bursts, capture, measure): the
    first SIGINT or SIGTERM sends {"op":"end"}, so the request ends now with what its timer's end gives (records,
    summary, files, a capture's samples so far and its meta, exit 0, bench-api.md 14.3); a second one closes the
    connection, which cancels it."""
    c = Conn(where)
    if hold is not None:
        hold["conn"] = c
    ending = [0]

    def stop(signum, frame):
        if soft_end and not ending[0]:
            ending[0] = signum
            try:
                c.s.sendall(b'{"op":"end"}\n')
                c.s.settimeout(END_WAIT_S)
                print(f"{NOTE} ending it now (again to drop it)", file=sys.stderr, flush=True)
                return
            except OSError:
                pass
        c.close()
        sys.exit(128 + signum)
    for sg in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(sg, stop)
    try:
        c.send(req)
        it = c.lines()
        while True:
            try:
                d, data = next(it)
            except StopIteration:
                break
            except (socket.timeout, TimeoutError):
                print(f"{NOTE} the gateway didn't end it in {END_WAIT_S:.0f} s (an older build?): dropped",
                      file=sys.stderr, flush=True)
                return 128 + ending[0]
            if "error" in d:
                print(f"{NOTE} {d['error']}", file=sys.stderr, flush=True)
                return EXIT.get(d.get("code"), 1)
            if d.get("state") == "queued":
                print(describe_wait(d), file=sys.stderr, flush=True)
                continue
            if d.get("state") == "granted":
                print(f"{NOTE} got the {d.get('kind')} after {d.get('waited_s', 0):.0f} s", file=sys.stderr, flush=True)
                continue
            if "note" in d:
                if d["note"]:
                    print(f"{NOTE} {d['note']}", file=sys.stderr, flush=True)
                if len(d) == 1:
                    continue
            rc = on_line(d, data)
            if rc is not None:
                return rc
        return 0
    finally:
        c.close()


def printer(d, data):
    print(json.dumps(d), flush=True)


def tx_fault_text(f: Optional[dict]) -> Optional[str]:
    """What a done record's (or a run's) tx_fault says went wrong; None when it ran clean or the gateway doesn't say."""
    if not isinstance(f, dict) or f.get("ok", True):
        return None
    parts = [f"{f.get('zeros_ms', 0):.1f} ms of zeros in {f.get('gaps', 0)} gaps (the stream fell behind)"]
    if f.get("dry"):
        parts.append(f"the device ran dry {f['dry']} times (the stream went out later)")
    if f.get("slips"):
        parts.append(f"{f['slips']} times behind for good")
    return "; ".join(parts)


def tx_stuck_text(st: dict) -> Optional[str]:
    """status's transmitter: why it isn't fit to key now (zeros sent lately with nothing keyed), or None."""
    t = st.get("transmitter") if isinstance(st, dict) else None
    ago = t.get("last_zeros_ago_s") if isinstance(t, dict) else None
    if ago is None or ago > TX_FAULT_RECENT_S:
        return None
    return (f"the gateway's transmit stream sent zeros {ago:.1f} s ago ({t.get('zeros_ms', 0):.0f} ms, "
            f"{t.get('gaps', 0)} gaps since it started): it's falling behind, keys would go out as gaps")


def tx_fault_rc(a, why: Optional[str], rc: int) -> int:
    """rc, or EX_TX_FAULT for a transmit fault (a warning instead with --continue-on-bench-error)."""
    if not why:
        return rc
    if getattr(a, "continue_on_bench_error", False):
        print(f"{NOTE} warning: transmit fault: {why} (going on: --continue-on-bench-error)", file=sys.stderr, flush=True)
        return rc
    print(f"{NOTE} transmit fault: {why} (stopping; --continue-on-bench-error goes on)", file=sys.stderr, flush=True)
    return rc or EX_TX_FAULT


def tx_preflight(a) -> int:
    """Before a key: 0, or EX_TX_FAULT when status shows the transmitter stuck (see tx_fault_rc)."""
    try:
        st = request(a.where, {"op": "status"})
    except OSError:
        return 0                                          # the job itself says what's wrong with the gateway
    rc = tx_fault_rc(a, tx_stuck_text(st), 0)
    return rc


def tx_done_rc(a, done: dict, rc: int) -> int:
    """A tx job's exit from its done record: rc (cut, underruns) or the transmit fault's."""
    return tx_fault_rc(a, tx_fault_text(done.get("tx_fault")), rc)


def tx_listed(d: dict, mhz: float) -> bool:
    """mhz is a frequency info lists with a TX cap (a site frequency, or one of bench.tx's freqs_hz)."""
    return any(abs(ch["freq"] - mhz) < 1e-4 and {"tx", "sdr_tx", "mmdvm_tx"} & set(ch["caps"]) for ch in d["channels"])


def tx_allowed(d: dict, mhz: float) -> bool:
    """mhz is one info says the gateway may transmit on: a listed frequency with a TX cap, or in one of its bands."""
    return tx_listed(d, mhz) or any(lo - 1e-7 <= mhz <= hi + 1e-7 for lo, hi in d.get("tx_bands", []))


def xtal_note(w: dict) -> str:
    """How the gateway's frequencies are corrected for its crystal, from info's window, as a phrase."""
    src, ppm = w.get("ppm_source", "none"), w.get("ppm", 0)
    if src in ("none", None) or (src == "setting" and not ppm):
        return "its crystal's error isn't known or set: every frequency it reads or sends is off by it"
    how = {"clock": "its sample clock timed against GNSS or NTP", "afc": "the AFC on traffic (radios' own errors in it)",
           "table": "its temperature table", "kept": "the value kept from an earlier run",
           "setting": "the settings (device.ppm, rdofradio --ppm)"}.get(src, src)
    tol, ref = w.get("ppm_tol"), w.get("ppm_ref")
    at = f" (+-{tol:.3f} ppm, {tol * w['center']:.0f} Hz at {w['center']:.3f} MHz)" if tol else " (its tolerance not known)"
    return f"crystal {ppm:+.3f} ppm from {how}{f' against {ref}' if ref and src == 'clock' else ''}{at}"


_INFO: dict = {}


def check_reach(a, mhz: float, tx: bool) -> None:
    """Warn on stderr when mhz is past where the gateway can transmit (tx) or receive now, with the commands that move
    the receiver there. Each platform reports its own: the window's lo-hi (its rate), and tx_lo-tx_hi where its
    transmitter is tied to the receiver (a W12: 1 MHz either side of the center; 0, 0: it tunes on its own)."""
    if a.where not in _INFO:   # once a run: a job's carriers each check against the same info
        try:
            _INFO[a.where] = request(a.where, {"op": "info"})
        except OSError:
            return
    d = _INFO[a.where]
    w = d.get("window") or {}
    if mhz is None:
        return
    if w.get("enabled") and "ppm_source" in w and (w["ppm_source"] in ("none", None) or
                                                   (w["ppm_source"] == "setting" and not w.get("ppm"))):
        print(f"{NOTE} warning: {xtal_note(w)}", file=sys.stderr, flush=True)
    if tx and "channels" in d and tx_allowed(d, mhz) and not tx_listed(d, mhz):
        print(f"{NOTE} note: {mhz:.4f} MHz is in a TX band but isn't one of the gateway's listed frequencies: a DMR "
              f"job there borrows the modem and sends its bursts as built (on a roamer: no router framing, and the "
              f"roamer pauses while it runs). If a result looks odd, compare it with a listed frequency",
              file=sys.stderr, flush=True)
    if tx and "channels" in d and not tx_allowed(d, mhz):
        bands = ", ".join(f"{b[0]:.4f}-{b[1]:.4f}" for b in d.get("tx_bands", []))
        print(f"{NOTE} warning: {mhz:.4f} MHz isn't a transmit frequency of this gateway"
              f"{f' (its bands: {bands})' if bands else ''}: it will refuse it. Its settings allow it: bench.tx's "
              f"freqs_hz [..., {round(mhz * 1e6)}] or bands_hz [..., [LOW, HIGH]] (Hz), on rdofradio --bench-tx "
              f"{mhz:.4f} or LOW-HIGH (MHz)", file=sys.stderr, flush=True)
        return
    if not w.get("enabled"):
        return
    lo, hi = (w.get("tx_lo", 0), w.get("tx_hi", 0)) if tx else (w["lo"], w["hi"])
    if (tx and not lo and not hi) or lo <= mhz <= hi:
        return
    center, fs = w["center"], w["fs"]
    if tx and abs((lo + hi) / 2 - center) > 1e-3:       # its TX LO is fixed (full duplex): no tune moves it
        print(f"{NOTE} warning: {mhz:.4f} MHz is outside where this gateway transmits ({lo:.4f}-{hi:.4f} MHz, "
              f"its TX LO fixed); the gateway will refuse it", file=sys.stderr, flush=True)
        return
    what = (f"the transmitter's reach ({lo:.4f}-{hi:.4f} MHz, tied to the receiver's {center:.4f} MHz center)" if tx
            else f"the receiver's window ({lo:.4f}-{hi:.4f} MHz)")
    # the gateway tunes for the request itself (bench-api.md, tune); refused only while another request has the tune
    print(f"{NOTE} note: {mhz:.4f} MHz is outside {what}: the gateway tunes there for this request, unless another "
          f"request holds the receiver's tune", file=sys.stderr, flush=True)


# ── commands ──

# ── find: the gateways on the networks this host is on ──
SERVICE = "_rfgbench._tcp.local"


def _local_ipv4() -> list:
    """(address, prefix length) of each IPv4 interface but loopback, from ip or ifconfig."""
    import ipaddress
    import re
    import subprocess
    out = []
    for cmd in (["ip", "-4", "-o", "addr", "show"], ["ifconfig"]):
        try:
            text = subprocess.run(cmd, capture_output=True, text=True, timeout=3).stdout
        except (OSError, subprocess.SubprocessError):
            continue
        for m in re.finditer(r"inet (\d+\.\d+\.\d+\.\d+)(?:/(\d+)| netmask (0x[0-9a-f]+|[\d.]+))", text):
            ip, plen, mask = m.groups()
            if mask:
                plen = bin(int(mask, 16)).count("1") if mask.startswith("0x") else \
                    ipaddress.IPv4Network(f"0.0.0.0/{mask}").prefixlen
            a = ipaddress.IPv4Address(ip)
            if a.is_loopback or a.is_link_local or a in ipaddress.IPv4Network("100.64.0.0/10"):
                continue                     # loopback, link-local and Tailscale's carry no multicast
            out.append((ip, int(plen)))
        if out:
            break
    return out


def _dns_name(b: bytes, i: int) -> Tuple[str, int]:
    labels, end, hops = [], None, 0
    while hops < 64:
        n = b[i]
        if n & 0xC0 == 0xC0:
            if end is None:
                end = i + 2
            i, hops = ((n & 0x3F) << 8) | b[i + 1], hops + 1
            continue
        i += 1
        if n == 0:
            break
        labels.append(b[i:i + n].decode("utf-8", "replace"))
        i += n
    return ".".join(labels), (end if end is not None else i)


def _dns_records(b: bytes) -> list:
    """(name, type, rdata offset, rdata length) of every answer, authority and additional record."""
    import struct
    _, _, qd, an, ns, ar = struct.unpack(">6H", b[:12])
    i = 12
    for _ in range(qd):
        _, i = _dns_name(b, i)
        i += 4
    out = []
    for _ in range(an + ns + ar):
        name, i = _dns_name(b, i)
        t, _, _, rdlen = struct.unpack(">HHIH", b[i:i + 10])
        i += 10
        out.append((name, t, i, rdlen))
        i += rdlen
    return out


def mdns_browse(seconds: float = 1.5) -> dict:
    """The bench lines DNS-SD lists, by address: {(ip, port): {"name", "txt"}}. One query out of each interface
    from a port of our own (a legacy unicast query: each responder answers us directly), sent three times."""
    import struct
    q = struct.pack(">6H", 0, 0, 1, 0, 0, 0) + b"".join(
        bytes([len(x)]) + x.encode() for x in SERVICE.split(".")) + b"\0" + struct.pack(">HH", 12, 1)
    socks = []
    for ip, _ in _local_ipv4() or [("0.0.0.0", 0)]:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip))
            s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
            s.bind((ip, 0))
            socks.append(s)
        except OSError:
            pass
    found = {}
    end, resend = time.time() + seconds, 0.0
    while socks and time.time() < end:
        if time.time() >= resend:
            for s in socks:
                try:
                    s.sendto(q, ("224.0.0.251", 5353))
                except OSError:
                    pass
            resend = time.time() + seconds / 3
        r, _, _ = select.select(socks, [], [], 0.1)
        for s in r:
            try:
                b, (src, _) = s.recvfrom(9000)
                recs = _dns_records(b)
            except (OSError, IndexError, struct.error):
                continue
            inst = [_dns_name(b, o)[0] for n, t, o, _ in recs if t == 12 and n.lower() == SERVICE]
            for name in inst:
                port, txt = PORT, {}
                for n, t, o, ln in recs:
                    if n.lower() != name.lower():
                        continue
                    if t == 33:
                        port = struct.unpack(">H", b[o + 4:o + 6])[0]
                    elif t == 16:
                        j = o
                        while j < o + ln:
                            k, v = b[j + 1:j + 1 + b[j]].decode("utf-8", "replace"), None
                            j += 1 + b[j]
                            k, _, v = k.partition("=")
                            if k:
                                txt[k] = v
                found[(src, port)] = {"name": name[:-len(SERVICE) - 1] if name.lower().endswith(SERVICE) else name,
                                      "txt": txt}
    for s in socks:
        s.close()
    return found


def port_scan(port: int = PORT, max_hosts: int = 1024) -> list:
    """Every address on this host's networks (up to max_hosts a network) that takes a TCP connection on port."""
    import concurrent.futures
    import ipaddress
    hosts = []
    for ip, plen in _local_ipv4():
        net = ipaddress.IPv4Network(f"{ip}/{max(plen, 22)}", strict=False)
        hosts += [str(h) for h in list(net.hosts())[:max_hosts] if str(h) != ip]

    def probe(h):
        try:
            socket.create_connection((h, port), timeout=0.4).close()
            return h
        except OSError:
            return None
    with concurrent.futures.ThreadPoolExecutor(128) as ex:
        return [h for h in ex.map(probe, hosts) if h]


def _caps_short(caps: list) -> str:
    tx = [c[:-3] for c in caps if c.endswith("_tx")]
    rest = [c for c in caps if not c.endswith("_tx")]
    return " ".join(x for x in (",".join(rest), f"tx({'+'.join(tx)})" if tx else "") if x) or "-"


def find_gateways(scan: bool = True, seconds: float = 1.5) -> list:
    """Each gateway found, its info asked: [{"host", "port", "via", "name", "info" or "error"}], by name."""
    import concurrent.futures
    seen = {(ip, port): {"via": "mdns", "name": d["name"], "txt": d["txt"]}
            for (ip, port), d in mdns_browse(seconds).items()}
    if scan:
        for h in port_scan():
            seen.setdefault((h, PORT), {"via": "scan", "name": None, "txt": {}})

    def ask(key):
        (h, port), d = key
        r = dict(d, host=h, port=port)
        try:
            c = Conn((h, port))
            c.s.settimeout(5)
            try:
                c.send({"op": "info"})
                r["info"] = next((x for x, _ in c.lines()), {"error": "no reply"})
            finally:
                c.close()
        except (Gone, OSError, ValueError) as e:
            r["info"] = {"error": str(e)}
        return r
    with concurrent.futures.ThreadPoolExecutor(16) as ex:
        out = list(ex.map(ask, seen.items()))
    # one gateway DNS-SD lists on two networks (a Pluto on USB and Ethernet): once, by its MAC or its instance
    # name, which DNS-SD keeps unique (a second "w12-rx" becomes "w12-rx-2"); two boards can share a device name
    keep = {}
    for r in out:
        k = ("mac", r["txt"]["mac"]) if r["txt"].get("mac") else ("dnssd", r["name"].lower()) \
            if r["via"] == "mdns" else ("at", r["host"], r["port"])
        keep.setdefault(k, r)
    return sorted(keep.values(), key=lambda r: ((r["info"].get("device") or {}).get("name") or r["name"] or "",
                                                r["host"]))


def cmd_find(a) -> int:
    found = find_gateways(scan=not a.no_scan, seconds=a.seconds)
    if a.json:
        print(json.dumps(found, indent=1))
        return 0 if found else EX_NO_SIGNAL
    if not found:
        print("no gateways found" + ("" if a.no_scan else f" (DNS-SD, and port {PORT} on "
                                     + ", ".join(f"{ip}/{max(p, 22)}" for ip, p in _local_ipv4()) + ")"))
        return EX_NO_SIGNAL
    for r in found:
        d = r["info"]
        where = f"{r['host']}:{r['port']}"
        if "error" in d:
            print(f"{r['name'] or '?':16} {where:21} not answering info: {d['error']}")
            continue
        dev, w = d.get("device", {}), d.get("window", {})
        label = dev.get('name', '?') + (f" ({r['name']})" if r["name"] and r["name"] != dev.get("name") else "")
        print(f"{label:16} {where:21} {dev.get('kind', '?')} {dev.get('version', '?')}"
              f"  (--bench {r['host']}{'' if r['port'] == PORT else ':%d' % r['port']}; {r['via']}"
              f"{'; MAC ' + r['txt']['mac'] if r['txt'].get('mac') else ''})")
        if w.get("enabled", True) and "lo" in w:
            print(f"{'':18}RX {w['lo']:.4f}-{w['hi']:.4f} MHz, center {w['center']:.4f}, {w['fs'] / 1e6:.3f} MS/s, "
                  f"I/Q {d.get('iq', 'wideband')}, sdr {d.get('sdr')}")
        else:
            print(f"{'':18}receiver not running")
        groups = {}
        for ch in d.get("channels", []):
            key = _caps_short(ch["caps"]) + ("" if ch["in_window"] else " (outside the window)")
            groups.setdefault(key, []).append(ch)
        for key, chs in groups.items():
            fr = " ".join(f"{c['freq']:.4f}" + ("*" if c.get("claimed_by") else "") for c in sorted(chs, key=lambda c: c["freq"]))
            print(f"{'':18}{key}: {fr}")
        if d.get("tx_bands"):
            print(f"{'':18}TX bands: " + ", ".join(f"{lo:.4f}-{hi:.4f}" for lo, hi in d["tx_bands"]))
        m = d.get("modem") or {}
        busy = [h.get("label") or h.get("session") for h in m.get("held_by", [])]
        claimed = sum(1 for ch in d.get("channels", []) if ch.get("claimed_by"))
        print(f"{'':18}modem {'held by ' + ', '.join(busy) if busy else 'free'}"
              f"{', %d waiting' % m['waiting'] if m.get('waiting') else ''}"
              f"{'; %d claimed (*)' % claimed if claimed else ''}")
    return 0


def resolve_name(host: str) -> Optional[str]:
    """A gateway's name (its info's device name or its DNS-SD instance, any case, or a unique prefix): its address
    from DNS-SD; None when nothing found has it."""
    found = mdns_browse(1.5)
    hits = [(ip, port) for (ip, port), d in found.items() if d["name"].lower() == host.lower()]
    if not hits:
        hits = [(ip, port) for (ip, port), d in found.items() if d["name"].lower().startswith(host.lower())]
    names = {found[k]["name"] for k in hits}
    if len(names) > 1:
        raise Gone(f"{host!r} names more than one gateway: {', '.join(sorted(names))}")
    return f"{hits[0][0]}:{hits[0][1]}" if hits else None


def cmd_info(a) -> int:
    d = request(a.where, {"op": "info"})
    if a.json or "error" in d:
        print(json.dumps(d, indent=1))
        return 0 if "error" not in d else 1
    w = d["window"]
    if not w.get("enabled", True):
        print("the receiver isn't running: leases and the modem only")
    else:
        print(f"shared RX window {w['lo']:.4f}-{w['hi']:.4f} MHz (center {w['center']:.5f}, {w['fs'] / 1e6:.3f} MS/s, "
              f"gain {w['gain']} dB): {d['sdr']}")
        if "ppm_source" in w:
            print(f"frequency: {xtal_note(w)}; left in the I/Q: LO {w.get('lo_ppm', 0):+.3f} ppm, sample clock "
                  f"{w.get('fs_ppm', 0):+.3f} ppm (rx, trigger and the bursts' cfo take it out; a capture keeps it)")
    print(f"{'MHz':>10} {'ch':>3} {'window':6} {'caps':34} held by")
    for ch in d["channels"]:
        held = ch["claimed_by"]
        held = f"{held['label'] or held['session']} ({held['session']})" if held else "-"
        print(f"{ch['freq']:10.4f} {ch['ch'] if ch['ch'] is not None else '':>3} "
              f"{'yes' if ch['in_window'] else 'no':6} {','.join(ch['caps']):34} {held}")
    if d.get("tx_bands"):
        print("TX bands: " + ", ".join(f"{lo:.4f}-{hi:.4f} MHz" for lo, hi in d["tx_bands"]))
    m = d["modem"]
    st = next((s for s in d.get("stations", []) if s["name"] == "modem"), {})
    print(f"modem: {'held by ' + ', '.join(h['label'] or h['session'] for h in m['held_by']) if m['held_by'] else 'free'}"
          f"; {m['waiting']} waiting" + ("" if st.get("tx") else f"; can't transmit: {st.get('why_not')}"))
    dev = d.get("device", {})
    print(f"device: {dev.get('kind')} {dev.get('name')} {dev.get('version')}")
    return 0


def cmd_stop(a) -> int:
    """stop JOB: a running job (its started number) ends now, as its own client's {"op":"end"} would."""
    d = request(a.where, {"op": "stop", "job": a.job, "session": a.session})
    if "error" in d:
        print(f"{NOTE} {d['error']}", file=sys.stderr)
        return EXIT.get(d.get("code"), 1)
    print(f"{NOTE} stopped job {d['stopped']}", file=sys.stderr)
    return 0


def cmd_status(a) -> int:
    d = request(a.where, {"op": "status"})
    if a.json or "error" in d:
        print(json.dumps(d, indent=1))
        return 0 if "error" not in d else 1
    print(f"SDR: {d['sdr']}")
    r = d.get("receiver") or {}
    if r:
        print(f"  {r['seconds']:.0f} s, {r['overflows']} overflows, clipping {r['clip_pct']} %, "
              f"dsp skipped {r['dsp_skipped']}, decode dropped {r['decode_dropped']}, {r['captures']} captures")
    print("held:")
    for i in d["held"]:
        print(f"  #{i['id']} {i['kind']:8} {i.get('label') or i['session']:30} {i.get('since_s', 0):6.0f} s in, "
              f"~{i.get('remaining_s', 0):.0f} s left  {json.dumps({k: i[k] for k in ('freq',) if k in i})}")
    print("waiting:")
    for i in d["waiting"]:
        print(f"  #{i['id']} {i['kind']:8} {i.get('label') or i['session']:30} pos {i.get('position')}, "
              f"{i.get('since_s', 0):.0f} s waiting")
    print("sessions:")
    for s in d["sessions"]:
        print(f"  {s['session']} {s['label']:30} {s['since_s']:6.0f} s  claims {','.join(s['claims']) or '-'}")
    return 0


def cmd_session(a) -> int:
    c = Conn(a.where)
    c.send({"op": "session", "label": a.label, "expect_s": a.expect, "max_s": a.max})
    first = next(c.lines(), (None, None))[0]
    if first is None or "error" in first:
        print(json.dumps(first), file=sys.stderr)
        return 1
    print(json.dumps(first), flush=True)
    for sg in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(sg, lambda *_: (c.close(), sys.exit(0)))
    # until stdin closes (the caller is done, or its ssh went away) or the gateway ends the session
    while True:
        r, _, _ = select.select([sys.stdin, c.s], [], [])
        if c.s in r:
            line = c.f.readline()
            if line:
                print(line.decode().strip(), file=sys.stderr)
            break
        if sys.stdin in r and not os.read(sys.stdin.fileno(), 4096):
            break
    c.close()
    return 0


def on_port(a, req: dict) -> dict:
    """req with --rx-port's receive port, when given"""
    if getattr(a, "rx_port", None) is not None:
        req["rx_port"] = a.rx_port
    return req


def cmd_claim(a) -> int:
    return stream(a.where, on_port(a, {"op": "claim", "session": a.session, "freqs": a.freqs,
                                       "caps": [x for x in (a.caps or "").split(",") if x],
                                       "wait_max": a.wait_max}), printer)


def cmd_release(a) -> int:
    req = {"op": "release", "session": a.session, "freqs": a.freqs, "hold": a.hold}
    if a.tune:
        req["tune"] = True
    return stream(a.where, on_port(a, req), printer)


def _mhz_or_auto(x: str):
    return x if x == "auto" else float(x)


def cmd_tune(a) -> int:
    req = {"op": "tune", "session": a.session}
    for k in ("center", "gain", "taps"):
        if getattr(a, k) is not None:
            req[k] = getattr(a, k)
    if a.ports is not None:
        req["ports"] = list(range(1, a.ports + 1))
    return stream(a.where, on_port(a, req), printer)


def cmd_hold(a) -> int:
    return stream(a.where, {"op": "hold", "session": a.session, "expect_s": a.expect, "max_s": a.max,
                            "label": a.label, "wait_max": a.wait_max, "station": a.station}, printer)


def cmd_listen(a) -> int:
    def on(d, data):
        if "burst" in d:
            print(json.dumps(d["burst"]), flush=True)
    return stream(a.where, on_port(a, {"op": "listen", "freq": a.freq, "seconds": a.seconds, "session": a.session}),
                  on, soft_end=True)


def ramp_table(ramps: list, totals: dict) -> str:
    """Median of each --ramp figure, per burst kind, a transmission's first burst apart."""
    import statistics
    def get(r, key):
        return r[key[0]].get(key[1]) if isinstance(key, tuple) else r.get(key)
    cols = [("settled", "settled_db"), ("-30", ("rise_ms", "-30")), ("-3", ("rise_ms", "-3")), ("-1", ("rise_ms", "-1")),
            ("over", "overshoot_db"), ("set1dB", "settle_1db_ms"), ("sym1", "sym1_db"), ("err5", "err5_mean_db"),
            ("fall-3", ("fall_ms", "-3")), ("f1ms", "f_first1ms_hz")]
    groups = {}
    for r in ramps:
        groups.setdefault((not r["first"], r["kind"]), []).append(r)
    lines = [f"ramp: {len(ramps)} bursts (median; ms from the first symbol's leading edge, dB against settled), "
             f"{totals.get('lost', 0)} lost, edges to about {totals.get('edge_res_us', '?')} us",
             f"{'kind':>14} {'n':>4}" + "".join(f"{c[0]:>9}" for c in cols)]
    for (later, kind), rs in sorted(groups.items()):
        row = f"{(kind if later else 'first ' + kind):>14} {len(rs):>4}"
        for _, key in cols:
            v = [get(r, key) for r in rs if get(r, key) is not None]
            row += f"{statistics.median(v):>9.2f}" if v else f"{'-':>9}"
        lines.append(row)
    return "\n".join(lines)


def cmd_dmr_bursts(a) -> int:
    if a.file:
        print(f"{NOTE} --file: analyze a saved capture with the bench's own tools; the gateway decodes live only",
              file=sys.stderr)
        return EX_UNAVAILABLE
    if a.soft:
        print(f"{NOTE} --soft: the gateway's burst records carry no soft dibits; for those analyze a capture",
              file=sys.stderr)
        return EX_UNAVAILABLE
    if not raw_only(a):
        return EX_UNAVAILABLE
    if not a.raw:                                 # a raw stream tunes the front end itself
        check_reach(a, a.freq, tx=False)
    out = open(a.out, "w") if a.out else sys.stdout
    human = sys.stdout if a.out else sys.stderr
    n = [0]
    ramps: list = []
    hold = {"done": False}
    timer = []

    def on(d, data):
        if "ready" in d:
            t0 = d["ready"] or time.time()
            print(f"READY {time.strftime('%H:%M:%S', time.localtime(t0))}.{int(t0 * 1000) % 1000:03d} t0={t0:.3f}",
                  file=sys.stderr, flush=True)
            if a.raw:
                print(f"raw: {a.seconds:g} s at {d.get('fs', 0) / 1e6:g} MS/s, front end at {d.get('center', 0):.6f} MHz"
                      f"{port_gain(d)} (the receiver deaf meanwhile); then decoded on the gateway", file=sys.stderr,
                      flush=True)
            elif a.seconds and not a.until_end:   # the gateway ends it at --seconds; this is in case it doesn't
                timer.append(threading.Timer(a.seconds + 5.0, lambda: hold["conn"].end()))
                timer[0].daemon = True
                timer[0].start()
        elif "captured" in d:                     # --raw: the samples are in; the bursts follow
            cap = d["captured"]
            peak = cap.get("peak_dbfs")
            print(f"captured {cap['samples']} samples at {cap['fs'] / 1e6:g} MS/s ({cap['bits']} bits, "
                  f"{cap['clip_pct']:.3f} % at the ADC's rails{'' if peak is None else f', peak {peak:.1f} dBFS'})"
                  f"{port_gain(cap)}", file=sys.stderr, flush=True)
            out.write(json.dumps({"captured": cap}) + "\n")
            out.flush()
        elif "burst" in d:
            n[0] += 1
            out.write(json.dumps(d["burst"]) + "\n")
            out.flush()
        elif "segment" in d:                      # --envelope: a keyed segment, its edges tied to its bursts
            out.write(json.dumps({"segment": d["segment"]}) + "\n")
            out.flush()
        elif "ramp" in d:                         # --ramp: a burst's PA ramp, measured on the gateway
            ramps.append(d["ramp"])
            out.write(json.dumps({"ramp": d["ramp"]}) + "\n")
            out.flush()
        elif "done" in d:
            s = d["done"]
            hold["done"] = True
            out.write(json.dumps({"summary": s}) + "\n")
            out.flush()
            kinds = ", ".join(f"{v} {k}" for k, v in sorted(s.get("kinds", {}).items()))
            print(f"{s['bursts']} bursts on {s['freq'] / 1e6:.5f} MHz ({s['reason']})" + (f": {kinds}" if kinds else ""),
                  file=human, flush=True)
            if s.get("complete") is False:            # a burst missing may not have been missing on the air
                lost = ", ".join(f"{v} {k}" for k, v in s.get("lost", {}).items() if v)
                print(f"WARNING: the receiver lost samples during this stream ({lost or str(s.get('dropped', 0)) + ' records dropped'}): "
                      "this result is not complete", file=sys.stderr, flush=True)
            cfo = s.get("cfo_hz")
            if cfo:
                tol = cfo.get("tol")
                print(f"cfo {cfo['mean']:+.1f} Hz mean ({cfo['min']:+.1f} to {cfo['max']:+.1f}), "
                      + (f"+-{tol:.1f} Hz for the gateway's crystal" if tol is not None
                         else "the gateway's crystal tolerance not known"), file=human, flush=True)
            env = s.get("envelope")
            if env:
                print(f"envelope: {env['segments']} keyed segments, noise {env['noise_dbfs']} dBFS, clipping "
                      f"{env['clip_pct']:.3f} %, {env['power_steps']} power steps, {env['overlaps']} overlaps, "
                      f"{env['unexplained_ms']:.1f} ms of carrier no burst explains", file=human, flush=True)
            if ramps:
                print(ramp_table(ramps, (env or {}).get("ramp", {})), file=human, flush=True)
            return 0 if s["bursts"] else EX_NO_SIGNAL
        return None
    try:
        rc = stream(a.where, on_port(a, {"op": "bursts", "session": a.session, "freq": a.freq, "seconds": a.seconds,
                              "max_bursts": a.bursts, "until_end": a.until_end, "cc": a.cc, "soft": a.soft,
                              "wait_max": a.wait_max, **({"envelope": True} if a.envelope else {}),
                              **({"ramp": True} if a.ramp or a.trace else {}),
                              **({"trace": True} if a.trace else {}),
                              **({"raw": True, **({"rate": a.rate} if a.rate else {}),
                                  **({"gain": a.gain} if a.gain is not None else {})} if a.raw else {})}),
                    on, hold, soft_end=True)
        if not hold["done"] and rc == 0:          # the stream ended with no summary: one from here
            s = {"bursts": n[0], "freq": a.freq * 1e6, "reason": "the gateway stopped answering"
                 if timer else "the connection ended"}
            out.write(json.dumps({"summary": s}) + "\n")
            out.flush()
            print(f"{n[0]} bursts on {a.freq:.5f} MHz ({s['reason']})", file=human, flush=True)
            rc = 0 if n[0] else EX_NO_SIGNAL
        return rc
    finally:
        for t in timer:
            t.cancel()
        if a.out:
            out.close()


def write_iq(a, req: dict, fmt_bytes: int) -> int:
    """capture / capture-trigger: the samples into a.out by their sample clock (a gap left as zeros), FILE.json after."""
    out = os.path.abspath(os.path.expanduser(a.out))
    f = open(out, "wb")
    st = {"sc0": None, "pos": 0}
    size = {"cs8": 2, "cs16": 4, "cf32": 8}

    def on(d, data):
        nonlocal fmt_bytes
        if "ready" in d or "armed" in d:
            if d.get("sc0") is not None:
                st["sc0"] = d["sc0"]
            if d.get("fmt") in size:                      # a receiver without wideband I/Q sends its channel's
                fmt_bytes = size[d["fmt"]]
            t0 = d.get("ready") or time.time()
            if "ready" in d:
                print(f"READY {time.strftime('%H:%M:%S', time.localtime(t0))}.{int(t0 * 1000) % 1000:03d} t0={t0:.3f} "
                      f"({'shared' if d.get('shared') else 'exclusive'}, tuned {d.get('center', 0):.5f}, "
                      f"pre-roll {d.get('pre_s', 0):.1f} s{', the channel ' + d['fmt'] if d.get('channel') else ''})",
                      flush=True)
            else:
                print(f"ARMED floor {d['armed'].get('floor_db')} dB", flush=True)
        elif "iq" in d and data is not None:
            sc = d["iq"]["sc"]
            if st["sc0"] is None:
                st["sc0"] = sc
            at = (sc - st["sc0"]) * fmt_bytes
            if at > st["pos"]:
                f.write(b"\0" * (at - st["pos"]))        # a gap: zeros, so file position stays sample index
                st["pos"] = at
            f.write(data)
            st["pos"] += len(data)
        elif "done" in d:
            m = d["done"]
            end = m.get("samples", 0) * fmt_bytes
            if end > st["pos"]:
                f.write(b"\0" * (end - st["pos"]))      # a gap at the end, or no samples at all
            f.close()
            with open(out + ".json", "w") as j:
                json.dump(m, j, indent=1)
            peak = m.get("peak_dbfs")
            print(f"wrote {m['seconds']:.2f} s of {m['freq'] / 1e6:.5f} MHz (tuned {m['center'] / 1e6:.5f}) to {out}"
                  f" ({m.get('overflows', 0)} overflows, ADC clipping {m.get('clip_pct', 0):.2f} %"
                  f"{'' if peak is None else f', peak {peak:.1f} dBFS'}){port_gain(m) if m.get('raw') else ''}",
                  flush=True)
            if m.get("clip_pct", 0) > 1.0:
                print(f"WARNING: {m['clip_pct']:.1f} % of I/Q samples at the ADC rails: the capture is saturated",
                      flush=True)
            if m.get("overflows") or m.get("gap_samples"):
                print(f"WARNING: samples lost during this capture ({m.get('gap_samples', 0)} filled with zeros): "
                      "its timing and content have holes", file=sys.stderr, flush=True)
            return 0
        return None
    try:
        rc = stream(a.where, req, on, soft_end=CAPTURE_SOFT_END and req.get("op") == "capture")  # a trigger: a close
    finally:
        if not f.closed:
            f.close()
    return rc


def port_gain(d) -> str:
    """A raw capture's receive port and gain, from a record that names them ("" from a gateway that doesn't)."""
    if d.get("rx_port") is None:
        return ""
    g = d.get("gain")
    return f", receive port {d['rx_port']}" + ("" if g is None else f" at {g:g} dB")


def raw_only(a) -> bool:
    """A bursts stream's --gain is a raw capture's: said, and refused, without --raw."""
    if a.raw or a.cmd_name != "dmr-bursts" or a.gain is None:
        return True
    print(f"{NOTE} --gain needs --raw: the receiver's own stream runs at its own gain (tune --gain sets it)",
          file=sys.stderr)
    return False


def cmd_capture(a) -> int:
    if not raw_only(a):
        return EX_UNAVAILABLE
    check_reach(a, a.freq, tx=False)
    req = {"op": "capture", "session": a.session, "freq": a.freq, "seconds": a.seconds, "pre_s": a.pre,
           "quiet": a.quiet, "mode": a.mode, "offset_khz": a.offset_khz, "wait_max": a.wait_max, "label": a.label}
    if a.gain is not None:
        req["gain"] = a.gain
    if a.fmt:
        req["fmt"] = a.fmt
    if a.raw:
        req["raw"] = True
        if a.rate:
            req["rate"] = a.rate
    on_port(a, req)
    if not a.quiet:
        return write_iq(a, req, 2)
    # --quiet: nothing transmits from the bench during it. A session of its own holds the modem; other sessions'
    # jobs wait until it's over
    c = Conn(a.where)
    try:
        c.send({"op": "session", "label": a.label or "capture --quiet", "expect_s": a.seconds})
        first = next(c.lines(), (None, None))[0]
        if first is None or "error" in first:
            print(json.dumps(first), file=sys.stderr)
            return EX_UNAVAILABLE
        rc = stream(a.where, {"op": "hold", "session": first["session"], "expect_s": a.seconds, "wait_max": a.wait_max},
                    lambda d, data: None)
        return rc if rc else write_iq(a, req, 2)
    finally:
        c.close()


def cmd_measure(a) -> int:
    """A measure plan (bench-api.md 14.12): the records as JSON lines on stdout (or --out), each capture line to stderr
    as it comes (a transmitter keys on it; --on-capture runs a command then), with --iq-dir each capture's samples"""
    try:
        plan = json.load(open(a.plan)) if a.plan != "-" else json.load(sys.stdin)
    except (OSError, ValueError) as e:
        print(f"{NOTE} --plan: {e}", file=sys.stderr)
        return 2
    plan = plan.get("plan", plan)
    if a.repeat is not None:
        plan["repeat"] = a.repeat
    if a.iq_dir:
        plan["keep_iq"] = True
        os.makedirs(a.iq_dir, exist_ok=True)
    out = open(a.out, "w") if a.out else sys.stdout
    cur = {"f": None, "name": None}
    seen = set()

    def on_line(d, data):
        if "capture" in d:
            c = d["capture"]
            # a channel step's line comes again when the duplex calibration started it over: the new t0 stands
            k = (c["step"], c["pass"], c["sub"])
            again = k in seen
            seen.add(k)
            print(f"{NOTE} capture step {c['step']} pass {c['pass']} sub {c['sub']}: {c['center_hz'] / 1e6:.4f} MHz "
                  f"from {c['t0']:.3f} for {c['seconds']:.3f} s{' (again: started over)' if again else ''}",
                  file=sys.stderr, flush=True)
            if a.on_capture:
                import subprocess
                env = dict(os.environ, RDOF_CAPTURE=json.dumps(c), RDOF_CAPTURE_AGAIN="1" if again else "0")
                subprocess.Popen(a.on_capture, shell=True, env=env)
            if cur["f"]:
                cur["f"].close()
                cur["f"] = None
            cur["name"] = "step%d_pass%d_sub%d.cs16" % (c["step"], c["pass"], c["sub"])
            if not a.captures:
                return None
        if "iq" in d:
            if a.iq_dir and data is not None:
                if cur["f"] is None:
                    cur["f"] = open(os.path.join(a.iq_dir, cur["name"] or "iq.cs16"), "wb")
                cur["f"].write(data)
            return None
        if "hop" in d and not a.hops:
            return None
        print(json.dumps(d), file=out, flush=True)
        if "done" in d:
            return 0 if not d["done"].get("failed") else 1
        return None
    try:
        return stream(a.where, {"op": "measure", "plan": plan}, on_line, soft_end=CAPTURE_SOFT_END)
    finally:
        if cur["f"]:
            cur["f"].close()
        if a.out:
            out.close()


def _until(c: Conn, keys) -> list:
    out = []
    for d, _ in c.lines():
        out.append(d)
        if any(k in d for k in keys):
            break
    return out


def _chan_step(where, mhz: float, port: int, seconds: float) -> dict:
    """One channel step (bench-api.md 14.12): the record, or {"error": why}"""
    plan = {"steps": [{"freq_hz": round(mhz * 1e6), "rx_port": port, "source": "channel", "seconds": seconds,
                       "threshold_dbfs": -150, "analyses": ["power", "fm"]}]}
    c = Conn(where)
    try:
        c.send({"op": "measure", "plan": plan})
        for d in _until(c, ("done", "error")):
            if "record" in d:
                r = d["record"]
                return r if r.get("channel_dbfs") is not None else {"error": r.get("error") or json.dumps(r)[:200]}
            if "error" in d:
                return {"error": d["error"]}
        return {"error": "no record"}
    finally:
        c.close()


def cmd_loopcal(a) -> int:
    """A loopback: --tx-port cabled (through a pad) to --rx-port. At each frequency the receiver is tuned there (both
    ports, a tap on the RX port at --gain), its channel's floor measured, the TX port keyed at --power-dbm (an FM carrier,
    no modulation), and the channel measured once the carrier is 10 dB over that floor. A JSON line a frequency: rx_dbfs
    (the channel's mean), loop_db (rx_dbfs - gain - power_dbm: the loop's gain, the pad's loss in it), snr_db,
    spread_db (top less floor of the 1 ms envelope over the keyed capture), cfo_hz, clip_pct, the job's tx_fault. Relative
    only: nothing is stored on the board."""
    where = a.where
    out = open(a.out, "w") if a.out else sys.stdout
    sess = Conn(where)
    sess.send({"op": "session", "label": a.label or "loopcal", "expect_s": 15 * len(a.freqs), "max_s": 60 + 30 * len(a.freqs)})
    first = next(sess.lines(), (None, None))[0]
    if not first or "error" in first:
        print(f"{NOTE} session: {json.dumps(first)}", file=sys.stderr)
        return 1
    sid = first["session"]
    rc = 0
    try:
        for mhz in a.freqs:
            rec: dict = {"freq_mhz": mhz, "tx_port": a.tx_port, "rx_port": a.rx_port, "power_dbm": a.power_dbm,
                         "gain_db": a.gain}
            tune = {"op": "tune", "session": sid, "center": round(mhz + 0.2, 6)}
            if a.rx_port == 2:
                tune["ports"] = [1, 2]
            else:
                tune["taps"], tune["gain"] = [mhz], a.gain
            steps = [tune]
            if a.rx_port == 2:
                steps.append({"op": "tune", "session": sid, "rx_port": 2, "gain": a.gain, "taps": [mhz]})
            for req in steps:
                c = Conn(where)
                try:
                    c.send(req)
                    last = (_until(c, ("tuned", "error")) or [{}])[-1]
                finally:
                    c.close()
                if "tuned" not in last:
                    rec["error"] = f"tune: {last.get('error') or json.dumps(last)[:200]}"
                    break
            if "error" not in rec:
                time.sleep(0.5)
                fl = _chan_step(where, mhz, a.rx_port, 0.3)
                if "error" in fl:
                    rec["error"] = f"floor: {fl['error']}"
            if "error" in rec:
                print(json.dumps(rec), file=out, flush=True)
                rc = 1
                continue
            floor = fl["channel_dbfs"]
            tx: dict = {}

            def run_tx():
                req = {"op": "tx", "mode": "fm", "freq": mhz, "session": sid, "label": a.label or "loopcal",
                       "power_dbm": a.power_dbm, "program": [{"kind": "silence", "s": a.seconds + 4.0}]}
                if a.tx_port is not None:
                    req["tx_port"] = a.tx_port
                c = Conn(where)
                try:
                    c.send(req)
                    for d in _until(c, ("done", "error")):
                        if "done" in d:
                            tx["done"] = d["done"]
                        elif "error" in d:
                            tx["error"] = d["error"]
                finally:
                    c.close()
            th = threading.Thread(target=run_tx, daemon=True)
            th.start()
            got, t_end = None, time.time() + 6.0
            while time.time() < t_end and th.is_alive():    # the carrier up: 10 dB over the floor
                r = _chan_step(where, mhz, a.rx_port, 0.1)
                if r.get("channel_dbfs") is not None and r["channel_dbfs"] > floor + 10:
                    got = _chan_step(where, mhz, a.rx_port, a.seconds)
                    break
            if got is None or "error" in got:
                rec["error"] = (f"measure: {got['error']}" if got else
                                f"no carrier 10 dB over the floor ({floor:.1f} dBFS) on rx_port {a.rx_port}")
            th.join(a.seconds + 15)    # the job runs out (its tx_fault comes with its done)
            if tx.get("error"):
                rec["error"] = f"tx: {tx['error']}"
            f = (tx.get("done") or {}).get("tx_fault")
            rec["tx_fault"] = f
            if got and "error" not in got:
                p = got["channel_dbfs"]
                rec.update(rx_dbfs=p, loop_db=round(p - a.gain - a.power_dbm, 2), floor_dbfs=floor,
                           snr_db=round(p - floor, 1),
                           spread_db=round((got.get("top_dbfs") or p) - (got.get("floor_dbfs") or p), 2),
                           cfo_hz=(got.get("fm") or {}).get("cfo_hz"), clip_pct=got.get("clip_pct"))
            if "error" in rec or (f and not f.get("ok", True)):
                rc = 1
            print(json.dumps(rec), file=out, flush=True)
            if "loop_db" in rec:
                print(f"{NOTE} {mhz:.4f} MHz: {rec['rx_dbfs']:.2f} dBFS at {a.gain:g} dB, loop {rec['loop_db']:+.2f} dB, "
                      f"SNR {rec['snr_db']:.1f} dB, spread {rec['spread_db']:.2f} dB", file=sys.stderr, flush=True)
            else:
                print(f"{NOTE} {mhz:.4f} MHz: {rec.get('error')}", file=sys.stderr, flush=True)
    finally:
        sess.close()
        if a.out:
            out.close()
    return rc


def cmd_capture_trigger(a) -> int:
    check_reach(a, a.freq, tx=False)
    req = {"op": "trigger", "session": a.session, "freq": a.freq, "bw": a.bw, "pre_s": a.pre, "post_s": a.post,
           "threshold_db": a.threshold, "min_ms": a.min_ms, "timeout_s": a.timeout, "fmt": a.fmt,
           "until_end": a.until_end, "max_s": a.max_s, "floor_db": a.floor_db, "floor_s": a.floor_s}
    return write_iq(a, on_port(a, req), 8 if a.fmt == "cf32" else 4)


def cmd_track(a) -> int:
    """A keying's carrier, followed from the rise to the drop: a JSON line an interval (to --out or stdout), the
    summary after; the figures on stderr when the lines go to stdout."""
    check_reach(a, a.freq, tx=False)
    out = open(a.out, "w") if a.out else sys.stdout
    human = sys.stdout if a.out else sys.stderr

    def tol(v):
        return f"+-{v:.1f} Hz" if v is not None else "tolerance not known"

    def on(d, data):
        if "armed" in d:
            print(f"ARMED floor {d['armed'].get('floor_db')} dB", file=human, flush=True)
        elif "track" in d:
            out.write(json.dumps(d["track"]) + "\n")
            out.flush()
        elif "done" in d:
            m = d["done"]
            out.write(json.dumps({"summary": m}) + "\n")
            out.flush()

            def hz(k):
                return "-" if m.get(k) is None else f"{m[k]:+.1f}"
            print(f"{m['lines']} lines over {m['seconds']:.1f} s on {m['freq'] / 1e6:.5f} MHz ({m['mode']}, "
                  f"SNR {m['snr_db']:.0f} dB): settled {hz('settled_hz')} Hz, start {hz('start_hz')}, drift "
                  f"{hz('drift_hz')} by {m['drift_s']:.0f} s, std {m['std_hz'] if m.get('std_hz') is not None else '-'}, {tol(m.get('freq_tol_hz'))} for the "
                  f"gateway's crystal ({m.get('ppm_source')}, {'trusted' if m.get('trusted_throughout') else 'not trusted'}"
                  f" throughout, moved {m.get('ppm_moved', 0):.3f} ppm)"
                  + (f"; {m['gap_ms']:.0f} ms of samples lost" if m.get("gap_ms") else ""), file=human, flush=True)
            why = {"not_trusted": "the gateway's crystal correction wasn't the trusted sample clock: hz may be off by "
                                  "more than its usual tolerance",
                   "not_settled": "the gateway was still warming up: its crystal and its correction may be moving",
                   "ppm_moved": "the gateway's correction changed during the keying (its hold lapsed): see ppm on each line",
                   "gaps": "samples were lost: the lines may be missing parts of the keying"}
            for w in m.get("warnings") or []:
                print(f"rfoundry-bench: warning: {why.get(w, w)}", file=sys.stderr, flush=True)
            return 0 if m["lines"] else EX_NO_SIGNAL
        return None
    try:
        req = {"op": "track", "session": a.session, "freq": a.freq, "mode": a.mode, "bw": a.bw,
               "interval_ms": a.interval_ms, "threshold_db": a.threshold, "min_ms": a.min_ms,
               "timeout_s": a.timeout, "max_s": a.max_s, "post_s": a.post, "drift_s": a.drift_s,
               "floor_s": a.floor_s, "floor_db": a.floor_db,
               **({"line_ms": a.line_ms} if a.line_ms is not None else {})}
        return stream(a.where, on_port(a, req), on)
    finally:
        if a.out:
            out.close()


# ── signal modes: tx / rx (bench-api.md section 14.6) ──

def _num(x: str) -> float:
    try:
        return float(x)
    except ValueError:
        raise ValueError(f"{x!r} isn't a number")


def _hz(x: str):
    v = [_num(h) for h in x.replace("-", "+").split("+")]
    return v[0] if len(v) == 1 else v


def segment(spec: str) -> dict:
    """One tx fm SEGMENT (KIND:ARG...) as a program entry."""
    level = None
    if "@" in spec:
        spec, _, lv = spec.rpartition("@")
        level = _num(lv)
    kind, *args = spec.split(":")
    kv = dict(x.split("=", 1) for x in args if "=" in x)
    pos = [x for x in args if "=" not in x]
    seg: dict = {"kind": kind}
    if kind == "tone":
        if not pos:
            raise ValueError("tone:HZ[:S]")
        seg["hz"] = _hz(pos[0])
        if len(pos) > 1:
            seg["s"] = _num(pos[1])
    elif kind == "sweep":
        if not pos or "-" not in pos[0]:
            raise ValueError("sweep:FROM-TO[:S][:log]")
        seg["hz"] = [_num(h) for h in pos[0].split("-")]
        for x in pos[1:]:
            if x == "log":
                seg["log"] = True
            else:
                seg["s"] = _num(x)
    elif kind == "dtmf":
        if not pos:
            raise ValueError("dtmf:DIGITS[:S]")
        seg["digits"] = pos[0]
        if len(pos) > 1:
            seg["s"] = _num(pos[1])
    elif kind in ("silence", "noise"):
        if pos:
            seg["s"] = _num(pos[0])
    elif kind == "pcm":
        pass
    elif kind in ("afsk", "fsk"):
        seg["kind"] = "fsk"
        if "hex" in kv:
            seg["hex"] = kv.pop("hex")
        elif pos:
            seg["text"] = ":".join(pos)
        else:
            raise ValueError("afsk:TEXT or afsk:hex=HEX")
    else:
        raise ValueError(f"no segment kind {kind!r} (tone, sweep, dtmf, silence, noise, afsk, pcm)")
    for k, v in kv.items():
        if k == "hz":
            seg["hz"] = _hz(v)
        elif k in ("nrzi", "lsb", "log"):
            seg[k] = v not in ("0", "false", "no")
        elif k in ("text", "hex", "digits"):
            seg[k] = v
        else:
            seg[k] = _num(v)
    if level is not None:
        seg["level"] = level
    return seg


def read_pcm(path: str, rate: Optional[float]) -> Tuple[bytes, float]:
    """A WAV (its first channel), or raw int16 LE mono at rate: (int16 LE bytes, rate)."""
    if path.lower().endswith(".wav"):
        with wave.open(path, "rb") as w:
            ch, width, fs = w.getnchannels(), w.getsampwidth(), w.getframerate()
            raw = w.readframes(w.getnframes())
        if width not in (1, 2):
            raise ValueError(f"{path}: {8 * width}-bit WAV (16 or 8 bit PCM only)")
        n = len(raw) // (width * ch)
        if width == 2:
            pcm = b"".join(raw[i * 2 * ch:i * 2 * ch + 2] for i in range(n)) if ch > 1 else raw[:2 * n]
        else:   # unsigned 8 bit
            pcm = b"".join(((b - 128) << 8).to_bytes(2, "little", signed=True) for b in raw[::ch][:n])
        return pcm, float(rate or fs)
    with open(path, "rb") as f:
        raw = f.read()
    return raw[:len(raw) & ~1], float(rate or 8000)


NOISE_FIELDS = (("noise_bw", "noise_bw"), ("cn_db", "cn_db"), ("noise_dbm", "noise_dbm"),
                ("noise_offset_hz", "noise_offset"), ("noise_seed", "noise_seed"))


def noise_fields(a) -> list:
    """A tx command's noise options and --tx-port as the request's fields (bench-api.md 14.6)."""
    return [(k, getattr(a, attr, None)) for k, attr in NOISE_FIELDS] + [("tx_port", getattr(a, "tx_port", None))]


def add_noise_args(s, alone: bool = False) -> None:
    """The noise options on a tx command (under the carrier, or alone: tx noise), and its --tx-port."""
    s.add_argument("--tx-port", type=int, default=None, choices=(1, 2),
                   help="the transmit port (info's tx_ports; 1 by default)")
    s.add_argument("--noise-bw", type=float, default=None, required=alone,
                   help="Hz: the band the noise fills, around the carrier (1000-50000)")
    if not alone:
        g = s.add_mutually_exclusive_group()
        g.add_argument("--cn-db", type=float, default=None, help="the carrier over the noise in --noise-bw, dB")
        g.add_argument("--noise-dbm", type=float, default=None, help="the noise's level in --noise-bw, dBm")
    s.add_argument("--noise-offset", type=float, default=None,
                   help="Hz: the noise's center from --freq (0; up to +-200000)")
    s.add_argument("--noise-seed", type=int, default=None, help="the noise's seed (1)")


def cmd_tx_noise(a) -> int:
    """tx noise: band-limited noise alone, no carrier (bench-api.md section 14.6)."""
    req: dict = {"op": "tx", "mode": "noise", "freq": a.freq, "seconds": a.seconds, "power_dbm": a.power_dbm,
                 "session": a.session, "wait_max": a.wait_max, "label": a.label}
    for k, v in noise_fields(a):
        if v is not None:
            req[k] = v
    check_reach(a, a.freq, tx=True)
    rc = tx_preflight(a)
    if rc:
        return rc

    def on(d, _):
        print(json.dumps(d), flush=True)
        if "done" in d:
            return tx_done_rc(a, d["done"], 1 if d["done"].get("cut") else 0)
        return None
    return stream(a.where, req, on)


def cmd_tx_sig(a) -> int:
    """tx fm, tx am: a signal mode's program (bench-api.md section 14.6)."""
    try:
        prog = json.loads(a.program) if a.program else [segment(x) for x in a.segments]
    except (ValueError, TypeError) as e:
        print(f"{NOTE} {e}", file=sys.stderr)
        return 1
    req: dict = {"op": "tx", "mode": a.mode_name, "freq": a.freq, "session": a.session, "wait_max": a.wait_max,
                 "label": a.label}
    fields = [("power_dbm", a.power_dbm), ("power", a.power), ("lead_s", a.lead), ("tail_s", a.tail), ("repeat", a.repeat), ("seed", a.seed)]
    fields += noise_fields(a)
    if a.mode_name == "fm":
        fields += [("dev_hz", a.dev), ("ctcss", a.ctcss), ("dcs", a.dcs), ("sub_dev_hz", a.sub_dev),
                   ("sub_end_s", a.sub_end), ("preemph_us", a.preemph_us)]
    else:
        fields += [("depth", a.depth), ("offset_hz", a.offset)]
    for k, v in fields:
        if v is not None:
            req[k] = v
    if prog:
        req["program"] = prog
    check_reach(a, a.freq, tx=True)
    pcm = b""
    if a.pcm:
        try:
            pcm, rate = read_pcm(a.pcm, a.pcm_rate)
        except (OSError, ValueError, wave.Error) as e:
            print(f"{NOTE} {e}", file=sys.stderr)
            return 1
        req["pcm"] = {"rate": rate, "samples": len(pcm) // 2}
    elif any(s.get("kind") == "pcm" for s in prog):
        print(f"{NOTE} a pcm segment needs --pcm FILE", file=sys.stderr)
        return 1
    rc = tx_preflight(a)
    if rc:
        return rc
    hold: dict = {}

    def send_pcm():    # TCP's flow control paces it: the gateway reads as its buffer empties
        try:
            hold["conn"].s.sendall(pcm)
        except OSError:
            pass

    def on(d, data):
        if "tx" in d and pcm:
            threading.Thread(target=send_pcm, daemon=True).start()
        print(json.dumps(d), flush=True)
        if "done" in d:
            return tx_done_rc(a, d["done"], 1 if d["done"].get("cut") else 0)
        return None
    return stream(a.where, req, on, hold)


def cmd_tx_fsk4(a) -> int:
    """tx fsk4: raw dibits on the carrier (bench-api.md section 14.6)."""
    req: dict = {"op": "tx", "mode": "fsk4", "freq": a.freq, "session": a.session, "wait_max": a.wait_max,
                 "label": a.label}
    data = b""
    if a.carrier:   # several carriers, each its own symbols in the request (bench-api.md 14.6)
        if a.stream:
            print(f"{NOTE} --carrier takes its symbols in the request, not --stream", file=sys.stderr)
            return 1
        req["carriers"] = []
        for spec in a.carrier:
            mhz, path, *kv = spec.split(":")
            try:
                with open(path, "rb") as f:
                    cr: dict = {"freq": float(mhz), "hex": f.read().hex()}
                for item in kv:
                    k, _, v = item.partition("=")
                    cr[k] = v if k in ("shape",) else json.loads(v)
            except (OSError, ValueError) as e:
                print(f"{NOTE} --carrier {spec}: {e}", file=sys.stderr)
                return 1
            req["carriers"].append(cr)
    elif a.stream:   # open-ended: the dibits as they come (a file or stdin), a half-close at their end
        if not a.dibits or a.symbols or a.repeat or a.gap is not None:
            print(f"{NOTE} --stream takes --dibits FILE or - (stdin), not --symbols, --repeat or --gap",
                  file=sys.stderr)
            return 1
        req.update({"stream": True, "seconds": a.seconds})
        for k, v in (("ahead_s", a.ahead), ("idle_hex", a.idle_hex)):
            if v is not None:
                req[k] = v
    elif a.dibits:
        try:
            with open(a.dibits, "rb") as f:
                data = f.read()
        except OSError as e:
            print(f"{NOTE} {e}", file=sys.stderr)
            return 1
        if not data:
            print(f"{NOTE} {a.dibits} is empty", file=sys.stderr)
            return 1
        req["symbols"] = a.symbols if a.symbols else 4 * len(data)
        data = data[:(req["symbols"] + 3) // 4]
    else:
        req["hex"] = a.hex
        if a.symbols:
            req["symbols"] = a.symbols
    if a.invert:
        req["invert"] = True
    for k, v in (("baud", a.baud), ("shape", a.shape), ("rolloff", a.rolloff), ("bt", a.bt), ("bits", a.bits),
                 ("dev_hz", a.dev), ("dev_scale_pct", a.dev_scale),
                 ("offset_hz", a.offset), ("clip_hz", a.clip), ("repeat", a.repeat), ("gap_s", a.gap),
                 ("lead_s", a.lead), ("tail_s", a.tail), ("power_dbm", a.power_dbm), ("power", a.power),
                 *noise_fields(a)):
        if v is not None:
            req[k] = v
    for mhz in [a.freq] + [c["freq"] for c in req.get("carriers", [])]:
        check_reach(a, mhz, tx=True)
    rc = tx_preflight(a)
    if rc:
        return rc
    hold: dict = {}

    def send():    # all at once: TCP's flow control paces it
        try:
            hold["conn"].s.sendall(data)
        except OSError:
            pass

    def send_stream():    # as it comes; the gateway reads as its ahead_s ring empties
        try:
            f = sys.stdin.buffer if a.dibits == "-" else open(a.dibits, "rb")
            with f:
                while True:
                    b = f.read1(4096) if hasattr(f, "read1") else f.read(4096)
                    if not b:
                        break
                    hold["conn"].s.sendall(b)
            hold["conn"].s.shutdown(socket.SHUT_WR)    # the stream's end: the rest plays, then the report
        except OSError as e:
            print(f"{NOTE} {e}", file=sys.stderr)

    def on(d, _):
        if "tx" in d and a.stream:
            threading.Thread(target=send_stream, daemon=True).start()
        elif "tx" in d and data:
            threading.Thread(target=send, daemon=True).start()
        print(json.dumps(d), flush=True)
        if "done" in d:
            return tx_done_rc(a, d["done"], 1 if d["done"].get("cut") else 0)
        return None
    return stream(a.where, req, on, hold)


def cmd_tx_iq(a) -> int:
    """tx iq: the client's complex baseband (cs16) at --rate, several carriers in one keying (bench-api.md 14.6)."""
    req: dict = {"op": "tx", "mode": "iq", "freq": a.freq, "rate": a.rate, "seconds": a.seconds, "stream": True,
                 "session": a.session, "wait_max": a.wait_max, "label": a.label}
    if a.carriers:
        req["carriers"] = a.carriers
    for k, v in (("ahead_s", a.ahead), ("power_dbm", a.power_dbm), ("power", a.power), *noise_fields(a)):
        if v is not None:
            req[k] = v
    for mhz in [a.freq] + (a.carriers or []):
        check_reach(a, mhz, tx=True)
    try:    # before the request: a file that can't be read would leave the job keyed on zeros until --seconds
        src = sys.stdin.buffer if a.iq == "-" else open(a.iq, "rb")
    except OSError as e:
        print(f"{NOTE} {e}", file=sys.stderr)
        return 1
    rc = tx_preflight(a)
    if rc:
        return rc
    hold: dict = {}

    def send():    # as it comes; the gateway reads as its ahead_s ring empties, a half-close at the end
        try:
            with src as f:
                while True:
                    b = f.read1(65536) if hasattr(f, "read1") else f.read(65536)
                    if not b:
                        break
                    hold["conn"].s.sendall(b)
            hold["conn"].s.shutdown(socket.SHUT_WR)
        except OSError as e:
            print(f"{NOTE} {e}", file=sys.stderr)

    def on(d, _):
        if "tx" in d:
            threading.Thread(target=send, daemon=True).start()
        print(json.dumps(d), flush=True)
        if "done" in d:
            return tx_done_rc(a, d["done"], 1 if d["done"].get("cut") or d["done"].get("underruns") else 0)
        return None
    return stream(a.where, req, on, hold)


class _Wav:
    def __init__(self, path: str, rate: float) -> None:
        self.w = wave.open(path, "wb")
        self.w.setnchannels(1)
        self.w.setsampwidth(2)
        self.w.setframerate(int(round(rate)))
        self.rate = rate

    def zeros(self, n: int) -> None:
        self.w.writeframes(b"\0\0" * n)


def cmd_rx_sig(a) -> int:
    """rx fm, rx am, rx fsk4: a signal mode's receiver, its streams to WAVs."""
    check_reach(a, a.freq, tx=False)
    if a.mode_name == "fsk4":
        files = {"disc": a.disc, "filt": a.filt}
    else:
        raw = "disc" if a.mode_name == "fm" else "env"
        files = {"audio": a.audio, raw: getattr(a, raw)}
    streams = [x for x, f in files.items() if f]
    req: dict = on_port(a, {"op": "rx", "mode": a.mode_name, "freq": a.freq, "seconds": a.seconds,
                            "session": a.session, "wait_max": a.wait_max, "label": a.label,
                            "streams": ",".join(streams)})
    fields = [("bw", a.bw), ("squelch_dbfs", a.squelch_dbfs), ("squelch_over_db", a.squelch_over)]
    if a.mode_name != "fsk4":
        fields += [("block_s", a.block_s), ("spectrum_hz", a.spectrum_hz)]
    if a.mode_name == "fsk4":
        fields += [("shape", a.shape), ("filter", a.filter), ("baud", a.baud), ("sync", a.sync),
                   ("sync_len", a.sync_len), ("sync_min", a.sync_min), ("frame", a.frame)]
    elif a.mode_name == "fm":
        fields += [("deemph_us", a.deemph_us), ("nominal_dev_hz", a.nominal_dev), ("audio_full_hz", a.audio_full_hz)]
        fields += [(k, True) for k in ("dtmf", "tones", "aprs") if getattr(a, k)]
    else:
        fields += [("audio_lo_hz", a.audio_lo), ("audio_hi_hz", a.audio_hi), ("nominal_depth", a.nominal_depth),
                   ("audio_full", a.audio_full)]
    for k, v in fields:
        if v is not None:
            req[k] = v
    st: dict = {"wavs": {}, "rate": None}
    rec = open(a.records, "w") if a.records else None

    def on(d, data):
        if "rx" in d:
            h = d["rx"]
            st["rate"] = h.get("rate")
            for sd in h.get("streams", []):
                if files.get(sd["name"]):
                    st["wavs"][sd["name"]] = _Wav(files[sd["name"]], sd["rate"])
            print(json.dumps(d), flush=True)
            return None
        if "pcm" in d and data is not None:
            w = st["wavs"].get(d["pcm"]["stream"])
            if w:
                w.w.writeframes(data)
            return None
        if "gap" in d and "samples" in d["gap"] and st["rate"]:     # lost: zeros keep the audio's timing
            for w in st["wavs"].values():
                w.zeros(int(round(d["gap"]["samples"] * w.rate / st["rate"])))
        if rec:
            rec.write(json.dumps(d) + "\n")
        if "rec" in d and not a.quiet:
            print(json.dumps(d), flush=True)
        elif "rec" not in d:
            print(json.dumps(d), flush=True)
        if "done" in d:
            return 0 if d["done"].get("samples") else EX_NO_SIGNAL
        return None
    try:
        return stream(a.where, req, on)
    finally:
        for w in st["wavs"].values():
            w.w.close()
        if rec:
            rec.close()


def cmd_mssim(a) -> int:
    """The confirmed-data responder: arm it with a profile, disarm it, read its log, or watch the log until it's off."""
    req = {"op": "mssim", "action": "status" if a.action == "watch" else a.action, "session": a.session}
    if a.action == "arm":
        if a.freq is None:
            print(f"{NOTE} arm needs --freq", file=sys.stderr)
            return 2
        prof = a.profile or "{}"
        if prof.startswith("@"):
            with open(prof[1:]) as f:
                prof = f.read()
        req.update(json.loads(prof))
        req.update({"op": "mssim", "action": "arm", "freq": a.freq, "cc": a.cc, "seconds": a.seconds})
        if a.power is not None:
            req["power"] = a.power
    if a.action != "watch":
        req["since"] = a.since
        return stream(a.where, req, printer)
    since, last = a.since, {}

    def on(d, data):
        nonlocal since
        m = d.get("mssim", {})
        for e in m.get("log", []):
            print(json.dumps(e), flush=True)
        since = m.get("next", since)
        last.update(m)
    while True:
        rc = stream(a.where, dict(req, since=since), on)
        if rc or not (last.get("armed") or last.get("arming")):
            if not rc:
                print(f"{NOTE} the responder is off: {last.get('ended') or 'not armed'}", file=sys.stderr)
            return rc
        time.sleep(a.interval)


def site_status(where) -> dict:
    """The site op's status; {} while the gateway restarts (nothing answers)"""
    try:
        return request(where, {"op": "site", "action": "status"}).get("site", {})
    except (OSError, Gone):
        return {}


def cmd_site(a) -> int:
    """A test site in place of the gateway's settings (bench-api.md 14.13): start one (--wait: until it runs), its
    status, a line for its air MSs, stop it (--wait: until the settings run again)."""
    req = {"op": "site", "action": a.action}
    if a.action == "start":
        if not a.carrier:
            print(f"{NOTE} start needs --carrier OUT:IN[:CHAN[:tscc]]", file=sys.stderr)
            return 2
        cars = []
        for c in a.carrier:
            f = c.split(":")
            car = {"out": float(f[0]), "in": float(f[1])}
            if len(f) > 2 and f[2]:
                car["chan"] = int(f[2])
            if len(f) > 3:
                car["tscc"] = f[3] == "tscc"
            cars.append(car)
        req.update({"carriers": cars, "seconds": a.seconds, "air_ms": a.air_ms, "air_id": a.air_id,
                    "air_tg": a.air_tg})
        if a.cc is not None:
            req["cc"] = a.cc
        if a.network:
            req["network"] = True
        if a.air_ambe:
            with open(a.air_ambe, "rb") as f:
                req["air_ambe_hex"] = f.read().hex()
        if a.tier3:
            t = a.tier3
            if t.startswith("@"):
                with open(t[1:]) as f:
                    t = f.read()
            req["tier3"] = json.loads(t)
    elif a.action == "air":
        if not a.line:
            print(f"{NOTE} air needs the line", file=sys.stderr)
            return 2
        req["line"] = " ".join(a.line)
    d = request(a.where, req)
    print(json.dumps(d), flush=True)
    if "error" in d:
        return 1
    if a.action in ("start", "stop") and a.wait:
        want = a.action == "start"
        t = time.time() + a.wait
        time.sleep(1.0)
        while time.time() < t:
            st = site_status(a.where)
            if st and bool(st.get("running")) == want and not st.get("starting") and not st.get("stopping"):
                if not want or all(m.get("registered") for m in st.get("air") or []):
                    print(json.dumps({"site": st}), flush=True)
                    return 0
            time.sleep(1.0)
        print(f"{NOTE} the site isn't {'running' if want else 'stopped'} after {a.wait:g} s", file=sys.stderr)
        return 1
    return 0


def cmd_ipgw(a) -> int:
    """The IP gateway: arm it (mode listen: a UDP port on the bench whose datagrams go down to radios, their answers
    up; mode routed: radio_net routed to the bench, e.g. with tools/rfg_route.py), disarm it, or read its counters."""
    req = {"op": "ipgw", "action": a.action, "session": a.session}
    if a.action == "arm":
        if a.freq is None:
            print(f"{NOTE} arm needs --freq", file=sys.stderr)
            return 2
        req.update({"freq": a.freq, "cc": a.cc, "seconds": a.seconds, "id": a.id, "mode": a.mode})
        if a.mode == "listen":
            req["listen"] = a.listen
        if a.hosts:
            req["hosts"] = a.hosts
        if a.preambles:
            req["preambles"] = a.preambles
        if a.to:
            req["to"] = a.to
        if a.power_dbm is not None:
            req["power_dbm"] = a.power_dbm
        elif a.power is not None:
            req["power"] = a.power
    return stream(a.where, req, printer)


def cmd_unsupported(a) -> int:
    return stream(a.where, {"op": a.cmd_name}, printer)


# ── run: the bench tools' command lines, as jobs ──

def _tool_index(argv) -> int:
    for i, x in enumerate(argv):
        if os.path.basename(x) in ("bench_tx.py", "bench_repeater.py"):
            return i
    return -1


def bench_tx_parser() -> argparse.ArgumentParser:
    """bench_tx.py's options (its --help is the reference); the gateway refuses the ones it can't honor."""
    ap = argparse.ArgumentParser(prog="bench_tx.py", add_help=False)
    ap.add_argument("--port")
    ap.add_argument("--freq", type=float, default=438.5)
    ap.add_argument("--cc", type=int, default=2)
    ap.add_argument("--power", type=int, default=255)        # the older form: 0-255 on the transmitter's range
    ap.add_argument("--power-dbm", type=float)                # dBm at the antenna; the gateway takes it over --power
    ap.add_argument("--dev-scale", type=float)                # the DMR deviation, a fraction of nominal: 0.5-1.5
    ap.add_argument("--noise-bw", type=float)                 # noise on the job (bench-api.md 14.6): its band, Hz,
    ap.add_argument("--cn-db", type=float)                    # the carrier over it, dB,
    ap.add_argument("--noise-dbm", type=float)                # or its level, dBm;
    ap.add_argument("--noise-offset", dest="noise_offset_hz", type=float)   # its center from --freq, Hz
    ap.add_argument("--noise-seed", type=int)
    ap.add_argument("--rx-offset", type=int)
    ap.add_argument("--tx-offset", type=int)
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--listen-after", type=float, default=0)
    ap.add_argument("--ambe-out")
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p, dst):
        p.add_argument("--src", type=int, default=9990301)
        p.add_argument("--dst", type=int, default=dst)
        p.add_argument("--family", choices=("ms", "bs", "ts1", "ts2"), default="ms")
        p.add_argument("--burst-cc", type=int)
        p.add_argument("--offset-hz", type=float)           # the carrier this far from --freq (bench-api.md 14.3)
    v = sub.add_parser("voice", add_help=False)
    common(v, 215)
    v.add_argument("--private", action="store_true")
    v.add_argument("--superframes", type=int)               # 3, or a sweep's steps x --superframes-per-step
    v.add_argument("--offset-sweep")                        # FROM:TO:STEP in Hz: one call through the offsets
    v.add_argument("--superframes-per-step", type=int)
    v.add_argument("--headers", type=int)
    v.add_argument("--terminators", type=int)
    v.add_argument("--late", type=int)
    v.add_argument("--calls", type=int, default=1)
    v.add_argument("--gap-ms", type=int, default=120)
    v.add_argument("--lead-ms", type=float)                 # the carrier up this long before each first header
    v.add_argument("--lead", choices=("carrier", "idle"))   # and what it carries (bench-api.md 14.3)
    v.add_argument("--src2", type=int, default=9990302)
    v.add_argument("--ambe")
    v.add_argument("--talker-alias")
    v.add_argument("--gps")
    v.add_argument("--pi", action="store_true")
    v.add_argument("--service-options")
    v.add_argument("--emergency", action="store_true")
    c = sub.add_parser("csbk", add_help=False)
    common(c, 9801276)
    c.add_argument("--count", type=int, default=4)
    c.add_argument("--opcode")
    c.add_argument("--fid", default="0")
    c.add_argument("--octet3", default="0")
    d = sub.add_parser("data", add_help=False)
    common(d, 9801276)
    for o in ("--confirmed", "--tms-no-ack", "--etsi-no-response", "--group"):
        d.add_argument(o, action="store_true")
    for o in ("--tms", "--etsi", "--ip-text", "--udp-payload"):
        d.add_argument(o)
    for o, dflt in (("--octets", 40), ("--tms-seq", 1), ("--udp-port", None), ("--udp-src-port", None),
                    ("--udp-octets", 40), ("--preambles", 2), ("--repeat", 1), ("--repeat-gap-ms", 0)):
        d.add_argument(o, type=int, default=dflt)
    ob = sub.add_parser("outbound", add_help=False)     # a repeater's downlink: BS idle bursts, the CACH, both slots
    ob.add_argument("--seconds", type=float, default=10)
    ob.add_argument("--src", type=int)
    ob.add_argument("--slots", default="1,2")            # the slots reported (both are sent)
    ob.add_argument("--voice", type=json.loads)          # voice calls in the slots: a JSON list (bench-api.md 14.3)
    ob.add_argument("--voice-slot", type=int)            # refused by the gateway: give the calls as --voice
    ob.add_argument("--family", choices=("ms", "bs", "ts1", "ts2"))
    ls = sub.add_parser("listen", add_help=False)
    ls.add_argument("--seconds", type=float, default=20)
    ls.add_argument("--json", action="store_true")
    sub.add_parser("selftest", add_help=False)
    return ap


def bench_repeater_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog="bench_repeater.py", add_help=False)
    ap.add_argument("--rx", type=float, required=True)
    ap.add_argument("--tx", type=float, required=True)
    ap.add_argument("--cc", type=int, default=2)
    ap.add_argument("--power", type=int, default=255)
    ap.add_argument("--power-dbm", type=float)
    ap.add_argument("--dev-scale", type=float)
    ap.add_argument("--seconds", type=float, default=60)
    ap.add_argument("--slots", default="1,2")
    ap.add_argument("--hang", type=float, default=4.0)
    ap.add_argument("--call-hang", type=float, default=3.0)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--beacon", type=float, default=0.0)     # seconds between idle beacons (0: none)
    ap.add_argument("--beacon-len", type=float, default=4.0)
    ap.add_argument("--beacon-phase", type=float, default=2.0)
    ap.add_argument("--rx-offset", type=float)                # refused by the gateway: its own receiver and transmitter
    ap.add_argument("--tx-offset", type=float)
    ap.add_argument("--port")
    return ap


def job_of(argv) -> Tuple[Optional[dict], str]:
    """The job a bench tool's command line describes, or (None, why not)."""
    i = _tool_index(argv)
    if i < 0:
        return None, ("the gateway runs the bench tools' jobs (bench_tx.py, bench_repeater.py), not programs: "
                      + shlex.join(argv))
    tool = os.path.basename(argv[i])[:-3]
    p = bench_tx_parser() if tool == "bench_tx" else bench_repeater_parser()
    args = list(argv[i + 1:])
    for k in range(len(args) - 1):                       # a sweep from a negative offset reads as an option
        if args[k] == "--offset-sweep":
            args[k:k + 2] = ["--offset-sweep=" + args[k + 1], ""]
    args = [x for x in args if x != ""]
    try:
        ns, extra = p.parse_known_args(args)
    except SystemExit:
        return None, f"{tool}: can't read its options: {shlex.join(argv[i + 1:])}"
    if extra:
        return None, f"{tool}: options the gateway doesn't know: {' '.join(extra)}"
    job = {"tool": tool, **{k: v for k, v in vars(ns).items() if v is not None}}
    for k in ("ambe",):                                   # local files go along as their bytes
        if job.get(k):
            with open(os.path.expanduser(job[k]), "rb") as f:
                job[k + "_hex"] = f.read().hex()
    return job, ""


def cmd_run(a) -> int:
    argv = a.cmd[1:] if a.cmd and a.cmd[0] == "--" else a.cmd
    if not argv:
        print("rfgbench run: no command", file=sys.stderr)
        return 2
    if a.station:
        print(f"{NOTE} this bench has no stations (radios on its host)", file=sys.stderr)
        return EX_UNAVAILABLE
    job, why = job_of(argv)
    if job is None:
        print(f"{NOTE} {why}", file=sys.stderr)
        return EX_UNAVAILABLE
    if job["tool"] == "bench_repeater":
        check_reach(a, job.get("tx"), tx=True)
        check_reach(a, job.get("rx"), tx=False)
    elif job.get("cmd") in ("voice", "csbk", "data", "outbound"):
        check_reach(a, job.get("freq"), tx=True)
    if job.get("dev_scale", 1.0) != 1.0 and job.get("cmd") != "listen":
        try:                                              # a gateway that predates it would send at nominal
            d = request(a.where, {"op": "info"})
        except OSError:
            d = {"error": "unreachable"}                  # the run says why
        if "error" not in d and not d.get("features", {}).get("dev_scale"):
            print(f"{NOTE} this gateway doesn't apply --dev-scale (an older build, or a transmitter that keeps its own "
                  f"deviation): not sent", file=sys.stderr)
            return EX_UNAVAILABLE
    keys = job["tool"] == "bench_repeater" or job.get("cmd") != "listen"
    if keys:
        rc = tx_preflight(a)
        if rc:
            return rc
    files = {}
    fault: dict = {}

    def on(d, data):
        if "tx_fault" in d:                                 # how the transmit stream did, just before the exit
            print(json.dumps(d), file=sys.stderr, flush=True)
            fault["why"] = tx_fault_text(d["tx_fault"])
        elif "out" in d:
            sys.stdout.write(d["out"] + "\n")
            sys.stdout.flush()
        elif "err" in d:
            sys.stderr.write(d["err"] + "\n")
            sys.stderr.flush()
        elif "file" in d and data is not None:              # a file the job writes (--ambe-out): here
            name = os.path.join(a.cwd or os.getcwd(), d["file"])
            with open(name, "ab" if name in files else "wb") as f:
                f.write(data)
            files[name] = True
        elif "started" in d:
            print(f"{NOTE} started job {d['started']}", file=sys.stderr, flush=True)
        elif "exit" in d:
            if d.get("killed"):
                print(f"{NOTE} {d['killed']}", file=sys.stderr)
            rc = d["exit"]
            return tx_fault_rc(a, fault.get("why"), rc if rc >= 0 else 128 - rc)
        return None
    req = {"op": "run", "session": a.session, "job": job, "argv": argv, "modem": a.modem, "kind": a.kind,
           "label": a.label, "expect_s": a.expect, "max_s": a.max, "wait_max": a.wait_max}
    if a.tx_port is not None:                             # sent only when given: a null tx_port is a bad request
        req["tx_port"] = a.tx_port
    return stream(a.where, on_port(a, req), on, soft_end=True)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="rfgbench", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bench", default=None, help="HOST[:PORT] of the gateway (default $RDOF_BENCH_LINE)")
    ap.add_argument("--socket", default=None, help=argparse.SUPPRESS)      # the daemon client's; not used here
    ap.add_argument("--continue-on-bench-error", action="store_true",
                    help="a transmit fault (the gateway's stream fell behind: zeros on the air) warns, not stops "
                         "(anywhere before run's --)")
    sub = ap.add_subparsers(dest="cmd_name", required=True)

    def rx_port(s, raw=False):
        s.add_argument("--rx-port", type=int, default=None, choices=(1, 2),
                       help="the receive port it hears on (info's ports; default 1, the receiver's own). Port 2 shares "
                            "port 1's center" + (". With --raw: the front end's port (info's rx_ports); 2 needs --gain, "
                                                 "its capture's fixed gain" if raw else ""))

    def p(name, fn, session=True, port=False):
        s = sub.add_parser(name)
        s.set_defaults(fn=fn)
        if session:
            s.add_argument("--session", default=None)
            s.add_argument("--wait-max", type=float, default=None, help="give up after this many seconds (exit 75)")
            s.add_argument("--label", default=None)
        if port:
            rx_port(s)
        return s
    s = p("find", cmd_find, False)
    s.add_argument("--json", action="store_true")
    s.add_argument("--no-scan", action="store_true", help="DNS-SD only: no probe of the bench port on each address")
    s.add_argument("--seconds", type=float, default=1.5, help="how long to listen for DNS-SD answers")
    s = p("info", cmd_info, False)
    s.add_argument("--json", action="store_true")
    s = p("stop", cmd_stop)
    s.add_argument("job", type=int, help="the job's number (its started line)")
    s = p("status", cmd_status, False)
    s.add_argument("--json", action="store_true")
    s = p("session", cmd_session, False)
    s.add_argument("--label", default="")
    s.add_argument("--expect", type=float, default=None)
    s.add_argument("--max", type=float, default=None)
    s = p("claim", cmd_claim, port=True)
    s.add_argument("freqs", type=float, nargs="+")
    s.add_argument("--caps", default="")
    s = p("release", cmd_release, port=True)
    s.add_argument("freqs", type=float, nargs="*")
    s.add_argument("--hold", type=int, default=None)
    s.add_argument("--tune", action="store_true", help="the session's tune: the receiver back to its settings")
    s = p("tune", cmd_tune, port=True)
    s.add_argument("--center", type=_mhz_or_auto, default=None, help="MHz, or auto (the settings' plan)")
    s.add_argument("--gain", type=_mhz_or_auto, default=None, help="dB, or auto (the settings')")
    s.add_argument("--taps", type=float, nargs="*", default=None,
                   help="receiver channels in the window, MHz (none: drop the taps)")
    s.add_argument("--ports", type=int, choices=(1, 2), default=None,
                   help="the receive ports it hears on after: 2 switches the FPGA channelizer's front end to both "
                        "(info's ports_max), 1 back to port 1 alone")
    s = p("hold", cmd_hold)
    s.add_argument("--station", default="modem")
    s.add_argument("--expect", type=float, default=None)
    s.add_argument("--max", type=float, default=None)
    s = p("run", cmd_run, port=True)
    s.add_argument("--modem", action="store_true")
    s.add_argument("--sdr", action="store_true")
    s.add_argument("--expect", type=float, default=None)
    s.add_argument("--max", type=float, default=None)
    s.add_argument("--kind", default=None)
    s.add_argument("--cwd", default=None)
    s.add_argument("--station", action="append")
    s.add_argument("--tx", type=float, action="append")
    s.add_argument("--mode", default=None)
    s.add_argument("--tx-port", type=int, default=None, choices=(1, 2),
                   help="a bench_tx job's transmit port (info's tx_ports; 1 by default); a repeater keys on port 1")
    s.add_argument("cmd", nargs=argparse.REMAINDER)
    s = p("capture", cmd_capture)
    s.add_argument("--raw", action="store_true",
                   help="the ADC's own samples, cs16 (12 bits; on a Pluto with its FPGA channelizer the receiver stops listening meanwhile)")
    s.add_argument("--rate", type=float, default=0,
                   help="with --raw: the ADC's rate for it, 520834-61440000 S/s (default the receiver's); off it, nothing transmits meanwhile")
    s.add_argument("--freq", type=float, required=True)
    s.add_argument("--seconds", type=float, required=True)
    s.add_argument("--out", required=True)
    s.add_argument("--gain", type=float, default=None)
    rx_port(s, raw=True)
    s.add_argument("--pre", type=float, default=2.0)
    s.add_argument("--quiet", action="store_true")
    s.add_argument("--mode", default="rx", choices=("rx", "dmr", "nfm", "wfm"))
    s.add_argument("--offset-khz", type=float, default=-200.0)
    s.add_argument("--fmt", choices=("cs16", "cf32"), default=None,
                   help="a receiver without wideband I/Q (the FPGA channelizer's): its channel's samples as these")
    s = p("listen", cmd_listen, port=True)
    s.add_argument("--freq", type=float, required=True)
    s.add_argument("--seconds", type=float, default=10.0)
    s = p("dmr-bursts", cmd_dmr_bursts)
    s.add_argument("--freq", type=float, default=None)
    s.add_argument("--seconds", type=float, default=10.0)
    s.add_argument("--bursts", type=int, default=None)
    s.add_argument("--until-end", action="store_true")
    s.add_argument("--cc", type=int, default=None)
    s.add_argument("--soft", action="store_true")
    s.add_argument("--envelope", action="store_true",
                   help="also the carrier's keyed segments: edges, ramps, steps, clipping, tied to the bursts")
    s.add_argument("--ramp", action="store_true",
                   help="also each burst's PA ramp, measured on the gateway (implies the envelope)")
    s.add_argument("--trace", action="store_true",
                   help="with each ramp, the envelope about the burst's start (\"trace\") and end (\"tail\"), for a plot: "
                        "dB against settled, about 4 KB a burst (implies --ramp; needs info's bursts_trace)")
    s.add_argument("--raw", action="store_true",
                   help="from a raw capture of the ADC's own samples (12 bits on a Pluto), decoded and measured on the gateway, "
                        "only the results sent; the receiver is deaf for --seconds and the processing after (envelope implied)")
    s.add_argument("--rate", type=float, default=0,
                   help="with --raw: its rate, a multiple of 48000 in 528000-61440000 S/s (default 2400000); off the "
                        "receiver's rate nothing transmits meanwhile")
    s.add_argument("--gain", type=float, default=None,
                   help="with --raw: the RX gain for its capture, dB (default the receiver's)")
    rx_port(s, raw=True)
    s.add_argument("--out", default=None)
    s.add_argument("--file", default=None)
    s.add_argument("--center-mhz", type=float, default=None)
    s.add_argument("--fs", type=float, default=None)
    s = p("measure", cmd_measure, False)
    s.add_argument("--plan", required=True, help="the plan, JSON (a file, or - for stdin): bench-api.md 14.12")
    s.add_argument("--out", default=None, help="the records here (JSON lines), not stdout")
    s.add_argument("--repeat", type=int, default=None, help="the plan this many times (0: until stopped)")
    s.add_argument("--iq-dir", default=None,
                   help="each capture's samples (cs16, the ADC's counts) here as stepS_passP_subU.cs16 (keep_iq)")
    s.add_argument("--on-capture", default=None,
                   help="a shell command run as each capture starts, its line in $RDOF_CAPTURE (key a transmitter); "
                        "again when a channel step starts over ($RDOF_CAPTURE_AGAIN 1, the new t0 in the line)")
    s.add_argument("--captures", action="store_true", help="the capture lines on stdout too")
    s.add_argument("--hops", action="store_true", help="a sweep's hop lines on stdout too")
    s = p("loopcal", cmd_loopcal, False)
    s.add_argument("--freqs", type=float, nargs="+", required=True, help="MHz")
    s.add_argument("--power-dbm", type=float, required=True, help="the TX port's level (as tx --power-dbm)")
    s.add_argument("--gain", type=float, required=True, help="the RX port's gain, dB")
    s.add_argument("--seconds", type=float, default=1.0, help="each measurement (default 1)")
    s.add_argument("--tx-port", type=int, choices=(1, 2), default=2)
    s.add_argument("--rx-port", type=int, choices=(1, 2), default=2)
    s.add_argument("--label", default=None)
    s.add_argument("--out", default=None, help="the JSON lines here, not stdout")
    s = p("capture-trigger", cmd_capture_trigger, port=True)
    s.add_argument("--freq", type=float, required=True)
    s.add_argument("--out", required=True)
    s.add_argument("--bw", type=float, default=12500.0)
    s.add_argument("--pre", type=float, default=1.0)
    s.add_argument("--post", "--seconds", dest="post", type=float, default=2.0)
    s.add_argument("--timeout", type=float, default=None)
    s.add_argument("--threshold", type=float, default=10.0)
    s.add_argument("--min-ms", type=float, default=10.0)
    s.add_argument("--fmt", choices=("cf32", "cs16"), default="cf32")
    s.add_argument("--floor-s", type=float, default=1.0)
    s.add_argument("--floor-db", type=float, default=None)
    s.add_argument("--until-end", action="store_true")
    s.add_argument("--max-s", type=float, default=30.0)
    s.add_argument("--json", action="store_true")
    s = p("track", cmd_track, port=True)
    s.add_argument("--freq", type=float, required=True)
    s.add_argument("--mode", choices=("fm", "4fsk"), default="fm")
    s.add_argument("--bw", type=float, default=25000.0)
    s.add_argument("--interval-ms", type=float, default=100.0)
    s.add_argument("--line-ms", type=float, help="on-air time a line needs (fm: a fifth of the interval; 4fsk: 80, "
                   "a thinner interval pooling into the next)")
    s.add_argument("--timeout", type=float, default=None)
    s.add_argument("--threshold", type=float, default=10.0)
    s.add_argument("--min-ms", type=float, default=10.0)
    s.add_argument("--max-s", type=float, default=30.0)
    s.add_argument("--post", type=float, default=0.5, help="how long after the drop it ends (past a DMR slot's gap)")
    s.add_argument("--drift-s", type=float, default=6.0, help="the summary's drift: to this second from the start")
    s.add_argument("--floor-s", type=float, default=1.0)
    s.add_argument("--floor-db", type=float, default=None)
    s.add_argument("--out", default=None)
    s = p("mssim", cmd_mssim)
    s.add_argument("action", choices=("arm", "disarm", "status", "watch"))
    s.add_argument("--freq", type=float, default=None, help="MHz (arm)")
    s.add_argument("--cc", type=int, default=1)
    s.add_argument("--power", type=int, default=255, help="0-255 on the transmitter's range (bench_tx.py's default)")
    s.add_argument("--seconds", type=float, default=300.0, help="disarmed after this long (at most 1800)")
    s.add_argument("--profile", default=None, help='JSON, or @FILE: {"answers":[{"answer":"ack|nack|sack|none|ack2",'
                   '"slots":N,"resend":[..]}],"end":"block|terminator|learn","sync":"auto|ms|bs|ts1|ts2","to":ID,'
                   '"from":ID,"count":N}')
    s.add_argument("--since", type=int, default=0, help="log entries after this seq")
    s.add_argument("--interval", type=float, default=1.0, help="watch: seconds between reads")
    s = p("site", cmd_site, False)
    s.add_argument("action", choices=("start", "status", "air", "stop"))
    s.add_argument("line", nargs="*", help="air: the line for the air MSs, e.g. 1000001 group 1 3000")
    s.add_argument("--carrier", action="append", default=[], metavar="OUT:IN[:CHAN[:tscc]]",
                   help="start: a carrier, MHz (repeat for up to 4; the first is the TSCC unless one says tscc)")
    s.add_argument("--cc", type=int, default=None, help="start: the color code (the settings' by default)")
    s.add_argument("--seconds", type=float, default=1800.0, help="start: the site ends after this long (10-14400)")
    s.add_argument("--air-ms", type=int, default=2, help="start: simulated MSs on carrier 1 (0-64)")
    s.add_argument("--air-id", type=int, default=1000001, help="start: the first air MS's ID")
    s.add_argument("--air-tg", type=int, default=1, help="start: the talkgroup the air MSs register with")
    s.add_argument("--tier3", default=None, help='start: the tier3 app\'s other settings, JSON or @FILE '
                   '({"system": {...}, "services": {...}, "timers": {...}})')
    s.add_argument("--network", action="store_true", help="start: keep the settings' networks (the MQTT network)")
    s.add_argument("--air-ambe", default=None, metavar="FILE",
                   help="start: the air MSs' voice, raw 9-octet AMBE+2 frames (near-silence without it)")
    s.add_argument("--wait", type=float, default=0.0, help="start, stop: wait up to this long for it to run (start: "
                   "every air MS registered) or for the settings again")
    s = p("ipgw", cmd_ipgw)
    s.add_argument("action", choices=("arm", "disarm", "status"))
    s.add_argument("--freq", type=float, default=None, help="MHz, a transmit frequency of the bench (arm)")
    s.add_argument("--cc", type=int, default=1)
    s.add_argument("--id", type=int, default=0, help="the DMR id packets to radios come from (0: IPI, 16776899)")
    s.add_argument("--mode", choices=("listen", "routed"), default="listen",
                   help="listen: whole datagrams in UDP to --listen; routed: route radio_net to the bench")
    s.add_argument("--hosts", nargs="+", default=None, metavar="NET",
                   help="routed: the LAN hosts let in, a.b.c.d/n (default: the bench's own subnet)")
    s.add_argument("--listen", type=int, default=0, help="the bench's UDP port (0: any free one)")
    s.add_argument("--preambles", type=int, default=0,
                   help="data preamble CSBKs before each packet down, 0-16 (wake a radio, cover the key-up)")
    s.add_argument("--to", default=None, help="the host, IPv4[:port] (default: this client's address; the port the "
                   "first datagram came from)")
    s.add_argument("--power", type=int, default=None, help="0-255 on the transmitter's range")
    s.add_argument("--power-dbm", type=float, default=None)
    s.add_argument("--seconds", type=float, default=300.0, help="disarmed after this long (at most 1800)")
    for op, fn in (("tx", cmd_tx_sig), ("rx", cmd_rx_sig)):
        s = sub.add_parser(op, help=f"{'send' if op == 'tx' else 'receive'} a signal mode")
        modes = s.add_subparsers(dest="mode_name", required=True)
        for mode, about in (("fm", "analog FM"), ("am", "analog AM (DSB, full carrier: airband)")):
            s = modes.add_parser(mode, help=about)
            s.set_defaults(fn=fn)
            s.add_argument("--session", default=None)
            s.add_argument("--wait-max", type=float, default=None, help="give up after this many seconds (exit 75)")
            s.add_argument("--label", default=None)
            s.add_argument("--freq", type=float, required=True, help="MHz")
            if op == "rx":
                rx_port(s)
            if op == "tx":
                s.add_argument("segments", nargs="*", help="KIND:ARG... (see above)")
                s.add_argument("--program", default=None, help="the segments as a JSON list")
                s.add_argument("--pcm", default=None, help="audio to send: a WAV, or raw int16 LE mono")
                s.add_argument("--pcm-rate", type=float, default=None,
                               help="raw PCM's rate (8000), or a WAV's override")
                if mode == "fm":
                    s.add_argument("--dev", type=float, default=2500.0, help="the program's peak deviation, Hz")
                    s.add_argument("--ctcss", type=float, default=None, help="tone squelch, Hz")
                    s.add_argument("--dcs", default=None, help="digital squelch: octal code, N or I (023N, 023I)")
                    s.add_argument("--sub-dev", type=float, default=None,
                                   help="the CTCSS/DCS deviation, Hz (0.2 of --dev)")
                    s.add_argument("--sub-end", type=float, default=None,
                                   help="reverse burst / turn-off code, seconds")
                    s.add_argument("--preemph-us", type=float, default=None)
                else:
                    s.add_argument("--depth", type=float, default=None,
                                   help="the modulation at level 1, 0-1 (0.3)")
                    s.add_argument("--offset", type=float, default=None,
                                   help="the carrier from --freq, Hz (an offset-carrier test)")
                s.add_argument("--lead", type=float, default=None, help="carrier before the program, s (0.25)")
                s.add_argument("--tail", type=float, default=None, help="carrier after it, s (0.25)")
                s.add_argument("--repeat", type=int, default=None)
                s.add_argument("--seed", type=int, default=None)
                s.add_argument("--power-dbm", type=float, default=None,
                               help="dBm at the antenna, capped by the gateway's bench.tx max_dbm")
                s.add_argument("--power", type=int, default=None,
                               help="the older form: 0-255 on the transmitter's range, capped the same")
                add_noise_args(s)
            else:
                s.add_argument("--seconds", type=float, required=True)
                s.add_argument("--audio", default=None, help="write the filtered audio to this WAV")
                if mode == "fm":
                    s.add_argument("--disc", default=None, help="write the raw discriminator to this WAV")
                else:
                    s.add_argument("--env", default=None, help="write the raw envelope to this WAV")
                s.add_argument("--records", default=None,
                               help="write every line (records, gaps, done) to this file")
                s.add_argument("--quiet", action="store_true", help="don't print the records")
                s.add_argument("--bw", type=float, default=None, help="channel bandwidth, Hz (16000)")
                s.add_argument("--squelch-dbfs", type=float, default=None, help="else learned from the noise floor")
                s.add_argument("--squelch-over", type=float, default=None, help="dB over the learned floor (10)")
                s.add_argument("--block-s", type=float, default=None, help="seconds a record (0.1)")
                s.add_argument("--spectrum-hz", type=float, default=None)
                if mode == "fm":
                    s.add_argument("--deemph-us", type=float, default=None)
                    s.add_argument("--nominal-dev", type=float, default=None,
                                   help="Hz, for the records' deviation ratio")
                    s.add_argument("--audio-full-hz", type=float, default=None,
                                   help="deviation at full scale in the WAV")
                    s.add_argument("--dtmf", action="store_true", help="DTMF digits decoded on the board: records")
                    s.add_argument("--tones", action="store_true",
                                   help="timed steady tones (300-3000 Hz) measured on the board: records")
                    s.add_argument("--aprs", action="store_true",
                                   help="APRS (Bell 202 AX.25) frames decoded on the board: records")
                else:
                    s.add_argument("--audio-lo", type=float, default=None, help="the audio band's low edge, Hz (300)")
                    s.add_argument("--audio-hi", type=float, default=None,
                                   help="the audio band's high edge, Hz (3000)")
                    s.add_argument("--nominal-depth", type=float, default=None,
                                   help="0-1, for the audio's level in dB")
                    s.add_argument("--audio-full", type=float, default=None,
                                   help="the modulation at full scale in the WAV (1.0: 100%%)")
        if op == "tx":
            s = modes.add_parser("fsk4", help="4-level FSK as raw dibits (P25 C4FM, DMR, NXDN)")
            s.set_defaults(fn=cmd_tx_fsk4)
            s.add_argument("--session", default=None)
            s.add_argument("--wait-max", type=float, default=None, help="give up after this many seconds (exit 75)")
            s.add_argument("--label", default=None)
            s.add_argument("--freq", type=float, required=True, help="MHz")
            g = s.add_mutually_exclusive_group(required=True)
            g.add_argument("--dibits", default=None,
                           help="a file of dibits, 4 a byte, first in bits 7-6 (01 +3, 00 +1, 10 -1, 11 -3)")
            g.add_argument("--hex", default=None, help="the same bytes as hex, in the request")
            g.add_argument("--carrier", action="append", default=None, metavar="MHZ:FILE[:KEY=VALUE...]",
                           help="one of several carriers (repeat it): its frequency, its dibits file, and its own "
                                "fields (start_s=S, level=L, repeat=N, shape=..., dev_hz=...); the other options are "
                                "every carrier's")
            s.add_argument("--stream", action="store_true",
                           help="open-ended: --dibits FILE or - (stdin) sent as it comes, its end the keying's end; "
                                "an {\"underrun\"} record each time it runs dry")
            s.add_argument("--seconds", type=float, default=60, help="--stream: the most it keys (60)")
            s.add_argument("--ahead", type=float, default=None, help="--stream: the gateway's buffer, s (0.25)")
            s.add_argument("--idle-hex", default=None,
                           help="--stream: bytes played whole while it runs dry (default: level 0)")
            s.add_argument("--symbols", type=int, default=None, help="how many of the bytes' dibits (all)")
            s.add_argument("--baud", type=float, default=None, help="symbols a second (4800)")
            s.add_argument("--shape", choices=("c4fm", "rrc", "rc", "nrz", "gauss", "nxdn"), default=None,
                           help="pulse shape (c4fm); gauss: GMSK's, one bit a symbol by default")
            s.add_argument("--rolloff", type=float, default=None,
                           help="c4fm, rrc, rc, nxdn: the roll-off (0.2; M17 0.5)")
            s.add_argument("--bt", type=float, default=None, help="gauss: bandwidth-time (0.5)")
            s.add_argument("--bits", type=int, choices=(1, 2), default=None,
                           help="bits a symbol: 2 (dibits) or 1 (two levels, 8 a byte, 1 = +dev)")
            s.add_argument("--invert", action="store_true", help="the deviation's sign flipped")
            s.add_argument("--dev", type=float, default=None,
                           help="the outer level's deviation, Hz (1800; 1944 with rrc, 2400 with nxdn)")
            s.add_argument("--dev-scale", type=float, default=None, help="percent of --dev (100)")
            s.add_argument("--offset", type=float, default=None, help="carrier offset, Hz")
            s.add_argument("--clip", type=float, default=None,
                           help="limit the deviation to this, Hz (a W12 sends at most 4064)")
            s.add_argument("--repeat", type=int, default=None, help="plays of the symbols (1)")
            s.add_argument("--gap", type=float, default=None,
                           help="seconds unkeyed between plays (0: back to back in one keying)")
            s.add_argument("--lead", type=float, default=None, help="bare carrier before, s (0.01)")
            s.add_argument("--tail", type=float, default=None, help="bare carrier after, s (0.01)")
            s.add_argument("--power-dbm", type=float, default=None,
                           help="dBm at the antenna, capped by the gateway's bench.tx max_dbm")
            s.add_argument("--power", type=int, default=None, help="0-255 on the transmitter's range, capped the same")
            add_noise_args(s)
            s = modes.add_parser("iq", help="complex baseband (cs16) at its own rate: any modulation, several "
                                            "carriers at once")
            s.set_defaults(fn=cmd_tx_iq)
            s.add_argument("--session", default=None)
            s.add_argument("--wait-max", type=float, default=None, help="give up after this many seconds (exit 75)")
            s.add_argument("--label", default=None)
            s.add_argument("--freq", type=float, required=True, help="MHz: baseband 0 Hz")
            s.add_argument("--carriers", type=float, nargs="+", default=None,
                           help="MHz: every carrier in the samples (claimed, and the transmitter placed for all)")
            s.add_argument("--rate", type=float, required=True,
                           help="S/s: the gateway's tx_fs (info's window) divided by a whole number")
            s.add_argument("--iq", required=True, help="cs16 file (I then Q, int16 LE), or - for stdin")
            s.add_argument("--seconds", type=float, default=60, help="the most it keys (60)")
            s.add_argument("--ahead", type=float, default=None, help="the gateway's buffer, s (0.25)")
            s.add_argument("--power-dbm", type=float, default=None,
                           help="dBm at the antenna, capped by the gateway's bench.tx max_dbm")
            s.add_argument("--power", type=int, default=None, help="0-255 on the transmitter's range, capped the same")
            add_noise_args(s)
            s = modes.add_parser("noise", help="band-limited noise alone, no carrier (an SDR's: info's features.noise)")
            s.set_defaults(fn=cmd_tx_noise)
            s.add_argument("--session", default=None)
            s.add_argument("--wait-max", type=float, default=None, help="give up after this many seconds (exit 75)")
            s.add_argument("--label", default=None)
            s.add_argument("--freq", type=float, required=True, help="MHz")
            s.add_argument("--seconds", type=float, required=True, help="how long it keys (at most 3600)")
            s.add_argument("--power-dbm", type=float, required=True,
                           help="the noise's level in --noise-bw, dBm at the antenna")
            add_noise_args(s, alone=True)
        else:
            s = modes.add_parser("fsk4", help="4-level FSK as raw dibits: sync, dibits and each keying's levels")
            s.set_defaults(fn=cmd_rx_sig)
            rx_port(s)
            s.add_argument("--session", default=None)
            s.add_argument("--wait-max", type=float, default=None, help="give up after this many seconds (exit 75)")
            s.add_argument("--label", default=None)
            s.add_argument("--freq", type=float, required=True, help="MHz")
            s.add_argument("--seconds", type=float, required=True)
            s.add_argument("--sync", default=None,
                           help="the sync's dibits as hex (P25 5575f5ff77ff; NXDN cdf59 with --sync-len 10)")
            s.add_argument("--sync-len", type=int, default=None, help="its symbols (all the hex's)")
            s.add_argument("--sync-min", type=float, default=None, help="the correlation a sync needs (0.9)")
            s.add_argument("--frame", type=int, default=None,
                           help="the sync's period, symbols (NXDN 192): a later sync only whole frames after the last")
            s.add_argument("--baud", type=float, default=None, help="symbols a second (4800)")
            s.add_argument("--shape", choices=("c4fm", "rrc", "rc", "nrz", "nxdn"), default=None,
                           help="what's sent: picks the filter (c4fm: iad, rrc: rrc, nxdn: nxdn, else none)")
            s.add_argument("--filter", choices=("none", "iad", "rrc", "nxdn"), default=None, help="the receive filter")
            s.add_argument("--disc", default=None, help="write the raw discriminator to this WAV")
            s.add_argument("--filt", default=None, help="write the filtered discriminator to this WAV")
            s.add_argument("--records", default=None, help="write every line (records, gaps, done) to this file")
            s.add_argument("--quiet", action="store_true", help="don't print the records")
            s.add_argument("--bw", type=float, default=None, help="channel bandwidth, Hz (16000)")
            s.add_argument("--squelch-dbfs", type=float, default=None, help="else learned from the noise floor")
            s.add_argument("--squelch-over", type=float, default=None, help="dB over the learned floor (10)")
    for name in ("activity", "burstlog", "bridge"):
        s = p(name, cmd_unsupported, False)
        s.add_argument("rest", nargs=argparse.REMAINDER)
    argv = list(sys.argv[1:] if argv is None else argv)
    cut = argv.index("--") if "--" in argv else len(argv)       # run's job keeps its own arguments
    cont = "--continue-on-bench-error" in argv[:cut]
    argv = [x for i, x in enumerate(argv) if i >= cut or x != "--continue-on-bench-error"]
    a, extra = ap.parse_known_args(argv)
    a.continue_on_bench_error = cont
    if extra and a.cmd_name not in ("activity", "burstlog", "bridge"):
        ap.error(f"unrecognized arguments: {' '.join(extra)}")
    if a.cmd_name == "dmr-bursts" and a.freq is None and not a.file:
        ap.error("dmr-bursts needs --freq")
    try:
        a.where = None if a.cmd_name == "find" else address(a.bench)
        return a.fn(a)
    except Gone as e:
        print(f"{NOTE} {e}", file=sys.stderr)
        return EX_UNAVAILABLE


if __name__ == "__main__":
    sys.exit(main())

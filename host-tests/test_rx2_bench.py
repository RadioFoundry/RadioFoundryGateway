#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""Receive port 2 on rdofradio's bench end to end, with no RF: --sim-sdr with a recording on each port (--sim-iq,
--sim-iq2), --listen, the bench line over TCP; two clients at once, one on each port. Run by ctest; argument:
rdofradio's path."""
import cmath
import json
import math
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

RDOF = sys.argv[1]
RATE = 240000
HDR = "0414038a1abc0fa07820d901087d5d7f77fd7578985814e81d70b880d4c11f02bd"  # a voice LC header, MS sourced
F1, F2 = 438.5, 438.525  # port 1's carrier, port 2's (both in the window around 438.45)


def dmr_bursts_cu8(path, offset_hz, n):
    """n copies of one burst as an MS sends them (one every 60 ms), offset_hz from the recording's center, cu8."""
    sps = RATE / 4800.0
    dibit = {0b01: 3, 0b00: 1, 0b10: -1, 0b11: -3}
    raw = bytes.fromhex(HDR)
    sym = [dibit[(raw[i // 4] >> (6 - 2 * (i % 4))) & 3] for i in range(132)]
    lead, period, car = int(0.2 * RATE), int(0.06 * RATE), int(0.03 * RATE)
    total = lead + n * period + int(0.2 * RATE)
    out, ph = bytearray(2 * total), 0.0
    for i in range(total):
        k, at = divmod(i - lead, period)
        on = i >= lead and k < n and at < car
        f = offset_hz
        s = (at - 0.00125 * RATE) / sps if on else -1
        if 0 <= s < 132:
            f += 648.0 * sym[int(s)]
        ph += 2 * math.pi * f / RATE
        z = 60 * cmath.exp(1j * ph) if on else 0
        out[2 * i] = max(0, min(255, round(z.real + 127.5)))
        out[2 * i + 1] = max(0, min(255, round(z.imag + 127.5)))
    open(path, "wb").write(out)


class Bench:
    def __init__(self, d):
        self.err = open(os.path.join(d, "rdofradio.err"), "w+")
        self.radio = subprocess.Popen(
            [RDOF, "--sim-sdr", "--sim-iq", os.path.join(d, "p1.cu8") + ":438.55", "--sim-iq2",
             os.path.join(d, "p2.cu8") + ":438.55", "-r", str(RATE), "--listen", "--rx", str(F1), "--cc", "2",
             "--bench", "127.0.0.1:0", "--seconds", "90"], stderr=self.err, stdout=subprocess.DEVNULL)
        self.port = None
        for _ in range(100):
            self.err.seek(0)
            m = re.search(r"bench: 127\.0\.0\.1:(\d+)", self.err.read())
            if m:
                self.port = int(m.group(1))
                break
            time.sleep(0.1)
        assert self.port, "rdofradio's bench line didn't start: " + open(self.err.name).read()

    def ask(self, req, timeout=8.0):
        """The reply's lines; a capture's samples (cs8) joined in "iq" """
        s = socket.create_connection(("127.0.0.1", self.port), timeout=timeout)
        s.settimeout(timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        f = s.makefile("rb")
        out, iq = [], bytearray()
        try:
            while True:
                line = f.readline()
                if not line:
                    break
                out.append(json.loads(line))
                if "bytes" in out[-1]:
                    iq += f.read(out[-1]["bytes"])
                if "error" in out[-1] or "done" in out[-1] or "tuned" in out[-1]:
                    break
                if req["op"] in ("info", "status") and "state" not in out[-1]:
                    break
        except socket.timeout:
            pass
        s.close()
        return out, bytes(iq)

    def stop(self):
        self.radio.terminate()
        self.radio.wait(5)


checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)


def nbursts(out):
    return sum(1 for x in out if "burst" in x)


def done(out):
    return next((x["done"] for x in out if "done" in x), {})


def level_at(iq, center_mhz, f_mhz):
    """a cs8 capture's mean power around f (a 48-sample sum after the mix: about 5 kHz)"""
    w = 2 * math.pi * (f_mhz - center_mhz) * 1e6 / RATE
    n = len(iq) // 2
    p, k, acc = 0.0, 0, 0j
    for i in range(n):
        re_, im_ = iq[2 * i], iq[2 * i + 1]
        z = complex(re_ - 256 if re_ > 127 else re_, im_ - 256 if im_ > 127 else im_)
        acc += z * cmath.exp(-1j * w * i)
        if i % 48 == 47:
            p += abs(acc) ** 2
            acc, k = 0j, k + 1
    return p / max(k, 1)


d = tempfile.mkdtemp(prefix="rdof-rx2-")
dmr_bursts_cu8(os.path.join(d, "p1.cu8"), (F1 - 438.55) * 1e6, 40)
dmr_bursts_cu8(os.path.join(d, "p2.cu8"), (F2 - 438.55) * 1e6, 40)
b = Bench(d)
try:
    # both ports, software mode (once the receiver runs)
    for _ in range(50):
        info = b.ask({"op": "info"})[0][0]
        if "center" in info.get("window", {}):
            break
        time.sleep(0.1)
    ports = info.get("ports") or []
    check(info.get("port_mode") == "software" and [p["rx_port"] for p in ports] == [1, 2], "info: two ports: %s"
          % json.dumps(ports))
    check(info.get("features", {}).get("rx_port_stream"), "info: rx_port_stream")
    center = info["window"]["center"]

    # two clients at once: port 1's carrier on port 1, port 2's on port 2 (a tap of its own)
    got = {}

    def run(k, req):
        got[k] = b.ask(req, 10)[0]

    ts = [threading.Thread(target=run, args=a) for a in (("a", {"op": "bursts", "freq": F1, "seconds": 3}),
                                                         ("b", {"op": "bursts", "freq": F2, "rx_port": 2,
                                                                "seconds": 3}))]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(nbursts(got["a"]) >= 30 and done(got["a"]).get("complete"), "port 1's bursts: %d" % nbursts(got["a"]))
    check(nbursts(got["b"]) >= 30 and done(got["b"]).get("complete"), "port 2's bursts: %d" % nbursts(got["b"]))
    ready_b = next((x for x in got["b"] if "ready" in x), {})
    check(ready_b.get("rx_port") == 2, "port 2's ready line: %s" % json.dumps(ready_b))
    check(any("rx_port 2" in x.get("note", "") for x in got["b"]), "port 2's tap note")
    check(all(x.get("burst", {}).get("cc", 2) == 2 for x in got["b"]), "port 2's bursts decode")

    # each port hears its own antenna only: port 2's carrier isn't on port 1, nor port 1's on port 2
    out = b.ask({"op": "bursts", "freq": F1, "rx_port": 2, "seconds": 1.5})[0]
    check(not nbursts(out) and "done" in out[-1], "port 2 at port 1's carrier: %s" % json.dumps(out[-1])[:200])

    # wideband captures: each port's carrier where its recording put it
    cap = {}
    for p in (1, 2):
        out, iq = b.ask({"op": "capture", "freq": F2, "rx_port": p, "seconds": 0.4})
        ready = next((x for x in out if "ready" in x), {})
        check(len(iq) >= 2 * int(0.3 * RATE), "port %d capture: %d bytes, %s" % (p, len(iq), json.dumps(out[-1])[:200]))
        cap[p] = (level_at(iq, ready.get("center", center), F1), level_at(iq, ready.get("center", center), F2))
    check(cap[1][0] > 20 * cap[1][1], "port 1's capture: its carrier, not port 2's: %s" % (cap[1],))
    check(cap[2][1] > 20 * cap[2][0], "port 2's capture: its carrier, not port 1's: %s" % (cap[2],))

    # while port 2 is in use, a request that would move the shared center is refused, and port 2 keeps running
    def long_b():
        got["b2"] = b.ask({"op": "bursts", "freq": F2, "rx_port": 2, "seconds": 4}, 12)[0]

    t = threading.Thread(target=long_b)
    t.start()
    time.sleep(1.5)
    out = b.ask({"op": "bursts", "freq": 438.75, "seconds": 1})[0]
    t.join()
    check(out and out[-1].get("code") == "busy", "a center move under port 2: %s" % json.dumps(out[-1:])[:300])
    check(nbursts(got["b2"]) >= 50 and done(got["b2"]).get("complete"), "port 2 ran through it: %d"
          % nbursts(got["b2"]))

    # rfgbench's --rx-port: port 2's bursts at port 2's carrier, port 1's none there
    rfg = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "bench", "rfgbench.py")
    for port, want in ((2, True), (1, False)):
        r = subprocess.run([sys.executable, rfg, "--bench", f"127.0.0.1:{b.port}", "dmr-bursts", "--freq", str(F2),
                            "--seconds", "1.5", "--rx-port", str(port)], capture_output=True, text=True, timeout=30)
        m = re.search(r"(\d+) bursts on 438.52500 MHz", r.stderr)
        n = int(m.group(1)) if m else -1
        check((n >= 15 and r.returncode == 0) if want else n == 0, "rfgbench dmr-bursts --rx-port %d: %d bursts, "
              "exit %d: %s" % (port, n, r.returncode, r.stderr[-300:]))

    # both untuned after their requests
    time.sleep(0.5)
    info = b.ask({"op": "info"})[0][0]
    check(all(p.get("tune") is None for p in info.get("ports", [])) and info["window"]["center"] == center,
          "untuned after: %s" % json.dumps(info.get("ports")))
    check(b.radio.poll() is None, "rdofradio still runs")
finally:
    b.stop()
    if failures:
        print(open(b.err.name).read())
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""Receive port 2 on a two-input FPGA channelizer (--sim-sdr's block with --sim-chz-ports, --fpga-chz), end to end with
no RF: port 2's taps borrow the block's channels with their port bit set, so both ports run at once with no switch,
no ARM channelizer and no wideband stream. Run by ctest; argument: rdofradio's path."""
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rx2_util import F1, F2, RATE, dmr_bursts_cu8, done, level_at, nbursts  # noqa: E402

RDOF = sys.argv[1]


class Bench:
    def __init__(self, d):
        self.err = open(os.path.join(d, "rdofradio.err"), "w+")
        self.radio = subprocess.Popen(
            [RDOF, "--sim-sdr", "--fpga-chz", "--sim-chz-ports", "--sim-iq", os.path.join(d, "p1.cu8") + ":438.55", "--sim-iq2",
             os.path.join(d, "p2.cu8") + ":438.55", "-r", str(RATE), "--listen", "--rx", str(F1), "--cc", "2",
             "--bench", "127.0.0.1:0", "--seconds", "90"], stderr=self.err, stdout=subprocess.DEVNULL)
        self.port = None
        for _ in range(100):
            m = re.search(r"bench: 127\.0\.0\.1:(\d+)", self.log())
            if m:
                self.port = int(m.group(1))
                break
            time.sleep(0.1)
        assert self.port, "rdofradio's bench line didn't start: " + self.log()

    def log(self):
        self.err.seek(0)
        return self.err.read()

    def ask(self, req, timeout=8.0):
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

    def info(self):
        return self.ask({"op": "info"})[0][0]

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


d = tempfile.mkdtemp(prefix="rdof-rx2fx-")
dmr_bursts_cu8(os.path.join(d, "p1.cu8"), (F1 - 438.55) * 1e6, 40)
dmr_bursts_cu8(os.path.join(d, "p2.cu8"), (F2 - 438.55) * 1e6, 40)
b = Bench(d)
try:
    for _ in range(50):
        info = b.info()
        if "center" in info.get("window", {}):
            break
        time.sleep(0.1)
    check(info.get("port_mode") == "fpga" and [p["rx_port"] for p in info.get("ports", [])] == [1, 2],
          "info: the block, both ports: %s %s" % (info.get("port_mode"), json.dumps(info.get("ports"))))
    check(info.get("iq") == "channels", "info: the block's channels, no wideband: %s" % info.get("iq"))
    check("through the FPGA channelizer: a tap takes one of its channels" in b.log(), "the start said so")

    # two clients at once, a port each, with no tune and no switch
    got = {}
    ts = [threading.Thread(target=lambda k=k, r=r: got.update({k: b.ask(r, 12)[0]}))
          for k, r in (("a", {"op": "bursts", "freq": F1, "seconds": 3}),
                       ("b", {"op": "bursts", "freq": F2, "rx_port": 2, "seconds": 3}))]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(nbursts(got["a"]) >= 30 and done(got["a"]).get("complete"), "port 1's bursts: %d" % nbursts(got["a"]))
    check(nbursts(got["b"]) >= 30 and done(got["b"]).get("complete"), "port 2's bursts: %d" % nbursts(got["b"]))
    ready_b = next((x for x in got["b"] if "ready" in x), {})
    check(ready_b.get("rx_port") == 2, "port 2's ready line: %s" % json.dumps(ready_b))
    check(all(x.get("burst", {}).get("cc", 2) == 2 for x in got["a"] + got["b"]), "both ports' bursts decode")
    check(re.search(r"438\.5250 MHz on channel \d+", b.log()), "port 2's tap named its channel")
    info = b.info()
    check(info.get("port_mode") == "fpga", "still the block: %s" % info.get("port_mode"))
    check("two ports: both stream" not in b.log(), "no switch to the ARM's channelizer")

    # each port hears its own input only
    out = b.ask({"op": "bursts", "freq": F1, "rx_port": 2, "seconds": 1.5})[0]
    check(not nbursts(out) and "done" in out[-1], "port 2 at port 1's carrier: %s" % json.dumps(out[-1])[:200])
    out = b.ask({"op": "bursts", "freq": F2, "seconds": 1.5})[0]
    check(not nbursts(out) and "done" in out[-1], "port 1 at port 2's carrier: %s" % json.dumps(out[-1])[:200])

    # no channel there, in the window: a tap of the request's own, the center as it is, on either port; port 2's
    # I/Q from port 2's input
    def power(iq):
        v = struct.unpack("<%dh" % (len(iq) // 2), iq[:len(iq) // 2 * 2])
        return sum(x * x for x in v) / max(len(v), 1)

    center0 = b.info()["window"]["center"]
    caps = {}
    for port in (1, 2):
        req = {"op": "capture", "freq": F2, "seconds": 1, "pre_s": 0}
        if port == 2:
            req["rx_port"] = 2
        out, iq = b.ask(req, 12)
        caps[port] = (out, iq)
        note = next((x["note"] for x in out if "note" in x), "")
        ready = next((x["ready"] for x in out if "ready" in x), None)
        check("tuning the receiver" in note and "a tap, the center as it is" in note and ("rx_port 2" in note) == (port == 2),
              "capture on port %d off the channels: its own tap: %s" % (port, json.dumps(out)[:300]))
        check(ready is not None and done(out).get("samples", 0) > 40000 and len(iq) > 160000,
              "capture on port %d: %d bytes: %s" % (port, len(iq), json.dumps(out[-1:])[:300]))
    p1, p2 = power(caps[1][1]), power(caps[2][1])
    # port 1's tap borrows the channel port 2's tap just left at the same frequency: none of its outputs from before
    # the block takes the tap may come (port 2's carrier, and the block's full-scale transient as it re-points: 2e9
    # in port 1's first 20 ms before rdofradio's ch_from). What's left on port 1 is its own bursts 25 kHz away through
    # the channel's skirt, a key-on's splatter the most: about 27 dB under port 2 (400-500x; 100x leaves margin)
    first = power(caps[1][1][:960 * 4])
    check(len(caps[1][1]) == 48000 * 4, "port 1's capture whole: %d bytes" % len(caps[1][1]))
    check(p2 > 100 * max(p1, 1e-9) and p2 > 100 * max(first, 1e-9),
          "port 2's capture hears port 2's carrier, port 1's none: %.3g against %.3g (its first 20 ms %.3g)"
          % (p2, p1, first))
    check(abs(b.info()["window"]["center"] - center0) < 1e-6, "the center stayed: %s" % b.info()["window"]["center"])
    for mode in ("fm", "fsk4"):
        out = b.ask({"op": "rx", "mode": mode, "freq": F2, "rx_port": 2, "seconds": 1}, 12)[0]
        check("done" in out[-1] and not any("error" in x for x in out),
              "rx %s on port 2 off the channels: %s" % (mode, json.dumps(out)[-300:]))

    # the channels go back: port 1 again on its own after
    time.sleep(0.5)
    out = b.ask({"op": "bursts", "freq": F1, "seconds": 2}, 10)[0]
    check(nbursts(out) >= 20, "port 1 after: %d bursts" % nbursts(out))
    check("DMA" not in b.log() and "lost" not in b.log(), "no lost frames: %s" % b.log()[-400:])
    check(b.radio.poll() is None, "rdofradio still runs")
finally:
    b.stop()
    if failures:
        print(b.log())
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

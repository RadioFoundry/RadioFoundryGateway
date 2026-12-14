#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""Receive port 2 with the FPGA channelizer (--sim-sdr's block, --fpga-chz), end to end with no RF: a session's tune
with "ports": [1, 2] stops the block and streams both ports (the ARM's channelizer on port 1), two clients use a port
each, and the session's end puts the block back. Run by ctest; argument: rdofradio's path."""
import json
import os
import re
import shutil
import socket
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
            [RDOF, "--sim-sdr", "--fpga-chz", "--sim-iq", os.path.join(d, "p1.cu8") + ":438.55", "--sim-iq2",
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


def session(b, label):
    s = socket.create_connection(("127.0.0.1", b.port), timeout=8)
    s.sendall(json.dumps({"op": "session", "label": label}).encode() + b"\n")
    return s, json.loads(s.makefile("rb").readline())["session"]


def mode_after(b, want, secs=8):
    info = {}
    for _ in range(int(secs * 10)):
        info = b.info()
        if info.get("port_mode") == want:
            break
        time.sleep(0.1)
    return info


d = tempfile.mkdtemp(prefix="rdof-rx2dual-")
dmr_bursts_cu8(os.path.join(d, "p1.cu8"), (F1 - 438.55) * 1e6, 40)
dmr_bursts_cu8(os.path.join(d, "p2.cu8"), (F2 - 438.55) * 1e6, 40)
b = Bench(d)
try:
    # the block first: port 1 alone, and the switch offered
    for _ in range(50):
        info = b.info()
        if "center" in info.get("window", {}):
            break
        time.sleep(0.1)
    check(info.get("port_mode") == "fpga" and [p["rx_port"] for p in info.get("ports", [])] == [1],
          "info: the block, one port: %s %s" % (info.get("port_mode"), json.dumps(info.get("ports"))))
    check(info.get("iq") == "channels", "info: the block's channels, no wideband: %s" % info.get("iq"))
    check(info.get("ports_max") == 2, "info: a switch to two ports offered: %s" % info.get("ports_max"))
    center = info["window"]["center"]
    out = b.ask({"op": "bursts", "freq": F2, "rx_port": 2, "seconds": 1})[0]
    check(out and out[-1].get("code") == "unsupported" and "ports" in out[-1].get("error", ""),
          "port 2 before the switch: %s" % json.dumps(out[-1:])[:300])
    out = b.ask({"op": "bursts", "freq": F1, "seconds": 2}, 10)[0]
    check(nbursts(out) >= 20, "port 1 on the block: %d bursts" % nbursts(out))

    # another request on the receiver: the switch waits for it ("busy")
    sa, sid = session(b, "dual")
    got = {}
    t = threading.Thread(target=lambda: got.update(x=b.ask({"op": "bursts", "freq": F1, "seconds": 3}, 10)[0]))
    t.start()
    time.sleep(1.0)
    out = b.ask({"op": "tune", "session": sid, "ports": [1, 2]}, 10)[0]
    check(out and out[-1].get("code") == "busy", "a switch under another request: %s" % json.dumps(out[-1:])[:300])
    t.join()
    check(nbursts(got["x"]) >= 30, "that request ran through: %d bursts" % nbursts(got["x"]))
    out = b.ask({"op": "tune", "session": sid, "ports": [1, 3]})[0]
    check(out and out[-1].get("code") == "bad_request", "ports [1, 3]: %s" % json.dumps(out[-1:])[:200])

    # the switch: both ports, the ARM's channelizer on port 1
    out = b.ask({"op": "tune", "session": sid, "ports": [1, 2]}, 15)[0]
    check(out and "tuned" in out[-1], "the switch's tune: %s" % json.dumps(out[-1:])[:300])
    info = mode_after(b, "software")
    check(info.get("port_mode") == "software" and [p["rx_port"] for p in info.get("ports", [])] == [1, 2],
          "info: two ports: %s %s" % (info.get("port_mode"), json.dumps(info.get("ports"))))
    check(info.get("iq") == "wideband", "info: wideband while both stream: %s" % info.get("iq"))
    check(info["window"]["center"] == center, "the center stays: %s" % info["window"]["center"])
    check("two ports: both stream" in b.log(), "the switch said so")

    # two clients at once, a port each; the session's own requests share its tune
    ts = [threading.Thread(target=lambda k=k, r=r: got.update({k: b.ask(r, 12)[0]}))
          for k, r in (("a", {"op": "bursts", "session": sid, "freq": F1, "seconds": 3}),
                       ("b", {"op": "bursts", "freq": F2, "rx_port": 2, "seconds": 3}))]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(nbursts(got["a"]) >= 30 and done(got["a"]).get("complete"), "port 1's bursts (the ARM's channelizer): %d"
          % nbursts(got["a"]))
    check(nbursts(got["b"]) >= 30 and done(got["b"]).get("complete"), "port 2's bursts: %d" % nbursts(got["b"]))
    check(all(x.get("burst", {}).get("cc", 2) == 2 for x in got["a"] + got["b"]), "both ports' bursts decode")

    # wideband captures of each port: its own carrier
    cap = {}
    for p in (1, 2):
        out, iq = b.ask({"op": "capture", "session": sid, "freq": F2, "rx_port": p, "seconds": 0.4})
        ready = next((x for x in out if "ready" in x), {})
        check(len(iq) >= 2 * int(0.3 * RATE), "port %d capture: %d bytes, %s" % (p, len(iq), json.dumps(out[-1])[:200]))
        cap[p] = (level_at(iq, ready.get("center", center), F1), level_at(iq, ready.get("center", center), F2))
    check(cap[1][0] > 20 * cap[1][1], "port 1's capture: its carrier, not port 2's: %s" % (cap,))
    check(cap[2][1] > 20 * cap[2][0], "port 2's capture: its carrier, not port 1's: %s" % (cap,))

    # a raw capture waits for the block
    out = b.ask({"op": "capture", "session": sid, "freq": F1, "raw": True, "seconds": 0.2}, 10)[0]
    check(out and "error" in out[-1] and "both ports" in out[-1]["error"], "raw while both stream: %s"
          % json.dumps(out[-1:])[:300])

    # the session's end: the block again, port 1 as before
    sa.close()
    info = mode_after(b, "fpga")
    check(info.get("port_mode") == "fpga" and [p["rx_port"] for p in info.get("ports", [])] == [1],
          "info: the block again: %s %s" % (info.get("port_mode"), json.dumps(info.get("ports"))))
    check("two ports: the block again" in b.log(), "the switch back said so")
    out = b.ask({"op": "bursts", "freq": F1, "seconds": 2}, 10)[0]
    check(nbursts(out) >= 20, "port 1 on the block after: %d bursts" % nbursts(out))
    check(b.radio.poll() is None, "rdofradio still runs")
finally:
    b.stop()
    if failures:
        print(b.log())
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

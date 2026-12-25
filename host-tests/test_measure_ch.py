#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""The measure op's channel steps ("source": "channel", docs/spec/bench-api.md 14.12), end to end with no RF: the
simulated Pluto with a two-input block and two TX ports (--sim-sdr --fpga-chz --sim-chz-ports --fpga-duc --sim-tx2).
A channel step on port 1 agrees with a raw capture of the same carrier; one on port 2 measures an FM tone on a tuned
tap; a channel plan runs during a port-2 key; and the refusals. Those run half duplex: full duplex calibrates after
every raw capture, and the simulated receiver never hears the pulse (port 1's carrier is on its frequency), so each took
five tries, and a step could run out of its own. Full duplex has its own check: a channel step the calibration
interrupts starts over. Run by ctest; argument: rdofradio's path."""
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
RATE = 960000
CENTER = 438.55e6
F1 = 438.5e6  # port 1: a plain carrier on the receiver's channel
F2 = 438.525e6  # port 2: FM, a 1 kHz tone at 2.5 kHz deviation, 6 dB under port 1's
DEV = 2500.0


def recording(path, f, amp, dev):
    n = RATE  # a second: whole cycles of the offset and the tone, so the loop is seamless
    out = bytearray(2 * n)
    w, ph = 2 * math.pi * (f - CENTER) / RATE, 0.0
    for i in range(n):
        z = amp * cmath.exp(1j * (w * i + ph))
        ph = dev / 1000.0 * math.sin(2 * math.pi * 1000.0 * i / RATE)
        out[2 * i] = max(0, min(255, round(z.real + 127.5)))
        out[2 * i + 1] = max(0, min(255, round(z.imag + 127.5)))
    open(path, "wb").write(out)


class Bench:
    def __init__(self, d, duplex):
        self.err = open(os.path.join(d, "rdofradio.err"), "w+")
        self.radio = subprocess.Popen(
            [RDOF, "--allow-tx", "--sim-sdr", "--fpga-chz", "--sim-chz-ports", "--fpga-duc",
             "--sim-iq", os.path.join(d, "p1.cu8") + ":%.4f" % (CENTER / 1e6),
             "--sim-iq2", os.path.join(d, "p2.cu8") + ":%.4f" % (CENTER / 1e6),
             "--sim-tx", os.path.join(d, "a.cf32"), "--sim-tx2", os.path.join(d, "b.cf32"),
             "-r", str(RATE), "--rx", "438.5", "--tx", "438.5", "--duplex", duplex, "--cc", "2",
             "--bench", "127.0.0.1:0", "--bench-tx", "438.5", "--seconds", "90"],
            stderr=self.err, stdout=subprocess.DEVNULL)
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

    def ask(self, req, timeout=20.0):
        s = socket.create_connection(("127.0.0.1", self.port), timeout=timeout)
        s.settimeout(timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        f = s.makefile("rb")
        out = []
        try:
            while True:
                line = f.readline()
                if not line:
                    break
                out.append(json.loads(line))
                if "bytes" in out[-1]:
                    f.read(out[-1]["bytes"])
                if "error" in out[-1] or "done" in out[-1] or "tuned" in out[-1] or req["op"] == "info":
                    break
        except socket.timeout:
            pass
        s.close()
        return out

    def ready(self):
        for _ in range(50):
            if "center" in self.ask({"op": "info"})[0].get("window", {}):
                break
            time.sleep(0.1)

    def session(self, label):
        s = socket.create_connection(("127.0.0.1", self.port), timeout=8)
        s.sendall(json.dumps({"op": "session", "label": label}).encode() + b"\n")
        return s, json.loads(s.makefile("rb").readline())["session"]

    def stop(self):
        self.radio.terminate()
        self.radio.wait(10)


checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)


def near(x, want, tol):
    return isinstance(x, (int, float)) and abs(x - want) <= tol


def records(out):
    return [x["record"] for x in out if "record" in x]


d = tempfile.mkdtemp(prefix="rdof-measch-")
recording(os.path.join(d, "p1.cu8"), F1, 100, 0)
recording(os.path.join(d, "p2.cu8"), F2, 50, DEV)
b = Bench(d, "half")
try:
    b.ready()

    # port 1: a channel step, then a raw step of the same carrier: the same level, and the receiver given back between
    plan = {"defaults": {"threshold_dbfs": -40},
            "steps": [{"freq_hz": F1, "source": "channel", "seconds": 0.5, "analyses": ["power", "fm"]},
                      {"freq_hz": F1, "center_hz": CENTER, "rate": RATE, "seconds": 0.5, "analyses": ["power"]},
                      {"freq_hz": F1, "source": "channel", "seconds": 0.3, "analyses": ["power"]}]}
    out = b.ask({"op": "measure", "plan": plan}, 30)
    done = next((x["done"] for x in out if "done" in x), {})
    recs = records(out)
    check(done.get("failed") == 0 and len(recs) == 3, "port 1's plan: %s %s" % (done, [r.get("error") for r in recs]))
    if len(recs) == 3:
        c, r = recs[0], recs[1]
        check(c.get("source") == "channel" and c.get("fs") == 48000 and near(c.get("center_hz"), F1, 1),
              "a channel step's record: %s" % json.dumps(c)[:300])
        check(r.get("source") == "raw", "a raw step's record: %s" % r.get("source"))
        pc, pr = c.get("power", {}).get("mean_dbfs"), r.get("power", {}).get("mean_dbfs")
        check(near(pc, pr if pr is not None else 99, 1.0), "the channel's level as the raw capture's: %s %s" % (pc, pr))
        fm = c.get("fm", {})
        check(near(fm.get("cfo_hz"), 0, 30) and near(fm.get("dev_rms_hz"), 0, 60), "port 1's fm: %s" % fm)
        check(near(recs[2].get("power", {}).get("mean_dbfs"), pc if pc is not None else 99, 0.5),
              "a channel step after the raw one: %s" % recs[2].get("power"))
    # each step's capture line
    caps = {x["capture"]["step"]: x["capture"] for x in out if "capture" in x}
    check(len(caps) == 3 and caps[0]["fs"] == 48000 and caps[1]["fs"] == RATE and caps[2]["fs"] == 48000,
          "the capture lines: %s" % caps)

    # separate plans, each right after the last: channel, raw, channel, raw (a channel step waits for the stream to
    # settle after the raw capture before it, or the frames made up for the capture's silence land in its samples)
    errs = []
    for st in ({"freq_hz": F1, "source": "channel", "seconds": 0.5, "analyses": ["power"]},
               {"freq_hz": F1, "center_hz": CENTER, "rate": RATE, "seconds": 0.3, "analyses": ["power"]}) * 2:
        out = b.ask({"op": "measure", "plan": {"defaults": {"threshold_dbfs": -40}, "steps": [st]}}, 30)
        recs = records(out)
        errs.append(recs[0].get("error") if recs else "no record: %s" % json.dumps(out[-1:]))
        if recs and recs[0].get("source") == "channel":
            check(near(recs[0].get("power", {}).get("mean_dbfs"), pc if pc is not None else 99, 0.5),
                  "a channel plan after a raw plan: %s" % recs[0].get("power"))
    check(not any(errs), "channel, raw, channel, raw as separate plans: %s" % errs)

    # port 2: a tap a session tunes there, an FM tone on it
    sock, sid = b.session("measure ch")
    out = b.ask({"op": "tune", "session": sid, "taps": [F2 / 1e6], "rx_port": 2}, 10)
    check(out and "tuned" in out[-1], "port 2's tap: %s" % json.dumps(out[-1:]))
    time.sleep(0.5)
    plan = {"defaults": {"threshold_dbfs": -40},
            "steps": [{"freq_hz": F2, "rx_port": 2, "source": "channel", "seconds": 0.5,
                       "analyses": ["power", "fm"]}]}
    out = b.ask({"op": "measure", "plan": plan}, 20)
    recs = records(out)
    r = recs[0] if recs else {}
    fm = r.get("fm", {})
    check(r.get("rx_port") == 2 and r.get("source") == "channel", "port 2 record: %s" % json.dumps(r)[:300])
    # the rms of a sine's deviation (the peaks read low: the analysis smooths them)
    check(near(fm.get("dev_rms_hz"), DEV / math.sqrt(2), 60) and near(fm.get("cfo_hz"), 0, 50)
          and near(fm.get("dev_pos_hz", 0) + fm.get("dev_neg_hz", 0), 0, 100), "port 2's FM tone: %s" % fm)
    check(near(r.get("power", {}).get("mean_dbfs"), (pc if pc is not None else 99) - 6.0, 1.0),
          "port 2's level, 6 dB under port 1's: %s" % r.get("power"))

    # during a key: a port-2 FM key, and a channel plan on port 2 while it's up (the rig: TX2 keyed, RX2 measuring);
    tx = {}

    def key():
        tx["out"] = b.ask({"op": "tx", "mode": "fm", "freq": 438.5, "tx_port": 2,
                           "program": [{"kind": "tone", "hz": 1000, "s": 3}], "lead_s": 0, "tail_s": 0}, 20)

    t = threading.Thread(target=key)
    t.start()
    time.sleep(1.0)
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": F2, "rx_port": 2, "source": "channel", "seconds": 1,
                                                       "threshold_dbfs": -40, "analyses": ["power", "fm"]}]}}, 20)
    t.join()
    recs = records(out)
    check(recs and recs[0].get("power", {}).get("mean_dbfs") is not None, "the plan during the key: %s"
          % json.dumps(out[-2:])[:300])
    txd = next((x["done"] for x in tx.get("out", []) if "done" in x), {})
    check(txd and not txd.get("cut"), "the key: %s" % json.dumps(tx.get("out", [])[-1:])[:300])
    check("bench: the job transmits on port 2" in b.log(), "the key on port 2")
    sock.close()

    # refusals: a channel step's own rate, a raw analysis, no channel there
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": F1, "source": "channel", "rate": RATE,
                                                       "analyses": ["power"]}]}})
    check(out and out[-1].get("code") == "bad_request", "a channel step with a rate: %s" % json.dumps(out[-1:]))
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": F1, "source": "channel", "analyses": ["acp"]}]}})
    check(out and out[-1].get("code") == "bad_request" and "channel step" in out[-1].get("error", ""),
          "a channel step with acp: %s" % json.dumps(out[-1:]))
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": F1, "source": "wide", "analyses": ["power"]}]}})
    check(out and out[-1].get("code") == "bad_request", "an unknown source: %s" % json.dumps(out[-1:]))
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": 438.4e6, "source": "channel", "seconds": 0.2,
                                                       "analyses": ["power"]}]}}, 20)
    done = next((x["done"] for x in out if "done" in x), {})
    recs = records(out)
    check(done.get("failed") == 1 and recs and "no channel hears" in json.dumps(recs[0]),
          "no channel there: %s" % json.dumps(out[-2:])[:300])
    check(b.radio.poll() is None, "rdofradio still runs")
    b.stop()

    # full duplex, a channel step while the receiver still calibrates (five tries from the start, 1.3 s each): it starts
    # over, a capture line each time, and what it measures is the carrier, never the receiver on the TX LO. Out of
    # tries (a busy host calibrates again) it says so.
    b = Bench(d, "full")
    b.ready()
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": F1, "source": "channel", "seconds": 0.5,
                                                       "threshold_dbfs": -40, "analyses": ["power"]}]}}, 30)
    recs = records(out)
    r = recs[0] if recs else {}
    check(sum("capture" in x for x in out) >= 2, "a step the calibration interrupts starts over: %s"
          % json.dumps(out)[:400])
    check(near(r.get("power", {}).get("mean_dbfs"), pc if pc is not None else 99, 0.5)
          or "calibrat" in r.get("error", ""), "a step the calibration interrupted: %s" % json.dumps(r)[:300])
finally:
    b.stop()
    if failures:
        print(b.log()[-3000:])
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

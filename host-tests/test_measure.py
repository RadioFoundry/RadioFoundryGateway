#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""The bench's measure op end to end with no RF (docs/spec/bench-api.md 14.12): rdofradio on the simulated Pluto
(--sim-sdr --fpga-chz: its raw captures) with a recording of a keyed carrier and a spur 30 dB under it. A plan's
records (power, fm, acp, spurs, ramp, harmonics, a sweep in dBc and the LO's lower limit), its capture lines, keep_iq's
samples, repeat, and the refusals (a bad plan, a second plan). Run by ctest; argument: rdofradio's path."""
import cmath
import json
import math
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

RDOF = sys.argv[1]
RATE = 960000
CENTER = 438.55e6
CARRIER = CENTER + 100e3  # keyed 0.3 s of every 0.5 s
SPUR = CENTER + 200e3  # always there, 30.5 dB under the carrier


def recording(path):
    n = RATE
    out = bytearray(2 * n)
    on_n, per = int(0.3 * RATE), int(0.5 * RATE)
    for i in range(n):
        z = 3 * cmath.exp(2j * math.pi * (SPUR - CENTER) * i / RATE)
        if i % per < on_n:
            z += 100 * cmath.exp(2j * math.pi * (CARRIER - CENTER) * i / RATE)
        out[2 * i] = max(0, min(255, round(z.real + 127.5)))
        out[2 * i + 1] = max(0, min(255, round(z.imag + 127.5)))
    open(path, "wb").write(out)


class Bench:
    def __init__(self, d):
        self.err = open(os.path.join(d, "rdofradio.err"), "w+")
        self.radio = subprocess.Popen(
            [RDOF, "--sim-sdr", "--fpga-chz", "--sim-iq", os.path.join(d, "t.cu8") + ":%.4f" % (CENTER / 1e6), "-r",
             str(RATE), "--listen", "--rx", "438.5", "--cc", "2", "--bench", "127.0.0.1:0", "--seconds", "90"],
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
        """the reply's lines, and the iq frames' samples (int16 I, Q) in one list"""
        s = socket.create_connection(("127.0.0.1", self.port), timeout=timeout)
        s.settimeout(timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        f = s.makefile("rb")
        out, iq = [], []
        try:
            while True:
                line = f.readline()
                if not line:
                    break
                out.append(json.loads(line))
                if "bytes" in out[-1]:
                    b = f.read(out[-1]["bytes"])
                    iq.append((out[-1], struct.unpack("<%dh" % (len(b) // 2), b)))
                if "error" in out[-1] or "done" in out[-1] or req["op"] == "info":
                    break
        except socket.timeout:
            pass
        s.close()
        return out, iq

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


def near(x, want, tol):
    return isinstance(x, (int, float)) and abs(x - want) <= tol


def records(out):
    return [x["record"] for x in out if "record" in x]


d = tempfile.mkdtemp(prefix="rdof-measure-")
recording(os.path.join(d, "t.cu8"))
b = Bench(d)
try:
    info = b.ask({"op": "info"})[0][0]
    an = info.get("features", {}).get("measure")
    check(isinstance(an, list) and {"power", "fm", "acp", "spurs", "harmonics", "sweep", "ramp", "cal"} <= set(an),
          "info: the analyses: %s" % an)

    # one step at the carrier, every analysis but the sweep's; a sweep with the carrier as its fundamental; a sweep
    # asked from below the LO's range
    plan = {"defaults": {"rate": RATE, "seconds": 1},
            "steps": [{"freq_hz": CARRIER, "center_hz": CENTER,
                       "analyses": ["power", "fm", "acp", "spurs", "ramp", {"type": "harmonics", "n": [2]}]},
                      {"freq_hz": CARRIER, "analyses": [{"type": "sweep", "start_hz": 436.5e6, "stop_hz": 440e6,
                                                         "samples": 65536, "inband_hz": 20000, "threshold_dbc": -50}]},
                      {"analyses": [{"type": "sweep", "start_hz": 50e6, "stop_hz": 72e6, "samples": 8192}]}]}
    out = b.ask({"op": "measure", "plan": plan}, 40)[0]
    check(out and "ready" in out[0] and out[0].get("measure") is True, "ready first: %s" % json.dumps(out[:1]))
    done = next((x["done"] for x in out if "done" in x), {})
    caps = [x["capture"] for x in out if "capture" in x]
    check(done.get("captures") == len(caps) and done.get("failed") == 0 and done.get("stopped") is False,
          "done: %s, %d capture lines" % (done, len(caps)))
    recs = records(out)
    check([r.get("step") for r in recs] == [0, 1, 2], "a record a step: %s" % [r.get("step") for r in recs])
    r0 = recs[0] if recs else {}
    check(caps and caps[0]["step"] == 0 and near(caps[0]["center_hz"], CENTER, 1) and caps[0]["fs"] == RATE,
          "step 0's capture line: %s" % json.dumps(caps[:1]))
    check(caps and near(r0.get("t0", 0), caps[0]["t0"] + caps[0]["settle_s"], 0.002),
          "the record's t0 is its capture line's, less the settling: %s %s" % (r0.get("t0"), caps[:1]))
    p = r0.get("power", {})
    segs = p.get("segments", [])
    check(r0.get("keyed") is True and len(segs) >= 2 and near(p.get("mean_dbfs"), -2.1, 1.0),
          "power: keyed parts at about -2 dBFS: %s" % json.dumps(p)[:400])
    check(all(near(s["t1"] - s["t0"], 0.3, 0.02) for s in segs[1:-1] or segs[:1]) or len(segs) < 3,
          "power: a whole keyed part lasts 0.3 s: %s" % json.dumps(segs))
    check(r0.get("power", {}).get("dbm") is None and r0.get("cal_db") is None, "no cal: no dBm")
    fm = r0.get("fm", {})
    check(near(fm.get("cfo_hz"), 0, 20) and near(fm.get("dev_rms_hz"), 0, 50), "fm: no offset, no deviation: %s" % fm)
    sp = r0.get("spurs", {}).get("peaks", [])
    top = sp[0] if sp else {}
    check(near(top.get("hz"), SPUR, 500) and near(top.get("dbc"), -30.5, 1.5), "spurs: the spur first: %s" % top)
    acp = r0.get("acp", {}).get("channels", [])
    check(len(acp) == 4 and all(c.get("dbc") is not None and c["dbc"] < -60 for c in acp), "acp: %s" % acp)
    ramp = r0.get("ramp", {})
    check(len(ramp.get("bursts", [])) == len(segs) and ramp.get("rise_ms") is not None, "ramp: %s"
          % json.dumps(ramp)[:300])
    h = r0.get("harmonics", {}).get("n", [])
    check(len(h) == 1 and h[0].get("n") == 2 and h[0].get("below_floor") is True,
          "harmonics: the 2nd below the floor (the sim has nothing there): %s" % h)
    check(any(c["sub"] == 1 and near(c["center_hz"], 2 * CARRIER + 0.1 * RATE, 1) for c in caps),
          "the 2nd harmonic's capture at twice the carrier: %s" % [c["center_hz"] for c in caps if c["step"] == 0])

    sw = recs[1].get("sweep", {}) if len(recs) > 1 else {}
    hops = [x["hop"] for x in out if "hop" in x and x["hop"]["step"] == 1]
    check(sw.get("hops") == len(hops) and sw.get("lo_min_hz") == 70e6 and sw.get("dc_guard_hz") == 100e3,
          "sweep: its hops, the LO's lower limit, the DC guard: %s" % json.dumps(sw)[:400])
    check(any(abs(CARRIER - h["center_hz"] - 0.2 * RATE) < 1 for h in hops),
          "sweep: the carrier 0.2 of the rate above a hop's center: %s" % [h["center_hz"] for h in hops])
    check(near(sw.get("fundamental"), -22.1, 1.5) and sw.get("in_band_dbc") == 0, "sweep: the fundamental: %s"
          % json.dumps(sw)[:400])
    swp = sw.get("peaks", [])
    check(swp and near(swp[0]["hz"], SPUR, 2000) and near(swp[0]["dbc"], -30.5, 1.5),
          "sweep: the spur in dBc: %s" % swp)
    check(near(sw.get("out_excess_dbc"), -30.5, 2.0) and sw.get("out_band_dbc") is not None,
          "sweep: what's outside the fundamental, in dBc: %s" % json.dumps(sw)[:400])
    lo = recs[2].get("sweep", {}) if len(recs) > 2 else {}
    check(lo.get("asked_start_hz") == 50e6 and near(lo.get("start_hz"), 70e6 - 0.4 * RATE, 1)
          and all(c["center_hz"] >= 70e6 for c in caps if c["step"] == 2),
          "a sweep from below the LO's range: from what its lowest hop sees: %s" % json.dumps(lo)[:300])

    # keep_iq and repeat: each capture's samples after its lines, a record a pass
    plan = {"keep_iq": True, "repeat": 2,
            "steps": [{"freq_hz": CARRIER, "center_hz": CENTER, "rate": RATE, "seconds": 0.1, "analyses": ["power"]}]}
    out, iq = b.ask({"op": "measure", "plan": plan}, 20)
    recs = records(out)
    check([r.get("pass") for r in recs] == [0, 1], "repeat 2: %s" % [r.get("pass") for r in recs])
    n = sum(len(s) // 2 for _, s in iq)
    want = 2 * (int(0.1 * RATE) + int(0.03 * RATE))
    check(n == want, "keep_iq: %d samples, %d wanted" % (n, want))
    check(iq and all(h["iq"]["n"] * 4 == h["bytes"] for h, _ in iq), "keep_iq: each frame's n and bytes agree")
    if iq:
        s = iq[0][1]
        peak = max(abs(v) for v in s[:4000])
        check(1000 < peak <= 2048, "keep_iq: the ADC's counts (12 bits): %d" % peak)

    # refusals: a plan this can't read, a rate under the chip's, a second plan while one runs
    out = b.ask({"op": "measure", "plan": {"steps": []}})[0]
    check(out and out[-1].get("code") == "bad_request", "no steps: %s" % json.dumps(out[-1:]))
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": CARRIER, "rate": 240000, "analyses": ["power"]}]}})[0]
    check(out and out[-1].get("code") == "bad_request" and "rate" in out[-1].get("error", ""),
          "a rate under the chip's: %s" % json.dumps(out[-1:]))
    got = {}
    long_plan = {"steps": [{"freq_hz": CARRIER, "center_hz": CENTER, "rate": RATE, "seconds": 2,
                            "analyses": ["power"]}]}
    t = threading.Thread(target=lambda: got.update(a=b.ask({"op": "measure", "plan": long_plan}, 20)[0]))
    t.start()
    time.sleep(0.8)
    out = b.ask({"op": "measure", "plan": long_plan})[0]
    check(out and out[-1].get("code") == "busy", "a second plan: %s" % json.dumps(out[-1:]))
    t.join()
    check(len(records(got.get("a", []))) == 1, "the first plan ran through")

    # the receiver back after the plans: the stream as before
    out = b.ask({"op": "measure", "plan": {"steps": [{"freq_hz": CARRIER, "center_hz": CENTER, "rate": RATE,
                                                      "seconds": 0.1, "analyses": ["power"]}]}})[0]
    check(len(records(out)) == 1, "a plan after the refusals")

    # the client: rfgbench.py measure --plan, records on stdout, the samples in --iq-dir, capture lines to stderr
    pf = os.path.join(d, "plan.json")
    json.dump({"plan": {"steps": [{"freq_hz": CARRIER, "center_hz": CENTER, "rate": RATE, "seconds": 0.1,
                                   "analyses": ["power", "spurs"]}]}}, open(pf, "w"))
    cli = subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "bench",
                                                       "rfgbench.py"), "--bench", "127.0.0.1:%d" % b.port, "measure",
                          "--plan", pf, "--iq-dir", os.path.join(d, "iq"), "--repeat", "2"],
                         capture_output=True, text=True, timeout=30)
    lines = [json.loads(x) for x in cli.stdout.splitlines() if x.strip()]
    check(cli.returncode == 0 and [x["record"]["pass"] for x in lines if "record" in x] == [0, 1]
          and "done" in lines[-1], "rfgbench.py measure: %d %s %s" % (cli.returncode, cli.stdout[-300:], cli.stderr[-300:]))
    check(cli.stderr.count("capture step 0") == 2, "rfgbench.py measure: the capture lines: %s" % cli.stderr[-300:])
    files = sorted(os.listdir(os.path.join(d, "iq"))) if os.path.isdir(os.path.join(d, "iq")) else []
    check(files == ["step0_pass0_sub0.cs16", "step0_pass1_sub0.cs16"] and all(
        os.path.getsize(os.path.join(d, "iq", f)) == 4 * (int(0.1 * RATE) + int(0.03 * RATE)) for f in files),
          "rfgbench.py measure --iq-dir: %s" % files)
    # {"op":"end"} (bench-api.md 14.3): a plan ends after the capture under way, with its records and done; a raw
    # capture being taken ends at its next block with the samples so far and its done
    def ask_end(req, after, timeout=20.0):
        s = socket.create_connection(("127.0.0.1", b.port), timeout=timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        f = s.makefile("rb")
        out, n, t_end = [], 0, None
        while True:
            line = f.readline()
            if not line:
                break
            out.append(json.loads(line))
            if "bytes" in out[-1]:
                n += len(f.read(out[-1]["bytes"])) // 4
            if t_end is None and after(out[-1]):
                time.sleep(0.5)
                s.sendall(b'{"op":"end"}\n')
                t_end = time.monotonic()
            if "error" in out[-1] or "done" in out[-1]:
                break
        s.close()
        return out, n, (time.monotonic() - t_end) if t_end else None

    five = {"steps": [{"freq_hz": CARRIER, "center_hz": CENTER, "rate": RATE, "seconds": 1, "analyses": ["power"]}] * 5}
    out, _, took = ask_end({"op": "measure", "plan": five}, lambda x: "capture" in x)
    done = next((x["done"] for x in out if "done" in x), {})
    check(done.get("stopped") is True and 1 <= len(records(out)) < 5 and done.get("captures") == len(records(out))
          and took is not None and took < 3, "measure ended: %s records, %s, %.1f s" % (
              len(records(out)), json.dumps(done), took or -1))
    out, n, took = ask_end({"op": "capture", "freq": CARRIER / 1e6, "seconds": 20, "raw": True}, lambda x: "ready" in x)
    done = next((x["done"] for x in out if "done" in x), {})
    check(0 < n < 20 * RATE and done.get("samples") == n and near(done.get("seconds"), n / RATE, 1e-3)
          and took is not None and took < 3, "raw capture ended: %d samples, %s, %.1f s" % (n, json.dumps(done)[:200],
                                                                                            took or -1))
    check("raw capture: ended by the client" in b.log(), "the log says the capture ended early")
    # the client: rfgbench.py capture --raw, SIGINT once: exit 0, the samples so far and their FILE.json
    cf = os.path.join(d, "cut.cs16")
    cp = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools",
                                                        "bench", "rfgbench.py"), "--bench", "127.0.0.1:%d" % b.port,
                           "capture", "--freq", "%.4f" % (CARRIER / 1e6), "--seconds", "20", "--raw", "--out", cf],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(2.5)
    cp.send_signal(2)
    so, se = cp.communicate(timeout=20)
    meta = json.load(open(cf + ".json")) if os.path.exists(cf + ".json") else {}
    check(cp.returncode == 0 and 0 < meta.get("samples", 0) < 20 * RATE
          and os.path.getsize(cf) == 4 * meta["samples"], "rfgbench.py capture --raw ended by SIGINT: %s %s %s" % (
              cp.returncode, json.dumps(meta)[:200], se[-300:]))
    check("measure: " in b.log(), "the log says so")
    check(b.radio.poll() is None, "rdofradio still runs")
finally:
    b.stop()
    if failures:
        print(b.log()[-3000:])
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

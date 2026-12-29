#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""Transmit port 2 (--sim-sdr with --fpga-duc and --sim-tx2: the DUC's TX2 lane), end to end with no RF: a bench job's
tx_port picks the port, the other port sends zeros meanwhile, and a one-port transmitter refuses port 2. Run by
ctest; argument: rdofradio's path."""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from array import array

RDOF = sys.argv[1]
RATE = 288000
F = 438.5


class Bench:
    def __init__(self, d, two):
        self.d = d
        self.err = open(os.path.join(d, "rdofradio.err"), "w+")
        argv = [RDOF, "--allow-tx", "--sim-sdr", "--fpga-chz", "--fpga-duc", "--sim-tx", os.path.join(d, "a.cf32")]
        if two:
            argv += ["--sim-tx2", os.path.join(d, "b.cf32")]
        argv += ["-r", str(RATE), "--rx", str(F), "--tx", str(F), "--cc", "2", "--bench", "127.0.0.1:0",
                 "--bench-tx", str(F), "--seconds", "60"]
        self.radio = subprocess.Popen(argv, stderr=self.err, stdout=subprocess.DEVNULL)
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

    def ask(self, req, timeout=15.0):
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
                if "error" in out[-1] or "done" in out[-1]:
                    break
                if req["op"] == "info":
                    break
        except socket.timeout:
            pass
        s.close()
        return out

    def tone(self, port, seconds=1.0):
        req = {"op": "tx", "mode": "fm", "freq": F, "program": [{"kind": "tone", "hz": 1000, "s": seconds}],
               "lead_s": 0, "tail_s": 0}
        if port:
            req["tx_port"] = port
        return self.ask(req)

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


def keyed(path):
    """the spans (s) where the file carries a signal, 10 ms blocks, gaps under 150 ms bridged, and its samples"""
    x = array("f")
    with open(path, "rb") as f:
        x.frombytes(f.read())
    n = RATE // 100 * 2  # floats in 10 ms: I, Q
    spans, start, nblk = [], None, len(x) // n
    for i in range(nblk + 1):
        on = i < nblk and max(max(x[i * n:(i + 1) * n]), -min(x[i * n:(i + 1) * n])) > 0.05
        if on and start is None:
            start = i
        elif not on and start is not None:
            spans.append((start / 100, i / 100))
            start = None
    # one key: a loaded host's sim runs dry for tens of ms (zeros in the file), and a call as a radio keys has a carrier
    # per 30 ms burst, 60 ms apart; the keys are 0.3 s or more apart
    merged = []
    for s, e in spans:
        if merged and s - merged[-1][1] < 0.15:
            merged[-1] = (merged[-1][0], e)
        else:
            merged.append((s, e))
    # the duplex calibration's 20 ms pulses (the sim never hears them, so they repeat while no job has the
    # transmitter) aren't keys
    merged = [(s, e) for s, e in merged if e - s > 0.05]
    return merged, len(x) // 2


d = tempfile.mkdtemp(prefix="rdof-tx2-")
try:
    b = Bench(d, True)
    try:
        info = b.ask({"op": "info"})[0]
        check(info.get("tx_ports") == 2, "info: two transmit ports: %s" % info.get("tx_ports"))
        check(info.get("features", {}).get("tx_port") is True, "info: features.tx_port")
        check("transmit: two ports" in b.log(), "the start said so")
        out = b.tone(1)
        check("done" in out[-1], "port 1's key: %s" % json.dumps(out[-1])[:200])
        time.sleep(0.3)
        out = b.tone(2)
        check("done" in out[-1], "port 2's key: %s" % json.dumps(out[-1])[:200])
        check("bench: the job transmits on port 2" in b.log(), "port 2's key said so")
        out = b.tone(3)
        check("error" in out[-1] and "tx_port is 1 or 2" in out[-1]["error"], "tx_port 3: %s" % json.dumps(out[-1]))
        time.sleep(0.3)
        out = b.tone(0)
        check("done" in out[-1], "no tx_port: port 1: %s" % json.dumps(out[-1])[:200])
        time.sleep(0.3)
        # a run's bench_tx job takes tx_port too (rfgbench.py run --tx-port)
        out = b.ask({"op": "run", "job": {"tool": "bench_tx", "cmd": "csbk", "freq": F, "cc": 1, "src": 1, "dst": 2,
                                          "listen_after": 0}, "tx_port": 2, "wait_max": 10}, 20)
        check(any(x.get("exit") == 0 for x in out), "a csbk job on port 2: %s" % json.dumps(out[-3:])[:300])
    finally:
        b.stop()
        log = b.log()
    sa, na = keyed(os.path.join(d, "a.cf32"))
    sb, nb = keyed(os.path.join(d, "b.cf32"))
    check(na == nb and na > RATE, "both files the same length: %d %d" % (na, nb))
    check(len(sa) == 2 and len(sb) == 2, "port 1 keyed twice, port 2 twice (a tone, a csbk job): %s %s" % (sa, sb))
    if len(sa) == 2 and len(sb) == 2:
        check(sa[0][1] <= sb[0][0] and sb[0][1] <= sa[1][0] and sa[1][1] <= sb[1][0],
              "the keys in order, apart: %s %s" % (sa, sb))
        check(all(0.8 <= e - s <= 1.3 for s, e in sa + sb[:1]), "each tone about a second: %s %s" % (sa, sb))
    if failures:
        print(log)

    # one transmit port: port 2 refused, port 1 as before
    b = Bench(d, False)
    try:
        info = b.ask({"op": "info"})[0]
        check(info.get("tx_ports") == 1, "one port: info's tx_ports: %s" % info.get("tx_ports"))
        out = b.tone(2)
        check("error" in out[-1] and "one port" in out[-1]["error"], "one port: tx_port 2: %s" % json.dumps(out[-1]))
        out = b.tone(1)
        check("done" in out[-1], "one port: port 1's key: %s" % json.dumps(out[-1])[:200])
    finally:
        b.stop()
        if failures:
            print(b.log())
finally:
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

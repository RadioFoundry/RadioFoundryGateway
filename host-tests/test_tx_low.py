#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""A bench job's power_dbm under the SDR's least gain (--sim-sdr, a PlutoSDR's 0..89 dB, +7 dBm at the most): the
samples scale down for the rest, up to 30 dB more, and the started record's note says so; past that it says the
least it sends. Run by ctest; argument: rdofradio's path."""
import json
import math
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

checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)


def ask(port, req, timeout=15.0):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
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
    except socket.timeout:
        pass
    s.close()
    return out


def keys(path):
    """each key's peak magnitude: 10 ms blocks with any signal, gaps under 150 ms bridged"""
    x = array("f")
    with open(path, "rb") as f:
        x.frombytes(f.read())
    n = RATE // 100 * 2
    blocks = []
    for i in range(len(x) // n):
        b = x[i * n:(i + 1) * n]
        blocks.append(max(math.hypot(b[k], b[k + 1]) for k in range(0, n, 2)))
    out, cur, gap = [], None, 0
    for m in blocks:
        if m > 1e-5:
            if cur is None:
                cur = []
                out.append(cur)
            cur.append(m)
            gap = 0
        elif cur is not None:
            gap += 1
            if gap > 15:
                cur = None
    return [max(k) for k in out]


d = tempfile.mkdtemp(prefix="rdof-txlow-")
err = open(os.path.join(d, "rdofradio.err"), "w+")
try:
    radio = subprocess.Popen([RDOF, "--allow-tx", "--sim-sdr", "--fpga-chz", "--fpga-duc", "--sim-tx",
                              os.path.join(d, "a.cf32"), "-r", str(RATE), "--rx", str(F), "--tx", str(F), "--cc", "2",
                              "--bench", "127.0.0.1:0", "--bench-tx", str(F), "--tx-power", "7", "--duplex", "half", "--seconds", "60"],
                             stderr=err, stdout=subprocess.DEVNULL)
    try:
        port = None
        for _ in range(100):
            err.seek(0)
            m = re.search(r"bench: 127\.0\.0\.1:(\d+)", err.read())
            if m:
                port = int(m.group(1))
                break
            time.sleep(0.1)
        check(port, "the bench line started")
        notes = []
        # -40: the gain alone; -92: 10 dB past the least gain; -140: past the samples' 30 dB, the least it sends
        for dbm in (-40, -92, -140):
            out = ask(port, {"op": "tx", "mode": "fm", "freq": F, "power_dbm": dbm, "lead_s": 0, "tail_s": 0,
                             "program": [{"kind": "tone", "hz": 1000, "s": 0.6}]})
            check(out and "done" in out[-1], "power_dbm %d: %s" % (dbm, json.dumps(out[-1:])[:200]))
            notes.append(next((x.get("note") for x in out if "started" in x), None))
            time.sleep(0.5)
    finally:
        radio.terminate()
        radio.wait(10)
    check(notes[0] is None, "-40 dBm: no note: %s" % notes[0])
    check(notes[1] and "samples 10.0 dB down" in notes[1], "-92 dBm: the note: %s" % notes[1])
    check(notes[2] and "-112.0 dBm (the least" in notes[2], "-140 dBm: the note: %s" % notes[2])
    peaks = keys(os.path.join(d, "a.cf32"))
    check(len(peaks) == 3, "three keys: %s" % peaks)
    if len(peaks) == 3:
        r1, r2 = 20 * math.log10(peaks[1] / peaks[0]), 20 * math.log10(peaks[2] / peaks[0])
        check(abs(r1 + 10) < 0.2, "-92 dBm's samples 10 dB under -40's: %.2f dB" % r1)
        check(abs(r2 + 30) < 0.2, "-140 dBm's samples 30 dB under -40's: %.2f dB" % r2)
        print("samples: %.2f and %.2f dB under the gain-only key" % (r1, r2))
    if failures:
        err.seek(0)
        print(err.read()[-3000:])
finally:
    err.close()
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

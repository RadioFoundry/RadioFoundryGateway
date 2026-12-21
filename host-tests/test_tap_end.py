#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""A tap ending while a call is still on its frequency (--sim-sdr --fpga-chz, end to end with no RF): the borrowed
channel goes back to the site's frequency, and none of the call heard before the block took that change may reach the
site's call tracker as one of the site's. Only the tap's frequency has a carrier, so any call the site's channel
reports is the job's. Run by ctest; argument: rdofradio's path."""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rx2_util import F1, F2, RATE, dmr_bursts_cu8, nbursts  # noqa: E402

RDOF = sys.argv[1]
d = tempfile.mkdtemp(prefix="rdof-tapend-")
dmr_bursts_cu8(os.path.join(d, "p1.cu8"), (F2 - 438.55) * 1e6, 200)  # 12 s at F2 only: the site's F1 is quiet
err = open(os.path.join(d, "rdofradio.err"), "w+")
out = open(os.path.join(d, "rdofradio.out"), "w+")
radio = subprocess.Popen([RDOF, "--sim-sdr", "--fpga-chz", "--sim-iq", os.path.join(d, "p1.cu8") + ":438.55", "-r",
                          str(RATE), "--listen", "--rx", str(F1), "--cc", "2", "--bench", "127.0.0.1:0", "--seconds",
                          "40"], stderr=err, stdout=out)
checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)


def text(f):
    f.seek(0)
    return f.read()


try:
    port = None
    for _ in range(100):
        m = re.search(r"bench: 127\.0\.0\.1:(\d+)", text(err))
        if m:
            port = int(m.group(1))
            break
        time.sleep(0.1)
    assert port, "rdofradio's bench line didn't start: " + text(err)
    for _ in range(50):  # the receiver running (its window), or a request finds no channels yet
        s = socket.create_connection(("127.0.0.1", port), timeout=5)
        s.sendall(b'{"op":"info"}\n')
        info = json.loads(s.makefile("rb").readline())
        s.close()
        if "center" in info.get("window", {}):
            break
        time.sleep(0.1)
    # three taps in a row, each ending mid-call (a call heard across the end leaked 2 runs in 3 before the fix)
    for k in range(3):
        s = socket.create_connection(("127.0.0.1", port), timeout=10)
        s.settimeout(10)
        s.sendall((json.dumps({"op": "bursts", "freq": F2, "seconds": 1.2}) + "\n").encode())
        f, got = s.makefile("rb"), []
        while True:
            line = f.readline()
            if not line:
                break
            got.append(json.loads(line))
            if "done" in got[-1] or "error" in got[-1]:
                break
        s.close()
        check(nbursts(got) >= 10 and "done" in got[-1], "tap %d: its bursts: %s" % (k, json.dumps(got[-1:])[:300]))
        time.sleep(0.4)
    time.sleep(3.5)  # a leaked call's start, and its end after the tracker's hang
    leaked = [l for l in text(out).splitlines() if " json " in l]
    check(not leaked, "the site's channel heard the taps' call: %s" % leaked[:4])
    check(radio.poll() is None, "rdofradio still runs")
finally:
    radio.terminate()
    radio.wait(5)
    if failures:
        print(text(err)[-2000:])
    shutil.rmtree(d, ignore_errors=True)

print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)

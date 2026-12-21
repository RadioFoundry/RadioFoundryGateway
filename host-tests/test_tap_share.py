#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""Two requests with no session at two frequencies in the window, neither a channel (--sim-sdr's FPGA channelizer,
end to end with no RF): the first tunes a tap for itself, the second adds its tap to that tune, and the first hears
on through the change. Run by ctest; argument: rdofradio's path."""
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
from rx2_util import RATE, dmr_bursts_cu8, done, nbursts  # noqa: E402

RDOF = sys.argv[1]
CENTER, G1, G2 = 438.425, 438.36, 438.39  # the window's center (--rx 438.475 puts it there); two carriers, no channel

checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)


def ask(port, req, timeout):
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
            if "error" in out[-1] or "done" in out[-1] or (req["op"] == "info" and "window" in out[-1]):
                break
    except socket.timeout:
        pass
    s.close()
    return out


d = tempfile.mkdtemp(prefix="rdof-tapshare-")
a, b = os.path.join(d, "a.cu8"), os.path.join(d, "b.cu8")
dmr_bursts_cu8(a, (G1 - CENTER) * 1e6, 40)
dmr_bursts_cu8(b, (G2 - CENTER) * 1e6, 40)
ra, rb = open(a, "rb").read(), open(b, "rb").read()
n = min(len(ra), len(rb))
open(os.path.join(d, "both.cu8"), "wb").write(bytes(max(0, min(255, ra[i] + rb[i] - 127))
                                                     for i in range(n)))
err = open(os.path.join(d, "rdofradio.err"), "w+")
radio = subprocess.Popen(
    [RDOF, "--sim-sdr", "--fpga-chz", "--sim-iq", os.path.join(d, "both.cu8") + ":%g" % CENTER, "-r", str(RATE),
     "--listen", "--rx", "438.475", "--tx", "438.5", "--cc", "2", "--bench", "127.0.0.1:0", "--seconds", "60"],
    stderr=err, stdout=subprocess.DEVNULL)


def log():
    err.seek(0)
    return err.read()


try:
    port = None
    for _ in range(100):
        m = re.search(r"bench: 127\.0\.0\.1:(\d+)", log())
        if m:
            port = int(m.group(1))
            break
        time.sleep(0.1)
    assert port, "rdofradio's bench line didn't start: " + log()
    for _ in range(50):
        if "center" in (ask(port, {"op": "info"}, 5) or [{}])[0].get("window", {}):
            break
        time.sleep(0.1)

    got = {}
    first = threading.Thread(target=lambda: got.update(
        {"a": ask(port, {"op": "bursts", "freq": G1, "seconds": 5}, 15)}))
    first.start()
    time.sleep(1.5)
    got["b"] = ask(port, {"op": "bursts", "freq": G2, "seconds": 2}, 12)
    first.join()

    note_a = next((x["note"] for x in got["a"] if "note" in x), "")
    note_b = next((x["note"] for x in got["b"] if "note" in x), "")
    check("a tap, the center as it is" in note_a, "the first tunes a tap for itself: %r" % note_a)
    check("a tap more on another request's tune" in note_b, "the second adds a tap: %r %s" %
          (note_b, json.dumps(got["b"][-1])[:200]))
    check(nbursts(got["b"]) >= 15 and done(got["b"]).get("complete"),
          "the second's bursts: %d %s" % (nbursts(got["b"]), json.dumps(got["b"][-1])[:200]))
    check(nbursts(got["a"]) >= 50 and done(got["a"]).get("complete"),
          "the first hears on through the change: %d %s" % (nbursts(got["a"]), json.dumps(got["a"][-1])[:200]))
    check(all(x.get("burst", {}).get("cc", 2) == 2 for x in got["a"] + got["b"]), "both decode")
    check("the receiver's taps changed, the others as they are: 2 taps" in log(), "the taps merged")

    # both ended: the settings again, and a third request tunes for itself as at first
    time.sleep(1.0)
    out = ask(port, {"op": "bursts", "freq": G2, "seconds": 1}, 10)
    note = next((x["note"] for x in out if "note" in x), "")
    check("a tap, the center as it is" in note and nbursts(out) >= 5, "after: %r %d" % (note, nbursts(out)))
finally:
    radio.terminate()
    radio.wait(5)

if failures:
    print(log()[-3000:])
    print("%d of %d checks failed" % (failures, checks))
    sys.exit(1)
shutil.rmtree(d, ignore_errors=True)
print("all %d checks passed" % checks)

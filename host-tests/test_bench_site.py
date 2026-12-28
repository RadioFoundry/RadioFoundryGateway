#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""No RF: the bench's site op (docs/spec/bench-api.md 14.13) on the simulated Pluto. rdofradio runs a transceiver from its
settings; the bench asks it for a one-carrier Tier III site with two air MSs, and it starts again with the site in
place of the settings (the settings file untouched). The air MSs register with the request's voice; a line sent over the bench has one call
the talkgroup and the other follow; a bad line and an unknown MS are refused. Stopped, it starts again with the
settings and says how the site ended. Then a two-carrier site whose seconds run out ends on its own the same way.
The refusals before any restart: a carrier out that isn't a transmit frequency, the fields the site op sets itself,
a P25 site.

Run by ctest; the argument: rdofradio."""
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

RDOF = sys.argv[1]
checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)
    return cond


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def ask(port, req, timeout=5):
    """One request, its first reply; None when nothing answers (the gateway restarting)"""
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    except OSError:
        return None
    try:
        s.settimeout(timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        line = s.makefile("rb").readline()
        return json.loads(line) if line else None
    except (OSError, ValueError):
        return None
    finally:
        s.close()


def site(port, **kw):
    return ask(port, dict(op="site", **kw))


def wait(port, cond, seconds, what):
    t = time.time() + seconds
    r = None
    while time.time() < t:
        r = site(port, action="status")
        if r and "site" in r and cond(r["site"]):
            return r["site"]
        time.sleep(0.5)
    check(False, "%s: %s" % (what, r))
    return (r or {}).get("site", {})


d = tempfile.mkdtemp(prefix="rdof-site-")
settings = os.path.join(d, "settings.json")
SETTINGS = """{"version": 3, "name": "benchsite", "id": 9990116, "callsign": "N0CALL", "defaults": {"cc": 2, "ts": 1},
 // the bench's own settings: a transceiver
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}}],
 "frequencies": [{"name": "A", "freq": 438.25}]}
"""
open(settings, "w").write(SETTINGS)
port = free_port()
err = open(os.path.join(d, "rdofradio.err"), "w+")
env = dict(os.environ, TMPDIR=d)
# on Linux, the bench line past loopback, listed over DNS-SD by a stand-in for avahi's publisher that notes its PID
addr = "127.0.0.1"
pids = os.path.join(d, "publishers")
if sys.platform.startswith("linux"):
    addr = "0.0.0.0"
    os.mkdir(os.path.join(d, "bin"))
    pub = os.path.join(d, "bin", "avahi-publish-service")
    with open(pub, "w") as f:
        f.write("#!/bin/sh\necho $$ >> '%s'\nexec sleep 200\n" % pids)
    os.chmod(pub, 0o755)
    env["PATH"] = os.path.dirname(pub) + ":" + env.get("PATH", "")
radio = subprocess.Popen(
    [RDOF, "--sim-sdr", "-r", "960000", "--allow-tx", "--tx-power", "7", "--config", settings,
     "--bench", "%s:%d" % (addr, port), "--bench-tx", "438.25,438.5,438.625,438.75", "--seconds", "110"],
    stderr=err, stdout=subprocess.DEVNULL, env=env)


def publishers():
    """[started, still running]"""
    try:
        started = [int(x) for x in open(pids).read().split()]
    except OSError:
        return [0, 0]
    running = 0
    for p in started:
        try:
            os.kill(p, 0)
            running += 1
        except OSError:
            pass
    return [len(started), running]


def log():
    err.seek(0)
    return err.read()


try:
    st = wait(port, lambda s: s.get("running") is False, 20, "the settings' run answers")
    info = ask(port, {"op": "info"}) or {}
    check(info.get("jobs", {}).get("site", "x") is None, "info: the site job runs here: %s" % info.get("jobs"))

    # refused before anything stops
    one = {"out": 438.75, "in": 438.25, "chan": 1}
    r = site(port, action="start", carriers=[{"out": 439.9, "in": 438.25}]) or {}
    check(r.get("code") == "refused" and "transmit frequency" in r.get("error", ""), "an out not listed: %s" % r)
    r = site(port, action="start", carriers=[one], tier3={"carriers": []}) or {}
    check(r.get("code") == "bad_request" and "sets carriers" in r.get("error", ""), "tier3.carriers: %s" % r)
    r = site(port, action="start", kind="p25", carriers=[one]) or {}
    check(r.get("code") == "bad_request" and "p25 mode" in r.get("error", ""), "a P25 site: %s" % r)
    r = site(port, action="air", line="1000001 group 1 2000") or {}
    check(r.get("code") == "unavailable", "air with no site: %s" % r)

    # a one-carrier site with two air MSs
    r = site(port, action="start", carriers=[one], air_ms=2, seconds=120, air_ambe_hex="00" * 9 * 3,
             tier3={"timers": {"hang_s": 2}, "wide_tg": "1-99999"}) or {}
    check(r.get("site", {}).get("starting") is True, "the site starts: %s" % r)
    st = wait(port, lambda s: s.get("running") and len([a for a in s.get("air") or [] if a["registered"]]) == 2,
              30, "the site runs, both air MSs registered")
    check(st.get("carriers") == [438.75] and 0 < st.get("left_s", 0) <= 120, "its carriers and time: %s" % st)
    check(open(settings).read() == SETTINGS, "the settings file as it was")
    check("air MSs: voice from the bench's site, 3 frames" in log(), "the request's voice for the air MSs")
    r = site(port, action="air", line="1000001 group 1 2000") or {}
    check(r.get("site", {}).get("sent") is True, "a line for the air MSs: %s" % r)
    t = time.time() + 10
    while time.time() < t and not re.search(r"air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$",
                                            log(), re.M):
        time.sleep(0.5)
    check(re.search(r"air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$", log(), re.M),
          "1000002 follows 1000001's call")
    r = site(port, action="air", line="1000001 dance") or {}
    check(r.get("code") == "bad_request", "a bad line: %s" % r)
    r = site(port, action="air", line="1000009 group 1 2000") or {}
    check(r.get("code") == "bad_request" and "no air MS 1000009" in r.get("error", ""), "an unknown MS: %s" % r)
    # a bench job beside the site: carrier 1's modem is the job's (the site's slots off it), then the site's again
    with socket.create_connection(("127.0.0.1", port), timeout=30) as s:
        s.sendall(b'{"op":"session","label":"t"}\n')
        f = s.makefile("rb")
        sid = json.loads(f.readline())["session"]
        out = []
        with socket.create_connection(("127.0.0.1", port), timeout=60) as j:
            j.sendall((json.dumps({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "csbk",
                                   "freq": 438.5, "cc": 2, "src": 1, "dst": 2, "listen_after": 0},
                                   "wait_max": 20}) + "\n").encode())
            for line in j.makefile("rb"):
                out.append(json.loads(line))
                if "exit" in out[-1] or "error" in out[-1]:
                    break
    check(any(x.get("exit") == 0 for x in out), "a csbk job beside the site: %s" % out[-3:])
    check("carrier 1: a bench job has the modem: paused" in log(), "the job pauses carrier 1")
    t = time.time() + 15
    while time.time() < t and "carrier 1: the modem is back: on again" not in log():
        time.sleep(0.5)
    check("carrier 1: the modem is back: on again" in log(), "carrier 1 the site's again after the job")
    r = site(port, action="air", line="1000001 group 1 2000") or {}
    t = time.time() + 15
    while time.time() < t and not re.search(r"air MS 1000001: idle, registered on ch 0; calls 2 done", log()):
        time.sleep(0.5)
    check(re.search(r"air MS 1000001: idle, registered on ch 0; calls 2 done", log()), "a call after the job")
    r = site(port, action="stop") or {}
    check(r.get("site", {}).get("stopping") is True, "stop: %s" % r)
    st = wait(port, lambda s: s.get("running") is False, 20, "back to the settings")
    check(st.get("last", "").startswith("stopped"), "how it ended: %s" % st)

    # two carriers, ten seconds: it ends on its own
    r = site(port, action="start", carriers=[one, {"out": 438.625, "in": 438.375, "chan": 2}], seconds=10) or {}
    check(r.get("site", {}).get("carriers") == 2, "a two-carrier site starts: %s" % r)
    st = wait(port, lambda s: s.get("running") and s.get("carriers") == [438.75, 438.625], 20, "two carriers run")
    st = wait(port, lambda s: s.get("running") is False, 30, "its time runs out")
    check(st.get("last", "").startswith("stopped"), "how it ended: %s" % st)
    check("the bench's site: its time is up" in log(), "the log says why")
    check(not [f for f in os.listdir(d) if f.endswith(".json") and f.startswith("rdof-bench-site")],
          "no site file left")
    if addr != "127.0.0.1":
        n = publishers()
        check(n[0] == 5 and n[1] == 1, "five starts listed the bench, the last alone still does: %s" % n)
finally:
    radio.terminate()
    try:
        radio.wait(10)
    except subprocess.TimeoutExpired:
        radio.kill()

if failures:
    print(log()[-4000:])
print("%d checks, %d failed" % (checks, failures))
sys.exit(1 if failures else 0)

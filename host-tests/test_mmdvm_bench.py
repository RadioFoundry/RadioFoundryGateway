#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""rdofradio's MMDVM + SDR bench end to end, with no RF: rdofradio --mmdvm on fakemodem's pty, --sim-sdr as the
receiver, the bench line protocol over TCP. Run by ctest; arguments: rdofradio's path, fakemodem's path."""
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

RDOF, FAKE = sys.argv[1], sys.argv[2]


class Rig:
    def __init__(self, duplex, description=None, tx="438.6", extra=(), cc="1", modem=()):
        self.d = tempfile.mkdtemp(prefix="rdof-mmdvm-")
        self.path = os.path.join(self.d, "path")
        self.log = os.path.join(self.d, "modem.log")
        args = [FAKE, "--kind", "mmdvm_hs", "--path-file", self.path, "--log", self.log, "--trace", "--exit-after-s", "90"]
        if description:
            args += ["--description", description]
        args += modem
        self.fake = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            if os.path.exists(self.path) and open(self.path).read().strip():
                break
            time.sleep(0.05)
        self.err = open(os.path.join(self.d, "rdofradio.err"), "w+")
        self.radio = subprocess.Popen(
            [RDOF, "--allow-tx", "--mmdvm", open(self.path).read().strip(), "--sim-sdr", *extra, "-r", "240000",
             "--rx", "438.5", "--tx", tx, "--duplex", duplex, "--cc", cc, "--bench", "127.0.0.1:0",
             "--bench-tx", "438.6,438.5", "--seconds", "80"],
            stderr=self.err, stdout=subprocess.DEVNULL)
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
        s = socket.create_connection(("127.0.0.1", self.port), timeout=timeout)
        s.settimeout(timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        f = s.makefile("rb")
        out = []
        try:
            for line in f:
                out.append(json.loads(line))
                if "error" in out[-1] or req["op"] in ("info", "status", "claim", "release", "mssim", "session") and "state" not in out[-1]:
                    break
                if "exit" in out[-1] or "tuned" in out[-1]:
                    break
        except socket.timeout:
            pass
        s.close()
        return out

    def stop(self):
        self.radio.terminate()
        self.fake.terminate()
        self.radio.wait(5)
        self.fake.wait(5)

    def modem(self):
        return open(self.log).read() if os.path.exists(self.log) else ""


checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL", what)


def session(r):
    s = socket.create_connection(("127.0.0.1", r.port), timeout=8)
    s.sendall(b'{"op":"session","label":"t"}\n')
    f = s.makefile("rb")
    return s, json.loads(f.readline())["session"]


DUAL = "MMDVM_HS_Dual_Hat-v1.5.2 20201108 14.7456MHz dual ADF7021 FW"
SIMPLEX = "MMDVM_HS_Hat-v1.5.2 20201108 14.7456MHz ADF7021 FW"

# a duplex modem, as a transceiver
r = Rig("half", DUAL)
try:
    info = r.ask({"op": "info"})[0]
    st = info["stations"][0]
    check(st["kind"] == "mmdvm" and "Dual" in st["model"], f"the station: {st}")
    ch = next(c for c in info["channels"] if abs(c["freq"] - 438.6) < 1e-6)
    check("mmdvm_tx" in ch["caps"] and "sdr_tx" not in ch["caps"], f"a modem's TX caps: {ch}")
    check(info["jobs"]["bench_tx"] is None and info["jobs"]["bench_repeater"] is None and info["jobs"]["outbound"] is None
          and info["jobs"]["mssim"] is None, f"jobs: {info['jobs']}")
    check(info["signal_modes"]["tx"] == ["fsk4"] and info["signal_modes"]["tx_air"] == ["ysf", "p25", "nxdn"]
          and info["jobs"]["signal_tx"] is None, f"signal_tx: {info['signal_modes']} {info['jobs']['signal_tx']}")
    check("fm" in info["signal_modes"]["rx"], f"rx modes: {info['signal_modes']}")
    sock, sid = session(r)
    out = r.ask({"op": "tx", "session": sid, "mode": "fm", "freq": 438.6, "program": []})
    check(out[-1].get("code") == "unsupported" and "FM" in out[-1]["error"], f"tx fm: {out}")
    # a csbk job through the modem
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "csbk", "freq": 438.6, "cc": 1,
                                                      "src": 1, "dst": 2, "listen_after": 0}, "wait_max": 10}, 12)
    check(any(x.get("exit") == 0 for x in out), f"csbk: {out}")
    check("TX" in r.modem(), "the modem sent the csbk")
    # a carrier offset: refused before anything starts (bench-api.md 14.3), not a job that starts and exits 1
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "csbk", "freq": 438.6, "cc": 1,
                                                      "src": 1, "dst": 2, "listen_after": 0, "offset_hz": 500},
                 "wait_max": 10}, 12)
    check(out[-1].get("code") == "unsupported" and not any("started" in x for x in out[:-1]),
          f"an offset job on the modem: {out}")
    # fsk4 as the modem's own air: whole YSF frames, played twice in one key-up (bench-api.md 14.5)
    ysf = "".join("d471c9634d" + f"{k:02x}" * 115 for k in range(3))
    out = r.ask({"op": "tx", "session": sid, "mode": "fsk4", "air": "ysf", "freq": 438.6, "hex": ysf, "repeat": 2,
                 "lead_s": 0.04}, 12)
    done = [x["done"] for x in out if "done" in x]
    check(any("started" in x for x in out) and done and done[0]["air"] == "ysf" and done[0]["repeat"] == 2
          and not done[0]["cut"] and 0.6 <= done[0]["on_air_s"] < 2.5, f"tx air ysf: {out}")
    check(r.modem().count("TRACE cmd 20 len 121") == 6, "the modem got six YSF frames")
    out = r.ask({"op": "tx", "session": sid, "mode": "fsk4", "air": "ysf", "freq": 438.6, "hex": ysf[:-2]})
    check(out[-1].get("code") == "bad_request" and "frame 2 at byte 240" in out[-1]["error"], f"short frame: {out}")
    out = r.ask({"op": "tx", "session": sid, "mode": "fsk4", "air": "ysf", "freq": 438.6, "hex": ysf, "shape": "rrc"})
    check(out[-1].get("code") == "unsupported" and "shape" in out[-1]["error"], f"air with a shape: {out}")
    out = r.ask({"op": "tx", "session": sid, "mode": "fsk4", "freq": 438.6, "hex": ysf})
    check(out[-1].get("code") == "unsupported" and "air" in out[-1]["error"], f"fsk4 with no air: {out}")
    out = r.ask({"op": "tx", "session": sid, "mode": "fsk4", "air": "dstar", "freq": 438.6, "hex": ysf})
    check(out[-1].get("code") == "unsupported", f"an air it doesn't send: {out}")
    # P25: an HDU, an LDU1 and a TDU, by their DUIDs; the HDU through P25_HDR
    p25 = ("5575f5ff77ff2930" + "11" * 91) + ("5575f5ff77ff2935" + "11" * 208) + ("5575f5ff77ff2933" + "11" * 10)
    out = r.ask({"op": "tx", "session": sid, "mode": "fsk4", "air": "p25", "freq": 438.6, "hex": p25}, 12)
    check(any("done" in x for x in out), f"tx air p25: {out}")
    m = r.modem()
    check("TRACE cmd 30 len 100" in m and "TRACE cmd 31 len 217" in m and "TRACE cmd 31 len 19" in m,
          "the modem got the P25 frames")
    # a tune with a gain, on a device that sets it, and its release
    out = r.ask({"op": "tune", "session": sid, "center": 438.1, "gain": 25.0, "taps": [438.2]}, 10)
    check("tuned" in out[-1] and out[-1]["tuned"]["window"]["gain"] is not None, f"tune with a gain: {out}")
    out = r.ask({"op": "release", "session": sid, "tune": True}, 10)
    check("released" in out[-1], f"release of the tune: {out}")
    # the responder arms on the modem (438.5 is the modem-rx channel)
    out = r.ask({"op": "mssim", "session": sid, "action": "arm", "freq": 438.5, "cc": 1, "seconds": 3, "answer": "ack", "slots": 4})
    check("mssim" in out[-1] and out[-1]["mssim"]["armed"], f"mssim arm: {out}")
    time.sleep(0.5)
    out = r.ask({"op": "mssim", "session": sid, "action": "status"})
    check(out[-1]["mssim"]["armed"], f"mssim status: {out}")
    r.ask({"op": "mssim", "session": sid, "action": "disarm"})
    # an outbound through the duplex modem
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "outbound", "freq": 438.6, "cc": 1, "seconds": 0.6},
                 "wait_max": 10}, 15)
    check(any(x.get("exit") == 0 for x in out), f"outbound: {out[-3:]}")
    recs = [json.loads(x["out"]) for x in out if "out" in x and x["out"].startswith("{")]
    check(any("start" in x for x in recs) and any("summary" in x for x in recs), f"outbound's records: {recs[:2]}")
    modem = r.modem()
    check("TRACE cmd 1D" in modem or "DMR_START" in modem, "DMR_START in the modem's log: " + modem[-300:])
    # and with a voice call in its slots: the modem's bursts through DMR_DATA1 / DMR_DATA2
    before = len(r.modem())
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "outbound", "freq": 438.6, "cc": 1, "seconds": 1.5,
                                                      "voice": [{"slot": 1, "src": 1, "dst": 2, "start_s": 0.1, "superframes": 1,
                                                                 "headers": 1, "terminators": 1}]}, "wait_max": 10}, 15)
    check(any(x.get("exit") == 0 for x in out), f"outbound with voice: {out[-3:]}")
    sent = r.modem()[before:]
    check("cmd 18" in sent, "the voice went through DMR_DATA1: " + sent[-400:])
    # TS1's queue flushed (DMR_ABORT 1) before the call's first burst; the call after DMR_START's hold (0.75 s)
    check("cmd 1E" in sent and sent.index("cmd 1E") < sent.index("cmd 18"), "DMR_ABORT before the first burst: " + sent[-400:])
    placed = [x["err"] for x in out if "err" in x and "call 1 on TS1" in x["err"]]
    n = int(re.search(r"from slot n=(\d+)", placed[0]).group(1)) if placed else -1
    check(n >= 25, f"the call after the modem's hold: {placed}")
    # a repeater job through the same modem
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_repeater", "rx": 438.5, "tx": 438.6, "cc": 1, "seconds": 1.0},
                 "wait_max": 10}, 15)
    check(any(x.get("exit") == 0 for x in out), f"repeater: {out[-3:]}")
    out = r.ask({"op": "status"})
    check("sessions" in out[-1], f"status: {out}")
    sock.close()
finally:
    r.stop()

# a simplex modem: repeater and outbound are refused with the physical reason, the rest still run
r = Rig("half", SIMPLEX)
try:
    info = r.ask({"op": "info"})[0]
    check("one transceiver" in (info["jobs"]["outbound"] or "") and "one transceiver" in (info["jobs"]["bench_repeater"] or ""),
          f"simplex jobs: {info['jobs']}")
    check(info["jobs"]["bench_tx"] is None, f"simplex bench_tx: {info['jobs']}")
    sock, sid = session(r)
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "outbound", "freq": 438.6, "cc": 1, "seconds": 0.5}}, 8)
    check(out[-1].get("code") == "unsupported" and "duplex" in out[-1]["error"], f"simplex outbound: {out}")
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_repeater", "rx": 438.5, "tx": 438.6, "cc": 1, "seconds": 0.5}}, 8)
    check(out[-1].get("code") == "unsupported", f"simplex repeater: {out}")
    sock.close()
finally:
    r.stop()

# a duplex repeater on the modem gives a job the modem and takes it back
r = Rig("full", DUAL)
try:
    info = r.ask({"op": "info"})[0]
    check(info["jobs"]["bench_tx"] is None, f"repeater bench_tx: {info['jobs']}")
    sock, sid = session(r)
    out = r.ask({"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "csbk", "freq": 438.6, "cc": 1,
                                                      "src": 1, "dst": 2, "listen_after": 0}, "wait_max": 10}, 12)
    check(any(x.get("exit") == 0 for x in out), f"csbk with a repeater: {out[-3:]}")
    time.sleep(3.5)  # the hand-back waits 3 s after a job (back-to-back jobs keep the transmitter)
    err = open(r.err.name).read()
    check("stops the repeater" in err, "the job stopped the repeater: " + err[-500:])
    check("the repeater's again" in err or "the transmitter is the repeater" in err, "and it came back: " + err[-500:])
    sock.close()
finally:
    r.stop()

# both of a running duplex modem's frequencies are the SDR's channels, each with bursts and I/Q
r = Rig("full", DUAL)
try:
    info = r.ask({"op": "info"})[0]
    heard = {c["freq"]: c["id"] for c in info["channels"] if c["id"]} # the modem's RX is the bench's first channel
    check(438.5 in heard and heard.get(438.6) == "modem-tx", f"both sides are channels: {info['channels']}")
    for mhz in (438.5, 438.6):
        out = r.ask({"op": "bursts", "freq": mhz, "seconds": 1}, 3)
        check(out and not any("error" in x for x in out), f"bursts on {mhz}: {out[-2:]}")
        with socket.create_connection(("127.0.0.1", r.port), timeout=8) as s: # a JSON header, then the samples
            s.sendall(json.dumps({"op": "capture", "freq": mhz, "seconds": 0.05, "fmt": "cs16"}).encode() + b"\n")
            head = json.loads(s.makefile("rb").readline())
        check("error" not in head, f"capture on {mhz}: {head}")
finally:
    r.stop()

# a split wider than the SDR's rate still runs, on the modem's RX
r = Rig("full", DUAL, tx="444.6")
try:
    info = r.ask({"op": "info"})[0]
    heard = {c["freq"]: c["id"] for c in info["channels"] if c["id"]}
    check(438.5 in heard and "modem-tx" not in heard.values(), f"a wide split keeps the modem's RX: {heard}")
    check("has no channel" in open(r.err.name).read(), "and says so")
finally:
    r.stop()

# capture --quiet holds the modem while it runs, and lets go after
r = Rig("half", DUAL)
try:
    rfg = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "bench", "rfgbench.py")
    cap = subprocess.Popen([sys.executable, rfg, "--bench", f"127.0.0.1:{r.port}", "capture", "--freq", "438.5",
                            "--seconds", "1.5", "--pre", "0", "--quiet", "--out", os.path.join(r.d, "q.cs8")],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    held = False
    for _ in range(30):
        held = any(h.get("kind") == "modem" for h in r.ask({"op": "status"})[0].get("held", []))
        if held or cap.poll() is not None:
            break
        time.sleep(0.05)
    check(held, "--quiet holds the modem")
    check(cap.wait(20) == 0, "the quiet capture finished")
    check(os.path.getsize(os.path.join(r.d, "q.cs8")) > 0, "with samples")
    time.sleep(0.3)
    check(not r.ask({"op": "status"})[0].get("held"), "and let the modem go")
finally:
    r.stop()

# the modem's port going away ends the program with a failure, for its supervisor to start it again
r = Rig("half", DUAL)
try:
    r.fake.terminate()
    r.fake.wait(5)
    try:
        code = r.radio.wait(10)
    except subprocess.TimeoutExpired:
        code = None
    check(code == 1, f"the exit status when the modem went away: {code}")
    check("the port went away" in open(r.err.name).read(), "and says so")
finally:
    if r.radio.poll() is None:
        r.radio.terminate()
        r.radio.wait(5)


def dmr_bursts_cu8(path, rate, offset_hz, raw_hex, n):
    """n copies of one burst as an MS sends them (27.5 ms of 4FSK in a 30 ms carrier, one every 60 ms), offset_hz
    from the recording's center, as cu8 at rate. Returns where each carrier rises, in samples."""
    import cmath
    import math
    sps = rate / 4800.0
    dibit = {0b01: 3, 0b00: 1, 0b10: -1, 0b11: -3}
    raw = bytes.fromhex(raw_hex)
    sym = [dibit[(raw[i // 4] >> (6 - 2 * (i % 4))) & 3] for i in range(132)]
    lead, period, car = int(0.2 * rate), int(0.06 * rate), int(0.03 * rate)
    total = lead + n * period + int(0.2 * rate)
    out, ups, ph = bytearray(2 * total), [], 0.0
    for i in range(total):
        k, at = divmod(i - lead, period)
        on = i >= lead and k < n and at < car
        if on and at == 0:
            ups.append(i)
        f = offset_hz
        s = (at - 0.00125 * rate) / sps if on else -1
        if 0 <= s < 132:
            f += 648.0 * sym[int(s)]
        ph += 2 * math.pi * f / rate
        z = 60 * cmath.exp(1j * ph) if on else 0
        out[2 * i] = max(0, min(255, round(z.real + 127.5)))
        out[2 * i + 1] = max(0, min(255, round(z.imag + 127.5)))
    open(path, "wb").write(out)
    return ups


# the carrier's envelope and the bursts on one timeline in MMDVM mode, where the modem's bring-up reads the stream
# before the bench starts: each keyed segment holds its burst, none of its carrier unexplained (it was the
# bring-up's length apart, so 10 to 20 ms of each burst read as carrier no burst explains)
d = tempfile.mkdtemp(prefix="rdof-env-")
iq = os.path.join(d, "ms.cu8")
dmr_bursts_cu8(iq, 240000, -50000, "0414038a1abc0fa07820d901087d5d7f77fd7578985814e81d70b880d4c11f02bd", 20)
r = Rig("full", DUAL, extra=("--sim-iq", iq + ":438.55"), cc="2")
try:
    out = r.ask({"op": "bursts", "freq": 438.5, "seconds": 2.5, "cc": 2, "envelope": True}, 6)
    segs = [x["segment"] for x in out if "segment" in x and x["segment"].get("down_ms") is not None]
    bursts = [x for x in out if "burst" in x]
    check(len(bursts) >= 10 and len(segs) >= 10, f"bursts and segments: {len(bursts)}, {len(segs)}: {out[-1:]}")
    bad = [s for s in segs if s.get("bursts") != 1 or (s.get("unexplained_ms") or 0) > 3]
    check(not bad, f"segments without their burst: {bad[:2]}")
finally:
    r.stop()

# a job that takes the modem right after the repeater got it back, still keyed for it: set idle first, and tuned only
# once its transmitter is off (tuned while keyed it sends nothing, and says it does)
r = Rig("full", DUAL, modem=("--keyed-s", "1"))
try:
    sock, sid = session(r)
    job = {"op": "run", "session": sid, "job": {"tool": "bench_tx", "cmd": "csbk", "freq": 438.5, "cc": 1, "src": 1,
                                                "dst": 2, "listen_after": 0}, "wait_max": 10}
    out = r.ask(job, 12)
    check(any(x.get("exit") == 0 for x in out), f"the first job: {out}")
    end = time.time() + 10
    while time.time() < end and r.modem().count("tx 438.6000") < 2: # the repeater's again
        time.sleep(0.02)
    time.sleep(0.2)
    out = r.ask(job, 12)
    check(any(x.get("exit") == 0 for x in out), f"the job after it: {out}")
    m = r.modem()
    check(m.count("tx 438.6000") >= 2 and m.count("tx 438.5000") == 2, "the repeater, a job, the repeater, a job")
    check("WHILE KEYED" not in m, "the modem isn't tuned while keyed")
    r.err.seek(0)
    check("it was still keyed, off the air" in r.err.read(), "the wait for it said")
    sock.close()
finally:
    r.stop()

print(f"{checks} checks, {failures} failures")
sys.exit(1 if failures else 0)

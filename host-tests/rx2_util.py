# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""What the receive port 2 tests share (test_rx2_bench.py, test_rx2_dual_bench.py): the recordings, the bench line's
replies, a capture's level at a frequency."""
import cmath
import math

RATE = 240000
HDR = "0414038a1abc0fa07820d901087d5d7f77fd7578985814e81d70b880d4c11f02bd"  # a voice LC header, MS sourced
F1, F2 = 438.5, 438.525  # port 1's carrier, port 2's (both in the window around 438.45)


def dmr_bursts_cu8(path, offset_hz, n):
    """n copies of one burst as an MS sends them (one every 60 ms), offset_hz from the recording's center, cu8."""
    sps = RATE / 4800.0
    dibit = {0b01: 3, 0b00: 1, 0b10: -1, 0b11: -3}
    raw = bytes.fromhex(HDR)
    sym = [dibit[(raw[i // 4] >> (6 - 2 * (i % 4))) & 3] for i in range(132)]
    lead, period, car = int(0.2 * RATE), int(0.06 * RATE), int(0.03 * RATE)
    total = lead + n * period + int(0.2 * RATE)
    out, ph = bytearray(2 * total), 0.0
    for i in range(total):
        k, at = divmod(i - lead, period)
        on = i >= lead and k < n and at < car
        f = offset_hz
        s = (at - 0.00125 * RATE) / sps if on else -1
        if 0 <= s < 132:
            f += 648.0 * sym[int(s)]
        ph += 2 * math.pi * f / RATE
        z = 60 * cmath.exp(1j * ph) if on else 0
        out[2 * i] = max(0, min(255, round(z.real + 127.5)))
        out[2 * i + 1] = max(0, min(255, round(z.imag + 127.5)))
    open(path, "wb").write(out)


def nbursts(out):
    return sum(1 for x in out if "burst" in x)


def done(out):
    return next((x["done"] for x in out if "done" in x), {})


def level_at(iq, center_mhz, f_mhz):
    """a cs8 capture's mean power around f (a 48-sample sum after the mix: about 5 kHz)"""
    w = 2 * math.pi * (f_mhz - center_mhz) * 1e6 / RATE
    n = len(iq) // 2
    p, k, acc = 0.0, 0, 0j
    for i in range(n):
        re_, im_ = iq[2 * i], iq[2 * i + 1]
        z = complex(re_ - 256 if re_ > 127 else re_, im_ - 256 if im_ > 127 else im_)
        acc += z * cmath.exp(-1j * w * i)
        if i % 48 == 47:
            p += abs(acc) ** 2
            acc, k = 0j, k + 1
    return p / max(k, 1)

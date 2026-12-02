#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""rdofradio's transmit ring after a writer stall, half duplex, with no RF: --sim-sdr's write blocks 500 ms once
(--sim-tx-stall), the loop keeps filling the ring meanwhile, and the excess is taken out once it's unkeyed. Before
that, half duplex kept it: a Pluto up for hours had 2.7 s in the ring, and a bench job's gain went up and down that
long before its samples went out (the start at the least gain, the end cut off).
Run by ctest; argument: rdofradio's path."""
import re
import subprocess
import sys

RDOF = sys.argv[1]
r = subprocess.run([RDOF, "--sim-sdr", "--allow-tx", "--rx", "446", "--duplex", "half", "--cc", "1", "-r", "960000",
                    "--seconds", "6", "-v", "--sim-tx-stall", "2:500"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, timeout=40)
err = r.stderr
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print("FAIL", what)


check(r.returncode == 0, f"exit status {r.returncode}: {err[-500:]}")
check("sim: the transmit write blocks 500 ms" in err, f"the stall: {err[-500:]}")
cut = sum(float(x) for x in re.findall(r"transmit: ([0-9.]+) ms of delay taken out", err))
check(cut >= 350, f"{cut:.0f} ms taken out of the ring after a 500 ms stall: {err[-800:]}")
rings = [float(x) for x in re.findall(r"^status [0-9.]+ s .*; ring ([0-9]+) ms\)", err, re.M)]
check(len(rings) >= 4 and rings[-1] <= 60, f"the ring at the end: {rings}")
print(f"{cut:.0f} ms taken out; ring {rings}; {failures} failures")
sys.exit(1 if failures else 0)

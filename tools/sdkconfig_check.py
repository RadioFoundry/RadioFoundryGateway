#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""A build dir's sdkconfig against its profile's defaults: every option the defaults set, the sdkconfig has the same.

ESP-IDF takes SDKCONFIG_DEFAULTS only for options an sdkconfig doesn't have yet, and "# CONFIG_X is not set" counts
as having it. A default changed after a build dir was made never reaches it: build/w12, made 2026-11-16, kept the
C modules, a 5 s task watchdog with no panic and no WebSocket Origin check after the defaults changed all three.
esp_idf/CMakeLists.txt runs this at configure time and fails the build on a difference.

    sdkconfig_check.py SDKCONFIG DEFAULTS...      exit 1 with the differences, and the fix
"""
import re
import sys

SET = re.compile(r"^(CONFIG_\w+)=(.*)$")
UNSET = re.compile(r"^# (CONFIG_\w+) is not set$")


def options(path):
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            m = SET.match(line)
            if m:
                out[m.group(1)] = "n" if m.group(2) == "n" else m.group(2)
                continue
            m = UNSET.match(line)
            if m:
                out[m.group(1)] = "n"
    return out


def main(argv):
    if len(argv) < 3:
        print(__doc__.strip().splitlines()[-1].strip(), file=sys.stderr)
        return 2
    have = options(argv[1])
    want = {}
    for d in argv[2:]:  # in order: a later file's value wins, as ESP-IDF's
        want.update(options(d))
    # an option the sdkconfig doesn't list is one Kconfig hides (its dependency off): nothing to compare
    bad = [(k, v, have[k]) for k, v in want.items() if k in have and have[k] != v]
    if not bad:
        return 0
    print(f"{argv[1]}: {len(bad)} option(s) differ from the defaults (the build dir is older than them):",
          file=sys.stderr)
    for k, v, h in bad:
        print(f"  {k}: defaults {v}, sdkconfig {h}", file=sys.stderr)
    print(f"Delete {argv[1]} and build again: it is made from the defaults.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

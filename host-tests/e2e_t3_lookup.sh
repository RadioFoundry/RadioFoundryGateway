#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a Tier III site on a simulated modem whose broker's name takes 5 s to look up (RDOF_SIM_LOOKUP_S), as with no
# DNS server answering: the box's own connection, made before the modem is set up, and the site's, after. The site is on
# the air before that and stays on, and it still says the name didn't resolve.
#
#   sh host-tests/e2e_t3_lookup.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3look.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/box.json" <<'J'
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}}],
 "frequencies": [438.5],
 "networks": [{"type": "mqtt", "host": "broker.invalid"}]}
J
cat > "$D/site.json" <<'J'
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "networks": [{"type": "mqtt", "host": "broker.invalid", "calls": true, "format": "v3"}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}], "registration": "open"}]}
J
RDOF_SIM_LOOKUP_S=5 "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/site.json" \
    --seconds 9 > "$D/log" 2>&1
fail=0
grep -q "mqtt: broker.invalid:1883: " "$D/log" || { echo "FAIL: the lookup's failure not said"; fail=1; }
awk '/trunk slot [0-9]* is its slot/ { on = 1 } /mqtt: broker.invalid:1883: / { exit } END { exit !on }' "$D/log" ||
    { echo "FAIL: the site waited for the lookup"; fail=1; }
grep -q "sim-hat: 1 key-ups, 1 unkeys, 0 watchdog drops" "$D/log" || { echo "FAIL: one key-up held all run"; fail=1; }
[ $fail = 0 ] && echo "a site with its broker's name not resolving: all passed" || { cat "$D/log"; exit 1; }

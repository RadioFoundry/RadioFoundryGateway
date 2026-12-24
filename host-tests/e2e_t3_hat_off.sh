#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a build that leaves out the Tier III site on a modem alone (RDOF_T3_ALONE off) or the simulated modem (RDOF_SIM
# off), as the Pluto's does both: rdofradio stops and says so, and doesn't run a site that hears nothing.
#
#   sh host-tests/e2e_t3_hat_off.sh <dir with rdofradio> alone|sim   (which one it leaves out)
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3no.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/box.json" <<'J'
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}}], "frequencies": [438.5]}
J
cat > "$D/site.json" <<'J'
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}], "registration": "open"}]}
J
case $2 in
alone)
    want="tier3: no SDR hears its carrier, and this rdofradio is built without the site on a modem alone (RDOF_T3_ALONE)"
    ;;
sim) want="sim-hat: this rdofradio is built without the simulators (RDOF_SIM)" ;;
*) echo "alone or sim"; exit 2 ;;
esac
"$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/site.json" --seconds 5 > "$D/log" 2>&1
rc=$?
if [ $rc = 0 ] || [ $rc -gt 2 ]; then echo "FAIL: exit $rc"; tail -5 "$D/log"; exit 1; fi
grep -qF "$want" "$D/log" || { echo "FAIL: it doesn't say why"; tail -5 "$D/log"; exit 1; }
grep -E "is its slot|[1-9][0-9]* key-ups" "$D/log" && { echo "FAIL: the site ran"; exit 1; }
echo "left out ($2), and refused: all passed"

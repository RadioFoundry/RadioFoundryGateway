#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: whose offsets a Tier III site's modem is tuned with. They come from --config's "mmdvm" block, and the start-up
# line says them. In the --tier3 file they aren't used, and rdofradio says so, naming the file they belong in.
#
#   sh host-tests/e2e_t3_hat_offset.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3off.XXXXXX")
trap 'rm -rf "$D"' EXIT
MM=', "mmdvm": {"rx_offset_hz": -150, "tx_offset_hz": -175}'
box() {
    cat <<J
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}$1}],
 "frequencies": [438.5]}
J
}
site() {
    cat <<J
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]$1}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}], "registration": "open"}]}
J
}
box "" > "$D/box.json"; box "$MM" > "$D/box-mm.json"
site "" > "$D/site.json"; site "$MM" > "$D/site-mm.json"
fail=0
run() { # box site log
    "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/$1.json" --tier3 "$D/$2.json" --seconds 2 > "$D/$3" 2>&1 ||
        { echo "FAIL: $3: rdofradio exited $?"; fail=1; }
}
run box-mm site right
run box site-mm wrong
grep -q "RX 438.2500 MHz (offset -150 Hz), TX 438.7500 MHz (offset -175 Hz)" "$D/right" ||
    { echo "FAIL: --config's offsets"; fail=1; }
grep "WARNING" "$D/right" && { echo "FAIL: a warning with the offsets where they belong"; fail=1; }
grep -q "RX 438.2500 MHz (offset +0 Hz), TX 438.7500 MHz (offset +0 Hz)" "$D/wrong" ||
    { echo "FAIL: the offsets in use not said"; fail=1; }
grep -q "WARNING: --tier3 .*site-mm.json: .* device hat .* not used .*--config file, .*box.json" "$D/wrong" ||
    { echo "FAIL: offsets in the --tier3 file, and no warning"; fail=1; }
[ $fail = 0 ] && echo "a site's modem offsets: all passed" ||
    { grep -i "warning\|trunked site\|modem" "$D/right" "$D/wrong"; exit 1; }

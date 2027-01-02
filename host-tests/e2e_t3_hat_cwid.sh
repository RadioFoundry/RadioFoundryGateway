#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a Tier III site on a duplex MMDVM modem alone (--mmdvm sim-hat) with a CW ID every 8 s (tier3-hat.md 3.9).
# The site pauses for each ID, the modem sends it from idle, and the site comes back on the air: radios register and a
# group call runs across the IDs. A 6 s call due across an ID holds the ID until the call is over. A second run with
# cwid_early_s 3 and no calls IDs every 5 s, at the first quiet time of each early window. A third has the first two IDs
# lost on the way to the modem: not taken as sent, as the modem never keyed for them; one retry each period.
#
#   sh host-tests/e2e_t3_hat_cwid.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3cwid.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/box.json" <<'J'
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}}],
 "frequencies": [438.5]}
J
cat > "$D/site.json" <<'J'
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "cwid": "N0CALL", "cwid_every_s": 8}]}
J
# the IDs at about 0 and 8 s; 1000001's 6 s call from 5 s runs past the second
printf '5 1000001 group 1 6000\n' > "$D/script"
sed 's/"cwid_every_s": 8/"cwid_every_s": 8, "cwid_early_s": 3/' "$D/site.json" > "$D/early.json"
: > "$D/none"
"$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/site.json" --air-ms 2 --sim-tg 1 \
    --sim-script "$D/script" --seconds 24 > "$D/log" 2>&1 || echo "rdofradio exited $?" >> "$D/log"
"$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/early.json" --air-ms 1 --sim-tg 1 \
    --sim-script "$D/none" --seconds 14 > "$D/log2" 2>&1 || echo "rdofradio exited $?" >> "$D/log2"
RDOF_SIM_HAT_CW_LOST=2 "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" \
    --tier3 "$D/site.json" --air-ms 1 --sim-tg 1 --sim-script "$D/none" --seconds 20 > "$D/log3" 2>&1 ||
    echo "rdofradio exited $?" >> "$D/log3"
fail=0
check() {
    grep -q "$1" "$D/log" || { echo "FAIL: $2"; fail=1; }
}
grep "rdofradio exited" "$D/log" && fail=1
grep "tier3: CW ID: \|didn't go back" "$D/log" && { echo "FAIL: a CW ID failed"; fail=1; }
n=$(grep -c "tier3: CW ID N0CALL" "$D/log")
[ "$n" -ge 2 ] && [ "$n" -le 3 ] || { echo "FAIL: $n CW IDs in 24 s every 8 s, one held by a call"; fail=1; }
check "sim-hat: .* 0 NAKs, $n CW IDs" "the modem sent each ID, from idle"
check "air MS 1000001: idle, registered on ch 0; calls 1 done" "1000001's call done across the ID's due time"
check "air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$" "1000002 follows 1000001's call"
# the second ID only once 1000001's call is over: no ID between the call's start and its end
awk '/air MS 1000002: payload, registered on ch 1/ { on = 1 } /tier3: CW ID N0CALL/ && on && !done { bad = 1 }
     /air MS 1000001: idle, registered on ch 0; calls 1 done/ { done = 1 } END { exit bad }' "$D/log" ||
    { echo "FAIL: an ID during the call"; fail=1; }
grep "rdofradio exited\|tier3: CW ID: " "$D/log2" && fail=1
n2=$(grep -c "tier3: CW ID N0CALL" "$D/log2")
[ "$n2" = 3 ] || { echo "FAIL: early: $n2 CW IDs in 14 s, want 3 (about 0, 5 and 10 s)"; fail=1; }
# the first two IDs lost on the way: neither counted as sent (the modem never keyed); the first is retried soon, the
# retry's failure waits the whole period, and the third goes
grep "rdofradio exited\|didn't go back" "$D/log3" && fail=1
grep -q "tier3: CW ID: the modem didn't key for it; again in 8 s" "$D/log3" &&
    grep -q "tier3: CW ID: the modem didn't key for it$" "$D/log3" ||
    { echo "FAIL: lost IDs: taken as sent, or retried more than once"; fail=1; }
n3=$(grep -c "tier3: CW ID N0CALL" "$D/log3")
[ "$n3" = 1 ] || { echo "FAIL: lost: $n3 CW IDs sent in 20 s, want 1 (at about 16 s)"; fail=1; }
# cwid_mode dmr: the first ID in a voice call 5 s after the start, and none from the modem
sed 's/"cwid_every_s": 8/"cwid_every_s": 600, "cwid_mode": "dmr"/' "$D/site.json" > "$D/dmr.json"
"$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/dmr.json" --air-ms 1 --sim-tg 1 \
    --sim-script "$D/none" --seconds 16 > "$D/log4" 2>&1 || { echo "FAIL: dmr: rdofradio failed"; fail=1; }
grep -q "tier3: voice ID N0CALL on carrier 1 slot 2: sent" "$D/log4" || { echo "FAIL: dmr: no voice ID"; fail=1; }
grep -q "sim-hat: .* 0 NAKs, 0 CW IDs" "$D/log4" || { echo "FAIL: dmr: the modem sent CW"; fail=1; }
[ $fail = 0 ] && echo "CW ID on a modem site: all passed" || { grep "air MS\|tier3\|modem\|sim-hat" "$D/log" "$D/log2" "$D/log3" | head -160; exit 1; }

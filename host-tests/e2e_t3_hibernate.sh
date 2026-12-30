#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a one-carrier Tier III site on a file device with services.hibernate_s (tier3.md 3.12, tier3-hibernate.md)
# and two simulated MSs beside the air (--air-ms). Idle, the TSCC hibernates and carrier 1 unkeys; the air MSs then
# hear nothing. One calls the talkgroup: it wakes the TSCC with BS_Dwn_Act, heard with no slot number as the modem
# can't give one while unkeyed; the carrier keys, the call goes on and the other MS follows; idle again, it sleeps.
#
#   sh host-tests/e2e_t3_hibernate.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3hib.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/site.json" <<'J'
{"version": 3, "name": "t3hib", "id": 9990121, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.25}, {"name": "IN", "freq": 433.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "services": {"hibernate_s": 3}}]}
J
printf '12 1000001 group 1 1500\n' > "$D/script"
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" --air-ms 2 --sim-tg 1 \
    --sim-script "$D/script" --seconds 28 > "$D/log" 2>&1
fail=0
count() { grep -c "$1" "$D/log"; }
check() {
    grep -q "$1" "$D/log" || { echo "FAIL: $2"; fail=1; }
}
check "air MS 1000001: idle, registered" "1000001 registers"
check "air MS 1000002: idle, registered" "1000002 registers"
check "TSCC hibernating: no inbound for 3 s" "the TSCC hibernates"
check "carrier 1: unkeyed, the TSCC hibernates" "carrier 1 unkeys"
check "TSCC woken" "1000001 wakes the TSCC"
check "carrier 1: keyed, the TSCC awake" "carrier 1 keys again"
check "air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$" "1000002 follows 1000001's group call"
check "air MS 1000001: idle, registered on ch 0; calls 1 done" "1000001's group call ends done"
[ "$(count 'carrier 1: unkeyed, the TSCC hibernates')" -ge 2 ] || { echo "FAIL: asleep again after the call"; fail=1; }
[ "$(count 'TSCC woken')" = 1 ] || { echo "FAIL: woken once, by the call"; fail=1; }
[ $fail = 0 ] && echo "hibernating TSCC: all passed" || { grep "air MS\|TSCC\|carrier 1" "$D/log" | head -40; exit 1; }

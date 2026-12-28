#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a one-carrier Tier III site logged in to fakebm reads its login's statics from the master's API (a file://
# directory standing in for it, RDOF_BM_API) at login (tier3.md 5.11). Its MSs register to TG 93, a static there,
# and TG 94, not one: the site keys 94 and never 93.
#
#   sh host-tests/e2e_t3_bm_statics.sh <dir with rdofradio and fakebm> [fakebm's port]
set -u
BIN=$1 PORT=${2:-47019}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3bms.XXXXXX")
trap 'kill $FB 2>/dev/null; rm -rf "$D"' EXIT
cat > "$D/site.json" <<J
{"version": 3, "name": "t3s", "id": 9990131, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.25}, {"name": "IN", "freq": 433.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999"}],
 "networks": [{"type": "brandmeister", "host": "127.0.0.1", "port": $PORT, "password": "passw0rd",
               "peer_ids": {"SITE": 999013101}}]}
J
mkdir -p "$D/api/device/999013101"
printf '{"autoStatic":null,"blockedGroups":[],"dynamicSubscriptions":[],"clusters":[],"staticSubscriptions":[{"talkgroup":"93","slot":"1","repeaterid":"999013101"},{"talkgroup":95,"slot":2}],"timedSubscriptions":[]}' \
    > "$D/api/device/999013101/profile"
printf '4 1000001 register 93\n4 1000002 register 94\n' > "$D/script"
"$BIN/fakebm" --port $PORT --password passw0rd > "$D/fakebm" 2>&1 &
FB=$!
sleep 0.3
RDOF_BM_API="file://$D/api" "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" \
    --air-ms 2 --sim-id 1000001 --sim-tg 91 --sim-script "$D/script" --seconds 12 > "$D/site" 2>&1
kill $FB 2>/dev/null
wait $FB 2>/dev/null
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
none() {
    ! grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
check site "brandmeister: logged in" "the site logs in"
check site "brandmeister: the master lists 2 statics: TS1 93; TS2 95 (never keyed)" "the API's statics read at login"
check fakebm "dynamic: TG 94 on peer 999013101" "TG 94, not a static, is keyed"
none fakebm "dynamic: TG 93 on peer" "TG 93, a static, is never keyed"
none site "keying TG 93" "the site never keys TG 93"
[ $fail = 0 ] && echo "the login's statics from the API: all passed" && exit 0
head -30 "$D/site"
cat "$D/fakebm" | head -30
exit 1

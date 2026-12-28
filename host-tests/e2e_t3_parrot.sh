#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a one-carrier Tier III site with a parrot app beside it (tier3.md 3.24), logged in to fakebm. An MS's
# private call to the parrot's ID is answered by the site, not sent to the master, and comes back to it as a private
# call from the parrot's ID.
#
#   sh host-tests/e2e_t3_parrot.sh <dir with rdofradio and fakebm> [fakebm's port]
set -u
BIN=$1 PORT=${2:-47023}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3par.XXXXXX")
trap 'kill $FB 2>/dev/null; rm -rf "$D"' EXIT
cat > "$D/site.json" <<J
{"version": 3, "name": "t3p", "id": 9990141, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.25}, {"name": "IN", "freq": 433.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2}},
          {"type": "parrot", "pc": "9990999"}],
 "networks": [{"type": "brandmeister", "host": "127.0.0.1", "port": $PORT, "password": "passw0rd",
               "peer_ids": {"SITE": 999014101}, "statics_h": 0}]}
J
printf '6 1000001 private 9990999 1500\n' > "$D/script"
"$BIN/fakebm" --port $PORT --password passw0rd > "$D/fakebm" 2>&1 &
FB=$!
sleep 0.3
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" --air-ms 2 --sim-id 1000001 \
    --sim-tg 91 --sim-script "$D/script" --seconds 16 > "$D/site" 2>&1
kill $FB 2>/dev/null
wait $FB 2>/dev/null
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
none() {
    ! grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
check site "parrot: private calls to 9990999 come back" "the site has the parrot"
check site "network call start: .* 9990999 -> 1000001" "the call comes back from the parrot's ID"
check site "heard 9990999 -> 1000001" "the MS hears it"
none fakebm "9990999" "nothing of it goes to the master"
none site "1000001 -> 9990999: not at a site here" "the master isn't asked"
[ $fail = 0 ] && echo "the site's parrot: all passed" && exit 0
grep -v "carrier 1 (modem)" "$D/site" | head -60
cat "$D/fakebm" | head -20
exit 1

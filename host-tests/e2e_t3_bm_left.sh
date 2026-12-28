#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a one-carrier Tier III site on fakebm keys TG 95 (its static_tg, no radio registered to it) every renew_s
# (tier3.md 5.11). The master routes a radio's private calls to the login its last call came from, so a key-up's
# source is the radio of the last key-up only while it's still registered here: once MS 1000001 deregisters, TG 95
# is keyed from the login's owner.
#
#   sh host-tests/e2e_t3_bm_left.sh <dir with rdofradio and fakebm> [fakebm's port]
set -u
BIN=$1 PORT=${2:-47025}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3bml.XXXXXX")
trap 'kill $FB 2>/dev/null; rm -rf "$D"' EXIT
cat > "$D/site.json" <<J
{"version": 3, "name": "t3l", "id": 9990151, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.25}, {"name": "IN", "freq": 433.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "static_tg": "95"}],
 "networks": [{"type": "brandmeister", "host": "127.0.0.1", "port": $PORT, "password": "passw0rd",
               "peer_ids": {"SITE": 999015101}, "renew_s": 4}]}
J
printf '8 1000001 deregister\n' > "$D/script"
"$BIN/fakebm" --port $PORT --password passw0rd > "$D/fakebm" 2>&1 &
FB=$!
sleep 0.3
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" --air-ms 1 --sim-id 1000001 \
    --sim-tg 91 --sim-script "$D/script" --seconds 20 > "$D/site" 2>&1
kill $FB 2>/dev/null
wait $FB 2>/dev/null
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
check fakebm "DMRD peer 999015101 1000001 -> 91 TG" "TG 91 keyed from the radio"
check fakebm "DMRD peer 999015101 1000001 -> 95 TG" "TG 95 keyed from the radio while it's here"
last=$(grep "DMRD peer 999015101 [0-9]* -> 95 TG" "$D/fakebm" | tail -1)
case $last in *" 9990151 -> 95 TG"*) ;; *) echo "FAIL: after it left, TG 95 keyed from the login's owner ($last)"; fail=1 ;; esac
[ $fail = 0 ] && echo "a key-up's source once its radio left: all passed" && exit 0
grep "brandmeister\|regist" "$D/site" | head -30
grep -v "voice" "$D/fakebm" | head -30
exit 1

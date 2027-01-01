#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a two-carrier Tier III site with a parrot app beside it (tier3.md 3.24), logged in to fakebm. An MS's
# private call to the parrot's ID is answered by the site, not sent to the master, and comes back to it as a private
# call from the parrot's ID, though the site's rules keep private calls off its MQTT network (none there). A second
# MS calling the parrot before the playback ends is refused busy; once it's over, its call comes back too. A site
# with no network has its parrot too.
#
#   sh host-tests/e2e_t3_parrot.sh <dir with rdofradio and fakebm> [fakebm's port]
set -u
BIN=$1 PORT=${2:-47023}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3par.XXXXXX")
trap 'kill $FB 2>/dev/null; rm -rf "$D"' EXIT
cat > "$D/site.json" <<J
{"version": 3, "name": "t3p", "id": 9990141, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {"carriers": 2},
              "transmits": ["OUT", "B-OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false},
                 {"name": "B-OUT", "freq": 438.625}, {"name": "B-IN", "freq": 438.375, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}, {"out": "B-OUT", "in": "B-IN", "chan": 2}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2}},
          {"type": "parrot", "pc": "9990999"}],
 "networks": [{"type": "brandmeister", "host": "127.0.0.1", "port": $PORT, "password": "passw0rd",
               "peer_ids": {"SITE": 999014101}, "statics_h": 0},
              {"type": "mqtt", "host": "127.0.0.1", "port": 9}],
 "rules": [{"name": "pc-bm", "pc": "1-16777215", "nets": ["brandmeister"]}]}
J
printf '6 1000001 private 9990999 1500\n9 1000002 private 9990999 1000\n15 1000002 private 9990999 1000\n' > "$D/script"
"$BIN/fakebm" --port $PORT --password passw0rd > "$D/fakebm" 2>&1 &
FB=$!
sleep 0.3
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" --air-ms 2 --sim-id 1000001 \
    --sim-tg 91 --sim-script "$D/script" --seconds 22 > "$D/site" 2>&1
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
check site "heard 9990999 -> 1000001" "the MS hears it, though the rules keep private calls off the MQTT network"
check site "air MS 1000002: .*calls 0 done, 1 failed (reason 0x2e)" \
    "a second MS's call during the playback is refused busy"
check site "heard 9990999 -> 1000002" "the second MS's call once it's free comes back"
none fakebm "9990999" "nothing of it goes to the master"
none site "1000001 -> 9990999: not at a site here" "the master isn't asked"
# the network gone during the playback: it goes on
printf '6 1000001 private 9990999 1500\n' > "$D/alone.script"
"$BIN/fakebm" --port $PORT --password passw0rd --close-s 10.4 > "$D/fakebm3" 2>&1 &
FB=$!
sleep 0.3
sed 's/"hang_s": 2/"hang_s": 4/' "$D/site.json" > "$D/hang4.json" # the playback on the caller's channel, in its hang
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/hang4.json" --air-ms 2 --sim-id 1000001 \
    --sim-tg 91 --sim-script "$D/alone.script" --seconds 13 > "$D/drop" 2>&1
kill $FB 2>/dev/null
wait $FB 2>/dev/null
check fakebm3 "closed (MSTCL)" "fakebm closes the login"
check drop "network down" "the site's network goes down"
check drop "network call end: .* 9990999 -> 1000001 .*; [1-9][0-9] bursts in" "the playback plays out whole regardless"
# a site with no network: the parrot needs none
python3 -c 'import json,sys; c=json.load(open(sys.argv[1])); del c["networks"], c["rules"]; json.dump(c, sys.stdout)' \
    "$D/site.json" > "$D/alone.json"
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/alone.json" --air-ms 2 --sim-id 1000001 \
    --sim-tg 91 --sim-script "$D/alone.script" --seconds 12 > "$D/alone" 2>&1
check alone "heard 9990999 -> 1000001" "with no network, the MS's call comes back"
# a talkgroup parrot beside the site: refused, never taken as a private-call one
sed 's/"pc": "9990999"/"tg": "9990"/' "$D/site.json" > "$D/tg.json"
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --config "$D/tg.json" --seconds 1 > "$D/tg" 2>&1
check tg "parrot answers private calls: one ID in pc, no tg" "a talkgroup parrot beside the site is refused"
[ $fail = 0 ] && echo "the site's parrot: all passed" && exit 0
grep -v "carrier 1 (modem)" "$D/site" | head -60
cat "$D/fakebm" | head -20
exit 1

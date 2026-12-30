#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: packet data from a two-carrier Tier III site's MSs to IDs at BrandMeister, through its login to fakebm
# (tier3.md 5.11): a confirmed message to 262993 (its SMS service, which checks the message and the preamble before
# it), then an unconfirmed one to 5057 on the other carrier while the first goes up, which waits its turn (never a
# second stream on a slot). Each called ID isn't at a site here: the site takes the call for the master, grants it,
# takes the MS's message and sends it up whole, after 15 preamble CSBKs.
#
#   sh host-tests/e2e_t3_bm_data.sh <dir with rdofradio and fakebm> [fakebm's port]
set -u
BIN=$1 PORT=${2:-47021}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3bmd.XXXXXX")
trap 'kill $FB 2>/dev/null; rm -rf "$D"' EXIT
cat > "$D/site.json" <<J
{"version": 3, "name": "t3s", "id": 9990131, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {"carriers": 2},
              "transmits": ["OUT", "B-OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false},
                 {"name": "B-OUT", "freq": 438.625}, {"name": "B-IN", "freq": 438.375, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}, {"out": "B-OUT", "in": "B-IN", "chan": 2}],
           "registration": "open", "wide_tg": "1-99999"}],
 "networks": [{"type": "brandmeister", "host": "127.0.0.1", "port": $PORT, "password": "passw0rd",
               "peer_ids": {"SITE": 999013101}}]}
J
mkdir -p "$D/api/device/999013101"
printf '{"autoStatic":null,"blockedGroups":[],"dynamicSubscriptions":[],"clusters":[],"staticSubscriptions":[{"talkgroup":"93","slot":"1","repeaterid":"999013101"},{"talkgroup":95,"slot":2}],"timedSubscriptions":[]}' \
    > "$D/api/device/999013101/profile"
printf '4 1000001 cdata 262993 @12.4.3.81 hello there\n4.5 1000002 data 5057 position\n' > "$D/script"
"$BIN/fakebm" --port $PORT --password passw0rd > "$D/fakebm" 2>&1 &
FB=$!
sleep 0.3
RDOF_BM_API="file://$D/api" "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" \
    --air-ms 2 --sim-id 1000001 --sim-tg 91 --sim-script "$D/script" --seconds 14 > "$D/site" 2>&1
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
check site "1000001 -> 262993: not at a site here, packet data through the master" "the data call to 262993 is the master's"
check site "brandmeister: packet data 1000001 -> 262993 up on slot" "the message to 262993 goes up"
check fakebm "sms from 1000001: TMS text" "fakebm takes the message to 262993 whole, its CRC good"
none fakebm "sms from 1000001: ignored" "the preamble before it is long enough"
check site "brandmeister: packet data 1000002 -> 5057 waits to go up" "the message to 5057 waits behind the first"
check site "brandmeister: packet data 1000002 -> 5057 up on slot" "the message to 5057 goes up"
check fakebm "1000002 -> 5057 PC s[12] DATA" "fakebm hears its data header"
check site "air MS 1000002: idle, registered on ch 0; calls 1 done" "the MS's call to 5057 ends done"
# the login closed at the first message's data header: it and the one waiting are said lost and counted
"$BIN/fakebm" --port $PORT --password passw0rd --close-on-data > "$D/fakebm2" 2>&1 &
FB=$!
sleep 0.3
RDOF_BM_API="file://$D/api" "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" \
    --air-ms 2 --sim-id 1000001 --sim-tg 91 --sim-script "$D/script" --seconds 9 > "$D/site2" 2>&1
kill $FB 2>/dev/null
wait $FB 2>/dev/null
check fakebm2 "closed at its data header" "fakebm closes the login"
check site2 "packet data 1000001 -> 262993 dropped: the login went down" "the message going up is said lost"
check site2 "packet data 1000002 -> 5057 dropped: the login went down" "the one waiting is said lost"
[ $fail = 0 ] && echo "packet data up to the master: all passed" && exit 0
head -40 "$D/site"
cat "$D/fakebm" | grep -v CSBK | head -40
exit 1

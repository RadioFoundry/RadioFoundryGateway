#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: two one-carrier Tier III sites on file devices, each with two simulated MSs (--air-ms) and its own login to
# fakebm (a simulated BrandMeister master), no MQTT network (tier3.md 5.11). The sites key TG 91 when their MSs
# register to it, then: a group call from site A heard at site B, a private call to the parrot (9990) played back,
# a call from B heard at A, a private call from an MS at A to one at B. Then A's MSs move to TG 92 (pinned to slot 2,
# its static there at the master: A never keys it) and, unlink_s after the last call on 91, A keys TG 4000 on slot 1;
# B's next call on 91 doesn't come
# to A. B has TG 91 static on both slots at the master, which sends each call down twice: B plays it once. B keys
# TG 91 on slot 1, hears it down on slot 2 too (a static there), unlinks slot 1 and sends its calls on 91 up on 2.
# A has TG 92 static on slot 1 as well: B's call on 92 comes down there too, and A drops slot 1 (92 is pinned to 2).
# A key-up is never played to the other site's MSs. A's rules keep TG 2 (MQTT only, and A has none) and TG 9
# off the master: its calls on them stay on the site (A's announcements on TG 9 still go).
#
#   sh host-tests/e2e_t3_bm.sh <dir with rdofradio and fakebm> [fakebm's port]
set -u
BIN=$1 PORT=${2:-47015}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3bm.XXXXXX")
trap 'kill $FB 2>/dev/null; rm -rf "$D"' EXIT
site() { # name, site number, peer ID, out, in, extra network keys, extra top-level keys
    cat > "$D/site-$1.json" <<J
{"version": 3, "name": "t3$1", "id": 99901${2}1, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": $4}, {"name": "IN", "freq": $5, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": $2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": $2, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2}}],
 "networks": [{"type": "brandmeister", "host": "127.0.0.1", "port": $PORT, "password": "passw0rd",
               "peer_ids": {"SITE": $3}$6}]$7}
J
}
site a 1 999012101 438.25 433.25 ', "unlink_s": 5, "ts2_tg": [92]' \
    ', "rules": [{"name": "mqtt-only", "tg": 2, "nets": ["mqtt"]}, {"name": "local", "tg": 9, "nets": []}]'
site b 2 999012201 438.75 433.75 '' ''
printf '8 1000001 group 91 2000\n14 1000001 private 9990 2000\n30 1000002 private 2000002 1500\n36 1000001 register 92\n37 1000002 register 92\n44 1000001 group 2 1500\n53 1000002 group 9 1000\n' \
    > "$D/script-a"
printf '25 2000002 group 91 1000\n50 2000001 group 91 1000\n52 2000002 group 92 1000\n' > "$D/script-b"
"$BIN/fakebm" --port $PORT --password passw0rd --static 999012201:1:91 --static 999012201:2:91 --static 999012101:1:92 --static 999012101:2:92 > "$D/fakebm" 2>&1 &
FB=$!
sleep 0.3
for s in a b; do
    [ $s = a ] && id=1000001 || id=2000001
    "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site-$s.json" --air-ms 2 --sim-id $id \
        --sim-tg 91 --sim-script "$D/script-$s" --seconds 58 > "$D/$s" 2>&1 &
done
wait %2 %3 2>/dev/null || wait
kill $FB 2>/dev/null
wait $FB 2>/dev/null
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
none() {
    ! grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
check a "brandmeister: logged in" "A logs in"
check b "brandmeister: logged in" "B logs in"
check fakebm "dynamic: TG 91 on peer 999012101 s1" "A keys TG 91 on slot 1"
check fakebm "dynamic: TG 91 on peer 999012201 s1" "B keys TG 91 on slot 1"
check b "brandmeister: 2000002 registered here: announced on slot" "B announces its MS to the master"
check fakebm "DMRD peer 999012201 2000002 -> 9 TG" "the announcement is a key-up on TG 9"
none fakebm "relay TG 9 " "TG 9 goes nowhere"
none fakebm "DMRD peer 999012101 9990121 -> 91" "A keys TG 91 from a radio registered to it, not from its login"
none fakebm "DMRD peer 999012201 9990122 -> 91" "B keys TG 91 from a radio registered to it, not from its login"
check fakebm "DMRD peer 999012101 100000[12] -> 91 TG s1" "A's key-up comes from its radio"
check b "air MS 2000001: payload, registered on ch 1; .* heard 1000001 -> 91$" "B's MS hears A's group call"
check b "air MS 2000002: payload, registered on ch 1; .* heard 1000001 -> 91$" "B's other MS hears it"
check fakebm "relay TG 91 from peer 999012101 s1 to peer 999012201 s2" "the master sends it down on both of B's slots"
check b "brandmeister: 1000001 -> TG 91: also down on slot 2, played once" "B plays it once"
check b "network call start: carrier 1 slot [12] 1000001 -> TG 91$" "B's last heard gets A's call"
check b "network call end: carrier 1 slot [12] 1000001 -> TG 91 ([1-9][0-9.]* s; [1-9][0-9]* bursts in" "and its end, with its length and bursts"
check b "brandmeister: TG 91 is static on slot 2 at the master: dropping the site's dynamic on slot 1" "B sees the static"
check b "brandmeister: TG 4000 on slot 1" "B unlinks its dynamic on slot 1"
check fakebm "unlink: peer 999012201 s1: 1 dynamic TGs dropped" "the master drops B's dynamic TG 91"
check fakebm "DMRD peer 999012201 2000002 -> 91 TG s2" "B's call on 91 goes up on the static's slot"
check fakebm "parrot: back to peer 999012101: 9990 -> 1000001 PC" "the parrot plays A's call back"
check a "air MS 1000001: payload, registered on ch 1; .* heard 9990 -> 1000001$" "A's MS hears the parrot"
check a "air MS 1000001: payload, registered on ch 1; .* heard 2000002 -> 91$" "A's MS hears B's group call"
check fakebm "relay PC 1000002 -> 2000002 from peer 999012101 s[12] to peer 999012201 s[12]" "the private call goes to B"
check b "air MS 2000002: payload, registered on ch 1; .* heard 1000002 -> 2000002$" "B's MS takes the private call"
check a "air MS 1000002: idle, registered on ch 0; calls 1 done" "A's private call ends done"
none a "brandmeister: keying TG 92" "A never keys TG 92, its static on the pinned slot"
none fakebm "dynamic: TG 92 on peer 999012101" "the master gets no key-up for TG 92 from A"
check a "brandmeister: TG 4000 on slot 1" "A unlinks slot 1 once no MS wants TG 91"
check fakebm "DMRD peer 999012101 100000[12] -> 4000 TG s1" "A's TG 4000 comes from its radio"
check a "brandmeister: 4000 -> 100000[12]: the master's answer to the site's TG 4000, not played" "A drops its answer"
none a "network call start: .* 4000 -> " "A plays no answer to its TG 4000"
none b "network call start: .* 4000 -> " "B plays no answer to its TG 4000"
none fakebm "DMRD peer 999012[12]01 99901[0-9]* -> 4000" "no TG 4000 from a login's ID"
check fakebm "unlink: peer 999012101 s1: 1 dynamic TGs dropped" "the master drops TG 91 from A"
check a "brandmeister: TG 92 is pinned to slot 2: dropping the dynamic on slot 1" "A sees TG 92 down on slot 1 too"
[ "$(grep -c "brandmeister: TG 4000 on slot 1" "$D/a")" -ge 2 ] || { echo "FAIL: A drops slot 1 for TG 92"; fail=1; }
check fakebm "DMRD peer 999012201 2000001 -> 91" "B calls TG 91 after the unlink"
sed -n '/unlink: peer 999012101/,$p' "$D/fakebm" | grep -q "relay TG 91 from peer 999012201 s[12] to peer 999012101" &&
    { echo "FAIL: TG 91 still goes to A after the unlink"; fail=1; }
none fakebm "DMRD peer 999012101 [0-9]* -> 2 TG" "A's rules keep TG 2 off the master"
# a key-up on TG 9 from 1000002 at the master is an announcement of it; one more would be its call
[ "$(grep -c "1000002 registered here: announced" "$D/a")" = \
  "$(grep -c "DMRD peer 999012101 1000002 -> 9 TG s[12] TLC" "$D/fakebm")" ] ||
    { echo "FAIL: A's rules keep TG 9 calls off the master (its announcements stay)"; fail=1; }
check a "air MS 1000001: .*calls 3 done.* heard 1000001 -> 2$" "A's call on TG 2 goes through on the site"
check a "air MS 1000002: .*calls 2 done.* heard 1000002 -> 9$" "A's call on TG 9 goes through on the site"
none a "both slots busy" "no call waits for a slot"
[ $fail = 0 ] && echo "brandmeister tier3: all passed" || {
    for f in fakebm a b; do echo "== $f"; grep -v "samples lost\| voice sid" "$D/$f" | head -80; done
    exit 1
}

#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: two phone calls at once (tier3.md 3.23, "max_calls": 2) on a two-carrier Tier III site on a file device,
# its line to t3phone_peer.py on this host (a SIP server, the far phones and a network vocoder). MS 1000001 dials
# 5550123 and MS 1000002 dials 5550124 a second later: both go out (each INVITE naming its MS), both are answered and
# granted on payload channels of their own, each MS's voice reaches the line on its own RTP port through its own
# vocoder session, and the far phones' tone comes back. MS 1000003 dials while both are up: refused, the line in use.
#
#   sh host-tests/e2e_t3_phone2.sh <dir with rdofradio> [base port]
set -u
BIN=$1 P=${2:-47131}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3ph2.XXXXXX")
trap 'kill $PEER 2>/dev/null; rm -rf "$D"' EXIT
HERE=$(cd "$(dirname "$0")" && pwd)
SIP=$((P + 5)) RTP=$(((P + 7) / 2 * 2))
cat > "$D/site.json" <<J
{"version": 3, "name": "t3ph2", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {"carriers": 2},
              "transmits": ["A-OUT", "B-OUT"]}],
 "frequencies": [{"name": "A-OUT", "freq": 438.75}, {"name": "A-IN", "freq": 438.25, "tx": false},
                 {"name": "B-OUT", "freq": 438.625}, {"name": "B-IN", "freq": 438.375, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "A-OUT", "in": "A-IN", "chan": 1, "tscc": true},
                        {"out": "B-OUT", "in": "B-IN", "chan": 2}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "phone": {"sip": {"server": "127.0.0.1", "port": $P, "domain": "sip.example.com", "user": "site1",
                             "password": "secret", "local_port": $SIP, "rtp_port": $RTP},
                     "vocoder": "127.0.0.1:$((P + 3))", "ring_s": 20, "max_calls": 2}}]}
J
# --air-ms 2 registers 1000001 and 1000002; the script brings in 1000003
printf '4.4 1000003 register 1\n9 1000001 phone 5550123 7000\n10 1000002 phone 5550124 7000\n14 1000003 phone 5550125 2000\n' \
    > "$D/script"
python3 "$HERE/t3phone_peer.py" $P $SIP 24 99 99 > "$D/peer" 2>&1 &
PEER=$!
sleep 0.3
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 240000 --allow-tx --config "$D/site.json" --air-ms 2 --sim-tg 1 \
    --sim-script "$D/script" --seconds 23 > "$D/log" 2>&1
wait $PEER 2>/dev/null
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
over() { # file, pattern with the count as its last number, least, what
    n=$(grep "$2" "$D/$1" | head -1 | sed 's/.* \([0-9][0-9]*\)$/\1/')
    [ "${n:-0}" -ge "$3" ] || { echo "FAIL: $4 (${n:-none})"; fail=1; }
}
check log "phone: line site1@sip.example.com, vocoder 127.0.0.1, 2 calls at once" "the line takes two calls"
check log "phone: the line is up, 2 calls at once" "the site learns the line's two calls"
check peer 'invite: auth ok, to 5550123, caller "1000001" <sip:1000001@sip.example.com>' "the first call names its MS"
check peer 'invite: auth ok, to 5550124, caller "1000002" <sip:1000002@sip.example.com>' "the second call names its MS"
check peer "out: answered" "the first call answered"
check peer "out2: answered" "the second call answered"
check log "phone: call 1000001 -> 16776896 on ch [1-3]" "1000001 granted to PSTNI"
check log "phone: call 1000002 -> 16776896 on ch [1-3]" "1000002 granted to PSTNI"
a=$(grep -o "phone: call 1000001 -> 16776896 on ch [0-9]" "$D/log" | head -1 | sed 's/.* //')
b=$(grep -o "phone: call 1000002 -> 16776896 on ch [0-9]" "$D/log" | head -1 | sed 's/.* //')
[ -n "$a" ] && [ "$a" != "$b" ] || { echo "FAIL: the calls on channels of their own ($a, $b)"; fail=1; }
check log "phone: 1000003 dialed: the line is in use" "a third MS refused while both are up"
over peer "out: rtp to the site .*, voice" 50 "the first MS's voice reaches the line"
over peer "out2: rtp to the site .*, voice" 50 "the second MS's voice reaches the line"
check peer "out: BYE from the site" "the first MS hangs up: BYE"
check peer "out2: BYE from the site" "the second MS hangs up: BYE"
over peer "vocoder: sessions" 2 "a vocoder session per call"
check peer "vocoder: .*bad 0$" "every vocoder packet well formed"
check log "phone: call audio: line to MS 1000001: [1-9][0-9]* RTP in .* [1-9][0-9]* sent" "the far phone heard on the first"
check log "phone: call audio: line to MS 1000002: [1-9][0-9]* RTP in .* [1-9][0-9]* sent" "the far phone heard on the second"
check log "air MS 1000001: idle, registered on ch 0; calls 1 done" "the first MS's call ends done"
check log "air MS 1000002: idle, registered on ch 0; calls 1 done" "the second MS's call ends done"
[ $fail = 0 ] && echo "two phone calls: all passed" && exit 0
cat "$D/peer"
grep "phone\|air MS\|tier3" "$D/log" | head -80
exit 1

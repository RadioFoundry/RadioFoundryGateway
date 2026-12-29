#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: phone calls on a one-carrier Tier III site on a file device with two simulated MSs (--air-ms), its line to
# t3phone_peer.py on this host: a SIP server, the far phone and a network vocoder (DVSI's AMBE-3000 packets over
# UDP) in one (tier3.md 3.23). The site registers (digest); MS 1000001 dials 5550123 (C_RAND to PSTNI, its digits
# by UDT), the server challenges the INVITE, rings and answers, the MS talks (its voice decoded and on to the line
# by RTP) and hangs up (BYE). Then the line calls MS 1000002 by number: it's granted from PSTNI, the far phone's
# tone coded and heard on the channel, and the far end hangs up. Last a call to the site's own number: answered, the
# caller dials 1000001 then # by RFC 4733 events, and the call goes to it. With lose N, the vocoder loses every Nth
# encode answer (as UDP may): each call's line audio is still coded to its end, and the vocoder stays up.
#
#   sh host-tests/e2e_t3_phone.sh <dir with rdofradio> [base port [lose N]]
set -u
BIN=$1 P=${2:-47031} LOSE=${3:-0}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3ph.XXXXXX")
trap 'kill $PEER 2>/dev/null; rm -rf "$D"' EXIT
HERE=$(cd "$(dirname "$0")" && pwd)
SIP=$((P + 5)) RTP=$(((P + 7) / 2 * 2))
cat > "$D/site.json" <<J
{"version": 3, "name": "t3ph", "id": 9990121, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {},
              "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "phone": {"sip": {"server": "127.0.0.1", "port": $P, "domain": "sip.example.com", "user": "site1",
                             "password": "secret", "local_port": $SIP, "rtp_port": $RTP},
                     "vocoder": "127.0.0.1:$((P + 3))", "ring_s": 20}}]}
J
printf '10 1000001 phone 5550123# 3000 # a dialed # is kept, this comment dropped\n' > "$D/script"
RDOF_PEER_LOSE_EVERY=$LOSE python3 "$HERE/t3phone_peer.py" $P $SIP 44 22 31 > "$D/peer" 2>&1 &
PEER=$!
sleep 0.3
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" --air-ms 2 --sim-tg 1 \
    --sim-script "$D/script" --seconds 43 > "$D/log" 2>&1
wait $PEER 2>/dev/null
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
over() { # file, pattern with the count as its last number, least, what
    n=$(grep "$2" "$D/$1" | head -1 | sed 's/.* \([0-9][0-9]*\)$/\1/')
    [ "${n:-0}" -ge "$3" ] || { echo "FAIL: $4 (${n:-none})"; fail=1; }
}
check peer "register: ok" "the site registers with its digest"
check log "phone: the line is up" "the line is ready (registered, the vocoder answering)"
check peer "invite: auth ok, to 5550123%23," "the MS's call goes out with the digits it dialed, # escaped"
check log "phone: 1000001 dials 5550123#$" "the site takes the digits from the MS's upload"
check log "phone: 1000001's call: ringing" "the line rings: C_ACKD(MS_Alerting)"
check log "phone: answered" "the line answers"
check log "phone: call 1000001 -> 16776896 on ch 1" "the MS is granted to PSTNI"
check peer "out: BYE from the site" "the MS hangs up: BYE"
over peer "out: rtp to the site .*, voice" 50 "the MS's voice reaches the line"
check log "air MS 1000001: idle, registered on ch 0; calls 1 done" "the MS's call ends done"
check peer "in: answered" "the line's call to 1000002 is answered"
check log "phone: INVITE from [0-9][0-9]* for MS 1000002" "the line's call logged with its caller"
check log "phone: call 16776896 -> 1000002 on ch 1" "1000002 is granted from PSTNI"
check log "air MS 1000002: payload, registered on ch 1; .* heard 16776896 -> 1000002" "1000002 hears the line"
check peer "in: BYE answered 200" "the far end hangs up"
check peer "od: dialed by events" "the caller dials an MS by events"
check log "phone: the caller dialed 1000001" "the site takes the events"
check log "phone: call 16776896 -> 1000001 on ch 1" "1000001 is granted from PSTNI"
check peer "od: BYE answered 200" "the overdialed call ends"
check peer "vocoder: probe [1-9][0-9]*, config [1-9]" "the vocoder probed, its rate and init set"
check peer "vocoder: .*encode [1-9][0-9][0-9]*," "the line's voice coded"
check peer "vocoder: .*decode [1-9][0-9][0-9]*," "the MS's voice decoded"
check peer "vocoder: .*bad 0$" "every vocoder packet well formed"
check log "phone: call audio: .* [1-9][0-9]* decoded, [1-9][0-9]* RTP out" "the MS's call: its audio counted to the line"
check log "phone: call audio: line to MS [0-9]*: [1-9][0-9]* RTP in from 127.0.0.1:[0-9]* .* [1-9][0-9]* over the VOX, [1-9][0-9]* coded, [1-9][0-9]* sent" \
    "the line's call: its audio counted to the MS, with the far end's address"
if [ "$LOSE" = 0 ]; then
    # no VOX (the default): the line keeps the outbound through the MS's voice, none of its audio held back
    grep -q "call audio: .* [1-9][0-9]* held" "$D/log" &&
        { echo "FAIL: the line's audio held back while the MS talked"; fail=1; }
else
    # answers lost: the rest still coded, 1 - 1/N of the frames (less a margin), and never a vocoder gone
    grep "call audio: line to MS" "$D/log" | sed 's/.* \([0-9]*\) frames, .* \([0-9]*\) coded,.*/\1 \2/' |
        while read -r n c; do
            [ $((c * LOSE * 10)) -ge $((n * (LOSE - 1) * 9)) ] || echo "FAIL: $c of $n frames coded"
        done |
        grep FAIL && fail=1
    grep -q "the vocoder stopped answering" "$D/log" && { echo "FAIL: the vocoder taken as gone"; fail=1; }
fi
if [ "$LOSE" = 0 ]; then
    # the site's SIP port held by another program that lets it be shared (as a PBX does): refused, not shared
    python3 -c 'import socket, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("0.0.0.0", int(sys.argv[1])))
time.sleep(6)' $SIP &
    HOLD=$!
    sleep 0.3
    "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/site.json" --seconds 3 > "$D/held" 2>&1
    kill $HOLD 2>/dev/null
    grep -q "phone: UDP port $SIP: .*phone calls refused" "$D/held" ||
        { echo "FAIL: a port another program holds is shared"; grep phone "$D/held"; fail=1; }
fi
[ $fail = 0 ] && echo "phone calls: all passed" && exit 0
cat "$D/peer"
grep "phone\|air MS\|tier3" "$D/log" | head -60
exit 1

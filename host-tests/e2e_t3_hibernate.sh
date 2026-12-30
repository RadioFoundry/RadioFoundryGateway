#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a one-carrier Tier III site on a file device with services.hibernate_s (tier3.md 3.12, tier3-hibernate.md)
# and two simulated MSs beside the air (--air-ms). Idle, the TSCC hibernates and carrier 1 unkeys; the air MSs then
# hear nothing. One calls the talkgroup: it wakes the TSCC with BS_Dwn_Act, heard with no slot number as the modem
# can't give one while unkeyed; the carrier keys, the call goes on and the other MS follows; idle again, it sleeps.
# Off the UTC grid too (no map, RDOF_SIM_NO_GRID): alone, carrier 1 unkeys and keys again on the trunk's count; with
# carrier 2 beside it, it stays keyed, as carrier 2 holds its key and counts with it. A bench job while it sleeps
# (RDOF_SIM_SDR_PAUSE): the controller's count goes on from the wall clock after it, so a call is on time.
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
# carrier 2 beside it, on the same SDR
sed -e 's/"tx": {}, "transmits": \["OUT"\]/"tx": {"carriers": 2}, "transmits": ["OUT", "OUT2"]/' \
    -e 's/{"name": "IN", "freq": 433.25, "tx": false}/&, {"name": "OUT2", "freq": 438.3}, {"name": "IN2", "freq": 433.3, "tx": false}/' \
    -e 's/"chan": 1, "tscc": true}/&, {"out": "OUT2", "in": "IN2", "chan": 2}/' "$D/site.json" > "$D/site2.json"
printf '12 1000001 group 1 1500\n' > "$D/script"
printf '30 1000001 group 1 1500\n' > "$D/script3"
run() {
    "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/$1" --air-ms 2 --sim-tg 1 \
        --sim-script "$D/$2" --seconds "$3" > "$D/$4" 2>&1 || echo "rdofradio exited $?" >> "$D/$4"
}
run site.json script 28 log &
RDOF_SIM_NO_GRID=1 run site.json script 28 off1 &
RDOF_SIM_NO_GRID=1 run site2.json script 28 off2 &
RDOF_SIM_SDR_PAUSE=9-29 run site.json script3 40 job &
wait
fail=0
check() {
    grep -q "$2" "$D/$1" || { echo "FAIL ($1): $3"; fail=1; }
}
for l in log off1 off2 job; do
    check $l "air MS 1000001: idle, registered" "1000001 registers"
    check $l "air MS 1000002: idle, registered" "1000002 registers"
    check $l "TSCC hibernating: no inbound for 3 s" "the TSCC hibernates"
    check $l "TSCC woken" "1000001 wakes the TSCC"
    check $l "air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$" "1000002 follows 1000001's group call"
    check $l "air MS 1000001: idle, registered on ch 0; calls 1 done" "1000001's group call ends done"
    [ "$(grep -c 'TSCC woken' "$D/$l")" = 1 ] || { echo "FAIL ($l): woken once, by the call"; fail=1; }
    [ "$(grep -c 'TSCC hibernating' "$D/$l")" -ge 2 ] || { echo "FAIL ($l): asleep again after the call"; fail=1; }
done
for l in log off1 job; do
    check $l "carrier 1: keyed, the TSCC awake" "carrier 1 keys again"
    [ "$(grep -c 'carrier 1: unkeyed, the TSCC hibernates' "$D/$l")" -ge 2 ] ||
        { echo "FAIL ($l): carrier 1 unkeyed for each sleep"; fail=1; }
done
check off1 "carrier 1: off the slot grid: modem slot" "off the grid"
check off2 "carrier 1: off the slot grid: modem slot" "off the grid"
check off2 "carriers 2 to 2 hold their keys and count with it: it stays keyed while the TSCC hibernates" \
    "carrier 1 stays keyed"
grep -q "carrier 1: unkeyed" "$D/off2" && { echo "FAIL (off2): carrier 1 unkeyed, carrier 2 counting from it"; fail=1; }
check job "carrier 1: a bench job has the modem: paused" "the bench job"
# the call due at 30 s, 20 s of job before it: woken and done by the end (40 s), not 20 s late
sed -n '/the modem is back: on again/,$p' "$D/job" | grep -q "calls 1 done" ||
    { echo "FAIL (job): the call after the job late"; fail=1; }
[ $fail = 0 ] && echo "hibernating TSCC: all passed" ||
    { for l in log off1 off2 job; do echo "== $l"; grep "air MS\|TSCC\|carrier [12]: [a-z]" "$D/$l" | head -40; done; exit 1; }

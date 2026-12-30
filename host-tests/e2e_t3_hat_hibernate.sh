#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a hibernating TSCC (tier3.md 3.12) on a duplex MMDVM modem alone (tier3-hat.md 3.7), the modem simulated
# (--mmdvm sim-hat). Idle, the TSCC sleeps: the site stops writing and the modem unkeys, but keeps reporting what it
# hears. An air MS's BS_Dwn_Act, heard with no slot grid, wakes it; the modem keys, the site places its slots anew
# and the call goes on; idle again, it sleeps. With a CW ID: one after the site last transmitted, none while it
# sleeps with nothing sent, none at a wake before the waking MS's call, and one lost while asleep tried again. A
# modem that starts over while the site sleeps is noticed and set up again, and still wakes it. Radios above the
# modem's frequency, heard while unkeyed and tagged TS2: their BS_Dwn_Act, misheard, repaired (3.8), wakes the TSCC.
#
#   sh host-tests/e2e_t3_hat_hibernate.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3hathib.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/box.json" <<'J'
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}}],
 "frequencies": [438.5]}
J
site() {
    cat <<J
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "services": {"hibernate_s": $2}$1}]}
J
}
site "" 3 > "$D/site.json"
site ', "cwid": "N0CALL", "cwid_every_s": 6' 3 > "$D/site2.json"
site ', "cwid": "N0CALL", "cwid_every_s": 8' 1 > "$D/site3.json"
printf '14 1000001 group 1 1500\n' > "$D/script"
printf '21 1000001 group 1 1500\n' > "$D/script2"
printf '20 1000001 group 1 1500\n' > "$D/script3"
: > "$D/none"
run() {
    "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/$1" --air-ms 2 --sim-tg 1 \
        --sim-script "$D/$2" --seconds "$3" > "$D/$4" 2>&1 || echo "rdofradio exited $?" >> "$D/$4"
}
run site.json script 32 log &
run site2.json script2 40 log2 &
RDOF_SIM_HAT="restart=10" run site.json script3 36 log3 &
RDOF_SIM_HAT="cwlost=7" run site3.json none 24 log4 &
RDOF_SIM_HAT="offtune=1,idletag=2" run site.json script 32 log5 &
wait
fail=0
check() {
    grep -q "$2" "$D/$1" || { echo "FAIL ($1): $3"; fail=1; }
}
for l in log log2 log3 log5; do
    check $l "air MS 1000001: idle, registered" "1000001 registers"
    check $l "TSCC hibernating: no inbound for 3 s" "the TSCC hibernates"
    check $l "carrier 1 (modem): unkeyed, the TSCC hibernates" "the site stops writing"
    check $l "TSCC woken" "1000001 wakes the TSCC"
    check $l "carrier 1 (modem): keying, the TSCC awake" "the site writes again"
    check $l "air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$" "1000002 follows 1000001's call"
    check $l "air MS 1000001: idle, registered on ch 0; calls 1 done" "1000001's call ends done"
    [ "$(grep -c 'carrier 1 (modem): unkeyed, the TSCC hibernates' "$D/$l")" -ge 2 ] ||
        { echo "FAIL ($l): asleep again after the call"; fail=1; }
    [ "$(grep -c 'TSCC woken' "$D/$l")" = 1 ] || { echo "FAIL ($l): woken once, by the call"; fail=1; }
    # the modem's own count: keyed at the start and for the call, unkeyed for each sleep
    k=$(sed -n 's/^sim-hat: \([0-9]*\) key-ups, \([0-9]*\) unkeys.*/\1 \2/p' "$D/$l")
    set -- $k
    [ "${1:-0}" -ge 2 ] && [ "${2:-0}" -ge 2 ] || { echo "FAIL ($l): the modem keyed ${1:-?} times, unkeyed ${2:-?}"; fail=1; }
    if [ $l != log3 ] && [ $l != log5 ] && grep -q "off the air for\|likely not transmitting" "$D/$l"; then
        echo "FAIL ($l): asleep taken for a modem gone down"; fail=1
    fi
done
# the modem started over while the site slept: set up again (still asleep), and the call above woke it
sed -n '/unkeyed, the TSCC hibernates/,/TSCC woken/p' "$D/log3" | grep -q "off the air for .* s: setting it up again" ||
    { echo "FAIL (log3): a modem that started over while asleep, not set up again before the wake"; fail=1; }
# IDs: at the start, after the first sleep (it transmitted since), after the call; none in between while asleep
ids=$(grep -c "tier3: CW ID N0CALL" "$D/log2")
[ "$ids" -ge 2 ] && [ "$ids" -le 5 ] || { echo "FAIL (log2): $ids CW IDs in 40 s at 6 s, asleep most of it"; fail=1; }
# the ID due while asleep (nothing sent) waits past the wake: none between the wake and the waking MS's call
sed -n '/TSCC woken/,/air MS 1000002: payload/p' "$D/log2" | grep -q "CW ID" &&
    { echo "FAIL (log2): a CW ID between the wake and the waking MS's call"; fail=1; }
# an ID lost while asleep (the modem didn't key for it) is tried again, still asleep, and sent
check log4 "tier3: CW ID: the modem didn't key for it; again in" "an ID lost"
sed -n "/the modem didn't key for it/,\$p" "$D/log4" > "$D/after"
grep -q "tier3: CW ID N0CALL" "$D/after" && ! grep -q "keying, the TSCC awake" "$D/after" ||
    { echo "FAIL (log4): the lost ID not tried again while asleep"; fail=1; }
[ $fail = 0 ] && echo "hibernating TSCC on a modem: all passed" ||
    { for l in log log2 log3 log4 log5; do echo "== $l"; grep "air MS 100000[12]: \|TSCC\|carrier 1 (modem): [a-z]\|CW ID\|exited" "$D/$l" | head -40; done; exit 1; }
